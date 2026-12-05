#!/usr/bin/env python3
"""
生成 MESI 缓存一致性 demo ELF (v0.24)。

    P0:  x = 5;  y = 1
    P1:  r = x            (先把 x 读进自己的缓存)
         等 y != 0
         r = x            (x 的行已被 P0 作废, 必须重新取)
         打印 r

指令交错是确定性的 (每轮两个 hart 各执行一条):

    P1 的第一次 load x 发生在 P0 的 store x 之前, 所以它拿到的是旧值 0,
    缓存在 S 状态; P0 的 store 通过 BusUpgr/BusRdX 把 P1 的副本作废;
    P1 等到 y 之后重新 load x, 走一遍 miss + 总线监听, 读到 5。

用法:
    python tests/gen_cache_demo.py build/cache_demo.elf
    build/rvemu --harts 2 --cache --cache-stats build/cache_demo.elf
"""

import sys

from gen_demo_elf import Assembler, write_elf, BASE

UART = 0x20000000
MISA_MHARTID = 0xF14

# 两个地址放在不同的 cache line, 避免 x 和 y 相互影响
X = 0x14000
Y = 0x14040


def mhartid(asm, rd):
    asm.emit("csrr", rd, MISA_MHARTID)


def print_char(asm, char_reg):
    asm.emit("li32", "t6", UART)
    asm.emit("sb", char_reg, "t6", 0)


def exit0(asm):
    asm.emit("li", "a7", 93)
    asm.emit("li", "a0", 0)
    asm.emit("ecall")


def build():
    asm = Assembler()
    asm.label("_start")
    mhartid(asm, "t0")
    asm.emit("bnez", "t0", "p1")

    # ---- P0: x = 5; y = 1 ----
    asm.emit("li", "t1", 5)
    asm.emit("li32", "t2", X)
    asm.emit("sw", "t1", "t2", 0)
    asm.emit("li", "t1", 1)
    asm.emit("li32", "t3", Y)
    asm.emit("sw", "t1", "t3", 0)
    exit0(asm)

    # ---- P1: 预读 x -> 等 y -> 重读 x -> 打印 ----
    asm.label("p1")
    asm.emit("li32", "s0", X)
    asm.emit("lw", "s1", "s0", 0)           # 旧值 0, 装进 S 状态
    asm.emit("li32", "s2", Y)
    asm.label("wait")
    asm.emit("lw", "t1", "s2", 0)
    asm.emit("beq", "t1", "zero", "wait")
    asm.emit("lw", "t2", "s0", 0)           # 行被作废过, 必须重新取
    asm.emit("addi", "t2", "t2", 48)        # -> '5'
    print_char(asm, "t2")
    asm.emit("li", "a0", 10)                # newline
    print_char(asm, "a0")
    exit0(asm)

    code, labels = asm.assemble(BASE)
    return code, labels["_start"]


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 1

    code, entry = build()
    write_elf(sys.argv[1], code, entry)
    return 0


if __name__ == "__main__":
    sys.exit(main())
