// SPDX-License-Identifier: MIT
/*
 * elishpep_qc.h -- 3.0.0.22: wave 4a0 Wi-Fi (QCA6390) -- Qualcomm PEP interfaces, WLAN_EN, PCIe0 logs
 * (GCC/TLMM only), separate UAR7/GENI ring, production profile. Included ONCE in elishpep.c, AFTER elishpep_se6.h
 * (uses SE6_REC/SE6_RING, gSe6Lock, Se6Snap, Se6Rd/Se6Wr).
 *
 * EVERYTHING NEW IS OFF BY DEFAULT (INF: 0) and is read AT RUNTIME: the timer (PASSIVE, 1 s) once per QC_POLL_TICKS (5 s)
 * re-reads Services\elishpep\Parameters (WlanEnMode, WlanEn_AutoKill, Pep_QcIfaces, ProdProfile, ProdFlushMin, Uar7SnapS,
 * Pcie4a0S). No reinstall or reboot needed (the .22 .sys itself needs a reboot, see README).
 *
 *   WlanEnMode = 1: GPIO20 (WLAN_EN) => io = 2 (OUT=1) THEN ctl = 0x3C3 (func0, PU, 16 mA, OE) -- as Linux
 *     (gpio20 out high func0 16mA pull up), no low pulse; read back, WLEN event in Pcie_Ring. Once per boot.
 *     Before the write WlanEn_Pend=1 with ZwFlushKey (failed => no write, retry next tick); after 30 s => 0.
 *     Start with WlanEn_Pend=1 (boot did not survive 30 s) => WlanEnMode=0, WlanEn_AutoKill=1 (cleared only by a human).
 *     1 -> 0 does NOT drive WLAN_EN low (event only), to avoid toggling chip power.
 *   Pep_QcIfaces = 1: device interface {55beca03} (IoRegisterDeviceInterface on the PDO only at first enable +
 *     IoSetDeviceInterfaceState TRUE/FALSE per the parameter, only after D0Entry) and IRP_MN_QUERY_INTERFACE
 *     {a0e1dd36} 0x28/v1 (1 function), {99f8bbdb-...d76c} and {...e76c} 0x38/v1 (3 functions). Stub functions: counter,
 *     IRQL and arguments in Pcie_Ring; STATUS_SUCCESS at PASSIVE, STATUS_ACCESS_DENIED (0xC0000022) above. Query at 0 =>
 *     not handled (passed down the stack). r2 (review): the buffer behind an argument is NOT read at all -- MmIsAddressValid does not protect
 *     against MMIO/device memory; BUF0 and L2PIN events and the Qc_Buf value removed, BUF1 only with B=0xFF and NTSTATUS.
 *     Pep_QcIfaces = 2: code {b923df84}/{a1a32ce8} exists but is BLOCKED in .22 (QC_L2_ALLOWED 0): acts as 1 + event QC_L2OFF
 *     ("level 2 disabled in .22"); the PERST pin 35 -> 79 translation was removed in r2 (it needed a buffer read).
 *   Pcie4a0S = 1..60: once per N s a snapshot of GCC/TLMM ONLY (always under clock; READONLY mapping): TLMM GPIO20/79/80/81
 *     ctl+io, GCC PCIE_0_GDSCR 0x16B004, CBCR pcie_0 slv_q2a/slv_axi/mstr_axi/cfg_ahb/aux/pipe, phy_aux 0x16F004,
 *     phy_refgen 0x16F02C, clkref 0x18C004, vote 0x152008. Changes => PCIE_CHG in Pcie_Ring. PARF/PHY/DBI are NOT READ.
 *   Uar7SnapS = 1..60: once per N s, only when SE6 is serviced (Se6Enable=1, mappings alive) and under gSe6Lock
 *     Se6Snap gave Why=0 (m_ahb/s_ahb/core/core_2x/CBCR s6/RCG enabled -- the same check as Se6_Live in .21):
 *     GENI_STATUS, GENI_IOS (bit1 IO2 = CTS, bit0 = RX), UART_MANUAL_RFR (RTS), M_CMD0, M_IRQ_STATUS, S_CMD0,
 *     S_IRQ_STATUS, TX/RX_FIFO_STATUS => separate ring Uar7_Ring (32 x 48 B; changes only or once per 60 s).
 *   Se6WaitDurableMs (elishpep_se6.h): r2 -- DISABLED at compile time (SE6_WAIT_ALLOWED 0), the value is ignored.
 *   ProdProfile = 1: Device Parameters are written only on an event (gFlushNow) and once per ProdFlushMin min (default 10, 1..60;
 *     new ring events -- not more often than once per 60 s), ZwFlushKey only with an event or a periodic flush, Se6RingZw
 *     acts as 0, periodic E1_Last* -- once per ProdFlushMin min. 0 = as .21 (Pep_* every 2 s, ZwFlushKey every 30 s,
 *     SE6 ring every second).
 *
 * Pitfalls: no RMW of shared GCC registers (0x52008 is only READ); the only write is GPIO20 (TLMM,
 *   the pin's own register) under gSe6Lock. No SPMI, no access via qcgpio/GIO0, no PARF/PHY/DBI.
 */

/* ---------------- GUID ---------------- */
static const GUID GUID_QC_PEP_DI =      /* {55beca03-ba2c-4fbc-9efc-ee8eca56f0c7}: device interface qcpep */
    { 0x55beca03, 0xba2c, 0x4fbc, { 0x9e, 0xfc, 0xee, 0x8e, 0xca, 0x56, 0xf0, 0xc7 } };
static const GUID GUID_QC_A0E1 =        /* {a0e1dd36-dfb9-4c0e-bbaa-78f0746be181}: 0x28/v1, f(AeoB) */
    { 0xa0e1dd36, 0xdfb9, 0x4c0e, { 0xbb, 0xaa, 0x78, 0xf0, 0x74, 0x6b, 0xe1, 0x81 } };
static const GUID GUID_QC_99F8_D =      /* {99f8bbdb-5b65-444b-adbe-5b87efedd76c}: 0x38/v1, 3 functions */
    { 0x99f8bbdb, 0x5b65, 0x444b, { 0xad, 0xbe, 0x5b, 0x87, 0xef, 0xed, 0xd7, 0x6c } };
static const GUID GUID_QC_99F8_E =      /* {99f8bbdb-5b65-444b-adbe-5b87efede76c}: qcpep variant */
    { 0x99f8bbdb, 0x5b65, 0x444b, { 0xad, 0xbe, 0x5b, 0x87, 0xef, 0xed, 0xe7, 0x6c } };
static const GUID GUID_QC_PPX_NOTIFY =  /* {b923df84-dc45-48da-a023-65a59ee2e62a}: level 2 (blocked in .22) */
    { 0xb923df84, 0xdc45, 0x48da, { 0xa0, 0x23, 0x65, 0xa5, 0x9e, 0xe2, 0xe6, 0x2a } };
static const GUID GUID_QC_PPX_DDI =     /* {a1a32ce8-899d-4b9b-b089-ba84d1da5caf}: level 2, 0x28/v1 */
    { 0xa1a32ce8, 0x899d, 0x4b9b, { 0xb0, 0x89, 0xba, 0x84, 0xd1, 0xda, 0x5c, 0xaf } };

