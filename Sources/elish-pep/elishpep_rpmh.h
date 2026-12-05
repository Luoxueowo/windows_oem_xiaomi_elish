// SPDX-License-Identifier: MIT
/*
 * elishpep_rpmh.h -- 3.0.0.25, module 1 "cmd-db + RPMh". Included ONCE in elishpep.c after elishpep_qc.h.
 * Pure parsing logic is in rpmh_core.h (host tests test/rpmhtest.c). The driver creates NO NEW threads, timers or DDI: everything runs
 * in the existing elishpep timer (1 s, PASSIVE).
 *
 *   Services\elishpep\Parameters\RpmhMode (REG_DWORD, default 0; re-read at runtime once per QC_POLL_TICKS):
 *     0 -- off: no mapping, MMIO, pool, or Rpmh_* values in Device Parameters. Only the RpmhMode read once
 *          per 5 s and one Rpmh_Pend read in DriverEntry remain.
 *     1 -- once per boot, not earlier than RP_DELAY_MS: read cmd-db (0x80860000/0x20000, READONLY|NOCACHE) and write the list.
 *     2 (votes) and anything else -- REFUSED (Rpmh_Why=4): this build has neither vote code nor RSC mapping.
 *   The driver writes: Rpmh_Pend ("started" marker), Rpmh_AutoKill (1 => module inactive until a human sets 0), Rpmh_Fails.
 *
 * Safeguard: Rpmh_Pend=1 with ZwFlushKey -- BEFORE mapping (not written => do nothing, retry next tick);
 * 0 -- RP_CONFIRM_MS after the read or on clean shutdown. Start with Rpmh_Pend != 0 => the boot with the read crashed =>
 * Rpmh_AutoKill=1, Rpmh_Fails+1. An exception during the read (SEH) => the same auto-kill at once.
 * SEH catches only a VA translation error; an SError / external abort from the XPU is caught by nothing -- hence the marker.
 *
 * NOCACHE is mandatory: Linux maps cmd-db as WC, not WB, because the XPU may take eviction of a clean cache line for a write to a
 * protected area (secure interrupt). There is no fallback cached or RW mapping.
 * The module does NOT touch RSC (0x18200000..0x1822FFFF), TCS, PDC, GCC, TLMM, SPMI at all.
 */
#include "rpmh_core.h"

#define RP_DB_PHYS       0x80860000ULL   /* live pipa DT: /reserved-memory/memory@80860000, qcom,cmd-db, no-map */
#define RP_DB_BYTES      0x20000UL
#define RP_DELAY_MS      120000UL        /* after DriverEntry */
#define RP_CONFIRM_MS    60000UL         /* after the read => Rpmh_Pend=0 */
#define RP_BUDGET_US     50000ULL        /* time ceiling of one read */
#define RP_TAG           'mhRP'

#define RP_RC_NONE       0xFFFFFFFFUL    /* not read yet in this boot */
#define RP_RC_RAM        0x80UL          /* range overlaps Windows RAM */
#define RP_RC_NOMAP      0x81UL          /* physical memory map not obtained */
#define RP_RC_MAP        0x82UL          /* MmMapIoSpaceEx = NULL */
#define RP_RC_POOL       0x83UL
#define RP_RC_SEH        0x84UL

#define RP_WHY_OFF       1UL
#define RP_WHY_KILL      2UL
#define RP_WHY_WAIT      3UL
#define RP_WHY_MODE      4UL             /* RpmhMode >= 2: no votes in this build */
#define RP_WHY_PEND      5UL             /* Rpmh_Pend was not written to disk */
#define RP_WHY_DONE      6UL             /* the read already happened in this boot (result is Rpmh_Rc) */

static VOID PutQ(_In_ WDFKEY Key, _In_ PCWSTR Name, _In_ LONG64 Val);   /* elishpep.c */
C_ASSERT(sizeof(RPDB_REC) == 28 && sizeof(RPDB_WANT) == 52 && sizeof(RPDB_STAT) == 80);

/* Only the "what is in cmd-db" query. smpf2 (PM8009) is NOT in the pipa DT: the row is here so the module reports N=0 or N>0. */
static const CHAR gRpNames[][9] = {
    "smpa4", "smpa5", "smpa6", "smpc8", "ldoa16", "ldoa5", "ldoa9", "smpf2",
    "gfx.lvl", "cx.lvl", "mx.lvl", "mmcx.lvl", "lcx.lvl", "lmx.lvl", "xo.lvl",
    "MC0", "SH0", "ACV", "CN0", "CE0", "QUP0"
};
#define RP_WANT_N        ARRAYSIZE(gRpNames)

