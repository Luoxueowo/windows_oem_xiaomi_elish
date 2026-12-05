// SPDX-License-Identifier: MIT
/*
 * pepepss.h — pure logic of module 3 "EPSS direct", elishpep 3.0.0.27.
 *
 * No kernel/WDK dependencies, like peptscap.h (which it uses: sensors, 75/80 degC levels, readback). Included by
 * elishpep_epss.h (driver, PASSIVE timer 1 s) and test/epsssim.c, test/epssglue.c (host).
 *
 * Why: without E2 (PPM perf disabled by the PepMode bit or not provided by the kernel) UEFI leaves the domains on rows 13/0/0 =
 * 1516.8 / 710.4 / 844.8 MHz -- the same problem as on other SM8250 devices (prime core stuck at 825 MHz).
 * Mode 2 in such a boot sets a FIXED LUT row per domain (EpssIdx) with the same 75/80 degC ceilings as the TSENS cap.
 * With E2 the module NEVER writes (two owners of +0x320 are forbidden): mode 1 (log) only.
 *
 * Mode 1 (log only, no new MMIO): seconds per domain temperature band and, from them, seconds when LMh held L below the
 * requested one (the LMh threshold on pipa is unknown), foreign +0x320 changes without our write, the "shadow" target of mode 2.
 */
#ifndef PEPEPSS_H
#define PEPEPSS_H

#include "peptscap.h"

#define EPS_DOMS      3
#define EPS_NONE      0xFFu              /* "none" (index / ceiling) */
#define EPS_BANDS     8                  /* <60, 60-69, 70-74, 75-79, 80-84, 85-89, >=90 degC, none */
#define EPS_KEY       0x32535045u        /* EpssKey: "EPS2" little-endian, double key of mode 2 */
#ifndef EPS_WR_ALLOWED
#define EPS_WR_ALLOWED 0                 /* 0: no mode 2 in this build, EpssMode=2 acts as 1 (log only); 1 = host tests or a
                                          * separate build after design review and maintainer approval */
#endif

/* EpssIdx ceilings: = gMaxIdxDef (first E2 boot): 1804.8 / 1862.4 / 1977.6 MHz. Higher only in a separate build. */
static const unsigned char gEpsHardMax[EPS_DOMS] = { 16, 11, 10 };
/* Default mode 2 target = TsCapIdx1: 1516.8 / 1670.4 / 1747.2 MHz (silver = UEFI row). */
static const unsigned char gEpsIdxDef[EPS_DOMS] = { 13, 9, 8 };

/* bits of EPS_RAW.Have and EPS_CFG.Rej */
#define EPS_P_MODE    0x01u
#define EPS_P_KEY     0x02u
#define EPS_P_IDX     0x04u

typedef struct _EPS_RAW {
    unsigned int  Have;
    unsigned int  Mode, Key;
    unsigned char Idx[EPS_DOMS];
} EPS_RAW;

typedef struct _EPS_CFG {
    unsigned int  Mode;                  /* 0 off, 1 log, 2 write (only with EPS_WR_ALLOWED 1 and the key) */
    unsigned char Idx[EPS_DOMS];         /* mode 2 target */
    unsigned int  Rej;
} EPS_CFG;

/* 1 => 1; 2 => 2 only with EPS_WR_ALLOWED and EpssKey == EPS_KEY, else 1; the rest (and absent) => 0. */
static unsigned int EpsMode(const EPS_RAW *r)
{
    if ((r->Have & EPS_P_MODE) == 0) return 0;
    if (r->Mode == 1) return 1;
#if EPS_WR_ALLOWED
    if (r->Mode == 2) return ((r->Have & EPS_P_KEY) != 0 && r->Key == EPS_KEY) ? 2u : 1u;
#else
    if (r->Mode == 2) return 1;
#endif
    return 0;
}

/* rows[d] = rows of the expected LUT (17/18/21). Any EpssIdx byte out of range => all three defaults. */
static void EpsParse(const EPS_RAW *r, const unsigned int *rows, EPS_CFG *c)
{
    unsigned int d, ok = ((r->Have & EPS_P_IDX) != 0) ? 1u : 0u;

    c->Rej = 0;
    c->Mode = EpsMode(r);
    if ((r->Have & EPS_P_MODE) != 0 && r->Mode > 2) c->Rej |= EPS_P_MODE;
    if ((r->Have & EPS_P_MODE) != 0 && r->Mode == 2 && c->Mode != 2) c->Rej |= EPS_P_KEY;
    for (d = 0; d < EPS_DOMS && ok != 0; d++) {
        if (r->Idx[d] >= rows[d] || r->Idx[d] > gEpsHardMax[d]) {
            ok = 0;
            c->Rej |= EPS_P_IDX;
        }
    }
    for (d = 0; d < EPS_DOMS; d++) {
        c->Idx[d] = (ok != 0) ? r->Idx[d] : gEpsIdxDef[d];
        if (c->Idx[d] >= rows[d]) c->Idx[d] = (unsigned char)(rows[d] - 1);   /* rows from the table, not 0 */
    }
}