#define QC_L2_ALLOWED    0               /* .22: level 2 is log only */
#define QC_POLL_TICKS    5               /* Parameters re-read interval, ticks (s) */
#define QC_PROD_RING_S   60              /* ProdProfile: flush for new ring events not more often than, s */

/* ---------------- Pcie_Ring: 16 + 64 x 24 B (same format as Se6_Ring; different Magic) ---------------- */
#define PCIE_RING_MAGIC  0x52494350UL    /* "PCIR" */
typedef struct _QC_RING_LIVE {
    SE6_REC R[SE6_RING_N];
    volatile LONG Seq;                   /* last issued Seq */
    volatile LONG Flushed;               /* Seq at the moment of the last snapshot into the registry */
} QC_RING_LIVE;
static QC_RING_LIVE gPcieRing;
static SE6_RING gPcieRingSnap;           /* only under gFlushLock (PepFlushLocked) */

/* Pcie_Ring event types (Type in the upper 16 bits of Tci). */
#define QC_EV_LEVEL      1   /* A: Pep_QcIfaces as read, B: effective level, C: previous effective */
#define QC_EV_L2OFF      2   /* A: 2 -- "level 2 disabled in .22" (level 1 in effect) */
#define QC_EV_DI         3   /* A: desired state 0/1, B: NTSTATUS of IoRegisterDeviceInterface, C: IoSetDeviceInterfaceState */
#define QC_EV_QI         4   /* A: if | handled<<8 | Version<<16, B: request Size, C: reply NTSTATUS (0xFFFFFFFF -- passed down the stack) */
#define QC_EV_CALL       5   /* A: fn | n<<16, B/C: arg0 (low/high 32 bits); IRQL is in Tci */
#define QC_EV_ARGS       6   /* A/B: arg1 (low/high), C: arg2 (low) */
#define QC_EV_BUF0       7   /* r2: NOT written (buffer is not read); number reserved */
#define QC_EV_BUF1       8   /* r2: A: 0, B: 0xFF (buffer not read), C: returned NTSTATUS */
#define QC_EV_WLEN       9   /* A: code (WLEN_*), B: ctl | io<<16 BEFORE, C: ctl | io<<16 AFTER */
#define QC_EV_PCIE_CHG  10   /* A: DWORD index in PCIE_SNAP, B: was, C: became */
#define QC_EV_PCIE_ON   11   /* A: Pcie4a0S, B: mask of mappings, C: 0 */
#define QC_EV_PROD      12   /* A: ProdProfile, B: ProdFlushMin, C: previous ProdProfile */
#define QC_EV_L2PIN     13   /* r2: NOT written (pin translation needed a buffer read); number reserved */
#define QC_EV_UAR7      14   /* A: Uar7SnapS, B: Se6_On, C: 0 (parameter change) */
#define QC_EV_RPMH      15   /* 3.0.0.25. A: Rpmh_Why | Rpmh_Rc<<8, B: cmd-db records (kill: Rpmh_Fails), C: DupSame | DupDiff<<16 (kill: NTSTATUS) */

/* WLEN codes (A) */
#define WLEN_ALREADY     0   /* ctl already 0x3C3 and OUT=1 -- not written */
#define WLEN_WROTE       1   /* io=2, ctl=0x3C3 written */
#define WLEN_BADRB       0x100   /* | : readback after the write did not match */
#define WLEN_IGN_LOW     0x10    /* WlanEnMode 1 -> 0: not lowered, log only */
#define WLEN_KILL        0x20    /* auto-kill at start (WlanEn_Pend=1 from the previous boot) */

/* Any IRQL <= HIGH_LEVEL, no blocking and no allocations (as Se6Ring). */
static VOID QcRingAdd(_Inout_ QC_RING_LIVE *L, _In_ ULONG Type, _In_ ULONG A, _In_ ULONG B, _In_ ULONG C)
{
    LONG s = InterlockedIncrement(&L->Seq);
    SE6_REC *r = &L->R[((ULONG)s - 1UL) % SE6_RING_N];

    InterlockedExchange((volatile LONG *)&r->Seq, 0);
    r->Ms = (ULONG)(KeQueryInterruptTime() / 10000);
    r->Tci = ((Type & 0xFFFFUL) << 16) | ((KeGetCurrentProcessorNumberEx(NULL) & 0xFFUL) << 8) |
             ((ULONG)KeGetCurrentIrql() & 0xFFUL);
    r->A = A;
    r->B = B;
    r->C = C;
    InterlockedExchange((volatile LONG *)&r->Seq, s);
}

/* PASSIVE (under gFlushLock): consistent snapshot, like Se6RingSnapshot. */
static VOID QcRingSnapshot(_Inout_ QC_RING_LIVE *L, _Out_ SE6_RING *d, _In_ ULONG Magic)
{
    ULONG i, s1, s2;

    d->Magic = Magic;
    d->Layout = PEP_BUILD;
    d->Seq = (ULONG)InterlockedCompareExchange(&L->Seq, 0, 0);
    d->Torn = 0;
    for (i = 0; i < SE6_RING_N; i++) {
        s1 = (ULONG)InterlockedCompareExchange((volatile LONG *)&L->R[i].Seq, 0, 0);
        d->R[i].Ms = L->R[i].Ms;
        d->R[i].Tci = L->R[i].Tci;
        d->R[i].A = L->R[i].A;
        d->R[i].B = L->R[i].B;
        d->R[i].C = L->R[i].C;
        s2 = (ULONG)InterlockedCompareExchange((volatile LONG *)&L->R[i].Seq, 0, 0);
        if (s1 != s2 || (s1 != 0 && ((s1 - 1UL) % SE6_RING_N) != i)) {
            d->R[i].Seq = 0;
            d->Torn++;
        } else {
            d->R[i].Seq = s1;
        }
    }
    InterlockedExchange(&L->Flushed, (LONG)d->Seq);
}

static BOOLEAN QcRingDirty(_In_ QC_RING_LIVE *L)
{
    return (BOOLEAN)(InterlockedCompareExchange(&L->Seq, 0, 0) != InterlockedCompareExchange(&L->Flushed, 0, 0));
}

#define PcieRing(t, a, b, c) QcRingAdd(&gPcieRing, (ULONG)(t), (ULONG)(a), (ULONG)(b), (ULONG)(c))

/* ---------------- parameters (runtime) ---------------- */
static ULONG    gWlanEnModeRaw = 0;              /* Parameters\WlanEnMode (absent => 0) */
static ULONG    gWlanKillPar = 0;                /* Parameters\WlanEn_AutoKill (live; != 0 => WlanEnMode is ignored) */
static ULONG    gWlanPendPrev = 0;               /* Parameters\WlanEn_Pend at start (DriverEntry only) */
static ULONG    gQcLevelRaw = 0;                 /* Parameters\Pep_QcIfaces as read */
static volatile LONG gQcLevel = 0;               /* effective level 0/1 (2 => 1 in .22) */
static volatile LONG gProd = 0;                  /* Parameters\ProdProfile 0/1 */
static ULONG    gProdFlushMin = 10;              /* Parameters\ProdFlushMin 1..60 */
static ULONG    gUar7SnapS = 0;                  /* Parameters\Uar7SnapS 0..60 */
static ULONG    gPcieS = 0;                      /* Parameters\Pcie4a0S 0..60 */
static ULONG    gParPollN = 0;                   /* how many times re-read */
static NTSTATUS gParPollSt = PEP_NOT_TRIED;      /* status of the last key open */
static ULONG    gProdLastTick = 0, gProdFlushN = 0;
static KSPIN_LOCK gQcLock;                       /* snapshots of PCIE_SNAP and Uar7_Ring (timer <-> PepFlush) */

