#!/usr/bin/env python3
"""
生成一个演示 PMP 的 RV32IM ELF (v0.22)。

程序全部跑在 M 态，验证四件事：

    1. 复位默认条目 0 是"全放行"的 NAPOT（等价于固件预先配好内存）
    2. 未锁定的条目只约束 S/U 态，M 态照常读写
    3. 锁定之后 M 态也被约束：往里写会触发 store access fault,
       fault handler 跳过这条 store 再 mret 回来
    4. 锁定条目的 pmpcfg 不能再被写改掉

预期输出:
    PAOLRK
        P  复位默认 pmpcfg0=0x1F / pmpaddr0=0xFFFFFFFF
        A  M 态写未锁定区域成功
        O  M 态写区域之外成功（没有条目匹配）
        L  锁定只读区域后 M 态写 → mcause=7, mtval=0x1000
        R  故障的 store 没有生效，读回旧值
        K  已锁定的 pmpcfg0 写不进去

用法:
    python tests/gen_pmp_demo.py build/pmp_demo.elf
"""

import sys

from gen_demo_elf import Assembler, write_elf, BASE

# CSR
MSTATUS = 0x300
MTVEC   = 0x305
MEPC    = 0x341
MCAUSE  = 0x342
MTVAL   = 0x343
PMPCFG0 = 0x3A0
PMPADDR0 = 0x3B0

UART = 0x20000000

MCAUSE_STORE_ACCESS = 7


