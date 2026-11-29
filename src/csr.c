/**
 * @file    csr.c
 * @brief   RV32I Emulator — CSR 实现
 */

#include "csr.h"
#include "pmp.h"
#include <stdio.h>
#include <string.h>

/* ===================== v0.22: PMP CSR 辅助 ===================== */

static u8 pmp_cfg_byte(const csr_t *csr, int i)
{
    return (u8)((csr->pmpcfg[i / 4] >> (8 * (i % 4))) & 0xFFu);
}

static bool pmp_entry_locked(const csr_t *csr, int i)
{
    return (pmp_cfg_byte(csr, i) & PMP_CFG_L) != 0;
}

/*
 * TOR 条目 i 锁定时, pmpaddr[i-1] 也一起锁住 —— 否则软件可以改下界，
 * 把锁定条目的保护范围挪走。
 */
static bool pmp_prev_locked(const csr_t *csr, int i)
{
    u8 cfg;

    if (i + 1 >= PMP_ENTRIES) {
        return false;
    }
    cfg = pmp_cfg_byte(csr, i + 1);
    return (cfg & PMP_CFG_L) != 0 &&
           ((cfg & PMP_CFG_A_MASK) >> PMP_CFG_A_SHIFT) == PMP_CFG_A_TOR;
}

void csr_init(csr_t *csr)
{
    memset(csr, 0, sizeof(*csr));
}

u32 csr_read(csr_t *csr, u32 addr, bool *ok)
{
    if (ok) *ok = true;

    /* v0.22: PMP 的 4 个 cfg + 16 个 addr */
    if (addr >= CSR_PMPCFG0 && addr <= CSR_PMPCFG3) {
        return csr->pmpcfg[addr - CSR_PMPCFG0];
    }
    if (addr >= CSR_PMPADDR0 && addr <= CSR_PMPADDR15) {
        return csr->pmpaddr[addr - CSR_PMPADDR0];
    }

    switch (addr) {
    case CSR_FFLAGS:   return csr->fflags & 0x1Fu;
    case CSR_FRM:      return csr->frm & 0x7u;
    case CSR_FCSR:     return ((csr->frm & 0x7u) << 5) | (csr->fflags & 0x1Fu);
    case CSR_MSTATUS:  return csr->mstatus;
    case CSR_SSTATUS:  return csr->mstatus & SSTATUS_MASK;
    case CSR_SATP:     return csr->satp;
    case CSR_SIE:      return csr->sie;
    case CSR_STVEC:    return csr->stvec;
    case CSR_SSCRATCH: return csr->sscratch;
    case CSR_SEPC:     return csr->sepc;
    case CSR_SCAUSE:   return csr->scause;
    case CSR_STVAL:    return csr->stval;
    case CSR_SIP:      return csr->sip;
    case CSR_STIMECMP:  return (u32)(csr->stimecmp & 0xFFFFFFFF);
    case CSR_STIMECMPH: return (u32)(csr->stimecmp >> 32);
    case CSR_MEDELEG:  return csr->medeleg;
    case CSR_MIDELEG:  return csr->mideleg;
    case CSR_MIE:      return csr->mie;
    case CSR_MTVEC:    return csr->mtvec;
    case CSR_MSCRATCH: return csr->mscratch;
    case CSR_MEPC:     return csr->mepc;
    case CSR_MCAUSE:   return csr->mcause;
    case CSR_MTVAL:    return csr->mtval;
    case CSR_MIP:      return csr->mip;
    case CSR_MHARTID:  return csr->mhartid;     /* 只读 */
    case CSR_MCYCLE:   return (u32)(csr->mcycle & 0xFFFFFFFF);
    default:
        if (ok) *ok = false;
        return 0;
    }
}