/* ---------------- WLAN_EN (GPIO20) ---------------- */
#define QC_PA_TLMM_N     0x0F900000ULL   /* tlmm north (pinctrl-sm8250.c: GPIO20/79/80/81 = NORTH), ctl = +0x1000*n, io = +4 */
#define QC_WLEN_GPIO     20
#define QC_WLEN_CFG      SE6_TLMM(0, 3, 7, 1)   /* func0, pull-up, 16 mA, OE = 0x3C3 (Linux: out high func0 16mA pull up) */
#define QC_TLMM_OUT      0x2UL           /* io bit1 = GPIO_OUT */
static PUCHAR   gWlanPin = NULL;                 /* RW mapping of the GPIO20 page (only after WlanEnMode=1) */
static ULONG    gWlanApplied = 0;                /* 1 -- applied in this boot */
static ULONG    gWlanWhy = 1;                    /* 0 applied; 1 WlanEnMode!=1; 2 WlanEn_AutoKill; 3 1->0 (log only);
                                                  * 5 mapping; 6 WlanEn_Pend not written (retry) */
static ULONG    gWlanCtl0 = 0xFFFFFFFFUL, gWlanIo0 = 0xFFFFFFFFUL, gWlanCtl1 = 0xFFFFFFFFUL, gWlanIo1 = 0xFFFFFFFFUL;
static ULONG    gWlanMs = 0xFFFFFFFFUL, gWlanCode = 0xFFFFFFFFUL, gWlanPendFailN = 0;
static NTSTATUS gWlanPendSt = PEP_NOT_TRIED, gWlanPendClrSt = PEP_NOT_TRIED, gWlanKillSt = PEP_NOT_TRIED;
static BOOLEAN  gWlanPendClr = FALSE, gWlanLowLogged = FALSE;
static ULONG    gWlanAutoKillNow = 0;

/* ---------------- Qualcomm PEP interfaces ---------------- */
#define QC_IF_A0E1       0
#define QC_IF_99F8_D     1
#define QC_IF_99F8_E     2
#define QC_IF_PPX        3               /* level 2 */
#define QC_IF_N          4
#define QC_FN_N          8               /* 0: a0e1.f0; 1..3: 99f8 d76c f0..f2; 4..6: 99f8 e76c f0..f2; 7: a1a32ce8.f0 */

typedef NTSTATUS (*PFN_QC_STUB)(PVOID, PVOID, PVOID, PVOID);
typedef struct _QC_IF28 { INTERFACE Hdr; PFN_QC_STUB Fn[1]; } QC_IF28;
typedef struct _QC_IF38 { INTERFACE Hdr; PFN_QC_STUB Fn[3]; } QC_IF38;
C_ASSERT(sizeof(INTERFACE) == 0x20);
C_ASSERT(sizeof(QC_IF28) == 0x28);
C_ASSERT(sizeof(QC_IF38) == 0x38);

static ULONG    gQcCtx[QC_IF_N];                 /* interface Context = &gQcCtx[i] (to see whether it is passed) */
static volatile LONG gQcCallN[QC_FN_N], gQcCallIrql[QC_FN_N];
static volatile LONG gQcQiN = 0, gQcQiOk = 0, gQcQiRej = 0, gQcQiOther = 0, gQcQiOtherLast = 0;
static volatile LONG gQcRefN = 0, gQcDerefN = 0;
static UNICODE_STRING gQcSym;                    /* symbolic link {55beca03} (IoRegisterDeviceInterface) */
static BOOLEAN  gQcDiReg = FALSE;
static volatile LONG gQcDiOn = 0;
static ULONG    gQcDiN = 0, gQcDiFail = 0;
static NTSTATUS gQcDiRegSt = PEP_NOT_TRIED, gQcDiSetSt = PEP_NOT_TRIED;
static ULONG    gQcL2Logged = 0;

/* Shared stub (any IRQL): counter, IRQL, arguments. Does nothing with the hardware.
 * r2 (review): memory behind the arguments is NOT read at all (MmIsAddressValid does not protect against MMIO/device memory). */
static NTSTATUS QcCall(_In_ ULONG Fn, _In_opt_ PVOID A0, _In_opt_ PVOID A1, _In_opt_ PVOID A2)
{
    KIRQL irql = KeGetCurrentIrql();
    LONG n = InterlockedIncrement(&gQcCallN[Fn]);
    NTSTATUS st = (irql == PASSIVE_LEVEL) ? STATUS_SUCCESS : STATUS_ACCESS_DENIED;
    ULONG64 a0 = (ULONG64)(ULONG_PTR)A0, a1 = (ULONG64)(ULONG_PTR)A1;

    PepMaxL(&gQcCallIrql[Fn], (LONG)irql);
    PcieRing(QC_EV_CALL, Fn | ((ULONG)n << 16), (ULONG)a0, (ULONG)(a0 >> 32));
    PcieRing(QC_EV_ARGS, (ULONG)a1, (ULONG)(a1 >> 32), (ULONG)(ULONG_PTR)A2);
    PcieRing(QC_EV_BUF1, 0, 0xFFUL, (ULONG)st);              /* r2: B = 0xFF -- buffer is not read */
    return st;
}

static NTSTATUS QcFn0(PVOID a, PVOID b, PVOID c, PVOID d) { UNREFERENCED_PARAMETER(d); return QcCall(0, a, b, c); }
static NTSTATUS QcFn1(PVOID a, PVOID b, PVOID c, PVOID d) { UNREFERENCED_PARAMETER(d); return QcCall(1, a, b, c); }
static NTSTATUS QcFn2(PVOID a, PVOID b, PVOID c, PVOID d) { UNREFERENCED_PARAMETER(d); return QcCall(2, a, b, c); }
static NTSTATUS QcFn3(PVOID a, PVOID b, PVOID c, PVOID d) { UNREFERENCED_PARAMETER(d); return QcCall(3, a, b, c); }
static NTSTATUS QcFn4(PVOID a, PVOID b, PVOID c, PVOID d) { UNREFERENCED_PARAMETER(d); return QcCall(4, a, b, c); }
static NTSTATUS QcFn5(PVOID a, PVOID b, PVOID c, PVOID d) { UNREFERENCED_PARAMETER(d); return QcCall(5, a, b, c); }
static NTSTATUS QcFn6(PVOID a, PVOID b, PVOID c, PVOID d) { UNREFERENCED_PARAMETER(d); return QcCall(6, a, b, c); }
static NTSTATUS QcFn7(PVOID a, PVOID b, PVOID c, PVOID d) { UNREFERENCED_PARAMETER(d); return QcCall(7, a, b, c); }

