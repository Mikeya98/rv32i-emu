/**
 * @file    pmp.c
 * @brief   RV32I Emulator — PMP 物理内存保护 (v0.22)
 *
 * 实现 16 个 PMP 条目和三种地址匹配方式：
 *
 *   TOR    [pmpaddr[i-1], pmpaddr[i])，第一个条目下界为 0
 *   NA4    恰好 4 字节
 *   NAPOT  2 的幂大小，pmpaddr 低位连续的 1 表示范围大小
 *
 * pmpaddr 存的是 address[33:2]（按 4 字节字编码）。NAPOT 里连续 k 个
 * 末尾 1 表示 2^(k+3) 字节，所以比较时要把 k+1 个低地址位屏蔽掉。
 *
 * 权限检查只做"最低编号匹配条目"这一条规则，和规范一致：
 *   - 访问命中最低编号条目 → 按该条目的 R/W/X 决定
 *   - 没有命中 → M 态放行，S/U 态拒绝
 *   - M 态下未加锁的条目直接跳过（locked 才约束 M 态）
 */

#include "pmp.h"
#include <stdio.h>
#include <string.h>

static u8 cfg_byte(const csr_t *csr, int i)
{
    return (u8)((csr->pmpcfg[i / 4] >> (8 * (i % 4))) & 0xFFu);
}

static u32 cfg_a(const csr_t *csr, int i)
{
    return (u32)(cfg_byte(csr, i) & PMP_CFG_A_MASK) >> PMP_CFG_A_SHIFT;
}

/*
 * NAPOT: pmpaddr 末尾连续 1 的个数 = k，范围 2^(k+3) 字节。
 * 比较时屏蔽 k+1 个"字地址"低位（一个字 = 4 字节）。
 * k 最多 32（pmpaddr 全 1），此时范围覆盖整个地址空间。
 */
static bool match_napot(u32 pmpaddr, u32 pa)
{
    u32 k = 0;
    u64 mask;
    u64 base;
    u64 word = (u64)pa >> 2;

    while (k < 32u && (pmpaddr & (1u << k))) {
        k++;
    }

    mask = (k >= 32u) ? ((1ULL << 33) - 1ULL) : ((1ULL << (k + 1)) - 1ULL);
    base = (u64)pmpaddr & ~mask;

    return (word & ~mask) == base;
}

/** 这个条目是否匹配给定的字地址 (pa >> 2) */
static bool entry_match(const csr_t *csr, int i, u32 pa)
{
    u32 a = cfg_a(csr, i);

    switch (a) {
    case PMP_CFG_A_OFF:
        return false;

    case PMP_CFG_A_TOR: {
        u64 upper = csr->pmpaddr[i];
        u64 lower = (i == 0) ? 0u : (u64)csr->pmpaddr[i - 1];
        u64 word  = (u64)pa >> 2;
        return word >= lower && word < upper;
    }

    case PMP_CFG_A_NA4:
        return ((u32)pa >> 2) == csr->pmpaddr[i];

    case PMP_CFG_A_NAPOT:
        return match_napot(csr->pmpaddr[i], pa);

    default:
        return false;
    }
}

/** 一个字节的访问是否允许；acc: 0=取指 1=读 2=写 */
static bool byte_allowed(const csr_t *csr, u32 priv, u32 pa, int acc)
{
    int i;

    for (i = 0; i < PMP_ENTRIES; i++) {
        u8 cfg = cfg_byte(csr, i);
        bool locked = (cfg & PMP_CFG_L) != 0;

        /* M 态只受锁定条目约束 */
        if (priv == PRIV_M && !locked) {
            continue;
        }
        if (!entry_match(csr, i, pa)) {
            continue;
        }

        switch (acc) {
        case 0: return (cfg & PMP_CFG_X) != 0;   /* 取指 */
        case 1: return (cfg & PMP_CFG_R) != 0;   /* 读   */
        case 2: return (cfg & PMP_CFG_W) != 0;   /* 写   */
        default: return false;
        }
    }

    /* 没有条目匹配：M 态放行，S/U 拒绝 */
    return priv == PRIV_M;
}

bool pmp_check(const csr_t *csr, u32 priv, u32 pa, u32 size, int acc)
{
    u32 i;

    if (size == 0u) {
        size = 1u;
    }

    /* 一次访问可能跨越条目边界，逐字节检查 */
    for (i = 0; i < size; i++) {
        if (!byte_allowed(csr, priv, pa + i, acc)) {
            return false;
        }
    }
    return true;
}

