/**
 * @file    mmu.c
 * @brief   RV32I Emulator — Sv32 分页实现 (v0.4)
 *
 * 一次翻译就是两次读内存:
 *
 *   satp.PPN ──→ 一级表 ──[VPN1]──→ 二级表 ──[VPN0]──→ 物理页 ──[offset]
 *
 * 每一步都要检查 V (有效)、权限位和 U 位。任何一步不过, 就按访问
 * 类型报 12 / 13 / 15 三种缺页异常。
 */

#include "mmu.h"
#include "memory.h"
#include <stdio.h>
#include <string.h>

/* satp.ASID (Sv32: bit 30:22, 9 位) */
#define SATP_ASID_SHIFT  22
#define SATP_ASID_MASK   0x1FFu

/* =========================== 辅助 =========================== */

bool mmu_read_pte(emulator_t *emu, u32 pte_addr, u32 *pte)
{
    return memory_read32(&emu->mem, pte_addr, pte);
}

/** 访问类型 → 缺页异常码 */
static int fault_cause(access_t acc)
{
    switch (acc) {
    case ACC_FETCH: return EXC_INST_PAGE_FAULT;
    case ACC_STORE: return EXC_STORE_PAGE_FAULT;
    default:        return EXC_LOAD_PAGE_FAULT;
    }
}

/**
 * @brief  检查一个叶子 PTE 是否允许这次访问
 * @return true = 允许
 */
static bool pte_allows(emulator_t *emu, u32 pte, access_t acc)
{
    hart_t *h = emu_hart(emu);
    u32 priv = h->priv;

    /* 叶子项至少要有 R 或 X; W=1 而 R=0 是保留编码 */
    if ((pte & (PTE_R | PTE_X)) == 0) return false;
    if ((pte & PTE_W) && !(pte & PTE_R)) return false;

    /* U 态只能访问 PTE.U = 1 的页; M 态不做翻译, 走不到这里 */
    if (priv == PRIV_U && !(pte & PTE_U)) return false;

    /*
     * S 态 (v0.5): 默认只能访问 S 页 (PTE.U = 0)。
     * 打开 sstatus.SUM 后可以读写 U 页, 但仍然不能从 U 页取指 ——
     * 这条限制防止 S 态把控制流跳进用户代码。
     */
    if (priv == PRIV_S && (pte & PTE_U)) {
        if (acc == ACC_FETCH) return false;
        if (!(h->csr.mstatus & MSTATUS_SUM)) return false;
    }

    switch (acc) {
    case ACC_FETCH:
        return (pte & PTE_X) != 0;
    case ACC_LOAD:
        return (pte & PTE_R) != 0;
    case ACC_STORE:
        return (pte & PTE_R) != 0 && (pte & PTE_W) != 0;
    }
    return false;
}

/** 自动置 A / D 位 (硬件更新), 返回更新后的 PTE */
static u32 pte_update_ad(emulator_t *emu, u32 pte_addr, u32 pte, access_t acc)
{
    u32 new_pte = pte | PTE_A;

    if (acc == ACC_STORE) {
        new_pte |= PTE_D;
    }
    if (new_pte != pte) {
        memory_write32(&emu->mem, pte_addr, new_pte);
    }
    return new_pte;
}

/* =========================== TLB (v0.23) =========================== */

static u32 satp_asid(u32 satp)
{
    return (satp >> SATP_ASID_SHIFT) & SATP_ASID_MASK;
}

/** 用缓存项里的叶子 PTE 算物理地址 (大页/小页拼接方式不同) */
static u32 tlb_entry_pa(const tlb_entry_t *e, u32 va)
{
    if (e->level == 1) {
        return PTE_PA(e->pte & ~0x3FFu) | (va & 0x3FFFFFu);
    }
    return PTE_PA(e->pte) | (va & 0xFFFu);
}

/** 清空当前 hart 的 TLB (复位/自测用) */
void mmu_tlb_flush_all(emulator_t *emu)
{
    hart_t *h = emu_hart(emu);

    memset(h->tlb, 0, sizeof(h->tlb));
    h->tlb_next = 0;
}

