/**
 * @file    execute.c
 * @brief   RV32I Emulator — 执行引擎实现
 *
 * 覆盖 RV32I Base Integer ISA 全部指令。
 * execute() 负责:
 *   1. 读取源操作数 (rs1, rs2, imm)
 *   2. 执行操作 (ALU / 访存 / 分支 / CSR)
 *   3. 写回结果 (rd / 内存)
 *   4. 更新 PC (顺序 +4 或被分支/跳转覆盖)
 */

#include "execute.h"
#include "csr.h"
#include "fpu.h"
#include "trap.h"
#include "mmu.h"
#include "pmp.h"
#include <stdio.h>

/* =========================== 辅助 =========================== */

/* 符号扩展: bit n 为符号位，扩展到 32-bit */
static u32 sext8(u32 val)  { return (val & 0x80)   ? (val | 0xFFFFFF00) : val; }
static u32 sext16(u32 val) { return (val & 0x8000) ? (val | 0xFFFF0000) : val; }

/* =========================== RV32M 除法语义 =========================== */
/*
 * RISC-V 的除法不产生异常:
 *   DIV/DIVU 除以 0      → -1 (全 1)
 *   DIV  INT_MIN / -1    → INT_MIN (商溢出, 结果按补码回绕)
 *   REM/REMU 除以 0      → 被除数
 *   REM  INT_MIN % -1    → 0
 * C 里 INT_MIN / -1 是未定义行为, 必须先单独判断。
 */
static u32 rv_div(u32 a, u32 b)
{
    if (b == 0) return 0xFFFFFFFFu;
    if (a == 0x80000000u && b == 0xFFFFFFFFu) return 0x80000000u;
    return (u32)((s32)a / (s32)b);
}

static u32 rv_divu(u32 a, u32 b)
{
    return (b == 0) ? 0xFFFFFFFFu : (a / b);
}

static u32 rv_rem(u32 a, u32 b)
{
    if (b == 0) return a;
    if (a == 0x80000000u && b == 0xFFFFFFFFu) return 0;
    return (u32)((s32)a % (s32)b);
}

static u32 rv_remu(u32 a, u32 b)
{
    return (b == 0) ? a : (a % b);
}

/* =========================== 总线 =========================== */

/**
 * @brief 一次写内存之后, 通知所有 hart
 *
 * LR/SC 的保留集是每个 hart 自己记录的, 但内存只有一份。别的 hart
 * 写到了保留地址, 本 hart 的 SC 就必须失败 —— 否则双核上的
 * "读-改-写" 会丢更新。这里在每次写入后扫一遍所有 hart 的保留集,
 * 命中的清掉。
 */
static void bus_write(emulator_t *emu, u32 pa)
{
    u32 i;

    for (i = 0; i < emu->nharts; i++) {
        hart_t *o = &emu->harts[i];
        if (o->reservation_valid && o->reservation_addr == pa) {
            o->reservation_valid = 0;
        }
    }
}

/* ===================== v0.18 写缓冲 / 弱内存模型 =====================

   这个模型只做一件事: 让 store 不立刻可见.

   SC 模型下 store 直接写内存, 和以前完全一样。弱模型下 store 先进入
   当前 hart 的写缓冲, delay 条指令之后才提交。delay 由两部分组成:

       sb_lag + (pa >> 2) % 5

   第二项是 "bank 偏斜" —— 真实 CPU 里不同 cache line / 内存银行的
   提交时间并不一致, 这里用一个地址的确定性函数近似, 好让 demo 每次
   跑出同样的结果。写同一个地址会复用同一项 (覆盖旧值并重置延迟),
   保证单 hart 的写-写顺序。

   读路径: 本 hart 的 load 先查自己的写缓冲 (store-to-load forwarding),
   查不到再读内存。别的 hart 只能看到已经提交的写。

   边界:
     - 只做整宽匹配转发 (同地址同宽度), 不同宽度的部分重叠不转发
     - fence / trap / 原子指令会把写缓冲强制刷掉
     - 只模拟 "写延迟 + 银行乱序", 没有 load 重排, 所以比 RVWMO 保守
     - v0.25 起可以和 L1 缓存叠加: 提交目标变成 cache_store,
       写入缓存 M 行即全局可见, 由 MESI 监听负责把新值传给别的核
   ==================================================================== */

/* 不同地址的提交延迟不同: 0..15 条指令 (16 个银行) */
static u32 sb_bank_skew(u32 pa)
{
    return (pa >> 2) % 16u;
}

static bool mem_write_size(emulator_t *emu, u32 pa, u64 value, u32 size)
{
    switch (size) {
    case 1: return memory_write8 (&emu->mem, pa, (u8)(value & 0xFFu));
    case 2: return memory_write16(&emu->mem, pa, (u16)(value & 0xFFFFu));
    case 4: return memory_write32(&emu->mem, pa, (u32)value);
    case 8: return memory_write64(&emu->mem, pa, value);
    default: return false;
    }
}

static bool mem_read_size(emulator_t *emu, u32 pa, u64 *value, u32 size)
{
    u8  b8;
    u16 b16;
    u32 b32;

    switch (size) {
    case 1:
        if (!memory_read8(&emu->mem, pa, &b8)) return false;
        *value = b8;
        return true;
    case 2:
        if (!memory_read16(&emu->mem, pa, &b16)) return false;
        *value = b16;
        return true;
    case 4:
        if (!memory_read32(&emu->mem, pa, &b32)) return false;
        *value = b32;
        return true;
    case 8:
        return memory_read64(&emu->mem, pa, value);
    default:
        return false;
    }
}

/*
 * v0.24: 原子指令的读/写也必须经过缓存。
 *
 * LR/SC/AMO 直接读内存会读到 M 行背后的旧值 —— 一致性协议的脏行
 * 还没写回, 内存里不是最新的。这里和普通 load/store 走同一条路,
 * v0.25 起弱模型下同样经过缓存。
 */
static bool data_read32(emulator_t *emu, u32 pa, u32 *val)
{
    if (emu->cache_enabled && pa + 4 <= emu->mem.size) {
        u64 v;

        if (!cache_load(emu, pa, &v, 4)) return false;
        *val = (u32)v;
        return true;
    }
    return memory_read32(&emu->mem, pa, val);
}

static bool data_write32(emulator_t *emu, u32 pa, u32 val)
{
    bool ok;

    if (emu->cache_enabled && pa + 4 <= emu->mem.size) {
        ok = cache_store(emu, pa, val, 4);
    } else {
        ok = memory_write32(&emu->mem, pa, val);
    }
    if (ok) bus_write(emu, pa);
    return ok;
}

/*
 * 把一项写进内存, 并让别的 hart 的 LR 保留失效
 *
 * v0.25: 缓存打开时提交目标变成 L1 —— 写缓冲负责 "什么时候可见",
 * 缓存负责 "可见的是哪一层、别的核怎么拿到"。两者叠加后, 写入了
 * 缓存 M 行就算全局可见: 别的核的 BusRd 由监听把数据挖出来。
 *
 * owner 是这条写缓冲的主人。cache_store 按 emu->cur 找本核,
 * 而 hart_sb_flush_all 会在别的 hart 正在执行时提交所有核的缓冲,
 * 所以调用期间把 emu->cur 临时切到主人。
 */
static bool sb_commit(emulator_t *emu, hart_t *owner, sb_entry_t *e)
{
    u32 saved = emu->cur;
    bool ok;

    emu->cur = (u32)(owner - emu->harts);
    if (emu->cache_enabled && e->addr + e->size <= emu->mem.size) {
        ok = cache_store(emu, e->addr, e->value, e->size);
    } else {
        ok = mem_write_size(emu, e->addr, e->value, e->size);
    }
    emu->cur = saved;

    e->valid = false;
    if (ok) bus_write(emu, e->addr);
    return ok;
}

void hart_sb_flush(emulator_t *emu)
{
    hart_t *h = emu_hart(emu);
    int i;

    for (i = 0; i < SB_ENTRIES; i++) {
        if (h->sb[i].valid) sb_commit(emu, h, &h->sb[i]);
    }
}

void hart_sb_flush_all(emulator_t *emu)
{
    u32 i;
    int j;

    for (i = 0; i < emu->nharts; i++) {
        for (j = 0; j < SB_ENTRIES; j++) {
            if (emu->harts[i].sb[j].valid) {
                sb_commit(emu, &emu->harts[i], &emu->harts[i].sb[j]);
            }
        }
    }
}

void hart_sb_tick(emulator_t *emu)
{
    hart_t *h = emu_hart(emu);
    int i;

    if (!emu->weak_mem) return;

    for (i = 0; i < SB_ENTRIES; i++) {
        if (!h->sb[i].valid) continue;
        if (h->sb[i].delay > 0) h->sb[i].delay--;
        if (h->sb[i].delay == 0) sb_commit(emu, h, &h->sb[i]);
    }
}

/* ===================== v0.19 load buffering =====================

   v0.18 只延迟 store, load 是"发射即完成"。真实 CPU 的 load 也可以
   先进缓冲: 地址算出来、请求发出去, 结果要过几拍才写回寄存器。
   在这几拍里, 同一个 hart 后面的 store 可以继续执行并提交。

   这就是 load buffering (LB) 的来源:

       P0: r0 = x ;  y = 1
       P1: r1 = y ;  x = 1

   如果两个 load 都拖到对方 store 提交之后才写回, r0 = r1 = 1。
   这个结果在顺序一致模型下是非法的 (要读出 1, 两个 load 都必须排在
   对方 store 之后, 而程序序又要求每个 store 排在自己的 load 之后,
   成一个环), 在允许 load 缓冲的机器上可以出现。

   这里用最简单的记分牌实现:
     - 发射时只登记 (rd, pa, size, 扩展方式), 值到提交时才读内存
     - 后面的指令如果要读这个 rd, 就在 execute 入口停住 (PC 不动),
       直到写回完成
     - fence / 原子指令 / trap 边界把读缓冲强制排空
   ================================================================ */

static void lb_commit_read(emulator_t *emu, lb_entry_t *e)
{
    /* 提交时读内存, 但仍然允许从本 hart 的写缓冲转发 */
    hart_t *h = emu_hart(emu);
    u64 v = 0;

    if (hart_mem_load(emu, e->addr, &v, e->size)) {
        if (e->size == 1 && e->sign)      v = sext8((u32)v);
        else if (e->size == 2 && e->sign) v = sext16((u32)v);
        reg_write(&h->rf, e->rd, (u32)v);
    }

    h->lb_pending &= ~(1u << e->rd);
    e->valid = false;
}

bool hart_lb_enqueue(emulator_t *emu, u32 rd, u32 pa, u32 size, bool sign)
{
    hart_t *h = emu_hart(emu);
    int slot = -1;
    int i;

    if (rd == 0 || rd >= 32) {
        return false;
    }
    if (h->lb_pending & (1u << rd)) {
        return false;               /* 同一个 rd 还有一份没写回 */
    }

    for (i = 0; i < LB_ENTRIES; i++) {
        if (!h->lb[i].valid) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        /* 缓冲满: 先写回最早到期的一项, 腾一个位置 */
        slot = 0;
        for (i = 1; i < LB_ENTRIES; i++) {
            if (h->lb[i].delay < h->lb[slot].delay) slot = i;
        }
        lb_commit_read(emu, &h->lb[slot]);
    }

    h->lb[slot].addr  = pa;
    h->lb[slot].rd    = rd;
    h->lb[slot].size  = size;
    h->lb[slot].sign  = sign;
    h->lb[slot].delay = emu->lb_lag + sb_bank_skew(pa);
    h->lb[slot].valid = true;
    h->lb_pending |= (1u << rd);
    return true;
}

void hart_lb_tick(emulator_t *emu)
{
    hart_t *h = emu_hart(emu);
    int i;

    if (!emu->weak_mem || emu->lb_lag == 0) return;

    for (i = 0; i < LB_ENTRIES; i++) {
        if (!h->lb[i].valid) continue;
        if (h->lb[i].delay > 0) h->lb[i].delay--;
        if (h->lb[i].delay == 0) lb_commit_read(emu, &h->lb[i]);
    }
}

void hart_lb_drain(emulator_t *emu)
{
    hart_t *h = emu_hart(emu);
    int i;

    for (i = 0; i < LB_ENTRIES; i++) {
        if (h->lb[i].valid) lb_commit_read(emu, &h->lb[i]);
    }
}

bool hart_lb_pending(const emulator_t *emu)
{
    return emu_hart_c(emu)->lb_pending != 0u;
}

/* ===================== v0.20 fence 谓词 =====================

   v0.18/v0.19 的 fence 是"全刷": 写缓冲全部提交、读缓冲全部排空。
   真实的 fence 带 pred/succ 两个 4 位掩码, 只约束指定类型的访存:

       fence rw, rw    // 全序 (最常用)
       fence w,  w     // 只要 store-store 顺序
       fence r,  r     // 只要 load-load 顺序
       fence rw, w     // load 和 store 都不能越过后面的 store

   这个模型没有独立的流水线, 在 fence 点一次性排空就够; 排空哪一侧
   由 pred 决定:
       pred 含 R/I → 之前的 load 先落定 (drain 读缓冲)
       pred 含 W/O → 之前的 store 先提交 (flush 写缓冲)

   succ 不改变动作 —— 它约束的是 fence 之后新发出的操作, 而我们
   在 fence 点就把该等的都等完了, 之后的操作天然排在后面。
   ========================================================== */

