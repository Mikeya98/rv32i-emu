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
} cache_t;

#endif /* _RVEMU_CACHE_H */