void csr_write(csr_t *csr, u32 addr, u32 val, bool *ok)
{
    if (ok) *ok = true;

    /*
     * v0.22: PMP。已锁定的条目不能再改 —— 包括 cfg 本身。
     * 这里按字节判断: 同一个 pmpcfg CSR 里可能有的条目锁了、有的没锁。
     */
    if (addr >= CSR_PMPCFG0 && addr <= CSR_PMPCFG3) {
        u32 idx = addr - CSR_PMPCFG0;
        u32 nv  = csr->pmpcfg[idx];
        int b;

        for (b = 0; b < 4; b++) {
            int i = (int)(idx * 4u) + b;
            u32 sh = (u32)(8 * b);

            if (!pmp_entry_locked(csr, i)) {
                nv = (nv & ~(0xFFu << sh)) | (val & (0xFFu << sh));
            }
        }
        csr->pmpcfg[idx] = nv;
        return;
    }
    if (addr >= CSR_PMPADDR0 && addr <= CSR_PMPADDR15) {
        int i = (int)(addr - CSR_PMPADDR0);
        if (!pmp_entry_locked(csr, i) && !pmp_prev_locked(csr, i)) {
            csr->pmpaddr[i] = val;
        }
        return;
    }

    switch (addr) {
    case CSR_FFLAGS:   csr->fflags = val & 0x1Fu; break;
    case CSR_FRM:      csr->frm    = val & 0x7u;  break;
    case CSR_FCSR:
        csr->frm    = (val >> 5) & 0x7u;
        csr->fflags = val & 0x1Fu;
        break;
    case CSR_MSTATUS:  csr->mstatus  = val; break;
    /* sstatus 只能改 mstatus 里属于 S 态的那几位 */
    case CSR_SSTATUS:
        csr->mstatus = (csr->mstatus & ~SSTATUS_MASK) | (val & SSTATUS_MASK);
        break;
    case CSR_SIE:      csr->sie      = val & SIP_MASK; break;
    case CSR_STVEC:    csr->stvec    = val & ~0x3u; break;
    case CSR_SSCRATCH: csr->sscratch = val; break;
    case CSR_SEPC:     csr->sepc     = val & ~0x3u; break;
    case CSR_SCAUSE:   csr->scause   = val; break;
    case CSR_STVAL:    csr->stval    = val; break;
    /*
     * sip 里 S 态软件只能写 SSIP; STIP/SEIP 是硬件拉的电平线, 对 S 态
     * 只读。写 0 到 STIP 不会让它消失 —— 来源还在, 下一步照样置起来。
     */
    case CSR_SIP:
        csr->sip = (csr->sip & ~MIP_SSIP) | (val & MIP_SSIP);
        break;
    case CSR_STIMECMP:
        csr->stimecmp = (csr->stimecmp & 0xFFFFFFFF00000000ULL) | (u32)val;
        break;
    case CSR_STIMECMPH:
        csr->stimecmp = (csr->stimecmp & 0xFFFFFFFFULL) | ((u64)val << 32);
        break;
    case CSR_MEDELEG:  csr->medeleg  = val & 0xFFFFu; break;
    case CSR_MIDELEG:  csr->mideleg  = val & 0xFFFFu; break;
    /*
     * satp (v0.4): 只实现 Sv32。MODE 只接受 0 (bare) 和 1 (Sv32),
     * 别的值按规范是 WARL, 这里选择保持原值不变 (拒绝写入)。
     */
    case CSR_SATP:
        if ((val & SATP_MODE_BIT) == 0) {
            csr->satp = 0;                  /* MODE = 0: bare */
        } else {
            /* MODE = 1: Sv32, 保留 ASID[30:22] 和 PPN[21:0] */
            csr->satp = val & (SATP_MODE_BIT | (0x1FFu << 22) | SATP_PPN_MASK);
        }
        break;
    case CSR_MIE:      csr->mie      = val; break;
    case CSR_MTVEC:    csr->mtvec    = val & ~0x3u; break;  /* 低两位是模式 */
    case CSR_MSCRATCH: csr->mscratch = val; break;
    case CSR_MEPC:     csr->mepc     = val & ~0x3u; break;  /* 4 字节对齐 */
    case CSR_MCAUSE:   csr->mcause   = val; break;
    case CSR_MTVAL:    csr->mtval    = val; break;
    /*
     * M 态能直接拉/撤 STIP (真实平台上 M 态固件就是这么转发 S 定时器
     * 中断的)。MSIP/MTIP/MEIP/SEIP 都是外部电平线, 每步由 CLINT/PLIC
     * 重新算, 写 mip 对它们没有意义。
     */
    case CSR_MIP:
        csr->stip_sw = (val & MIP_STIP) ? 1u : 0u;
        csr->mip = (csr->mip & ~MIP_STIP) | (csr->stip_sw ? MIP_STIP : 0u);
        break;
    case CSR_MCYCLE:   csr->mcycle   = (csr->mcycle & 0xFFFFFFFF00000000ULL) | val; break;
    default:
        if (ok) *ok = false;
        break;
    }
}