static VOID QcRef(PVOID Ctx) { UNREFERENCED_PARAMETER(Ctx); InterlockedIncrement(&gQcRefN); }
static VOID QcDeref(PVOID Ctx) { UNREFERENCED_PARAMETER(Ctx); InterlockedIncrement(&gQcDerefN); }

/* IRP_MN_QUERY_INTERFACE (PASSIVE). TRUE => handled, *St = IRP status; FALSE => pass down the stack. */
static BOOLEAN QcQueryInterface(_In_ PIO_STACK_LOCATION S, _Out_ NTSTATUS *St)
{
    const GUID *g = S->Parameters.QueryInterface.InterfaceType;
    USHORT size = S->Parameters.QueryInterface.Size, ver = S->Parameters.QueryInterface.Version;
    PINTERFACE itf = S->Parameters.QueryInterface.Interface;
    ULONG idx, need;
    LONG lvl = InterlockedCompareExchange(&gQcLevel, 0, 0);
#if QC_L2_ALLOWED
    BOOLEAN l2 = (BOOLEAN)(gQcLevelRaw == 2);
#else
    BOOLEAN l2 = FALSE;                                      /* .22: {a1a32ce8} is never given out */
#endif

    *St = STATUS_NOT_SUPPORTED;
    if (g == NULL) return FALSE;
    if (IsEqualGUID(g, &GUID_QC_A0E1)) idx = QC_IF_A0E1;
    else if (IsEqualGUID(g, &GUID_QC_99F8_D)) idx = QC_IF_99F8_D;
    else if (IsEqualGUID(g, &GUID_QC_99F8_E)) idx = QC_IF_99F8_E;
    else if (IsEqualGUID(g, &GUID_QC_PPX_DDI)) idx = QC_IF_PPX;
    else {
        InterlockedIncrement(&gQcQiOther);
        InterlockedExchange(&gQcQiOtherLast, (LONG)g->Data1);
        return FALSE;
    }
    InterlockedIncrement(&gQcQiN);
    need = (idx == QC_IF_99F8_D || idx == QC_IF_99F8_E) ? (ULONG)sizeof(QC_IF38) : (ULONG)sizeof(QC_IF28);
    if (lvl < 1 || (idx == QC_IF_PPX && !l2) || itf == NULL || size < need || ver < 1) {
        InterlockedIncrement(&gQcQiRej);
        PcieRing(QC_EV_QI, idx | ((ULONG)ver << 16), size, 0xFFFFFFFFUL);
        return FALSE;
    }
    RtlZeroMemory(itf, need);
    itf->Size = (USHORT)need;
    itf->Version = 1;
    itf->Context = &gQcCtx[idx];
    itf->InterfaceReference = QcRef;
    itf->InterfaceDereference = QcDeref;
    if (idx == QC_IF_A0E1) {
        ((QC_IF28 *)itf)->Fn[0] = QcFn0;
    } else if (idx == QC_IF_99F8_D) {
        ((QC_IF38 *)itf)->Fn[0] = QcFn1;
        ((QC_IF38 *)itf)->Fn[1] = QcFn2;
        ((QC_IF38 *)itf)->Fn[2] = QcFn3;
    } else if (idx == QC_IF_99F8_E) {
        ((QC_IF38 *)itf)->Fn[0] = QcFn4;
        ((QC_IF38 *)itf)->Fn[1] = QcFn5;
        ((QC_IF38 *)itf)->Fn[2] = QcFn6;
    } else {
        ((QC_IF28 *)itf)->Fn[0] = QcFn7;
    }
    QcRef(itf->Context);                                     /* the provider takes a reference before returning */
    InterlockedIncrement(&gQcQiOk);
    *St = STATUS_SUCCESS;
    PcieRing(QC_EV_QI, idx | 0x100UL | ((ULONG)ver << 16), size, (ULONG)STATUS_SUCCESS);
    return TRUE;
}

/* EvtDeviceWdmIrpPreprocess (IRP_MJ_PNP / IRP_MN_QUERY_INTERFACE), PASSIVE. Always assigned (DeviceAdd); the decision is
 * by the current gQcLevel. Not our GUID or level 0 => as .21 (KMDF passes it down the stack). */
static NTSTATUS QcEvtPreprocessPnp(_In_ WDFDEVICE Device, _Inout_ PIRP Irp)
{
    PIO_STACK_LOCATION s = IoGetCurrentIrpStackLocation(Irp);
    NTSTATUS st;

    if (s->MinorFunction == IRP_MN_QUERY_INTERFACE && QcQueryInterface(s, &st)) {
        Irp->IoStatus.Status = st;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return st;
    }
    IoSkipCurrentIrpStackLocation(Irp);
    return WdfDeviceWdmDispatchPreprocessedIrp(Device, Irp);
}

static UCHAR gQcPnpMinors[] = { IRP_MN_QUERY_INTERFACE };

/* PepEvtDeviceAdd, BEFORE WdfDeviceCreate. */
static VOID QcDeviceInit(_Inout_ PWDFDEVICE_INIT DeviceInit)
{
    (VOID)WdfDeviceInitAssignWdmIrpPreprocessCallback(DeviceInit, QcEvtPreprocessPnp, IRP_MJ_PNP, gQcPnpMinors,
                                                      ARRAYSIZE(gQcPnpMinors));
}

/* Timer (PASSIVE): state of {55beca03} by level. Registration only at first enable; only after D0Entry. */
static VOID QcDiTick(_In_ WDFDEVICE Dev)
{
    LONG want = InterlockedCompareExchange(&gQcLevel, 0, 0);
    PDEVICE_OBJECT pdo;
    NTSTATUS st;

    if (want == InterlockedCompareExchange(&gQcDiOn, 0, 0) || gD0EntryN == 0 || gQcDiFail >= 3) return;
    if (!gQcDiReg) {
        if (want == 0) return;
        pdo = WdfDeviceWdmGetPhysicalDevice(Dev);
        st = (pdo != NULL) ? IoRegisterDeviceInterface(pdo, &GUID_QC_PEP_DI, NULL, &gQcSym) : STATUS_NO_SUCH_DEVICE;
        gQcDiRegSt = st;
        if (!NT_SUCCESS(st)) {
            gQcDiFail++;
            PcieRing(QC_EV_DI, want, st, 0xFFFFFFFFUL);
            InterlockedExchange(&gFlushNow, 1);
            return;
        }
        gQcDiReg = TRUE;
    }
    st = IoSetDeviceInterfaceState(&gQcSym, (want != 0) ? TRUE : FALSE);
    gQcDiSetSt = st;
    if (NT_SUCCESS(st)) {
        InterlockedExchange(&gQcDiOn, want);
        gQcDiN++;
    } else {
        gQcDiFail++;
    }
    PcieRing(QC_EV_DI, want, gQcDiRegSt, st);
    InterlockedExchange(&gFlushNow, 1);
}

#if QC_L2_ALLOWED
/* Level 2 (NOT compiled in .22): device interfaces {b923df84} (PnP notification qcppx) and {a1a32ce8} (QI QCPPX DDI).
 * Enable only; the PERST 35 -> 79 translation was removed in r2 (it needed a buffer read; GPIO79 write is .23+). */