/**
 * @brief  sfence.vma 的精确失效
 *
 * 规则 (RISC-V 规范):
 *   rs1=x0, rs2=x0  全部失效, 包括 global 项;
 *   其余组合        只失效非 global 项, 并按给出的 VA / ASID 过滤。
 *
 * 因此 global 映射只有"全刷"才会掉; 指定 VA 或 ASID 的 sfence
 * 不会碰它 —— 这正是 global 位存在的意义。
 */
void mmu_sfence(emulator_t *emu, bool use_va, u32 va,
                bool use_asid, u32 asid)
{
    hart_t *h = emu_hart(emu);
    u32 i;
    u32 flushed = 0;

    if (!use_va && !use_asid) {
        for (i = 0; i < TLB_ENTRIES; i++) {
            if (h->tlb[i].valid) flushed++;
        }
        mmu_tlb_flush_all(emu);
        h->tlb_flushes += flushed;
        return;
    }

    for (i = 0; i < TLB_ENTRIES; i++) {
        tlb_entry_t *e = &h->tlb[i];

        if (!e->valid || e->global) continue;
        if (use_va && e->vpn != (va >> 12)) continue;
        if (use_asid && e->asid != asid) continue;

        e->valid = false;
        flushed++;
    }
    h->tlb_flushes += flushed;
}

/** 查找匹配的 TLB 项 (global 项不比对 ASID) */
static tlb_entry_t *tlb_lookup(hart_t *h, u32 vpn, u32 asid)
{
    u32 i;

    for (i = 0; i < TLB_ENTRIES; i++) {
        tlb_entry_t *e = &h->tlb[i];

        if (!e->valid || e->vpn != vpn) continue;
        if (!e->global && e->asid != asid) continue;
        return e;
    }
    return NULL;
}

/** 插入一项; 满了就按轮转指针覆盖 */
static void tlb_insert(hart_t *h, u32 vpn, u32 asid, u32 pte_addr,
                       u32 pte, u8 level)
{
    tlb_entry_t *e = &h->tlb[h->tlb_next % TLB_ENTRIES];

    h->tlb_next = (h->tlb_next + 1u) % TLB_ENTRIES;

    e->valid    = true;
    e->global   = (pte & PTE_G) != 0;
    e->vpn      = vpn;
    e->asid     = asid;
    e->pte_addr = pte_addr;
    e->pte      = pte;
    e->level    = level;
}

/* =========================== 翻译 =========================== */

/**
 * @brief  走完整页表 (TLB 未命中时调用)
 *
 * 和 v0.4 的实现一样, 只是把叶子 PTE 的地址/内容/级别带回给调用者,
 * 方便插进 TLB。
 */