typedef struct _RP_OUT {                 /* nonpaged, only after enabling */
    ULONG     Hdr[RPDB_HDR_BYTES / 4];
    RPDB_STAT St;
    RPDB_WANT Want[RP_WANT_N];
    RPDB_REC  Rec[RPDB_REC_MAX];
} RP_OUT;
typedef struct _RP_RDCTX { volatile ULONG *Map; LONG64 End; } RP_RDCTX;

static ULONG    gRpMode = 0, gRpKillPar = 0, gRpPendPrev = 0, gRpFails = 0;
static ULONG    gRpWhy = RP_WHY_OFF, gRpRc = RP_RC_NONE, gRpSeh = 0, gRpUs = 0, gRpRunMs = 0;
static LONG64   gRpUtc = 0;
static BOOLEAN  gRpEver = FALSE, gRpKillNow = FALSE, gRpDone = FALSE, gRpPend = FALSE;
static NTSTATUS gRpPendSt = PEP_NOT_TRIED, gRpClrSt = PEP_NOT_TRIED, gRpKillSt = PEP_NOT_TRIED;
static volatile LONG gRpDirty = 0;       /* how many more flushes to write Rpmh_* */
static RP_OUT  *gRpOut = NULL;
static volatile LONG gRpShut = 0, gRpBusy = 0;   /* RpShutdown started / RpTick between marker and end of read */

static VOID RpTouch(VOID)
{
    gRpEver = TRUE;
    InterlockedExchange(&gRpDirty, 2);
    InterlockedExchange(&gFlushNow, 1);
}

static VOID RpSetWhy(_In_ ULONG Why)
{
    if (gRpWhy == Why) return;
    gRpWhy = Why;
    if (gRpEver) RpTouch();
}

/* ---------------- parameters ---------------- */
static VOID RpReadLive(_In_ WDFKEY Key)
{
    DECLARE_CONST_UNICODE_STRING(nMode, L"RpmhMode");
    DECLARE_CONST_UNICODE_STRING(nKill, L"Rpmh_AutoKill");
    ULONG v = 0, mode;

    mode = NT_SUCCESS(WdfRegistryQueryULong(Key, &nMode, &v)) ? v : 0UL;
    if (mode != gRpMode) {
        gRpMode = mode;
        RpTouch();
    }
    if (mode == 0) return;
    v = 0;
    gRpKillPar = NT_SUCCESS(WdfRegistryQueryULong(Key, &nKill, &v)) ? v : 0UL;
}

static VOID RpReadParameters(_In_ WDFKEY Key)
{
    DECLARE_CONST_UNICODE_STRING(nPend, L"Rpmh_Pend");
    DECLARE_CONST_UNICODE_STRING(nFails, L"Rpmh_Fails");
    ULONG v = 0;

    if (NT_SUCCESS(WdfRegistryQueryULong(Key, &nPend, &v))) gRpPendPrev = v;
    if (gRpPendPrev != 0) {
        v = 0;
        if (NT_SUCCESS(WdfRegistryQueryULong(Key, &nFails, &v))) gRpFails = v;
    }
    RpReadLive(Key);
}

/* Rpmh_Pend is cleared LAST and only when Rpmh_AutoKill has been written: otherwise the kill repeats on the next start. */
static VOID RpKill(_In_ BOOLEAN Entry)
{
    ULONG z = 0, one = 1;

    gRpKillNow = TRUE;                                       /* not cleared in this boot even with Rpmh_AutoKill=0 */
    gRpWhy = RP_WHY_KILL;
    gRpFails++;
    (VOID)PepParamPutEx(L"Rpmh_Fails", REG_DWORD, &gRpFails, sizeof(gRpFails), Entry);
    gRpKillSt = PepParamPutEx(L"Rpmh_AutoKill", REG_DWORD, &one, sizeof(one), Entry);
    if (NT_SUCCESS(gRpKillSt)) {
        gRpClrSt = PepParamPutEx(L"Rpmh_Pend", REG_DWORD, &z, sizeof(z), Entry);
        if (NT_SUCCESS(gRpClrSt)) gRpPend = FALSE;
    }
    PcieRing(QC_EV_RPMH, gRpWhy, gRpFails, (ULONG)gRpKillSt);
    RpTouch();
}

/* DriverEntry after QcEntry: no MMIO; with Rpmh_Pend = 0 -- exit at once. */
static VOID RpEntry(VOID)
{
    if (gRpPendPrev != 0) RpKill(TRUE);
}

static VOID RpPendClear(VOID)
{
    ULONG z = 0;

    gRpClrSt = PepParamPut(L"Rpmh_Pend", REG_DWORD, &z, sizeof(z));
    if (NT_SUCCESS(gRpClrSt)) gRpPend = FALSE;
}

