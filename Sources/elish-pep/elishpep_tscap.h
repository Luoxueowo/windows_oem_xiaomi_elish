// SPDX-License-Identifier: MIT
/*
 * elishpep_tscap.h — "TSENS cap" module 75/80 degC (3.0.0.26). Included in elishpep.c ONCE, after
 * elishpep_qc.h. Logic is in peptscap.h (pure, host-tested by test/tscapsim.c); here only the registry, ceiling publication,
 * readback and accounting.
 *
 * OFF BY DEFAULT: TsCapMode=0 (or absent) => DriverEntry only reads parameters, the tick returns at once,
 *   gTsCapIdx[] = PEP_NO_CAP forever, PepDomCap gives the same as 3.0.0.22.
 * 1 = log only (state machine "in shadow", the ceiling is not published). 2 = in a build with TSC_CAP_ALLOWED 0 (default) acts as 1; with 1 -- cap, only with TsCapKey = 0x32504143, E2 enabled,
 *   PepFailSafe not fired, no E2_TryIdx confirmation in progress and TsCap_Pend=1 already on disk.
 * The mode is fixed in DriverEntry; at runtime (once per 5 s) it can only be LOWERED (not raised back until reboot).
 *
 * Hardware writes: NONE of its own. The module changes only gTsCapIdx[] (ceiling in PepDomCap); the index in +0x320 is written by the existing
 *   PepApplyDomain (E2). LMh, TSENS, dcvs_ctrl are not touched. Reads: raw TSENS0 STATUS already read by
 *   PepTsSample (R2) this tick, and +0x320 via the READONLY mapping R1 (readback).
 * Rollback: ceiling lifted => PepApplyDomain of the same tick returns the domain to the kernel's current request (gCpuWant; requests under the cap
 *   are not lost) with the existing ceilings; confirmation is readback, TsCap_Rbk*.
 * Readback: 3 mismatches of +0x320 vs LastIdx in a row while the cap is active => PepFailSafe(FS_TSCAP) (safe indices, no more
 *   writes until reboot) and TsCapMode=0, TsCap_AutoKill=1.
 * Auto-kill: before the boot's first ceiling TsCap_Pend=1 + ZwFlushKey; 0 -- after 120 s without FailSafe or on clean shutdown.
 *   DriverEntry sees Pend != 0 => TsCapMode=0, TsCap_AutoKill=1 (reset by a human).
 * All PASSIVE (DriverEntry, 1 s timer, shutdown). No WMI, no threads, no waits, nothing before PepDelayS.
 */
#ifndef PIPAPEP_TSCAP_H
#define PIPAPEP_TSCAP_H

C_ASSERT(TSC_DOMS == EPSS_DOMAINS);
C_ASSERT(TSC_SENS == TSENS_SENSORS);
C_ASSERT(TSC_NOCAP == (ULONG)PEP_NO_CAP);
C_ASSERT(TSC_ROWS_MAX == EPSS_ROWS_MAX);
C_ASSERT(TSC_ST_VALID == TSENS_VALID);

#define TSC_POLL_TICKS   5UL             /* live re-read of TsCapMode */
#define TSC_PEND_MS      120000UL        /* this long without FailSafe after the first ceiling => Pend=0 */
#define TSC_PEND_TRIES   30UL            /* failed Pend writes in a row => the cap is not enabled in this boot */
#define TSC_RBK_TICKS    5UL             /* ticks to wait for a match after the ceiling is lifted */
#define TSC_FS_POWER     (FS_D0EXIT | FS_SYSSTATE | FS_UNLOAD | FS_SPIN)   /* normal shutdown -- not a cap failure */

typedef struct _TSC_REC {                /* 16 bytes, little-endian */
    ULONG  UpS;
    SHORT  T[EPSS_DOMAINS];              /* degC*10, 0x8000 = none */
    UCHAR  Cap[EPSS_DOMAINS];            /* computed ceiling (255 = none) */
    UCHAR  Lvl;                          /* bits 1:0 / 3:2 / 5:4 = level or 3 = Fault; bit 7 = the ceiling is really in effect */
    USHORT Bad;                          /* mask of bad sensors */
} TSC_REC;
C_ASSERT(sizeof(TSC_REC) == 16);
#define TSC_RING_N 32