static int walk_translate(emulator_t *emu, u32 va, access_t acc, u32 *pa,
                          u32 *out_pte_addr, u32 *out_pte, u8 *out_level)
{
    hart_t *h = emu_hart(emu);
    const csr_t *csr = &h->csr;
    u32 satp = csr->satp;
    u32 vpn1 = (va >> 22) & 0x3FFu;
    u32 vpn0 = (va >> 12) & 0x3FFu;
    u32 pte_addr, pte;
    u32 table;

    /* 一级表: 根表物理地址 = satp.PPN << 12 */
    table = (satp & SATP_PPN_MASK) << 12;
    pte_addr = table + vpn1 * 4u;

    if (!mmu_read_pte(emu, pte_addr, &pte)) {
        return fault_cause(acc);
    }
    if ((pte & PTE_V) == 0) {
        return fault_cause(acc);
    }

    /*
     * 叶子项判定: R 或 X 非零就是叶子。
     * 一级叶子是 4MB 大页, 要求 PPN[0] = 0, 否则是"未对齐大页",
     * 规范要求报缺页而不是猜一个地址。
     */
    if ((pte & (PTE_R | PTE_X)) != 0) {
        if (((pte >> PTE_PPN_SHIFT) & 0x3FFu) != 0) {
            return fault_cause(acc);        /* 大页 PPN[0] 非 0, 属于未对齐大页 */
        }
        if (!pte_allows(emu, pte, acc)) {
            return fault_cause(acc);
        }
        pte = pte_update_ad(emu, pte_addr, pte, acc);
        *pa = PTE_PA(pte & ~0x3FFu) | (va & 0x3FFFFFu);

        *out_pte_addr = pte_addr;
        *out_pte      = pte;
        *out_level    = 1;
        return 0;
    }

    /* 非叶子: 下一级表的物理地址 */
    table = PTE_PA(pte);
    pte_addr = table + vpn0 * 4u;

    if (!mmu_read_pte(emu, pte_addr, &pte)) {
        return fault_cause(acc);
    }
    if ((pte & PTE_V) == 0) {
        return fault_cause(acc);
    }
    if ((pte & (PTE_R | PTE_X)) == 0) {
        return fault_cause(acc);            /* 二级表里不允许再有指针 */
    }
    if (!pte_allows(emu, pte, acc)) {
        return fault_cause(acc);
    }

    pte = pte_update_ad(emu, pte_addr, pte, acc);
    *pa = PTE_PA(pte) | (va & 0xFFFu);

    *out_pte_addr = pte_addr;
    *out_pte      = pte;
    *out_level    = 2;
    return 0;
}

int mmu_translate(emulator_t *emu, u32 va, access_t acc, u32 *pa)
{
    hart_t *h = emu_hart(emu);
    const csr_t *csr = &h->csr;
    u32 satp = csr->satp;
    u32 asid;
    tlb_entry_t *e;

    /*
     * M 态或 bare 模式: 虚拟地址就是物理地址。
     *
     * 真实硬件在 M 态还看 mstatus.MPRV 决定要不要翻译, 本模拟器
     * 没有实现 MPRV, 所以 M 态一律直通 —— 内核代码在 M 态
     * 里操作页表, 用的必须是物理地址, 这一点和真机一致。
     * 这条路径不进 TLB: 直通翻译与 ASID 无关。
     */
    if (h->priv == PRIV_M || (satp & SATP_MODE_BIT) == 0) {
        *pa = va;
        return 0;
    }

    asid = satp_asid(satp);

    /* ---------- 1. 先查 TLB ---------- */
    e = tlb_lookup(h, va >> 12, asid);
    if (e != NULL) {
        h->tlb_hits++;

        /*
         * 命中也要重新检查权限: mstatus.SUM、特权级、访问类型都可能
         * 在两次访问之间改变, 这些条件不进 TLB 键。
         * 权限不过就按缺页处理, 不再走页表 —— 缓存里的 PTE 就是
         * 这份地址映射的当前状态。
         */
        if (!pte_allows(emu, e->pte, acc)) {
            return fault_cause(acc);
        }

        e->pte = pte_update_ad(emu, e->pte_addr, e->pte, acc);
        *pa = tlb_entry_pa(e, va);
        return 0;
    }

    /* ---------- 2. 未命中: 走页表 ---------- */
    h->tlb_misses++;
    {
        u32 pte_addr = 0, pte = 0;
        u8  level = 2;
        int rc = walk_translate(emu, va, acc, pa, &pte_addr, &pte, &level);

        if (rc != 0) {
            return rc;
        }

        /*
         * 只缓存成功的翻译。缺页不缓存: 软件补完 PTE 之后不需要
         * sfence 就能继续 (这也让"改页表不刷 TLB"的负面效果
         * 只出现在已命中的地址上, 符合真实硬件的行为边界)。
         */
        tlb_insert(h, va >> 12, asid, pte_addr, pte, level);
    }
    return 0;
}

/* =========================== 自测 =========================== */

static int mmu_pass = 0;
static int mmu_fail = 0;

#define MMU_CHECK(cond, name) do { \
    if (!(cond)) { \
        printf("  [FAIL] %s\n", name); \
        mmu_fail++; \
    } else { \
        printf("  [OK]   %s\n", name); \
        mmu_pass++; \
    } \
} while (0)