/* IRP_MJ_SHUTDOWN (PASSIVE): clean shutdown is not a reason for auto-kill. A kill not written => the marker stays.
 * gClean=1 is set only after us, so our own latch: no new read will start, one in progress is stopped by RpMmioRd, we wait for it
 * <= 0.5 s. Not in time => the marker stays (fail-safe: a spurious auto-kill rather than a lost one). */
static VOID RpShutdown(VOID)
{
    LARGE_INTEGER d;
    ULONG i;

    InterlockedExchange(&gRpShut, 1);
    d.QuadPart = -100000;                                    /* 10 ms */
    for (i = 0; i < 50 && InterlockedCompareExchange(&gRpBusy, 0, 0) != 0; i++) KeDelayExecutionThread(KernelMode, FALSE, &d);
    if (InterlockedCompareExchange(&gRpBusy, 0, 0) != 0) return;
    if (gRpPend && !gRpKillNow) RpPendClear();
}

/* ---------------- reading ---------------- */
/* 0 -- the range does not belong to Windows RAM. */
static ULONG RpRamCheck(VOID)
{
    PPHYSICAL_MEMORY_RANGE r = MmGetPhysicalMemoryRanges();
    ULONG i, rc = 0;

    if (r == NULL) return RP_RC_NOMAP;
    for (i = 0; r[i].BaseAddress.QuadPart != 0 || r[i].NumberOfBytes.QuadPart != 0; i++) {
        ULONG64 b = (ULONG64)r[i].BaseAddress.QuadPart, e = b + (ULONG64)r[i].NumberOfBytes.QuadPart;
        if (b < RP_DB_PHYS + RP_DB_BYTES && RP_DB_PHYS < e) rc = RP_RC_RAM;
    }
    ExFreePool(r);
    return rc;
}

/* Off/Words already checked against Size in RpRd. Time, shutdown/sleep -- refusal (RPDB_E_READ). */
static int RpMmioRd(void *Ctx, unsigned int Off, unsigned int *Dst, unsigned int Words)
{
    RP_RDCTX *c = (RP_RDCTX *)Ctx;
    unsigned int i;

    if (gRpShut != 0 || gClean != 0 || gNoMmio != 0 || KeQueryPerformanceCounter(NULL).QuadPart > c->End) return 0;
    for (i = 0; i < Words; i++) Dst[i] = READ_REGISTER_ULONG(c->Map + Off / 4u + i);
    return 1;
}

static VOID RpRun(VOID)
{
    PHYSICAL_ADDRESS pa;
    LARGE_INTEGER f, t0;
    RP_RDCTX c;
    ULONG i, j;

    gRpRc = RpRamCheck();
    if (gRpRc != 0) return;
    gRpOut = (RP_OUT *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*gRpOut), RP_TAG);   /* zeroed; until the end of the boot */
    if (gRpOut == NULL) {
        gRpRc = RP_RC_POOL;
        return;
    }
    for (i = 0; i < RP_WANT_N; i++) {
        for (j = 0; j < 8 && gRpNames[i][j] != 0; j++) gRpOut->Want[i].Id[j] = (UCHAR)gRpNames[i][j];
    }
    pa.QuadPart = (LONGLONG)RP_DB_PHYS;
    c.Map = (volatile ULONG *)MmMapIoSpaceEx(pa, RP_DB_BYTES, PAGE_READONLY | PAGE_NOCACHE);
    if (c.Map == NULL) {
        gRpRc = RP_RC_MAP;
        return;
    }
    t0 = KeQueryPerformanceCounter(&f);
    c.End = t0.QuadPart + (LONG64)(RP_BUDGET_US * (ULONG64)f.QuadPart / 1000000ULL);
    __try {
        gRpRc = RpDbScan(RpMmioRd, &c, RP_DB_BYTES, (unsigned int *)gRpOut->Hdr, gRpOut->Rec, gRpOut->Want,
                         (unsigned int)RP_WANT_N, &gRpOut->St);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        gRpSeh = (ULONG)GetExceptionCode();
        gRpRc = RP_RC_SEH;
    }
    gRpUs = (ULONG)((ULONG64)(KeQueryPerformanceCounter(NULL).QuadPart - t0.QuadPart) * 1000000ULL / (ULONG64)f.QuadPart);
    MmUnmapIoSpace((PVOID)c.Map, RP_DB_BYTES);
}