void hart_fence(emulator_t *emu, u32 pred, u32 succ)
{
    (void)succ;

    if (pred & (FENCE_I | FENCE_R)) {
        hart_lb_drain(emu);
    }
    if (pred & (FENCE_O | FENCE_W)) {
        hart_sb_flush(emu);
    }
}

bool hart_mem_store(emulator_t *emu, u32 pa, u64 value, u32 size)
{
    hart_t *h = emu_hart(emu);
    int i, slot = -1;

    /* SC 模型、MMIO、越界地址: 直接写 */
    if (!emu->weak_mem || pa + size > emu->mem.size) {
        bool ok;

        /*
         * v0.24: 普通 RAM 且缓存打开 → 走 L1。MMIO (UART/CLINT/PLIC)
         * 和越界地址不能缓存, 副作用必须直接落到设备上。
         */
        if (emu->cache_enabled && pa + size <= emu->mem.size) {
            ok = cache_store(emu, pa, value, size);
        } else {
            ok = mem_write_size(emu, pa, value, size);
        }
        if (ok) bus_write(emu, pa);     /* 别的 hart 的 LR 保留一起失效 */
        return ok;
    }

    /*
     * v0.25: 弱模型 + 缓存时, store 仍然先进入写缓冲; 延迟到期后
     * sb_commit 才把它提交进 L1。写缓冲管"何时可见", 缓存管"在哪里
     * 可见", 两层各管各的。
     */

    /* 已经有一项写同一地址同一宽度 → 覆盖, 重置延迟 */
    for (i = 0; i < SB_ENTRIES; i++) {
        if (h->sb[i].valid && h->sb[i].addr == pa &&
            h->sb[i].size == size) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        for (i = 0; i < SB_ENTRIES; i++) {
            if (!h->sb[i].valid) {
                slot = i;
                break;
            }
        }
    }
    if (slot < 0) {
        /* 缓冲满: 提交最早到期的一项, 腾出位置 */
        slot = 0;
        for (i = 1; i < SB_ENTRIES; i++) {
            if (h->sb[i].delay < h->sb[slot].delay) slot = i;
        }
        sb_commit(emu, h, &h->sb[slot]);
    }

    h->sb[slot].addr  = pa;
    h->sb[slot].value = value;
    h->sb[slot].size  = size;
    h->sb[slot].delay = emu->sb_lag + sb_bank_skew(pa);
    h->sb[slot].valid = true;
    return true;
}

bool hart_mem_load(emulator_t *emu, u32 pa, u64 *value, u32 size)
{
    hart_t *h = emu_hart(emu);
    int i;

    if (emu->weak_mem) {
        for (i = SB_ENTRIES - 1; i >= 0; i--) {
            if (h->sb[i].valid && h->sb[i].addr == pa &&
                h->sb[i].size == size) {
                *value = h->sb[i].value;
                return true;
            }
        }
    }

    /* v0.24: 普通 RAM 且缓存打开 → 走 L1（v0.25: 弱模型同样适用） */
    if (emu->cache_enabled && pa + size <= emu->mem.size) {
        return cache_load(emu, pa, value, size);
    }
    return mem_read_size(emu, pa, value, size);
}

/* =========================== 核心 =========================== */

/*
 * v0.19: 这条指令实际读/写的整数寄存器集合。
 *
 * 不能直接拿 inst->rs1/rs2/rd 三个字段拼 —— S/B/J/U 型里有些不用的
 * 字段位置放的是立即数, 直接拼会误停。这里按 opcode 只取真正用到的。
 */
static u32 inst_reg_mask(const decoded_inst_t *inst)
{
    u32 rs1 = 1u << (inst->rs1 & 0x1Fu);
    u32 rs2 = 1u << (inst->rs2 & 0x1Fu);
    u32 rd  = 1u << (inst->rd  & 0x1Fu);

    switch (inst->opcode) {
    case OP_LUI:
    case OP_AUIPC:
    case OP_JAL:
        return rd;
    case OP_JALR:
        return rs1 | rd;
    case OP_BRANCH:
    case OP_STORE:
    case OP_STORE_FP:           /* 浮点 store 的地址还是整数寄存器 */
        return rs1 | rs2;
    case OP_LOAD:
    case OP_LOAD_FP:            /* 浮点 load 的地址是整数寄存器 */
        return rs1 | rd;
    case OP_ALU:
        return rs1 | rs2 | rd;
    case OP_ALUI:
        return rs1 | rd;
    case OP_AMO:                /* LR/SC/AMO: rs1 地址, rs2 源, rd 目标 */
        return rs1 | rs2 | rd;
    case OP_FENCE:
        return 0;
    case OP_SYSTEM:             /* CSR 指令读写整数寄存器, ecall 等字段为 0 */
        return rs1 | rd;
    default:
        return 0;               /* FP/FMA 只碰浮点寄存器 */
    }
}

/* ===================== v0.21 Zbb 基本位操作 ===================== */

static u32 zbb_clz(u32 x)
{
    return x ? (u32)__builtin_clz(x) : 32u;
}

static u32 zbb_ctz(u32 x)
{
    return x ? (u32)__builtin_ctz(x) : 32u;
}

static u32 zbb_cpop(u32 x)
{
    return (u32)__builtin_popcount(x);
}

/* orc.b: 每个字节非零就置成 0xFF */
static u32 zbb_orc_b(u32 x)
{
    u32 r = 0;
    int i;

    for (i = 0; i < 4; i++) {
        if (((x >> (i * 8)) & 0xFFu) != 0) {
            r |= 0xFFu << (i * 8);
        }
    }
    return r;
}

/* rev8: 字节序反转 */
static u32 zbb_rev8(u32 x)
{
    return ((x & 0x000000FFu) << 24) |
           ((x & 0x0000FF00u) << 8)  |
           ((x & 0x00FF0000u) >> 8)  |
           ((x & 0xFF000000u) >> 24);
}

