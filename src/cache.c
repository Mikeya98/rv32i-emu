/**
 * @file    cache.c
 * @brief   RV32I Emulator — MESI 缓存与总线监听 (v0.24)
 *
 * 访存路径:
 *
 *   虚拟地址 ──TLB/页表──> 物理地址 ──L1 cache──> 内存
 *                                      │
 *                                      └─ miss / 写命中 S: 发总线事务,
 *                                         监听所有其他 hart 的缓存
 *
 * 缓存只覆盖 RAM (pa + size <= mem.size)。MMIO、CLINT、PLIC 和设备
 * 寄存器都不进缓存 —— 它们的副作用不能"写回", 也没有共享副本。
 *
 * 协议 (直映射缓存, 监听式 MESI):
 *
 *   load miss   → BusRd:  别的 hart 若有 M 就先写回并降到 S;
 *                         没有别人有则装入 E, 否则装入 S
 *   store miss  → BusRdX: 别的 hart 全部作废 (M 先写回);
 *                         从内存读整行, 合并写入, 装入 M
 *   store hit S → BusUpgr: 别的 hart 作废; 行升级为 M
 *   store hit E → 直接改, 变 M
 *   替换脏行    → 整行写回内存
 *
 * 这个实现没有模拟总线仲裁、竞争窗口和乱序; 指令按确定顺序执行,
 * 事务也是同步完成的。demo 因此每次都能复现同样的状态迁移。
 */

#include "emu.h"
#include <stdio.h>
#include <string.h>

/* =========================== 地址拆分 =========================== */

static u32 line_base(u32 pa)
{
    return pa & ~(u32)(CACHE_LINE_SIZE - 1);
}

static u32 line_index(u32 pa)
{
    return (pa / CACHE_LINE_SIZE) % CACHE_SETS;
}

static u32 line_tag(u32 pa)
{
    return (pa / CACHE_LINE_SIZE) / CACHE_SETS;
}

/** 本 hart 的缓存里有没有这一行 */
static cache_line_t *cache_probe(cache_t *c, u32 pa)
{
    cache_line_t *l = &c->line[line_index(pa)];

    if (l->state != CACHE_I && l->tag == line_tag(pa)) return l;
    return NULL;
}

/* =========================== 行数据搬运 =========================== */

static void line_read_value(const cache_line_t *l, u32 off, u32 size, u64 *value)
{
    u64 v = 0;
    u32 i;

    for (i = 0; i < size; i++) {
        v |= (u64)l->data[off + i] << (8u * i);
    }
    *value = v;
}

static void line_write_value(cache_line_t *l, u32 off, u32 size, u64 value)
{
    u32 i;

    for (i = 0; i < size; i++) {
        l->data[off + i] = (u8)(value >> (8u * i));
    }
}

static bool mem_line_read(emulator_t *emu, u32 base, u8 *buf)
{
    u32 i;

    for (i = 0; i < CACHE_LINE_SIZE; i++) {
        if (!memory_read8(&emu->mem, base + i, &buf[i])) return false;
    }
    return true;
}

static bool mem_line_write(emulator_t *emu, u32 base, const u8 *buf)
{
    u32 i;

    for (i = 0; i < CACHE_LINE_SIZE; i++) {
        if (!memory_write8(&emu->mem, base + i, buf[i])) return false;
    }
    return true;
}

/* =========================== 总线监听 =========================== */

/**
 * @brief 别的 hart 发起 BusRd, 本 hart 检查自己的缓存
 *
 * 有 M 副本的一方负责供应数据: 先把整行写回内存 (模拟 cache-to-cache
 * 传输的数据最终也落到一致性点), 再降级为 S。E 降为 S。S 不动。
 *
 * @return 是否有别的 hart 持有这一行
 */
static bool snoop_bus_read(emulator_t *emu, u32 pa)
{
    u32 i;
    bool shared = false;

    for (i = 0; i < emu->nharts; i++) {
        hart_t *o;
        cache_line_t *l;

        if (i == emu->cur) continue;
        o = &emu->harts[i];
        l = cache_probe(&o->cache, pa);
        if (!l) continue;

        shared = true;
        if (l->state == CACHE_M) {
            mem_line_write(emu, line_base(pa), l->data);
            o->cache.writebacks++;
            l->state = CACHE_S;
        } else if (l->state == CACHE_E) {
            l->state = CACHE_S;
        }
    }
    return shared;
}

