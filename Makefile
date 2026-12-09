# 被 include 的 .d 文件里也有规则, 不显式指定的话默认目标会变成
# 第一条 .o 规则（比如 build/csr.o），`make` 就只检查一个文件。
.DEFAULT_GOAL := all

CC       = gcc
CFLAGS   = -Wall -Wextra -std=c11 -O2 -g
INCDIR   = include
SRCDIR   = src
BUILDDIR = build
TARGET   = $(BUILDDIR)/rvemu

SRCS     = $(wildcard $(SRCDIR)/*.c)
OBJS     = $(SRCS:$(SRCDIR)/%.c=$(BUILDDIR)/%.o)
DEPS     = $(OBJS:.o=.d)

# 头文件依赖: 改结构体布局后相关的 .o 必须重编, 否则旧目标文件
# 会按旧偏移读写 (改 regfile_t 时踩过, 表现为 f 寄存器全是 0)
-include $(DEPS)

.PHONY: all clean run test demo debug-demo trap-demo sv32-demo s-demo atomic-demo rvc-demo f-demo d-demo fs-demo multihart-demo ipi-demo plic-demo plic-s-demo stip-demo level-demo sb-demo mp-demo lb-demo pmp-demo tlb-demo cache-demo weak-cache-demo cbo-demo

all: $(TARGET)

$(TARGET): $(OBJS)
	@mkdir -p $(BUILDDIR)
	$(CC) $(CFLAGS) -o $@ $^ -lm

$(BUILDDIR)/%.o: $(SRCDIR)/%.c
	@mkdir -p $(BUILDDIR)
	$(CC) $(CFLAGS) -MMD -MP -I$(INCDIR) -c -o $@ $<

run: $(TARGET)
	$(TARGET) $(BIN)

test: $(TARGET)
	@echo "=== RV32I Emulator Self-Test ==="
	$(TARGET) --selftest

# 生成一个 demo ELF (Python 手写汇编器, 不需要 RISC-V 工具链) 并运行
demo: $(TARGET)
	@mkdir -p $(BUILDDIR)
	python tests/gen_demo_elf.py $(BUILDDIR)/demo.elf
	$(TARGET) $(BUILDDIR)/demo.elf

# trap 框架 demo: ecall 陷入 + mret 返回 + 定时器中断
trap-demo: $(TARGET)
	@mkdir -p $(BUILDDIR)
	python tests/gen_trap_demo.py $(BUILDDIR)/trap_demo.elf
	$(TARGET) $(BUILDDIR)/trap_demo.elf

# Sv32 分页 + U 态 demo: 建页表 → mret 进 U 态 → 缺页/非法指令
sv32-demo: $(TARGET)
	@mkdir -p $(BUILDDIR)
	python tests/gen_sv32_demo.py $(BUILDDIR)/sv32_demo.elf
	$(TARGET) $(BUILDDIR)/sv32_demo.elf

# TLB + ASID + sfence.vma demo: 两个地址空间共用 VA, 按 ASID 命中/失效
tlb-demo: $(TARGET)
	@mkdir -p $(BUILDDIR)
	python tests/gen_tlb_demo.py $(BUILDDIR)/tlb_demo.elf
	$(TARGET) --tlb-stats $(BUILDDIR)/tlb_demo.elf

# MESI 缓存一致性 demo: 双核共享变量, 写者作废读者的行
cache-demo: $(TARGET)
	@mkdir -p $(BUILDDIR)
	python tests/gen_cache_demo.py $(BUILDDIR)/cache_demo.elf
	$(TARGET) --harts 2 --cache --cache-stats $(BUILDDIR)/cache_demo.elf

# S 态 + 异常委托 demo: U ecall → stvec → sret → U
s-demo: $(TARGET)
	@mkdir -p $(BUILDDIR)
	python tests/gen_s_demo.py $(BUILDDIR)/s_demo.elf
	$(TARGET) $(BUILDDIR)/s_demo.elf

# RV32A 原子指令 demo: LR/SC 成功/失败 + AMOADD/AMOMAXU
atomic-demo: $(TARGET)
	@mkdir -p $(BUILDDIR)
	python tests/gen_atomic_demo.py $(BUILDDIR)/atomic_demo.elf
	$(TARGET) $(BUILDDIR)/atomic_demo.elf

# RV32C 压缩指令 demo: 16 位指令 + 一条 ecall
rvc-demo: $(TARGET)
	@mkdir -p $(BUILDDIR)
	python tests/gen_compressed_demo.py $(BUILDDIR)/rvc_demo.elf
	$(TARGET) $(BUILDDIR)/rvc_demo.elf

# RV32F 浮点 demo: fadd/fmul/fsqrt/fcvt + 内存往返
f-demo: $(TARGET)
	@mkdir -p $(BUILDDIR)
	python tests/gen_f_demo.py $(BUILDDIR)/f_demo.elf
	$(TARGET) $(BUILDDIR)/f_demo.elf

# RV32D 双精度 demo: fadd/fmul/fsqrt/fcvt + 64 位内存往返
d-demo: $(TARGET)
	@mkdir -p $(BUILDDIR)
	python tests/gen_d_demo.py $(BUILDDIR)/d_demo.elf
	$(TARGET) $(BUILDDIR)/d_demo.elf

# mstatus.FS demo: 关闭浮点 → 非法指令; 开启 → 执行后变 Dirty
fs-demo: $(TARGET)
	@mkdir -p $(BUILDDIR)
	python tests/gen_fs_demo.py $(BUILDDIR)/fs_demo.elf
	$(TARGET) $(BUILDDIR)/fs_demo.elf

# 双 hart demo: 两个核从同一入口启动, 按 mhartid 分流, AMO 共享计数
multihart-demo: $(TARGET)
	@mkdir -p $(BUILDDIR)
	python tests/gen_multihart_demo.py $(BUILDDIR)/mh_demo.elf
	$(TARGET) --harts 2 $(BUILDDIR)/mh_demo.elf

# 核间中断 demo: hart1 写 CLINT msip 给 hart0 发 IPI, handler 里清掉并打印
ipi-demo: $(TARGET)
	@mkdir -p $(BUILDDIR)
	python tests/gen_ipi_demo.py $(BUILDDIR)/ipi_demo.elf
	$(TARGET) --harts 2 $(BUILDDIR)/ipi_demo.elf

# PLIC 外部中断 demo: 设备门铃触发 3 条中断, 按优先级 claim/complete
plic-demo: $(TARGET)
	@mkdir -p $(BUILDDIR)
	python tests/gen_plic_demo.py $(BUILDDIR)/plic_demo.elf
	$(TARGET) $(BUILDDIR)/plic_demo.elf

# S 态外部中断 + WFI demo: M 委托 SEI, S 态 WFI 等 hart1 拉门铃
plic-s-demo: $(TARGET)
	@mkdir -p $(BUILDDIR)
	python tests/gen_plic_s_demo.py $(BUILDDIR)/plic_s_demo.elf
	$(TARGET) --harts 2 $(BUILDDIR)/plic_s_demo.elf

# S 态定时器中断 demo: stimecmp 到点 → STIP → stvec, WFI 等待/唤醒
stip-demo: $(TARGET)
	@mkdir -p $(BUILDDIR)
	python tests/gen_stip_demo.py $(BUILDDIR)/stip_demo.elf
	$(TARGET) $(BUILDDIR)/stip_demo.elf

# 电平设备 demo: complete 后线还高 → 重报, 清线后停止 (中断风暴)
level-demo: $(TARGET)
	@mkdir -p $(BUILDDIR)
	python tests/gen_level_demo.py $(BUILDDIR)/level_demo.elf
	$(TARGET) $(BUILDDIR)/level_demo.elf

# v0.18 litmus: store buffering (弱模型输出 00, SC 输出 11)
sb-demo: $(TARGET)
	@mkdir -p $(BUILDDIR)
	python tests/gen_litmus_demo.py sb $(BUILDDIR)/litmus_sb.elf
	$(TARGET) --harts 2 --mem-model weak $(BUILDDIR)/litmus_sb.elf

# v0.18 litmus: message passing (有 fence 输出 11, 去掉 fence 输出 10)
mp-demo: $(TARGET)
	@mkdir -p $(BUILDDIR)
	python tests/gen_litmus_demo.py mp $(BUILDDIR)/litmus_mp.elf
	python tests/gen_litmus_demo.py mp-nofence $(BUILDDIR)/litmus_mp_nofence.elf
	$(TARGET) --harts 2 --mem-model weak $(BUILDDIR)/litmus_mp.elf
	$(TARGET) --harts 2 --mem-model weak $(BUILDDIR)/litmus_mp_nofence.elf

# v0.25 litmus: 弱内存模型叠加在 MESI 缓存上
#   SB 在写缓冲里还没提交 → 仍然 00; fence 提交进 L1 后 → 11
weak-cache-demo: $(TARGET)
	@mkdir -p $(BUILDDIR)
	python tests/gen_litmus_demo.py sb $(BUILDDIR)/litmus_sb.elf
	python tests/gen_litmus_demo.py sb-fence $(BUILDDIR)/litmus_sb_fence.elf
	$(TARGET) --harts 2 --mem-model weak --cache-stats $(BUILDDIR)/litmus_sb.elf
	$(TARGET) --harts 2 --mem-model weak --cache $(BUILDDIR)/litmus_sb_fence.elf

# v0.26 Zicbom: DMA 直接改内存, CPU 缓存里仍是旧值; cbo.inval 之后读到新值
cbo-demo: $(TARGET)
	@mkdir -p $(BUILDDIR)
	python tests/gen_cbo_demo.py $(BUILDDIR)/cbo_demo.elf
	$(TARGET) --cache $(BUILDDIR)/cbo_demo.elf
	$(TARGET) --cache --cache-stats $(BUILDDIR)/cbo_demo.elf

# v0.19 litmus: load buffering
#   SC → 00, 弱模型默认 (无 load 缓冲) → 00, --lb-lag 16 → 11
lb-demo: $(TARGET)
	@mkdir -p $(BUILDDIR)
	python tests/gen_litmus_demo.py lb $(BUILDDIR)/litmus_lb.elf
	$(TARGET) --harts 2 --mem-model sc $(BUILDDIR)/litmus_lb.elf
	$(TARGET) --harts 2 --mem-model weak $(BUILDDIR)/litmus_lb.elf
	$(TARGET) --harts 2 --mem-model weak --lb-lag 16 $(BUILDDIR)/litmus_lb.elf

# v0.22 PMP: 默认放行 / 未锁定不约束 M 态 / 锁定后 M 态写故障 / CSR 写保护
pmp-demo: $(TARGET)
	@mkdir -p $(BUILDDIR)
	python tests/gen_pmp_demo.py $(BUILDDIR)/pmp_demo.elf
	$(TARGET) $(BUILDDIR)/pmp_demo.elf

# 在调试器里打开同一个 demo
debug-demo: $(TARGET)
	@mkdir -p $(BUILDDIR)
	python tests/gen_demo_elf.py $(BUILDDIR)/demo.elf
	$(TARGET) -d $(BUILDDIR)/demo.elf

clean:
	rm -rf $(BUILDDIR)