void pmp_reset(csr_t *csr)
{
    memset(csr->pmpcfg, 0, sizeof(csr->pmpcfg));
    memset(csr->pmpaddr, 0, sizeof(csr->pmpaddr));

    /*
     * 条目 0：NAPOT 全 1 = 覆盖整个 pmpaddr 空间，RWX，不锁定。
     * 这是给"固件已经把内存配好"的假设做一个默认值；清掉它就能
     * 看到 S/U 态在没有任何条目匹配时的默认拒绝。
     */
    csr->pmpcfg[0] = (u32)(PMP_CFG_A_NAPOT << PMP_CFG_A_SHIFT) |
                     PMP_CFG_R | PMP_CFG_W | PMP_CFG_X;
    csr->pmpaddr[0] = 0xFFFFFFFFu;
}

/* =========================== 自测 =========================== */

static int pmp_pass = 0;
static int pmp_fail = 0;

#define PMP_CHECK(cond, name) do {                                   \
    if (cond) {                                                      \
        pmp_pass++;                                                  \
        printf("  [PASS] %s\n", name);                               \
    } else {                                                         \
        pmp_fail++;                                                  \
        printf("  [FAIL] %s\n", name);                               \
    }                                                                \
} while (0)

static void set_cfg(csr_t *csr, int i, u8 val)
{
    u32 shift = (u32)(8 * (i % 4));
    u32 idx   = (u32)(i / 4);
    csr->pmpcfg[idx] = (csr->pmpcfg[idx] & ~(0xFFu << shift)) |
                       ((u32)val << shift);
}