static TSC_RAW    gTscRaw;
static TSC_CFG    gTscCfg;
static ULONG      gTscMode = 0;          /* mode of this boot (downwards only) */
static ULONG      gTscKill = 0, gTscPendPrev = 0, gTscKillNow = 0;
static NTSTATUS   gTscKillSt = PEP_NOT_TRIED, gTscPendSt = PEP_NOT_TRIED, gTscPendClrSt = PEP_NOT_TRIED;
static ULONG      gTscWhy = TSC_W_OFF;
static volatile BOOLEAN gTscPend = FALSE, gTscPendClr = FALSE;
static volatile LONG gTscShut = 0;                 /* TscShutdown started: latch until reboot (written only via Interlocked) */
static ULONG      gTscPendMs = 0, gTscPendFail = 0;
static volatile BOOLEAN gTscPendDirty = FALSE;           /* Pend=1 write failed, but the value may remain in the hive (Assign
                                                    * passed, ZwFlushKey did not): no ceiling was applied => return 0 */
static ULONG      gTscPendUndoN = 0;
static TSC_SENSOR gTscSens[TSC_SENS];
static TSC_SAMPLE gTscSmp;
static TSC_DOM    gTscDom[EPSS_DOMAINS];
static ULONG      gTscCap[EPSS_DOMAINS] = { PEP_NO_CAP, PEP_NO_CAP, PEP_NO_CAP };   /* computed (also in mode 1) */
static ULONG      gTscTickN = 0, gTscBadS = 0, gTscStuckSeen = 0, gTscFrozenS = 0, gTscActS = 0;
static ULONG      gTscLvlS[EPSS_DOMAINS][4];       /* seconds at level 0/1/2/Fault */
static ULONG      gTscChg[EPSS_DOMAINS];
static LONG       gTscTmax[EPSS_DOMAINS] = { TSC_NONE, TSC_NONE, TSC_NONE };
static TSC_REC    gTscRing[TSC_RING_N];
static ULONG      gTscRingPos = 0;
static unsigned int gTscRbRun[EPSS_DOMAINS];
static ULONG      gTscRbOk = 0, gTscRbBad = 0, gTscRbSkip = 0, gTscRbLast = 0xFFFFFFFFUL;
static ULONG      gTscPre[EPSS_DOMAINS] = { 0xFFFFFFFFUL, 0xFFFFFFFFUL, 0xFFFFFFFFUL };   /* LastIdx<<16 | request BEFORE the cap */
static ULONG      gTscPost[EPSS_DOMAINS] = { 0xFFFFFFFFUL, 0xFFFFFFFFUL, 0xFFFFFFFFUL };  /* readback<<16 | expected after lifting */
static ULONG      gTscRbkPend = 0, gTscRbkTick[EPSS_DOMAINS], gTscRbkOk = 0, gTscRbkBad = 0;

/* ---------------- parameters ---------------- */

static VOID TscReadU(_In_ WDFKEY Key, _In_ PCUNICODE_STRING Name, _In_ ULONG Bit, _Inout_ TSC_RAW *R, _Out_ unsigned int *Dst)
{
    ULONG v = 0;
    *Dst = 0;
    if (NT_SUCCESS(WdfRegistryQueryULong(Key, Name, &v))) {        /* another type => error => "absent" */
        *Dst = v;
        R->Have |= Bit;
    }
}

static VOID TscReadIdx(_In_ WDFKEY Key, _In_ PCUNICODE_STRING Name, _In_ ULONG Bit, _Inout_ TSC_RAW *R,
                       _Out_writes_(EPSS_DOMAINS) unsigned char *Dst)
{
    UCHAR b[8];
    ULONG len = 0, type = 0, d;

    for (d = 0; d < EPSS_DOMAINS; d++) Dst[d] = 0;
    if (NT_SUCCESS(WdfRegistryQueryValue(Key, Name, sizeof(b), b, &len, &type)) && type == REG_BINARY &&
        len == EPSS_DOMAINS) {
        for (d = 0; d < EPSS_DOMAINS; d++) Dst[d] = b[d];
        R->Have |= Bit;
    }
}