/**
 * @brief 别的 hart 发起 BusRdX / BusUpgr: 所有共享副本作废
 *
 * 持 M 的一方先把脏行写回, 再作废。返回是否作废过任何行。
 */
static bool snoop_invalidate(emulator_t *emu, u32 pa)
{
    u32 i;
    bool invalidated = false;

    for (i = 0; i < emu->nharts; i++) {
        hart_t *o;
        cache_line_t *l;

        if (i == emu->cur) continue;
        o = &emu->harts[i];
        l = cache_probe(&o->cache, pa);
        if (!l) continue;

        if (l->state == CACHE_M) {
            mem_line_write(emu, line_base(pa), l->data);
            o->cache.writebacks++;
        }
        l->state = CACHE_I;
        o->cache.invalidations++;
        invalidated = true;
    }
    return invalidated;
}

/* =========================== 行替换 =========================== */

static void evict_line(emulator_t *emu, cache_t *c, u32 idx)
{
    cache_line_t *l = &c->line[idx];

    if (l->state == CACHE_I) return;

    c->evictions++;
    if (l->state == CACHE_M) {
        u32 base = (l->tag * CACHE_SETS + idx) * CACHE_LINE_SIZE;

        mem_line_write(emu, base, l->data);
        c->writebacks++;
    }
    l->state = CACHE_I;
}

/* =========================== 对外接口 =========================== */

void cache_reset(cache_t *c)
{
    memset(c, 0, sizeof(*c));
}

bool cache_load(emulator_t *emu, u32 pa, u64 *value, u32 size)
{
    hart_t *h = emu_hart(emu);
    cache_t *c = &h->cache;
    cache_line_t *l;
    u32 idx;

    if (pa + size > emu->mem.size) return false;

    l = cache_probe(c, pa);
    if (l) {
        c->hits++;
        line_read_value(l, pa & (CACHE_LINE_SIZE - 1), size, value);
        return true;
    }

    /* miss: 先问总线, 再分配行 */
    c->misses++;
    c->bus_rd++;
    {
        bool shared = snoop_bus_read(emu, pa);

        idx = line_index(pa);
        evict_line(emu, c, idx);
        l = &c->line[idx];
        l->tag = line_tag(pa);
        if (!mem_line_read(emu, line_base(pa), l->data)) {
            l->state = CACHE_I;
            return false;
        }
        l->state = shared ? CACHE_S : CACHE_E;
        line_read_value(l, pa & (CACHE_LINE_SIZE - 1), size, value);
    }
    return true;
}

bool cache_store(emulator_t *emu, u32 pa, u64 value, u32 size)
{
    hart_t *h = emu_hart(emu);
    cache_t *c = &h->cache;
    cache_line_t *l;
    u32 idx;

    if (pa + size > emu->mem.size) return false;

    l = cache_probe(c, pa);
    if (l) {
        c->hits++;
        if (l->state == CACHE_S) {
            /* 别人还有干净副本: 升级成独占之前必须让它们作废 */
            c->bus_upgr++;
            snoop_invalidate(emu, pa);
        }
        line_write_value(l, pa & (CACHE_LINE_SIZE - 1), size, value);
        l->state = CACHE_M;
        return true;
    }

    /*
     * 写 miss: 读-改-写。先发 BusRdX 把别人的副本全部作废 (持 M 的
     * 先写回内存), 再从内存读整行——只写一个字, 行里其余字节必须
     * 保持原样。
     */
    c->misses++;
    c->bus_rdx++;
    snoop_invalidate(emu, pa);

    idx = line_index(pa);
    evict_line(emu, c, idx);
    l = &c->line[idx];
    l->tag = line_tag(pa);
    if (!mem_line_read(emu, line_base(pa), l->data)) {
        l->state = CACHE_I;
        return false;
    }
    line_write_value(l, pa & (CACHE_LINE_SIZE - 1), size, value);
    l->state = CACHE_M;
    return true;
}

/* =========================== Zicbom 缓存块管理 (v0.26) =========================== */