void pmp_selftest(void)
{
    csr_t csr;
    u32 cfg;

    printf("\n");
    printf("╔══════════════════════════════════════════════════════════╗\n");
    printf("║        PMP Physical Memory Protection Self-Test          ║\n");
    printf("║        TOR / NA4 / NAPOT / lock / M-S-U rules            ║\n");
    printf("╚══════════════════════════════════════════════════════════╝\n\n");

    /* ---------- 1. 复位默认：全放行 ---------- */
    printf("── reset state: permissive entry 0 ──\n");
    csr_init(&csr);
    pmp_reset(&csr);
    PMP_CHECK(pmp_check(&csr, PRIV_U, 0x00001000u, 4, 1),
              "U-mode load allowed by reset entry");
    PMP_CHECK(pmp_check(&csr, PRIV_S, 0x000FFFFCu, 4, 0),
              "S-mode fetch allowed by reset entry");
    PMP_CHECK(pmp_check(&csr, PRIV_M, 0x12345678u, 4, 2),
              "M-mode store allowed (entry unlocked)");

    /* ---------- 2. 没有任何条目：S/U 默认拒绝 ---------- */
    printf("\n── no entry: M allow, S/U deny ──\n");
    csr_init(&csr);
    PMP_CHECK(pmp_check(&csr, PRIV_M, 0x1000u, 4, 1),
              "M-mode load succeeds with no matching entry");
    PMP_CHECK(!pmp_check(&csr, PRIV_S, 0x1000u, 4, 1),
              "S-mode load denied with no matching entry");
    PMP_CHECK(!pmp_check(&csr, PRIV_U, 0x1000u, 4, 1),
              "U-mode load denied with no matching entry");

    /* ---------- 3. NAPOT：4KB @ 0x1000 ---------- */
    printf("\n── NAPOT 4KB at 0x1000, RW (no X) ──\n");
    csr_init(&csr);
    csr.pmpaddr[0] = (0x1000u >> 2) | 0x1FFu;   /* 9 个末尾 1 → 4KB */
    set_cfg(&csr, 0, (u8)((PMP_CFG_A_NAPOT << PMP_CFG_A_SHIFT) |
                         PMP_CFG_R | PMP_CFG_W));
    PMP_CHECK(pmp_check(&csr, PRIV_U, 0x1000u, 4, 1),
              "U load inside NAPOT region");
    PMP_CHECK(pmp_check(&csr, PRIV_U, 0x1FFCu, 4, 2),
              "U store inside NAPOT region");
    PMP_CHECK(!pmp_check(&csr, PRIV_U, 0x1000u, 4, 0),
              "U fetch denied (X not set)");
    PMP_CHECK(!pmp_check(&csr, PRIV_U, 0x2000u, 4, 1),
              "U load outside region denied");
    PMP_CHECK(pmp_check(&csr, PRIV_M, 0x2000u, 4, 2),
              "M store outside region allowed (entry unlocked)");

    /* ---------- 4. lock 之后 M 态也被约束 ---------- */
    printf("\n── lock bit applies PMP to M-mode ──\n");
    set_cfg(&csr, 0, (u8)((PMP_CFG_A_NAPOT << PMP_CFG_A_SHIFT) |
                         PMP_CFG_R | PMP_CFG_L));   /* 只读并锁定 */
    PMP_CHECK(!pmp_check(&csr, PRIV_M, 0x1000u, 4, 2),
              "M store in locked R-only region denied");
    PMP_CHECK(pmp_check(&csr, PRIV_M, 0x1000u, 4, 1),
              "M load in locked region allowed (R)");
    PMP_CHECK(pmp_check(&csr, PRIV_M, 0x2000u, 4, 2),
              "M store outside locked region allowed");

    /* ---------- 5. 跨条目边界逐字节检查 ---------- */
    printf("\n── multi-byte access checks every byte ──\n");
    csr_init(&csr);
    csr.pmpaddr[0] = 0x1000u >> 2;              /* NA4 @ 0x1000, R only */
    set_cfg(&csr, 0, (u8)((PMP_CFG_A_NA4 << PMP_CFG_A_SHIFT) | PMP_CFG_R));
    PMP_CHECK(pmp_check(&csr, PRIV_U, 0x1000u, 4, 1),
              "aligned 4-byte load fits in NA4");
    PMP_CHECK(!pmp_check(&csr, PRIV_U, 0x1002u, 4, 1),
              "4-byte load crossing the end is denied");

    /* ---------- 6. TOR ---------- */
    printf("\n── TOR range [0, 0x400) ──\n");
    csr_init(&csr);
    csr.pmpaddr[0] = 0x100u;                    /* 0x400 >> 2 */
    set_cfg(&csr, 0, (u8)((PMP_CFG_A_TOR << PMP_CFG_A_SHIFT) |
                          PMP_CFG_R | PMP_CFG_X));
    PMP_CHECK(pmp_check(&csr, PRIV_U, 0x0000u, 2, 0),
              "U fetch at bottom of TOR range");
    PMP_CHECK(pmp_check(&csr, PRIV_U, 0x3FFu, 1, 1),
              "U load at top-1 of TOR range");
    PMP_CHECK(!pmp_check(&csr, PRIV_U, 0x400u, 1, 1),
              "U load at top is outside TOR range");
    PMP_CHECK(!pmp_check(&csr, PRIV_U, 0x0000u, 1, 2),
              "U store denied (W not set)");

    /* ---------- 7. CSR 锁定写保护 ---------- */
    printf("\n── locked entry ignores CSR writes ──\n");
    csr_init(&csr);
    csr.pmpaddr[0] = 0x200u;
    set_cfg(&csr, 0, (u8)((PMP_CFG_A_NAPOT << PMP_CFG_A_SHIFT) |
                          PMP_CFG_R | PMP_CFG_L));
    cfg = csr.pmpcfg[0];
    csr_write(&csr, CSR_PMPCFG0, 0x00000000u, NULL);
    PMP_CHECK(csr.pmpcfg[0] == cfg, "write to locked pmpcfg byte ignored");
    csr_write(&csr, CSR_PMPADDR0, 0x00000000u, NULL);
    PMP_CHECK(csr.pmpaddr[0] == 0x200u, "write to locked pmpaddr ignored");

    /* TOR 条目的锁定也会锁住前一个 pmpaddr */
    printf("\n── locked TOR entry protects previous pmpaddr ──\n");
    csr_init(&csr);
    csr.pmpaddr[0] = 0x100u;
    csr.pmpaddr[1] = 0x200u;
    set_cfg(&csr, 1, (u8)((PMP_CFG_A_TOR << PMP_CFG_A_SHIFT) |
                          PMP_CFG_R | PMP_CFG_L));
    csr_write(&csr, CSR_PMPADDR0, 0x300u, NULL);
    PMP_CHECK(csr.pmpaddr[0] == 0x100u,
              "pmpaddr[i-1] locked by locked TOR entry i");

    printf("\n  PMP self-test: %d passed, %d failed\n\n", pmp_pass, pmp_fail);
}