static UNICODE_STRING gQcSymL2[2];
static BOOLEAN gQcL2Reg = FALSE;
static VOID QcDiL2Tick(_In_ WDFDEVICE Dev)
{
    PDEVICE_OBJECT pdo = WdfDeviceWdmGetPhysicalDevice(Dev);
    if (gQcL2Reg || gQcLevelRaw != 2 || pdo == NULL || gD0EntryN == 0) return;
    if (NT_SUCCESS(IoRegisterDeviceInterface(pdo, &GUID_QC_PPX_NOTIFY, NULL, &gQcSymL2[0])) &&
        NT_SUCCESS(IoRegisterDeviceInterface(pdo, &GUID_QC_PPX_DDI, NULL, &gQcSymL2[1]))) {
        (VOID)IoSetDeviceInterfaceState(&gQcSymL2[1], TRUE);
        (VOID)IoSetDeviceInterfaceState(&gQcSymL2[0], TRUE);
        gQcL2Reg = TRUE;
    }
}
#endif

/* PepEvtD0Exit (D3Final): disable the interface if enabled. */
static VOID QcDiOff(VOID)
{
    if (gQcDiReg && InterlockedCompareExchange(&gQcDiOn, 0, 0) != 0) {
        gQcDiSetSt = IoSetDeviceInterfaceState(&gQcSym, FALSE);
        if (NT_SUCCESS(gQcDiSetSt)) InterlockedExchange(&gQcDiOn, 0);
        PcieRing(QC_EV_DI, 0, gQcDiRegSt, gQcDiSetSt);
    }
}

/* ---------------- 4a0: GCC/TLMM PCIe0 (read only) ---------------- */
#define QC_PA_GCC52      0x00152000ULL   /* +0x008 APCS vote (bits 0..5 = pcie_0 slv_axi/mstr/cfg/aux/pipe/slv_q2a) */
#define QC_PA_GCC6B      0x0016B000ULL   /* +0x004 PCIE_0_GDSCR, +0x010 slv_q2a, +0x014 slv_axi, +0x01C mstr_axi,
                                          * +0x024 cfg_ahb, +0x028 aux, +0x02C pipe (gcc-sm8250.c halt_reg) */
#define QC_PA_GCC6F      0x0016F000ULL   /* +0x004 pcie_phy_aux, +0x02C pcie0_phy_refgen */
#define QC_PA_GCC8C      0x0018C000ULL   /* +0x004 pcie_wifi_clkref_en */
static const UCHAR gPcieGpio[4] = { 20, 79, 80, 81 };   /* WLAN_EN, PERST, CLKREQ (pci_e0), WAKE */

typedef struct _PCIE_SNAP {              /* REG_BINARY Pcie_Live / Pcie_Snap0: 24 DWORD */
    ULONG Layout, Ms;                    /* 0..1 */
    ULONG GpioCtl[4], GpioIo[4];         /* 2..9: GPIO20, 79, 80, 81 */
    ULONG Gdscr;                         /* 10 */
    ULONG SlvQ2a, SlvAxi, MstrAxi, CfgAhb, Aux, Pipe;   /* 11..16 */
    ULONG PhyAux, Refgen, Clkref, Vote;  /* 17..20 */
    ULONG MapMask, Rsv[2];               /* 21..23 */
} PCIE_SNAP;
C_ASSERT(sizeof(PCIE_SNAP) == 24 * sizeof(ULONG));
C_ASSERT(FIELD_OFFSET(PCIE_SNAP, Gdscr) == 10 * sizeof(ULONG) && FIELD_OFFSET(PCIE_SNAP, Vote) == 20 * sizeof(ULONG));

static PUCHAR   gPcieMap[8];                     /* 0 G52, 1 G6B, 2 G6F, 3 G8C, 4..7 TLMM GPIO20/79/80/81 -- READONLY */
static ULONG    gPcieMapMask = 0, gPcieMapped = 0;
static PCIE_SNAP gPcieLive, gPcieSnap0, gPciePrev;
static ULONG    gPcieN = 0, gPcieChgN = 0, gPcieChgDrop = 0;
static BOOLEAN  gPcieHave0 = FALSE;

static VOID PcieMapOnce(VOID)
{
    static const ULONG64 pa[4] = { QC_PA_GCC52, QC_PA_GCC6B, QC_PA_GCC6F, QC_PA_GCC8C };
    BOOLEAN fb;
    ULONG i;

    if (gPcieMapped) return;
    gPcieMapped = 1;
    for (i = 0; i < 4; i++) gPcieMap[i] = PepMap(pa[i], FALSE, &fb);
    for (i = 0; i < 4; i++) gPcieMap[4 + i] = PepMap(QC_PA_TLMM_N + 0x1000ULL * gPcieGpio[i], FALSE, &fb);
    for (i = 0; i < 8; i++) if (gPcieMap[i] != NULL) gPcieMapMask |= 1UL << i;
}

static VOID PcieSample(_Out_ PCIE_SNAP *s)
{
    ULONG i;

    RtlFillMemory(s, sizeof(*s), 0xFF);
    s->Layout = PEP_BUILD;
    s->Ms = PepNowMs();
    s->MapMask = gPcieMapMask;
    s->Rsv[0] = s->Rsv[1] = 0;
    for (i = 0; i < 4; i++) {
        s->GpioCtl[i] = Se6Rd(gPcieMap[4 + i], 0x0);
        s->GpioIo[i] = Se6Rd(gPcieMap[4 + i], 0x4);
    }
    s->Gdscr = Se6Rd(gPcieMap[1], 0x004);
    s->SlvQ2a = Se6Rd(gPcieMap[1], 0x010);
    s->SlvAxi = Se6Rd(gPcieMap[1], 0x014);
    s->MstrAxi = Se6Rd(gPcieMap[1], 0x01C);
    s->CfgAhb = Se6Rd(gPcieMap[1], 0x024);
    s->Aux = Se6Rd(gPcieMap[1], 0x028);
    s->Pipe = Se6Rd(gPcieMap[1], 0x02C);
    s->PhyAux = Se6Rd(gPcieMap[2], 0x004);
    s->Refgen = Se6Rd(gPcieMap[2], 0x02C);
    s->Clkref = Se6Rd(gPcieMap[3], 0x004);
    s->Vote = Se6Rd(gPcieMap[0], 0x008);
}

/* Timer (PASSIVE). Only Pcie4a0S != 0, once per N ticks. DWORD 2..20 changes => PCIE_CHG (up to 8 events per snapshot). */
static VOID PcieTick(VOID)
{
    PCIE_SNAP s;
    KIRQL old;
    ULONG i, ev = 0;
    const ULONG *a, *b;

    if (gPcieS == 0 || (gTick % gPcieS) != 0) return;
    if (!gPcieMapped) {
        PcieMapOnce();
        PcieRing(QC_EV_PCIE_ON, gPcieS, gPcieMapMask, 0);
    }
    PcieSample(&s);
    gPcieN++;
    if (gPcieHave0) {
        a = (const ULONG *)&gPciePrev;
        b = (const ULONG *)&s;
        for (i = 2; i <= 20; i++) {
            if (a[i] == b[i]) continue;
            gPcieChgN++;
            if (ev < 8) {
                PcieRing(QC_EV_PCIE_CHG, i, a[i], b[i]);
                ev++;
            } else {
                gPcieChgDrop++;
            }
        }
    }
    gPciePrev = s;
    KeAcquireSpinLock(&gQcLock, &old);
    if (!gPcieHave0) gPcieSnap0 = s;
    gPcieLive = s;
    KeReleaseSpinLock(&gQcLock, old);
    if (!gPcieHave0) {
        gPcieHave0 = TRUE;
        InterlockedExchange(&gFlushNow, 1);
    }
}