/* PepReadParameters (DriverEntry). */
static VOID TscReadParameters(_In_ WDFKEY Key)
{
    DECLARE_CONST_UNICODE_STRING(nMode, L"TsCapMode");
    DECLARE_CONST_UNICODE_STRING(nKey, L"TsCapKey");
    DECLARE_CONST_UNICODE_STRING(nT1, L"TsCapT1");
    DECLARE_CONST_UNICODE_STRING(nT2, L"TsCapT2");
    DECLARE_CONST_UNICODE_STRING(nHyst, L"TsCapHyst");
    DECLARE_CONST_UNICODE_STRING(nMinS, L"TsCapMinS");
    DECLARE_CONST_UNICODE_STRING(nStuck, L"TsCapStuckS");
    DECLARE_CONST_UNICODE_STRING(nIdx1, L"TsCapIdx1");
    DECLARE_CONST_UNICODE_STRING(nIdx2, L"TsCapIdx2");
    DECLARE_CONST_UNICODE_STRING(nPend, L"TsCap_Pend");
    DECLARE_CONST_UNICODE_STRING(nKill, L"TsCap_AutoKill");
    unsigned int rows[EPSS_DOMAINS];
    ULONG v, d;

    RtlZeroMemory(&gTscRaw, sizeof(gTscRaw));
    TscReadU(Key, &nMode, TSC_P_MODE, &gTscRaw, &gTscRaw.Mode);
    TscReadU(Key, &nKey, TSC_P_KEY, &gTscRaw, &gTscRaw.Key);
    TscReadU(Key, &nT1, TSC_P_T1, &gTscRaw, &gTscRaw.T1);
    TscReadU(Key, &nT2, TSC_P_T2, &gTscRaw, &gTscRaw.T2);
    TscReadU(Key, &nHyst, TSC_P_HYST, &gTscRaw, &gTscRaw.Hyst);
    TscReadU(Key, &nMinS, TSC_P_MINS, &gTscRaw, &gTscRaw.MinS);
    TscReadU(Key, &nStuck, TSC_P_STUCK, &gTscRaw, &gTscRaw.StuckS);
    TscReadIdx(Key, &nIdx1, TSC_P_IDX1, &gTscRaw, gTscRaw.Idx1);
    TscReadIdx(Key, &nIdx2, TSC_P_IDX2, &gTscRaw, gTscRaw.Idx2);
    v = 0;
    gTscPendPrev = NT_SUCCESS(WdfRegistryQueryULong(Key, &nPend, &v)) ? v : 0UL;
    v = 0;
    gTscKill = NT_SUCCESS(WdfRegistryQueryULong(Key, &nKill, &v)) ? v : 0UL;
    for (d = 0; d < EPSS_DOMAINS; d++) rows[d] = gDomRowsExp[d];
    TscParse(&gTscRaw, rows, &gTscCfg);
    gTscMode = gTscCfg.Mode;
    TscSensInit(gTscSens);
    for (d = 0; d < EPSS_DOMAINS; d++) TscDomInit(&gTscDom[d]);
}

/* Disable the module for subsequent boots too (PASSIVE). AllowPend acts only in DriverEntry. */
static VOID TscKillWrite(VOID)
{
    ULONG z = 0, one = 1;
    NTSTATUS st;

    gTscKillNow = 1;
    gTscKill = 1;
    gTscKillSt = PepParamPutEx(L"TsCapMode", REG_DWORD, &z, sizeof(z), TRUE);
    st = PepParamPutEx(L"TsCap_AutoKill", REG_DWORD, &one, sizeof(one), TRUE);
    /* Pend is cleared only when both safeguards are written; otherwise the next DriverEntry will try again */
    if (NT_SUCCESS(gTscKillSt) && NT_SUCCESS(st)) (VOID)PepParamPutEx(L"TsCap_Pend", REG_DWORD, &z, sizeof(z), TRUE);
    InterlockedExchange(&gFlushNow, 1);
}

/* DriverEntry after QcEntry: the previous boot set a ceiling and did not survive 120 s / clean shutdown. No MMIO. */
static VOID TscEntry(VOID)
{
    if (gTscPendPrev != 0) TscKillWrite();
}