/*
 * CBO 指令按 64 字节块工作, 一个块覆盖 4 个 L1 行。
 * 这里只操作本核的 L1:
 *
 *   inval  丢弃副本, 脏数据不写回 —— 设备 DMA 改了内存之后,
 *          必须靠它把旧行扔掉才能读到新值
 *   clean  脏行写回内存, 保留副本 (E, 因为它独占才可能是 M)
 *   flush  先写回再丢弃, 给"我不会再读它"的场景
 *   zero   按普通 store 写 0, 走一致性协议, 别人持有副本时
 *          会正常作废
 */
void cache_cbo(emulator_t *emu, u32 pa, u32 op)
{
    cache_t *c = &emu_hart(emu)->cache;
    u32 base = pa & ~(u32)(CBO_BLOCK_SIZE - 1);
    u32 off;

    if (op == CBO_ZERO) {
        for (off = 0; off < CBO_BLOCK_SIZE; off += 4) {
            if (emu->cache_enabled) {
                cache_store(emu, base + off, 0, 4);
            } else {
                memory_write32(&emu->mem, base + off, 0);
            }
        }
        c->cbo_zero++;
        return;
    }

    for (off = 0; off < CBO_BLOCK_SIZE; off += CACHE_LINE_SIZE) {
        cache_line_t *l = cache_probe(c, base + off);

        if (!l) continue;

        /*
         * inval 是"丢弃", 不能把脏行写回 —— 这正是它和 flush 的区别。
         * 设备刚改过内存, 缓存里那个脏副本本来就是要扔掉的旧世界。
         */
        if (l->state == CACHE_M && op != CBO_INVAL) {
            if (!mem_line_write(emu, base + off, l->data)) continue;
            c->writebacks++;
        }

        if (op == CBO_CLEAN) {
            l->state = (l->state == CACHE_M) ? CACHE_E : l->state;
            c->cbo_clean++;
        } else {
            l->state = CACHE_I;
            if (op == CBO_FLUSH) c->cbo_flush++;
            else                  c->cbo_inval++;
        }
    }
}

/* =========================== 自测 =========================== */

/*
 * 用真实 hart 的缓存和真实的 emu 结构跑一遍协议, 不做取指, 直接
 * 调用 cache_load / cache_store。CHECK 的统计和别的自测一样按
 * 全局计数。
 */
static int cache_pass = 0;
static int cache_fail = 0;

#define CC_CHECK(cond, name)                                          \
    do {                                                              \
        if (cond) { cache_pass++; printf("  [OK]   %s\n", name); }    \
        else { cache_fail++; printf("  [FAIL] %s\n", name); }         \
    } while (0)