bool execute(emulator_t *emu, decoded_inst_t *inst)
{
    hart_t *h   = emu_hart(emu);
    u32 pc      = h->rf.pc;
    u32 ilen    = inst->len ? inst->len : 4u;   /* 压缩指令是 2 字节 */
    u32 next_pc = pc + ilen;       /* 默认顺序执行 */
    u32 rs1_val;
    u32 rs2_val;

    /*
     * v0.19 记分牌停等: 有 load 还没写回时, 依赖它的指令原地等。
     * PC 不动, 下一条指令也不取 —— 等价于流水线 stall。
     * 写同一个 rd 的指令同样要等, 否则迟到的写回会覆盖新值。
     */
    if (h->lb_pending != 0 && (inst_reg_mask(inst) & h->lb_pending) != 0) {
        return true;
    }

    rs1_val = reg_read(&h->rf, inst->rs1);
    rs2_val = reg_read(&h->rf, inst->rs2);
    u32 result  = 0;
    u32 addr = 0;
    u32 pa   = 0;
    int  xrc;
    u32 b32;
    u64 lv;
    bool ok;
    u32 fault_cause = EXC_LOAD_ACCESS;   /* goto except 时带上的异常码 */

    switch (inst->opcode) {

    /* ===================== ALU (R-type) ===================== */
    case OP_ALU:
        /* funct7 = 0x01: RV32M 乘除法 */
        if (inst->funct7 == 0x01) {
            switch (inst->funct3) {
            case 0:  /* MUL: 低 32 位 */
                result = rs1_val * rs2_val;
                break;
            case 1:  /* MULH: 有符号 × 有符号, 高 32 位 */
                result = (u32)(((s64)(s32)rs1_val * (s64)(s32)rs2_val) >> 32);
                break;
            case 2:  /* MULHSU: 有符号 × 无符号, 高 32 位 */
                result = (u32)(((s64)(s32)rs1_val * (s64)(u64)rs2_val) >> 32);
                break;
            case 3:  /* MULHU: 无符号 × 无符号, 高 32 位 */
                result = (u32)(((u64)rs1_val * (u64)rs2_val) >> 32);
                break;
            case 4:  /* DIV */
                result = rv_div(rs1_val, rs2_val);
                break;
            case 5:  /* DIVU */
                result = rv_divu(rs1_val, rs2_val);
                break;
            case 6:  /* REM */
                result = rv_rem(rs1_val, rs2_val);
                break;
            case 7:  /* REMU */
                result = rv_remu(rs1_val, rs2_val);
                break;
            default:
                goto unknown;
            }
            reg_write(&h->rf, inst->rd, result);
            break;
        }

        /* v0.21 Zbb: funct7 是主分类, 先处理不与 RV32I 重叠的几组 */
        if (inst->funct7 == 0x05u) {
            switch (inst->funct3) {
            case 4:  /* MIN */
                result = ((s32)rs1_val < (s32)rs2_val) ? rs1_val : rs2_val;
                break;
            case 5:  /* MINU */
                result = (rs1_val < rs2_val) ? rs1_val : rs2_val;
                break;
            case 6:  /* MAX */
                result = ((s32)rs1_val > (s32)rs2_val) ? rs1_val : rs2_val;
                break;
            case 7:  /* MAXU */
                result = (rs1_val > rs2_val) ? rs1_val : rs2_val;
                break;
            default:
                goto unknown;
            }
            reg_write(&h->rf, inst->rd, result);
            break;
        }

        if (inst->funct7 == 0x30u &&
            (inst->funct3 == 1u || inst->funct3 == 5u)) {
            u32 sh = rs2_val & 0x1Fu;

            if (inst->funct3 == 1u) {
                result = (rs1_val << sh) | (rs1_val >> ((32u - sh) & 0x1Fu));
            } else {
                result = (rs1_val >> sh) | (rs1_val << ((32u - sh) & 0x1Fu));
            }
            reg_write(&h->rf, inst->rd, result);
            break;
        }

        if (inst->funct7 == 0x04u && inst->funct3 == 4u) {
            result = rs1_val & 0xFFFFu;         /* ZEXT.H */
            reg_write(&h->rf, inst->rd, result);
            break;
        }

        switch (inst->funct3) {
        case F3_ADDSUB: /* ADD 或 SUB */
            result = (inst->funct7 == 0x20)
                     ? rs1_val - rs2_val               /* SUB  */
                     : rs1_val + rs2_val;              /* ADD  */
            break;
        case F3_SLL:    /* SLL: shift left logical */
            result = rs1_val << (rs2_val & 0x1F);
            break;
        case F3_SLT:    /* SLT: set less than (signed) */
            result = ((s32)rs1_val < (s32)rs2_val) ? 1 : 0;
            break;
        case F3_SLTU:   /* SLTU: set less than (unsigned) */
            result = (rs1_val < rs2_val) ? 1 : 0;
            break;
        case F3_XOR:
            result = (inst->funct7 == 0x20)
                     ? ~(rs1_val ^ rs2_val)            /* XNOR */
                     : (rs1_val ^ rs2_val);
            break;
        case F3_SRLSRA: /* SRL 或 SRA */
            result = (inst->funct7 == 0x20)
                     ? (u32)((s32)rs1_val >> (rs2_val & 0x1F))  /* SRA */
                     : rs1_val >> (rs2_val & 0x1F);             /* SRL */
            break;
        case F3_OR:
            result = (inst->funct7 == 0x20)
                     ? (rs1_val | ~rs2_val)            /* ORN */
                     : (rs1_val | rs2_val);
            break;
        case F3_AND:
            result = (inst->funct7 == 0x20)
                     ? (rs1_val & ~rs2_val)            /* ANDN */
                     : (rs1_val & rs2_val);
            break;
        default:
            goto unknown;
        }
        reg_write(&h->rf, inst->rd, result);
        break;

    /* ===================== ALU immediate (I-type) ===================== */
    case OP_ALUI:
        switch (inst->funct3) {
        case F3_ADDSUB: /* ADDI */
            result = rs1_val + inst->imm;
            break;
        case F3_SLL:    /* SLLI, 或 v0.21 的 clz/ctz/cpop/sext.* */
            if (inst->funct7 == 0x30u) {
                switch (inst->rs2) {
                case 0: result = zbb_clz(rs1_val); break;
                case 1: result = zbb_ctz(rs1_val); break;
                case 2: result = zbb_cpop(rs1_val); break;
                case 4: result = sext8(rs1_val & 0xFFu);    /* SEXT.B */
                    break;
                case 5: result = sext16(rs1_val & 0xFFFFu); /* SEXT.H */
                    break;
                default: goto unknown;
                }
            } else {
                result = rs1_val << (inst->imm & 0x1F);
            }
            break;
        case F3_SLT:    /* SLTI */
            result = ((s32)rs1_val < (s32)inst->imm) ? 1 : 0;
            break;
        case F3_SLTU:   /* SLTIU */
            result = (rs1_val < (u32)inst->imm) ? 1 : 0;
            break;
        case F3_XOR:    /* XORI */
            result = rs1_val ^ inst->imm;
            break;
        case F3_SRLSRA: /* SRLI/SRAI, 或 v0.21 的 orc.b / rev8 */
            if (inst->funct7 == 0x14u && inst->rs2 == 7u) {
                result = zbb_orc_b(rs1_val);
            } else if (inst->funct7 == 0x35u && inst->rs2 == 0u) {
                result = zbb_rev8(rs1_val);
            } else {
                result = (inst->funct7 == 0x20)
                         ? (u32)((s32)rs1_val >> (inst->imm & 0x1F))  /* SRAI */
                         : rs1_val >> (inst->imm & 0x1F);             /* SRLI */
            }
            break;
        case F3_OR:     /* ORI */
            result = rs1_val | inst->imm;
            break;
        case F3_AND:    /* ANDI */
            result = rs1_val & inst->imm;
            break;
        default:
            goto unknown;
        }
        reg_write(&h->rf, inst->rd, result);
        break;

    /* ===================== LOAD ===================== */
    case OP_LOAD:
        addr = rs1_val + inst->imm;

        /* 对齐检查: 半字必须 2 字节对齐, 字必须 4 字节对齐 */
        if ((inst->funct3 == F3_LH || inst->funct3 == F3_LHU) && (addr & 1u)) {
            fault_cause = EXC_LOAD_MISALIGNED;
            goto except;
        }
        if (inst->funct3 == F3_LW && (addr & 3u)) {
            fault_cause = EXC_LOAD_MISALIGNED;
            goto except;
        }

        /*
         * v0.4: 先翻译再访存。
         * U 态走 satp 页表, M 态直通 —— 翻译函数内部区分。
         * 页表错误按 13 (load page fault) 报, mtval 是虚拟地址。
         */
        xrc = mmu_translate(emu, addr, ACC_LOAD, &pa);
        if (xrc != 0) {
            fault_cause = xrc;
            goto except;
        }

        /* v0.22: PMP 检查物理地址 (翻译之后、真正访存之前) */
        {
            u32 acc_sz = (inst->funct3 == F3_LB || inst->funct3 == F3_LBU) ? 1u :
                         (inst->funct3 == F3_LH || inst->funct3 == F3_LHU) ? 2u : 4u;
            if (!pmp_check(&h->csr, h->priv, pa, acc_sz, ACC_LOAD)) {
                fault_cause = EXC_LOAD_ACCESS;
                goto except;
            }
        }

        /*
         * v0.14 PLIC: 优先级 / pending / enable / threshold / claim。
         * 注意 claim 读有副作用 —— 读一次就领走一条中断, 所以
         * 只允许 32 位 load 走到这里。
         */
        if (inst->funct3 == F3_LW &&
            plic_mmio_read(&emu->plic, pa, &b32)) {
            reg_write(&h->rf, inst->rd, b32);
            break;
        }

        /* 虚拟设备门铃: 读回 0 (写才是触发) */
        if (inst->funct3 == F3_LW && pa == PLIC_DEV_DOORBELL) {
            reg_write(&h->rf, inst->rd, 0);
            break;
        }

        /* 虚拟电平设备: 读回当前线电平 (v0.17) */
        if (inst->funct3 == F3_LW && pa == PLIC_DEV_LEVEL) {
            reg_write(&h->rf, inst->rd, emu->plic.level);
            break;
        }

        /*
         * v0.13 CLINT msip: 每个 hart 一个 32 位寄存器, bit0 = 软件中断
         * pending。读它就是读电平, 清零要靠写 0。
         */
        if (inst->funct3 == F3_LW &&
            pa >= CLINT_MSIP_BASE && pa < CLINT_MSIP_END) {
            u32 who = (pa - CLINT_MSIP_BASE) / 4u;
            reg_write(&h->rf, inst->rd,
                      (who < emu->nharts) ? emu->harts[who].msip : 0u);
            break;
        }

        /* 简化版 CLINT: mtime 全机器共享, 低/高 32 位分开读 */
        if (inst->funct3 == F3_LW && pa == CLINT_MTIME_LO) {
            reg_write(&h->rf, inst->rd, (u32)(emu->mtime & 0xFFFFFFFFu));
            break;
        }
        if (inst->funct3 == F3_LW && pa == CLINT_MTIME_HI) {
            reg_write(&h->rf, inst->rd, (u32)(emu->mtime >> 32));
            break;
        }

        /*
         * v0.19: 弱模型 + 打开 load buffering 时, 普通整数 load 进读
         * 缓冲, 延迟写回。MMIO (地址在 RAM 之外) 和 x0 目标不进缓冲。
         * 记分牌已经在 execute 入口挡住了同一个 rd 的重复发射。
         */
        if (emu->weak_mem && emu->lb_lag > 0 && inst->rd != 0 &&
            pa + 4u <= emu->mem.size) {
            bool queued = false;

            switch (inst->funct3) {
            case F3_LB:  queued = hart_lb_enqueue(emu, inst->rd, pa, 1, true);  break;
            case F3_LH:  queued = hart_lb_enqueue(emu, inst->rd, pa, 2, true);  break;
            case F3_LW:  queued = hart_lb_enqueue(emu, inst->rd, pa, 4, false); break;
            case F3_LBU: queued = hart_lb_enqueue(emu, inst->rd, pa, 1, false); break;
            case F3_LHU: queued = hart_lb_enqueue(emu, inst->rd, pa, 2, false); break;
            default:     break;
            }
            if (queued) {
                break;              /* 值在 hart_lb_tick 里写回 */
            }
        }

        switch (inst->funct3) {
        case F3_LB:   /* LB:  byte, sign-extend */
            if (!hart_mem_load(emu, pa, &lv, 1)) goto except;
            result = sext8((u32)lv);
            break;
        case F3_LH:   /* LH:  halfword, sign-extend */
            if (!hart_mem_load(emu, pa, &lv, 2)) goto except;
            result = sext16((u32)lv);
            break;
        case F3_LW:   /* LW:  word */
            if (!hart_mem_load(emu, pa, &lv, 4)) goto except;
            result = (u32)lv;
            break;
        case F3_LBU:  /* LBU: byte, zero-extend */
            if (!hart_mem_load(emu, pa, &lv, 1)) goto except;
            result = (u32)lv & 0xFFu;
            break;
        case F3_LHU:  /* LHU: halfword, zero-extend */
            if (!hart_mem_load(emu, pa, &lv, 2)) goto except;
            result = (u32)lv & 0xFFFFu;
            break;
        default:
            goto unknown;
        }
        reg_write(&h->rf, inst->rd, result);
        break;

    /* ===================== FLW / FLD (v0.8 / v0.9) ===================== */
    case OP_LOAD_FP:
        /* v0.11: FS=Off 时浮点 load/store 也是非法指令 */
        if (!csr_fpu_enabled(&h->csr)) {
            fault_cause = EXC_ILLEGAL_INST;
            goto except;
        }
        addr = rs1_val + inst->imm;

        if (inst->funct3 == 2u) {           /* FLW: 4 字节对齐, NaN-box */
            if (addr & 3u) {
                fault_cause = EXC_LOAD_MISALIGNED;
                goto except;
            }
            xrc = mmu_translate(emu, addr, ACC_LOAD, &pa);
            if (xrc != 0) {
                fault_cause = xrc;
                goto except;
            }
            if (!pmp_check(&h->csr, h->priv, pa, 4, ACC_LOAD)) {
                fault_cause = EXC_LOAD_ACCESS;
                goto except;
            }
            if (!hart_mem_load(emu, pa, &lv, 4)) {
                fault_cause = EXC_LOAD_ACCESS;
                goto except;
            }
            h->rf.fregs[inst->rd] = fp32_box((u32)lv);
            csr_fpu_dirty(&h->csr);
            break;
        }

        if (inst->funct3 == 3u) {           /* FLD: 8 字节对齐 */
            if (addr & 7u) {
                fault_cause = EXC_LOAD_MISALIGNED;
                goto except;
            }
            xrc = mmu_translate(emu, addr, ACC_LOAD, &pa);
            if (xrc != 0) {
                fault_cause = xrc;
                goto except;
            }
            if (!pmp_check(&h->csr, h->priv, pa, 8, ACC_LOAD)) {
                fault_cause = EXC_LOAD_ACCESS;
                goto except;
            }
            if (!hart_mem_load(emu, pa, &h->rf.fregs[inst->rd], 8)) {
                fault_cause = EXC_LOAD_ACCESS;
                goto except;
            }
            csr_fpu_dirty(&h->csr);
            break;
        }

        goto unknown;

    /* ===================== STORE ===================== */
    case OP_STORE:
        addr = rs1_val + inst->imm;

        if (inst->funct3 == F3_SH && (addr & 1u)) {
            fault_cause = EXC_STORE_MISALIGNED;
            goto except;
        }
        if (inst->funct3 == F3_SW && (addr & 3u)) {
            fault_cause = EXC_STORE_MISALIGNED;
            goto except;
        }

        /* v0.4: 写也要先翻译, 失败按 15 (store page fault) 报 */
        xrc = mmu_translate(emu, addr, ACC_STORE, &pa);
        if (xrc != 0) {
            fault_cause = xrc;
            goto except;
        }

        /* v0.22: PMP 检查物理地址 (写) */
        {
            u32 acc_sz = (inst->funct3 == F3_SB) ? 1u :
                         (inst->funct3 == F3_SH) ? 2u : 4u;
            if (!pmp_check(&h->csr, h->priv, pa, acc_sz, ACC_STORE)) {
                fault_cause = EXC_STORE_ACCESS;
                goto except;
            }
        }

        /*
         * v0.14 PLIC: 写优先级 / enable / threshold, 以及写 claim =
         * complete。同样只接 32 位 store。
         */
        if (inst->funct3 == F3_SW &&
            plic_mmio_write(&emu->plic, pa, rs2_val)) {
            break;
        }

        /*
         * 虚拟设备: 往门铃寄存器写 1 到 bit n = 设备 n 触发一次中断。
         * 这是整个中断链路的起点 —— 真实平台上换成 UART/网卡的寄存器。
         */
        if (inst->funct3 == F3_SW &&
            plic_device_write(&emu->plic, pa, rs2_val)) {
            break;
        }

        /*
         * v0.26: 虚拟 DMA 设备。先写目标地址, 再写数据触发传输。
         * 设备直接改内存, 不经过任何 hart 的 L1 —— 这正是 CPU
         * 缓存里留下旧值的来源, demo 用 cbo.inval 把它扔掉。
         */
        if (inst->funct3 == F3_SW && pa == PLIC_DEV_DMA_ADDR) {
            emu->dma_addr = rs2_val;
            break;
        }
        if (inst->funct3 == F3_SW && pa == PLIC_DEV_DMA_DATA) {
            if (!memory_write32(&emu->mem, emu->dma_addr, rs2_val)) {
                fault_cause = EXC_STORE_ACCESS;
                goto except;
            }
            break;
        }

        /*
         * v0.13 CLINT msip: 写 1 = 给目标核发软件中断, 写 0 = 撤销。
         * 目标核可以是自己, 也可以是别的核 —— 这就是 IPI 的底层机制。
         * 同时更新目标核的 mip.MSIP, 软件紧接着读 mip 能看到一致的值。
         */
        if (inst->funct3 == F3_SW &&
            pa >= CLINT_MSIP_BASE && pa < CLINT_MSIP_END) {
            u32 who = (pa - CLINT_MSIP_BASE) / 4u;
            if (who < emu->nharts) {
                hart_t *o = &emu->harts[who];
                o->msip = rs2_val & 1u;
                if (o->msip) {
                    o->csr.mip |= MIP_MSIP;
                } else {
                    o->csr.mip &= ~MIP_MSIP;
                }
            }
            break;
        }

        /*
         * 简化版 CLINT: 每个 hart 一个 64 位 mtimecmp, 相邻两个相隔
         * 8 字节。写哪个 hart 的比较值由地址决定, 不一定是当前 hart。
         */
        if (inst->funct3 == F3_SW &&
            pa >= CLINT_MTIMECMP_BASE &&
            pa <  CLINT_MTIMECMP_BASE + 8u * MAX_HARTS) {
            u32 off  = pa - CLINT_MTIMECMP_BASE;
            u32 who  = off / 8u;
            u64 cur  = emu->harts[who].mtimecmp;

            if ((off & 4u) == 0) {
                cur = (cur & 0xFFFFFFFF00000000ULL) | rs2_val;
            } else {
                cur = (cur & 0x00000000FFFFFFFFULL) | ((u64)rs2_val << 32);
            }
            emu->harts[who].mtimecmp = cur;
            break;
        }

        switch (inst->funct3) {
        case F3_SB:   /* SB: store byte */
            ok = hart_mem_store(emu, pa, rs2_val & 0xFFu, 1);
            break;
        case F3_SH:   /* SH: store halfword */
            ok = hart_mem_store(emu, pa, rs2_val & 0xFFFFu, 2);
            break;
        case F3_SW:   /* SW: store word */
            ok = hart_mem_store(emu, pa, rs2_val, 4);
            break;
        default:
            goto unknown;
        }
        if (!ok) {
            fault_cause = EXC_STORE_ACCESS;
            goto except;
        }
        /* 写缓冲提交时会通知 LR 保留失效 (SC 模型下就是现在) */
        break;

    /* ===================== FSW / FSD (v0.8 / v0.9) ===================== */
    case OP_STORE_FP:
        if (!csr_fpu_enabled(&h->csr)) {
            fault_cause = EXC_ILLEGAL_INST;
            goto except;
        }
        addr = rs1_val + inst->imm;

        if (inst->funct3 == 2u) {           /* FSW: 只写低 32 位 */
            if (addr & 3u) {
                fault_cause = EXC_STORE_MISALIGNED;
                goto except;
            }
            xrc = mmu_translate(emu, addr, ACC_STORE, &pa);
            if (xrc != 0) {
                fault_cause = xrc;
                goto except;
            }
            if (!pmp_check(&h->csr, h->priv, pa, 4, ACC_STORE)) {
                fault_cause = EXC_STORE_ACCESS;
                goto except;
            }
            if (!hart_mem_store(emu, pa, (u32)h->rf.fregs[inst->rs2], 4)) {
                fault_cause = EXC_STORE_ACCESS;
                goto except;
            }
            csr_fpu_dirty(&h->csr);
            break;
        }

        if (inst->funct3 == 3u) {           /* FSD: 8 字节对齐, 写满 64 位 */
            if (addr & 7u) {
                fault_cause = EXC_STORE_MISALIGNED;
                goto except;
            }
            xrc = mmu_translate(emu, addr, ACC_STORE, &pa);
            if (xrc != 0) {
                fault_cause = xrc;
                goto except;
            }
            if (!pmp_check(&h->csr, h->priv, pa, 8, ACC_STORE)) {
                fault_cause = EXC_STORE_ACCESS;
                goto except;
            }
            if (!hart_mem_store(emu, pa, h->rf.fregs[inst->rs2], 8)) {
                fault_cause = EXC_STORE_ACCESS;
                goto except;
            }
            csr_fpu_dirty(&h->csr);
            break;
        }

        goto unknown;

    /* ============== RV32F / RV32D 浮点运算 + 融合乘加 (v0.8 / v0.9 / v0.10) ============== */
    case OP_FMADD:
    case OP_FMSUB:
    case OP_FNMSUB:
    case OP_FNMADD:
    case OP_FP:
        if (!csr_fpu_enabled(&h->csr)) {
            fault_cause = EXC_ILLEGAL_INST;
            goto except;
        }
        if (!fpu_execute(emu, inst)) {
            goto unknown;
        }
        csr_fpu_dirty(&h->csr);
        break;

    /* ===================== RV32A 原子指令 =====================
     *
     * 编码: funct5[31:27] | rs2 | rs1 | funct3=010(.W) | rd | 0101111
     *   LR.W   funct5=00010  读并建立保留集
     *   SC.W   funct5=00011  保留集有效时写入, rd=0 成功 / rd=1 失败
     *   AMO*.W funct5=其余   读-改-写, rd=旧值
     *
     * 单 hart 模拟器用一个 (valid, addr) 表示保留集; 任何命中该地址的
     * store / AMO / SC 都会让它失效。这已经能覆盖 LR/SC 的语义:
     * 中间被别的写打断, SC 就必须失败。
     */
    case OP_AMO:
    {
        u8 f5 = (u8)(inst->funct7 >> 2);
        u32 newval;

        if (inst->funct3 != 2) {        /* 只实现 .W */
            goto unknown;
        }

        /*
         * v0.18: 原子操作必须看到全局最新的值, 所以先把所有 hart 的
         * 写缓冲刷掉。真实硬件用总线锁/缓存一致性协议达到同样的效果,
         * 这里是显式的、保守的实现。
         */
        hart_sb_flush_all(emu);
        hart_lb_drain(emu);         /* v0.19: 原子操作读全局最新值 */

        addr = rs1_val;
        if (addr & 3u) {
            fault_cause = (f5 == 0x02) ? EXC_LOAD_MISALIGNED
                                       : EXC_STORE_MISALIGNED;
            goto except;
        }

        /* LR.W: 读 + 建立保留 */
        if (f5 == 0x02) {
            xrc = mmu_translate(emu, addr, ACC_LOAD, &pa);
            if (xrc != 0) {
                fault_cause = xrc;
                goto except;
            }
            if (!pmp_check(&h->csr, h->priv, pa, 4, ACC_LOAD)) {
                fault_cause = EXC_LOAD_ACCESS;
                goto except;
            }
            if (!data_read32(emu, pa, &b32)) {
                fault_cause = EXC_LOAD_ACCESS;
                goto except;
            }
            h->reservation_valid = 1;
            h->reservation_addr  = pa;
            reg_write(&h->rf, inst->rd, b32);
            break;
        }

        /* SC.W: 保留有效才写 */
        if (f5 == 0x03) {
            xrc = mmu_translate(emu, addr, ACC_STORE, &pa);
            if (xrc != 0) {
                fault_cause = xrc;
                goto except;
            }
            if (!pmp_check(&h->csr, h->priv, pa, 4, ACC_STORE)) {
                fault_cause = EXC_STORE_ACCESS;
                goto except;
            }
            if (h->reservation_valid && h->reservation_addr == pa) {
                if (!data_write32(emu, pa, rs2_val)) {
                    fault_cause = EXC_STORE_ACCESS;
                    goto except;
                }
                reg_write(&h->rf, inst->rd, 0);
            } else {
                reg_write(&h->rf, inst->rd, 1);
            }
            h->reservation_valid = 0;
            break;
        }

        /* AMO*.W: 读-改-写 */
        xrc = mmu_translate(emu, addr, ACC_STORE, &pa);
        if (xrc != 0) {
            fault_cause = xrc;
            goto except;
        }
        /* AMO 按规范用 store 权限检查 PMP */
        if (!pmp_check(&h->csr, h->priv, pa, 4, ACC_STORE)) {
            fault_cause = EXC_STORE_ACCESS;
            goto except;
        }
        if (!data_read32(emu, pa, &b32)) {
            fault_cause = EXC_STORE_ACCESS;
            goto except;
        }

        switch (f5) {
        case 0x00: newval = b32 + rs2_val; break;                       /* amoadd  */
        case 0x01: newval = rs2_val; break;                             /* amoswap */
        case 0x04: newval = b32 ^ rs2_val; break;                       /* amoxor  */
        case 0x08: newval = b32 | rs2_val; break;                       /* amoor   */
        case 0x0C: newval = b32 & rs2_val; break;                       /* amoand  */
        case 0x10: newval = ((s32)b32 < (s32)rs2_val) ? b32 : rs2_val;  /* amomin  */
                   break;
        case 0x14: newval = ((s32)b32 > (s32)rs2_val) ? b32 : rs2_val;  /* amomax  */
                   break;
        case 0x18: newval = (b32 < rs2_val) ? b32 : rs2_val;            /* amominu */
                   break;
        case 0x1C: newval = (b32 > rs2_val) ? b32 : rs2_val;            /* amomaxu */
                   break;
        default:
            goto unknown;
        }

        if (!data_write32(emu, pa, newval)) {
            fault_cause = EXC_STORE_ACCESS;
            goto except;
        }
        reg_write(&h->rf, inst->rd, b32);
        break;
    }

    /* ===================== BRANCH ===================== */
    case OP_BRANCH:
    {
        bool taken = false;
        switch (inst->funct3) {
        case F3_BEQ:  taken = (rs1_val == rs2_val);             break;
        case F3_BNE:  taken = (rs1_val != rs2_val);             break;
        case F3_BLT:  taken = ((s32)rs1_val <  (s32)rs2_val);  break;
        case F3_BGE:  taken = ((s32)rs1_val >= (s32)rs2_val);  break;
        case F3_BLTU: taken = (rs1_val <  rs2_val);             break;
        case F3_BGEU: taken = (rs1_val >= rs2_val);             break;
        default:      goto unknown;
        }
        if (taken) next_pc = pc + inst->imm;  /* 跳转 */
        /* 不跳转则 next_pc 保持 pc+ilen */
        break;
    }

    /* ===================== JAL ===================== */
    case OP_JAL:
        reg_write(&h->rf, inst->rd, pc + ilen);   /* 链接 */
        next_pc = pc + inst->imm;                    /* 跳转 */
        break;

    /* ===================== JALR ===================== */
    case OP_JALR:
        result  = pc + ilen;
        next_pc = (rs1_val + inst->imm) & ~1u;    /* 最低位清零 */
        reg_write(&h->rf, inst->rd, result);     /* 链接 */
        break;

    /* ===================== LUI ===================== */
    case OP_LUI:
        reg_write(&h->rf, inst->rd, inst->imm);
        break;

    /* ===================== AUIPC ===================== */
    case OP_AUIPC:
        reg_write(&h->rf, inst->rd, pc + inst->imm);
        break;

    /* ===================== SYSTEM ===================== */
    case OP_SYSTEM:
        /*
         * v0.18: 进出 trap 时把本 hart 的写缓冲刷掉。真实硬件不保证
         * trap 会清写缓冲, 但模拟器里的 ecall/write 要读刚写过的
         * 字符串, 不刷会读到旧值 —— 这里选一个对上层透明的约定:
         * trap 边界 = 本 hart 的写全部提交。
         */
        hart_sb_flush(emu);
        hart_lb_drain(emu);         /* v0.19: trap 边界两侧现场一致 */
        /*
         * ecall / ebreak / mret 的 funct3 都是 0, 不能用 funct3 区分,
         * 必须按整条指令的值判断。早期只有 ecall 时按 funct3 判断没问题,
         * 加了 mret 之后 mret 会被误当成 ecall, 一路又陷回 handler。
         */
        if (inst->raw == 0x30200073) {
            /* MRET: 从 M 态 trap handler 返回。S/U 态执行它属于非法指令 */
            if (h->priv != PRIV_M) {
                fault_cause = EXC_ILLEGAL_INST;
                goto except;
            }
            next_pc = trap_mret(emu);
        } else if (inst->raw == 0x10200073) {
            /*
             * SRET (v0.5): 从 S 态 trap handler 返回。
             * S 和 M 都可以执行; U 态执行按非法指令处理。
             */
            if (h->priv < PRIV_S) {
                fault_cause = EXC_ILLEGAL_INST;
                goto except;
            }
            next_pc = trap_sret(emu);
        } else if ((inst->raw & 0xFE007FFFu) == 0x12000073u) {
            /*
             * SFENCE.VMA (v0.4, v0.23 接入 TLB)。
             *
             * rs1 = 地址, rs2 = ASID; 两个都是 x0 时全刷。
             * 真实 CPU 上它是 M/S 态指令, U 态执行会陷非法指令。
             *
             * 触发 sfence 之前先把本 hart 的写/读缓冲处理掉:
             * 软件刚改完页表就发 sfence 是标准用法, 如果那条 store
             * 还躺在写缓冲里, TLB 失效之后重走页表会读到旧 PTE。
             */
            if (h->priv < PRIV_S) {
                fault_cause = EXC_ILLEGAL_INST;
                goto except;
            }
            hart_sb_flush(emu);
            hart_lb_drain(emu);
            mmu_sfence(emu,
                       inst->rs1 != 0, rs1_val,
                       inst->rs2 != 0, rs2_val);
        } else if (inst->raw == 0x00000073) {       /* ECALL */
            /*
             * v0.3: 如果程序装了 trap handler (mtvec != 0), ecall 就是
             * 一条纯异常的 ecall —— 进 handler, 由软件决定怎么处理。
             * 没装 handler 时保持 v0.2 的"宿主系统调用"约定 (exit/write),
             * 这样旧的 demo 不用改。
             */
            if (h->csr.mtvec != 0 || h->csr.stvec != 0) {
                /*
                 * v0.4/v0.5: ecall 的 cause 取决于来源特权级
                 *   M 态 → 11, S 态 → 9, U 态 → 8
                 * 如果 medeleg 对应位置 1, trap_raise 会把它转给 S 态。
                 */
                u32 cause = (h->priv == PRIV_M) ? EXC_ECALL_M
                          : (h->priv == PRIV_S) ? EXC_ECALL_S : EXC_ECALL_U;
                if (!trap_raise(emu, cause, 0, pc)) {
                    h->state = EMU_EXCEPTION;
                    return false;
                }
                return true;        /* pc 已经被 trap_raise 改到 mtvec */
            }

            /*
             * 没装 handler 时只有 M 态还能用宿主系统调用;
             * U 态裸跑没有意义 (没有内核可陷), 当未处理异常。
             */
            if (h->priv != PRIV_M) {
                printf("[EXEC] ecall from U-mode without handler at pc=0x%08X\n", pc);
                h->state = EMU_EXCEPTION;
                return false;
            }

            /*
             * 系统调用约定 (接近 RISC-V Linux ABI):
             *   a7 = 调用号, a0-a2 = 参数, 返回值写回 a0
             *     0 / 93  exit(a0)
             *     64      write(fd, buf, len) → 直接输出到终端
             * a7=0 是为了兼容早期自测里"ecall 直接停机"的写法。
             */
            u32 a0 = reg_read(&h->rf, 10);
            u32 a1 = reg_read(&h->rf, 11);
            u32 a2 = reg_read(&h->rf, 12);
            u32 a7 = reg_read(&h->rf, 17);

            switch (a7) {
            case 0:
            case 93: {
                h->state     = EMU_HALTED;
                emu->exit_code = a0;
                printf("[SYSTEM] exit(%u)\n", a0);
                break;
            }

            case 64: {  /* write: a0=fd, a1=buf, a2=len */
                u32 i;
                u32 len = a2;

                if (len > 8192) len = 8192;   /* 防止一次打印半张内存 */
                for (i = 0; i < len; i++) {
                    u8 ch;
                    if (!memory_read8(&emu->mem, a1 + i, &ch)) {
                        break;
                    }
                    putchar(ch);
                }
                fflush(stdout);
                reg_write(&h->rf, 10, i);   /* 返回实际写出的字节数 */
                break;
            }

            default:
                printf("[SYSTEM] unknown syscall a7=%u (pc=0x%08X)\n", a7, pc);
                h->state = EMU_EXCEPTION;
                break;
            }
        } else if (inst->raw == 0x10500073) {       /* WFI (v0.15) */
            /*
             * 没有已使能的 pending 中断 → 停下等。它是一条"提示"指令,
             * 规范允许实现成空操作; 这里实现成真正的等待, 好让多核
             * demo 看到核在 WFI 里被 IPI/定时器唤醒。
             *
             * 有中断 pending 时 WFI 立即完成, 下一条指令边界就会
             * 进 trap, 所以这种情况下什么都不用做。
             */
            hart_lb_drain(emu);     /* v0.19: 停之前把在途 load 写回 */
            if (!trap_irq_pending(emu)) {
                h->waiting = true;
            }
        } else if (inst->raw == 0x00100073) {       /* EBREAK */
            if (h->csr.mtvec != 0) {
                if (!trap_raise(emu, EXC_BREAKPOINT, 0, pc)) {
                    h->state = EMU_EXCEPTION;
                    return false;
                }
                return true;
            }
            h->state     = EMU_HALTED;
            emu->exit_code = 0;
            printf("[SYSTEM] ebreak: halted\n");
        } else {
            /*
             * CSR 指令。CSR 地址在 imm 字段, 但 I 型立即数是符号扩展的,
             * 0xF14 (mhartid) 这类最高位为 1 的地址会变成 0xFFFFFF14,
             * 必须截回 12 位 —— 规范里 CSR 编号本来就只有 12 位。
             */
            u32 csr_addr = inst->imm & 0xFFFu;
            u32 csr_val, wdata;
            int csr_wr;

            /* v0.11: FS=Off 时 fflags/frm/fcsr 不可读写 */
            if ((csr_addr == CSR_FFLAGS || csr_addr == CSR_FRM ||
                 csr_addr == CSR_FCSR) &&
                !csr_fpu_enabled(&h->csr)) {
                fault_cause = EXC_ILLEGAL_INST;
                goto except;
            }

            /*
             * v0.5: 按 CSR 地址里的最低特权级判断, 不再一刀切要求 M。
             *   0x100 sstatus → S; 0x300 mstatus → M; 0x180 satp → S。
             * U 态访问 sstatus 仍然非法; S 态访问 mstatus 也非法。
             */
            if (!csr_priv_ok(h->priv, csr_addr)) {
                fault_cause = EXC_ILLEGAL_INST;
                goto except;
            }
            if (!csr_writable(csr_addr) &&
                (inst->funct3 == F3_CSRRW || inst->funct3 == F3_CSRRWI ||
                 rs1_val != 0)) {
                /* 只读 CSR: 写操作 (包括 rs1 != 0 的 set/clear) 非法 */
                fault_cause = EXC_ILLEGAL_INST;
                goto except;
            }

            ok  = true;
            csr_val = csr_read(&h->csr, csr_addr, &ok);
            if (!ok) {              /* 未知 CSR */
                fault_cause = EXC_ILLEGAL_INST;
                goto except;
            }

            switch (inst->funct3) {
            case F3_CSRRW:   /* CSRRW: rd=old_csr, csr=rs1 */
                wdata = rs1_val;
                break;
            case F3_CSRRS:   /* CSRRS: rd=old_csr, csr=old|rs1 */
                wdata = csr_val | rs1_val;
                break;
            case F3_CSRRC:   /* CSRRC: rd=old_csr, csr=old&~rs1 */
                wdata = csr_val & ~rs1_val;
                break;
            case F3_CSRRWI:  /* CSRRWI: rd=old_csr, csr=uimm (inst->rs1 即 zimm[4:0]) */
                wdata = inst->rs1;
                break;
            case F3_CSRRSI:  /* CSRRSI: rd=old_csr, csr=old|uimm */
                wdata = csr_val | inst->rs1;
                break;
            case F3_CSRRCI:  /* CSRRCI: rd=old_csr, csr=old&~uimm */
                wdata = csr_val & ~inst->rs1;
                break;
            default:
                goto unknown;
            }

            /*
             * 这条指令到底写不写 CSR?
             *   CSRRW/CSRRWI 一定写;
             *   CSRRS/CSRRC/CSRRSI/CSRRCI 在源操作数为 0 时只是读。
             *
             * 纯读不能再走 csr_write —— 写只读 CSR (比如 mhartid) 会
             * 返回失败, 被当成非法指令, 这正是 v0.12 第一次跑多 hart
             * 自测时踩到的坑。
             */
            csr_wr = (inst->funct3 == F3_CSRRW ||
                      inst->funct3 == F3_CSRRWI ||
                      ((inst->funct3 == F3_CSRRS || inst->funct3 == F3_CSRRC ||
                        inst->funct3 == F3_CSRRSI || inst->funct3 == F3_CSRRCI) &&
                       inst->rs1 != 0));

            if (csr_wr) {
                /*
                 * v0.22: 改 PMP 之前把在途访存落定 —— 旧策略下发出的
                 * store/load 不能拖到新策略生效之后再提交。
                 */
                if ((csr_addr >= CSR_PMPCFG0 && csr_addr <= CSR_PMPCFG3) ||
                    (csr_addr >= CSR_PMPADDR0 && csr_addr <= CSR_PMPADDR15)) {
                    hart_sb_flush(emu);
                    hart_lb_drain(emu);
                }
                csr_write(&h->csr, csr_addr, wdata, &ok);
                if (!ok) {
                    fault_cause = EXC_ILLEGAL_INST;   /* 不存在的 CSR 属于非法指令 */
                    goto except;
                }
            }

            /*
             * 写浮点 CSR (fflags/frm/fcsr) 也算"动过浮点状态",
             * FS 变成 Dirty。
             */
            if (csr_wr && (csr_addr == CSR_FFLAGS || csr_addr == CSR_FRM ||
                           csr_addr == CSR_FCSR)) {
                csr_fpu_dirty(&h->csr);
            }

            /* 回写旧 CSR 值到 rd（rd=x0 则丢弃） */
            if (inst->rd != 0) {
                reg_write(&h->rf, inst->rd, csr_val);
            }
        }
        break;

    /* ===================== FENCE ===================== */
    /*
     * v0.18: 弱内存模型下 fence 有实际作用 —— 把本 hart 写缓冲里的
     * store 全部提交, 让 fence 之前的写对别的 hart 可见, 才能保证
     * fence 之后的写不会抢先出现。
     *
     * SC 模型下写缓冲永远是空的, 这条指令仍然是空操作。
     */
    case OP_FENCE: {
        /*
         * v0.20: 按 fm/pred/succ 决定刷哪一侧。
         *
         *   bits [11:8] fm, [7:4] pred, [3:0] succ, 每段 I=8 O=4 R=2 W=1
         *
         * fence.i (funct3=1) 是指令流刷新, 这个模拟器没有指令缓存,
         * 保持原来"全刷"的行为。
         *
         * v0.26: Zicbom 的 cbo.* 和 fence 共用 0x0F 这个 major opcode,
         * 靠 rs1/rd 区分: fence 的两个地址字段保留为 0, cbo 的 rs1
         * 是块地址。funct12 选操作。
         */
        u32 enc = inst->imm & 0xFFFu;
        u32 funct12 = (inst->raw >> 20) & 0xFFFu;

        if (inst->funct3 == 0u && inst->rd == 0u && inst->rs1 != 0u) {
            u32 op;
            u32 cbo_pa;
            int xrc2;

            switch (funct12) {
            case 0x000: op = CBO_INVAL; break;
            case 0x001: op = CBO_CLEAN; break;
            case 0x002: op = CBO_FLUSH; break;
            case 0x004: op = CBO_ZERO;  break;
            default:
                fault_cause = EXC_ILLEGAL_INST;
                goto except;
            }

            /* 块地址必须按 64 字节对齐, 否则是非法指令 */
            if (rs1_val & (CBO_BLOCK_SIZE - 1u)) {
                fault_cause = EXC_ILLEGAL_INST;
                goto except;
            }

            /*
             * CBO 的 rs1 是虚拟地址, 和 load/store 一样要翻译、过 PMP。
             * zero 会写内存, 其余三个按读权限检查 (它们不修改内存)。
             */
            xrc2 = mmu_translate(emu, rs1_val,
                                 (op == CBO_ZERO) ? ACC_STORE : ACC_LOAD,
                                 &cbo_pa);
            if (xrc2 != 0) {
                fault_cause = xrc2;
                goto except;
            }
            if (!pmp_check(&h->csr, h->priv, cbo_pa, 1,
                           (op == CBO_ZERO) ? ACC_STORE : ACC_LOAD)) {
                fault_cause = (op == CBO_ZERO) ? EXC_STORE_ACCESS
                                               : EXC_LOAD_ACCESS;
                goto except;
            }

            /* 先在途的读写提交, CBO 才能看到刚写下去的数据 */
            hart_sb_flush(emu);
            hart_lb_drain(emu);
            cache_cbo(emu, cbo_pa, op);
            break;
        }

        if (inst->funct3 == 1u) {
            hart_sb_flush(emu);
            hart_lb_drain(emu);
        } else {
            hart_fence(emu, (enc >> 4) & 0xFu, enc & 0xFu);
        }
        break;
    }

    default:
        goto unknown;
    }

    /* 更新 PC */
    h->rf.pc = next_pc;

    return true;

unknown:
    /* 装过 handler 就按非法指令陷入, 否则还是老的"停机报错" */
    hart_lb_drain(emu);
    if (trap_raise(emu, EXC_ILLEGAL_INST, inst->raw, pc)) {
        return true;
    }
    printf("[EXEC] UNKNOWN instruction: raw=0x%08X opcode=0x%02X f3=%u f7=%u\n",
           inst->raw, inst->opcode, inst->funct3, inst->funct7);
    h->state = EMU_EXCEPTION;
    return false;

except:
    {
        u32 tval = (fault_cause == EXC_ILLEGAL_INST) ? inst->raw : addr;

        hart_lb_drain(emu);         /* v0.19: 异常现场先让在途 load 落定 */
        if (trap_raise(emu, fault_cause, tval, pc)) {
            return true;        /* handler 接手, pc 已改 */
        }
    }
    printf("[EXEC] MEMORY/CSR exception at pc=0x%08X addr=0x%08X\n", pc, addr);
    h->state = EMU_EXCEPTION;
    return false;
}