static VOID TscPendClear(VOID)
{
    ULONG z = 0;

    if (gTscPendDirty && !gTscPend && gTscKillNow == 0) {          /* the ceiling was NOT in effect: this FailSafe is not ours, always clear */
        gTscPendUndoN++;
        gTscPendClrSt = PepParamPut(L"TsCap_Pend", REG_DWORD, &z, sizeof(z));
        if (NT_SUCCESS(gTscPendClrSt)) gTscPendDirty = FALSE;
        return;
    }
    if (!gTscPend || gTscPendClr || gTscKillNow != 0) return;
    if (((ULONG)gFailSafe & ~TSC_FS_POWER) != 0) return;            /* failure => keep, the next boot disables the module */
    gTscPendClrSt = PepParamPut(L"TsCap_Pend", REG_DWORD, &z, sizeof(z));
    if (NT_SUCCESS(gTscPendClrSt)) gTscPendClr = TRUE;
}

/* IRP_MJ_SHUTDOWN (PASSIVE, registry still writable). Flag first, THEN the Pend check; in TscTick the reverse (Pend first,
 * then the flag) => at least one side sees the other and returns 0. No waiting on the timer. */
static VOID TscShutdown(VOID)
{
    InterlockedExchange(&gTscShut, 1);
    TscPendClear();
}

/* ---------------- ceiling publication ---------------- */

/* Kernel request to the domain: maximum of CPU wishes; nobody voted => safe index (as PepApplyDomain). */
static ULONG TscWant(_In_ ULONG Dom)
{
    LONG w = -1;
    ULONG i;
    for (i = 0; i < gDomCpus[Dom]; i++) {
        LONG c = gCpuWant[gDomFirst[Dom] + i];
        if (c > w) w = c;
    }
    return (w < 0) ? gDom[Dom].Safe[0] : (ULONG)w;
}

static VOID TscPublish(_In_ ULONG Dom, _In_ ULONG Cap)
{
    LONG old = gTsCapIdx[Dom];

    if (Cap > PEP_NO_CAP) Cap = PEP_NO_CAP;
    if ((LONG)Cap == old) return;
    if (old == (LONG)PEP_NO_CAP) {                                  /* no ceiling -> ceiling: remember the state BEFORE the cap */
        gTscPre[Dom] = (((ULONG)gDom[Dom].LastIdx & 0xFFFFUL) << 16) | (TscWant(Dom) & 0xFFFFUL);
        gTscRbkPend &= ~(1UL << Dom);
    } else if (Cap == PEP_NO_CAP) {                                 /* rollback: confirm after the nearest write */
        gTscRbkPend |= 1UL << Dom;
        gTscRbkTick[Dom] = 0;
    }
    InterlockedExchange(&gTsCapIdx[Dom], (LONG)Cap);
}

static VOID TscRingAdd(VOID)
{
    TSC_REC *r = &gTscRing[gTscRingPos % TSC_RING_N];
    ULONG d;

    r->UpS = PepNowMs() / 1000UL;
    r->Lvl = 0;
    for (d = 0; d < EPSS_DOMAINS; d++) {
        r->T[d] = (SHORT)((gTscSmp.T[d] == TSC_NONE) ? -32768 : gTscSmp.T[d]);
        r->Cap[d] = (UCHAR)gTscCap[d];
        r->Lvl |= (UCHAR)(((gTscDom[d].Fault != 0) ? 3UL : gTscDom[d].Lvl) << (2 * d));
        if (gTsCapIdx[d] != (LONG)PEP_NO_CAP) r->Lvl |= 0x80;
    }
    r->Bad = (USHORT)gTscSmp.BadMask;
    gTscRingPos++;
    PepTouch();
}

static VOID TscPollMode(VOID)
{
    DECLARE_CONST_UNICODE_STRING(nMode, L"TsCapMode");
    DECLARE_CONST_UNICODE_STRING(nKey, L"TsCapKey");
    TSC_RAW r;
    WDFKEY key;
    ULONG m;

    if (!NT_SUCCESS(WdfDriverOpenParametersRegistryKey(WdfGetDriver(), KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key))) return;
    RtlZeroMemory(&r, sizeof(r));
    TscReadU(key, &nMode, TSC_P_MODE, &r, &r.Mode);
    TscReadU(key, &nKey, TSC_P_KEY, &r, &r.Key);
    WdfRegistryClose(key);
    m = TscModeDown(gTscMode, TscMode(&r));
    if (m != gTscMode) {
        gTscMode = m;
        InterlockedExchange(&gFlushNow, 1);
    }
}