bool csr_priv_ok(u32 priv, u32 addr)
{
    /* CSR 地址 [9:8]: 00=U, 01=S, 11=M; 未实现的 10 (H) 按 M 处理 */
    u32 need = (addr >> 8) & 0x3u;
    if (need == 2u) {
        need = 3u;
    }
    return priv >= need;
}

bool csr_writable(u32 addr)
{
    return ((addr >> 10) & 0x3u) != 0x3u;
}

void csr_dump(csr_t *csr)
{
    printf("CSR:\n");
    printf("  mstatus  = 0x%08X  (MIE=%u MPIE=%u MPP=%u FS=%u)\n",
           csr->mstatus,
           (csr->mstatus & MSTATUS_MIE) ? 1u : 0u,
           (csr->mstatus & MSTATUS_MPIE) ? 1u : 0u,
           (csr->mstatus & MSTATUS_MPP_MASK) >> 11,
           (csr->mstatus & MSTATUS_FS_MASK) >> MSTATUS_FS_SHIFT);
    printf("  satp     = 0x%08X  (mode=%s root=0x%X)\n",
           csr->satp,
           (csr->satp & 0x80000000u) ? "Sv32" : "bare",
           (csr->satp & 0x003FFFFFu) << 12);
    printf("  mtvec    = 0x%08X\n", csr->mtvec);
    printf("  mepc     = 0x%08X\n", csr->mepc);
    printf("  mcause   = 0x%08X%s\n", csr->mcause,
           (csr->mcause & MCAUSE_IRQ_BIT) ? "  (interrupt)" : "  (exception)");
    printf("  mtval    = 0x%08X\n", csr->mtval);
    printf("  mie/mip  = 0x%08X / 0x%08X\n", csr->mie, csr->mip);
    printf("  mcycle   = %llu\n",   (unsigned long long)csr->mcycle);
    printf("  mhartid  = %u\n",     csr->mhartid);
    printf("  S-mode: sstatus=0x%08X (SIE=%u SPIE=%u SPP=%u SUM=%u FS=%u)\n",
           csr->mstatus & SSTATUS_MASK,
           (csr->mstatus & MSTATUS_SIE) ? 1u : 0u,
           (csr->mstatus & MSTATUS_SPIE) ? 1u : 0u,
           (csr->mstatus & MSTATUS_SPP) ? 1u : 0u,
           (csr->mstatus & MSTATUS_SUM) ? 1u : 0u,
           (csr->mstatus & MSTATUS_FS_MASK) >> MSTATUS_FS_SHIFT);
    printf("  stvec    = 0x%08X  sepc = 0x%08X  scause = 0x%08X  stval = 0x%08X\n",
           csr->stvec, csr->sepc, csr->scause, csr->stval);
    printf("  medeleg  = 0x%08X  mideleg = 0x%08X\n",
           csr->medeleg, csr->mideleg);
    printf("  stimecmp = %llu  (STIP=%u, timer %s)\n",
           (unsigned long long)csr->stimecmp,
           (csr->mip & MIP_STIP) ? 1u : 0u,
           csr->stimecmp ? "armed" : "off");
    printf("  fcsr     = 0x%02X  (frm=%u fflags=0x%02X)\n",
           ((csr->frm & 7u) << 5) | (csr->fflags & 0x1Fu),
           csr->frm & 7u, csr->fflags & 0x1Fu);
}