/* 测试用的内存布局 (都在 1MB 物理内存里) */
#define T_ROOT      0x70000u       /* 一级表 */
#define T_L2        0x71000u       /* 二级表 */
#define T_L2B       0x72000u       /* 第二个二级表 (演示另一个 4MB 区域) */
#define T_DATA      0x73000u       /* 数据页 */
#define T_CODE      0x74000u       /* 代码页 */
#define T_RO        0x75000u       /* 只读页 */

/* 虚拟地址 */
#define VA_CODE     0x00010000u    /* 与物理地址相同, 方便验证 identity 映射 */
#define VA_DATA     0x40000000u
#define VA_DATA2    0x40001000u
#define VA_RO       0x40002000u
#define VA_BIG      0xC0000000u
#define VA_NOMAP    0x50000000u

static u32 make_pte(u32 pa, u32 flags)
{
    return ((pa >> 12) << PTE_PPN_SHIFT) | flags;
}

/* 建一张测试页表: 代码页 + 数据页 + 只读页 + 一个 4MB 大页 */
static void build_test_tables(emulator_t *emu)
{
    u32 i;

    for (i = 0; i < 1024; i++) {
        memory_write32(&emu->mem, T_ROOT + i * 4u, 0);
        memory_write32(&emu->mem, T_L2 + i * 4u, 0);
        memory_write32(&emu->mem, T_L2B + i * 4u, 0);
    }

    /* VA 0x00000000-0x003FFFFF → T_L2 (VPN1 = 0) */
    memory_write32(&emu->mem, T_ROOT + 0 * 4u,
                   make_pte(T_L2, PTE_V));
    /* VA 0x40000000-0x403FFFFF → T_L2B (VPN1 = 0x100) */
    memory_write32(&emu->mem, T_ROOT + 0x100 * 4u,
                   make_pte(T_L2B, PTE_V));

    /* 4KB 页: 代码 (X|R), 数据 (R|W), 只读 (R) —— 全部 U 可访问 */
    memory_write32(&emu->mem, T_L2 + ((VA_CODE >> 12) & 0x3FFu) * 4u,
                   make_pte(T_CODE, PTE_V | PTE_R | PTE_X | PTE_U));
    memory_write32(&emu->mem, T_L2B + 0 * 4u,
                   make_pte(T_DATA, PTE_V | PTE_R | PTE_W | PTE_U));
    memory_write32(&emu->mem, T_L2B + 1 * 4u,
                   make_pte(T_DATA, PTE_V | PTE_R | PTE_W | PTE_U));
    memory_write32(&emu->mem, T_L2B + 2 * 4u,
                   make_pte(T_RO, PTE_V | PTE_R | PTE_U));

    /* 4MB 大页: VA 0xC0000000 → PA 0x00000000 (PPN[0] = 0) */
    memory_write32(&emu->mem, T_ROOT + 0x300 * 4u,
                   ((0u >> 12) << PTE_PPN_SHIFT) |
                   PTE_V | PTE_R | PTE_W | PTE_X | PTE_U);

    /* VA_NOMAP 不填, 保持无效 */
}

/* csrrs rd, csr, x0  —— 自测里手工编码 CSR 指令 */
static u32 enc_csrrs(u32 rd, u32 csr)
{
    return (csr << 20) | (0u << 15) | (2u << 12) | ((rd & 0x1Fu) << 7) | 0x73u;
}

/* 准备一个 U 态模拟器: 页表建好, satp 打开 */
static void setup_user_emu(emulator_t *emu)
{
    hart_t *h = emu_hart(emu);
    emu_init(emu, MEM_SIZE);
    h->state = EMU_RUNNING;
    h->priv  = PRIV_U;
    build_test_tables(emu);
    h->csr.satp = SATP_MODE_BIT | (T_ROOT >> 12);
    mmu_tlb_flush_all(emu);
    h->tlb_hits = 0;
    h->tlb_misses = 0;
}