/* =========================== 自测 =========================== */

/* 辅助: 把一条指令写入内存指定偏移 */
static void mem_write_inst(memory_t *mem, u32 offset, u32 raw)
{
    memory_write32(mem, offset, raw);
}

#define CHECK(cond, name) do { \
    if (!(cond)) { \
        printf("  [FAIL] %s\n", name); \
        fail++; \
    } else { \
        printf("  [OK]   %s\n", name); \
        pass++; \
    } \
} while(0)

void execute_selftest(void)
{
    emulator_t emu;
    hart_t *h = &emu.harts[0];
    u32 val;
    int pass = 0, fail = 0;
    u32 base = 0x0000;  /* 测试程序基址 */

    printf("\n");
    printf("╔══════════════════════════════════════════════════════════╗\n");
    printf("║        RV32I/M Execute Self-Test                         ║\n");
    printf("║        ALU + Branch + Jump + Load/Store + Mul/Div        ║\n");
    printf("╚══════════════════════════════════════════════════════════╝\n\n");

    /* ==================== ADDI ==================== */
    printf("── ADDI (add immediate) ──\n");
    emu_init(&emu, MEM_SIZE);
    h->state = EMU_RUNNING;

    /* addi x1, x0, 42   → x1 = 42 */
    mem_write_inst(&emu.mem, base,     0x02A00093);
    /* addi x2, x0, -1   → x2 = -1 (0xFFFFFFFF) */
    mem_write_inst(&emu.mem, base + 4, 0xFFF00113);
    /* addi x3, x1, 100  → x3 = 42 + 100 = 142 */
    mem_write_inst(&emu.mem, base + 8, 0x06408193);
    /* ecall (halt) */
    mem_write_inst(&emu.mem, base + 12, 0x00000073);

    h->rf.pc = base;
    emu_run(&emu, 4);

    val = reg_read(&h->rf, 1);  CHECK(val == 42,          "addi x1, x0, 42");
    val = reg_read(&h->rf, 2);  CHECK(val == 0xFFFFFFFF,  "addi x2, x0, -1");
    val = reg_read(&h->rf, 3);  CHECK(val == 142,         "addi x3, x1, 100");
    emu_free(&emu);

    /* ==================== ALU R-type ==================== */
    printf("── ALU R-type ──\n");
    emu_init(&emu, MEM_SIZE);
    h->state = EMU_RUNNING;

    /* addi x1, x0, 10   → x1 = 10 */
    mem_write_inst(&emu.mem, base,      0x00A00093);
    /* addi x2, x0, 3    → x2 = 3 */
    mem_write_inst(&emu.mem, base + 4,  0x00300113);
    /* add  x3, x1, x2   → x3 = 13 */
    mem_write_inst(&emu.mem, base + 8,  0x002081B3);
    /* sub  x4, x1, x2   → x4 = 7 */
    mem_write_inst(&emu.mem, base + 12, 0x40208233);
    /* slt  x5, x2, x1   → x5 = 1 (3 < 10 signed) */
    mem_write_inst(&emu.mem, base + 16, 0x001122B3);
    /* sltu x6, x2, x1   → x6 = 1 (3 < 10 unsigned) */
    mem_write_inst(&emu.mem, base + 20, 0x00113333);
    /* xor  x7, x1, x2   → x7 = 10 ^ 3 = 9 */
    mem_write_inst(&emu.mem, base + 24, 0x0020C3B3);
    /* or   x8, x1, x2   → x8 = 10 | 3 = 11 */
    mem_write_inst(&emu.mem, base + 28, 0x0020E433);
    /* and  x9, x1, x2   → x9 = 10 & 3 = 2 */
    mem_write_inst(&emu.mem, base + 32, 0x0020F4B3);
    /* sll  x10, x1, x2  → x10 = 10 << 3 = 80 */
    mem_write_inst(&emu.mem, base + 36, 0x00209533);
    /* srl  x11, x1, x2  → x11 = 10 >> 3 = 1 */
    mem_write_inst(&emu.mem, base + 40, 0x0020D5B3);
    /* ecall */
    mem_write_inst(&emu.mem, base + 44, 0x00000073);

    h->rf.pc = base;
    emu_run(&emu, 12);

    val = reg_read(&h->rf, 1);   CHECK(val == 10, "addi x1,10");
    val = reg_read(&h->rf, 2);   CHECK(val == 3,  "addi x2,3");
    val = reg_read(&h->rf, 3);   CHECK(val == 13, "add  x3,x1,x2");
    val = reg_read(&h->rf, 4);   CHECK(val == 7,  "sub  x4,x1,x2");
    val = reg_read(&h->rf, 5);   CHECK(val == 1,  "slt  x5,x2,x1");
    val = reg_read(&h->rf, 6);   CHECK(val == 1,  "sltu x6,x2,x1");
    val = reg_read(&h->rf, 7);   CHECK(val == 9,  "xor  x7,x1,x2");
    val = reg_read(&h->rf, 8);   CHECK(val == 11, "or   x8,x1,x2");
    val = reg_read(&h->rf, 9);   CHECK(val == 2,  "and  x9,x1,x2");
    val = reg_read(&h->rf, 10);  CHECK(val == 80, "sll  x10,x1,x2");
    val = reg_read(&h->rf, 11);  CHECK(val == 1,  "srl  x11,x1,x2");
    emu_free(&emu);

    /* ==================== Shift variants ==================== */
    printf("── Shift variants ──\n");
    emu_init(&emu, MEM_SIZE);
    h->state = EMU_RUNNING;

    /* addi x1, x0, -8   → x1 = -8 (0xFFFFFFF8) */
    mem_write_inst(&emu.mem, base,      0xFF800093);
    /* srai x2, x1, 2    → x2 = -8 >> 2 = -2 */
    mem_write_inst(&emu.mem, base + 4,  0x4020D113);
    /* srli x3, x1, 1    → x3 = 0xFFFFFFF8 >> 1 = 0x7FFFFFFC */
    mem_write_inst(&emu.mem, base + 8,  0x0010D193);
    /* slli x4, x1, 4    → x4 = -8 << 4 = -128 */
    mem_write_inst(&emu.mem, base + 12, 0x00409213);
    /* ecall */
    mem_write_inst(&emu.mem, base + 16, 0x00000073);

    h->rf.pc = base;
    emu_run(&emu, 5);

    val = reg_read(&h->rf, 2);  CHECK((s32)val == -2,         "srai x2, x1, 2");
    val = reg_read(&h->rf, 3);  CHECK(val == 0x7FFFFFFC,      "srli x3, x1, 1");
    val = reg_read(&h->rf, 4);  CHECK((s32)val == -128,       "slli x4, x1, 4");
    emu_free(&emu);

    /* ==================== LUI / AUIPC ==================== */
    printf("── LUI / AUIPC ──\n");
    emu_init(&emu, MEM_SIZE);
    h->state = EMU_RUNNING;

    /* lui  x1, 0x12345  → x1 = 0x12345000 */
    mem_write_inst(&emu.mem, base,      0x123450B7);
    /* auipc x2, 0x10    → x2 = pc(0x4) + 0x10000 = 0x10004 */
    mem_write_inst(&emu.mem, base + 4,  0x00010117);
    /* ecall */
    mem_write_inst(&emu.mem, base + 8,  0x00000073);

    h->rf.pc = base;
    emu_run(&emu, 3);

    val = reg_read(&h->rf, 1);  CHECK(val == 0x12345000, "lui x1, 0x12345");
    val = reg_read(&h->rf, 2);  CHECK(val == 0x10004,    "auipc x2, 0x10 (pc=4 + 0x10000)");
    emu_free(&emu);

    /* ==================== Branch (taken) ==================== */
    printf("── Branch (taken) ──\n");
    emu_init(&emu, MEM_SIZE);
    h->state = EMU_RUNNING;

    /* addi x1, x0, 5    → x1 = 5 */
    mem_write_inst(&emu.mem, base,      0x00500093);
    /* addi x2, x0, 5    → x2 = 5 */
    mem_write_inst(&emu.mem, base + 4,  0x00500113);
    /* beq  x1, x2, +8   → 跳过下一条 */
    mem_write_inst(&emu.mem, base + 8,  0x00208463);
    /* addi x3, x0, 999  → 应被跳过 */
    mem_write_inst(&emu.mem, base + 12, 0x3E700193);
    /* addi x4, x0, 1    → x4 = 1 (beq 跳转到达这里) */
    mem_write_inst(&emu.mem, base + 16, 0x00100213);
    /* ecall */
    mem_write_inst(&emu.mem, base + 20, 0x00000073);

    h->rf.pc = base;
    emu_run(&emu, 6);

    val = reg_read(&h->rf, 3);  CHECK(val == 0, "x3 = 0 (skipped)");
    val = reg_read(&h->rf, 4);  CHECK(val == 1, "x4 = 1 (branch taken)");
    emu_free(&emu);

    /* ==================== Branch (not taken) ==================== */
    printf("── Branch (not taken) ──\n");
    emu_init(&emu, MEM_SIZE);
    h->state = EMU_RUNNING;

    /* addi x1, x0, 5 */
    mem_write_inst(&emu.mem, base,      0x00500093);
    /* addi x2, x0, 3 */
    mem_write_inst(&emu.mem, base + 4,  0x00300113);
    /* bne  x1, x2, +8  → not equal? yes! taken */
    mem_write_inst(&emu.mem, base + 8,  0x00209463);
    /* addi x3, x0, 999 → skipped */
    mem_write_inst(&emu.mem, base + 12, 0x3E700193);
    /* addi x4, x0, 2 */
    mem_write_inst(&emu.mem, base + 16, 0x00200213);
    /* ecall */
    mem_write_inst(&emu.mem, base + 20, 0x00000073);

    h->rf.pc = base;
    emu_run(&emu, 6);

    val = reg_read(&h->rf, 3);  CHECK(val == 0, "x3 = 0 (skipped)");
    val = reg_read(&h->rf, 4);  CHECK(val == 2, "x4 = 2 (bne taken)");
    emu_free(&emu);

    /* ==================== JAL / JALR ==================== */
    printf("── JAL / JALR ──\n");
    emu_init(&emu, MEM_SIZE);
    h->state = EMU_RUNNING;

    /* jal  x1, +12      → x1 = pc+4 = 4, pc = 0+12 = 12 */
    mem_write_inst(&emu.mem, base,      0x00C000EF);
    /* addi x2, x0, 999  → skipped */
    mem_write_inst(&emu.mem, base + 4,  0x3E700113);
    /* addi x2, x0, 999  → skipped */
    mem_write_inst(&emu.mem, base + 8,  0x3E700113);
    /* addi x3, x0, 7    → x3 = 7 */
    mem_write_inst(&emu.mem, base + 12, 0x00700193);
    /* jalr x4, 0(x1)    → x4 = pc+4 = 20, pc = x1+0 = 4 (跳回去) */
    mem_write_inst(&emu.mem, base + 16, 0x00008267);
    /* addi x5, x0, 1   → will never be reached (infinite loop at 4) */
    /* but we'll add ecall at offset 4+8 to halt */
    mem_write_inst(&emu.mem, base + 20, 0x00000073);
    /* At offset 4 (where we jump back to via jalr), put: */
    /* addi x5, x0, 42 → x5 = 42 */
    mem_write_inst(&emu.mem, base + 4,  0x02A00293);
    /* ecall */
    mem_write_inst(&emu.mem, base + 8,  0x00000073);

    h->rf.pc = base;
    emu_run(&emu, 6);

    val = reg_read(&h->rf, 1);  CHECK(val == 4,    "jal: ra = 4");
    val = reg_read(&h->rf, 4);  CHECK(val == 20,   "jalr: rd = 20");
    val = reg_read(&h->rf, 5);  CHECK(val == 42,   "executed after jalr return");
    emu_free(&emu);

    /* ==================== LW / SW ==================== */
    printf("── LW / SW (memory) ──\n");
    emu_init(&emu, MEM_SIZE);
    h->state = EMU_RUNNING;

    /* addi x1, x0, 0x100 → x1 = 256 (memory address) */
    mem_write_inst(&emu.mem, base,      0x10000093);
    /* addi x2, x0, 0xDEADBEEF → pseudo: actually need two instrs */
    /* lui  x2, 0xDEADB → x2 = 0xDEADB000 (sign extended? 0xDEADB << 12 */
    /* Actually 0xDEADB is > 0x7FFFF so it becomes negative in imm_u...
       imm_u just does raw & 0xFFFFF000 which preserves the upper bits.
       So lui x2, 0xDEADB → x2 = 0xDEADB000 */

    /* Let me use a simpler constant. 0x12345678 */
    /* lui  x2, 0x12345 → x2 = 0x12345000 */
    mem_write_inst(&emu.mem, base + 4,  0x12345137);
    /* addi x2, x2, 0x678 → x2 = 0x12345678 */
    mem_write_inst(&emu.mem, base + 8,  0x67810113);
    /* sw   x2, 0(x1)   → mem[256] = 0x12345678 */
    mem_write_inst(&emu.mem, base + 12, 0x0020A023);
    /* lw   x3, 0(x1)   → x3 = mem[256] = 0x12345678 */
    mem_write_inst(&emu.mem, base + 16, 0x0000A183);
    /* ecall */
    mem_write_inst(&emu.mem, base + 20, 0x00000073);

    h->rf.pc = base;
    emu_run(&emu, 6);

    val = reg_read(&h->rf, 2);  CHECK(val == 0x12345678, "x2 = 0x12345678");
    val = reg_read(&h->rf, 3);  CHECK(val == 0x12345678, "lw x3 = mem[256]");
    /* verify memory directly */
    {
        u32 mem_val;
        memory_read32(&emu.mem, 256, &mem_val);
        CHECK(mem_val == 0x12345678, "mem[256] = 0x12345678");
    }
    emu_free(&emu);

    /* ==================== ECALL exit ==================== */
    printf("── ECALL ──\n");
    emu_init(&emu, MEM_SIZE);
    h->state = EMU_RUNNING;

    /* addi x10, x0, 42  → a0 = exit_code 42 */
    mem_write_inst(&emu.mem, base, 0x02A00513);
    /* ecall */
    mem_write_inst(&emu.mem, base + 4, 0x00000073);

    h->rf.pc = base;
    emu_run(&emu, 2);

    CHECK(h->state == EMU_HALTED, "ecall → EMU_HALTED");
    CHECK(emu.exit_code == 42,     "exit_code = 42");
    emu_free(&emu);

    /* ==================== RV32M ==================== */
    printf("── RV32M (mul/div) ──\n");
    emu_init(&emu, MEM_SIZE);
    h->state = EMU_RUNNING;

    /* x1 = 7, x2 = 3 */
    mem_write_inst(&emu.mem, base,      0x00700093);  /* addi x1, x0, 7  */
    mem_write_inst(&emu.mem, base + 4,  0x00300113);  /* addi x2, x0, 3  */
    mem_write_inst(&emu.mem, base + 8,  0x022081B3);  /* mul    x3, x1, x2 */
    mem_write_inst(&emu.mem, base + 12, 0x02209233);  /* mulh   x4, x1, x2 */
    mem_write_inst(&emu.mem, base + 16, 0x0220B2B3);  /* mulhu  x5, x1, x2 */
    mem_write_inst(&emu.mem, base + 20, 0x0220C333);  /* div    x6, x1, x2 */
    mem_write_inst(&emu.mem, base + 24, 0x0220D3B3);  /* divu   x7, x1, x2 */
    mem_write_inst(&emu.mem, base + 28, 0x0220E433);  /* rem    x8, x1, x2 */
    mem_write_inst(&emu.mem, base + 32, 0x0220F4B3);  /* remu   x9, x1, x2 */

    /* x10 = -7 */
    mem_write_inst(&emu.mem, base + 36, 0xFF900513);  /* addi x10, x0, -7 */
    mem_write_inst(&emu.mem, base + 40, 0x022545B3);  /* div    x11, x10, x2 */
    mem_write_inst(&emu.mem, base + 44, 0x02256633);  /* rem    x12, x10, x2 */
    mem_write_inst(&emu.mem, base + 48, 0x02251833);  /* mulh   x16, x10, x2 */

    /* x13 = 0, 除零 */
    mem_write_inst(&emu.mem, base + 52, 0x00000693);  /* addi x13, x0, 0 */
    mem_write_inst(&emu.mem, base + 56, 0x02D0C733);  /* div    x14, x1, x13 */
    mem_write_inst(&emu.mem, base + 60, 0x02D0E7B3);  /* rem    x15, x1, x13 */
    mem_write_inst(&emu.mem, base + 64, 0x00000073);  /* ecall */

    h->rf.pc = base;
    emu_run(&emu, 18);

    val = reg_read(&h->rf, 3);   CHECK(val == 21,         "mul    7*3 = 21");
    val = reg_read(&h->rf, 4);   CHECK(val == 0,          "mulh   7*3 high = 0");
    val = reg_read(&h->rf, 5);   CHECK(val == 0,          "mulhu  7*3 high = 0");
    val = reg_read(&h->rf, 6);   CHECK(val == 2,          "div    7/3 = 2");
    val = reg_read(&h->rf, 7);   CHECK(val == 2,          "divu   7/3 = 2");
    val = reg_read(&h->rf, 8);   CHECK(val == 1,          "rem    7%3 = 1");
    val = reg_read(&h->rf, 9);   CHECK(val == 1,          "remu   7%3 = 1");
    val = reg_read(&h->rf, 11);  CHECK((s32)val == -2,    "div   -7/3 = -2");
    val = reg_read(&h->rf, 12);  CHECK((s32)val == -1,    "rem   -7%3 = -1");
    val = reg_read(&h->rf, 16);  CHECK(val == 0xFFFFFFFF, "mulh  -7*3 high = -1");
    val = reg_read(&h->rf, 14);  CHECK(val == 0xFFFFFFFF, "div   7/0 = -1");
    val = reg_read(&h->rf, 15);  CHECK(val == 7,          "rem   7%0 = 7");
    emu_free(&emu);

    /* ==================== RV32A (LR/SC + AMO) ==================== */
    printf("── RV32A (lr/sc + amo) ──\n");
    emu_init(&emu, MEM_SIZE);
    h->state = EMU_RUNNING;

    mem_write_inst(&emu.mem, base + 0,  0x10000093);  /* addi x1, x0, 0x100 */
    mem_write_inst(&emu.mem, base + 4,  0x00500113);  /* addi x2, x0, 5 */
    mem_write_inst(&emu.mem, base + 8,  0x00208023);  /* sw   x2, 0(x1) */
    mem_write_inst(&emu.mem, base + 12, 0x1000A1AF);  /* lr.w x3, (x1) */
    mem_write_inst(&emu.mem, base + 16, 0x00700113);  /* addi x2, x0, 7 */
    mem_write_inst(&emu.mem, base + 20, 0x1820A22F);  /* sc.w x4, x2, (x1) */
    mem_write_inst(&emu.mem, base + 24, 0x0000A283);  /* lw   x5, 0(x1) */
    mem_write_inst(&emu.mem, base + 28, 0x1000A32F);  /* lr.w x6, (x1) */
    mem_write_inst(&emu.mem, base + 32, 0x00900393);  /* addi x7, x0, 9 */
    mem_write_inst(&emu.mem, base + 36, 0x0070A023);  /* sw   x7, 0(x1) */
    mem_write_inst(&emu.mem, base + 40, 0x1820A42F);  /* sc.w x8, x2, (x1) */
    mem_write_inst(&emu.mem, base + 44, 0x0020A4AF);  /* amoadd.w   x9,  x2, (x1) */
    mem_write_inst(&emu.mem, base + 48, 0xA020A52F);  /* amomax.w   x10, x2, (x1) */
    mem_write_inst(&emu.mem, base + 52, 0xC020A5AF);  /* amominu.w  x11, x2, (x1) */
    mem_write_inst(&emu.mem, base + 56, 0x0000A603);  /* lw   x12, 0(x1) */
    mem_write_inst(&emu.mem, base + 60, 0x00000073);  /* ecall */

    h->rf.pc = base;
    emu_run(&emu, 16);

    val = reg_read(&h->rf, 3);   CHECK(val == 5,  "lr.w  x3 = 5");
    val = reg_read(&h->rf, 4);   CHECK(val == 0,  "sc.w  x4 = 0 (success)");
    val = reg_read(&h->rf, 5);   CHECK(val == 7,  "lw    x5 = 7 (sc wrote)");
    val = reg_read(&h->rf, 6);   CHECK(val == 7,  "lr.w  x6 = 7");
    val = reg_read(&h->rf, 8);   CHECK(val == 1,  "sc.w  x8 = 1 (store broke reservation)");
    val = reg_read(&h->rf, 9);   CHECK(val == 9,  "amoadd.w  x9 = 9 (old value)");
    val = reg_read(&h->rf, 10);  CHECK(val == 16, "amomax.w  x10 = 16 (old value)");
    val = reg_read(&h->rf, 11);  CHECK(val == 16, "amominu.w x11 = 16 (old value)");
    val = reg_read(&h->rf, 12);  CHECK(val == 7,  "lw    x12 = 7 (min(16,7))");
    {
        u32 mem_val;
        memory_read32(&emu.mem, 0x100, &mem_val);
        CHECK(mem_val == 7, "mem[0x100] = 7");
    }
    emu_free(&emu);

    /* ==================== mstatus.FS (v0.11) ==================== */
    printf("── mstatus.FS (FP enable) ──\n");
    {
        u32 fadd   = (0x00u << 25) | (3u << 20) | (2u << 15) |
                     (0u << 12) | (1u << 7) | 0x53u;    /* fadd.s f1,f2,f3 */
        u32 csr_rd = (0x003u << 20) | (0u << 15) | (2u << 12) |
                     (1u << 7) | 0x73u;                 /* csrrs x1,fcsr,x0 */
        u32 csr_wr = (0x003u << 20) | (1u << 15) | (5u << 12) |
                     (0u << 7) | 0x73u;                 /* csrrwi x0,fcsr,1 */
        bool ok2;

        emu_init(&emu, MEM_SIZE);
        h->state = EMU_RUNNING;
        h->csr.mtvec = 0x100;
        h->rf.fregs[2] = fp32_box(0x3F800000u);    /* 1.0 */
        h->rf.fregs[3] = fp32_box(0x40000000u);    /* 2.0 */

        /* FS=Off: FP 运算非法 */
        h->csr.mstatus &= ~MSTATUS_FS_MASK;
        mem_write_inst(&emu.mem, base, fadd);
        h->rf.pc = base;
        emu_run(&emu, 1);
        CHECK(h->csr.mcause == EXC_ILLEGAL_INST,
              "FS=Off: fadd traps (cause=2)");
        CHECK(h->csr.mtval == fadd, "FS=Off: mtval = instruction bits");
        CHECK(h->csr.mepc == base, "FS=Off: mepc = faulting pc");
        CHECK(h->rf.pc == 0x100, "FS=Off: pc jumps to mtvec");
        CHECK(h->rf.fregs[1] == 0, "FS=Off: f1 not written");

        /* FS=Off: 读 fcsr 也非法 */
        mem_write_inst(&emu.mem, base, csr_rd);
        h->rf.pc = base;
        emu_run(&emu, 1);
        CHECK(h->csr.mcause == EXC_ILLEGAL_INST,
              "FS=Off: csrrs fcsr traps");
        CHECK(h->csr.mtval == csr_rd,
              "FS=Off: mtval = CSR instruction bits");

        /* FS=Initial: fadd 正常执行, FS 变 Dirty */
        h->csr.mstatus = (h->csr.mstatus & ~MSTATUS_FS_MASK) |
                          MSTATUS_FS_INITIAL;
        mem_write_inst(&emu.mem, base, fadd);
        h->rf.pc = base;
        emu_run(&emu, 1);
        CHECK(h->rf.fregs[1] == fp32_box(0x40400000u),
              "FS=Initial: fadd 1.0+2.0 = 3.0");
        CHECK((h->csr.mstatus & MSTATUS_FS_MASK) == MSTATUS_FS_DIRTY,
              "FS=Initial -> Dirty after FP instruction");

        /* 读 fcsr 不算写, FS 保持 Initial */
        h->csr.mstatus = (h->csr.mstatus & ~MSTATUS_FS_MASK) |
                          MSTATUS_FS_INITIAL;
        mem_write_inst(&emu.mem, base, csr_rd);
        h->rf.pc = base;
        emu_run(&emu, 1);
        CHECK((h->csr.mstatus & MSTATUS_FS_MASK) == MSTATUS_FS_INITIAL,
              "read fcsr keeps FS = Initial");

        /* 写 fcsr → Dirty */
        mem_write_inst(&emu.mem, base, csr_wr);
        h->rf.pc = base;
        emu_run(&emu, 1);
        CHECK((h->csr.mstatus & MSTATUS_FS_MASK) == MSTATUS_FS_DIRTY,
              "write fcsr sets FS = Dirty");

        /* sstatus 能看到 FS */
        CHECK((csr_read(&h->csr, CSR_SSTATUS, &ok2) & MSTATUS_FS_MASK) ==
              (h->csr.mstatus & MSTATUS_FS_MASK),
              "sstatus exposes FS bits");
        emu_free(&emu);
    }

    /* ==================== v0.21 Zbb ==================== */
    printf("── Zbb bit manipulation ──\n");
    emu_init(&emu, MEM_SIZE);
    h->state = EMU_RUNNING;

    reg_write(&h->rf, 1, 0x00FF00FFu);
    reg_write(&h->rf, 2, 0x0F0F0F0Fu);
    reg_write(&h->rf, 3, 0x00000081u);
    reg_write(&h->rf, 4, 4u);

    mem_write_inst(&emu.mem, base,      0x4020F2B3);  /* andn  x5, x1, x2 */
    mem_write_inst(&emu.mem, base + 4,  0x4020E333);  /* orn   x6, x1, x2 */
    mem_write_inst(&emu.mem, base + 8,  0x4020C3B3);  /* xnor  x7, x1, x2 */
    mem_write_inst(&emu.mem, base + 12, 0x0A20C433);  /* min   x8, x1, x2 */
    mem_write_inst(&emu.mem, base + 16, 0x0A20F4B3);  /* maxu  x9, x1, x2 */
    mem_write_inst(&emu.mem, base + 20, 0x604195B3);  /* rol   x11, x3, x4 */
    mem_write_inst(&emu.mem, base + 24, 0x6041D633);  /* ror   x12, x3, x4 */
    mem_write_inst(&emu.mem, base + 28, 0x60019693);  /* clz   x13, x3 */
    mem_write_inst(&emu.mem, base + 32, 0x60119713);  /* ctz   x14, x3 */
    mem_write_inst(&emu.mem, base + 36, 0x60219793);  /* cpop  x15, x3 */
    mem_write_inst(&emu.mem, base + 40, 0x60419813);  /* sext.b x16, x3 */
    mem_write_inst(&emu.mem, base + 44, 0x60519893);  /* sext.h x17, x3 */
    mem_write_inst(&emu.mem, base + 48, 0x2871D913);  /* orc.b x18, x3 */
    mem_write_inst(&emu.mem, base + 52, 0x6A01D993);  /* rev8  x19, x3 */
    mem_write_inst(&emu.mem, base + 56, 0x0800CA33);  /* zext.h x20, x1 */
    mem_write_inst(&emu.mem, base + 60, 0x00000073);  /* ecall */

    h->rf.pc = base;
    emu_run(&emu, 16);

    val = reg_read(&h->rf, 5);  CHECK(val == 0x00F000F0u, "andn");
    val = reg_read(&h->rf, 6);  CHECK(val == 0xF0FFF0FFu, "orn");
    val = reg_read(&h->rf, 7);  CHECK(val == 0xF00FF00Fu, "xnor");
    val = reg_read(&h->rf, 8);  CHECK(val == 0x00FF00FFu, "min");
    val = reg_read(&h->rf, 9);  CHECK(val == 0x0F0F0F0Fu, "maxu");
    val = reg_read(&h->rf, 11); CHECK(val == 0x00000810u, "rol");
    val = reg_read(&h->rf, 12); CHECK(val == 0x10000008u, "ror");
    val = reg_read(&h->rf, 13); CHECK(val == 24u,         "clz");
    val = reg_read(&h->rf, 14); CHECK(val == 0u,          "ctz");
    val = reg_read(&h->rf, 15); CHECK(val == 2u,          "cpop");
    val = reg_read(&h->rf, 16); CHECK(val == 0xFFFFFF81u, "sext.b");
    val = reg_read(&h->rf, 17); CHECK(val == 0x00000081u, "sext.h");
    val = reg_read(&h->rf, 18); CHECK(val == 0x000000FFu, "orc.b");
    val = reg_read(&h->rf, 19); CHECK(val == 0x81000000u, "rev8");
    val = reg_read(&h->rf, 20); CHECK(val == 0x000000FFu, "zext.h");
    emu_free(&emu);

    /* ==================== 结果汇总 ==================== */
    printf("\n╔══════════════════════════════════════════════════════════╗\n");
    printf("║  Execute Self-Test: %d passed, %d failed%*s║\n",
           pass, fail, (int)(36 - snprintf(NULL, 0, "%d", pass) - snprintf(NULL, 0, "%d", fail) - 40), "");
    printf("╚══════════════════════════════════════════════════════════╝\n");
}

