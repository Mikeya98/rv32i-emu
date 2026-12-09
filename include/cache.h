/**
 * @file    cache.h
 * @brief   RV32I Emulator — 每个 hart 的 L1 缓存 (v0.24)
 *
 * 直映射、16 字节行、64 组的写回缓存。按物理地址索引, 和 MMU 的
 * 虚拟地址无关; TLB 命中之后才到这一层。
 *
 * 一致性用 MESI + 总线监听 (snooping): 每个 hart 自己维护状态,
 * 别的 hart 发起总线事务时, 所有 hart 的缓存被逐个检查, 该写回的
 * 写回、该降级的降级。共享内存 (memory_t) 是最终的一致性点。
 *
 * 状态:
 *   I — 无效, 行里没有数据
 *   S — 共享, 可能还有别的 hart 也有干净副本
 *   E — 独占且干净, 只有本 hart 有, 且和内存一致
 *   M — 已修改, 只有本 hart 有, 内存里的值是旧的
 */

#ifndef _RVEMU_CACHE_H
#define _RVEMU_CACHE_H

#include "types.h"

#define CACHE_LINE_SIZE 16      /* 字节 */
#define CACHE_SETS      64      /* 直映射: 每组一行, 共 1KB */

/*
 * v0.26: Zicbom 缓存块管理。
 *
 * CBO 指令作用在一个 64 字节的 cache block 上 (规范规定的块大小),
 * 和上面 16 字节的 L1 行是两层概念: 一个块覆盖 4 行。汇编里的
 * 助记符是 cbo.inval / cbo.clean / cbo.flush / cbo.zero。
 */
#define CBO_BLOCK_SIZE  64

#define CBO_INVAL       0       /* 丢弃本核副本, 不写回 */
#define CBO_CLEAN       1       /* 脏行写回, 副本保留 */
#define CBO_FLUSH       2       /* 脏行写回, 然后作废 */
#define CBO_ZERO        4       /* 把整块写成 0 (普通 store 语义) */

typedef enum {
    CACHE_I = 0,
    CACHE_S,
    CACHE_E,
    CACHE_M
} cache_state_t;

typedef struct {
    u8  state;                  /* cache_state_t */
    u32 tag;                    /* 行地址 / CACHE_SETS */
    u8  data[CACHE_LINE_SIZE];
} cache_line_t;

typedef struct {
    cache_line_t line[CACHE_SETS];

    /* 统计 (演示/文章用) */
    u64 hits;
    u64 misses;
    u64 evictions;              /* 被替换掉的有效行数 */
    u64 writebacks;             /* 脏行写回内存的次数 */
    u64 invalidations;          /* 被别的 hart 的总线事务作废的次数 */
    u64 bus_rd;                 /* 本 hart 发出的 BusRd */
    u64 bus_rdx;                /* 本 hart 发出的 BusRdX (读-改写) */
    u64 bus_upgr;               /* 本 hart 发出的 BusUpgr (S→M 升级) */

    /* v0.26: CBO 指令处理过的 cache 行数 */
    u64 cbo_inval;
    u64 cbo_clean;
    u64 cbo_flush;
    u64 cbo_zero;
} cache_t;

#endif /* _RVEMU_CACHE_H */
