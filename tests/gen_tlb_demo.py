#!/usr/bin/env python3
"""
生成一个演示 Sv32 TLB + ASID + sfence.vma 的 RV32IM ELF。

两个地址空间共用同一个虚拟地址 0x40000000, 但映射到不同的物理页:
    ASID 1 / ROOT1:  VA 0x40000000 → PA 0x00088000, 内容 'A'
    ASID 2 / ROOT2:  VA 0x40000000 → PA 0x0008A000, 内容 'B'

U 态程序依次做六件事:
    1. satp=ASID1, 读 VA          → 'A'   (第一次翻译, TLB miss)
    2. ecall 切 ASID2 (不 sfence), 读 VA → 'B' (ASID 不同 → miss)
    3. ecall 切回 ASID1 (不 sfence), 读 VA → 'A' (ASID1 的项还在 → hit)
    4. ecall 改 PTE 指向 DATA2 + sfence x0,x0, 读 VA → 'B'
    5. ecall 改回 DATA1 但不 sfence, 读 VA → 'B' (旧翻译还在 TLB 里)
    6. ecall 执行 sfence.vma VA, ASID1, 读 VA → 'A'

预期输出:
    ABABTA

第 5 步是反面教材: 改页表不 sfence, 硬件看不到新映射。第 6 步用
带操作数的 sfence.vma 只失效这一页、这一个 ASID 的翻译。

用法:
    python tests/gen_tlb_demo.py build/tlb_demo.elf
"""

import sys

from gen_demo_elf import Assembler, write_elf, BASE

# CSR
MSTATUS = 0x300
MTVEC   = 0x305
MEPC    = 0x341
MCAUSE  = 0x342
SATP    = 0x180

UART = 0x20000000

# 物理地址
ROOT1   = 0x80000
L2_CODE = 0x81000
L2_1    = 0x82000
DATA1   = 0x88000           # 内容 'A'
ROOT2   = 0x84000
L2_2    = 0x85000
DATA2   = 0x8A000           # 内容 'B'

VA      = 0x40000000
VA_CODE = 0x00010000

# PTE 位
V = 1 << 0
R = 1 << 1
W = 1 << 2
X = 1 << 3
U = 1 << 4

SATP1 = 0x80000000 | (1 << 22) | (ROOT1 >> 12)
SATP2 = 0x80000000 | (2 << 22) | (ROOT2 >> 12)


def pte(pa, flags):
    return ((pa >> 12) << 10) | flags


def sfence(rs1, rs2):
    """sfence.vma rs1, rs2 的编码"""
    return (0x09 << 25) | (rs2 << 20) | (rs1 << 15) | 0x73