/* ---------------- Uar7_Ring: GENI SE6 snapshots (under clock only) ---------------- */
#define UAR7_RING_N      32
#define UAR7_RING_MAGIC  0x37524155UL    /* "UAR7" */
#define SE6_O_MCMD0      0x600           /* geni-se.h SE_GENI_M_CMD0 */
#define SE6_O_MIRQ       0x610           /* SE_GENI_M_IRQ_STATUS */
#define SE6_O_SCMD0      0x630           /* SE_GENI_S_CMD0 */
#define SE6_O_SIRQ       0x640           /* SE_GENI_S_IRQ_STATUS */
#define SE6_O_TXFS       0x800           /* SE_GENI_TX_FIFO_STATUS */
#define SE6_O_RXFS       0x804           /* SE_GENI_RX_FIFO_STATUS (NOT 0x780 RX_FIFOn -- reading would take a byte) */
#define SE6_O_IOS        0x908           /* SE_GENI_IOS: bit1 IO2_DATA_IN (CTS), bit0 RX_DATA_IN */
#define SE6_O_RFR        0x2AC           /* SE_UART_MANUAL_RFR (qcom_geni_serial.c): bit31 EN, bit1 NOT_READY (RTS) */
typedef struct _UAR7_REC {               /* 48 bytes */
    ULONG Seq, Ms;                       /* Seq 1..; Ms -- KeQueryInterruptTime/10000 */
    ULONG Why;                           /* SE6_WHY_* | Skip << 8; 0 => SE registers read */
    ULONG Status, Ios, Rfr, MCmd0, MIrq, SCmd0, SIrq, TxFifo, RxFifo;   /* 0xFFFFFFFF -- not read */
} UAR7_REC;
typedef struct _UAR7_RING {              /* REG_BINARY Uar7_Ring = 16 + 32 x 48 = 1552 bytes */
    ULONG Magic, Layout, Seq, Rsv;
    UAR7_REC R[UAR7_RING_N];
} UAR7_RING;
C_ASSERT(sizeof(UAR7_REC) == 48);
C_ASSERT(sizeof(UAR7_RING) == 16 + UAR7_RING_N * 48);
static UAR7_RING gUar7Ring;                      /* live (written only by the timer), copied under gQcLock */
static UAR7_RING gUar7Snap;                      /* only under gFlushLock */
static UAR7_REC gUar7Last;
static ULONG    gUar7Flushed = 0, gUar7N = 0, gUar7SkipN = 0, gUar7RecN = 0;

static VOID Uar7Tick(VOID)
{
    SE6_SNAP s;
    UAR7_REC r;
    KIRQL old;

    if (gUar7SnapS == 0 || gSe6On == 0 || (gTick % gUar7SnapS) != 0) return;
    RtlFillMemory(&r, sizeof(r), 0xFF);
    KeAcquireSpinLock(&gSe6Lock, &old);                      /* the SE6 clock will not change in the middle of a read */
    Se6Snap(&s);
    r.Why = (s.Why & 0xFFUL) | ((s.Skip & 0xFFUL) << 8);
    if (s.Why == 0 && s.Skip == 0 && gSe6.Se != NULL) {
        r.Status = Se6Rd(gSe6.Se, SE6_O_GSTATUS);
        r.Ios = Se6Rd(gSe6.Se, SE6_O_IOS);
        r.Rfr = Se6Rd(gSe6.Se, SE6_O_RFR);
        r.MCmd0 = Se6Rd(gSe6.Se, SE6_O_MCMD0);
        r.MIrq = Se6Rd(gSe6.Se, SE6_O_MIRQ);
        r.SCmd0 = Se6Rd(gSe6.Se, SE6_O_SCMD0);
        r.SIrq = Se6Rd(gSe6.Se, SE6_O_SIRQ);
        r.TxFifo = Se6Rd(gSe6.Se, SE6_O_TXFS);
        r.RxFifo = Se6Rd(gSe6.Se, SE6_O_RXFS);
    }
    KeReleaseSpinLock(&gSe6Lock, old);
    gUar7N++;
    if (r.Why != 0) gUar7SkipN++;
    r.Ms = PepNowMs();
    if (gUar7RecN != 0 && RtlCompareMemory(&r.Why, &gUar7Last.Why, sizeof(r) - 2 * sizeof(ULONG)) ==
                              sizeof(r) - 2 * sizeof(ULONG) && r.Ms - gUar7Last.Ms < 60000UL) {
        return;                                              /* no changes and < 60 s since the last write */
    }
    gUar7RecN++;
    r.Seq = gUar7RecN;
    gUar7Last = r;
    KeAcquireSpinLock(&gQcLock, &old);
    gUar7Ring.R[(r.Seq - 1UL) % UAR7_RING_N] = r;
    gUar7Ring.Seq = r.Seq;
    KeReleaseSpinLock(&gQcLock, old);
}

static BOOLEAN QcRingsDirty(VOID)
{
    return (BOOLEAN)(QcRingDirty(&gPcieRing) || gUar7RecN != gUar7Flushed);
}

static VOID RpReadLive(_In_ WDFKEY Key);                     /* 3.0.0.25: elishpep_rpmh.h */
static VOID RpShutdown(VOID);

/* ---------------- parameters ---------------- */