void mmu_selftest(void)
{
    emulator_t emu;
    hart_t *h = &emu.harts[0];
    u32 pa;

    printf("\n");
    printf("╔══════════════════════════════════════════════════════════╗\n");
    printf("║        Sv32 Paging + Privilege Self-Test                 ║\n");
    printf("║        4KB page / 4MB superpage / U bit / A-D bits       ║\n");
    printf("╚══════════════════════════════════════════════════════════╝\n\n");

    /* ---------- 1. M 态直通 ---------- */
    printf("── M-mode bypasses translation ──\n");
    emu_init(&emu, MEM_SIZE);
    h->priv = PRIV_M;
    h->csr.satp = SATP_MODE_BIT | (T_ROOT >> 12);
    MMU_CHECK(mmu_translate(&emu, VA_DATA, ACC_LOAD, &pa) == 0 &&
              pa == VA_DATA, "M-mode: satp ignored, VA == PA");
    MMU_CHECK(mmu_translate(&emu, VA_NOMAP, ACC_STORE, &pa) == 0,
              "M-mode: unmapped VA still accessible");

    /* ---------- 2. bare 模式 ---------- */
    printf("\n── bare mode (satp.MODE = 0) ──\n");
    h->priv = PRIV_U;
    h->csr.satp = 0;
    MMU_CHECK(mmu_translate(&emu, 0x12345000u, ACC_LOAD, &pa) == 0 &&
              pa == 0x12345000u, "U-mode bare: VA == PA");

    /* ---------- 3. 4KB 页翻译 ---------- */
    printf("\n── Sv32 4KB page ──\n");
    setup_user_emu(&emu);
    MMU_CHECK(mmu_translate(&emu, VA_DATA + 0x234u, ACC_LOAD, &pa) == 0 &&
              pa == T_DATA + 0x234u, "load: VA 0x40000234 → PA 0x730234");
    MMU_CHECK(mmu_translate(&emu, VA_DATA2, ACC_STORE, &pa) == 0 &&
              pa == T_DATA, "store: second page of the same table");
    MMU_CHECK(mmu_translate(&emu, VA_CODE, ACC_FETCH, &pa) == 0 &&
              pa == T_CODE, "fetch: X page");

    /* ---------- 4. A / D 位自动置位 ---------- */
    printf("\n── A/D bits ──\n");
    {
        u32 pte;
        u32 addr = T_L2B + 0 * 4u;
        memory_read32(&emu.mem, addr, &pte);
        MMU_CHECK((pte & PTE_A) != 0, "A set after load");
        MMU_CHECK((pte & PTE_D) == 0, "D still 0 after load only");

        mmu_translate(&emu, VA_DATA, ACC_STORE, &pa);
        memory_read32(&emu.mem, addr, &pte);
        MMU_CHECK((pte & PTE_D) != 0, "D set after store");
    }

    /* ---------- 5. 权限: 只读页不能写 ---------- */
    printf("\n── permissions ──\n");
    MMU_CHECK(mmu_translate(&emu, VA_RO, ACC_LOAD, &pa) == 0,
              "read-only page: load allowed");
    MMU_CHECK(mmu_translate(&emu, VA_RO, ACC_STORE, &pa) == EXC_STORE_PAGE_FAULT,
              "read-only page: store → cause 15");
    MMU_CHECK(mmu_translate(&emu, VA_DATA, ACC_FETCH, &pa) == EXC_INST_PAGE_FAULT,
              "data page (no X): fetch → cause 12");

    /* ---------- 6. U 位 ---------- */
    printf("\n── U bit ──\n");
    {
        u32 pte;
        /* 把数据页的 U 位清掉, U 态就不该再能访问 */
        memory_read32(&emu.mem, T_L2B + 0 * 4u, &pte);
        memory_write32(&emu.mem, T_L2B + 0 * 4u, pte & ~PTE_U);
        mmu_tlb_flush_all(&emu);        /* 改页表后必须 sfence 才生效 */
        MMU_CHECK(mmu_translate(&emu, VA_DATA, ACC_LOAD, &pa) == EXC_LOAD_PAGE_FAULT,
                  "PTE.U = 0 → U-mode load fault");
        memory_write32(&emu.mem, T_L2B + 0 * 4u, pte);
        mmu_tlb_flush_all(&emu);
    }

    /* ---------- 6.5 S 态与 SUM (v0.5) ---------- */
    printf("\n── S-mode access to U pages ──\n");
    {
        h->priv = PRIV_S;
        h->csr.mstatus &= ~MSTATUS_SUM;
        MMU_CHECK(mmu_translate(&emu, VA_DATA, ACC_LOAD, &pa) == EXC_LOAD_PAGE_FAULT,
                  "S load of U page without SUM → fault");
        MMU_CHECK(mmu_translate(&emu, VA_DATA, ACC_STORE, &pa) == EXC_STORE_PAGE_FAULT,
                  "S store of U page without SUM → fault");

        h->csr.mstatus |= MSTATUS_SUM;
        MMU_CHECK(mmu_translate(&emu, VA_DATA, ACC_LOAD, &pa) == 0 &&
                  pa == T_DATA, "SUM=1: S load of U page allowed");
        MMU_CHECK(mmu_translate(&emu, VA_DATA, ACC_STORE, &pa) == 0,
                  "SUM=1: S store of U page allowed");
        MMU_CHECK(mmu_translate(&emu, VA_CODE, ACC_FETCH, &pa) == EXC_INST_PAGE_FAULT,
                  "SUM never allows S to fetch U page");

        /* S 页 (PTE.U = 0) 不需要 SUM: 临时把代码页 U 位清掉 */
        {
            u32 pte;
            memory_read32(&emu.mem, T_L2 + 0x10 * 4u, &pte);
            memory_write32(&emu.mem, T_L2 + 0x10 * 4u, pte & ~PTE_U);
            mmu_tlb_flush_all(&emu);
            h->csr.mstatus &= ~MSTATUS_SUM;
            MMU_CHECK(mmu_translate(&emu, VA_CODE, ACC_FETCH, &pa) == 0,
                      "S fetches S page without SUM");
            memory_write32(&emu.mem, T_L2 + 0x10 * 4u, pte);
            mmu_tlb_flush_all(&emu);
        }

        h->priv = PRIV_U;          /* 后面的用例恢复 U 态前提 */
    }

    /* ---------- 7. 未映射地址 ---------- */
    printf("\n── unmapped ──\n");
    MMU_CHECK(mmu_translate(&emu, VA_NOMAP, ACC_LOAD, &pa) == EXC_LOAD_PAGE_FAULT,
              "unmapped VPN1 → load fault (13)");
    MMU_CHECK(mmu_translate(&emu, 0x40100000u, ACC_STORE, &pa) == EXC_STORE_PAGE_FAULT,
              "invalid second-level entry → store fault (15)");

    /* ---------- 8. 4MB 大页 ---------- */
    printf("\n── 4MB superpage ──\n");
    MMU_CHECK(mmu_translate(&emu, VA_BIG + 0x124u, ACC_LOAD, &pa) == 0 &&
              pa == 0x124u, "superpage: 0xC0000124 → 0x00000124");
    MMU_CHECK(mmu_translate(&emu, VA_BIG + 0x100000u, ACC_STORE, &pa) == 0 &&
              pa == 0x100000u, "superpage covers 4MB");

    /* ---------- 9. 未对齐大页 ---------- */
    printf("\n── misaligned superpage ──\n");
    {
        u32 pte;
        memory_read32(&emu.mem, T_ROOT + 0x300 * 4u, &pte);
        memory_write32(&emu.mem, T_ROOT + 0x300 * 4u, pte | (1u << PTE_PPN_SHIFT));
        mmu_tlb_flush_all(&emu);
        MMU_CHECK(mmu_translate(&emu, VA_BIG, ACC_LOAD, &pa) == EXC_LOAD_PAGE_FAULT,
                  "PPN[0] != 0 → fault");
        memory_write32(&emu.mem, T_ROOT + 0x300 * 4u, pte);
        mmu_tlb_flush_all(&emu);
    }

    /* ---------- 9.5 TLB: 命中 / ASID / sfence (v0.23) ---------- */
    printf("\n── TLB: hit / ASID / sfence.vma ──\n");
    {
        u64 hits0 = h->tlb_hits;
        u64 miss0 = h->tlb_misses;

        h->csr.satp = SATP_MODE_BIT | (T_ROOT >> 12);
        mmu_tlb_flush_all(&emu);

        MMU_CHECK(mmu_translate(&emu, VA_DATA, ACC_LOAD, &pa) == 0 &&
                  h->tlb_misses == miss0 + 1,
                  "first access: TLB miss, walks page table");
        MMU_CHECK(mmu_translate(&emu, VA_DATA + 4, ACC_LOAD, &pa) == 0 &&
                  h->tlb_hits == hits0 + 1,
                  "same page again: TLB hit");
        MMU_CHECK(pa == T_DATA + 4, "TLB hit returns the same PA");

        /* 换 ASID、页表根不变: 同一个 VA 必须重新翻译 */
        h->csr.satp = SATP_MODE_BIT | (1u << 22) | (T_ROOT >> 12);
        MMU_CHECK(mmu_translate(&emu, VA_DATA, ACC_LOAD, &pa) == 0 &&
                  h->tlb_misses == miss0 + 2,
                  "different ASID: TLB miss");
        h->csr.satp = SATP_MODE_BIT | (T_ROOT >> 12);
        MMU_CHECK(mmu_translate(&emu, VA_DATA, ACC_LOAD, &pa) == 0 &&
                  h->tlb_hits == hits0 + 2,
                  "back to old ASID: old entry still there");

        /* sfence 只刷指定 VA, 别的页仍命中 */
        (void)mmu_translate(&emu, VA_DATA2, ACC_LOAD, &pa);   /* 插入第二个页 */
        mmu_sfence(&emu, true, VA_DATA, false, 0);
        MMU_CHECK(mmu_translate(&emu, VA_DATA, ACC_LOAD, &pa) == 0 &&
                  h->tlb_misses == miss0 + 4,
                  "sfence.vma VA: matching entry flushed");
        MMU_CHECK(mmu_translate(&emu, VA_DATA2 + 8, ACC_LOAD, &pa) == 0 &&
                  h->tlb_hits == hits0 + 3,
                  "sfence.vma VA: other page still cached");

        /* global 项: 换 ASID 仍命中, 指定 VA 的 sfence 不刷它 */
        {
            u32 pte;
            memory_read32(&emu.mem, T_L2 + 0x10 * 4u, &pte);
            memory_write32(&emu.mem, T_L2 + 0x10 * 4u, pte | PTE_G);
            mmu_tlb_flush_all(&emu);

            (void)mmu_translate(&emu, VA_CODE, ACC_FETCH, &pa);
            h->csr.satp = SATP_MODE_BIT | (2u << 22) | (T_ROOT >> 12);
            MMU_CHECK(mmu_translate(&emu, VA_CODE, ACC_FETCH, &pa) == 0 &&
                      h->tlb_hits == hits0 + 4,
                      "global entry hits under a different ASID");

            mmu_sfence(&emu, true, VA_CODE, false, 0);
            MMU_CHECK(mmu_translate(&emu, VA_CODE, ACC_FETCH, &pa) == 0 &&
                      h->tlb_hits == hits0 + 5,
                      "address-only sfence leaves global entry alone");

            mmu_sfence(&emu, false, 0, false, 0);
            MMU_CHECK(mmu_translate(&emu, VA_CODE, ACC_FETCH, &pa) == 0 &&
                      h->tlb_misses == miss0 + 6,
                      "sfence x0,x0 flushes global entries too");

            memory_write32(&emu.mem, T_L2 + 0x10 * 4u, pte);
            h->csr.satp = SATP_MODE_BIT | (T_ROOT >> 12);
            mmu_tlb_flush_all(&emu);
        }

        /* 命中路径仍然检查权限: 先缓存只读页, 再写 → 必须 fault */
        (void)mmu_translate(&emu, VA_RO, ACC_LOAD, &pa);
        MMU_CHECK(mmu_translate(&emu, VA_RO, ACC_STORE, &pa) ==
                  EXC_STORE_PAGE_FAULT,
                  "TLB hit still enforces permissions");

        /* 大页翻译经过 TLB 后 PA 拼接仍然正确 */
        (void)mmu_translate(&emu, VA_BIG, ACC_LOAD, &pa);
        MMU_CHECK(mmu_translate(&emu, VA_BIG + 0x124, ACC_LOAD, &pa) == 0 &&
                  pa == 0x124u, "4MB superpage works through TLB");

        h->tlb_hits = hits0;
        h->tlb_misses = miss0;
    }

    /* ---------- 10. ecall 从 U 态 / mret 到 U 态 ---------- */
    printf("\n── privilege transitions ──\n");
    {
        emulator_t e2;
        hart_t *h2 = &e2.harts[0];
        decoded_inst_t inst;

        emu_init(&e2, MEM_SIZE);
        h2->state = EMU_RUNNING;
        h2->csr.mtvec = 0x300;
        h2->priv = PRIV_U;
        /* 0x40: ecall */
        memory_write32(&e2.mem, 0x40, 0x00000073);
        h2->rf.pc = 0x40;
        emu_step(&e2, &inst);
        MMU_CHECK(h2->csr.mcause == EXC_ECALL_U, "ecall from U → cause 8");
        MMU_CHECK(((h2->csr.mstatus & MSTATUS_MPP_MASK) >> 11) == PRIV_U,
                  "MPP records U-mode");
        MMU_CHECK(h2->priv == PRIV_M, "trap enters M-mode");

        /* handler 里 mret, MPP 还是 U → 回到 U 态 */
        memory_write32(&e2.mem, 0x300, 0x30200073);   /* mret */
        h2->rf.pc = 0x300;
        emu_step(&e2, &inst);
        MMU_CHECK(h2->priv == PRIV_U, "mret returns to U-mode");
        MMU_CHECK(h2->rf.pc == 0x40, "pc = mepc");
        MMU_CHECK(((h2->csr.mstatus & MSTATUS_MPP_MASK) >> 11) == PRIV_U,
                  "MPP reset to U (least privileged supported)");
    }

    /* ---------- 11. U 态执行特权指令 ---------- */
    printf("\n── privileged instructions in U-mode ──\n");
    {
        emulator_t e2;
        hart_t *h2 = &e2.harts[0];
        decoded_inst_t inst;

        emu_init(&e2, MEM_SIZE);
        h2->state = EMU_RUNNING;
        h2->csr.mtvec = 0x300;
        h2->priv = PRIV_U;
        /* 0x40: csrr t0, mstatus (0x300)  → csrrs x5, 0x300, x0 */
        memory_write32(&e2.mem, 0x40, enc_csrrs(5, CSR_MSTATUS));
        h2->rf.pc = 0x40;
        emu_step(&e2, &inst);
        MMU_CHECK(h2->csr.mcause == EXC_ILLEGAL_INST,
                  "CSR access from U → illegal instruction");
        MMU_CHECK(h2->rf.pc == 0x300, "pc = mtvec");

        /* 0x50: mret —— U 态执行也是非法指令 */
        emu_init(&e2, MEM_SIZE);
        h2->state = EMU_RUNNING;
        h2->csr.mtvec = 0x300;
        h2->priv = PRIV_U;
        memory_write32(&e2.mem, 0x50, 0x30200073);
        h2->rf.pc = 0x50;
        emu_step(&e2, &inst);
        MMU_CHECK(h2->csr.mcause == EXC_ILLEGAL_INST, "mret from U → illegal");
    }

    printf("\n  Result: %d passed, %d failed\n", mmu_pass, mmu_fail);
}