def build():
    asm = Assembler()

    asm.label("_start")

    # handler 先装好：后面那条故意失败的 store 要能跳进来
    asm.emit("li32", "t0", "handler")
    asm.emit("csrw", MTVEC, "t0")

    # ---- 1. 复位默认条目 ----
    asm.emit("csrr", "t0", PMPCFG0)
    asm.emit("li", "t1", 0x1F)              # NAPOT | RWX
    asm.emit("beq", "t0", "t1", "p_ok")
    asm.emit("j", "fail")
    asm.label("p_ok")
    asm.emit("csrr", "t0", PMPADDR0)
    asm.emit("li32", "t1", 0xFFFFFFFF)
    asm.emit("beq", "t0", "t1", "p_ok2")
    asm.emit("j", "fail")
    asm.label("p_ok2")
    asm.emit("li32", "t0", UART)
    asm.emit("li", "t1", ord('P'))
    asm.emit("sb", "t1", "t0", 0)

    # ---- 2. 配置条目 0：4KB @ 0x1000，RW，未锁定 ----
    asm.emit("li32", "t0", 0x5FF)           # (0x1000>>2) | 0x1FF
    asm.emit("csrw", PMPADDR0, "t0")
    asm.emit("li", "t0", 0x1B)              # NAPOT | RW
    asm.emit("csrw", PMPCFG0, "t0")

    # M 态写未锁定区域：放行
    asm.emit("li32", "t1", 0x1000)
    asm.emit("li", "t2", 0x41)
    asm.emit("sw", "t2", "t1", 0)
    asm.emit("lw", "t3", "t1", 0)
    asm.emit("li", "t4", 0x41)
    asm.emit("beq", "t3", "t4", "a_ok")
    asm.emit("j", "fail")
    asm.label("a_ok")
    asm.emit("li32", "t0", UART)
    asm.emit("li", "t1", ord('A'))
    asm.emit("sb", "t1", "t0", 0)

    # M 态写区域之外：没有条目匹配，M 态放行
    asm.emit("li32", "t1", 0x2000)
    asm.emit("li", "t2", 0x42)
    asm.emit("sw", "t2", "t1", 0)
    asm.emit("lw", "t3", "t1", 0)
    asm.emit("li", "t4", 0x42)
    asm.emit("beq", "t3", "t4", "o_ok")
    asm.emit("j", "fail")
    asm.label("o_ok")
    asm.emit("li32", "t0", UART)
    asm.emit("li", "t1", ord('O'))
    asm.emit("sb", "t1", "t0", 0)

    # ---- 3. 改成只读并锁定：M 态写 → store access fault ----
    asm.emit("li", "t0", 0x99)              # NAPOT | R | L
    asm.emit("csrw", PMPCFG0, "t0")

    asm.emit("li32", "t1", 0x1000)
    asm.emit("li", "t2", 0x43)
    asm.emit("sw", "t2", "t1", 0)           # ← 这里触发 mcause=7

    # handler 回来之后读回旧值：故障的 store 没生效
    asm.emit("li32", "t1", 0x1000)
    asm.emit("lw", "t3", "t1", 0)
    asm.emit("li", "t4", 0x41)
    asm.emit("beq", "t3", "t4", "r_ok")
    asm.emit("j", "fail")
    asm.label("r_ok")
    asm.emit("li32", "t0", UART)
    asm.emit("li", "t1", ord('R'))
    asm.emit("sb", "t1", "t0", 0)

    # ---- 4. 锁定条目的 cfg 不能再改 ----
    asm.emit("mv", "t0", "zero")
    asm.emit("csrw", PMPCFG0, "t0")
    asm.emit("csrr", "t0", PMPCFG0)
    asm.emit("li", "t1", 0x99)
    asm.emit("beq", "t0", "t1", "k_ok")
    asm.emit("j", "fail")
    asm.label("k_ok")
    asm.emit("li32", "t0", UART)
    asm.emit("li", "t1", ord('K'))
    asm.emit("sb", "t1", "t0", 0)
    asm.emit("li", "t1", ord('\n'))
    asm.emit("sb", "t1", "t0", 0)

    # ---- 收尾：装回宿主系统调用路径退出 ----
    asm.emit("mv", "t0", "zero")
    asm.emit("csrw", MTVEC, "t0")
    asm.emit("li", "a0", 0)
    asm.emit("li32", "a7", 93)
    asm.emit("ecall")

    # ---- 失败 ----
    asm.label("fail")
    asm.emit("li32", "t0", UART)
    asm.emit("li", "t1", ord('F'))
    asm.emit("sb", "t1", "t0", 0)
    asm.emit("li", "t1", ord('\n'))
    asm.emit("sb", "t1", "t0", 0)
    asm.emit("mv", "t0", "zero")
    asm.emit("csrw", MTVEC, "t0")
    asm.emit("li", "a0", 1)
    asm.emit("li32", "a7", 93)
    asm.emit("ecall")

    # ---- access fault handler ----
    asm.label("handler")
    asm.emit("csrr", "t0", MCAUSE)
    asm.emit("li", "t1", MCAUSE_STORE_ACCESS)
    asm.emit("bne", "t0", "t1", "bad")

    asm.emit("csrr", "t0", MTVAL)
    asm.emit("li32", "t1", 0x1000)
    asm.emit("bne", "t0", "t1", "bad")

    asm.emit("li32", "t0", UART)
    asm.emit("li", "t1", ord('L'))
    asm.emit("sb", "t1", "t0", 0)

    # 跳过出错的 sw
    asm.emit("csrr", "t0", MEPC)
    asm.emit("addi", "t0", "t0", 4)
    asm.emit("csrw", MEPC, "t0")
    asm.emit("mret")

    asm.label("bad")
    asm.emit("li32", "t0", UART)
    asm.emit("li", "t1", ord('!'))
    asm.emit("sb", "t1", "t0", 0)
    asm.emit("mv", "t0", "zero")
    asm.emit("csrw", MTVEC, "t0")
    asm.emit("li", "a0", 2)
    asm.emit("li32", "a7", 93)
    asm.emit("ecall")

    return asm.assemble(BASE)


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else "pmp_demo.elf"
    code, labels = build()
    write_elf(out, code, labels["_start"])
    print("[gen] labels:", {k: hex(v) for k, v in labels.items()})


if __name__ == "__main__":
    main()