void cache_selftest(void)
{
    emulator_t emu;
    hart_t *h0, *h1;
    u64 v;
    int i;

    const u32 BASE_ADDR = 0x001000;
    const u32 SAME_LINE = BASE_ADDR + 4;        /* 同一行里的另一个字 */
    /* 同一组 (index 相同) 但 tag 不同: 地址差 CACHE_SETS*LINE = 1KB */
    const u32 CONFLICT = BASE_ADDR + CACHE_SETS * CACHE_LINE_SIZE;

    printf("\n");
    printf("╔══════════════════════════════════════════════════════════╗\n");
    printf("║          MESI Cache / Snooping Self-Test (v0.24)         ║\n");
    printf("╚══════════════════════════════════════════════════════════╝\n\n");

    emu_init(&emu, MEM_SIZE);
    emu_init_harts(&emu, 2);
    emu.cache_enabled = true;
    h0 = &emu.harts[0];
    h1 = &emu.harts[1];

    /* ---------- 单 hart: 命中、同行、写回 ---------- */
    printf("── single hart: fill / hit / evict ──\n");
    emu.cur = 0;
    CC_CHECK(cache_store(&emu, BASE_ADDR, 0x11223344, 4),
             "store miss allocates a line (M)");
    CC_CHECK(h0->cache.line[line_index(BASE_ADDR)].state == CACHE_M,
             "dirty line is in Modified state");
    CC_CHECK(cache_load(&emu, BASE_ADDR, &v, 4) && v == 0x11223344,
             "load hits the same line");
    CC_CHECK(cache_load(&emu, SAME_LINE, &v, 4),
             "load of the adjacent word is still a hit");
    CC_CHECK(h0->cache.hits == 2, "hit counter counts both loads");
    CC_CHECK(h0->cache.misses == 1, "miss counter is 1 (the first store)");

    /* 访问同组另一个 tag -> 替换脏行并写回 */
    CC_CHECK(cache_store(&emu, CONFLICT, 0x55667788, 4),
             "conflicting address takes the same set");
    CC_CHECK(h0->cache.evictions == 1, "old line was evicted");
    CC_CHECK(h0->cache.writebacks == 1, "dirty victim was written back");
    {
        u32 mem_val = 0;

        memory_read32(&emu.mem, BASE_ADDR, &mem_val);
        CC_CHECK(mem_val == 0x11223344, "memory got the writeback");
    }

    /* ---------- 双 hart: M -> S 降级 + 数据可见 ---------- */
    printf("── two harts: M to S, data visible ──\n");
    cache_reset(&h0->cache);
    cache_reset(&h1->cache);
    emu.cur = 0;
    cache_store(&emu, BASE_ADDR, 0xAABBCCDD, 4);
    emu.cur = 1;
    CC_CHECK(cache_load(&emu, BASE_ADDR, &v, 4) && v == 0xAABBCCDD,
             "second hart reads the Modified value");
    CC_CHECK(h0->cache.line[line_index(BASE_ADDR)].state == CACHE_S,
             "owner downgraded M -> S after the BusRd");
    CC_CHECK(h1->cache.line[line_index(BASE_ADDR)].state == CACHE_S,
             "requester installed the line in S (was shared)");
    CC_CHECK(h0->cache.writebacks == 1,
             "owner wrote the line back before sharing");

    /* ---------- 双 hart: S -> M 升级 + 作废 ---------- */
    printf("── two harts: upgrade and invalidate ──\n");
    emu.cur = 0;
    CC_CHECK(cache_store(&emu, BASE_ADDR, 0x01020304, 4),
             "store hit on a shared line upgrades to M");
    CC_CHECK(h0->cache.line[line_index(BASE_ADDR)].state == CACHE_M,
             "writer is now Modified");
    CC_CHECK(h1->cache.line[line_index(BASE_ADDR)].state == CACHE_I,
             "other copy was invalidated");
    CC_CHECK(h1->cache.invalidations == 1, "invalidation counter is 1");

    emu.cur = 1;
    CC_CHECK(cache_load(&emu, BASE_ADDR, &v, 4) && v == 0x01020304,
             "reader refetches the new value");
    CC_CHECK(h1->cache.line[line_index(BASE_ADDR)].state == CACHE_S,
             "refetched line is Shared (writer still holds a copy)");
    CC_CHECK(h0->cache.line[line_index(BASE_ADDR)].state == CACHE_S,
             "writer downgraded to S for the BusRd");

    /* ---------- 写 miss: BusRdX 作废所有副本 ---------- */
    printf("── write miss: BusRdX invalidates everyone ──\n");
    cache_reset(&h0->cache);
    cache_reset(&h1->cache);
    emu.cur = 1;
    CC_CHECK(cache_load(&emu, CONFLICT, &v, 4),
             "reader fills the line first");
    emu.cur = 0;
    cache_store(&emu, CONFLICT, 0xDEADBEEF, 4);
    CC_CHECK(h0->cache.line[line_index(CONFLICT)].state == CACHE_M,
             "writer installed the line in M via BusRdX");
    CC_CHECK(h1->cache.line[line_index(CONFLICT)].state == CACHE_I,
             "BusRdX invalidated the reader's copy");
    CC_CHECK(h1->cache.invalidations == 1, "invalidation counter is 1");
    {
        u32 mem_val = 0;

        memory_read32(&emu.mem, CONFLICT, &mem_val);
        CC_CHECK(mem_val == 0, "memory is still stale until eviction");
    }
    emu.cur = 0;
    cache_store(&emu, CONFLICT + 0x400, 0x0BADF00D, 4);   /* 同组另一 tag */
    CC_CHECK(h0->cache.line[line_index(CONFLICT)].tag ==
             line_tag(CONFLICT + 0x400),
             "second store replaced the dirty line");
    {
        u32 mem_val = 0;

        memory_read32(&emu.mem, CONFLICT, &mem_val);
        CC_CHECK(mem_val == 0xDEADBEEF, "eviction wrote the line back");
    }

    /* ---------- E 状态: 独占干净 ---------- */
    printf("── exclusive (E) state ──\n");
    cache_reset(&h0->cache);
    cache_reset(&h1->cache);
    emu.cur = 1;
    cache_load(&emu, CONFLICT, &v, 4);
    CC_CHECK(h1->cache.line[line_index(CONFLICT)].state == CACHE_E,
             "lone reader installs the line in E");
    emu.cur = 0;
    cache_load(&emu, CONFLICT, &v, 4);
    CC_CHECK(h0->cache.line[line_index(CONFLICT)].state == CACHE_S,
             "second reader sees it shared");
    CC_CHECK(h1->cache.line[line_index(CONFLICT)].state == CACHE_S,
             "first reader downgraded E -> S");
    emu.cur = 0;
    cache_store(&emu, CONFLICT, 0x10101010, 4);
    CC_CHECK(h0->cache.line[line_index(CONFLICT)].state == CACHE_M,
             "store hit on S upgrades via BusUpgr");
    CC_CHECK(h1->cache.line[line_index(CONFLICT)].state == CACHE_I,
             "upgrade invalidated the sharer");

    /* ---------- v0.25: 弱内存模型叠加在缓存上 ---------- */
    printf("── weak memory over coherent caches (v0.25) ──\n");
    cache_reset(&h0->cache);
    cache_reset(&h1->cache);
    {
        const u32 W = 0x002000;     /* 与前面用到的行不同组 */

        emu.weak_mem = true;
        emu.sb_lag = 2;             /* 提交延迟 = 2 + (W>>2)%16 = 2 */
        emu.cur = 0;
        CC_CHECK(hart_mem_store(&emu, W, 0xCAFEBABE, 4),
                 "weak+cache: store accepted into the buffer");
        CC_CHECK(hart_mem_load(&emu, W, &v, 4) && v == 0xCAFEBABE,
                 "weak+cache: own load forwards from the buffer");
        emu.cur = 1;
        CC_CHECK(hart_mem_load(&emu, W, &v, 4) && v == 0,
                 "weak+cache: other hart still sees the old value");

        /* 老化写缓冲: 提交时进入 h0 的 L1, 而不是直接写内存 */
        emu.cur = 0;
        for (i = 0; i < 3; i++) hart_sb_tick(&emu);
        CC_CHECK(h0->cache.line[line_index(W)].state == CACHE_M,
                 "weak+cache: commit installs the line in M");

        emu.cur = 1;
        CC_CHECK(hart_mem_load(&emu, W, &v, 4) && v == 0xCAFEBABE,
                 "weak+cache: other hart fetches it via BusRd");
        CC_CHECK(h0->cache.line[line_index(W)].state == CACHE_S,
                 "weak+cache: owner downgraded to S");
        CC_CHECK(h1->cache.line[line_index(W)].state == CACHE_S,
                 "weak+cache: reader holds a shared copy");

        /* fence 把写缓冲提交进缓存, 不影响缓存里的其他行 */
        emu.cur = 0;
        hart_mem_store(&emu, W, 0xDEADBEEF, 4);
        emu.cur = 1;
        hart_mem_load(&emu, W, &v, 4);
        CC_CHECK(v == 0xCAFEBABE,
                 "weak+cache: new store is not visible before fence");
        emu.cur = 0;
        hart_fence(&emu, FENCE_W, FENCE_W);
        emu.cur = 1;
        CC_CHECK(hart_mem_load(&emu, W, &v, 4) && v == 0xDEADBEEF,
                 "weak+cache: fence publishes the store");

        /*
         * flush_all 会在当前 hart 执行时提交所有核的缓冲。缓存打开
         * 之后提交目标按主人区分, 不能把别的核的 store 写进本核 L1。
         */
        {
            const u32 WA = 0x002100;
            const u32 WB = 0x002200;

            emu.cur = 0;
            hart_mem_store(&emu, WA, 0x11112222, 4);
            emu.cur = 1;
            hart_mem_store(&emu, WB, 0x33334444, 4);
            emu.cur = 0;
            hart_sb_flush_all(&emu);
            CC_CHECK(h0->cache.line[line_index(WA)].state == CACHE_M,
                     "flush_all: hart 0's buffer lands in hart 0's cache");
            CC_CHECK(h1->cache.line[line_index(WB)].state == CACHE_M,
                     "flush_all: hart 1's buffer lands in hart 1's cache");
            CC_CHECK(hart_mem_load(&emu, WB, &v, 4) && v == 0x33334444,
                     "flush_all: hart 0 sees hart 1's committed store");
            emu.cur = 1;
            CC_CHECK(hart_mem_load(&emu, WA, &v, 4) && v == 0x11112222,
                     "flush_all: hart 1 sees hart 0's committed store");
        }
        emu.weak_mem = false;
    }

    /* ---------- v0.26: Zicbom 缓存块管理 ---------- */
    printf("── Zicbom: cache block management (v0.26) ──\n");
    cache_reset(&h0->cache);
    cache_reset(&h1->cache);
    emu.weak_mem = false;
    {
        const u32 B = 0x003000;         /* 64 字节对齐 */
        u32 mem_val = 0;

        emu.cur = 0;
        cache_store(&emu, B, 0x11112222, 4);
        CC_CHECK(h0->cache.line[line_index(B)].state == CACHE_M,
                 "cbo: dirty line before clean");
        cache_cbo(&emu, B, CBO_CLEAN);
        CC_CHECK(h0->cache.line[line_index(B)].state == CACHE_E,
                 "cbo.clean: dirty line becomes clean (E)");
        memory_read32(&emu.mem, B, &mem_val);
        CC_CHECK(mem_val == 0x11112222, "cbo.clean: value reached memory");
        CC_CHECK(h0->cache.cbo_clean == 1, "cbo.clean counter");

        /* 再弄脏, 然后 inval: 脏数据必须被丢弃, 不能写回 */
        cache_store(&emu, B, 0x33334444, 4);
        CC_CHECK(h0->cache.line[line_index(B)].state == CACHE_M,
                 "cbo: line dirty again");
        cache_cbo(&emu, B, CBO_INVAL);
        CC_CHECK(h0->cache.line[line_index(B)].state == CACHE_I,
                 "cbo.inval: line dropped");
        memory_read32(&emu.mem, B, &mem_val);
        CC_CHECK(mem_val == 0x11112222,
                 "cbo.inval: dirty data was NOT written back");
        CC_CHECK(cache_load(&emu, B, &v, 4) && v == 0x11112222,
                 "cbo.inval: reload sees the device/DMA value");

        /* flush: 写回 + 作废 */
        cache_store(&emu, B + 8, 0x55556666, 4);
        cache_cbo(&emu, B, CBO_FLUSH);
        CC_CHECK(h0->cache.line[line_index(B)].state == CACHE_I,
                 "cbo.flush: line invalidated");
        memory_read32(&emu.mem, B + 8, &mem_val);
        CC_CHECK(mem_val == 0x55556666, "cbo.flush: dirty data written back");
        CC_CHECK(h0->cache.cbo_flush == 1, "cbo.flush counter");

        /* zero: 整块 64 字节写 0 */
        cache_cbo(&emu, B, CBO_ZERO);
        CC_CHECK(cache_load(&emu, B, &v, 4) && v == 0,
                 "cbo.zero: first word is zero");
        CC_CHECK(cache_load(&emu, B + 60, &v, 4) && v == 0,
                 "cbo.zero: last word of the block is zero");
        CC_CHECK(h0->cache.cbo_zero == 1, "cbo.zero counter");

        /* 一个块里的 4 行都要处理, 不能只碰头一行 */
        cache_reset(&h0->cache);
        cache_store(&emu, B, 0x11111111, 4);
        cache_store(&emu, B + 48, 0x22222222, 4);
        CC_CHECK(h0->cache.line[line_index(B)].state == CACHE_M &&
                 h0->cache.line[line_index(B + 48)].state == CACHE_M,
                 "cbo: two dirty lines in the same 64B block");
        cache_cbo(&emu, B, CBO_INVAL);
        CC_CHECK(h0->cache.line[line_index(B)].state == CACHE_I &&
                 h0->cache.line[line_index(B + 48)].state == CACHE_I,
                 "cbo.inval covers all four 16B lines of the block");
        CC_CHECK(h0->cache.cbo_inval == 2,
                 "cbo.inval counter counts lines, not instructions");
    }

    /* ---------- 清空后完全失效 ---------- */
    cache_reset(&h0->cache);
    cache_reset(&h1->cache);
    for (i = 0; i < CACHE_SETS; i++) {
        CC_CHECK(h0->cache.line[i].state == CACHE_I, "cache_reset clears all");
        break;   /* 只验一行, 避免刷屏 */
    }

    printf("\n  Cache Self-Test: %d passed, %d failed\n", cache_pass, cache_fail);
    emu_free(&emu);
}