def build():
    asm = Assembler()

    # ==================== M 态: 准备两个地址空间 ====================
    asm.label("_start")

    # 两个数据页各写一个字符
    asm.emit("li32", "t0", DATA1)
    asm.emit("li", "t1", ord('A'))
    asm.emit("sb", "t1", "t0", 0)

    asm.emit("li32", "t0", DATA2)
    asm.emit("li", "t1", ord('B'))
    asm.emit("sb", "t1", "t0", 0)

    # 两张根表: ROOT1 / ROOT2 都把代码段指向同一个 L2_CODE
    for root in (ROOT1, ROOT2):
        asm.emit("li32", "t0", pte(L2_CODE, V))
        asm.emit("li32", "t1", root + 0 * 4)
        asm.emit("sw", "t0", "t1", 0)

    # ROOT1[0x100] → L2_1, ROOT2[0x100] → L2_2
    asm.emit("li32", "t0", pte(L2_1, V))
    asm.emit("li32", "t1", ROOT1 + 0x100 * 4)
    asm.emit("sw", "t0", "t1", 0)

    asm.emit("li32", "t0", pte(L2_2, V))
    asm.emit("li32", "t1", ROOT2 + 0x100 * 4)
    asm.emit("sw", "t0", "t1", 0)

    # 代码页 (identity) 在 L2_CODE[0x10]
    asm.emit("li32", "t0", pte(VA_CODE, V | R | X | U))
    asm.emit("li32", "t1", L2_CODE + 0x10 * 4)
    asm.emit("sw", "t0", "t1", 0)

    # 两个地址空间的数据页
    asm.emit("li32", "t0", pte(DATA1, V | R | W | U))
    asm.emit("li32", "t1", L2_1 + 0 * 4)
    asm.emit("sw", "t0", "t1", 0)

    asm.emit("li32", "t0", pte(DATA2, V | R | W | U))
    asm.emit("li32", "t1", L2_2 + 0 * 4)
    asm.emit("sw", "t0", "t1", 0)

    # 打开 Sv32 (ASID 1), 装 M 态 handler, 进 U 态
    asm.emit("li32", "t0", SATP1)
    asm.emit("csrw", SATP, "t0")

    asm.emit("li32", "t0", "handler")
    asm.emit("csrw", MTVEC, "t0")

    asm.emit("li32", "t0", "user_start")
    asm.emit("csrw", MEPC, "t0")
    asm.emit("csrw", MSTATUS, "zero")       # MPP = U
    asm.emit("mret")

    # ==================== U 态 ====================
    asm.label("user_start")

    # ---- 1. ASID1: 读 VA → 'A' ----
    asm.emit("li32", "t0", VA)
    asm.emit("lw", "t1", "t0", 0)
    asm.emit("li", "t2", ord('A'))
    asm.emit("beq", "t1", "t2", "p1")
    asm.emit("j", "bad")
    asm.label("p1")
    asm.emit("li", "a1", ord('A'))
    asm.emit("li", "a0", 0)
    asm.emit("ecall")

    # ---- 2. 切到 ASID2 (不 sfence), 读 VA → 'B' ----
    asm.emit("li", "a0", 10)
    asm.emit("ecall")
    asm.emit("li32", "t0", VA)
    asm.emit("lw", "t1", "t0", 0)
    asm.emit("li", "t2", ord('B'))
    asm.emit("beq", "t1", "t2", "p2")
    asm.emit("j", "bad")
    asm.label("p2")
    asm.emit("li", "a1", ord('B'))
    asm.emit("li", "a0", 0)
    asm.emit("ecall")

    # ---- 3. 切回 ASID1 (不 sfence), 读 VA → 'A' ----
    asm.emit("li", "a0", 11)
    asm.emit("ecall")
    asm.emit("li32", "t0", VA)
    asm.emit("lw", "t1", "t0", 0)
    asm.emit("li", "t2", ord('A'))
    asm.emit("beq", "t1", "t2", "p3")
    asm.emit("j", "bad")
    asm.label("p3")
    asm.emit("li", "a1", ord('A'))
    asm.emit("li", "a0", 0)
    asm.emit("ecall")

    # ---- 4. 改 PTE 指向 DATA2 + sfence 全刷, 读 VA → 'B' ----
    asm.emit("li", "a0", 1)
    asm.emit("ecall")
    asm.emit("li32", "t0", VA)
    asm.emit("lw", "t1", "t0", 0)
    asm.emit("li", "t2", ord('B'))
    asm.emit("beq", "t1", "t2", "p4")
    asm.emit("j", "bad")
    asm.label("p4")
    asm.emit("li", "a1", ord('B'))
    asm.emit("li", "a0", 0)
    asm.emit("ecall")

    # ---- 5. 改回 DATA1 但不 sfence: TLB 里还是旧翻译 → 'B' (stale) ----
    asm.emit("li", "a0", 2)
    asm.emit("ecall")
    asm.emit("li32", "t0", VA)
    asm.emit("lw", "t1", "t0", 0)
    asm.emit("li", "t2", ord('B'))
    asm.emit("beq", "t1", "t2", "p5")
    asm.emit("j", "bad")
    asm.label("p5")
    asm.emit("li", "a1", ord('T'))
    asm.emit("li", "a0", 0)
    asm.emit("ecall")

    # ---- 6. sfence.vma VA, ASID1: 只刷这一页 → 'A' ----
    asm.emit("li", "a0", 3)
    asm.emit("ecall")
    asm.emit("li32", "t0", VA)
    asm.emit("lw", "t1", "t0", 0)
    asm.emit("li", "t2", ord('A'))
    asm.emit("beq", "t1", "t2", "p6")
    asm.emit("j", "bad")
    asm.label("p6")
    asm.emit("li", "a1", ord('A'))
    asm.emit("li", "a0", 0)
    asm.emit("ecall")

    # ---- 退出 ----
    asm.emit("li", "a0", 9)
    asm.emit("ecall")

    # 任何一步对不上: 打印 'x' 后退出
    asm.label("bad")
    asm.emit("li", "a1", ord('x'))
    asm.emit("li", "a0", 0)
    asm.emit("ecall")
    asm.emit("li", "a0", 9)
    asm.emit("ecall")

    # ==================== M 态 handler ====================
    asm.label("handler")
    asm.emit("csrr", "t0", MCAUSE)
    asm.emit("li", "t1", 8)                 # ecall from U
    asm.emit("beq", "t0", "t1", "h_ecall")
    asm.emit("j", "bad")

    asm.label("h_ecall")
    asm.emit("beq", "a0", "zero", "h_print")
    asm.emit("li", "t1", 10)
    asm.emit("beq", "a0", "t1", "h_asid2")
    asm.emit("li", "t1", 11)
    asm.emit("beq", "a0", "t1", "h_asid1")
    asm.emit("li", "t1", 1)
    asm.emit("beq", "a0", "t1", "h_map2")
    asm.emit("li", "t1", 2)
    asm.emit("beq", "a0", "t1", "h_map1")
    asm.emit("li", "t1", 3)
    asm.emit("beq", "a0", "t1", "h_sfence")
    asm.emit("li", "t1", 9)
    asm.emit("beq", "a0", "t1", "h_exit")
    asm.emit("j", "bad")

    # a0 = 0: 打印 a1
    asm.label("h_print")
    asm.emit("li32", "t0", UART)
    asm.emit("sb", "a1", "t0", 0)
    asm.emit("j", "h_ret")

    # 切 ASID2 / ASID1 (不同 ASID, 不需要 sfence)
    asm.label("h_asid2")
    asm.emit("li32", "t0", SATP2)
    asm.emit("csrw", SATP, "t0")
    asm.emit("j", "h_ret")

    asm.label("h_asid1")
    asm.emit("li32", "t0", SATP1)
    asm.emit("csrw", SATP, "t0")
    asm.emit("j", "h_ret")

    # 把 L2_1[0] 改成 DATA2, 然后全刷
    asm.label("h_map2")
    asm.emit("li32", "t0", pte(DATA2, V | R | W | U))
    asm.emit("li32", "t1", L2_1)
    asm.emit("sw", "t0", "t1", 0)
    asm.emit("word", sfence(0, 0))
    asm.emit("j", "h_ret")

    # 改回 DATA1, 故意不 sfence
    asm.label("h_map1")
    asm.emit("li32", "t0", pte(DATA1, V | R | W | U))
    asm.emit("li32", "t1", L2_1)
    asm.emit("sw", "t0", "t1", 0)
    asm.emit("j", "h_ret")

    # sfence.vma VA, ASID1: 只刷这一页这一个 ASID
    asm.label("h_sfence")
    asm.emit("li32", "t0", VA)              # rs1 = VA
    asm.emit("li", "t1", 1)                 # rs2 = ASID 1
    asm.emit("word", sfence(5, 6))           # t0 = x5, t1 = x6
    asm.emit("j", "h_ret")

    asm.label("h_ret")
    asm.emit("csrr", "t0", MEPC)
    asm.emit("addi", "t0", "t0", 4)
    asm.emit("csrw", MEPC, "t0")
    asm.emit("mret")

    # 收尾: 打印换行, 回 M 态, 用宿主 ecall 退出
    asm.label("h_exit")
    asm.emit("li32", "t0", UART)
    asm.emit("li", "t1", ord('\n'))
    asm.emit("sb", "t1", "t0", 0)

    asm.emit("li", "t0", 0)
    asm.emit("csrw", MTVEC, "t0")           # mtvec=0 → 宿主 ecall
    asm.emit("li32", "t0", 0x1800)
    asm.emit("csrs", MSTATUS, "t0")         # MPP = M
    asm.emit("li32", "t0", "exit_stub")
    asm.emit("csrw", MEPC, "t0")
    asm.emit("mret")

    asm.label("exit_stub")
    asm.emit("li", "a0", 0)
    asm.emit("li32", "a7", 93)
    asm.emit("ecall")

    return asm.assemble(BASE)


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else "tlb_demo.elf"
    code, labels = build()
    write_elf(out, code, labels["_start"])
    print("[gen] labels:", {k: hex(v) for k, v in labels.items()})


if __name__ == "__main__":
    main()