/* Timer, PASSIVE, after PepThermal/PepLmh and BEFORE PepApplyDomain of this tick. */
static VOID TscTick(VOID)
{
    unsigned int raw[TSC_SENS];
    ULONG d, n, any = 0, bad = 0, chg = 0, act = 0, why, one = 1;

    /* disabled: no registry, no calculations (after a runtime disable -- only wait for TsCap_Pend to be cleared) */
    if (gTscMode == 0 && gTscWhy == TSC_W_OFF && ((!gTscPend && !gTscPendDirty) || gTscPendClr || gTscKillNow != 0)) return;
    if (gTscMode != 0 && (gTick % TSC_POLL_TICKS) == 0) TscPollMode();

    if (gTscMode != 0 && (gModeEff & PM_R2) != 0) {
        for (n = 0; n < TSC_SENS; n++) raw[n] = (gTs[0] != NULL) ? gTsRaw[0][n] : 0UL;   /* read this tick */
        TscSensStep(&gTscCfg, gTscSens, raw, &gTscSmp);
        gTscTickN++;
        gTscStuckSeen |= gTscSmp.StuckMask;
        if (gTscSmp.Frozen != 0) gTscFrozenS++;
        for (d = 0; d < EPSS_DOMAINS; d++) {
            if (gTscSmp.T[d] > gTscTmax[d]) gTscTmax[d] = gTscSmp.T[d];
            if (TscDomStep(&gTscCfg, &gTscDom[d], gTscSmp.T[d], gTscSmp.Bad[d]) != 0) {
                gTscChg[d]++;
                chg = 1;
            }
            gTscLvlS[d][(gTscDom[d].Fault != 0) ? 3 : gTscDom[d].Lvl]++;
            gTscCap[d] = TscDomCap(&gTscCfg, &gTscDom[d], d, gDom[d].Safe[0], gDom[d].Rows);
            if (gTscCap[d] != PEP_NO_CAP) any = 1;
            bad |= gTscSmp.Bad[d];
        }
        if (bad != 0) gTscBadS++;
    }

    why = TscGate(gTscMode, gTscKill, (ULONG)gE2On, (ULONG)gFailSafe, gTryPend);
    if (why == TSC_W_ON && any != 0 && !gTscPend) {                 /* boot's first ceiling: Pend=1 to disk first */
        why = TSC_W_PEND;
        if (InterlockedCompareExchange(&gTscShut, 0, 0) != 0) {
            why = TSC_W_SHUT;                                       /* nobody would be left to clear Pend=1 */
        } else if (gTscPendFail < TSC_PEND_TRIES) {
            gTscPendSt = PepParamPut(L"TsCap_Pend", REG_DWORD, &one, sizeof(one));
            if (NT_SUCCESS(gTscPendSt)) {
                gTscPend = TRUE;
                gTscPendDirty = FALSE;
                gTscPendMs = PepNowMs();
                why = TSC_W_ON;
                if (InterlockedCompareExchange(&gTscShut, 0, 0) != 0) {   /* shutdown started during the write */
                    gTscPend = FALSE;
                    gTscPendDirty = TRUE;                           /* no ceiling; the end of this same tick will return 0 */
                    why = TSC_W_SHUT;
                }
            } else {
                gTscPendFail++;
                gTscPendDirty = TRUE;                               /* the end of this same tick will return 0 (TscPendClear) */
            }
        }
    }
    gTscWhy = why;
    for (d = 0; d < EPSS_DOMAINS; d++) {
        TscPublish(d, (why == TSC_W_ON) ? gTscCap[d] : PEP_NO_CAP);
        if (gTsCapIdx[d] != (LONG)PEP_NO_CAP) act = 1;
    }
    if (act != 0) gTscActS++;
    if (chg != 0) TscRingAdd();
    /* Pend=0 after a failed write is not yet on disk: retry every tick, after 2*TSC_PEND_TRIES -- once a minute; also in shutdown */
    if (gTscPendDirty && !gTscPend && (gTscPendUndoN < 2 * TSC_PEND_TRIES || (gTick % 60) == 0)) TscPendClear();
    if (gTscPend && !gTscPendClr && PepNowMs() - gTscPendMs >= TSC_PEND_MS) TscPendClear();
}