/* ===================== v0.18 写缓冲自测 ===================== */

void membuf_selftest(void)
{
    emulator_t emu;
    hart_t *h1;
    u64 v;
    int pass = 0, fail = 0;
    int i;
    const u32 A = 0x001004;     /* skew = (A>>2)%16 = 1 */
    const u32 B = 0x001008;

    printf("\n");
    printf("╔══════════════════════════════════════════════════════════╗\n");
    printf("║        Store Buffer / Weak Memory Self-Test              ║\n");
    printf("╚══════════════════════════════════════════════════════════╝\n\n");

    emu_init(&emu, MEM_SIZE);
    emu_init_harts(&emu, 2);
    h1 = &emu.harts[1];

    /* ---------- SC: 立刻可见 ---------- */
    printf("── SC model ──\n");
    emu.cur = 0;
    CHECK(hart_mem_store(&emu, A, 0x11223344, 4), "SC: store accepted");
    emu.cur = 1;
    CHECK(hart_mem_load(&emu, A, &v, 4) && v == 0x11223344,
          "SC: other hart sees the store immediately");
    emu.cur = 0;
    CHECK(hart_mem_load(&emu, A, &v, 4) && v == 0x11223344,
          "SC: own load sees the store");

    /* ---------- 弱模型: 延迟可见 ---------- */
    printf("── weak model: delayed visibility ──\n");
    emu.weak_mem = true;
    emu.sb_lag   = 2;
    emu.cur = 0;
    hart_mem_store(&emu, A, 0xAABBCCDD, 4);
    emu.cur = 0;
    CHECK(hart_mem_load(&emu, A, &v, 4) && v == 0xAABBCCDD,
          "weak: own load forwards from the buffer");
    emu.cur = 1;
    CHECK(hart_mem_load(&emu, A, &v, 4) && v == 0x11223344,
          "weak: other hart still sees the old value");

    /* 让 h0 的缓冲老化: A 的延迟 = 2 + (A>>2)%16 = 2 + 1 = 3 */
    emu.cur = 0;
    hart_sb_tick(&emu);
    hart_sb_tick(&emu);
    emu.cur = 1;
    CHECK(hart_mem_load(&emu, A, &v, 4) && v == 0x11223344,
          "weak: still pending after 2 ticks");
    emu.cur = 0;
    for (i = 0; i < 2; i++) hart_sb_tick(&emu);
    emu.cur = 1;
    CHECK(hart_mem_load(&emu, A, &v, 4) && v == 0xAABBCCDD,
          "weak: visible after lag");

    /* ---------- 同地址覆盖 ---------- */
    printf("── same-address overwrite ──\n");
    emu.cur = 0;
    hart_mem_store(&emu, B, 0x01, 4);
    hart_mem_store(&emu, B, 0x02, 4);
    hart_mem_load(&emu, B, &v, 4);
    CHECK(v == 0x02, "weak: last store wins in the buffer");
    hart_sb_flush(&emu);
    emu.cur = 1;
    CHECK(hart_mem_load(&emu, B, &v, 4) && v == 0x02,
          "weak: flush commits the latest value");

    /* ---------- fence 提交 ---------- */
    printf("── fence / flush ──\n");
    emu.cur = 0;
    hart_mem_store(&emu, B, 0xDEADBEEF, 4);
    emu.cur = 1;
    hart_mem_load(&emu, B, &v, 4);
    CHECK(v == 0x02, "weak: new store not visible before fence");
    emu.cur = 0;
    hart_sb_flush(&emu);        /* OP_FENCE 做的就是这件事 */
    emu.cur = 1;
    CHECK(hart_mem_load(&emu, B, &v, 4) && v == 0xDEADBEEF,
          "weak: fence publishes the store");

    /* ---------- v0.20: fence 的 pred/succ ---------- */
    printf("── fence pred/succ ──\n");
    emu.cur = 0;
    hart_mem_store(&emu, B, 0x11111111, 4);
    hart_fence(&emu, FENCE_R, FENCE_R);     /* 只排空读缓冲 */
    emu.cur = 1;
    CHECK(hart_mem_load(&emu, B, &v, 4) && v == 0xDEADBEEF,
          "fence r,r: store stays buffered");
    emu.cur = 0;
    hart_fence(&emu, FENCE_W, FENCE_W);     /* 只要 store-store 顺序 */
    emu.cur = 1;
    CHECK(hart_mem_load(&emu, B, &v, 4) && v == 0x11111111,
          "fence w,w: publishes the store");

    /* ---------- 宽度 ---------- */
    printf("── sizes ──\n");
    emu.cur = 0;
    hart_mem_store(&emu, A + 0x20, 0xAB, 1);
    hart_mem_store(&emu, A + 0x22, 0x1234, 2);
    hart_mem_store(&emu, A + 0x28, 0x0123456789ABCDEFULL, 8);
    CHECK(hart_mem_load(&emu, A + 0x20, &v, 1) && v == 0xAB, "byte forward");
    CHECK(hart_mem_load(&emu, A + 0x22, &v, 2) && v == 0x1234, "halfword forward");
    CHECK(hart_mem_load(&emu, A + 0x28, &v, 8) &&
          v == 0x0123456789ABCDEFULL, "doubleword forward");
    hart_sb_flush(&emu);
    emu.cur = 1;
    CHECK(hart_mem_load(&emu, A + 0x28, &v, 8) &&
          v == 0x0123456789ABCDEFULL, "doubleword committed");

    /* ---------- LR 保留在提交时才失效 ---------- */
    printf("── LR/SC interaction ──\n");
    h1->reservation_valid = 1;
    h1->reservation_addr  = A;
    emu.cur = 0;
    hart_mem_store(&emu, A, 0xCAFEBABE, 4);
    CHECK(h1->reservation_valid == 1,
          "weak: buffered store does not kill the reservation yet");
    hart_sb_flush(&emu);
    CHECK(h1->reservation_valid == 0,
          "weak: commit invalidates the reservation");

    /* ---------- 缓冲满: 不丢数据 ---------- */
    printf("── buffer full ──\n");
    emu.cur = 0;
    for (i = 0; i < SB_ENTRIES + 2; i++) {
        hart_mem_store(&emu, 0x002000 + (u32)i * 4, (u64)(0x100 + i), 4);
    }
    hart_sb_flush(&emu);
    emu.cur = 1;
    CHECK(hart_mem_load(&emu, 0x002000, &v, 4) && v == 0x100,
          "oldest entry survives eviction");
    CHECK(hart_mem_load(&emu, 0x002000 + (SB_ENTRIES + 1) * 4, &v, 4) &&
          v == 0x100 + SB_ENTRIES + 1,
          "newest entry is in memory");

    /* ---------- store buffering litmus: SB ---------- */
    printf("── litmus: store buffering ──\n");
    {
        u32 x = 0x00303C, y = 0x003038;     /* 两个地址都落在慢银行 */
        u32 r0, r1;

        /* SC: 两个 store 立刻可见, 两个 load 都读到 1 */
        emu.weak_mem = false;
        emu.cur = 0; hart_mem_store(&emu, x, 1, 4);
        emu.cur = 1; hart_mem_store(&emu, y, 1, 4);
        emu.cur = 0; hart_mem_load(&emu, y, &v, 4); r0 = (u32)v;
        emu.cur = 1; hart_mem_load(&emu, x, &v, 4); r1 = (u32)v;
        CHECK(r0 == 1 && r1 == 1, "SC: SB outcome is (1,1)");

        /* 弱模型: store 还在缓冲里, 两个 load 都读到 0 */
        memory_write32(&emu.mem, x, 0);
        memory_write32(&emu.mem, y, 0);
        emu.weak_mem = true;
        emu.cur = 0;
        hart_mem_store(&emu, x, 1, 4);
        hart_sb_tick(&emu);
        emu.cur = 1;
        hart_mem_store(&emu, y, 1, 4);
        hart_sb_tick(&emu);
        emu.cur = 0;
        hart_mem_load(&emu, y, &v, 4); r0 = (u32)v;
        hart_sb_tick(&emu);
        emu.cur = 1;
        hart_mem_load(&emu, x, &v, 4); r1 = (u32)v;
        hart_sb_tick(&emu);
        CHECK(r0 == 0 && r1 == 0, "weak: SB outcome is (0,0)");
    }

    /* ---------- load buffering (v0.19) ---------- */
    printf("── load buffering ──\n");
    {
        u32 x = 0x004000, y = 0x004008;
        decoded_inst_t d;
        u32 r0, r1;

        emu.weak_mem = true;
        emu.sb_lag = 2;
        emu.lb_lag = 8;
        memory_write32(&emu.mem, x, 0);
        memory_write32(&emu.mem, y, 0);
        regfile_init(&emu.harts[0].rf);
        regfile_init(&emu.harts[1].rf);

        /* P0: r5 = x ; y = 1 */
        emu.cur = 0;
        CHECK(hart_lb_enqueue(&emu, 5, x, 4, false), "LB: load issued");
        CHECK(hart_lb_pending(&emu), "LB: scoreboard marks the dest register");
        CHECK(!hart_lb_enqueue(&emu, 5, y, 4, false),
              "LB: the same rd cannot be issued twice");
        hart_mem_store(&emu, y, 1, 4);

        /* P1: r6 = y ; x = 1 */
        emu.cur = 1;
        CHECK(hart_lb_enqueue(&emu, 6, y, 4, false), "LB: other hart load issued");
        hart_mem_store(&emu, x, 1, 4);

        /* 两个 store 先提交, 两个 load 之后才写回 */
        emu.cur = 0; hart_sb_flush(&emu);
        emu.cur = 1; hart_sb_flush(&emu);
        for (i = 0; i < 12; i++) {
            emu.cur = 0; hart_lb_tick(&emu);
            emu.cur = 1; hart_lb_tick(&emu);
        }
        emu.cur = 0; r0 = reg_read(&emu.harts[0].rf, 5);
        emu.cur = 1; r1 = reg_read(&emu.harts[1].rf, 6);
        CHECK(r0 == 1 && r1 == 1,
              "LB: buffered loads see the later stores (1,1)");

        /* 主动排空: 立即写回 */
        emu.cur = 0;
        memory_write32(&emu.mem, y, 0x55);
        reg_write(&emu.harts[0].rf, 7, 0);
        CHECK(hart_lb_enqueue(&emu, 7, y, 4, false), "LB: issue for drain");
        hart_lb_drain(&emu);
        CHECK(reg_read(&emu.harts[0].rf, 7) == 0x55,
              "LB: drain writes back immediately");
        CHECK(!hart_lb_pending(&emu), "LB: scoreboard clear after drain");

        /* 符号扩展在写回时做 */
        memory_write32(&emu.mem, x, 0x80);
        CHECK(hart_lb_enqueue(&emu, 8, x, 1, true), "LB: signed byte load");
        hart_lb_drain(&emu);
        CHECK(reg_read(&emu.harts[0].rf, 8) == 0xFFFFFF80u,
              "LB: sign extension on writeback");

        /* v0.20: fence 谓词管不管读缓冲 */
        reg_write(&emu.harts[0].rf, 9, 0);
        CHECK(hart_lb_enqueue(&emu, 9, y, 4, false),
              "LB: enqueue before fence w,w");
        hart_fence(&emu, FENCE_W, FENCE_W);
        CHECK(hart_lb_pending(&emu),
              "fence w,w leaves the load buffer alone");
        hart_fence(&emu, FENCE_R, FENCE_R);
        CHECK(!hart_lb_pending(&emu),
              "fence r,r drains the load buffer");

        /* 记分牌: 依赖 pending 寄存器的指令原地等 */
        memory_write32(&emu.mem, x, 1);
        CHECK(hart_lb_enqueue(&emu, 5, x, 4, false), "LB: issue for stall test");
        memory_write32(&emu.mem, 0x01000, 0x00128313);  /* addi x6, x5, 1 */
        CHECK(decode(0x00128313, &d), "LB: decode addi for stall test");
        emu.harts[0].rf.pc = 0x01000;
        CHECK(execute(&emu, &d), "LB: stalled execute returns normally");
        CHECK(emu.harts[0].rf.pc == 0x01000 &&
              reg_read(&emu.harts[0].rf, 6) == 0,
              "LB: dependent instruction waits (PC unchanged)");
        hart_lb_drain(&emu);
        CHECK(execute(&emu, &d) && emu.harts[0].rf.pc == 0x01004 &&
              reg_read(&emu.harts[0].rf, 6) == 2,
              "LB: proceeds after writeback");
    }

    emu_free(&emu);

    printf("\n╔══════════════════════════════════════════════════════════╗\n");
    printf("║  Store Buffer Self-Test: %d passed, %d failed            ║\n",
           pass, fail);
    printf("╚══════════════════════════════════════════════════════════╝\n");
}