/* Shared read (DriverEntry and timer). Absent value => default. */
static VOID QcReadLive(_In_ WDFKEY Key)
{
    DECLARE_CONST_UNICODE_STRING(nWlan, L"WlanEnMode");
    DECLARE_CONST_UNICODE_STRING(nKill, L"WlanEn_AutoKill");
    DECLARE_CONST_UNICODE_STRING(nQc, L"Pep_QcIfaces");
    DECLARE_CONST_UNICODE_STRING(nProd, L"ProdProfile");
    DECLARE_CONST_UNICODE_STRING(nProdMin, L"ProdFlushMin");
    DECLARE_CONST_UNICODE_STRING(nUar7, L"Uar7SnapS");
    DECLARE_CONST_UNICODE_STRING(nPcie, L"Pcie4a0S");
    DECLARE_CONST_UNICODE_STRING(nWait, L"Se6WaitDurableMs");
    ULONG v, raw, eff, prevEff, prod, prodMin;

    v = 0;
    gWlanEnModeRaw = NT_SUCCESS(WdfRegistryQueryULong(Key, &nWlan, &v)) ? v : 0UL;
    v = 0;
    gWlanKillPar = NT_SUCCESS(WdfRegistryQueryULong(Key, &nKill, &v)) ? v : 0UL;

    v = 0;
    raw = NT_SUCCESS(WdfRegistryQueryULong(Key, &nQc, &v)) ? v : 0UL;
    eff = (raw == 1 || raw == 2) ? 1UL : 0UL;                /* .22: 2 => 1 (QC_L2_ALLOWED 0) */
    prevEff = (ULONG)InterlockedExchange(&gQcLevel, (LONG)eff);
    if (raw != gQcLevelRaw || eff != prevEff) {
        PcieRing(QC_EV_LEVEL, raw, eff, prevEff);
        gQcDiFail = 0;                                       /* new attempt after a change */
    }
    if (raw == 2 && gQcLevelRaw != 2) {
        gQcL2Logged++;
        PcieRing(QC_EV_L2OFF, 2, 0, 0);                      /* «level 2 disabled in .22» */
    }
    gQcLevelRaw = raw;

    v = 0;
    prod = (NT_SUCCESS(WdfRegistryQueryULong(Key, &nProd, &v)) && v == 1) ? 1UL : 0UL;
    v = 0;
    prodMin = (NT_SUCCESS(WdfRegistryQueryULong(Key, &nProdMin, &v)) && v >= 1 && v <= 60) ? v : 10UL;
    if (prod != (ULONG)gProd || prodMin != gProdFlushMin) {
        PcieRing(QC_EV_PROD, prod, prodMin, (ULONG)gProd);
        InterlockedExchange(&gFlushNow, 1);                  /* record the profile change at once */
    }
    gProdFlushMin = prodMin;
    InterlockedExchange(&gProd, (LONG)prod);

    v = 0;
    v = NT_SUCCESS(WdfRegistryQueryULong(Key, &nUar7, &v)) ? v : 0UL;
    v = (v > 60) ? 60UL : v;
    if (v != gUar7SnapS) PcieRing(QC_EV_UAR7, v, (ULONG)gSe6On, 0);
    gUar7SnapS = v;
    v = 0;
    v = NT_SUCCESS(WdfRegistryQueryULong(Key, &nPcie, &v)) ? v : 0UL;
    gPcieS = (v > 60) ? 60UL : v;
    v = 0;
    v = NT_SUCCESS(WdfRegistryQueryULong(Key, &nWait, &v)) ? v : 0UL;
#if SE6_WAIT_ALLOWED
    gSe6WaitMs = (v > 60000) ? 60000UL : v;                  /* elishpep_se6.h; DriverEntry reads Se6ReadParameters */
#else
    gSe6WaitMs = 0;                                          /* r2: wait disabled at compile time */
#endif
}

/* PepReadParameters (DriverEntry). */
static VOID QcReadParameters(_In_ WDFKEY Key)
{
    DECLARE_CONST_UNICODE_STRING(nPend, L"WlanEn_Pend");
    ULONG v = 0;

    if (NT_SUCCESS(WdfRegistryQueryULong(Key, &nPend, &v))) gWlanPendPrev = v;
    QcReadLive(Key);
}

/* DriverEntry after Se6Entry. WLAN_EN auto-kill: the previous boot applied WLAN_EN and did not survive 30 s. */
static VOID QcEntry(VOID)
{
    ULONG z = 0, one = 1;

    KeInitializeSpinLock(&gQcLock);
    if (gWlanPendPrev == 0) return;
    gWlanAutoKillNow = 1;
    gWlanKillSt = PepParamPutEx(L"WlanEnMode", REG_DWORD, &z, sizeof(z), TRUE);
    (VOID)PepParamPutEx(L"WlanEn_AutoKill", REG_DWORD, &one, sizeof(one), TRUE);
    (VOID)PepParamPutEx(L"WlanEn_Pend", REG_DWORD, &z, sizeof(z), TRUE);
    gWlanEnModeRaw = 0;
    gWlanKillPar = 1;
    PcieRing(QC_EV_WLEN, WLEN_KILL, gWlanPendPrev, (ULONG)gWlanKillSt);
    InterlockedExchange(&gFlushNow, 1);
}

/* IRP_MJ_SHUTDOWN (PepEvtShutdown, PASSIVE): clean shutdown within 30 s of WLAN_EN is not a reason for auto-kill. */
static VOID QcShutdown(VOID)
{
    ULONG z = 0;
    if (gWlanApplied != 0 && !gWlanPendClr) {
        gWlanPendClrSt = PepParamPut(L"WlanEn_Pend", REG_DWORD, &z, sizeof(z));
        if (NT_SUCCESS(gWlanPendClrSt)) gWlanPendClr = TRUE;
    }
    RpShutdown();                                            /* 3.0.0.25: Rpmh_Pend=0 on clean shutdown */
}

/* Timer (PASSIVE). */
static VOID WlanEnTick(VOID)
{
    ULONG z = 0, one = 1, ctl0, io0, ctl1, io1, code;
    KIRQL old;
    BOOLEAN fb;
    NTSTATUS st;

    if (gWlanApplied != 0 && !gWlanPendClr && PepNowMs() - gWlanMs >= 30000UL) {
        gWlanPendClrSt = PepParamPut(L"WlanEn_Pend", REG_DWORD, &z, sizeof(z));
        if (NT_SUCCESS(gWlanPendClrSt)) gWlanPendClr = TRUE;
    }
    if (gWlanEnModeRaw != 1) {
        if (gWlanApplied != 0) {
            gWlanWhy = 3;
            if (!gWlanLowLogged) {                           /* 1 -> 0: do NOT lower, event only (once per transition) */
                gWlanLowLogged = TRUE;
                PcieRing(QC_EV_WLEN, WLEN_IGN_LOW, gWlanEnModeRaw, 0);
                InterlockedExchange(&gFlushNow, 1);
            }
        } else {
            gWlanWhy = 1;
        }
        return;
    }
    gWlanLowLogged = FALSE;
    if (gWlanApplied != 0) {
        gWlanWhy = 0;
        return;                                              /* once per boot */
    }
    if (gWlanKillPar != 0 || gWlanAutoKillNow != 0) {        /* r2 (review): and this boot's auto-kill too */
        gWlanWhy = 2;
        return;
    }
    if (gWlanPin == NULL) {
        gWlanPin = PepMap(QC_PA_TLMM_N + 0x1000ULL * QC_WLEN_GPIO, TRUE, &fb);
        if (gWlanPin == NULL) {
            gWlanWhy = 5;
            return;
        }
    }
    st = PepParamPut(L"WlanEn_Pend", REG_DWORD, &one, sizeof(one));   /* with ZwFlushKey; before smss -- error, retry */
    gWlanPendSt = st;
    if (!NT_SUCCESS(st)) {
        gWlanPendFailN++;
        gWlanWhy = 6;
        return;
    }
    KeAcquireSpinLock(&gSe6Lock, &old);                      /* the same lock as SE6 writes to TLMM/GCC */
    ctl0 = Se6Rd(gWlanPin, 0x0);
    io0 = Se6Rd(gWlanPin, 0x4);
    if ((ctl0 & 0x3FFUL) == QC_WLEN_CFG && (io0 & QC_TLMM_OUT) != 0) {
        code = WLEN_ALREADY;
    } else {
        Se6Wr(gWlanPin, 0x4, QC_TLMM_OUT);                   /* OUT=1 first ... */
        Se6Wr(gWlanPin, 0x0, QC_WLEN_CFG);                   /* ... then OE: no low pulse */
        code = WLEN_WROTE;
    }
    ctl1 = Se6Rd(gWlanPin, 0x0);
    io1 = Se6Rd(gWlanPin, 0x4);
    KeReleaseSpinLock(&gSe6Lock, old);
    if ((ctl1 & 0x3FFUL) != QC_WLEN_CFG || (io1 & QC_TLMM_OUT) == 0) code |= WLEN_BADRB;
    gWlanCtl0 = ctl0;
    gWlanIo0 = io0;
    gWlanCtl1 = ctl1;
    gWlanIo1 = io1;
    gWlanCode = code;
    gWlanMs = PepNowMs();
    gWlanApplied = 1;
    gWlanWhy = 0;
    PcieRing(QC_EV_WLEN, code, (ctl0 & 0xFFFFUL) | (io0 << 16), (ctl1 & 0xFFFFUL) | (io1 << 16));
    InterlockedExchange(&gFlushNow, 1);
}