/* ---------------- readback and rollback confirmation ---------------- */

/* One read of +0x320 (for per-core -- of all cores of the domain). TSC_RB_*; *Rb = value read (the first mismatching one). */
static ULONG TscReadback(_In_ ULONG Dom, _Out_ PULONG Rb)
{
    PEP_DOM *D = &gDom[Dom];
    ULONG i, n = D->PerCore ? gDomCpus[Dom] : 1UL, v = TSC_RB_SKIP, k;

    *Rb = 0xFFFFFFFFUL;
    for (k = 0; k < 3 && v != TSC_RB_OK; k++) {                     /* up to 3 attempts: PERF_SET may have been writing */
        LONG before, after, busy;
        ULONG rb = 0;
        if (k != 0) KeStallExecutionProcessor(5);
        busy = InterlockedCompareExchange(&gInFlight, 0, 0);
        before = InterlockedCompareExchange(&D->LastIdx, 0, 0);
        for (i = 0; i < n; i++) {
            rb = PepRd(D->Ro, EPSS_PERF + 4 * i);
            if ((LONG)rb != before) break;
        }
        after = InterlockedCompareExchange(&D->LastIdx, 0, 0);
        busy |= InterlockedCompareExchange(&gInFlight, 0, 0);
        *Rb = rb;
        v = TscRbVerdict((int)before, rb, (int)after, (busy != 0) ? 1U : 0U);
    }
    return v;
}

/* Timer, PASSIVE, right AFTER the PepApplyDomain block (outside the write section). Read only. */
static VOID TscVerify(VOID)
{
    ULONG d, v, rb, want, cap;

    if (gTscMode == 0 && gTscRbkPend == 0) return;
    if (gE2On == 0 || gFailSafe != 0) return;                       /* E2 disabled / everything already on safe indices */
    for (d = 0; d < EPSS_DOMAINS; d++) {
        if (gDom[d].Ro == NULL || gDom[d].LastIdx < 0) continue;
        v = TscReadback(d, &rb);
        if (v == TSC_RB_SKIP) {
            gTscRbSkip++;
        } else if (v == TSC_RB_OK) {
            gTscRbOk++;
        } else {
            gTscRbBad++;
            gTscRbLast = (d << 24) | (((ULONG)gDom[d].LastIdx & 0xFFUL) << 16) | (rb & 0xFFFFUL);
        }
        if (TscRbStep(&gTscRbRun[d], v) != 0 && gTsCapIdx[d] != (LONG)PEP_NO_CAP) {
            PepFailSafe(FS_TSCAP);                                  /* hardware does not hold our request: safe indices */
            TscKillWrite();
            return;
        }
        if ((gTscRbkPend & (1UL << d)) != 0 && v == TSC_RB_OK) {    /* rollback: request = kernel request with the existing ceilings */
            want = TscWant(d);
            cap = PepDomCap(d);
            if (want > cap) want = cap;
            gTscPost[d] = ((rb & 0xFFFFUL) << 16) | (want & 0xFFFFUL);
            if (rb == want) {
                gTscRbkOk++;
                gTscRbkPend &= ~(1UL << d);
            } else if (++gTscRbkTick[d] >= TSC_RBK_TICKS) {
                gTscRbkBad++;
                gTscRbkPend &= ~(1UL << d);
            }
            PepTouch();
        }
    }
}

/* ---------------- diagnostics (PepFlushLocked, PASSIVE) ---------------- */