/* Marker, read, summary. Only from RpTick under gRpBusy. */
static VOID RpOnce(VOID)
{
    LARGE_INTEGER utc;
    ULONG one = 1;

    gRpPend = TRUE;                                          /* and if the flush failed: the value may already be in the hive */
    gRpPendSt = PepParamPut(L"Rpmh_Pend", REG_DWORD, &one, sizeof(one));
    if (!NT_SUCCESS(gRpPendSt)) {
        RpSetWhy(RP_WHY_PEND);
        return;
    }
    RpRun();
    KeQuerySystemTimePrecise(&utc);
    gRpUtc = utc.QuadPart;
    gRpRunMs = PepNowMs();
    gRpDone = TRUE;
    if (gRpRc == RP_RC_SEH) {
        RpKill(FALSE);
        return;
    }
    gRpWhy = RP_WHY_DONE;
    PcieRing(QC_EV_RPMH, gRpWhy | (gRpRc << 8), (gRpOut != NULL) ? gRpOut->St.Total : 0UL,
             (gRpOut != NULL) ? (gRpOut->St.DupSame | (gRpOut->St.DupDiff << 16)) : 0UL);
    RpTouch();
}

/* PepEvtTimer, after QcTick (PASSIVE, single thread). */
static VOID RpTick(VOID)
{
    ULONG one = 1;

    if (gRpKillNow) {                                        /* kill not on disk => repeat; the marker stays */
        if (!NT_SUCCESS(gRpKillSt)) {
            gRpKillSt = PepParamPut(L"Rpmh_AutoKill", REG_DWORD, &one, sizeof(one));
            if (NT_SUCCESS(gRpKillSt)) {
                RpPendClear();
                RpTouch();
            }
        }
        return;
    }
    if (gRpPend && gRpDone && PepNowMs() - gRpRunMs >= RP_CONFIRM_MS) {
        RpPendClear();                                       /* failure => retry next tick */
        if (!gRpPend) RpTouch();
    }
    if (gRpMode == 0) {
        RpSetWhy(RP_WHY_OFF);
        return;
    }
    if (gRpMode != 1) {
        RpSetWhy(RP_WHY_MODE);
        return;
    }
    if (gRpKillPar != 0) {
        RpSetWhy(RP_WHY_KILL);
        return;
    }
    if (gRpDone) {
        RpSetWhy(RP_WHY_DONE);
        return;
    }
    if ((LONG64)KeQueryInterruptTime() - gDrvStart < (LONG64)RP_DELAY_MS * 10000) {
        RpSetWhy(RP_WHY_WAIT);
        return;
    }
    if (gClean != 0 || gNoMmio != 0) return;                 /* shutdown / sleep / fail-safe: no MMIO at all */
    InterlockedExchange(&gRpBusy, 1);                        /* Busy first, then the Shut check (in RpShutdown -- the reverse) */
    if (InterlockedCompareExchange(&gRpShut, 0, 0) == 0) RpOnce();
    InterlockedExchange(&gRpBusy, 0);
}

/* PepFlushLocked (PASSIVE). The module was never enabled and there was no kill => no value. Then -- 2 flushes per event. */
static VOID RpFlush(_In_ WDFKEY Key)
{
    if (!gRpEver || InterlockedCompareExchange(&gRpDirty, 0, 0) <= 0) return;
    InterlockedDecrement(&gRpDirty);
    PutU(Key, L"Rpmh_Mode", gRpMode);
    PutU(Key, L"Rpmh_Why", gRpWhy);
    PutU(Key, L"Rpmh_Rc", gRpRc);
    PutU(Key, L"Rpmh_VoteAllowed", 0UL);
    PutU(Key, L"Rpmh_Us", gRpUs);
    PutU(Key, L"Rpmh_RunMs", gRpRunMs);
    PutQ(Key, L"Rpmh_RunUtc", gRpUtc);                       /* 0 => the result below is from a previous boot */
    PutU(Key, L"Rpmh_Seh", gRpSeh);
    PutU(Key, L"Rpmh_PendPrev", gRpPendPrev);
    PutU(Key, L"Rpmh_PendSt", (ULONG)gRpPendSt);
    PutU(Key, L"Rpmh_PendNow", (ULONG)gRpPend);
    PutU(Key, L"Rpmh_ClrSt", (ULONG)gRpClrSt);
    PutU(Key, L"Rpmh_KillNow", (ULONG)gRpKillNow);
    PutU(Key, L"Rpmh_KillSt", (ULONG)gRpKillSt);
    if (!gRpDone || gRpOut == NULL) return;
    PutB(Key, L"Rpmh_Hdr", gRpOut->Hdr, sizeof(gRpOut->Hdr));
    PutB(Key, L"Rpmh_Stat", &gRpOut->St, sizeof(gRpOut->St));
    PutB(Key, L"Rpmh_Want", gRpOut->Want, sizeof(gRpOut->Want));
    if (gRpOut->St.Total != 0) PutB(Key, L"Rpmh_Tab", gRpOut->Rec, gRpOut->St.Total * (ULONG)sizeof(RPDB_REC));
}