/* PepEvtTimer, after Se6Tick (PASSIVE). */
static VOID QcTick(_In_ WDFDEVICE Dev)
{
    WDFKEY key;

    if ((gTick % QC_POLL_TICKS) == 0) {
        gParPollSt = WdfDriverOpenParametersRegistryKey(WdfGetDriver(), KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key);
        if (NT_SUCCESS(gParPollSt)) {
            QcReadLive(key);
            RpReadLive(key);                                 /* 3.0.0.25 */
            WdfRegistryClose(key);
            gParPollN++;
        }
    }
    QcDiTick(Dev);
#if QC_L2_ALLOWED
    QcDiL2Tick(Dev);
#endif
    WlanEnTick();
    PcieTick();
    Uar7Tick();
}

/* PepFlushLocked (under gFlushLock, PASSIVE). */
static VOID QcFlush(_In_ WDFKEY Key)
{
    ULONG n[QC_FN_N], q[QC_FN_N], i;
    PCIE_SNAP live, s0;
    BOOLEAN have0;
    KIRQL old;

    PutU(Key, L"Qc_Level", (ULONG)gQcLevel);
    PutU(Key, L"Qc_LevelRaw", gQcLevelRaw);
    PutU(Key, L"Qc_L2Logged", gQcL2Logged);
    PutU(Key, L"Qc_DiReg", (ULONG)gQcDiReg);
    PutU(Key, L"Qc_DiRegSt", (ULONG)gQcDiRegSt);
    PutU(Key, L"Qc_DiSetSt", (ULONG)gQcDiSetSt);
    PutU(Key, L"Qc_DiOn", (ULONG)gQcDiOn);
    PutU(Key, L"Qc_DiN", gQcDiN);
    PutU(Key, L"Qc_DiFail", gQcDiFail);
    PutU(Key, L"Qc_QiN", (ULONG)gQcQiN);
    PutU(Key, L"Qc_QiOk", (ULONG)gQcQiOk);
    PutU(Key, L"Qc_QiRej", (ULONG)gQcQiRej);
    PutU(Key, L"Qc_QiOther", (ULONG)gQcQiOther);
    PutU(Key, L"Qc_QiOtherLast", (ULONG)gQcQiOtherLast);
    PutU(Key, L"Qc_RefN", (ULONG)gQcRefN);
    PutU(Key, L"Qc_DerefN", (ULONG)gQcDerefN);
    for (i = 0; i < QC_FN_N; i++) {
        n[i] = (ULONG)gQcCallN[i];
        q[i] = (ULONG)gQcCallIrql[i];
    }
    PutB(Key, L"Qc_CallN", n, sizeof(n));
    PutB(Key, L"Qc_CallIrql", q, sizeof(q));

    PutU(Key, L"WlanEn_Mode", gWlanEnModeRaw);
    PutU(Key, L"WlanEn_Applied", gWlanApplied);
    PutU(Key, L"WlanEn_Why", gWlanWhy);
    PutU(Key, L"WlanEn_Code", gWlanCode);
    PutU(Key, L"WlanEn_Ctl0", gWlanCtl0);
    PutU(Key, L"WlanEn_Io0", gWlanIo0);
    PutU(Key, L"WlanEn_Ctl1", gWlanCtl1);
    PutU(Key, L"WlanEn_Io1", gWlanIo1);
    PutU(Key, L"WlanEn_Ms", gWlanMs);
    PutU(Key, L"WlanEn_PendSt", (ULONG)gWlanPendSt);
    PutU(Key, L"WlanEn_PendFailN", gWlanPendFailN);
    PutU(Key, L"WlanEn_PendClrSt", (ULONG)gWlanPendClrSt);
    PutU(Key, L"WlanEn_PendPrev", gWlanPendPrev);
    PutU(Key, L"WlanEn_AutoKill", gWlanKillPar);
    PutU(Key, L"WlanEn_AutoKillNow", gWlanAutoKillNow);
    PutU(Key, L"WlanEn_KillSt", (ULONG)gWlanKillSt);

    PutU(Key, L"Prod_Profile", (ULONG)gProd);
    PutU(Key, L"Prod_FlushMin", gProdFlushMin);
    PutU(Key, L"Prod_FlushN", gProdFlushN);
    PutU(Key, L"Par_PollN", gParPollN);
    PutU(Key, L"Par_PollSt", (ULONG)gParPollSt);

    PutU(Key, L"Pcie_S", gPcieS);
    PutU(Key, L"Pcie_N", gPcieN);
    PutU(Key, L"Pcie_ChgN", gPcieChgN);
    PutU(Key, L"Pcie_ChgDrop", gPcieChgDrop);
    PutU(Key, L"Pcie_MapMask", gPcieMapMask);
    KeAcquireSpinLock(&gQcLock, &old);
    live = gPcieLive;
    s0 = gPcieSnap0;
    have0 = gPcieHave0;
    KeReleaseSpinLock(&gQcLock, old);
    if (have0) {
        PutB(Key, L"Pcie_Live", &live, sizeof(live));
        PutB(Key, L"Pcie_Snap0", &s0, sizeof(s0));
    }
    QcRingSnapshot(&gPcieRing, &gPcieRingSnap, PCIE_RING_MAGIC);
    PutU(Key, L"Pcie_RingSeq", gPcieRingSnap.Seq);
    PutB(Key, L"Pcie_Ring", &gPcieRingSnap, sizeof(gPcieRingSnap));

    PutU(Key, L"Uar7_S", gUar7SnapS);
    PutU(Key, L"Uar7_N", gUar7N);
    PutU(Key, L"Uar7_SkipN", gUar7SkipN);
    PutU(Key, L"Uar7_RecN", gUar7RecN);
    if (gUar7RecN != 0) {
        KeAcquireSpinLock(&gQcLock, &old);
        gUar7Snap = gUar7Ring;
        KeReleaseSpinLock(&gQcLock, old);
        gUar7Snap.Magic = UAR7_RING_MAGIC;
        gUar7Snap.Layout = PEP_BUILD;
        gUar7Snap.Rsv = 0;
        PutB(Key, L"Uar7_Ring", &gUar7Snap, sizeof(gUar7Snap));
        gUar7Flushed = gUar7Snap.Seq;
    }
}