static VOID TscFlush(_In_ WDFKEY Key)
{
    ULONG d, cfg[8];

    PutU(Key, L"TsCap_Mode", gTscMode);
    PutU(Key, L"TsCap_Why", gTscWhy);
    if (gTscCfg.Mode == 0 && gTscKill == 0 && gTscPendPrev == 0) return;   /* default: only two values */
    PutU(Key, L"TsCap_ModeRaw", ((gTscRaw.Have & TSC_P_MODE) != 0) ? gTscRaw.Mode : 0xFFFFFFFFUL);
    PutU(Key, L"TsCap_Rej", gTscCfg.Rej);
    cfg[0] = (ULONG)gTscCfg.T1;
    cfg[1] = (ULONG)gTscCfg.T2;
    cfg[2] = (ULONG)gTscCfg.Hyst;
    cfg[3] = gTscCfg.MinS;
    cfg[4] = gTscCfg.StuckS;
    cfg[5] = ((ULONG)gTscCfg.Idx1[2] << 16) | ((ULONG)gTscCfg.Idx1[1] << 8) | gTscCfg.Idx1[0];
    cfg[6] = ((ULONG)gTscCfg.Idx2[2] << 16) | ((ULONG)gTscCfg.Idx2[1] << 8) | gTscCfg.Idx2[0];
    cfg[7] = ((gDom[2].Safe[0] & 0xFFUL) << 16) | ((gDom[1].Safe[0] & 0xFFUL) << 8) | (gDom[0].Safe[0] & 0xFFUL);
    PutB(Key, L"TsCap_Cfg", cfg, sizeof(cfg));
    PutU(Key, L"TsCap_Kill", gTscKill);
    PutU(Key, L"TsCap_KillNow", gTscKillNow);
    PutU(Key, L"TsCap_KillSt", (ULONG)gTscKillSt);
    PutU(Key, L"TsCap_PendPrev", gTscPendPrev);
    PutU(Key, L"TsCap_PendOn", gTscPend ? (gTscPendClr ? 2UL : 1UL) : 0UL);
    PutU(Key, L"TsCap_PendSt", (ULONG)gTscPendSt);
    PutU(Key, L"TsCap_PendFailN", gTscPendFail);
    PutU(Key, L"TsCap_PendDirty", gTscPendDirty ? 1UL : 0UL);
    PutU(Key, L"TsCap_PendClrSt", (ULONG)gTscPendClrSt);
    PutU(Key, L"TsCap_TickN", gTscTickN);
    PutU(Key, L"TsCap_BadS", gTscBadS);
    PutU(Key, L"TsCap_BadMask", gTscSmp.BadMask);
    PutU(Key, L"TsCap_StuckSeen", gTscStuckSeen);
    PutU(Key, L"TsCap_FrozenS", gTscFrozenS);
    PutU(Key, L"TsCap_ActS", gTscActS);
    PutB(Key, L"TsCap_T", gTscSmp.T, sizeof(gTscSmp.T));
    PutB(Key, L"TsCap_Tmax", gTscTmax, sizeof(gTscTmax));
    PutB(Key, L"TsCap_LvlS", gTscLvlS, sizeof(gTscLvlS));
    PutB(Key, L"TsCap_Chg", gTscChg, sizeof(gTscChg));
    PutU(Key, L"TsCap_Calc", (gTscCap[2] << 16) | (gTscCap[1] << 8) | gTscCap[0]);
    d = (((ULONG)gTsCapIdx[2] & 0xFFUL) << 16) | (((ULONG)gTsCapIdx[1] & 0xFFUL) << 8) | ((ULONG)gTsCapIdx[0] & 0xFFUL);
    PutU(Key, L"TsCap_Eff", d);
    PutU(Key, L"TsCap_RbOk", gTscRbOk);
    PutU(Key, L"TsCap_RbBad", gTscRbBad);
    PutU(Key, L"TsCap_RbSkip", gTscRbSkip);
    PutU(Key, L"TsCap_RbLast", gTscRbLast);
    PutB(Key, L"TsCap_Pre", gTscPre, sizeof(gTscPre));
    PutB(Key, L"TsCap_Post", gTscPost, sizeof(gTscPost));
    PutU(Key, L"TsCap_RbkOk", gTscRbkOk);
    PutU(Key, L"TsCap_RbkBad", gTscRbkBad);
    PutU(Key, L"TsCap_RingPos", gTscRingPos);
    if (gTscRingPos != 0) PutB(Key, L"TsCap_Ring", gTscRing, sizeof(gTscRing));
}

#endif /* PIPAPEP_TSCAP_H */
