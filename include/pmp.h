/**
 * @file    pmp.h
 * @brief   RV32I Emulator — PMP 物理内存保护 (v0.22)
 *
 * PMP (Physical Memory Protection) 是 RISC-V 特权架构里的一层
 * 最底层访问控制。它检查的是**物理地址**，在 MMU 翻译之后生效：
 *
 *     CPU → MMU（虚拟→物理）→ PMP（物理地址允许吗？）→ 内存
 *
 * 16 个条目，每个条目有自己的地址匹配方式和 R/W/X 权限。
 * 访问命中最低编号的条目后，就由那一条决定允许还是拒绝；不命中时：
 *   - M 态放行（M 态只受 locked 条目约束）
 *   - S/U 态拒绝（因为实现里存在 PMP 条目）
 *
 * 本模拟器为了兼容已有 demo，复位时在条目 0 放了一条"全放行"的
 * NAPOT 条目，等价于真实板子上 OpenSBI 进 S 态之前做的事。测试
 * 可以把这条清掉，观察 S/U 态的默认拒绝行为。
 */

#ifndef _RVEMU_PMP_H
#define _RVEMU_PMP_H

#include "types.h"
#include "csr.h"

#define PMP_ENTRIES     16      /* 8 位 cfg × 4 个 CSR，共 16 个 */

/* pmpcfg 字节里的位 */
#define PMP_CFG_R       0x01u   /* 读允许 */
#define PMP_CFG_W       0x02u   /* 写允许 */
#define PMP_CFG_X       0x04u   /* 取指允许 */
#define PMP_CFG_A_SHIFT 3
#define PMP_CFG_A_MASK  0x18u
#define PMP_CFG_A_OFF   0u      /* 不匹配任何地址 */
#define PMP_CFG_A_TOR   1u      /* top of range: [prev pmpaddr, this) */
#define PMP_CFG_A_NA4   2u      /* 4 字节 */
#define PMP_CFG_A_NAPOT 3u      /* 2 的幂大小, 自然对齐 */
#define PMP_CFG_L       0x80u   /* locked: 连 M 态也检查, 且不能再改 */

/**
 * @brief 检查一次物理访问是否被 PMP 允许
 *
 * @param csr   当前 hart 的 CSR（PMP 配置是 per-hart 的）
 * @param priv  访问时的特权级（M=3/S=1/U=0）
 * @param pa    起始物理地址
 * @param size  访问字节数（1/2/4/8）
 * @param acc   访问类型，和 access_t 一致：0=取指 1=读 2=写
 *
 * 一次访问的所有字节都必须被允许；跨条目边界时逐字节检查。
 */
bool pmp_check(const csr_t *csr, u32 priv, u32 pa, u32 size, int acc);

/** 复位 PMP：清空所有条目，然后放一条覆盖全地址空间的 RWX NAPOT */
void pmp_reset(csr_t *csr);

/** PMP 自测（匹配方式 / 权限 / M 态 lock / S-U 默认拒绝 / CSR 锁定） */
void pmp_selftest(void);

#endif /* _RVEMU_PMP_H */
