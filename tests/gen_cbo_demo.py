#!/usr/bin/env python3
"""
生成 Zicbom 缓存块管理 demo ELF (v0.26)。

场景 —— 设备 DMA 改了内存, 但 CPU 缓存里还是旧值:

    1. CPU 先读一遍 x, 把这一行装进 L1
    2. 虚拟 DMA 设备直接把新值写进内存, 不经过 CPU 缓存
    3. CPU 再读 x, 命中的是缓存里的旧值
    4. cbo.inval 丢掉这一行, 再读就拿得到设备写入的新值

输出 "SK":
    S = 读到旧值 (缓存和 DMA 不一致, 符合预期)
    K = cbo.inval 之后读到新值

用法:
    python tests/gen_cbo_demo.py build/cbo_demo.elf
    build/rvemu --cache --cache-stats build/cbo_demo.elf
"""

import sys

from gen_demo_elf import Assembler, write_elf, BASE

UART      = 0x20000000
DMA_ADDR  = 0x10000008      # 写目标物理地址
DMA_DATA  = 0x1000000C      # 写这个寄存器触发 DMA 传输
DATA      = 0x11800         # 64 字节对齐, 满足 CBO 的块地址要求

OLD = 0xAAAAAAAA
NEW = 0x12345678


def print_reg_char(asm, char_reg):
    asm.emit("li32", "t6", UART)
    asm.emit("sb", char_reg, "t6", 0)


def char(asm, value):
    asm.emit("li", "a1", ord(value))
    print_reg_char(asm, "a1")


def exit0(asm):
    asm.emit("li", "a7", 93)
    asm.emit("li", "a0", 0)
    asm.emit("ecall")


def build():
    asm = Assembler()
    asm.label("_start")

    # ---- 1. 让 CPU 缓存先装进旧值 ----
    asm.emit("li32", "s0", DATA)
    asm.emit("li32", "t1", OLD)
    asm.emit("sw", "t1", "s0", 0)
    asm.emit("lw", "t2", "s0", 0)          # 命中, 行留在 L1

    # ---- 2. DMA 设备直接写内存 ----
    asm.emit("li32", "t3", DMA_ADDR)
    asm.emit("sw", "s0", "t3", 0)          # 目标地址
    asm.emit("li32", "t4", DMA_DATA)
    asm.emit("li32", "t5", NEW)
    asm.emit("sw", "t5", "t4", 0)          # 触发 DMA

    # ---- 3. 再读: 缓存命中, 应该还是旧值 ----
    asm.emit("lw", "t6", "s0", 0)
    asm.emit("li32", "a2", OLD)
    asm.emit("bne", "t6", "a2", "stale_bad")
    char(asm, "S")
    asm.emit("j", "after_inval")

    asm.label("stale_bad")
    char(asm, "X")

    # ---- 4. cbo.inval 丢掉旧行, 重新从内存取 ----
    asm.label("after_inval")
    asm.emit("cbo.inval", "s0")
    asm.emit("lw", "t6", "s0", 0)
    asm.emit("li32", "a2", NEW)
    asm.emit("bne", "t6", "a2", "fresh_bad")
    char(asm, "K")
    asm.emit("j", "done")

    asm.label("fresh_bad")
    char(asm, "N")

    asm.label("done")
    char(asm, "\n")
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