/* ---------------- gates ---------------- */

#define EPS_W_ON      0u                 /* write allowed */
#define EPS_W_OFF     1u                 /* EpssMode 0 */
#define EPS_W_LOG     2u                 /* mode 1 (or 2 without the key / in a build without EPS_WR_ALLOWED) */
#define EPS_W_KILL    3u                 /* Epss_AutoKill != 0 */
#define EPS_W_E2      4u                 /* E2 requested in this boot or active: the +0x320 owner is E2 */
#define EPS_W_FS      5u                 /* PepFailSafe already fired */
#define EPS_W_HW      6u                 /* no R1+R2, LUT mismatch, domain disabled or no mapping */
#define EPS_W_TS      7u                 /* no temperatures this tick (PepTsSample failed) */
#define EPS_W_PEND    8u                 /* Epss_Pend not yet on disk (or attempts exhausted) */
#define EPS_W_SHUT    9u                 /* shutdown has started */
#define EPS_W_HOT     10u                /* latch: T >= PepTempSoft */
#define EPS_W_MAP     11u                /* latch: RW mapping failed */
#define EPS_W_WAIT    12u                /* earlier than EPS_WAIT_MS after DriverEntry */
#define EPS_W_RB      13u                /* latch: readback of +0x320 mismatched EPS_RB_RUN times in a row */
#define EPS_W_TSBAD   14u                /* latch: TSENS unreadable for TSENS_BAD_RUN ticks in a row after a write */
#define EPS_W_ONE     15u                /* another module of this boot is active (RpmhMode != 0): one risky module per boot */

/* latch = latch reason (HOT/MAP/RB/TSBAD) or 0. Order: off, kill, log only, latch, FS, E2, hardware, time, TSENS. */
static unsigned int EpsGate(unsigned int mode, unsigned int kill, unsigned int latch, unsigned int fs, unsigned int e2,
                            unsigned int hwOk, unsigned int early, unsigned int tsOk)
{
    if (mode == 0) return EPS_W_OFF;
    if (kill != 0) return EPS_W_KILL;
    if (mode != 2) return EPS_W_LOG;
    if (latch != 0) return latch;
    if (fs != 0) return EPS_W_FS;
    if (e2 != 0) return EPS_W_E2;
    if (hwOk == 0) return EPS_W_HW;
    if (early != 0) return EPS_W_WAIT;
    if (tsOk == 0) return EPS_W_TS;
    return EPS_W_ON;
}

/* Mode at runtime -- only downwards until reboot. */
static unsigned int EpsModeDown(unsigned int cur, unsigned int live)
{
    return (live < cur) ? live : cur;
}

/* ---------------- target and ceilings ---------------- */

/* Domain target: min(EpssIdx, PepMaxIdx, hard ceiling, rows-1, TSENS ceiling (level/Fault, TscDomCap)). */
static unsigned int EpsTarget(const EPS_CFG *c, unsigned int d, unsigned int maxIdx, unsigned int rows, unsigned int tscCap)
{
    unsigned int t = c->Idx[d];

    if (rows == 0) return EPS_NONE;
    if (maxIdx < t) t = maxIdx;
    if (gEpsHardMax[d] < t) t = gEpsHardMax[d];
    if (rows - 1 < t) t = rows - 1;
    if (tscCap < t) t = tscCap;
    return t;
}

/* Hot: any domain or the overall T (with GPU) >= hot. TSC_NONE is not counted. */
static unsigned int EpsHot(const int *t, int tAll, int hot)
{
    unsigned int d;

    if (tAll != TSC_NONE && tAll >= hot) return 1;
    for (d = 0; d < EPS_DOMS; d++) {
        if (t[d] != TSC_NONE && t[d] >= hot) return 1;
    }
    return 0;
}

/* ---------------- observation (mode 1) ---------------- */

static unsigned int EpsBand(int t)
{
    if (t == TSC_NONE) return EPS_BANDS - 1;
    if (t < 600) return 0;
    if (t < 700) return 1;
    if (t < 750) return 2;
    if (t < 800) return 3;
    if (t < 850) return 4;
    if (t < 900) return 5;
    return 6;
}

/* LMh holds the domain below the requested: request is a valid row with src != 0, L after LMh (+0x20) is less than the row's L. */
static unsigned int EpsLmh(unsigned int req, unsigned int rows, unsigned int srcReq, unsigned int lReq, unsigned int l)
{
    return (req < rows && srcReq != 0 && l < lReq) ? 1u : 0u;
}

/* Foreign write: we did not write, E2 is not active, and +0x320 differs from the UEFI row. */
static unsigned int EpsForeign(unsigned int ours, unsigned int e2on, unsigned int perf, unsigned int safe)
{
    return (ours == 0 && e2on == 0 && perf != safe) ? 1u : 0u;
}

#endif /* PEPEPSS_H */
