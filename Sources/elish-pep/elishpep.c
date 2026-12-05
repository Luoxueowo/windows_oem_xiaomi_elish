// SPDX-License-Identifier: MIT
// Shared-looking lines: WDK/KMDF API boilerplate (WDF types and *_INIT macros, PEP_DPM_* / IOCTL_HID_* case labels from
// pepfx.h / hidport.h) and register names from public Linux headers are kept as-is; all logic is original.
/*
 * elishpep.c v3 - Power Engine Plugin (PEP) for pipa (Xiaomi Pad 5 Pro (elish), SM8250), Windows 11 ARM64 (26100).
 *
 * v2 (remains as bit 0x1): KMDF FDO on ACPI\ELIS0002 (\_SB.PEP0) + PoFxRegisterPluginEx (PEP_INFORMATION v3);
 *   DPM accepts only a whitelist (\_SB.UCP0 / QCOM257D) and "executes" everything without touching hardware - this fixes Code 10 on UCP0
 *   (qcusbctcpm8250 requires a PEP for PoFxRegisterComponentPerfStates). v2 details: see README.md.
 *
 * v3 adds W66 stages (CPU via EPSS), each a separate PepMode bit (read ONLY in DriverEntry):
 *   0x00  inert stub: no PoFx, no MMIO (as v1);
 *   0x01  V2: PEP with DPM, UCP0 whitelist;
 *   0x02  R1: READ-ONLY EPSS +0x0/+0x20/+0x320/+0xb0 of the three domains (0x18591000/0x18592000/0x18593000);
 *   0x04  R2: READ-ONLY EPSS LUT +0x100 / VLUT +0x200 and TSENS 0x0C263000/0x0C265000 +0xA0+4n;
 *   0x08  E1: PPM callback, accept \_SB.SYSM.CLUS.CPU0..7, but WITHOUT P-states and without idle states
 *             (QUERY_CAPABILITIES: Perf=FALSE, IdleStateCount=0; LPI_SUPPORTED: OverrideLpiStates=FALSE => _LPI from DSDT);
 *   0x10  E2: P-states: write ONLY the LUT index to +0x320 (or +0x320+4i if +0xb0 bit0 = per-core).
 *             Works only together with R1+R2+E1 (otherwise the bit is ignored), and only if LUT/TSENS passed validation.
 *   Bits are independent: e.g. 0x3 = v2+R1, 0x7 = v2+R1+R2, 0xF = +E1, 0x1F = all.
 *
 * Never write +0xb0 (dcvs_ctrl), +0x308 (intr_clr), LMh, TSENS. A domain with enable(+0x0 bit0)=0 is not read further.
 * MMIO mapping: MmMapIoSpaceEx(NOCACHE) at PASSIVE, aligned 32-bit accesses only; READONLY for R stages.
 *
 * FAIL-SAFE (see PepFailSafe): the domain's "safe index" = +0x320 (and +0x320+4i in per-core), read in DriverEntry
 *   BEFORE any write of ours. Causes: TSENS unreadable / LUT failed validation / PoFx failure / unexpected
 *   critical notification / D0Exit / unload / unregister CPU / entering a system state. Then: flag gFailSafe (cause mask)
 *   => wait for those already inside a write to finish => write safe indexes to the domains we wrote to =>
 *   write NOTHING more until reboot (PERF_SET returns TRUE without writing).
 *
 * Thermal limiter (E2): 1 s passive timer reads TSENS0 sensors 1,5,7,10,15 (since 3.0.0.18 the decision uses 1..15, see below);
 *   PepThrMode=0: > PepTempSoft => ceiling SoftIdx = min(safe, MaxIdx-2), > PepTempHard => index 0.
 *   Temperature not updated for > 5 s => ceiling SoftIdx (both modes).
 *   TSENS: 3 consecutive invalid readings => fail-safe (E2 only; on R2 - log only).
 *
 * Diagnostics - Pep_* in HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\ELIS0002\<inst>\Device Parameters, every 2 s;
 *   ZwFlushKey every 30 s, on FailSafe and in D0Exit. Full value list: see README.md.
 *
 * 3.0.0.14: BOOT-START (StartType=0, Group=Base), so that PoFxRegisterPluginEx (now synchronous in DriverEntry)
 *   happens BEFORE processor initialization. Kill-switch Parameters\Enable (REG_DWORD 0 => DriverEntry returns SUCCESS at once, even
 *   without WdfDriverCreate). Full PPM perf chain per fxppm flow: 0x01 (DiscretePerformanceStateCount = LUT rows up to the ceiling),
 *   0x0B, 0x29, 0x2A (by dcvs_ctrl), 0x0C, 0x2B/0x0D, 0x21. Frequency barrier and cap unchanged (3.0.0.13).
 *
 * 3.0.0.15: = 3.0.0.14 + log ONLY. First calls of up to 4 distinct unhandled PPM IDs >= 0x2C (default branch:
 *   0x2D/0x2E/0x30/0x31/0x32/0x33/...) - ID, CPU, IRQL, UTC, Data != NULL, up to 64 bytes of *Data within the Data page
 *   (only IRQL <= DISPATCH, canonical address, MmIsAddressValid) - into a fixed static buffer; Pep_Unk<N>_* is written by the timer/D0Exit. Replies (FALSE) and behaviour as in 3.0.0.14.
 *
 * 3.0.0.16 (fxppm.sys reverse engineering): fxppm
 *   InitPepPerfStates first requires FeedbackCounterCount != 0 (otherwise E0xB and the PEP-perf bit is cleared => 0x0B is not sent).
 *   0x01: FeedbackCounterCount = perf ? 1 : 0. 0x09: one INSTANTANEOUS/FREQUENCY counter, NominalRate = the domain's Nominal MHz
 *   (= 0x0B Nominal = Frequency of the Nominal state in 0x29). 0x0A: MHz of the domain's last applied index from cache
 *   (Nominal before gE2On), no MMIO/locks. Mhz[0..AdvTop] of each domain must be strictly increasing (E0x18), otherwise P-states
 *   are not advertised (E2_ArmWhy=14, Pep_MhzBad). 0x2C/0x2F are now FALSE + snapshot (fxppm ignores their status).
 *
 * 3.0.0.17: 0x0A = REAL domain frequency from EPSS +0x20 (L after LMh, 7:0) via one aligned 32-bit
 *   read through the READONLY mapping of R1 (published once in PepHwInit, never unmapped), no locks/allocations/
 *   registry; L outside [15, maxL of LUT] / not yet mapped / power-transition fail-safe => cached Mhz[LastIdx] (gE2On),
 *   then Mhz[Safe] (safe index, Z1), then Nominal. Value clamped to Nominal. 0x0A bypasses the shared PepPpmNotify prologue:
 *   counters are per-CPU cache lines (Z2), timestamp/mask once per CPU. E2_ArmWhy=14 takes priority (Z3).
 *
 * 3.0.0.18: stepped thermal limiter with hysteresis (PepThrMode=1, default; 0 = old behaviour
 *   "drop to SoftIdx"): T > Soft => gold/prime -1/-2/-3 indexes per tick (Soft/Mid/High bands), silver 0/-1/-1, not below
 *   PepThrFloor; Soft-Hyst < T <= Soft - hold; T <= Soft-Hyst - +1 every PepThrUpS s after PepThrHoldS s;
 *   T > Hard - 0 for all until T <= Soft-Hyst, then Floor. Logic is a pure function in pepthr.h (same one in test/thrsim.c).
 *   Decision uses the maximum of TSENS0 1..15 (PepTsSet=1), fail-safe FS_TSENS as before, only on the five old sensors.
 *   Journal: Pep_ThrRing (64 events), Pep_ThrTBand, Pep_D*_ResS, CapMin/CapDn/CapUp, ThrRev. Boot summary Pep_Sum
 *   (every flush; D0Exit => Clean=1) and rotation at start (PepEvtDeviceAdd): Pep_SumPrev1..3, Pep_*Prev, Pep_BootSeq,
 *   Pep_TmaxEver. FS_D0EXIT no longer disables MMIO in 0x0A permanently: D0Entry clears this bit (0x0A only, gNoMmio;
 *   the gFailSafe latch stays until reboot, as before). Barrier, cap, LMh, 0x0A/0x09/0x0B, ETW unchanged.
 *
 * 3.0.0.19 (elishpep_se6.h): UART QUP0 SE6 service for \_SB.UAR7 (BT QCA6390, qcuart8180.sys), DISABLED
 *   by default (Parameters\Se6Enable=0: UAR7 not accepted, nothing written to GCC/TLMM/SE6, only a probe read in DriverEntry
 *   => Se6_* in Device Parameters). Se6Enable=1: GCC votes, SE6 RCG via PoFxPowerControl {3404daac-...}, qup6 pins.
 *   Auto-kill: Se6_Tries (+1 on every boot with Se6Enable=1, > 1 => Se6Enable=0, Se6_AutoKill=1; reset by w3.ps1).
 *   Diagnostics: IRP_MJ_SHUTDOWN control device writes Pep_ShutN and Pep_Sum.Clean=1 (in .18 only D0Exit wrote Clean, and it
 *   does not arrive on shutdown => Clean was always 0). Thermal limiter, counters, barrier, E2 = 3.0.0.18.
 *
 * 3.0.0.20 (elishpep_se6.h): SE6 - hwcg criterion "branch is clocked" (s_ahb HW_CTL + vote), GPLL0: own
 *   OR vote 0x152018 bit0 + PLL MODE check (0x100000, read-only) instead of requiring an APPS vote;
 *   SE6_SNAP 40 DWORDs (0..31 unchanged); Se6_PrepRate, LastRes, RateOkN, Gpll0Wr/Lost/Mode, VoteLive, CbcrLive, ProbeWhy, LiveWhy. The rest = 3.0.0.19.
 *
 * 3.0.0.21 (elishpep_se6.h): Se6NoGate (F>0 UAR7 log only, clock/vote/GPLL0 held + keep-alive in
 *   Se6Tick), UAR7 event ring Se6_Ring (16 + 64 x 24 B, flushed every second on new events; Se6RingZw=1 => ZwFlushKey),
 *   KbCallbackTriageDumpData (ring in minidump), BtEnLowMs. Defaults (INF: 0/0/100): behaviour = 3.0.0.20 + journal.
 *
 * 3.0.0.22 (elishpep_qc.h): wave 4a0 Wi-Fi. Everything new is DISABLED (INF: 0) and re-read ON THE FLY by a timer
 *   every 5 s (Services\elishpep\Parameters): WlanEnMode (GPIO20 0x3C3 + OUT=1, once per boot, auto-kill WlanEn_Pend),
 *   Pep_QcIfaces (device interface {55beca03} + QUERY_INTERFACE {a0e1dd36}/{99f8bbdb} with counting stubs; 2 =
 *   blocked), Pcie4a0S (GCC/TLMM PCIe0 snapshot only), Uar7SnapS (GENI SE6 ring under clock), ProdProfile (Device
 *   Parameters only on event or once per ProdFlushMin min). Ring Pcie_Ring (16 + 64 x 24 B). Behaviour with INF defaults
 *   = 3.0.0.21 + an IRP_MN_QUERY_INTERFACE handler that at level 0 just passes the IRP down.
 *
 * 3.0.0.26 (peptscap.h + elishpep_tscap.h): "TSENS cap" module 75/80 C behind the TsCapMode switch (default 0 =
 *   3.0.0.22 behaviour; 1 = log only; 2 = refused in this build, acts as 1: TSC_CAP_ALLOWED 0). No hardware writes of its own: one more ceiling in PepDomCap,
 *   the index is written by the existing E2; +0x320 readback, rollback, FS_TSCAP, auto-kill TsCap_Pend. Includes module 1 from .25 (RpmhMode); without A+2 from .24.
 *
 * 3.0.0.27 (pepepss.h + elishpep_epss.h): module 3 "EPSS direct" behind the EpssMode switch (default 0 = behaviour of
 *   3.0.0.26; 1 = log only without new MMIO; 2 = refused in this build, acts as 1: EPS_WR_ALLOWED 0). Mode 2 (separate build) -
 *   fixed LUT row in +0x320 only in a boot WITHOUT E2, TSENS ceilings 75/80 C, FS_EPSS, auto-kill Epss_Pend.
 *
 * The PEP cannot be unregistered => the driver is "pinned" (control device + ObReferenceObject + StaticStopRemove).
 * Build: KMDF 1.33, ARM64, MSBuild+WDK in CI. PPM structures/IDs checked against pepfx.h of WDK 10.0.26100 (NuGet 26100.6584).
 */
#include <ntifs.h>     /* ZwFlushBuffersFile (E1 file experiment); includes ntddk.h */
#include <wdf.h>

#pragma warning(push)
#pragma warning(disable:4068)   /* pepfx.h: "#pragma push" (unknown pragma) */
#pragma warning(disable:4201)   /* nameless struct/union */
#pragma warning(disable:4214)   /* bit field types other than int */
#include <pepfx.h>
#pragma warning(pop)
#include "pepthr.h"    /* 3.0.0.18: pure limiter step logic (no kernel dependencies) */
#include "peptscap.h"  /* 3.0.0.26: pure logic of the "TSENS cap" module */
#include "pepepss.h"   /* 3.0.0.27: pure logic of the "EPSS direct" module */

#define PEP_VER           3UL
#define PEP_BUILD         0x0003001BUL   /* = DriverVer 3.0.0.27 (.23 -- DRIPS S0, .24 -- A+2, .25 -- rpmh, .26 -- TSENS, merged) */
#define PEP_POOL_TAG      'pepE'
#define PEP_MAX_DEV       16         /* UCP0 + 8 CPU + spare */
#define PEP_MAX_SETS      4
#define PEP_ID_CCH        60
#define PEP_STR_CCH       (PEP_ID_CCH + 2)
#define PEP_SEEN          6
#define PEP_WATCH         4
#define PEP_EXTRA_MAX     8
#define PEP_EXTRA_RAW_CCH 512
#define PEP_TICK_MS       1000       /* thermal timer */
#define PEP_FLUSH_TICKS   2          /* registry every 2 s */
#define PEP_ZWFLUSH_TICKS 30         /* ZwFlushKey every 30 s */
#define PEP_NOT_TRIED     ((NTSTATUS)0xFFFFFFFFL)
#define PEP_NCNT          0x40

#define PEP_DEF_SETS      1UL
#define PEP_DEF_STATES    2UL
#define PEP_DPM_LOW_POWER_EPOCH_LEGACY 0x18

/* ------------------------------------------------------------------ PepMode */

#define PM_V2       0x01UL
#define PM_R1       0x02UL
#define PM_R2       0x04UL
#define PM_E1       0x08UL
#define PM_E2       0x10UL
#define PM_KNOWN    0x1FUL
#define PM_E2_NEED  (PM_R1 | PM_R2 | PM_E1)

/* FailSafe causes (Pep_FailSafe is a mask) */
#define FS_TSENS    0x0001UL     /* TSENS: valid=0 after retries / value outside -40..150 C / not mapped */
#define FS_LUT      0x0002UL     /* LUT failed validation (enable, rows, L) or safe index outside LUT */
#define FS_POFX     0x0004UL     /* PoFx call failed (PoFxRegisterPluginEx) */
#define FS_NOTIFY   0x0008UL     /* unknown critical PPM notification (ID >= 0x40), PERF_SET with foreign handle/NULL */
#define FS_D0EXIT   0x0010UL     /* our node is leaving D0 (shutdown, D3) */
#define FS_UNLOAD   0x0020UL     /* EvtDriverUnload (must not happen - driver is pinned) */
#define FS_UNREG    0x0040UL     /* UNREGISTER_DEVICE for a CPU */
#define FS_SYSSTATE 0x0080UL     /* PEP_NOTIFY_PPM_ENTER_SYSTEM_STATE (sleep/hibernate/shutdown) */
#define FS_MAP      0x0100UL     /* MmMapIoSpaceEx (RW for E2) failed */
#define FS_IDLE     0x0200UL     /* kernel sends us IDLE_EXECUTE/IDLE_PRE_EXECUTE - idle is not ours */
#define FS_TSCAP    0x0400UL     /* 3.0.0.26: +0x320 readback mismatched 3 ticks in a row while the TSENS cap was active */
#define FS_EPSS     0x0800UL     /* 3.0.0.27: emergency stop of the "EPSS direct" module (hot / readback / TSENS) */
#define FS_SPIN     0x8000UL     /* (log only) did not wait for writes on other cores to finish */

/* ------------------------------------------------------------------ hardware: EPSS and TSENS (live DT) */

#define EPSS_DOMAINS   3
#define EPSS_MAP_SIZE  0x1000
#define EPSS_ENABLE    0x000
#define EPSS_STATE     0x020     /* bits 7:0 = L after LMh */
#define EPSS_DCVS      0x0B0     /* bit0 = per-core perf_state (NOT written) */
#define EPSS_LUT       0x100     /* +4*i: src 31:30, cores 18:16, L 7:0 */
#define EPSS_VLUT      0x200     /* +4*i: V 11:0 mV */
#define EPSS_PERF      0x320     /* LUT index (+4*i for per-core) */
#define EPSS_ROWS_MAX  40
#define EPSS_XO_KHZ    19200UL
#define EPSS_SRC0_KHZ  300000UL  /* src=0: GPLL0/2 */
#define EPSS_SRC0_L    15UL      /* "effective" L for the src=0 row (300 MHz / 19.2) */
#define EPSS_L_MIN     15UL
#define EPSS_L_MAX     170UL
#define PEP_NO_CAP     0xFFL

static const ULONG64 gEpssPhys[EPSS_DOMAINS]  = { 0x18591000ULL, 0x18592000ULL, 0x18593000ULL };
static const ULONG   gDomFirst[EPSS_DOMAINS]  = { 0, 4, 7 };     /* silver cpu0-3, gold cpu4-6, prime cpu7 */
static const ULONG   gDomCpus[EPSS_DOMAINS]   = { 4, 3, 1 };
static const ULONG   gDomRowsExp[EPSS_DOMAINS] = { 17, 18, 21 }; /* as in Linux (qcom-cpufreq-hw, sysfs) */
static const UCHAR   gMaxIdxDef[EPSS_DOMAINS] = { 16, 11, 10 };  /* 1804.8 / 1862.4 / 1977.6 MHz */

/* 3.0.0.7: expected LUT (effective L; silver row 0 is src=0, 300 MHz) from Linux qcom-cpufreq-hw/sysfs on this tablet.
 * P-state capabilities are advertised to the kernel at START from this table (the real LUT is read only via PepDelayS);
 * E2 starts only if the LUT read matches EXACTLY (Pep_Dn_LutMatch), otherwise fail-safe FS_LUT with no writes. */
#define PEP_EXPL0_LIST 15, 21, 27, 32, 36, 41, 46, 51, 56, 61, 65, 70, 74, 79, 84, 89, 94
#define PEP_EXPL1_LIST 37, 43, 49, 55, 61, 67, 72, 77, 82, 87, 92, 97, 102, 107, 112, 117, 122, 126
#define PEP_EXPL2_LIST 44, 50, 56, 62, 68, 73, 79, 85, 91, 97, 103, 108, 113, 118, 123, 128, 133, 138, 143, 148, 166
static const UCHAR gExpL0[17] = { PEP_EXPL0_LIST };
static const UCHAR gExpL1[18] = { PEP_EXPL1_LIST };
static const UCHAR gExpL2[21] = { PEP_EXPL2_LIST };
static const UCHAR *const gExpL[EPSS_DOMAINS] = { gExpL0, gExpL1, gExpL2 };

/* 3.0.0.16: fxppm checks that Performance of the 0x29 states is STRICTLY decreasing (E0x18), i.e. Mhz[0..AdvTop] must be strictly
 * increasing. Statically - for the whole expected table (any ceiling AdvTop <= Rows-1 then also increases strictly) with the same
 * formula as PepExpInit: Mhz = L * 19200 / 1000 (integer), silver row 0 (src=0) = 300 MHz. Runtime guard -
 * PepMhzMonoOk (DriverEntry, over the actual Mhz[] and gAdvTop; failure => P-states are not advertised). */
#define PEP_MHZ_L(l)   ((((ULONG)(l)) * EPSS_XO_KHZ) / 1000UL)
#define PEP_UP(a, b)   (PEP_MHZ_L(a) < PEP_MHZ_L(b))
#define PEP_APPLY(m, args) m args
#define PEP_MONO17(a0, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12, a13, a14, a15, a16) \
    (PEP_UP(a0, a1) && PEP_UP(a1, a2) && PEP_UP(a2, a3) && PEP_UP(a3, a4) && PEP_UP(a4, a5) && PEP_UP(a5, a6) && \
     PEP_UP(a6, a7) && PEP_UP(a7, a8) && PEP_UP(a8, a9) && PEP_UP(a9, a10) && PEP_UP(a10, a11) && PEP_UP(a11, a12) && \
     PEP_UP(a12, a13) && PEP_UP(a13, a14) && PEP_UP(a14, a15) && PEP_UP(a15, a16))
#define PEP_MONO18(a0, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12, a13, a14, a15, a16, a17) \
    (PEP_MONO17(a0, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12, a13, a14, a15, a16) && PEP_UP(a16, a17))
#define PEP_MONO21(a0, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12, a13, a14, a15, a16, a17, a18, a19, a20) \
    (PEP_MONO18(a0, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12, a13, a14, a15, a16, a17) && \
     PEP_UP(a17, a18) && PEP_UP(a18, a19) && PEP_UP(a19, a20))
#define PEP_ARG1_17(a0, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12, a13, a14, a15, a16) (a1)
C_ASSERT(sizeof(gExpL0) == 17 && sizeof(gExpL1) == 18 && sizeof(gExpL2) == 21);
C_ASSERT(PEP_APPLY(PEP_MONO17, (PEP_EXPL0_LIST)));
C_ASSERT(PEP_APPLY(PEP_MONO18, (PEP_EXPL1_LIST)));
C_ASSERT(PEP_APPLY(PEP_MONO21, (PEP_EXPL2_LIST)));
C_ASSERT(EPSS_SRC0_KHZ / 1000UL < PEP_MHZ_L(PEP_APPLY(PEP_ARG1_17, (PEP_EXPL0_LIST))));   /* 300 < Mhz of silver row 1 */
C_ASSERT(EPSS_SRC0_KHZ / 1000UL != 0);
/* Structure layout read by fxppm (disassembly: 0x09 - Count@+0, counters of 8 bytes from +4; 0x0A - buffer of 0x18 bytes,
 * CounterIndex@+0, InstantaneousValue@+8; bits: Affinitized 0, Type 1-2, Counter 3-6, DiscountIdle 7, Reserved 8-31). */
C_ASSERT(sizeof(PEP_PROCESSOR_FEEDBACK_COUNTER) == 8);
C_ASSERT(FIELD_OFFSET(PEP_PROCESSOR_FEEDBACK_COUNTER, NominalRate) == 4);
C_ASSERT(FIELD_OFFSET(PEP_PPM_QUERY_FEEDBACK_COUNTERS, Counters) == 4);
C_ASSERT(FIELD_OFFSET(PEP_PPM_FEEDBACK_READ, CounterIndex) == 0);
C_ASSERT(FIELD_OFFSET(PEP_PPM_FEEDBACK_READ, InstantaneousValue) == 8);
C_ASSERT(sizeof(PEP_PPM_FEEDBACK_READ) == 0x18);
C_ASSERT(PROCESSOR_FEEDBACK_TYPE_INSTANTANEOUS == 0 && PROCESSOR_FEEDBACK_COUNTER_FREQUENCY == 0);

#define TSENS_COUNT     2
#define TSENS_SENSORS   16
#define TSENS_STATUS    0x0A0    /* +4*n: 11:0 = signed C*10, bit21 = valid */
#define TSENS_VALID     (1UL << 21)
#define TSENS_TRIES     20
#define TSENS_T_MIN     (-400L)
#define TSENS_T_MAX     1500L
#define TSENS_BAD_RUN   3        /* E2: fail-safe only after 3 consecutive invalid readings */
#define PEP_RESTORE_RETRY 30     /* after fail-safe the timer rewrites the safe indexes 30 more times (1/s) */
#define PEP_STALE_100NS (5LL * 10 * 1000 * 1000)   /* 5 s */

static const ULONG64 gTsPhys[TSENS_COUNT] = { 0x0C263000ULL, 0x0C265000ULL };
static const UCHAR   gTsSel[] = { 1, 5, 7, 10, 15 };   /* tsens0: cpu0, cluster0, cpu4-top, cpu7-top, gpu-top */

typedef struct _PEP_DOM {
    PUCHAR        Ro;                       /* read mapping (READONLY if it succeeded) */
    PUCHAR        Rw;                       /* write mapping - E2 only */
    ULONG         En, Dcvs, State, Perf;    /* R1: last values read */
    BOOLEAN       Enabled, PerCore, LutOk;
    ULONG         Safe[4];                  /* safe index (before our write), [0] = +0x320 */
    ULONG         Lut[EPSS_ROWS_MAX], Vlut[EPSS_ROWS_MAX];
    ULONG         Rows, LutErr;
    ULONG         Mhz[EPSS_ROWS_MAX];
    UCHAR         L[EPSS_ROWS_MAX];         /* effective L of the row */
    UCHAR         Src[EPSS_ROWS_MAX];
    /* LUT as read (R2); L/Src/Mhz/Rows above are the EXPECTED table (unchanged after DriverEntry, read by PPM callbacks) */
    UCHAR         RL[EPSS_ROWS_MAX], RSrc[EPSS_ROWS_MAX];
    ULONG         RowsRead;
    BOOLEAN       LutMatch;
    ULONG         MaxIdx;                   /* ceiling from PepMaxIdx, <= Rows-1 */
    ULONG         SoftIdx;                  /* soft ceiling = min(Safe[0], MaxIdx-2), not below 0 */
    volatile LONG Cap;                      /* thermal ceiling (PEP_NO_CAP = none) */
    volatile LONG LastIdx;                  /* last written index, -1 = never written */
    volatile LONG LmhReq, LmhL;             /* last pair (+0x320, +0x20 L) */
} PEP_DOM;

static PEP_DOM gDom[EPSS_DOMAINS];
static PUCHAR  gTs[TSENS_COUNT];
static ULONG   gTsRaw[TSENS_COUNT][TSENS_SENSORS];
static ULONG   gMapMask = 0, gMapRoFallback = 0;      /* bits 0..2 = domains, 4..5 = TSENS, 8..10 = domain RW */

/* ------------------------------------------------------------------ whitelist (v2) */

typedef struct _PEP_ALLOW {
    PCWSTR  Text;
    USHORT  Cch;
    BOOLEAN Substring;
} PEP_ALLOW;

#define PEP_ALLOW_ENTRY(s, sub) { s, (USHORT)(sizeof(s) / sizeof(WCHAR) - 1), sub }

static const PEP_ALLOW gAllow[] = {
    PEP_ALLOW_ENTRY(L"\\_SB.UCP0", FALSE),
    PEP_ALLOW_ENTRY(L"QCOM257D",   TRUE),
};

static const PEP_ALLOW gWatch[] = {
    PEP_ALLOW_ENTRY(L"UCP",  TRUE),
    PEP_ALLOW_ENTRY(L"257D", TRUE),
};

static const WCHAR gCpuPrefix[] = L"\\_SB.SYSM.CLUS.CPU";   /* + one digit 0..7 (DSDT v22) */
#define PEP_CPU_PREFIX_CCH (ARRAYSIZE(gCpuPrefix) - 1)
#define PEP_CPUS 8

static WCHAR     gExtraRaw[PEP_EXTRA_RAW_CCH];
static PEP_ALLOW gExtra[PEP_EXTRA_MAX];
static ULONG     gExtraCount = 0;

/* ------------------------------------------------------------------ state */

typedef struct _PEP_DEV {
    volatile LONG InUse;
    POHANDLE      KernelHandle;
    BOOLEAN       IsCpu;
    UCHAR         Kind;                     /* 3.0.0.19: 0 - as before (UCP0/CPU), PEP_KIND_UART_SE6 - \_SB.UAR7 */
    ULONG         Cpu;
    ULONG         ComponentCount;
    ULONG         PerfSetCount;
    ULONG         PerfStateCount[PEP_MAX_SETS];
    ULONG         PerfCur[PEP_MAX_SETS];
} PEP_DEV;

static PEP_DEV                gDev[PEP_MAX_DEV];
static PEP_KERNEL_INFORMATION gKernelInfo;
static KSPIN_LOCK             gLock;

static ULONG    gMode      = 1;                 /* raw mode: PepModeE2 > PepModeNext > PepMode (first present) */
static ULONG    gModeSrc   = 0;                 /* 0 = PepMode, 1 = PepModeNext, 2 = PepModeE2 (3.0.0.12) */
static ULONG    gModeNextRaw = 0xFFFFFFFFUL;    /* PepModeNext as read; 0xFFFFFFFF = absent */
static ULONG    gModeE2Raw   = 0xFFFFFFFFUL;    /* 3.0.0.12: PepModeE2 as read; 0xFFFFFFFF = absent */
static ULONG    gModePepRaw  = 0xFFFFFFFFUL;    /* PepMode as read (log only, when PepModeNext is present) */
static ULONG    gModeEff   = 1;                 /* effective mode (Pep_Mode) */
static ULONG    gE2Ignored = 0;                 /* E2 without R1+R2+E1 */
static ULONG    gDiscrete  = 0;                 /* PepDiscrete: log only since 3.0.0.14 (discrete states are always advertised) */
static ULONG    gTempSoft  = 850, gTempHard = 950;
static ULONG    gMaxIdxRaw = 0;                 /* 0xPPGGSS or 0xFFFFFFFF = defaults */
static UCHAR    gMaxIdxPar[EPSS_DOMAINS];        /* PepMaxIdx (defaults - gMaxIdxDef) */
static NTSTATUS gRegStatus = PEP_NOT_TRIED;
static NTSTATUS gPpmStatus = PEP_NOT_TRIED;
static NTSTATUS gPinStatus = PEP_NOT_TRIED;
static BOOLEAN  gPpmWanted = FALSE;             /* accept CPUs (registration with PPM in progress/succeeded) */
static volatile LONG gE2On = 0;                 /* P-states advertised and enabled */

static volatile LONG gFailSafe = 0;             /* cause mask; != 0 => no more writes */
static volatile LONG gFailMs = 0;
static volatile LONG gFailSrc = 0;                /* source of the FIRST FailSafe: 0x100|PPM ID, 0x200|DPM ID, 0 - not a callback */
static volatile LONG gInFlight = 0;             /* how many executors are currently inside a write */
static volatile LONG gWroteMask = 0;            /* which domains we wrote to */
static volatile LONG gFlushNow = 0;
static WDFWAITLOCK gFlushLock = NULL;           /* 3.0.0.19: serializes PepFlush (timer / D0Exit / shutdown) */

static volatile LONG gCpuWant[PEP_CPUS];        /* desired LUT index from each CPU */
static volatile LONG gCpuMask = 0, gCpuRej = 0, gCpuRegComp = 0, gCpuDup = 0;

static volatile LONG   gTlast = 0, gTmaxDC = (LONG)0x80000000, gThrState = 0;
static volatile LONG   gThrSoftCnt = 0, gThrHardCnt = 0, gTsBad = 0, gTsBadSensor = 0, gThermStale = 0;
static volatile LONG   gTsBadRun = 0;                   /* consecutive invalid TSENS readings */
static volatile LONG   gRestoreRetry = 0, gRestorePost = 0;
static volatile LONG64 gThermOkTime = 0;
static volatile LONG   gLmhDiffCnt = 0, gLmhMaxDiff = 0;

static volatile LONG gPpmCnt[PEP_NCNT];
static volatile LONG gPpmHigh = 0, gPpmLastId = 0, gPpmMaxIrql = 0, gPpmNoDev = 0;
static volatile LONG gPerfSetCnt = 0, gPerfSetIrql = 0, gPerfWrites = 0, gPerfLastDes = 0, gPerfLastMin = 0;
static volatile LONG gPerfLastMax = 0, gPerfLastIdx = 0, gPerfStateLast = 0, gCapsPerf = 0;

static volatile LONG gDirty = 1;
static volatile LONG gCnt[PEP_NCNT];
static volatile LONG gCntHigh = 0, gLastHighId = 0, gMaxIrql = 0, gNullData = 0;
static volatile LONG gPrepAcc = 0, gPrepRej = 0, gDevAcc = 0, gDevRej = 0, gNoSlot = 0, gBadHandle = 0;
static volatile LONG gRegComp = 0, gRegFlags = 0, gRegFStates = 0;
static volatile LONG gDState = 0, gDStateCpl = 0;
static volatile LONG gIdleLast = 0;
static volatile LONG gPerfReg = 0, gPerfRegDrv = 0, gPerfSets = 0, gPerfStates0 = 0, gPerfUnitType0 = 0;
static volatile LONG gPerfReq = 0, gPerfReqLast = 0, gPerfQry = 0;
static volatile LONG gPwrCtl = 0, gPwrCtlGuid = 0;

static WCHAR gLastAcc[PEP_STR_CCH + 1];
static WCHAR gLastRej[PEP_STR_CCH + 1];
static WCHAR gSeenPrep[PEP_SEEN][PEP_STR_CCH + 1];
static WCHAR gSeenReg[PEP_SEEN][PEP_STR_CCH + 1];
static WCHAR gWatchId[PEP_WATCH][PEP_STR_CCH + 1];
static ULONG gSeenPrepN = 0, gSeenRegN = 0, gWatchN = 0;
static ULONG gTick = 0;

/* 3.0.0.26: ceiling of the "TSENS cap" module (elishpep_tscap.h); PEP_NO_CAP - none (always so with TsCapMode 0/1). */
static volatile LONG gTsCapIdx[EPSS_DOMAINS] = { PEP_NO_CAP, PEP_NO_CAP, PEP_NO_CAP };

/* ------------------------------------------------------------------ 3.0.0.18: limiter, journal, summary */
C_ASSERT(PEPTHR_DOMS == EPSS_DOMAINS);
C_ASSERT(PEPTHR_NOCAP == (ULONG)PEP_NO_CAP);
C_ASSERT(EPSS_ROWS_MAX < PEPTHR_NOCAP);
static ULONG    gThrMode = 1, gThrModeRaw = 0xFFFFFFFFUL;  /* PepThrMode: 1 - stepped (default), 0 - as before 3.0.0.18 */
static ULONG    gTempHyst = 40;                            /* PepTempHyst, °C*10, 20..100 */
static ULONG    gTempMid = 880, gTempHigh = 920;           /* PepTempMid / PepTempHigh: boundaries of bands 2 and 3, Soft..Hard */
static ULONG    gThrHoldS = 5, gThrUpS = 3;                /* PepThrHoldS 1..60, PepThrUpS 1..30 */
static ULONG    gTsSet = 1;                                /* PepTsSet: 1 - decision from TSENS0 1..15, 0 - only 1,5,7,10,15 */
static UCHAR    gThrFloorPar[EPSS_DOMAINS] = { 10, 7, 6 }; /* PepThrFloor (REG_BINARY 3 bytes): 1248/1478/1516 MHz */
static ULONG    gThrFloorRaw = 0xFFFFFFFFUL;
static PEPTHR_ST gThr;                                     /* PepThermal only (timer, single thread) */
static ULONG    gThrStepTick = 0xFFFFFFFFUL;               /* tick of the last step (at most one step per tick) */
static ULONG    gThrAccTick = 0xFFFFFFFFUL;                /* tick of the last TBand accounting */
static BOOLEAN  gThrAbove = FALSE;                         /* T > Soft on the previous step (ThrSoftCnt = entries) */
static ULONG    gThrCapS = 0, gThrHardS = 0;               /* seconds under any ceiling / under Hard */
static ULONG    gThrTBand[PEPTHR_BANDS];                   /* seconds in T bands (PepThrBand) */
static ULONG    gCapMin[EPSS_DOMAINS], gCapDn[EPSS_DOMAINS], gCapUp[EPSS_DOMAINS];
static ULONG    gResS[EPSS_DOMAINS][EPSS_ROWS_MAX];        /* seconds at the real index (L from +0x20 => LUT row) */
static ULONG    gResMis[EPSS_DOMAINS];                     /* seconds when +0x20 bits 15:8 != index by L */
static volatile LONG gTsDom[EPSS_DOMAINS] = { (LONG)0x80000000, (LONG)0x80000000, (LONG)0x80000000 };
static volatile LONG gTsXBad = 0;                          /* invalid readings of ADDITIONAL sensors (skipped) */
static volatile LONG gTlastOld = 0;                        /* maximum of the old 5 sensors (for comparison with Tlast) */

/* TSENS0 sensor => domain for Pep_TsDom (0xFF - none): 1-4 cpu0-3, 5 cluster0 => silver; 6 cluster1, 7-9 cpu4-6-top,
 * 11-13 cpu4-6-bottom => gold; 10 cpu7-top, 14 cpu7-bottom => prime; 15 gpu-top - decision only. */
static const UCHAR gTsDomOf[TSENS_SENSORS] = { 0xFF, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 1, 1, 1, 2, 0xFF };
#define PEP_TS_EXT_FIRST 1UL
#define PEP_TS_EXT_LAST  15UL

typedef struct _PEP_RING_REC {           /* 12 bytes, little-endian */
    ULONG  UpS;                          /* s since OS start (KeQueryInterruptTime) */
    SHORT  T;                            /* C*10 (decision) */
    UCHAR  Cap[EPSS_DOMAINS];            /* ceilings AFTER the event (0xFF - no ceiling) */
    UCHAR  Reason;                       /* PEPTHR_R_* */
    USHORT Rsv;                          /* bits 7:0 - Pep_ThrState after the event */
} PEP_RING_REC;
C_ASSERT(sizeof(PEP_RING_REC) == 12);
#define PEP_RING_N 64
static PEP_RING_REC gRing[PEP_RING_N];
static ULONG    gRingPos = 0;                              /* total events; next record goes to [gRingPos % 64] */

#define PEP_SUM_VER 1UL
typedef struct _PEP_SUM {                /* REG_BINARY Pep_Sum / Pep_SumPrev1..3: 45 DWORD, little-endian */
    ULONG Ver, Size, Build, BootSeq, UpS, Clean;           /* 0..5 */
    LONG  TmaxDC, Tlast;                                   /* 6..7  C*10 (0x80000000 - never) */
    ULONG ThrSoftCnt, ThrHardCnt, ThrRev, ThrCapS, ThrHardS;   /* 8..12 */
    ULONG CapMin[EPSS_DOMAINS];                            /* 13..15 */
    ULONG LmhDiffCnt, LmhMaxDiff, FbThr, FailSafe, FailSrc, SysStateCnt;   /* 16..21 */
    ULONG TBand[PEPTHR_BANDS];                             /* 22..29 */
    ULONG ResTop[EPSS_DOMAINS];                            /* 30..32 seconds at MaxIdx (by L) */
    ULONG ThrMode, E2Was, TsXBad, TsBad;                   /* 33..36 */
    ULONG CapDn[EPSS_DOMAINS], CapUp[EPSS_DOMAINS];        /* 37..42 */
    ULONG FailMs, Rsv;                                     /* 43..44 */
} PEP_SUM;
C_ASSERT(sizeof(PEP_SUM) == 45 * sizeof(ULONG));
C_ASSERT(FIELD_OFFSET(PEP_SUM, TBand) == 22 * sizeof(ULONG) && FIELD_OFFSET(PEP_SUM, CapDn) == 37 * sizeof(ULONG));
static PEP_SUM  gRotSum[3];                                /* PepRotate only (DeviceAdd): Pep_Sum, Prev1, Prev2 */
static UCHAR    gRotRing[sizeof(gRing)];
static BOOLEAN  gRotated = FALSE;                          /* rotation - once per driver load */
static ULONG    gRotSt = 0;                                /* 0 none, 1 rotated, 2 same BootSeq, 3 no Pep_Sum,
                                                            * 4 key did not open, 5 summary of an old build (flat) */
static ULONG    gBootSeq = 0;
static volatile LONG gTmaxEver = (LONG)0x80000000;
static volatile LONG gClean = 0;                           /* 1 - the last power event was D0Exit */
static volatile LONG gD0EntryN = 0, gD0ExitN = 0;

/* ------------------------------------------------------------------ safeguard against a BSOD loop (3.0.0.5)
 * Services\elishpep\Parameters: Stage_Attempt / Stage_Done (stage masks = PepMode bits 0x2/0x4/0x8/0x10).
 * Before the first dangerous step of a stage - a bit in Stage_Attempt + ZwFlushKey (if the stage is not Done yet); after success -
 * a bit in Stage_Done + ZwFlushKey. At start a stage with Attempt=1, Done=0 (and E2, if such R1/R2/E1) is SKIPPED.
 * The driver never clears Attempt itself. E2 additionally per index: E2_TryIdx / E2_OkIdx (REG_BINARY 3 bytes).
 * All registry writes - only from PASSIVE (DriverEntry / timer), never from a PPM callback. */
#define PEP_STAGE_MASK   (PM_R1 | PM_R2 | PM_E1 | PM_E2)
#define PEP_CONFIRM_100NS (60LL * 10 * 1000 * 1000)   /* 60 s without FailSafe => Done */
#define PEP_CONFIRM_S     60UL                         /* E2_OkIdx: 60 s (ticks) on TryIdx */

static ULONG    gStageAttempt = 0, gStageDone = 0, gStagePend = 0;
static ULONG    gSkipMask = 0, gSkipReason = 0;       /* SkipReason: bits 0-7 Attempt without Done, 8-15 dependency, 16-23 Attempt write failed */
static volatile LONG gStageWrErr = 0;
static volatile LONG gStageWrLast = 0;
static UCHAR    gTryIdx[EPSS_DOMAINS], gOkIdx[EPSS_DOMAINS];
static BOOLEAN  gTryPresent = FALSE, gOkPresent = FALSE;
static ULONG    gE2Fallback = 0, gE2FbReason = 0;     /* FbReason: bits 0-2 attempt without confirmation, 8-10 TryIdx not written */
static ULONG    gTryPend = 0, gOkConfirmed = 0;
static ULONG    gTryRunS[EPSS_DOMAINS], gTryRealS[EPSS_DOMAINS], gTryLmhS[EPSS_DOMAINS];
static LONG64   gE1Time = 0, gE2Time = 0;
static LONG64   gDrvStart = 0;                        /* KeQueryInterruptTime in DriverEntry */
static ULONG    gDelayS = 60;                         /* PepDelayS: R1/R2/E2 no earlier than this many s (min 60) */
static BOOLEAN  gHwDone = FALSE;                      /* deferred R1/R2/E2 initialization done */
static volatile LONG gE2Adv = 0;                      /* PEP_ADV_*: whether P-states are advertised to the kernel (E2 planned this boot) */
/* 3.0.0.11 (K-2): gE2Adv states. Only ON = "advertised"; the rest mean "not advertised" to PPM callbacks. */
#define PEP_ADV_NO        0L   /* not advertising */
#define PEP_ADV_ON        1L   /* advertised */
#define PEP_ADV_WAIT      2L   /* 3.0.0.11/12 (not set since 3.0.0.13): waiting for durable Arm=2 from the timer; CAPS => FALSE */
#define PEP_ADV_LATE      3L   /* QUERY_CAPABILITIES arrived while WAIT (latch in the callback; unreachable since 3.0.0.13) */
#define PEP_ADV_OFF       4L   /* 3.0.0.13: boot with Arm=1, Arm=2 write in DriverEntry failed => P-states not advertised */
static ULONG    gLmhBlock = 0;                        /* domains whose TryIdx >= 60 s is limited by LMh without confirmation */
static LONG64   gHwTime = 0;                          /* when PepDeferredInit ran */
static ULONG    gDeferStop = 0;                       /* S-2: FS_D0EXIT|FS_SYSSTATE|FS_UNLOAD at the time of PepDeferredInit */

/* 3.0.0.8 (S-1): "arming" of P-state advertisement. E2_Arm/E2_ArmOk (REG_DWORD in Parameters):
 *   Arm=1 is set ONLY by the timer of a boot that did NOT advertise (E2 requested, R1+R2+E1 Done, >= 60 s after PepDeferredInit
 *   without FailSafe); ArmOk=0 before that. 3.0.0.11 (K-2): a boot with Arm=1 in DriverEntry writes NOTHING (gE2Adv=WAIT);
 *   after the first successful ZwFlushKey the timer writes Arm=2 + flush and only after success opens P-states (ON).
 *   QUERY_CAPABILITIES earlier than that => LATE latch, P-states not advertised this boot, Arm returns to 1.
 *   PepDeferredInit writes Arm=2 + flush once more; >= 60 s after that without FailSafe => ArmOk=1.
 *   3.0.0.12: ArmOk=1 only after a CPU QUERY_CAPABILITIES with perf=TRUE after ON, gE2On and E2 Done (no earlier than E2Init
 *   even with PepDelayS > 60); otherwise ArmOk is not written, E2_ArmWhy 8/9/10.
 *   Start with Arm=2 and ArmOk!=1 => do NOT advertise. Arm=2+ArmOk=1 => advertise without writes.
 *   3.0.0.13 (decision: window K-1 only for ADVERTISING): a boot with Arm=1 in DriverEntry writes Arm=2 with AllowPend (deferred
 *   on IO_FAILED) and sets ON BEFORE PoFxRegisterPluginEx (QUERY_CAPABILITIES arrives after ~69 ms, synchronously).
 *   Frequency (E2Init: TryIdx, Attempt E2, RW map, gE2On) only after durable Arm=2 (gArmDurable: successful ZwFlushKey
 *   after the write, PepArmGate). Not durable before PepDeferredInit => E2 of this boot is disabled (ArmSkip=13).
 *   ArmOk=1 and Done E2 only if after gE2On the kernel sent PERF_SET (gPerfSetCnt > snapshot), otherwise ArmWhy=11. */
static ULONG    gArm = 0, gArmOk = 0;
static ULONG    gArmSkip = 0;                         /* 1 not armed, 2 Arm=2 without ArmOk, 3 Arm=2 write failed, 4 unknown Arm,
                                                       * 5 QUERY_CAPABILITIES before durable Arm=2, 6 gate did not open before PepDelayS,
                                                       * 7 FailSafe / no PPM before the gate (3.0.0.11);
                                                       * 3.0.0.12 - ArmOk=1 NOT written: 8 no CPU QUERY_CAPABILITIES returned perf=TRUE
                                                       * after ON, 9 FailSafe after ON before ArmOk,
                                                       * 10 E2 did not start this boot (E2Init did not reach gE2On);
                                                       * 3.0.0.13 - 11 no PERF_SET from the kernel after gE2On (ArmOk/Done E2
                                                       * not written), 13 Arm=2 did not become durable before PepDeferredInit (E2 disabled);
                                                       * 3 - also the Arm=2 write in DriverEntry (not IO_FAILED); 5/6 unreachable.
                                                       * 12 - only in E2_ArmWhy (gArmWhy12), not here: see PepArmWhy12;
                                                       * 3.0.0.16 - 14 Mhz[0..AdvTop] not strictly increasing (Pep_MhzBad), E2 disabled */
static ULONG    gArmAct = 0;                          /* bits: 1 timer Arm=1, 2 Arm=2 in DriverEntry + ON (3.0.0.13; in 3.0.0.11/12 -
                                                       * gate), 4 PepDeferredInit Arm=2, 8 ArmOk=1, 0x40 Arm=2 durable (3.0.0.13),
                                                       * 0x10/0x20 Arm back to 1 (3.0.0.11/12 only) */
static BOOLEAN  gArmCand = FALSE;                     /* boot with Arm=1 (3.0.0.13: Arm=2 from DriverEntry, frequency after gArmDurable) */
static BOOLEAN  gArmWhyWr = FALSE;                    /* E2_ArmWhy already written this boot */
static ULONG    gArmProbeN = 0;                       /* gate ZwFlushKey attempts */
static NTSTATUS gArmProbeSt = (NTSTATUS)0xFFFFFFFFUL; /* last gate flush status (0xFFFFFFFF - none) */
static ULONG    gArmGateMs = 0xFFFFFFFFUL;            /* when ON (3.0.0.13: DriverEntry, before PoFx), ms since DriverEntry */
static volatile LONG64 gCapsT0 = 0;                   /* first QUERY_CAPABILITIES for a CPU (KeQueryInterruptTime), 0 - none */
static volatile LONG64 gCapsPerfT0 = 0;               /* 3.0.0.12: first CPU QUERY_CAPABILITIES with perf=TRUE (only after ON), 0 - none */
static ULONG    gArmOkNo = 0;                         /* 3.0.0.12: ArmOk=1 refused this boot (code 8/9/10/11), latch */
static LONG64   gArmT2 = 0;                           /* when Arm=2 became durable (3.0.0.13) / retry in PepDeferredInit */
static BOOLEAN  gArmDurable = FALSE;                  /* 3.0.0.13: Arm=2 of this boot is guaranteed on disk (frequency barrier) */
static ULONG    gArmDurMs = 0xFFFFFFFFUL;             /* 3.0.0.13: when gArmDurable, ms since DriverEntry */
static NTSTATUS gArmEntrySt = PEP_NOT_TRIED;          /* 3.0.0.13: PepParamPutEx(E2_Arm=2, AllowPend) in DriverEntry */
static BOOLEAN  gArmEntryPend = FALSE;                /* 3.0.0.13: that write was deferred (flush = REGISTRY_IO_FAILED) */
static volatile LONG gPerfSetOn0 = -1;                /* 3.0.0.13: gPerfSetCnt right after gE2On=1; -1 - E2 did not start */
static BOOLEAN  gArmWhy12 = FALSE;                    /* 3.0.0.13 (Z2): E2_ArmWhy=12 - perf=TRUE was seen, E2 not Done yet */
static BOOLEAN  gArmWhy14 = FALSE;                    /* 3.0.0.17 (Z3): Mhz scale not strictly increasing with E2 requested - E2_ArmWhy=14
                                                       * with priority over any gArmSkip (PepArmWhyVal) */
/* 3.0.0.13 (design requirement): PERF_SET before the barrier (gE2On == 0) => TRUE, nothing to hardware; the last request of each CPU is
 * in gCpuWant (Interlocked). The first timer tick after gE2On applies them via the normal PepApplyDomain (MaxIdx/TryIdx/OkIdx cap,
 * thermal ceiling; LMh is not bypassed). These requests are NOT counted before Z1/ArmOk (snapshot gPerfSetOn0 is taken after gE2On=1). */
static volatile LONG gPreBarReq = 0;                  /* PERF_SET requests before the barrier (reached PepRequestIdx with gE2On == 0) */
static volatile LONG gPreBarLast = -1;                /* last such: (CPU << 16) | LUT index; -1 - none */
static volatile LONG gPreBarApplied = 0;              /* 1 - pre-barrier requests applied on the first tick after gE2On */
static volatile LONG gPreBarAppIdx = -1;              /* domain indexes after clamping on that tick: (d2<<16)|(d1<<8)|d0 */
static BOOLEAN  gE2Req = FALSE;                       /* E2 bit requested (after PM_KNOWN/PM_E2_NEED) */
static BOOLEAN  gInEntry = FALSE;                     /* DriverEntry is running */
static BOOLEAN  gEarlyFlush = FALSE;                  /* Parameters were written in DriverEntry => ZwFlushKey every tick until PepDelayS */
static ULONG    gEarlyFlushN = 0;

#define PEP_ST_NONE_E1    0xFFFFFFFFUL
/* 3.0.0.9: durable E1 diagnostics in Parameters (E1_Last*). Written ONLY at PASSIVE (timer, D0Exit), with one key open
 * and one ZwFlushKey; only if E1 was really active this boot - otherwise data from the previous E1 boot stays. */
static BOOLEAN  gE1Diag = FALSE;                      /* E1 reached PoFx registration this boot */
static ULONG    gE1BootPrev = 0;                      /* E1_LastBoot from start */
static volatile LONG gE1BootDone = 0;                 /* boot counter already incremented this boot */
static volatile LONG gE1DiagNow = 0;                  /* event (ENTER_SYSTEM_STATE) => write on the next tick */
static LONG64   gE1DiagLast = 0;                      /* time of the last write */
static ULONG    gE1DiagFs = 0, gE1DiagSys = 0;        /* what has been written already (change => write) */
static ULONG    gE1DiagN = 0;
static NTSTATUS gE1DiagSt = STATUS_SUCCESS;
static NTSTATUS gFbStatus = (NTSTATUS)PEP_ST_NONE_E1;  /* DPM-only registration after a failed one with PPM */
static volatile LONG gSysStateCnt = 0, gSysStateIrql = 0;
static NTSTATUS gEarlyFlushSt = STATUS_SUCCESS;
static volatile LONG gStageWrPend = 0;                /* 3.0.0.10: DriverEntry writes where flush = REGISTRY_IO_FAILED (deferred) */
static NTSTATUS gStageWrPendSt = STATUS_SUCCESS;      /* last such flush status */
static ULONG    gEfOkMs = 0xFFFFFFFFUL;               /* first SUCCESSFUL early flush, ms since DriverEntry */
static ULONG    gEfFailN = 0;                         /* failed early flushes */

/* 3.0.0.14: kill-switch, boot-start, perf chain, timing diagnostics. */
static ULONG    gEnableRaw = 0xFFFFFFFFUL;            /* Parameters\Enable as read (0xFFFFFFFF - absent/not a DWORD) */
static NTSTATUS gEnableSt = PEP_NOT_TRIED;            /* Enable read status (log only; with Enable=0 nothing is written) */
static UCHAR    gAdvTop[EPSS_DOMAINS];                /* highest ADVERTISED LUT index (= MaxIdx in DriverEntry, never changes after) */
static UCHAR    gCoord[EPSS_DOMAINS];                 /* CoordinationType for 0x2A: dcvs_ctrl bit0 ? HW_ALL : SW_ALL */
static BOOLEAN  gCoordKnown = FALSE;                  /* dcvs_ctrl read in DriverEntry (only when advertising and R1 Done) */
static ULONG    gDcvsEntry[EPSS_DOMAINS];             /* +0xB0 from DriverEntry (log only); 0xFFFFFFFF - not read */
static ULONG    gEnEntry[EPSS_DOMAINS];               /* +0x0 from DriverEntry (log only); 0xFFFFFFFF - not read */
static ULONG    gDcvsWhy = 0xFFFFFFFFUL;              /* 0 read; 1 not advertising; 2 R1 not Done/in attempt; 3 map; 4 enable=0 */
/* KeQuerySystemTimePrecise stamps (UTC, 100 ns, FILETIME); 0 - none. Written anywhere (Interlocked), to the registry - by the timer. */
static volatile LONG64 gTsDrvEntry = 0, gTsDevAdd = 0, gTsPofxPre = 0, gTsPofxPost = 0;
static volatile LONG64 gTsCaps = 0, gTsCapsPerf = 0, gTsPerfCaps = 0, gTsDisc = 0, gTsDomInfo = 0, gTsConstr = 0;
static volatile LONG64 gTsPerfSet = 0, gTsPerfSetState = 0, gTsPerfCheck = 0, gTsE2On = 0;
static volatile LONG gCapsCpu[PEP_CPUS];              /* last 0x01 reply: 0x80000000 | perf<<8 | DiscreteCount */
static volatile LONG gCapsCpuN[PEP_CPUS];             /* how many times 0x01 per CPU */
static volatile LONG gPerfCapsMask = 0, gDiscMask = 0, gDomInfoMask = 0, gConstrMask = 0;   /* bit cpu = got TRUE */
static volatile LONG gDiscCntIn = -1;                 /* last incoming Count in 0x29; -1 - none */
static volatile LONG gDiscCntBad = 0;                 /* 0x29 with Count != advertised */
/* 3.0.0.16: feedback counter for fxppm. Callbacks use Interlocked only; PepFlush (PASSIVE) writes to the registry. */
static volatile LONG64 gTsFbQry = 0, gTsFbRead = 0;    /* first UTC stamp: 0x09 (any reply), 0x0A (TRUE) */
static volatile LONG gFbQryMask = 0;                  /* bit cpu = 0x09 returned TRUE */
static volatile LONG gFbQryRej = 0;                   /* 0x09 => FALSE (not perf / Count < 1 / NULL) */
static volatile LONG gFbQryCntIn = -1;                /* last incoming Count in 0x09; -1 - none */
static volatile LONG gFbQryRate = 0;                  /* last NominalRate (MHz): (dom << 24) | MHz */
static volatile LONG gFbReadLast = 0;                 /* 0x0A value: (cpu << 24) | (src << 20) | MHz; 3.0.0.17 - only
                                                       * 1st and then every PEP_FB_LAST_EVERY-th TRUE of each CPU (Z2) */
static volatile LONG gFbReadMask = 0;                 /* bit cpu = 0x0A returned TRUE (3.0.0.17: InterlockedOr once per CPU) */
/* 3.0.0.17: 0x0A - real frequency from EPSS +0x20. Value source (src in Pep_FbReadLast / Pep_FbCpuLast): */
#define PEP_FB_SRC_NOM    0UL                         /* Nominal (nothing better: before PepHwInit) */
#define PEP_FB_SRC_LAST   1UL                         /* Mhz[LastIdx] - cache of the last write (as 3.0.0.16), only with gE2On */
#define PEP_FB_SRC_MMIO   2UL                         /* EPSS +0x20: L after LMh => MHz */
#define PEP_FB_SRC_SAFE   3UL                         /* Mhz[Safe[0]] - safe index (before gE2On and after fail-safe, Z1) */
#define PEP_FB_NSRC       4
#define PEP_FB_SLOTS      (PEP_CPUS + 1)              /* [PEP_CPUS] - Handle is not our CPU / NULL */
#define PEP_FB_LAST_EVERY 64UL                        /* power of 2 */
#define PEP_FS_NOMMIO     (FS_D0EXIT | FS_SYSSTATE | FS_UNLOAD)   /* power transition/unload => no MMIO in 0x0A */
/* 3.0.0.18 (reviewer note on 3.0.0.17): a separate mask "no MMIO in 0x0A right now". Set by PepFailSafeSrc (the same
 * bits as gFailSafe); D0Entry clears FS_D0EXIT (return to D0 => 0x0A reads +0x20 again). gFailSafe is unchanged:
 * writing +0x320 after any fail-safe is forbidden until reboot, as before. */
static volatile LONG gNoMmio = 0;
/* Per-CPU 0x0A statistics: a separate cache line per slot (SYSTEM_CACHE_ALIGNMENT_SIZE = 128 on ARM64) - no false sharing.
 * Slot = CPU from Handle (not the current processor): counters use InterlockedIncrementNoFence (atomic even if 0x0A
 * for one CPU arrives from two processors), MaxIrql/Last/Seen are plain writes (diagnostics only). Read by PepFlush. */
typedef struct DECLSPEC_CACHEALIGN _PEP_FBPC {
    volatile LONG Ok;                                 /* 0x0A => TRUE */
    volatile LONG Rej;                                /* 0x0A => FALSE */
    volatile LONG Src[PEP_FB_NSRC];                   /* TRUE by source PEP_FB_SRC_* */
    volatile LONG Bad;                                /* mapping present, but L outside [EPSS_L_MIN, gFbMaxL] => fallback */
    volatile LONG Clamp;                              /* value > Nominal => clamped to Nominal */
    volatile LONG Thr;                                /* MMIO < Mhz[LastIdx] with gE2On (LMh/transition holds below the request) */
    volatile LONG Last;                               /* last value: (src << 20) | MHz */
    volatile LONG MaxIrql;
    volatile LONG Seen;                               /* 1 - gTsFbRead stamp and gFbReadMask bit already set */
    LONG          Pad[SYSTEM_CACHE_ALIGNMENT_SIZE / sizeof(LONG) - 12];   /* exactly one line: no implicit alignment (C4324) */
} PEP_FBPC;
C_ASSERT(sizeof(PEP_FBPC) == SYSTEM_CACHE_ALIGNMENT_SIZE && SYSTEM_CACHE_ALIGNMENT_SIZE >= 64);
C_ASSERT((PEP_FB_LAST_EVERY & (PEP_FB_LAST_EVERY - 1)) == 0);
static PEP_FBPC gFbPc[PEP_FB_SLOTS];
/* READONLY EPSS mapping for 0x0A: published by PepHwInit (InterlockedExchangePointer) AFTER the R1 pass (domain enable=1);
 * never unmapped afterwards (the PEP is not unregistered; PepUnmapAll does not touch the published Ro) => the reader does not race with unmap. */
static PUCHAR volatile gFbRo[EPSS_DOMAINS];
static UCHAR    gFbMaxL[EPSS_DOMAINS];                /* largest L of the expected LUT (94/126/166), PepExpInit */
static volatile LONG gFbSafeMhz[EPSS_DOMAINS];        /* Mhz[Safe[0]] (published by PepHwInit); 0 - unknown */
static ULONG    gMhzBad = 0;                          /* 3.0.0.16 (fxppm check): bits 0..2 - domains with Mhz[0..AdvTop] NOT strictly increasing
                                                       * (or AdvTop >= Rows, Mhz[0] = 0); 0 - ok. DriverEntry only. */
static ULONG    gMhzBadAt = 0xFFFFFFFFUL;             /* first failure: (dom << 16) | i (Mhz[i] >= Mhz[i+1]); 0xFFFFFFFF - none */

/* 3.0.0.15: LOG ONLY of unhandled PPM IDs >= 0x2C (default branch of PepPpmNotify). Static buffer - no allocations,
 * locks or registry in the callback (IRQL up to HIGH_LEVEL); written only by PepFlush (PASSIVE). The returned value is unchanged. */
#define PEP_UNK_SLOTS   6                     /* 3.0.0.16: 4 -> 6 (+0x2C/0x2F, which are now here too) */
#define PEP_UNK_BYTES   64
#define PEP_UNK_MIN_ID  0x2CUL
#define PEP_UNK_F_DATA  0x1UL                 /* Data != NULL */
#define PEP_UNK_F_SYS   0x2UL                 /* all checks passed => copied (Len > 0) */
#define PEP_UNK_F_PAGE  0x4UL                 /* copy truncated by the Data page boundary (Len < 64) */
#define PEP_UNK_F_NOH   0x8UL                 /* Handle == NULL */
#define PEP_UNK_F_NCAN  0x10UL                /* Data >= MM_SYSTEM_RANGE_START, but not a canonical 48-bit kernel address => NOT copied */
#define PEP_UNK_F_HIRQL 0x20UL                /* Irql > DISPATCH_LEVEL: MmIsAddressValid unavailable => NOT copied */
#define PEP_UNK_F_INVAL 0x40UL                /* MmIsAddressValid == FALSE for the first or last byte => NOT copied */
typedef struct _PEP_UNK {
    volatile LONG Id;                         /* 0 - free; otherwise Notification (claimed via CAS) */
    volatile LONG Ready;                      /* 1 - the fields below are filled (unchanged after that) */
    volatile LONG Cnt;                        /* how many times this ID arrived */
    LONG    Cpu;                              /* 0..7; -1 - Handle is not our CPU; -2 - Handle == NULL */
    ULONG   Irql;
    ULONG   Len;                              /* how many bytes of *Data were copied (0..64), the rest of Data[] = 0 */
    ULONG   Flags;                            /* PEP_UNK_F_* */
    ULONG64 Ptr;                              /* Data value (to recognize nested pointers in a dump) */
    LONG64  Ts;                               /* UTC, FILETIME 100 ns (KeQuerySystemTimePrecise) */
    UCHAR   Data[PEP_UNK_BYTES];
} PEP_UNK;
static PEP_UNK gUnk[PEP_UNK_SLOTS];
static volatile LONG gUnkDrop = 0;                    /* calls with the (PEP_UNK_SLOTS+1)-th and later distinct ID (not recorded) */

/* 3.0.0.8: E1 file experiment (only PepMode == 1 exactly and PepStageTest set). */
#define PEP_STG_SIZE      8192
#define PEP_STG_SECTOR    4096
#define PEP_STG_SEQ_MAX   600
#define PEP_STG_MAGIC0    0x47545350UL   /* 'P','S','T','G' in the file */
#define PEP_STG_MAGIC1    0x31515350UL   /* 'P','S','Q','1' in the file */
#define PEP_ST_NONE       ((LONG)-1)     /* "not executed" */
#pragma pack(push, 1)
typedef struct _PEP_STG_REC {            /* little-endian, 56 bytes; CRC32 (IEEE, like zlib) over bytes 0..51 */
    ULONG   Magic;
    ULONG   Ver;                         /* 1 */
    ULONG   BootNo;
    ULONG   Seq;                         /* sector 0: flags (bit0 previous sector 0 valid, bit1 StageTest=1); sector 1: 1..600 */
    ULONG64 ITime;                       /* KeQueryInterruptTime, 100 ns since start */
    ULONG64 STime;                       /* KeQuerySystemTimePrecise, FILETIME UTC */
    ULONG   St[4];                       /* sector 0: open, query, read, file size; sector 1: s0 write, s0 flush, previous write, previous flush */
    ULONG   Build;                       /* PEP_BUILD */
    ULONG   Crc;
} PEP_STG_REC;
#pragma pack(pop)
C_ASSERT(sizeof(PEP_STG_REC) == 56);
static ULONG    gStageTest = 0;
static BOOLEAN  gStageTestSet = FALSE;
static ULONG    gStageTestIgn = 0;                    /* 1 PepMode != 1, 2 value is not 0/1 */
static KMUTEX   gFileMx;                              /* PASSIVE; not guarded (synchronous I/O needs special APCs) */
static HANDLE   gFile = NULL;
static PUCHAR   gFileBuf = NULL;                      /* NonPaged, PAGE_SIZE => aligned */
static BOOLEAN  gFileLoop = FALSE;                    /* sector 1 every second */
static LONG     gFileOpenSt = PEP_ST_NONE, gFileQuerySt = PEP_ST_NONE, gFileRdSt = PEP_ST_NONE;
static LONG     gFileWrSt = PEP_ST_NONE, gFileFlSt = PEP_ST_NONE, gFileS0WrSt = PEP_ST_NONE, gFileS0FlSt = PEP_ST_NONE;
static ULONG    gFileSeq = 0, gFileErr = 0, gFileBootNo = 0, gFileSize = 0, gFileClosed = 0;

DRIVER_INITIALIZE         DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD PepEvtDeviceAdd;
EVT_WDF_DRIVER_UNLOAD     PepEvtDriverUnload;
EVT_WDF_DEVICE_D0_ENTRY   PepEvtD0Entry;
EVT_WDF_DEVICE_D0_EXIT    PepEvtD0Exit;
EVT_WDF_TIMER             PepEvtTimer;
PEPCALLBACKNOTIFYDPM      PepDpmNotify;
PEPCALLBACKNOTIFYPPM      PepPpmNotify;

static BOOLEAN  PepReadEnable(_In_ PUNICODE_STRING RegistryPath);
static VOID     PepEntryDcvs(VOID);
static VOID     PepReadParameters(_In_ WDFDRIVER Driver);
static NTSTATUS PepPinDriver(_In_ WDFDRIVER Driver, _In_ PDRIVER_OBJECT DriverObject);
static NTSTATUS PepRegister(_In_ BOOLEAN WithPpm);
static VOID     PepHwInit(VOID);
static VOID     PepE2Init(VOID);
static ULONG    PepArmWhyVal(VOID);
static VOID     PepRotate(_In_ WDFDEVICE Device);                                         /* 3.0.0.18 */
static BOOLEAN  PepSumGet(_In_ WDFKEY Key, _In_ PCUNICODE_STRING Name, _Out_ PEP_SUM *S);  /* 3.0.0.18 */
/* 3.0.0.19 (elishpep_se6.h, included before PepDpmNotify) */
static VOID     PepUnmap(_Inout_ PUCHAR *Pp);
static VOID     PepUnmapRw(VOID);                                                         /* 3.0.0.27 */
static PUCHAR   PepMap(_In_ ULONG64 Phys, _In_ BOOLEAN Write, _Out_ PBOOLEAN Fallback);
static NTSTATUS PepParamPutEx(_In_ PCWSTR Name, _In_ ULONG Type, _In_reads_bytes_(Len) const VOID *Buf, _In_ ULONG Len,
                              _In_ BOOLEAN AllowPend);
static NTSTATUS PepParamPut(_In_ PCWSTR Name, _In_ ULONG Type, _In_reads_bytes_(Len) const VOID *Buf, _In_ ULONG Len);
static NTSTATUS PepParamFlush(VOID);
static VOID     PutU(_In_ WDFKEY Key, _In_ PCWSTR Name, _In_ ULONG Val);
static VOID     PutB(_In_ WDFKEY Key, _In_ PCWSTR Name, _In_reads_bytes_(Len) const VOID *Buf, _In_ ULONG Len);
static VOID     PepFlush(_In_ WDFDEVICE Device, _In_ BOOLEAN ZwFlush);
EVT_WDF_DEVICE_SHUTDOWN_NOTIFICATION PepEvtShutdown;

#ifdef ALLOC_PRAGMA
#pragma alloc_text(INIT, DriverEntry)
#pragma alloc_text(INIT, PepReadEnable)
#pragma alloc_text(INIT, PepEntryDcvs)
#pragma alloc_text(INIT, PepReadParameters)
#pragma alloc_text(INIT, PepPinDriver)
#pragma alloc_text(INIT, PepRegister)
#pragma alloc_text(PAGE, PepEvtDeviceAdd)
#pragma alloc_text(PAGE, PepRotate)
#pragma alloc_text(PAGE, PepSumGet)
#endif
/* Everything called from PoFx callbacks lives in non-pageable .text with no locks/allocations:
 * DPM arrives at up to DISPATCH_LEVEL (REGISTER_CRASHDUMP_DEVICE - up to HIGH), PPM - up to HIGH_LEVEL (pepfx.h:
 * PEPCALLBACKNOTIFYPPM _IRQL_requires_max_(HIGH_LEVEL)). */

/* ------------------------------------------------------------------ small helpers (any IRQL) */

static VOID PepTouch(VOID)
{
    InterlockedExchange(&gDirty, 1);
}

static VOID PepMaxL(_Inout_ volatile LONG *Dst, _In_ LONG Val)
{
    LONG cur = *Dst;
    while (Val > cur) {
        LONG prev = InterlockedCompareExchange(Dst, Val, cur);
        if (prev == cur) break;
        cur = prev;
    }
}

static ULONG PepNowMs(VOID)
{
    return (ULONG)(KeQueryInterruptTime() / 10000);
}

/* 3.0.0.14: first UTC stamp (KeQuerySystemTimePrecise - any IRQL), no locks. */
static VOID PepStampOnce(_Inout_ volatile LONG64 *Dst)
{
    LARGE_INTEGER t;

    if (InterlockedCompareExchange64(Dst, 0, 0) != 0) return;
    KeQuerySystemTimePrecise(&t);
    if (t.QuadPart == 0) t.QuadPart = 1;
    (VOID)InterlockedCompareExchange64(Dst, t.QuadPart, 0);
}

static WCHAR PepUp(_In_ WCHAR c)
{
    return (c >= L'a' && c <= L'z') ? (WCHAR)(c - (L'a' - L'A')) : c;
}

static BOOLEAN PepEqNoCase(_In_reads_(Cch) const WCHAR *A, _In_reads_(Cch) const WCHAR *B, _In_ ULONG Cch)
{
    ULONG i;
    for (i = 0; i < Cch; i++) {
        if (PepUp(A[i]) != PepUp(B[i])) return FALSE;
    }
    return TRUE;
}

static BOOLEAN PepMatch(_In_opt_ PCUNICODE_STRING Id, _In_reads_(Count) const PEP_ALLOW *List, _In_ ULONG Count)
{
    ULONG i, j, idCch;

    if (Id == NULL || Id->Buffer == NULL) return FALSE;
    idCch = Id->Length / sizeof(WCHAR);
    if (idCch == 0 || idCch > 1024) return FALSE;

    for (i = 0; i < Count; i++) {
        ULONG n = List[i].Cch;
        if (n == 0 || n > idCch || List[i].Text == NULL) continue;
        if (!List[i].Substring) {
            if (n == idCch && PepEqNoCase(Id->Buffer, List[i].Text, n)) return TRUE;
            continue;
        }
        for (j = 0; j + n <= idCch; j++) {
            if (PepEqNoCase(Id->Buffer + j, List[i].Text, n)) return TRUE;
        }
    }
    return FALSE;
}

static BOOLEAN PepIdAllowed(_In_opt_ PCUNICODE_STRING Id)
{
    if ((gModeEff & PM_V2) == 0) return FALSE;
    if (PepMatch(Id, gAllow, ARRAYSIZE(gAllow))) return TRUE;
    return PepMatch(Id, gExtra, gExtraCount);
}

/* \_SB.SYSM.CLUS.CPUn (n = 0..7) => n; otherwise -1. */
static LONG PepCpuFromId(_In_opt_ PCUNICODE_STRING Id)
{
    ULONG cch;
    WCHAR c;

    if (Id == NULL || Id->Buffer == NULL) return -1;
    cch = Id->Length / sizeof(WCHAR);
    if (cch != PEP_CPU_PREFIX_CCH + 1) return -1;
    if (!PepEqNoCase(Id->Buffer, gCpuPrefix, PEP_CPU_PREFIX_CCH)) return -1;
    c = Id->Buffer[PEP_CPU_PREFIX_CCH];
    if (c < L'0' || c > L'7') return -1;
    return (LONG)(c - L'0');
}

static BOOLEAN PepCpuWanted(_In_opt_ PCUNICODE_STRING Id)
{
    return (gPpmWanted && PepCpuFromId(Id) >= 0);
}

static ULONG PepDomOfCpu(_In_ ULONG Cpu)
{
    return (Cpu >= 7) ? 2UL : (Cpu >= 4) ? 1UL : 0UL;
}

static VOID PepCopyId(_Out_writes_(PEP_STR_CCH + 1) WCHAR *Dst, _In_ WCHAR Tag, _In_opt_ PCUNICODE_STRING Id)
{
    ULONG n = 0, i;

    Dst[0] = Tag;
    Dst[1] = L':';
    if (Id != NULL && Id->Buffer != NULL) {
        n = Id->Length / sizeof(WCHAR);
        if (n > PEP_ID_CCH) n = PEP_ID_CCH;
        for (i = 0; i < n; i++) Dst[2 + i] = Id->Buffer[i];
    }
    Dst[2 + n] = 0;
}

static VOID PepNoteId(_In_ WCHAR Tag, _In_opt_ PCUNICODE_STRING Id, _In_ BOOLEAN Ours)
{
    KIRQL irql;

    if (KeGetCurrentIrql() > DISPATCH_LEVEL) return;

    KeAcquireSpinLock(&gLock, &irql);
    if (Tag == L'P' && gSeenPrepN < PEP_SEEN) PepCopyId(gSeenPrep[gSeenPrepN++], Tag, Id);
    if (Tag == L'R' && gSeenRegN < PEP_SEEN)  PepCopyId(gSeenReg[gSeenRegN++], Tag, Id);
    if (Tag != L'A' && gWatchN < PEP_WATCH && PepMatch(Id, gWatch, ARRAYSIZE(gWatch))) {
        PepCopyId(gWatchId[gWatchN++], Tag, Id);
    }
    PepCopyId(Ours ? gLastAcc : gLastRej, Tag, Id);
    KeReleaseSpinLock(&gLock, irql);
}

static PEP_DEV *PepDevFromHandle(_In_opt_ PEPHANDLE Handle)
{
    ULONG_PTR p = (ULONG_PTR)Handle;
    ULONG_PTR b = (ULONG_PTR)&gDev[0];
    PEP_DEV *d;

    if (p < b || p >= b + sizeof(gDev) || ((p - b) % sizeof(PEP_DEV)) != 0) {
        InterlockedIncrement(&gBadHandle);
        return NULL;
    }
    d = (PEP_DEV *)p;
    if (d->InUse == 0) {
        InterlockedIncrement(&gBadHandle);
        return NULL;
    }
    return d;
}

static ULONG PepSetCount(_In_ const PEP_DEV *d)
{
    return (d->PerfSetCount != 0) ? d->PerfSetCount : PEP_DEF_SETS;
}

static ULONG PepStateCount(_In_ const PEP_DEV *d, _In_ ULONG Set)
{
    if (d->PerfSetCount != 0 && Set < PEP_MAX_SETS && d->PerfStateCount[Set] != 0) return d->PerfStateCount[Set];
    return PEP_DEF_STATES;
}

/* ------------------------------------------------------------------ MMIO (any IRQL; aligned 32 bits only) */

static ULONG PepRd(_In_ PUCHAR Base, _In_ ULONG Off)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(Base + (Off & ~3UL)));
}

/* The ONLY place where we write to hardware: only +0x320 (+4*i in per-core), only via the domain's RW mapping. */
static VOID PepWrPerf(_In_ ULONG Dom, _In_ ULONG Core, _In_ ULONG Idx)
{
    PUCHAR b = gDom[Dom].Rw;
    if (b == NULL || Core >= 4) return;
    WRITE_REGISTER_ULONG((volatile ULONG *)(b + EPSS_PERF + 4 * Core), Idx);
}

static VOID PepHwSetIdx(_In_ ULONG Dom, _In_ ULONG Idx)
{
    ULONG i;
    if (gDom[Dom].PerCore) {
        for (i = 0; i < gDomCpus[Dom]; i++) PepWrPerf(Dom, i, Idx);   /* as Linux: the same index to every core */
    } else {
        PepWrPerf(Dom, 0, Idx);
    }
}

static VOID PepHwRestore(_In_ ULONG Dom)
{
    ULONG i;
    if (gDom[Dom].PerCore) {
        for (i = 0; i < gDomCpus[Dom]; i++) PepWrPerf(Dom, i, gDom[Dom].Safe[i]);
    } else {
        PepWrPerf(Dom, 0, gDom[Dom].Safe[0]);
    }
    InterlockedExchange(&gDom[Dom].LastIdx, (LONG)gDom[Dom].Safe[0]);
}

/* ------------------------------------------------------------------ FAIL-SAFE (any IRQL) */

/*
 * Order (Dekker on the full barriers of Interlocked*):
 *    write:     InterlockedIncrement(gInFlight); if (gFailSafe == 0) { ... write ... }; InterlockedDecrement(gInFlight)
 *    fail-safe: InterlockedOr(gFailSafe); wait for gInFlight == 0 (bounded); write the safe indexes.
 * Once the flag is set a new write cannot start; those already inside finish BEFORE our restore.
 * Must NOT be called from inside our own write (gInFlight would include us) - the code has no such case.
 */
static VOID PepFailSafeSrc(_In_ ULONG Reason, _In_ ULONG Src)
{
    LONG old;
    ULONG d, spins, limit;

    if ((Reason & PEP_FS_NOMMIO) != 0) InterlockedOr(&gNoMmio, (LONG)(Reason & PEP_FS_NOMMIO));   /* 3.0.0.18 */
    old = InterlockedOr(&gFailSafe, (LONG)Reason);
    PepTouch();
    if (old != 0) return;                                   /* already restored */

    InterlockedExchange(&gFailSrc, (LONG)Src);              /* 3.0.0.9: first FailSafe only (old == 0) */
    InterlockedExchange(&gFailMs, (LONG)PepNowMs());
    InterlockedExchange(&gE2On, 0);
    /* All write sections run at >= DISPATCH_LEVEL, so a caller at <= DISPATCH cannot interrupt a section on
     * its own CPU - we wait long. A caller at HIGH_LEVEL may have interrupted a section on THIS CPU - the spin cannot finish there,
     * so only briefly; the rest is covered by the post-check in PepApplyDomain and the timer retries (PEP_RESTORE_RETRY). */
    limit = (KeGetCurrentIrql() <= DISPATCH_LEVEL) ? 1000000UL : 2000UL;
    for (spins = 0; spins < limit && InterlockedCompareExchange(&gInFlight, 0, 0) != 0; spins++) {
        YieldProcessor();
    }
    if (spins >= limit) InterlockedOr(&gFailSafe, (LONG)FS_SPIN);

    for (d = 0; d < EPSS_DOMAINS; d++) {
        if ((gWroteMask & (1L << d)) != 0) PepHwRestore(d);
    }
    InterlockedExchange(&gFlushNow, 1);
}

static VOID PepFailSafe(_In_ ULONG Reason)
{
    PepFailSafeSrc(Reason, 0);
}

/* ------------------------------------------------------------------ P-states (any IRQL) */

/* Domain ceiling: PepMaxIdx, thermal ceiling, "stale temperature" => safe index. */
static ULONG PepDomCap(_In_ ULONG Dom)
{
    const PEP_DOM *D = &gDom[Dom];
    ULONG cap = D->MaxIdx;
    LONG tc = D->Cap;
    LONG sc = gTsCapIdx[Dom];                                /* 3.0.0.26: only limits from above */
    LONG64 age = (LONG64)KeQueryInterruptTime() - gThermOkTime;

    if (tc >= 0 && (ULONG)tc < cap) cap = (ULONG)tc;
    if (sc >= 0 && (ULONG)sc < cap) cap = (ULONG)sc;
    if (age > PEP_STALE_100NS) {
        if (D->SoftIdx < cap) cap = D->SoftIdx;
        InterlockedIncrement(&gThermStale);
    }
    return cap;
}

/* Call only between InterlockedIncrement/Decrement(gInFlight) and only if gFailSafe == 0. */
static VOID PepApplyDomain(_In_ ULONG Dom, _In_ BOOLEAN Force)
{
    PEP_DOM *D = &gDom[Dom];
    ULONG want = 0, i, cap;
    BOOLEAN voted = FALSE;

    if (D->Rw == NULL) return;
    /* 3.0.0.14: a core that has not voted yet (-1) is not counted (SW_ALL: the kernel may send a request to only one CPU of the domain);
     * no votes at all => safe index, as before. Shared domain: maximum of the wishes of those who voted. */
    for (i = 0; i < gDomCpus[Dom]; i++) {
        LONG wl = gCpuWant[gDomFirst[Dom] + i];
        if (wl < 0) continue;
        voted = TRUE;
        if ((ULONG)wl > want) want = (ULONG)wl;
    }
    if (!voted) want = D->Safe[0];
    cap = PepDomCap(Dom);
    if (want > cap) want = cap;
    if (want >= D->Rows) want = D->Safe[0];                  /* must not happen (MaxIdx <= Rows-1) */
    if (!Force && D->LastIdx == (LONG)want) return;

    InterlockedOr(&gWroteMask, 1L << Dom);                   /* BEFORE the write: fail-safe will know what to restore */
    if (InterlockedCompareExchange(&gFailSafe, 0, 0) != 0) return;   /* K1(1): check right before the write */
    PepHwSetIdx(Dom, want);
    InterlockedExchange(&D->LastIdx, (LONG)want);
    InterlockedIncrement(&gPerfWrites);
    if (InterlockedCompareExchange(&gFailSafe, 0, 0) != 0) {        /* K1(2): fail-safe occurred during the write */
        PepHwRestore(Dom);
        InterlockedIncrement(&gRestorePost);
    }
}

static VOID PepRequestIdx(_In_ ULONG Cpu, _In_ ULONG Idx)
{
    ULONG dom = PepDomOfCpu(Cpu);
    KIRQL old = PASSIVE_LEVEL;
    BOOLEAN raised = FALSE;

    if (KeGetCurrentIrql() < DISPATCH_LEVEL) {               /* the write section is always >= DISPATCH (see PepFailSafe) */
        KeRaiseIrql(DISPATCH_LEVEL, &old);
        raised = TRUE;
    }
    InterlockedIncrement(&gInFlight);
    if (gFailSafe == 0) {
        InterlockedExchange(&gCpuWant[Cpu], (LONG)Idx);       /* the wish is remembered even before E2 starts */
        InterlockedExchange(&gPerfLastIdx, (LONG)((Cpu << 16) | Idx));
        if (gE2On != 0) {
            PepApplyDomain(dom, FALSE);                      /* write +0x320 - only after the deferred E2 start */
        } else {                                             /* 3.0.0.13: before the barrier - only remembered, "accepted" */
            InterlockedIncrement(&gPreBarReq);
            InterlockedExchange(&gPreBarLast, (LONG)((Cpu << 16) | Idx));
        }
    }
    InterlockedDecrement(&gInFlight);
    if (raised) KeLowerIrql(old);
}

/* Smallest index <= MaxIdx with frequency >= Mhz (or MaxIdx). */
static ULONG PepIdxUp(_In_ ULONG Dom, _In_ ULONG Mhz)
{
    ULONG i;
    for (i = 0; i <= gDom[Dom].MaxIdx; i++) {
        if (gDom[Dom].Mhz[i] >= Mhz) return i;
    }
    return gDom[Dom].MaxIdx;
}

/* Largest index <= MaxIdx with frequency <= Mhz (or 0). */
static ULONG PepIdxDown(_In_ ULONG Dom, _In_ ULONG Mhz)
{
    ULONG i = gDom[Dom].MaxIdx + 1;
    while (i > 0) {
        i--;
        if (gDom[Dom].Mhz[i] <= Mhz) return i;
    }
    return 0;
}

/* Discrete states (0x29/0x2B): k = 0 - highest (as _PSS), k = AdvTop - LUT index 0.
 * 3.0.0.14: the state scale = gAdvTop (frozen in DriverEntry before PoFx), NOT the current MaxIdx: if MaxIdx later drops
 * (E2Init, failed TryIdx write), the kernel's indexes do not shift; clamping to MaxIdx/thermal ceiling is in PepApplyDomain. */
static ULONG PepIdxFromState(_In_ ULONG Dom, _In_ ULONG K)
{
    ULONG top = gAdvTop[Dom];
    if (K > top) K = top;
    return top - K;
}

/* 3.0.0.14: scale value (MHz, SINGLE for all CPUs) for 0x0B/0x0C; all of them are among the 0x29 states (indexes 0..AdvTop). */
static ULONG PepAdvMhz(_In_ ULONG Dom, _In_ ULONG Idx)
{
    ULONG top = gAdvTop[Dom];
    return gDom[Dom].Mhz[(Idx > top) ? top : Idx];
}

/* 3.0.0.16: domain Nominal MHz - ONE value for 0x0B (Highest/Nominal), 0x0C, state k=0 in 0x29 and NominalRate in 0x09. */
static ULONG PepNomMhz(_In_ ULONG Dom)
{
    return PepAdvMhz(Dom, gAdvTop[Dom]);
}

/* 3.0.0.16 (DriverEntry after gAdvTop is frozen): Mhz[0..AdvTop] of each domain strictly increases, Mhz[0] != 0,
 * AdvTop < Rows. Otherwise fxppm rejects 0x29 (E0x18/E0x15) - better not to advertise P-states at all (fail-closed). */
static BOOLEAN PepMhzMonoOk(VOID)
{
    ULONG d, i;

    gMhzBad = 0;
    gMhzBadAt = 0xFFFFFFFFUL;
    for (d = 0; d < EPSS_DOMAINS; d++) {
        const PEP_DOM *D = &gDom[d];
        ULONG top = gAdvTop[d];
        ULONG at = 0xFFFFFFFFUL;
        if (D->Rows == 0 || D->Rows > EPSS_ROWS_MAX || top >= D->Rows) {
            at = 0xFFFFUL;
        } else if (D->Mhz[0] == 0) {
            at = 0xFFFEUL;
        } else {
            for (i = 0; i < top; i++) {
                if (D->Mhz[i] >= D->Mhz[i + 1]) { at = i; break; }
            }
        }
        if (at != 0xFFFFFFFFUL) {
            gMhzBad |= 1UL << d;
            if (gMhzBadAt == 0xFFFFFFFFUL) gMhzBadAt = (d << 16) | at;
        }
    }
    return (gMhzBad == 0);
}

/* ------------------------------------------------------------------ 3.0.0.15: log of unhandled PPM IDs (any IRQL) */

/* The first call of each of up to PEP_UNK_SLOTS distinct IDs - snapshot into gUnk; repeats - only Cnt. Returns nothing and does not
 * change *Data. Safety of reading *Data: we copy only within the SAME page as Data. The kernel passes Data
 * as a structure accessible at the call IRQL, so its page is mapped (at DISPATCH+ also resident and cannot be
 * paged out: otherwise the kernel's own access would be an error); residency is per page, so any byte of that
 * page is readable without a fault. We do NOT read the next page (MmIsAddressValid is only <= DISPATCH and does not guarantee
 * no fault for pageable memory). Addresses below MM_SYSTEM_RANGE_START are not read at all.
 * Additionally (design requirement, already in 3.0.0.15): Data must be a canonical 48-bit kernel address (bits 63..47 = 1; with
 * 52-bit VA this is conservative - only a refusal to copy), and MmIsAddressValid(first) && MmIsAddressValid(last byte
 * of the copy) - only at Irql <= DISPATCH_LEVEL; at a higher IRQL we do not copy, only set a flag. */
static VOID PepUnkNote(_In_ ULONG Notification, _In_ LONG Cpu, _In_ BOOLEAN NoHandle, _In_opt_ PVOID Data, _In_ KIRQL Irql)
{
    ULONG s, i, n, fl;
    LARGE_INTEGER t;

    for (s = 0; s < PEP_UNK_SLOTS; s++) {
        PEP_UNK *u = &gUnk[s];
        LONG prev = InterlockedCompareExchange(&u->Id, (LONG)Notification, 0);
        if (prev == (LONG)Notification) {
            InterlockedIncrement(&u->Cnt);
            return;
        }
        if (prev != 0) continue;

        /* slot claimed: first call of this ID */
        fl = NoHandle ? PEP_UNK_F_NOH : 0;
        n = 0;
        if (Data != NULL) {
            fl |= PEP_UNK_F_DATA;
            if ((ULONG_PTR)Data >= (ULONG_PTR)MM_SYSTEM_RANGE_START) {
                const volatile UCHAR *p = (const volatile UCHAR *)Data;
                ULONG room = (ULONG)PAGE_SIZE - BYTE_OFFSET(Data);
                ULONG want = (room < PEP_UNK_BYTES) ? room : PEP_UNK_BYTES;   /* 1..64, within the Data page */
                if (((ULONG64)(ULONG_PTR)Data >> 47) != 0x1FFFFULL) {
                    fl |= PEP_UNK_F_NCAN;
                } else if (Irql > DISPATCH_LEVEL) {
                    fl |= PEP_UNK_F_HIRQL;
                } else if (!MmIsAddressValid(Data) || !MmIsAddressValid((PVOID)((PUCHAR)Data + (want - 1)))) {
                    fl |= PEP_UNK_F_INVAL;
                } else {
                    n = want;
                    fl |= PEP_UNK_F_SYS;
                    if (n < PEP_UNK_BYTES) fl |= PEP_UNK_F_PAGE;
                    for (i = 0; i < n; i++) u->Data[i] = p[i];
                }
            }
        }
        for (i = n; i < PEP_UNK_BYTES; i++) u->Data[i] = 0;
        KeQuerySystemTimePrecise(&t);
        u->Cpu = NoHandle ? -2 : Cpu;
        u->Irql = (ULONG)Irql;
        u->Len = n;
        u->Flags = fl;
        u->Ptr = (ULONG64)(ULONG_PTR)Data;
        u->Ts = t.QuadPart;
        InterlockedIncrement(&u->Cnt);
        InterlockedExchange(&u->Ready, 1);           /* publication: full barrier after the fields */
        return;
    }
    InterlockedIncrement(&gUnkDrop);
}

/* ------------------------------------------------------------------ 3.0.0.17: 0x0A FEEDBACK_READ (any IRQL) */

/* Domain MHz from EPSS +0x20 (bits 7:0 = L after LMh; the same formula as Pep_D*_LmhL / gTryRealS in PepStageTick and
 * qcom_lmh_get_throttle_freq in Linux: L * 19.2 MHz), or 0 if it cannot be read or the value is out of range (*Bad).
 * Safety at DISPATCH/HIGH: the mapping is nonpaged system PTEs (MmMapIoSpaceEx NOCACHE, READONLY), not
 * paged and not unmapped after publication; READ_REGISTER_ULONG is allowed at any IRQL; +0x20 is a status register
 * with no read side effects (not read-to-clear: the LMh interrupt is cleared by a separate +0x308, which we do not touch);
 * the same register is already read by the timer (PepLmh) every second from R1 and by Linux in .get/LMh-poll. No locks, allocations, registry. */
static ULONG PepFbMmioMhz(_In_ ULONG Dom, _Out_ PBOOLEAN Bad)
{
    PUCHAR b;
    ULONG l;

    *Bad = FALSE;
    if (((ULONG)gNoMmio & PEP_FS_NOMMIO) != 0) return 0;     /* shutdown/sleep/unload: cache/safe only;
                                                              * 3.0.0.18: D0Entry clears FS_D0EXIT from gNoMmio */
    b = (PUCHAR)ReadPointerAcquire((PVOID const volatile *)&gFbRo[Dom]);
    if (b == NULL) return 0;                                 /* before PepHwInit / R1 disabled / domain enable=0 */
    l = PepRd(b, EPSS_STATE) & 0xFFUL;
    if (l < EPSS_L_MIN || l > gFbMaxL[Dom]) {                /* including L == 0 */
        *Bad = TRUE;
        return 0;
    }
    if (gDom[Dom].Src[0] == 0 && l <= gDom[Dom].L[0]) return gDom[Dom].Mhz[0];   /* src=0 row (GPLL0/2): 300 MHz */
    return PEP_MHZ_L(l);
}

/* 0x0A: InstantaneousValue in MHz (fxppm: percent = Value * 100 / NominalRate, status ignored). Sources in order:
 * MMIO (+0x20) -> Mhz[LastIdx] (only gE2On, as 3.0.0.16) -> Mhz[Safe[0]] (Z1: before gE2On and after fail-safe the hardware stands
 * at the safe index - we either did not write or restored it) -> Nominal (nothing is known before PepHwInit). The result is
 * <= Nominal (Highest = Nominal in 0x0B). Only the per-CPU line gFbPc; shared data - only once per CPU (mask, stamp) and every
 * PEP_FB_LAST_EVERY-th call (gFbReadLast). */
static BOOLEAN PepFbRead(_In_opt_ PEPHANDLE Handle, _In_opt_ PVOID Data, _In_ KIRQL Irql)
{
    PPEP_PPM_FEEDBACK_READ r = (PPEP_PPM_FEEDBACK_READ)Data;
    PEP_DEV *dev = (Handle != NULL) ? PepDevFromHandle(Handle) : NULL;
    LONG cpu = (dev != NULL && dev->IsCpu && dev->Cpu < PEP_CPUS) ? (LONG)dev->Cpu : -1;
    PEP_FBPC *pc = &gFbPc[(cpu >= 0) ? (ULONG)cpu : PEP_CPUS];
    ULONG dom, nom, mhz, src, v;
    LONG n, li;
    BOOLEAN bad;

    if ((LONG)Irql > pc->MaxIrql) pc->MaxIrql = (LONG)Irql;
    if (r == NULL || cpu < 0 || gE2Adv != PEP_ADV_ON || r->CounterIndex != 0) {
        InterlockedIncrementNoFence(&pc->Rej);
        return FALSE;
    }
    dom = PepDomOfCpu((ULONG)cpu);
    nom = PepNomMhz(dom);
    mhz = nom;
    src = PEP_FB_SRC_NOM;
    li = gDom[dom].LastIdx;                                  /* volatile 32-bit read (atomic) */
    if (li >= 0 && ((ULONG)li >= gDom[dom].Rows || (ULONG)li >= EPSS_ROWS_MAX)) li = -1;
    v = PepFbMmioMhz(dom, &bad);
    if (v != 0) {
        mhz = v;
        src = PEP_FB_SRC_MMIO;
        if (gE2On != 0 && li >= 0 && v < gDom[dom].Mhz[li]) InterlockedIncrementNoFence(&pc->Thr);
    } else {
        if (bad) InterlockedIncrementNoFence(&pc->Bad);
        if (gE2On != 0 && li >= 0) {
            mhz = gDom[dom].Mhz[li];
            src = PEP_FB_SRC_LAST;
        } else {
            v = (ULONG)gFbSafeMhz[dom];
            if (v != 0) {
                mhz = v;
                src = PEP_FB_SRC_SAFE;
            }
        }
    }
    if (mhz > nom) {
        mhz = nom;
        InterlockedIncrementNoFence(&pc->Clamp);
    }
    r->InstantaneousValue = (ULONG64)mhz;

    n = InterlockedIncrementNoFence(&pc->Ok);
    InterlockedIncrementNoFence(&pc->Src[src]);
    pc->Last = (LONG)((src << 20) | (mhz & 0xFFFFFUL));
    if (pc->Seen == 0) {                                     /* once per CPU: first-TRUE stamp and mask bit (Z2) */
        pc->Seen = 1;
        if (gTsFbRead == 0) PepStampOnce(&gTsFbRead);
        InterlockedOr(&gFbReadMask, 1L << cpu);
    }
    if (((ULONG)n & (PEP_FB_LAST_EVERY - 1UL)) == 1UL) {
        InterlockedExchange(&gFbReadLast, (LONG)(((ULONG)cpu << 24) | (src << 20) | (mhz & 0xFFFFFUL)));
    }
    return TRUE;
}

/* ------------------------------------------------------------------ PPM callback (up to HIGH_LEVEL: no locks, allocations, registry) */

_Use_decl_annotations_
BOOLEAN PepPpmNotify(PEPHANDLE Handle, ULONG Notification, PVOID Data)
{
    KIRQL irql = KeGetCurrentIrql();
    PEP_DEV *dev = NULL;
    LONG cpu = -1;
    ULONG dom = 0, i;

    /* 3.0.0.17 (Z2): 0x0A is the most frequent notification (DISPATCH); it does NOT touch the shared prologue counters (gPpmCnt, gPpmLastId, gDirty,
     * gPpmMaxIrql, gPpmNoDev) - only its own per-CPU line (Pep_PpmCnt[0x0A] is summed by PepFlush). */
    if (Notification == PEP_NOTIFY_PPM_FEEDBACK_READ) return PepFbRead(Handle, Data, irql);

    if (Notification < PEP_NCNT) {
        InterlockedIncrement(&gPpmCnt[Notification]);
    } else {
        InterlockedIncrement(&gPpmHigh);
    }
    InterlockedExchange(&gPpmLastId, (LONG)Notification);
    PepMaxL(&gPpmMaxIrql, (LONG)irql);
    PepTouch();

    if (Handle != NULL) {
        dev = PepDevFromHandle(Handle);
        if (dev != NULL && dev->IsCpu) {
            cpu = (LONG)dev->Cpu;
            dom = PepDomOfCpu(dev->Cpu);
        }
    }
    if (cpu < 0) InterlockedIncrement(&gPpmNoDev);

    switch (Notification) {

    case PEP_NOTIFY_PPM_QUERY_CAPABILITIES: {           /* 0x01 */
        PPEP_PPM_QUERY_CAPABILITIES c = (PPEP_PPM_QUERY_CAPABILITIES)Data;
        LONG adv = gE2Adv;
        BOOLEAN perf;
        UCHAR disc;
        if (c == NULL) return FALSE;
        if (cpu >= 0) {
            (VOID)InterlockedCompareExchange64(&gCapsT0, (LONG64)KeQueryInterruptTime(), 0);
            PepStampOnce(&gTsCaps);
            /* 3.0.0.11 (K-2): gate not open yet (Arm=2 not durable) => LATE latch: no P-states this boot
             * for ANY CPU (no mixed advertising). 3.0.0.13: WAIT is no longer set, CAS is a no-op. */
            adv = InterlockedCompareExchange(&gE2Adv, PEP_ADV_LATE, PEP_ADV_WAIT);
        }
        perf = (adv == PEP_ADV_ON && gFailSafe == 0 && cpu >= 0);   /* write to hardware - only after gE2On */
        /* 3.0.0.14 (design requirement): discrete states ALWAYS with perf=TRUE (PepDiscrete no longer matters);
         * count = LUT rows of the domain up to the ceiling (AdvTop = MaxIdx from DriverEntry) - states above the cap are not visible to the kernel. */
        disc = perf ? (UCHAR)(gAdvTop[dom] + 1) : 0;
        /* 3.0.0.16 (fxppm analysis): InitPepPerfStates without a counter => E0xB, PEP-perf bit cleared, 0x0B is not sent */
        c->FeedbackCounterCount = perf ? 1UL : 0UL;
        c->IdleStateCount = 0;                           /* idle is not ours: _LPI from DSDT */
        c->PerformanceStatesSupported = perf;
        c->ParkingSupported = FALSE;
        c->DiscretePerformanceStateCount = disc;
        c->Reserved = 0;
        if (cpu >= 0) {
            InterlockedExchange(&gCapsCpu[cpu], (LONG)(0x80000000UL | ((perf ? 1UL : 0UL) << 8) | (ULONG)disc));
            InterlockedIncrement(&gCapsCpuN[cpu]);
        }
        if (perf) {
            InterlockedIncrement(&gCapsPerf);
            (VOID)InterlockedCompareExchange64(&gCapsPerfT0, (LONG64)KeQueryInterruptTime(), 0);   /* 3.0.0.12 */
            PepStampOnce(&gTsCapsPerf);
        }
        return TRUE;
    }

    case PEP_NOTIFY_PPM_LPI_SUPPORTED: {                /* 0x22 */
        PPEP_PPM_LPI_SUPPORTED l = (PPEP_PPM_LPI_SUPPORTED)Data;
        if (l == NULL) return FALSE;
        l->OverrideLpiStates = FALSE;                    /* the kernel takes _LPI from ACPI */
        return TRUE;
    }

    case PEP_NOTIFY_PPM_IDLE_EXECUTE:                   /* 0x05 - not our idle states */
    case PEP_NOTIFY_PPM_IDLE_PRE_EXECUTE:               /* 0x15 */
        PepFailSafeSrc(FS_IDLE, 0x100UL | Notification);
        return FALSE;

    case PEP_NOTIFY_PPM_LPI_PRE_EXECUTE: {              /* 0x25 - change nothing, "may enter" */
        PPEP_PPM_LPI_PRE_EXECUTE p = (PPEP_PPM_LPI_PRE_EXECUTE)Data;
        if (p == NULL) return FALSE;
        p->Status = STATUS_SUCCESS;
        return TRUE;
    }

    case PEP_NOTIFY_PPM_PERF_CHECK_COMPLETE:            /* 0x21 (DISPATCH) - informational only, no-op */
        PepStampOnce(&gTsPerfCheck);
        return TRUE;

    case PEP_NOTIFY_PPM_LPI_COMPLETE:                   /* 0x26 */
    case PEP_NOTIFY_PPM_RESUME_FROM_SYSTEM_STATE:       /* 0x28 */
        return TRUE;

    case PEP_NOTIFY_PPM_ENTER_SYSTEM_STATE:             /* 0x27 - before sleep/shutdown return the safe indexes */
        InterlockedIncrement(&gSysStateCnt);
        PepMaxL(&gSysStateIrql, (LONG)irql);
        PepFailSafeSrc(FS_SYSSTATE, 0x100UL | Notification);
        InterlockedExchange(&gE1DiagNow, 1);           /* the write is done by the timer (no registry access from a power-transition callback) */
        return TRUE;

    case PEP_NOTIFY_PPM_QUERY_PERF_CAPABILITIES: {      /* 0x0B (PASSIVE) - units = MHz, one scale for all CPUs */
        PPEP_PPM_QUERY_PERF_CAPABILITIES q = (PPEP_PPM_QUERY_PERF_CAPABILITIES)Data;
        ULONG top;
        if (q == NULL || cpu < 0 || gE2Adv != PEP_ADV_ON) return FALSE;
        top = gAdvTop[dom];
        /* 3.0.0.14 (fxppm flow): Highest = top ADVERTISED row (ceiling; boost rows above the ceiling are not advertised), Nominal =
         * the same (non-boost), LowestNonlinear = 2nd row from the bottom, Lowest = LUT[0]. All four are among the 0x29 states. */
        q->HighestPerformance = PepAdvMhz(dom, top);
        q->NominalPerformance = PepAdvMhz(dom, top);
        q->LowestNonlinearPerformance = PepAdvMhz(dom, (top >= 1) ? 1UL : 0UL);
        q->LowestPerformance = PepAdvMhz(dom, 0);
        q->DomainId = dom;
        q->DomainMembers = gDomCpus[dom];
        PepStampOnce(&gTsPerfCaps);
        InterlockedOr(&gPerfCapsMask, 1L << cpu);
        return TRUE;
    }

    case PEP_NOTIFY_PPM_QUERY_FEEDBACK_COUNTERS: {      /* 0x09 (from ProcLibDeviceStart, before 0x0B) */
        PPEP_PPM_QUERY_FEEDBACK_COUNTERS q = (PPEP_PPM_QUERY_FEEDBACK_COUNTERS)Data;
        PEP_PROCESSOR_FEEDBACK_COUNTER fc;
        ULONG nom;
        /* 3.0.0.16: the same perf as in 0x01 (fxppm sends 0x09 only with FeedbackCounterCount != 0). Kernel buffer:
         * Count (= our FeedbackCounterCount) + Count*8 bytes; after TRUE fxppm copies exactly Count counters. */
        PepStampOnce(&gTsFbQry);
        if (q != NULL) InterlockedExchange(&gFbQryCntIn, (LONG)q->Count);
        if (q == NULL || cpu < 0 || gE2Adv != PEP_ADV_ON || gFailSafe != 0 || q->Count < 1) {
            InterlockedIncrement(&gFbQryRej);
            return FALSE;
        }
        nom = PepNomMhz(dom);
        RtlZeroMemory(&fc, sizeof(fc));
        fc.Affinitized = 0;
        fc.Type = PROCESSOR_FEEDBACK_TYPE_INSTANTANEOUS;
        fc.Counter = PROCESSOR_FEEDBACK_COUNTER_FREQUENCY;
        fc.DiscountIdle = 0;
        fc.Reserved = 0;
        fc.NominalRate = nom;                            /* != 0 (E0xE): PepMhzMonoOk guarantees Mhz[0] != 0 and increase */
        q->Counters[0] = fc;
        q->Count = 1;
        InterlockedExchange(&gFbQryRate, (LONG)((dom << 24) | (nom & 0xFFFFFFUL)));
        InterlockedOr(&gFbQryMask, 1L << cpu);
        return TRUE;
    }

    /* 0x0A (PEP_NOTIFY_PPM_FEEDBACK_READ) is handled by PepFbRead BEFORE the shared prologue (3.0.0.17, Z2) - not reached here */

    case PEP_NOTIFY_PPM_QUERY_DOMAIN_INFO: {            /* 0x2A - DomainId is not touched (input/output undocumented) */
        PPEP_PPM_QUERY_DOMAIN_INFO q = (PPEP_PPM_QUERY_DOMAIN_INFO)Data;
        /* 3.0.0.14: CoordinationType - by bit0 of +0xB0 (dcvs_ctrl) read in DriverEntry: 1 (per-core) => HW_ALL, 0 =>
         * SW_ALL. Not read => FALSE (optional notification; the kernel takes SW_ALL). Our aggregator is the maximum of the votes of
         * the domain's cores, so it is correct for both types. */
        if (q == NULL || cpu < 0 || gE2Adv != PEP_ADV_ON || !gCoordKnown) return FALSE;
        q->CoordinationType = gCoord[dom];
        q->IdleProcessorsDiscounted = FALSE;
        q->SchedulerDirectedTransitionsSupported = FALSE;
        q->AffinitizePerfSet = FALSE;
        q->WorstCaseTransitionLatency = 1000;            /* 100 ns => 100 us [guess, 50-100 us] */
        q->WorstCaseTransitionOverhead = 0;
        PepStampOnce(&gTsDomInfo);
        InterlockedOr(&gDomInfoMask, 1L << cpu);
        return TRUE;
    }

    case PEP_NOTIFY_PPM_QUERY_DISCRETE_PERF_STATES: {   /* 0x29 (PASSIVE) - States: kernel buffer, fastest -> slowest */
        PPEP_PPM_QUERY_DISCRETE_PERF_STATES q = (PPEP_PPM_QUERY_DISCRETE_PERF_STATES)Data;
        ULONG n, top;
        if (q == NULL || q->States == NULL || cpu < 0 || gE2Adv != PEP_ADV_ON) return FALSE;
        top = gAdvTop[dom];
        n = top + 1;                                     /* = DiscretePerformanceStateCount from 0x01 */
        InterlockedExchange(&gDiscCntIn, (LONG)q->Count);
        if (q->Count != n) InterlockedIncrement(&gDiscCntBad);
        if (q->Count < n) n = q->Count;
        for (i = 0; i < n; i++) {
            ULONG idx = top - i;                         /* k = 0 - highest */
            q->States[i].Performance = gDom[dom].Mhz[idx];
            q->States[i].Frequency = gDom[dom].Mhz[idx];
            q->States[i].Reserved[0] = q->States[i].Reserved[1] = q->States[i].Reserved[2] = q->States[i].Reserved[3] = 0;
        }
        if (q->Count > n) q->Count = n;                  /* only n elements filled */
        PepStampOnce(&gTsDisc);
        InterlockedOr(&gDiscMask, 1L << cpu);
        return TRUE;
    }

    case PEP_NOTIFY_PPM_PERF_CONSTRAINTS: {             /* 0x0C (PASSIVE): guaranteed = Nominal, no constraints */
        PPEP_PPM_PERF_CONSTRAINTS q = (PPEP_PPM_PERF_CONSTRAINTS)Data;
        if (q == NULL || cpu < 0 || gE2Adv != PEP_ADV_ON) return FALSE;
        q->GuaranteedPerformanceLimit = PepAdvMhz(dom, gAdvTop[dom]);
        q->LimitReasons = 0;
        PepStampOnce(&gTsConstr);
        InterlockedOr(&gConstrMask, 1L << cpu);
        return TRUE;
    }

    case PEP_NOTIFY_PPM_PERF_SET: {                     /* 0x0D - Min/Max/Desired in MHz */
        PPEP_PPM_PERF_SET p = (PPEP_PPM_PERF_SET)Data;
        ULONG lo, hi, idx;
        InterlockedIncrement(&gPerfSetCnt);
        PepMaxL(&gPerfSetIrql, (LONG)irql);
        PepStampOnce(&gTsPerfSet);
        /* before gE2On: only "accepted" + the last request in gCpuWant (PepRequestIdx), no EPSS write (3.0.0.13) */
        if (gE2Adv != PEP_ADV_ON || gFailSafe != 0) return TRUE;  /* fail-safe: "done", no write */
        if (p == NULL || cpu < 0) {
            PepFailSafeSrc(FS_NOTIFY, 0x100UL | Notification);
            return TRUE;
        }
        InterlockedExchange(&gPerfLastDes, (LONG)p->DesiredPerformance);
        InterlockedExchange(&gPerfLastMin, (LONG)p->MinimumPerformance);
        InterlockedExchange(&gPerfLastMax, (LONG)p->MaximumPerformance);
        lo = PepIdxUp(dom, p->MinimumPerformance);
        hi = PepIdxDown(dom, p->MaximumPerformance);
        if (hi < lo) hi = lo;
        idx = (p->DesiredPerformance == 0) ? lo : PepIdxUp(dom, p->DesiredPerformance);
        if (idx < lo) idx = lo;
        if (idx > hi) idx = hi;
        PepRequestIdx((ULONG)cpu, idx);
        return TRUE;
    }

    case PEP_NOTIFY_PPM_PERF_SET_STATE: {               /* 0x2B - indexes of our list from 0x29 */
        PPEP_PPM_PERF_SET_STATE p = (PPEP_PPM_PERF_SET_STATE)Data;
        ULONG a, b, lo, hi, idx;
        InterlockedIncrement(&gPerfSetCnt);             /* Z1: counted the same as 0x0D */
        PepMaxL(&gPerfSetIrql, (LONG)irql);
        PepStampOnce(&gTsPerfSetState);
        /* 3.0.0.14: PepDiscrete no longer disables 0x2B (discrete states are always advertised) */
        if (gE2Adv != PEP_ADV_ON || gFailSafe != 0) return TRUE;
        if (p == NULL || cpu < 0) {
            PepFailSafeSrc(FS_NOTIFY, 0x100UL | Notification);
            return TRUE;
        }
        InterlockedExchange(&gPerfStateLast, (LONG)(((ULONG)p->MinimumPerformanceState << 16) |
                                                    ((ULONG)p->MaximumPerformanceState << 8) |
                                                    (ULONG)p->DesiredPerformanceState));
        if (p->DesiredPerformanceState == PEP_SET_STATE_AUTONOMOUS_MODE) return TRUE;   /* there is no autonomous mode */
        a = PepIdxFromState(dom, p->MinimumPerformanceState);
        b = PepIdxFromState(dom, p->MaximumPerformanceState);
        lo = (a < b) ? a : b;
        hi = (a < b) ? b : a;
        idx = PepIdxFromState(dom, p->DesiredPerformanceState);
        if (idx < lo) idx = lo;
        if (idx > hi) idx = hi;
        PepRequestIdx((ULONG)cpu, idx);
        return TRUE;
    }

    /* 3.0.0.16 (design decision): 0x2C (EPP) and 0x2F (autonomous) are NO LONGER handled - default: FALSE + snapshot
     * PepUnkNote. fxppm (InitPepPerfStates 0x140035350/0x140035378) passes a 1-byte buffer pre-zeroed
     * (strb wzr) and on error just does not copy it (tbnz w0,#31) - the chain then goes on to the H>=N>=LNL>=L check and 0x29. */

    default:
        /* Known requests we do not support (0x0E/0x1F/0x20 parking, 0x10..0x1E platform/coordinated idle, 0x23/0x24
         * LPI states, 0x2C EPP and 0x2F autonomous (since 3.0.0.16), 0x30, 0x32/0x33 WPS ...) - FALSE = "not handled".
         * An ID outside the known table (>= 0x40) is a critical unknown => fail-safe.
         * 3.0.0.15: ID >= 0x2C - only a snapshot for the log; reply and fail-safe as in 3.0.0.14. */
        if (Notification >= PEP_UNK_MIN_ID) PepUnkNote(Notification, cpu, (BOOLEAN)(Handle == NULL), Data, irql);
        if (Notification >= PEP_NCNT) PepFailSafeSrc(FS_NOTIFY, 0x100UL | (Notification & 0xFFUL));
        return FALSE;
    }
}

/* ------------------------------------------------------------------ DPM callback */

#include "elishpep_se6.h"   /* 3.0.0.19: UART SE6 service (\_SB.UAR7) */
#include "elishpep_qc.h"    /* 3.0.0.22: Qualcomm PEP interfaces, WLAN_EN, PCIe0 logs, Uar7_Ring, ProdProfile */
#include "elishpep_rpmh.h"  /* 3.0.0.25: module 1 -- cmd-db (read-only), RpmhMode=0 => disabled */
#include "elishpep_tscap.h" /* 3.0.0.26: TSENS cap, TsCapMode=0 => as .22 */
#include "elishpep_epss.h"  /* 3.0.0.27: EPSS direct, EpssMode=0 => as .26 */

_Use_decl_annotations_

BOOLEAN PepDpmNotify(ULONG Notification, PVOID Data)
{
    KIRQL irql = KeGetCurrentIrql();
    PEP_DEV *d;
    ULONG i;

    if (Notification < PEP_NCNT) {
        InterlockedIncrement(&gCnt[Notification]);
    } else {
        InterlockedIncrement(&gCntHigh);
        InterlockedExchange(&gLastHighId, (LONG)Notification);
    }
    PepMaxL(&gMaxIrql, (LONG)irql);
    PepTouch();

    if (Data == NULL) {
        InterlockedIncrement(&gNullData);
        return FALSE;
    }

    switch (Notification) {

    case PEP_DPM_PREPARE_DEVICE: {
        PPEP_PREPARE_DEVICE p = (PPEP_PREPARE_DEVICE)Data;
        BOOLEAN ours;
        if (PepIsUar7(p->DeviceId)) {                    /* 3.0.0.19: only Se6Enable=1 (gSe6On) */
            PepMaxL(&gSe6MaxIrql, (LONG)irql);
            InterlockedIncrement(&gSe6PrepN);
            ours = (gSe6On != 0);
            PepNoteId(L'P', p->DeviceId, ours);
            if (ours) {
                InterlockedExchange(&gSe6PrepAcc, 1);
                Se6Prepare();
            } else {
                InterlockedIncrement(&gSe6PrepRej);
            }
            Se6Ring(SE6_EV_PREPARE, ours ? 1UL : 0UL, (ULONG)gSe6PrepRate, (ULONG)gSe6PrepN);   /* 3.0.0.21 */
            p->DeviceAccepted = ours;
            return TRUE;
        }
        ours = PepIdAllowed(p->DeviceId) || PepCpuWanted(p->DeviceId);
        PepNoteId(L'P', p->DeviceId, ours);
        InterlockedIncrement(ours ? &gPrepAcc : &gPrepRej);
        p->DeviceAccepted = ours;
        return TRUE;
    }

    case PEP_DPM_ABANDON_DEVICE: {
        PPEP_ABANDON_DEVICE p = (PPEP_ABANDON_DEVICE)Data;
        BOOLEAN ours = PepIsUar7(p->DeviceId) ? (gSe6PrepAcc != 0)
                                              : (PepIdAllowed(p->DeviceId) || PepCpuWanted(p->DeviceId));
        if (ours) PepNoteId(L'A', p->DeviceId, TRUE);
        if (PepIsUar7(p->DeviceId)) Se6Ring(SE6_EV_ABANDON, ours ? 1UL : 0UL, 0, 0);   /* 3.0.0.21 */
        p->DeviceAccepted = ours;
        return TRUE;
    }

    case PEP_DPM_REGISTER_DEVICE: {
        PPEP_REGISTER_DEVICE r = (PPEP_REGISTER_DEVICE)Data;
        LONG cpu = PepCpuWanted(r->DeviceId) ? PepCpuFromId(r->DeviceId) : -1;
        BOOLEAN uart = PepIsUar7(r->DeviceId);
        BOOLEAN ours = uart ? (gSe6PrepAcc != 0) : ((cpu >= 0) || PepIdAllowed(r->DeviceId));

        PepNoteId(L'R', r->DeviceId, ours);
        if (!ours) {
            InterlockedIncrement(&gDevRej);
            if (PepCpuFromId(r->DeviceId) >= 0) InterlockedIncrement(&gCpuRej);
            r->DeviceAccepted = PepDeviceNotAccepted;
            return TRUE;
        }
        d = NULL;
        for (i = 0; i < PEP_MAX_DEV; i++) {
            if (InterlockedCompareExchange(&gDev[i].InUse, 1, 0) == 0) {
                d = &gDev[i];
                break;
            }
        }
        if (d == NULL) {
            InterlockedIncrement(&gNoSlot);
            r->DeviceAccepted = PepDeviceNotAccepted;
            return TRUE;
        }
        d->KernelHandle = r->KernelHandle;
        d->Kind = uart ? (UCHAR)PEP_KIND_UART_SE6 : (UCHAR)0;
        if (uart) cpu = -1;
        d->IsCpu = (cpu >= 0);
        d->Cpu = (cpu >= 0) ? (ULONG)cpu : 0;
        d->ComponentCount = 0;
        d->PerfSetCount = 0;
        for (i = 0; i < PEP_MAX_SETS; i++) {
            d->PerfStateCount[i] = 0;
            d->PerfCur[i] = 0;
        }
        if (r->Register != NULL) {
            d->ComponentCount = r->Register->ComponentCount;
            if (uart) {                                  /* 3.0.0.19: UCP0 counters untouched (2 components expected) */
                InterlockedExchange(&gSe6RegComp, (LONG)r->Register->ComponentCount);
                if (r->Register->ComponentCount >= 1 && r->Register->Components[0] != NULL) {
                    InterlockedExchange(&gSe6RegFStates, (LONG)r->Register->Components[0]->IdleStateCount);
                }
            } else if (d->IsCpu) {
                InterlockedExchange(&gCpuRegComp, (LONG)r->Register->ComponentCount);
            } else {
                InterlockedExchange(&gRegComp, (LONG)r->Register->ComponentCount);
                InterlockedExchange(&gRegFlags, (LONG)r->Register->Flags);
                if (r->Register->ComponentCount >= 1 && r->Register->Components[0] != NULL) {
                    InterlockedExchange(&gRegFStates, (LONG)r->Register->Components[0]->IdleStateCount);
                }
            }
        }
        if (d->IsCpu) {
            if ((InterlockedOr(&gCpuMask, 1L << d->Cpu) & (1L << d->Cpu)) != 0) InterlockedIncrement(&gCpuDup);
        }
        r->DeviceHandle = (PEPHANDLE)d;
        r->DeviceAccepted = PepDeviceAccepted;
        InterlockedIncrement(&gDevAcc);
        if (uart) Se6Ring(SE6_EV_REGISTER, (ULONG)gSe6RegComp, (ULONG)gSe6RegFStates, 0);   /* 3.0.0.21 */
        return TRUE;
    }

    case PEP_DPM_UNREGISTER_DEVICE: {
        PPEP_UNREGISTER_DEVICE u = (PPEP_UNREGISTER_DEVICE)Data;
        d = PepDevFromHandle(u->DeviceHandle);
        if (d == NULL) return FALSE;
        if (d->IsCpu) PepFailSafeSrc(FS_UNREG, 0x200UL | Notification);
        d->KernelHandle = NULL;
        InterlockedExchange(&d->InUse, 0);
        return TRUE;
    }

    case PEP_DPM_DEVICE_POWER_STATE: {
        PPEP_DEVICE_POWER_STATE s = (PPEP_DEVICE_POWER_STATE)Data;
        d = PepDevFromHandle(s->DeviceHandle);
        if (d == NULL) return FALSE;
        if (d->Kind == PEP_KIND_UART_SE6) {
            InterlockedExchange(&gSe6DState, (LONG)s->PowerState);   /* log only; pins stay qup6 */
            Se6Ring(SE6_EV_DSTATE, (ULONG)s->PowerState, s->Complete ? 1UL : 0UL, s->SystemTransition ? 1UL : 0UL);
        } else if (!d->IsCpu) {
            InterlockedExchange(&gDState, (LONG)s->PowerState);
            InterlockedExchange(&gDStateCpl, (LONG)s->Complete);
        }
        return TRUE;
    }

    case PEP_DPM_NOTIFY_COMPONENT_IDLE_STATE: {
        PPEP_NOTIFY_COMPONENT_IDLE_STATE n = (PPEP_NOTIFY_COMPONENT_IDLE_STATE)Data;
        d = PepDevFromHandle(n->DeviceHandle);
        if (d == NULL) return FALSE;
        if (d->Kind == PEP_KIND_UART_SE6) {
            PepMaxL(&gSe6MaxIrql, (LONG)irql);
            Se6IdleState(n->Component, n->IdleState, n->DriverNotified);
        } else if (!d->IsCpu) {
            InterlockedExchange(&gIdleLast, (LONG)(((n->DriverNotified ? 1UL : 0UL) << 31) |
                                                   ((n->Component & 0x7FFFUL) << 16) | (n->IdleState & 0xFFFFUL)));
        }
        n->Completed = TRUE;
        return TRUE;
    }

    case PEP_DPM_DEVICE_STARTED:
        return (PepDevFromHandle(((PPEP_DEVICE_STARTED)Data)->DeviceHandle) != NULL);

    case PEP_DPM_REGISTER_DEBUGGER:
        return (PepDevFromHandle(((PPEP_REGISTER_DEBUGGER)Data)->DeviceHandle) != NULL);

    case PEP_DPM_WORK: {
        PPEP_WORK w = (PPEP_WORK)Data;
        w->NeedWork = FALSE;
        return TRUE;
    }

    case PEP_DPM_POWER_CONTROL_REQUEST: {
        PPEP_POWER_CONTROL_REQUEST c = (PPEP_POWER_CONTROL_REQUEST)Data;
        d = PepDevFromHandle(c->DeviceHandle);
        if (d == NULL) return FALSE;
        if (d->Kind == PEP_KIND_UART_SE6) {              /* 3.0.0.19: qcuart8180 {3404daac-...} */
            PepMaxL(&gSe6MaxIrql, (LONG)irql);
            Se6PowerControl(c);
            return TRUE;
        }
        InterlockedIncrement(&gPwrCtl);
        if (c->PowerControlCode != NULL) InterlockedExchange(&gPwrCtlGuid, (LONG)c->PowerControlCode->Data1);
        c->BytesReturned = 0;
        c->Status = STATUS_NOT_SUPPORTED;
        return TRUE;
    }

    case PEP_DPM_POWER_CONTROL_COMPLETE:
    case PEP_DPM_SYSTEM_LATENCY_UPDATE:
    case PEP_DPM_LOW_POWER_EPOCH_LEGACY:
        return TRUE;

    case PEP_DPM_REGISTER_COMPONENT_PERF_STATES: {
        PPEP_REGISTER_COMPONENT_PERF_STATES r = (PPEP_REGISTER_COMPONENT_PERF_STATES)Data;
        PPEP_COMPONENT_PERF_INFO info = r->PerfStateInfo;
        d = PepDevFromHandle(r->DeviceHandle);
        if (d == NULL) return FALSE;
        InterlockedIncrement(&gPerfReg);
        if (info != NULL) {
            ULONG sets = info->SetCount;
            InterlockedIncrement(&gPerfRegDrv);
            InterlockedExchange(&gPerfSets, (LONG)sets);
            if (sets > PEP_MAX_SETS) sets = PEP_MAX_SETS;
            for (i = 0; i < sets; i++) {
                const PEP_COMPONENT_PERF_SET *ps = &info->PerfStateSets[i];
                d->PerfStateCount[i] = (ps->Type == PepPerfStateTypeDiscrete) ? ps->Discrete.Count : 0;
                d->PerfCur[i] = 0;
                if (i == 0) {
                    InterlockedExchange(&gPerfStates0, (LONG)d->PerfStateCount[0]);
                    InterlockedExchange(&gPerfUnitType0, (LONG)(((ULONG)ps->Unit << 8) | (ULONG)ps->Type));
                }
            }
            d->PerfSetCount = sets;
        }
        return TRUE;
    }

    case PEP_DPM_REQUEST_COMPONENT_PERF_STATE: {
        PPEP_REQUEST_COMPONENT_PERF_STATE q = (PPEP_REQUEST_COMPONENT_PERF_STATE)Data;
        d = PepDevFromHandle(q->DeviceHandle);
        if (d == NULL) return FALSE;
        InterlockedIncrement(&gPerfReq);
        if (q->PerfRequests != NULL) {
            ULONG n = (q->PerfRequestsCount > PEP_MAX_SETS) ? PEP_MAX_SETS : q->PerfRequestsCount;
            for (i = 0; i < n; i++) {
                ULONG set = q->PerfRequests[i].Set;
                if (set < PEP_MAX_SETS) d->PerfCur[set] = q->PerfRequests[i].StateIndex;
                InterlockedExchange(&gPerfReqLast, (LONG)(((set & 0xFFFFUL) << 16) |
                                                          (q->PerfRequests[i].StateIndex & 0xFFFFUL)));
            }
        }
        q->Succeeded = TRUE;
        q->Completed = TRUE;
        return TRUE;
    }

    case PEP_DPM_QUERY_CURRENT_COMPONENT_PERF_STATE: {
        PPEP_QUERY_CURRENT_COMPONENT_PERF_STATE q = (PPEP_QUERY_CURRENT_COMPONENT_PERF_STATE)Data;
        d = PepDevFromHandle(q->DeviceHandle);
        if (d == NULL) return FALSE;
        InterlockedIncrement(&gPerfQry);
        q->StateValue = (q->Set < PEP_MAX_SETS) ? (ULONGLONG)d->PerfCur[q->Set] : 0;
        return TRUE;
    }

    case PEP_DPM_QUERY_COMPONENT_PERF_CAPABILTIES: {
        PPEP_QUERY_COMPONENT_PERF_CAPABILITIES q = (PPEP_QUERY_COMPONENT_PERF_CAPABILITIES)Data;
        d = PepDevFromHandle(q->DeviceHandle);
        if (d == NULL) return FALSE;
        InterlockedIncrement(&gPerfQry);
        q->SetCount = PepSetCount(d);
        return TRUE;
    }

    case PEP_DPM_QUERY_COMPONENT_PERF_SET: {
        PPEP_QUERY_COMPONENT_PERF_SET q = (PPEP_QUERY_COMPONENT_PERF_SET)Data;
        d = PepDevFromHandle(q->DeviceHandle);
        if (d == NULL || q->Set >= PepSetCount(d)) return FALSE;
        InterlockedIncrement(&gPerfQry);
        q->Unit = PepPerfStateUnitOther;
        q->Type = PepPerfStateTypeDiscrete;
        q->Discrete.Count = PepStateCount(d, q->Set);
        return TRUE;
    }

    case PEP_DPM_QUERY_COMPONENT_PERF_SET_NAME: {
        static const WCHAR name[] = L"PIPA P-STATE";
        PPEP_QUERY_COMPONENT_PERF_SET_NAME q = (PPEP_QUERY_COMPONENT_PERF_SET_NAME)Data;
        d = PepDevFromHandle(q->DeviceHandle);
        if (d == NULL || q->Set >= PepSetCount(d)) return FALSE;
        InterlockedIncrement(&gPerfQry);
        if (q->Name == NULL) {
            q->NameSize = (USHORT)sizeof(name);
            return TRUE;
        }
        if (q->NameSize < sizeof(name)) return FALSE;
        for (i = 0; i < ARRAYSIZE(name); i++) q->Name[i] = name[i];
        return TRUE;
    }

    case PEP_DPM_QUERY_COMPONENT_PERF_STATES: {
        PPEP_QUERY_COMPONENT_PERF_STATES q = (PPEP_QUERY_COMPONENT_PERF_STATES)Data;
        ULONG n;
        d = PepDevFromHandle(q->DeviceHandle);
        if (d == NULL || q->Set >= PepSetCount(d) || q->States == NULL) return FALSE;
        InterlockedIncrement(&gPerfQry);
        n = PepStateCount(d, q->Set);
        for (i = 0; i < n; i++) {
            q->States[i].Value = i;
            q->States[i].Context = NULL;
        }
        return TRUE;
    }

    case PEP_DPM_REGISTER_CRASHDUMP_DEVICE:
    case PEP_DPM_DEVICE_IDLE_CONSTRAINTS:
    case PEP_DPM_COMPONENT_IDLE_CONSTRAINTS:
    case PEP_DPM_QUERY_DEBUGGER_TRANSITION_REQUIREMENTS:
    case PEP_DPM_QUERY_SOC_SUBSYSTEM_COUNT:
    case PEP_DPM_QUERY_SOC_SUBSYSTEM:
    case PEP_DPM_RESET_SOC_SUBSYSTEM_ACCOUNTING:
    case PEP_DPM_QUERY_SOC_SUBSYSTEM_BLOCKING_TIME:
    case PEP_DPM_QUERY_SOC_SUBSYSTEM_METADATA:
    default:
        return FALSE;
    }
}

/* ------------------------------------------------------------------ hardware reads (PASSIVE) */

/* R1: +0x0, +0x20, +0x320, +0xb0 (and +0x320+4i in per-core). A domain with enable=0 is not read further. */
static VOID PepReadR1(_In_ ULONG Dom)
{
    PEP_DOM *D = &gDom[Dom];
    if (D->Ro == NULL || !D->Enabled) return;
    D->State = PepRd(D->Ro, EPSS_STATE);
    D->Perf = PepRd(D->Ro, EPSS_PERF);
}

/* TSENS: one sensor with retries while valid=0 (Linux - up to 20 ms; valid = 0 for only ~6 AHB clocks). */
static BOOLEAN PepTsRead(_In_ ULONG Ts, _In_ ULONG Sensor, _Out_ PLONG DeciC)
{
    ULONG raw = 0, k;
    LONG t;

    *DeciC = 0;
    if (gTs[Ts] == NULL || Sensor >= TSENS_SENSORS) return FALSE;
    for (k = 0; k < TSENS_TRIES; k++) {
        raw = PepRd(gTs[Ts], TSENS_STATUS + 4 * Sensor);
        if ((raw & TSENS_VALID) != 0) break;
        KeStallExecutionProcessor(1);
    }
    gTsRaw[Ts][Sensor] = raw;
    if ((raw & TSENS_VALID) == 0) return FALSE;
    t = (LONG)(raw & 0xFFFUL);
    if ((t & 0x800) != 0) t -= 0x1000;
    *DeciC = t;
    return (t >= TSENS_T_MIN && t <= TSENS_T_MAX);
}

/* Reads all sensors (log). MaxOld - maximum of the old 5 (gTsSel), MaxDec - maximum of the decision sensors: old 5 + with Ext
 * all TSENS0 1..15 (3.0.0.18). FALSE (=> FS_TSENS after 3 in a row) - only if one of the OLD 5 is unreadable:
 * an invalid additional sensor is skipped (Pep_TsXBad++), fail-safe semantics unchanged. */
static BOOLEAN PepTsSample(_Out_ PLONG MaxOld, _Out_ PLONG MaxDec, _In_ BOOLEAN Ext)
{
    ULONG ts, n, k;
    LONG t, mx = (LONG)0x80000000, md = (LONG)0x80000000;
    LONG dm[EPSS_DOMAINS] = { (LONG)0x80000000, (LONG)0x80000000, (LONG)0x80000000 };
    BOOLEAN ok = TRUE;

    for (ts = 0; ts < TSENS_COUNT; ts++) {
        if (gTs[ts] == NULL) continue;
        for (n = 0; n < TSENS_SENSORS; n++) {
            BOOLEAN sel = FALSE, ext;
            BOOLEAN good;
            if (ts == 0) {
                for (k = 0; k < ARRAYSIZE(gTsSel); k++) sel = sel || (gTsSel[k] == n);
            }
            ext = (ts == 0 && Ext && !sel && n >= PEP_TS_EXT_FIRST && n <= PEP_TS_EXT_LAST);
            if (!sel && !ext) {
                gTsRaw[ts][n] = PepRd(gTs[ts], TSENS_STATUS + 4 * n);   /* log only, no retries */
                continue;
            }
            good = PepTsRead(ts, n, &t);
            if (!good) {
                if (sel) {
                    ok = FALSE;
                    InterlockedExchange(&gTsBadSensor, (LONG)n);
                } else {
                    InterlockedIncrement(&gTsXBad);
                }
                continue;
            }
            if (sel && t > mx) mx = t;
            if (t > md) md = t;
            if (ts == 0 && gTsDomOf[n] < EPSS_DOMAINS && t > dm[gTsDomOf[n]]) dm[gTsDomOf[n]] = t;
        }
    }
    if (gTs[0] == NULL) ok = FALSE;
    *MaxOld = mx;
    *MaxDec = md;
    if (ok) {
        for (k = 0; k < EPSS_DOMAINS; k++) InterlockedExchange(&gTsDom[k], dm[k]);
    }
    return ok;
}

/* 3.0.0.18: publish the domain ceiling (PepDomCap/PepApplyDomain read D->Cap) + CapMin/CapDn/CapUp accounting. */
static VOID PepThrPublish(_In_ ULONG Dom, _In_ LONG Cap)
{
    LONG old = gDom[Dom].Cap;

    if (Cap < 0 || Cap > PEP_NO_CAP) Cap = PEP_NO_CAP;
    if (Cap != old) {
        if (Cap < old) gCapDn[Dom]++; else gCapUp[Dom]++;      /* PEP_NO_CAP (0xFF) is larger than any index */
    }
    if (Cap != PEP_NO_CAP && (ULONG)Cap < gCapMin[Dom]) gCapMin[Dom] = (ULONG)Cap;
    InterlockedExchange(&gDom[Dom].Cap, Cap);
}

/* 3.0.0.18: event into the Pep_ThrRing ring (timer only; PepFlush from D0Exit may read a half-written record - it is only a log). */
static VOID PepRingAdd(_In_ LONG T, _In_ ULONG Reason, _In_ LONG St)
{
    PEP_RING_REC *r = &gRing[gRingPos % PEP_RING_N];
    ULONG d;

    r->UpS = PepNowMs() / 1000UL;
    r->T = (SHORT)((T < TSENS_T_MIN) ? TSENS_T_MIN : (T > TSENS_T_MAX) ? TSENS_T_MAX : T);
    for (d = 0; d < EPSS_DOMAINS; d++) r->Cap[d] = (UCHAR)((ULONG)gDom[d].Cap & 0xFFUL);
    r->Reason = (UCHAR)Reason;
    r->Rsv = (USHORT)((ULONG)St & 0xFFUL);
    gRingPos++;
}

/* PepThrMode=0: behaviour before 3.0.0.18 (idempotent; several calls per tick change nothing). */
static VOID PepThrLegacy(_In_ LONG T)
{
    LONG st, prev = gThrState;
    ULONG d;

    st = (T > (LONG)gTempHard) ? 2 : (T > (LONG)gTempSoft) ? 1 : 0;
    if (st > prev) InterlockedIncrement(st == 2 ? &gThrHardCnt : &gThrSoftCnt);
    InterlockedExchange(&gThrState, st);
    for (d = 0; d < EPSS_DOMAINS; d++) {
        LONG cap = (st == 2) ? 0 : (st == 1) ? (LONG)gDom[d].SoftIdx : PEP_NO_CAP;
        PepThrPublish(d, cap);
    }
    if (st != prev) PepRingAdd(T, PEPTHR_R_LEG, st);
}

/* PepThrMode=1: one pepthr.h step per tick. */
static VOID PepThrTick(_In_ LONG T)
{
    PEPTHR_CFG c;
    int last[PEPTHR_DOMS];
    UCHAR latch0 = gThr.Latch;
    ULONG d, reason;
    BOOLEAN any = FALSE;
    LONG st;

    c.Soft = (int)gTempSoft;
    c.Mid = (int)gTempMid;
    c.High = (int)gTempHigh;
    c.Hard = (int)gTempHard;
    c.Hyst = (int)gTempHyst;
    c.HoldS = gThrHoldS;
    c.UpS = gThrUpS;
    for (d = 0; d < EPSS_DOMAINS; d++) {
        ULONG mx = gDom[d].MaxIdx;                             /* <= Rows-1 < EPSS_ROWS_MAX */
        ULONG fl = gThrFloorPar[d];
        LONG li = gDom[d].LastIdx;
        if (mx >= EPSS_ROWS_MAX) mx = EPSS_ROWS_MAX - 1;
        if (fl > mx) fl = mx;
        c.MaxIdx[d] = (UCHAR)mx;
        c.Floor[d] = (UCHAR)fl;
        last[d] = (li < 0) ? -1 : (int)li;
    }
    reason = PepThrStep(&c, &gThr, (int)T, gTick, last);
    if (gThr.Latch != 0 && latch0 == 0) InterlockedIncrement(&gThrHardCnt);
    if (T > (LONG)gTempSoft && !gThrAbove) InterlockedIncrement(&gThrSoftCnt);
    gThrAbove = (T > (LONG)gTempSoft);
    for (d = 0; d < EPSS_DOMAINS; d++) {
        UCHAR nc = gThr.Cap[d];
        PepThrPublish(d, (nc == PEPTHR_NOCAP) ? PEP_NO_CAP : (LONG)nc);
        if (nc != PEPTHR_NOCAP) any = TRUE;
    }
    st = (gThr.Latch != 0) ? 2 : (T > (LONG)gTempSoft) ? 1 : any ? 3 : 0;
    InterlockedExchange(&gThrState, st);
    if (reason != PEPTHR_R_NONE) PepRingAdd(T, reason, st);
}

/* Thermal step (PASSIVE, 1 s timer; also from PepDeferredInit and PepE2Init in the same timer tick). */
static VOID PepThermal(VOID)
{
    LONG t = 0, told = 0;
    ULONG d;
    BOOLEAN first;

    if ((gModeEff & PM_R2) == 0) return;
    if (!PepTsSample(&told, &t, (BOOLEAN)(gThrMode == 1 && gTsSet == 1))) {
        InterlockedIncrement(&gTsBad);
        /* R2: log only. E2: fail-safe after TSENS_BAD_RUN in a row (the ceiling in between is the old one; > 5 s => SoftIdx). */
        if (InterlockedIncrement(&gTsBadRun) >= TSENS_BAD_RUN && gE2On != 0) PepFailSafe(FS_TSENS);
        return;
    }
    InterlockedExchange(&gTsBadRun, 0);
    InterlockedExchange(&gTlast, t);
    InterlockedExchange(&gTlastOld, told);
    PepMaxL(&gTmaxDC, t);
    gThermOkTime = (LONG64)KeQueryInterruptTime();
    if (gThrAccTick != gTick) {                                /* band accounting - once per tick */
        gThrAccTick = gTick;
        gThrTBand[PepThrBand((int)t)]++;
    }

    if (gE2On == 0) return;
    first = (gThrStepTick != gTick);
    gThrStepTick = gTick;
    if (gThrMode == 0) {
        PepThrLegacy(t);
    } else if (first) {
        PepThrTick(t);
    }
    if (first) {
        BOOLEAN capped = FALSE;
        for (d = 0; d < EPSS_DOMAINS; d++) capped = capped || (gDom[d].Cap != PEP_NO_CAP);
        if (capped) gThrCapS++;
        if (gThrState == 2) gThrHardS++;
    }
}

/* LMh: last pair (+0x320, +0x20 L) and divergence from LUT[+0x320].L (R1 and LUT required). */
static VOID PepLmh(VOID)
{
    ULONG d;

    if ((gModeEff & PM_R1) == 0) return;
    for (d = 0; d < EPSS_DOMAINS; d++) {
        PEP_DOM *D = &gDom[d];
        ULONG req, l;
        if (D->Ro == NULL || !D->Enabled) continue;
        PepReadR1(d);
        req = D->Perf;
        l = D->State & 0xFFUL;
        InterlockedExchange(&D->LmhReq, (LONG)req);
        InterlockedExchange(&D->LmhL, (LONG)l);
        /* 3.0.0.18: seconds at the REAL LUT row - the largest i with L[i] <= L after LMh (expected table). Bits 15:8
         * of +0x20 (on 3.0.0.16: D0 idx 13 at L=79 = row 14) are only compared - Pep_D*_ResIdxMis. */
        if (D->Rows > 0 && D->Rows <= EPSS_ROWS_MAX && l >= EPSS_L_MIN) {
            ULONG ri = D->Rows - 1;
            while (ri > 0 && D->L[ri] > l) ri--;
            gResS[d][ri]++;
            if (((D->State >> 8) & 0xFFUL) != ri) gResMis[d]++;
        }
        if (D->LutMatch && req < D->Rows && D->Src[req] != 0 && l < D->L[req]) {
            InterlockedIncrement(&gLmhDiffCnt);
            PepMaxL(&gLmhMaxDiff, (LONG)(D->L[req] - l));
        }
    }
}

/* ------------------------------------------------------------------ hardware initialization (INIT, PASSIVE) */

/* ------------------------------------------------------------------ safeguard: Parameters registry (PASSIVE) */

/* Write a value to Services\elishpep\Parameters and ZwFlushKey immediately (before the action itself).
 * AllowPend (3.0.0.11, K-2): only TRUE allows a "deferred" write (see below). Such calls (both in DriverEntry):
 * Attempt E1 (PepStageBeginEx(PM_E1, TRUE)) and, since 3.0.0.13, E2_Arm=2 in a boot with Arm=1 (PepArmEntry; the frequency is held by the barrier
 * gArmDurable). All the others, including TryIdx/OkIdx/Attempt-Done E2/ArmOk, are fail-closed on any error. */
static NTSTATUS PepParamPutEx(_In_ PCWSTR Name, _In_ ULONG Type, _In_reads_bytes_(Len) const VOID *Buf, _In_ ULONG Len,
                              _In_ BOOLEAN AllowPend)
{
    WDFKEY key;
    UNICODE_STRING n;
    NTSTATUS st;

    st = WdfDriverOpenParametersRegistryKey(WdfGetDriver(), KEY_READ | KEY_WRITE, WDF_NO_OBJECT_ATTRIBUTES, &key);
    if (NT_SUCCESS(st)) {
        RtlInitUnicodeString(&n, Name);
        st = WdfRegistryAssignValue(key, &n, Type, Len, (PVOID)Buf);
        if (NT_SUCCESS(st)) {
            st = ZwFlushKey(WdfRegistryWdmGetHandle(key));
            /* 3.0.0.10: before registry initialization (smss) the hive is not yet bound to a file, ZwFlushKey gives
             * STATUS_REGISTRY_IO_FAILED although the value is already in the in-memory hive (on 3.0.0.8 hardware the early flush
             * then dropped it). Only with AllowPend, only in DriverEntry and only this code => "deferred": the stage is not
             * disabled, the timer flushes later. Otherwise (any error without AllowPend, another code, outside DriverEntry) =>
             * fail-closed. */
            if (st == STATUS_REGISTRY_IO_FAILED && gInEntry && AllowPend) {
                InterlockedIncrement(&gStageWrPend);
                gStageWrPendSt = st;
                st = STATUS_SUCCESS;
            }
        }
        WdfRegistryClose(key);
    }
    if (gInEntry) gEarlyFlush = TRUE;                        /* K-1: ZwFlushKey may not have reached disk before smss - the timer repeats */
    if (!NT_SUCCESS(st)) {
        InterlockedIncrement(&gStageWrErr);
        InterlockedExchange(&gStageWrLast, (LONG)st);
    }
    PepTouch();
    return st;
}

/* ZwFlushKey on Parameters only (timer, before PepDelayS, after DriverEntry writes). */
static NTSTATUS PepParamFlush(VOID)
{
    WDFKEY key;
    NTSTATUS st;

    st = WdfDriverOpenParametersRegistryKey(WdfGetDriver(), KEY_READ | KEY_WRITE, WDF_NO_OBJECT_ATTRIBUTES, &key);
    if (NT_SUCCESS(st)) {
        st = ZwFlushKey(WdfRegistryWdmGetHandle(key));
        WdfRegistryClose(key);
    }
    return st;
}

/* No deferral: any error (and REGISTRY_IO_FAILED in DriverEntry) => error. */
static NTSTATUS PepParamPut(_In_ PCWSTR Name, _In_ ULONG Type, _In_reads_bytes_(Len) const VOID *Buf, _In_ ULONG Len)
{
    return PepParamPutEx(Name, Type, Buf, Len, FALSE);
}

static NTSTATUS PepParamPutU(_In_ PCWSTR Name, _In_ ULONG V)
{
    return PepParamPut(Name, REG_DWORD, &V, sizeof(V));
}

/* Before the first dangerous step of a stage. FALSE => stage disabled (Attempt could not be written - we do not proceed without protection).
 * AllowPend - only for Attempt E1 in DriverEntry; R1/R2/E2 - always FALSE. */
static BOOLEAN PepStageBeginEx(_In_ ULONG Bit, _In_ BOOLEAN AllowPend)
{
    ULONG v;

    if ((gModeEff & Bit) == 0) return FALSE;
    if ((gStageDone & Bit) != 0) return TRUE;               /* already Done: Attempt is not written again */
    v = gStageAttempt | Bit;
    if (!NT_SUCCESS(PepParamPutEx(L"Stage_Attempt", REG_DWORD, &v, sizeof(v), AllowPend))) {
        gModeEff &= ~Bit;
        gSkipMask |= Bit;
        gSkipReason |= Bit << 16;
        InterlockedExchange(&gFlushNow, 1);
        return FALSE;
    }
    gStageAttempt = v;
    return TRUE;
}

static BOOLEAN PepStageBegin(_In_ ULONG Bit)
{
    return PepStageBeginEx(Bit, FALSE);
}

static VOID PepStageEnd(_In_ ULONG Bit)
{
    ULONG v;

    if ((gStageDone & Bit) != 0) return;
    v = gStageDone | Bit;
    if (NT_SUCCESS(PepParamPut(L"Stage_Done", REG_DWORD, &v, sizeof(v)))) gStageDone = v;
}

/* Start (DriverEntry, before any MMIO/PoFx): Attempt=1 and Done=0 => the stage and its dependents are skipped. */
static VOID PepStageCheck(VOID)
{
    ULONG want = gModeEff & PEP_STAGE_MASK;
    ULONG direct, dep = 0;

    gStagePend = gStageAttempt & ~gStageDone & PEP_STAGE_MASK;
    direct = want & gStagePend;
    if ((want & PM_E2) != 0 && (gStagePend & PM_E2_NEED) != 0 && (direct & PM_E2) == 0) dep |= PM_E2;
    gSkipMask |= direct | dep;
    gSkipReason |= direct | (dep << 8);
    gModeEff &= ~(direct | dep);
    if (gSkipMask != 0) InterlockedExchange(&gFlushNow, 1);
}

/* E2 depends on R1, R2, E1: if one drops out, E2 does too. */
static VOID PepStageDeps(VOID)
{
    if ((gModeEff & PM_E2) != 0 && (gModeEff & PM_E2_NEED) != PM_E2_NEED) {
        gModeEff &= ~PM_E2;
        gSkipMask |= PM_E2;
        gSkipReason |= PM_E2 << 8;
        InterlockedExchange(&gFlushNow, 1);
    }
}

/* 3.0.0.13 (Z1): after gE2On=1 at least one PERF_SET (0x0D/0x2B) arrived from the kernel (callback counter, not the timer's). */
static BOOLEAN PepPerfSetSinceOn(VOID)
{
    LONG s0 = InterlockedCompareExchange(&gPerfSetOn0, 0, 0);
    return (s0 >= 0 && InterlockedCompareExchange(&gPerfSetCnt, 0, 0) != s0);
}

/* 3.0.0.12: ArmOk=1 will not happen this boot (PASSIVE, timer). Code in gArmSkip (if still 0) and in E2_ArmWhy: if
 * PepArmWhyTick already wrote it - we overwrite, otherwise it writes gArmSkip itself. */
static VOID PepArmOkRefuse(_In_ ULONG Code)
{
    gArmOkNo = Code;
    if (gArmSkip == 0) gArmSkip = Code;
    if (gArmWhyWr) (VOID)PepParamPutU(L"E2_ArmWhy", PepArmWhyVal());   /* 3.0.0.17 (Z3): with priority 14 */
    InterlockedExchange(&gFlushNow, 1);
}

/* Timer (PASSIVE): Done for E1/E2 and confirmation of E2_OkIdx. */
static VOID PepStageTick(VOID)
{
    LONG64 now = (LONG64)KeQueryInterruptTime();
    ULONG d;

    if ((gModeEff & PM_E1) != 0 && gPpmWanted && NT_SUCCESS(gPpmStatus) && gFailSafe == 0 &&
        (gStageDone & PM_E1) == 0 && now - gE1Time >= PEP_CONFIRM_100NS) {
        PepStageEnd(PM_E1);
    }

    /* S-1: Arm=1 only from the timer of a boot that did NOT advertise. ArmOk is cleared BEFORE Arm=1. */
    if (gE2Req && gArm == 0 && gHwDone && gDeferStop == 0 && gFailSafe == 0 &&
        (gStageDone & PM_E2_NEED) == PM_E2_NEED &&
        (gStageAttempt & ~gStageDone & (PM_E2 | PM_E2_NEED)) == 0 &&
        now - gHwTime >= PEP_CONFIRM_100NS) {
        if ((gArmOk == 0 || NT_SUCCESS(PepParamPutU(L"E2_ArmOk", 0))) && NT_SUCCESS(PepParamPutU(L"E2_Arm", 1))) {
            gArmOk = 0;
            gArm = 1;
            gArmAct |= 1;
        } else {
            gArm = 0xFFFFFFFFUL;                                 /* no more attempts this boot */
        }
        InterlockedExchange(&gFlushNow, 1);
    }
    /* S-1: an advertisement that lived >= 60 s without FailSafe => ArmOk=1. 3.0.0.12: only if after ON at least one
     * CPU QUERY_CAPABILITIES returned perf=TRUE (gCapsPerfT0), E2 started this boot (gE2On, i.e. after
     * PepDeferredInit/E2Init - also with PepDelayS > 60) and E2 is Done; 60 s - from the latest of Arm=2, the first perf=TRUE
     * and E2Init. Otherwise ArmOk is not written (latch gArmOkNo, reason in E2_ArmWhy 8/9/10). */
    /* 3.0.0.13 (Z1): and only if after gE2On the kernel sent PERF_SET (PepPerfSetSinceOn; the timer's PepApplyDomain is not
     * counted). None within 60 s of base => refusal 11. */
    if (gE2Adv == PEP_ADV_ON && gArmOk != 1 && gArmT2 != 0 && gArmOkNo == 0) {
        LONG64 tc = InterlockedCompareExchange64(&gCapsPerfT0, 0, 0);
        LONG64 base = gArmT2;
        if (tc > base) base = tc;
        if (gE2Time > base) base = gE2Time;
        if (gFailSafe != 0) {
            PepArmOkRefuse(9);
        } else if (gHwDone && gE2On == 0) {
            PepArmOkRefuse(10);
        } else if (gHwDone && tc == 0 && now - gArmT2 >= PEP_CONFIRM_100NS) {
            PepArmOkRefuse(8);
        } else if (tc != 0 && gE2On != 0 && !PepPerfSetSinceOn() && now - base >= PEP_CONFIRM_100NS) {
            PepArmOkRefuse(11);
        } else if (tc != 0 && gE2On != 0 && (gStageDone & PM_E2) != 0 && PepPerfSetSinceOn()) {
            if (now - base >= PEP_CONFIRM_100NS) {
                if (NT_SUCCESS(PepParamPutU(L"E2_ArmOk", 1))) {
                    gArmOk = 1;
                    gArmAct |= 8;
                } else {
                    gArmT2 = 0;
                }
                InterlockedExchange(&gFlushNow, 1);
            }
        }
    }

    if (gE2On == 0 || gFailSafe != 0) return;
    if ((gStageDone & PM_E2) == 0 && now - gE2Time >= PEP_CONFIRM_100NS && gPerfWrites > 0 && PepPerfSetSinceOn()) {
        PepStageEnd(PM_E2);                                   /* 3.0.0.13 (Z1): only with PERF_SET from the kernel after gE2On */
    }

    for (d = 0; d < EPSS_DOMAINS; d++) {
        PEP_DOM *D = &gDom[d];
        ULONG t = gTryIdx[d];
        if ((gTryPend & (1UL << d)) == 0 || t >= D->Rows) continue;
        if (D->Perf == t) gTryRunS[d]++;                      /* +0x320 of this tick (PepLmh) */
        if ((D->State & 0xFFUL) >= D->L[t]) {
            gTryRealS[d]++;                                   /* real frequency (+0x20 L) >= LUT[TryIdx] */
        } else if (D->Perf == t) {
            gTryLmhS[d]++;                                    /* TryIdx was requested, but LMh holds it lower */
            if (gTryLmhS[d] >= PEP_CONFIRM_S && gTryRealS[d] < PEP_CONFIRM_S) gLmhBlock |= 1UL << d;
        }
        if (gTryRealS[d] >= PEP_CONFIRM_S) {                 /* 3.0.0.7: OkIdx only by real frequency */
            UCHAR ok[EPSS_DOMAINS];
            ULONG k;
            for (k = 0; k < EPSS_DOMAINS; k++) ok[k] = gOkIdx[k];
            ok[d] = (UCHAR)t;
            if (NT_SUCCESS(PepParamPut(L"E2_OkIdx", REG_BINARY, ok, sizeof(ok)))) {
                gOkIdx[d] = (UCHAR)t;
                gOkPresent = TRUE;
                gTryPend &= ~(1UL << d);
                gOkConfirmed |= 1UL << d;
                gLmhBlock &= ~(1UL << d);
            }
        }
    }
}

/* 3.0.0.12: ms from DriverEntry to the first CPU QUERY_CAPABILITIES with perf=TRUE; 0xFFFFFFFF - none. */
static ULONG PepCapsPerfMs(VOID)
{
    LONG64 t = InterlockedCompareExchange64(&gCapsPerfT0, 0, 0);
    return (t == 0) ? 0xFFFFFFFFUL : (ULONG)((t - gDrvStart) / 10000);
}

/* 3.0.0.11: ms from DriverEntry to the first QUERY_CAPABILITIES for a CPU; 0xFFFFFFFF - none. */
static ULONG PepCapsMs(VOID)
{
    LONG64 t = gCapsT0;
    return (t == 0) ? 0xFFFFFFFFUL : (ULONG)((t - gDrvStart) / 10000);
}

/* 3.0.0.13: Arm=2 of this boot is guaranteed on disk (frequency barrier open). */
static VOID PepArmSetDurable(VOID)
{
    gArmDurable = TRUE;
    gArmT2 = (LONG64)KeQueryInterruptTime();
    gArmDurMs = (ULONG)((gArmT2 - gDrvStart) / 10000);
    gArmAct |= 0x40;
}

/* 3.0.0.13 (DriverEntry, boot with Arm=1, BEFORE PoFxRegisterPluginEx; decision: window K-1 only for advertising).
 * Arm=2 via PepParamPutEx(AllowPend=TRUE): deferred only on REGISTRY_IO_FAILED and gInEntry (like Attempt E1).
 * Success (or deferred) => ON: P-states are advertised already at QUERY_CAPABILITIES in PoFxRegisterPluginEx. This does NOT open the
 * frequency: E2Init only after gArmDurable (at once if the flush succeeded here; otherwise PepArmGate). Any other error =>
 * OFF, ArmSkip=3, E2 disabled. */
static VOID PepArmEntry(VOID)
{
    ULONG v = 2;
    LONG pend0 = InterlockedCompareExchange(&gStageWrPend, 0, 0);

    if (gFailSafe != 0) {
        gArmSkip = 7;
        gArmEntrySt = STATUS_UNSUCCESSFUL;
    } else {
        gArmEntrySt = PepParamPutEx(L"E2_Arm", REG_DWORD, &v, sizeof(v), TRUE);
        if (!NT_SUCCESS(gArmEntrySt) && gArmSkip == 0) gArmSkip = 3;
    }
    if (!NT_SUCCESS(gArmEntrySt)) {
        InterlockedExchange(&gE2Adv, PEP_ADV_OFF);
        gModeEff &= ~PM_E2;
        gSkipMask |= PM_E2;
        gSkipReason |= 0x80UL << 24;
        InterlockedExchange(&gFlushNow, 1);
        return;
    }
    gArm = 2;
    gArmAct |= 2;
    gArmEntryPend = (InterlockedCompareExchange(&gStageWrPend, 0, 0) != pend0);
    gArmGateMs = (ULONG)(((LONG64)KeQueryInterruptTime() - gDrvStart) / 10000);
    if (!gArmEntryPend) PepArmSetDurable();                  /* the flush in DriverEntry really succeeded */
}

/* 3.0.0.13: pinning Arm=2 for a boot with Arm=1 (timer, PASSIVE, every tick until PepDelayS, until durable):
 *     1) ZwFlushKey(Parameters) must succeed - the hive is already written to media, and the deferred Arm=2 went with it;
 *     2) Arm=2 + ZwFlushKey once more without AllowPend (write path check); success => gArmDurable.
 * On failure nothing changes, retry on the next tick. Not durable before PepDeferredInit => E2 of this boot is disabled
 * (ArmSkip=13). Arm is NOT returned to 1: P-states are already advertised, so Arm=2 must be on disk (the safe side). */
static VOID PepArmGate(VOID)
{
    NTSTATUS st;

    if (!gArmCand || gArmDurable || gHwDone || gArm != 2) return;
    st = PepParamFlush();
    gArmProbeN++;
    gArmProbeSt = st;
    if (!NT_SUCCESS(st)) return;                             /* before smss: IO_FAILED */
    if (!NT_SUCCESS(PepParamPutU(L"E2_Arm", 2))) return;
    PepArmSetDurable();
    InterlockedExchange(&gFlushNow, 1);
}

/* 3.0.0.13: E2_ArmWhy value: gArmSkip code; if there is none - 12 (Z2, diagnostics), otherwise 0.
 * 3.0.0.17 (Z3): 14 (Mhz scale not strictly increasing => P-states are not advertised in any boot) - highest priority. */
static ULONG PepArmWhyVal(VOID)
{
    if (gArmWhy14) return 14UL;
    return (gArmSkip != 0) ? gArmSkip : (gArmWhy12 ? 12UL : 0UL);
}

/* 3.0.0.11: durable reason in Parameters (E2 requested): E2_ArmWhy = gArmSkip (0 = advertised or not via Arm),
 * E2_ArmCapsMs, E2_ArmGateMs (3.0.0.13: + E2_ArmDurMs). Once per boot, after PepDeferredInit. */
static VOID PepArmWhyTick(VOID)
{
    if (!gE2Req || !gHwDone || gArmWhyWr) return;
    gArmWhyWr = TRUE;
    (VOID)PepParamPutU(L"E2_ArmWhy", PepArmWhyVal());
    (VOID)PepParamPutU(L"E2_ArmCapsMs", PepCapsMs());
    (VOID)PepParamPutU(L"E2_ArmGateMs", gArmGateMs);
    (VOID)PepParamPutU(L"E2_ArmDurMs", gArmDurMs);
}

/* 3.0.0.13 (Z2, diagnostics only, logic unchanged): perf=TRUE was given to the kernel, but E2 is not Done - E2_ArmWhy=12 if
 * there is no other code (gArmSkip == 0). Timer: after PepArmWhyTick and >= 2*60 s from the later of the first perf=TRUE and
 * E2Init; D0Exit (AtExit): at once. If E2 later became Done - E2_ArmWhy returns to gArmSkip. PASSIVE. */
static VOID PepArmWhy12(_In_ BOOLEAN AtExit)
{
    LONG64 tc = InterlockedCompareExchange64(&gCapsPerfT0, 0, 0);
    LONG64 base = tc;

    if (!gE2Req || tc == 0) return;
    if ((gStageDone & PM_E2) != 0) {
        if (gArmWhy12) {
            gArmWhy12 = FALSE;
            (VOID)PepParamPutU(L"E2_ArmWhy", PepArmWhyVal());
        }
        return;
    }
    if (gArmWhy12 || gArmSkip != 0) return;
    if (!AtExit) {
        if (!gArmWhyWr) return;
        if (gE2Time > base) base = gE2Time;
        if ((LONG64)KeQueryInterruptTime() - base < 2 * PEP_CONFIRM_100NS) return;
    }
    gArmWhy12 = TRUE;
    (VOID)PepParamPutU(L"E2_ArmWhy", PepArmWhyVal());
}

/* P.2: removing mappings (PASSIVE). First NULL, then MmUnmapIoSpace. */
static VOID PepUnmap(_Inout_ PUCHAR *Pp)
{
    PUCHAR p = *Pp;
    *Pp = NULL;
    KeMemoryBarrier();
    if (p != NULL) MmUnmapIoSpace(p, EPSS_MAP_SIZE);
}

static VOID PepUnmapRw(VOID)
{
    ULONG d;
    for (d = 0; d < EPSS_DOMAINS; d++) {
        if (gDom[d].Rw != NULL) {
            PepUnmap(&gDom[d].Rw);
            gMapMask &= ~(1UL << (8 + d));
        }
    }
}

/* Z2: Rw is kept if a PPM callback may have been registered (the PEP is not unregistered) or fail-safe did not wait for
 * writes (FS_SPIN) - otherwise a write into an unmapped mapping = BSOD. Ro/TSENS are used only by the timer/initialization. */
static VOID PepUnmapAll(VOID)
{
    ULONG d;
    if (!gPpmWanted && (gFailSafe & (LONG)FS_SPIN) == 0) PepUnmapRw();
    /* 3.0.0.17: the Ro published for 0x0A (gFbRo) is never unmapped - a PPM callback may read it at any time */
    for (d = 0; d < EPSS_DOMAINS; d++) {
        if (gFbRo[d] == NULL) PepUnmap(&gDom[d].Ro);
    }
    for (d = 0; d < TSENS_COUNT; d++) PepUnmap(&gTs[d]);
}

static PUCHAR PepMap(_In_ ULONG64 Phys, _In_ BOOLEAN Write, _Out_ PBOOLEAN Fallback)
{
    PHYSICAL_ADDRESS pa;
    PVOID p;

    *Fallback = FALSE;
    pa.QuadPart = (LONGLONG)Phys;
    if (Write) return (PUCHAR)MmMapIoSpaceEx(pa, EPSS_MAP_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    p = MmMapIoSpaceEx(pa, EPSS_MAP_SIZE, PAGE_READONLY | PAGE_NOCACHE);
    if (p == NULL) {                                          /* if READONLY is not accepted - RW, but we write only via Rw */
        p = MmMapIoSpaceEx(pa, EPSS_MAP_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
        *Fallback = (p != NULL);
    }
    return (PUCHAR)p;
}

/* LUT check: enable=1, number of rows (up to the first repeated frequency, as in Linux) = 17/18/21,
 * effective L strictly increasing and within 15..170, src=0 only in row 0. LutErr = code<<8 | row. */
static VOID PepCheckLut(_In_ ULONG Dom)
{
    PEP_DOM *D = &gDom[Dom];
    ULONG i, rows = 0, prevKhz = 0, prevL = 0;

    D->LutOk = FALSE;
    if (!D->Enabled) { D->LutErr = 0x100; return; }
    for (i = 0; i < EPSS_ROWS_MAX; i++) {
        ULONG raw = D->Lut[i];
        ULONG src = raw >> 30;
        ULONG l = raw & 0xFFUL;
        ULONG khz = (src != 0) ? l * EPSS_XO_KHZ : EPSS_SRC0_KHZ;
        if (i > 0 && khz == prevKhz) { rows = i; break; }
        prevKhz = khz;
        D->RSrc[i] = (UCHAR)src;
        D->RL[i] = (UCHAR)((src != 0) ? l : EPSS_SRC0_L);
    }
    D->RowsRead = rows;
    if (rows == 0) { D->LutErr = 0x600; return; }
    if (rows != gDomRowsExp[Dom]) { D->LutErr = 0x200 | rows; return; }
    for (i = 0; i < rows; i++) {
        ULONG l = D->RL[i];
        if (l < EPSS_L_MIN || l > EPSS_L_MAX) { D->LutErr = 0x300 | i; return; }
        if (i > 0 && l <= prevL) { D->LutErr = 0x400 | i; return; }
        if (i > 0 && D->RSrc[i] == 0) { D->LutErr = 0x500 | i; return; }
        prevL = l;
    }
    D->LutErr = 0;
    D->LutOk = TRUE;
    /* Match with the expected table (from which capabilities were advertised to the kernel): number of rows, L and "src=0" in each row. */
    D->LutMatch = (rows == D->Rows);
    for (i = 0; i < rows && D->LutMatch; i++) {
        if (D->RL[i] != D->L[i] || ((D->RSrc[i] == 0) != (D->Src[i] == 0))) {
            D->LutMatch = FALSE;
            D->LutErr = 0x700 | i;                            /* LUT is valid, but differs from the expected one */
        }
    }
}

/* DriverEntry (no MMIO): expected table, MaxIdx ceiling (PepMaxIdx, Rows-1, unfinished attempt TryIdx > OkIdx). */
static VOID PepExpInit(VOID)
{
    ULONG d, i;

    for (d = 0; d < EPSS_DOMAINS; d++) {
        PEP_DOM *D = &gDom[d];
        D->Rows = gDomRowsExp[d];
        for (i = 0; i < D->Rows; i++) {
            D->L[i] = gExpL[d][i];
            D->Src[i] = (UCHAR)((d == 0 && i == 0) ? 0 : 1);
            D->Mhz[i] = (D->Src[i] == 0) ? EPSS_SRC0_KHZ / 1000 : (D->L[i] * EPSS_XO_KHZ) / 1000;
        }
        gFbMaxL[d] = D->L[D->Rows - 1];                       /* 3.0.0.17: upper bound of L for 0x0A (94/126/166) */
        D->MaxIdx = gMaxIdxPar[d];
        if (D->MaxIdx > D->Rows - 1) D->MaxIdx = D->Rows - 1;
        if (gTryPresent && gOkPresent && gTryIdx[d] > gOkIdx[d] && D->MaxIdx > gOkIdx[d]) D->MaxIdx = gOkIdx[d];
        D->SoftIdx = 0;
        D->Cap = PEP_NO_CAP;
        D->LastIdx = -1;
        gCapMin[d] = (ULONG)PEP_NO_CAP;                        /* 3.0.0.18 */
    }
    for (i = 0; i < PEP_CPUS; i++) gCpuWant[i] = -1;
    PepThrInit(&gThr);                                         /* 3.0.0.18: all ceilings PEPTHR_NOCAP */
}

_Use_decl_annotations_
static VOID PepHwInit(VOID)
{
    ULONG d, i, ts;
    BOOLEAN fb, r2begun = FALSE;
    UCHAR ok[EPSS_DOMAINS];

    for (d = 0; d < EPSS_DOMAINS; d++) {
        gDom[d].LastIdx = -1;
        gDom[d].Cap = PEP_NO_CAP;
    }
    PepThrInit(&gThr);                                         /* 3.0.0.18: limiter state matches Cap = NO_CAP */
    /* Safeguard: Attempt - BEFORE the first EPSS MMIO read. The first pass (+0x0 and, if R1, the rest of R1) belongs to R1;
     * without R1 it (+0x0) is already an R2 step. */
    if ((gModeEff & PM_R1) != 0) (VOID)PepStageBegin(PM_R1);
    if ((gModeEff & PM_R1) == 0 && (gModeEff & PM_R2) != 0) r2begun = PepStageBegin(PM_R2);
    if ((gModeEff & (PM_R1 | PM_R2)) == 0) return;

    /* Pass 1: enable (+0x0) and R1 (+0x20/+0x320/+0xb0). */
    for (d = 0; d < EPSS_DOMAINS; d++) {
        PEP_DOM *D = &gDom[d];
        D->Ro = PepMap(gEpssPhys[d], FALSE, &fb);
        if (D->Ro == NULL) continue;
        gMapMask |= 1UL << d;
        if (fb) gMapRoFallback |= 1UL << d;

        D->En = PepRd(D->Ro, EPSS_ENABLE);
        D->Enabled = ((D->En & 1UL) != 0);
        if (!D->Enabled) {                                    /* domain disabled - nothing more is read */
            PepUnmap(&D->Ro);
            gMapMask &= ~(1UL << d);
            gMapRoFallback &= ~(1UL << d);
            continue;
        }

        if (gModeEff & PM_R1) {
            D->Dcvs = PepRd(D->Ro, EPSS_DCVS);
            D->PerCore = ((D->Dcvs & 1UL) != 0);
            D->State = PepRd(D->Ro, EPSS_STATE);
            D->Perf = PepRd(D->Ro, EPSS_PERF);
            D->Safe[0] = D->Perf;                             /* SAFE index: before any write of ours */
            for (i = 1; i < 4; i++) D->Safe[i] = D->Perf;
            if (D->PerCore) {
                for (i = 1; i < gDomCpus[d]; i++) D->Safe[i] = PepRd(D->Ro, EPSS_PERF + 4 * i);
            }
        }
    }
    if ((gModeEff & PM_R1) != 0) {
        PepStageEnd(PM_R1);                                   /* full read of the 3 domains done */
        /* 3.0.0.17: for 0x0A - the safe frequency (Z1), then the mapping itself (full barrier); only domains with
         * enable=1 (disabled ones were already unmapped above, before publication). After this Ro of the domain is not unmapped. */
        for (d = 0; d < EPSS_DOMAINS; d++) {
            PEP_DOM *D = &gDom[d];
            if (D->Ro == NULL || !D->Enabled) continue;
            if (D->Safe[0] < D->Rows) InterlockedExchange(&gFbSafeMhz[d], (LONG)D->Mhz[D->Safe[0]]);
            (VOID)InterlockedExchangePointer((PVOID volatile *)&gFbRo[d], D->Ro);
        }
        if (!gOkPresent) {                                    /* E2_OkIdx initially = safe (UEFI) indexes */
            for (d = 0; d < EPSS_DOMAINS; d++) ok[d] = (UCHAR)((gDom[d].Safe[0] > 0xFF) ? 0xFF : gDom[d].Safe[0]);
            if (NT_SUCCESS(PepParamPut(L"E2_OkIdx", REG_BINARY, ok, sizeof(ok)))) {
                for (d = 0; d < EPSS_DOMAINS; d++) gOkIdx[d] = ok[d];
                gOkPresent = TRUE;
            }
        }
    }

    /* Pass 2: R2 (LUT/VLUT, TSENS). */
    if ((gModeEff & PM_R2) == 0) return;
    if (!r2begun && !PepStageBegin(PM_R2)) return;           /* Attempt R2 - BEFORE the first LUT read */
    for (d = 0; d < EPSS_DOMAINS; d++) {
        PEP_DOM *D = &gDom[d];
        if (D->Ro == NULL || !D->Enabled) {
            if (!D->Enabled) D->LutErr = 0x100;
            continue;
        }
        for (i = 0; i < EPSS_ROWS_MAX; i++) {
            D->Lut[i] = PepRd(D->Ro, EPSS_LUT + 4 * i);
            D->Vlut[i] = PepRd(D->Ro, EPSS_VLUT + 4 * i);
        }
        PepCheckLut(d);
    }
    for (ts = 0; ts < TSENS_COUNT; ts++) {
        gTs[ts] = PepMap(gTsPhys[ts], FALSE, &fb);
        if (gTs[ts] != NULL) {
            gMapMask |= 1UL << (4 + ts);
            if (fb) gMapRoFallback |= 1UL << (4 + ts);
        }
    }
}

/* E2: all checks BEFORE advertising P-states. Any failure => fail-safe (nothing written yet) and no E2. */
_Use_decl_annotations_
static VOID PepE2Init(VOID)
{
    ULONG d, i;
    LONG t = 0, t2 = 0;
    BOOLEAN fb;

    /* 3.0.0.7: called from the PASSIVE timer after PepDelayS (not from DriverEntry). */
    if (gFailSafe != 0 || !gPpmWanted || gE2Adv != PEP_ADV_ON) return;
    if (gArmCand && !gArmDurable) return;                     /* 3.0.0.13: hard barrier - Arm=2 not yet on disk */
    for (d = 0; d < EPSS_DOMAINS; d++) {
        PEP_DOM *D = &gDom[d];
        if (!D->LutOk || !D->LutMatch) { PepFailSafe(FS_LUT); return; }   /* and a disabled domain (LutErr 0x100) */
        if (D->Ro == NULL) { PepFailSafe(FS_MAP); return; }
        for (i = 0; i < gDomCpus[d]; i++) {
            if (D->Safe[D->PerCore ? i : 0] >= D->Rows) { PepFailSafe(FS_LUT); return; }
        }
    }

    for (i = 0; i < TSENS_BAD_RUN; i++) {                     /* up to 3 attempts with a 1 ms pause */
        if (PepTsSample(&t, &t2, FALSE)) break;
        InterlockedIncrement(&gTsBad);
        KeStallExecutionProcessor(1000);
    }
    if (i >= TSENS_BAD_RUN) {
        PepFailSafe(FS_TSENS);
        return;
    }

    /* Safeguard per index (before PoFx): an attempt without confirmation (TryIdx > OkIdx) => ceiling = OkIdx; a new attempt
     * (PepMaxIdx > OkIdx) => first write TryIdx + flush. The driver never clears TryIdx itself. */
    {
        UCHAR tr[EPSS_DOMAINS];
        BOOLEAN wr = FALSE;
        ULONG newTry = 0;
        for (d = 0; d < EPSS_DOMAINS; d++) {
            PEP_DOM *D = &gDom[d];
            ULONG ok = gOkPresent ? gOkIdx[d] : D->Safe[0];
            if (ok > D->Rows - 1) ok = D->Rows - 1;
            gOkIdx[d] = (UCHAR)ok;
            tr[d] = gTryPresent ? gTryIdx[d] : (UCHAR)ok;
            if (gTryPresent && gTryIdx[d] > ok) {
                if (D->MaxIdx > ok) D->MaxIdx = ok;
                gE2Fallback |= 1UL << d;
                gE2FbReason |= 1UL << d;
            } else if (D->MaxIdx > ok) {
                tr[d] = (UCHAR)D->MaxIdx;
                newTry |= 1UL << d;
                wr = TRUE;
            }
        }
        if (wr) {
            if (NT_SUCCESS(PepParamPut(L"E2_TryIdx", REG_BINARY, tr, sizeof(tr)))) {
                for (d = 0; d < EPSS_DOMAINS; d++) gTryIdx[d] = tr[d];
                gTryPresent = TRUE;
                gTryPend = newTry;
            } else {                                          /* the attempt was not written => we do not try */
                for (d = 0; d < EPSS_DOMAINS; d++) {
                    if ((newTry & (1UL << d)) == 0) continue;
                    gDom[d].MaxIdx = gOkIdx[d];
                    gE2Fallback |= 1UL << d;
                    gE2FbReason |= 1UL << (8 + d);
                }
            }
        }
        if (!gOkPresent) {
            if (NT_SUCCESS(PepParamPut(L"E2_OkIdx", REG_BINARY, gOkIdx, sizeof(gOkIdx)))) gOkPresent = TRUE;
        }
    }
    for (d = 0; d < EPSS_DOMAINS; d++) {
        PEP_DOM *D = &gDom[d];
        D->SoftIdx = (D->MaxIdx >= 2) ? D->MaxIdx - 2 : 0;    /* P.5 */
        if (D->Safe[0] < D->SoftIdx) D->SoftIdx = D->Safe[0];
    }
    if (!PepStageBegin(PM_E2)) {                              /* Attempt E2 - BEFORE the first possible +0x320 write */
        gTryPend = 0;
        return;
    }
    for (d = 0; d < EPSS_DOMAINS; d++) {
        PEP_DOM *D = &gDom[d];
        D->Rw = PepMap(gEpssPhys[d], TRUE, &fb);
        if (D->Rw == NULL) {
            PepUnmapRw();
            PepFailSafe(FS_MAP);
            return;
        }
        gMapMask |= 1UL << (8 + d);
    }
    gThermOkTime = (LONG64)KeQueryInterruptTime();
    InterlockedExchange(&gTsBadRun, 0);
    gE2Time = (LONG64)KeQueryInterruptTime();
    InterlockedExchange(&gE2On, 1);
    PepStampOnce(&gTsE2On);                                   /* 3.0.0.14: diagnostics only */
    /* 3.0.0.13 (Z1): snapshot AFTER gE2On=1 (full barriers) => any PERF_SET that increments the counter entered the callback
     * when gE2On was already visible. */
    InterlockedExchange(&gPerfSetOn0, InterlockedCompareExchange(&gPerfSetCnt, 0, 0));
    PepThermal();                                              /* first thermal ceiling */
}

/* ------------------------------------------------------------------ registry diagnostics (PASSIVE) */

static VOID PutU(_In_ WDFKEY Key, _In_ PCWSTR Name, _In_ ULONG Val)
{
    UNICODE_STRING n;
    RtlInitUnicodeString(&n, Name);
    (VOID)WdfRegistryAssignULong(Key, &n, Val);
}

static VOID PutB(_In_ WDFKEY Key, _In_ PCWSTR Name, _In_reads_bytes_(Len) const VOID *Buf, _In_ ULONG Len)
{
    UNICODE_STRING n;
    RtlInitUnicodeString(&n, Name);
    (VOID)WdfRegistryAssignValue(Key, &n, REG_BINARY, Len, (PVOID)Buf);
}

/* 3.0.0.14: REG_QWORD (UTC stamps). */
static VOID PutQ(_In_ WDFKEY Key, _In_ PCWSTR Name, _In_ LONG64 Val)
{
    UNICODE_STRING n;
    ULONG64 v = (ULONG64)Val;
    RtlInitUnicodeString(&n, Name);
    (VOID)WdfRegistryAssignValue(Key, &n, REG_QWORD, sizeof(v), &v);
}

/* "Pep_D" + digit + Suffix */
static VOID PutUD(_In_ WDFKEY Key, _In_ ULONG Dom, _In_ PCWSTR Suffix, _In_ ULONG Val)
{
    WCHAR b[40];
    ULONG i = 0, j = 0;
    static const WCHAR pre[] = L"Pep_D";
    for (j = 0; pre[j] != 0; j++) b[i++] = pre[j];
    b[i++] = (WCHAR)(L'0' + (Dom % 10));
    for (j = 0; Suffix[j] != 0 && i < ARRAYSIZE(b) - 1; j++) b[i++] = Suffix[j];
    b[i] = 0;
    PutU(Key, b, Val);
}

static VOID PutBD(_In_ WDFKEY Key, _In_ ULONG Dom, _In_ PCWSTR Suffix, _In_reads_bytes_(Len) const VOID *Buf, _In_ ULONG Len)
{
    WCHAR b[40];
    ULONG i = 0, j = 0;
    UNICODE_STRING n;
    static const WCHAR pre[] = L"Pep_D";
    for (j = 0; pre[j] != 0; j++) b[i++] = pre[j];
    b[i++] = (WCHAR)(L'0' + (Dom % 10));
    for (j = 0; Suffix[j] != 0 && i < ARRAYSIZE(b) - 1; j++) b[i++] = Suffix[j];
    b[i] = 0;
    RtlInitUnicodeString(&n, b);
    (VOID)WdfRegistryAssignValue(Key, &n, REG_BINARY, Len, (PVOID)Buf);
}

/* 3.0.0.15: "Pep_Unk" + digit + Suffix */
static VOID PepUnkName(_Out_writes_(Cch) WCHAR *b, _In_ ULONG Cch, _In_ ULONG Slot, _In_ PCWSTR Suffix)
{
    ULONG i = 0, j;
    static const WCHAR pre[] = L"Pep_Unk";
    for (j = 0; pre[j] != 0 && i < Cch - 2; j++) b[i++] = pre[j];
    b[i++] = (WCHAR)(L'0' + (Slot % 10));
    for (j = 0; Suffix[j] != 0 && i < Cch - 1; j++) b[i++] = Suffix[j];
    b[i] = 0;
}

static VOID PepUnkFlush(_In_ WDFKEY Key)
{
    WCHAR b[40];
    ULONG s, used = 0;
    UCHAR data[PEP_UNK_BYTES];

    for (s = 0; s < PEP_UNK_SLOTS; s++) {
        const PEP_UNK *u = &gUnk[s];
        if (InterlockedCompareExchange((volatile LONG *)&u->Ready, 0, 0) == 0) continue;
        used++;
        RtlCopyMemory(data, u->Data, sizeof(data));
        PepUnkName(b, ARRAYSIZE(b), s, L"_Id");    PutU(Key, b, (ULONG)u->Id);
        PepUnkName(b, ARRAYSIZE(b), s, L"_Cpu");   PutU(Key, b, (ULONG)u->Cpu);
        PepUnkName(b, ARRAYSIZE(b), s, L"_Irql");  PutU(Key, b, u->Irql);
        PepUnkName(b, ARRAYSIZE(b), s, L"_Ts");    PutQ(Key, b, u->Ts);
        PepUnkName(b, ARRAYSIZE(b), s, L"_Data");  PutB(Key, b, data, sizeof(data));
        PepUnkName(b, ARRAYSIZE(b), s, L"_Cnt");   PutU(Key, b, (ULONG)InterlockedCompareExchange((volatile LONG *)&u->Cnt, 0, 0));
        PepUnkName(b, ARRAYSIZE(b), s, L"_Len");   PutU(Key, b, u->Len);
        PepUnkName(b, ARRAYSIZE(b), s, L"_Flags"); PutU(Key, b, u->Flags);
        PepUnkName(b, ARRAYSIZE(b), s, L"_Ptr");   PutQ(Key, b, (LONG64)u->Ptr);
    }
    PutU(Key, L"Pep_UnkN", used);
    PutU(Key, L"Pep_UnkDrop", (ULONG)gUnkDrop);
}

static VOID PutS(_In_ WDFKEY Key, _In_ PCWSTR Name, _In_reads_(PEP_STR_CCH + 1) const WCHAR *Src)
{
    WCHAR tmp[PEP_STR_CCH + 1];
    UNICODE_STRING n, v;
    KIRQL irql;
    ULONG i;

    KeAcquireSpinLock(&gLock, &irql);
    for (i = 0; i < PEP_STR_CCH; i++) tmp[i] = Src[i];
    KeReleaseSpinLock(&gLock, irql);
    tmp[PEP_STR_CCH] = 0;

    RtlInitUnicodeString(&n, Name);
    RtlInitUnicodeString(&v, tmp);
    (VOID)WdfRegistryAssignUnicodeString(Key, &n, &v);
}

static const struct { UCHAR Id; PCWSTR Name; } gCntNames[] = {
    { PEP_DPM_PREPARE_DEVICE,                         L"Pep_N01_Prepare" },
    { PEP_DPM_ABANDON_DEVICE,                         L"Pep_N02_Abandon" },
    { PEP_DPM_REGISTER_DEVICE,                        L"Pep_N03_Register" },
    { PEP_DPM_UNREGISTER_DEVICE,                      L"Pep_N04_Unregister" },
    { PEP_DPM_DEVICE_POWER_STATE,                     L"Pep_N05_DState" },
    { 0x07,                                           L"Pep_N07_CompActiveOld" },
    { PEP_DPM_WORK,                                   L"Pep_N0D_Work" },
    { PEP_DPM_POWER_CONTROL_REQUEST,                  L"Pep_N0E_PwrCtlReq" },
    { PEP_DPM_POWER_CONTROL_COMPLETE,                 L"Pep_N0F_PwrCtlCpl" },
    { PEP_DPM_SYSTEM_LATENCY_UPDATE,                  L"Pep_N10_Latency" },
    { PEP_DPM_DEVICE_STARTED,                         L"Pep_N12_Started" },
    { PEP_DPM_NOTIFY_COMPONENT_IDLE_STATE,            L"Pep_N13_IdleState" },
    { PEP_DPM_REGISTER_DEBUGGER,                      L"Pep_N15_Debugger" },
    { PEP_DPM_LOW_POWER_EPOCH_LEGACY,                 L"Pep_N18_LowPwrEpoch" },
    { PEP_DPM_REGISTER_CRASHDUMP_DEVICE,              L"Pep_N19_Crashdump" },
    { PEP_DPM_DEVICE_IDLE_CONSTRAINTS,                L"Pep_N1A_DevConstr" },
    { PEP_DPM_COMPONENT_IDLE_CONSTRAINTS,             L"Pep_N1B_CompConstr" },
    { PEP_DPM_QUERY_COMPONENT_PERF_CAPABILTIES,       L"Pep_N1C_PerfCaps" },
    { PEP_DPM_QUERY_COMPONENT_PERF_SET,               L"Pep_N1D_PerfSet" },
    { PEP_DPM_QUERY_COMPONENT_PERF_SET_NAME,          L"Pep_N1E_PerfSetName" },
    { PEP_DPM_QUERY_COMPONENT_PERF_STATES,            L"Pep_N1F_PerfStates" },
    { PEP_DPM_REGISTER_COMPONENT_PERF_STATES,         L"Pep_N20_PerfRegister" },
    { PEP_DPM_REQUEST_COMPONENT_PERF_STATE,           L"Pep_N21_PerfRequest" },
    { PEP_DPM_QUERY_CURRENT_COMPONENT_PERF_STATE,     L"Pep_N22_PerfCurrent" },
    { PEP_DPM_QUERY_DEBUGGER_TRANSITION_REQUIREMENTS, L"Pep_N23_DbgTrans" },
    { PEP_DPM_QUERY_SOC_SUBSYSTEM_COUNT,              L"Pep_N24_SocCount" },
};

static const PCWSTR gSeenPrepNames[PEP_SEEN] = {
    L"Pep_SeenPrep0", L"Pep_SeenPrep1", L"Pep_SeenPrep2", L"Pep_SeenPrep3", L"Pep_SeenPrep4", L"Pep_SeenPrep5" };
static const PCWSTR gSeenRegNames[PEP_SEEN] = {
    L"Pep_SeenReg0", L"Pep_SeenReg1", L"Pep_SeenReg2", L"Pep_SeenReg3", L"Pep_SeenReg4", L"Pep_SeenReg5" };
static const PCWSTR gWatchNames[PEP_WATCH] = { L"Pep_Watch0", L"Pep_Watch1", L"Pep_Watch2", L"Pep_Watch3" };

/* 3.0.0.17: sum of a field (by offset in PEP_FBPC) over all 0x0A slots (PASSIVE; plain volatile reads). */
static ULONG PepFbSum(_In_ SIZE_T Off)
{
    ULONG i, sum = 0;
    for (i = 0; i < PEP_FB_SLOTS; i++) sum += (ULONG)*(volatile LONG *)((PUCHAR)&gFbPc[i] + Off);
    return sum;
}

static ULONG PepFbMaxIrql(VOID)
{
    ULONG i, m = 0;
    for (i = 0; i < PEP_FB_SLOTS; i++) {
        if ((ULONG)gFbPc[i].MaxIrql > m) m = (ULONG)gFbPc[i].MaxIrql;
    }
    return m;
}

/* 3.0.0.17: 0x0A to the registry. The 3.0.0.16 names (Pep_FbReadOk/Rej/MaxIrql) are the same, now per-CPU sums. */
static VOID PepFbFlush(_In_ WDFKEY Key)
{
    ULONG i, k, src[PEP_FB_NSRC], last[PEP_FB_SLOTS], ok[PEP_FB_SLOTS], ro = 0, sm[EPSS_DOMAINS];

    for (k = 0; k < PEP_FB_NSRC; k++) src[k] = 0;
    for (i = 0; i < PEP_FB_SLOTS; i++) {
        for (k = 0; k < PEP_FB_NSRC; k++) src[k] += (ULONG)gFbPc[i].Src[k];
        last[i] = (ULONG)gFbPc[i].Last;
        ok[i] = (ULONG)gFbPc[i].Ok;
    }
    for (i = 0; i < EPSS_DOMAINS; i++) {
        if (gFbRo[i] != NULL) ro |= 1UL << i;
        sm[i] = (ULONG)gFbSafeMhz[i];
    }
    PutU(Key, L"Pep_FbReadOk", PepFbSum(FIELD_OFFSET(PEP_FBPC, Ok)));
    PutU(Key, L"Pep_FbReadRej", PepFbSum(FIELD_OFFSET(PEP_FBPC, Rej)));
    PutU(Key, L"Pep_FbReadMaxIrql", PepFbMaxIrql());
    PutB(Key, L"Pep_FbSrc", src, sizeof(src));                  /* 4 DWORDs: TRUE by source: Nominal, LastIdx, MMIO, Safe */
    PutU(Key, L"Pep_FbMmioBad", PepFbSum(FIELD_OFFSET(PEP_FBPC, Bad)));
    PutU(Key, L"Pep_FbClamp", PepFbSum(FIELD_OFFSET(PEP_FBPC, Clamp)));
    PutU(Key, L"Pep_FbThr", PepFbSum(FIELD_OFFSET(PEP_FBPC, Thr)));
    PutB(Key, L"Pep_FbCpuLast", last, sizeof(last));            /* 9 DWORDs (cpu0..7, [8] - not our CPU): (src << 20) | MHz */
    PutB(Key, L"Pep_FbCpuOk", ok, sizeof(ok));                  /* 9 DWORDs: TRUE per CPU */
    PutU(Key, L"Pep_FbRoMask", ro);                             /* domain bit: mapping for 0x0A published */
    PutB(Key, L"Pep_FbSafeMhz", sm, sizeof(sm));                /* 3 DWORDs: Mhz[Safe[0]] (0 - unknown) */
}

/* 3.0.0.18: summary of the current boot. */
static VOID PepSumFill(_Out_ PEP_SUM *S)
{
    ULONG d;

    RtlZeroMemory(S, sizeof(*S));
    S->Ver = PEP_SUM_VER;
    S->Size = sizeof(*S);
    S->Build = PEP_BUILD;
    S->BootSeq = gBootSeq;
    S->UpS = PepNowMs() / 1000UL;
    S->Clean = (ULONG)gClean;
    S->TmaxDC = gTmaxDC;
    S->Tlast = gTlast;
    S->ThrSoftCnt = (ULONG)gThrSoftCnt;
    S->ThrHardCnt = (ULONG)gThrHardCnt;
    S->ThrRev = gThr.Rev;
    S->ThrCapS = gThrCapS;
    S->ThrHardS = gThrHardS;
    S->LmhDiffCnt = (ULONG)gLmhDiffCnt;
    S->LmhMaxDiff = (ULONG)gLmhMaxDiff;
    S->FbThr = PepFbSum(FIELD_OFFSET(PEP_FBPC, Thr));
    S->FailSafe = (ULONG)gFailSafe;
    S->FailSrc = (ULONG)gFailSrc;
    S->SysStateCnt = (ULONG)gSysStateCnt;
    for (d = 0; d < PEPTHR_BANDS; d++) S->TBand[d] = gThrTBand[d];
    for (d = 0; d < EPSS_DOMAINS; d++) {
        ULONG mx = gDom[d].MaxIdx;
        S->CapMin[d] = gCapMin[d];
        S->ResTop[d] = (mx < EPSS_ROWS_MAX) ? gResS[d][mx] : 0;
        S->CapDn[d] = gCapDn[d];
        S->CapUp[d] = gCapUp[d];
    }
    S->ThrMode = gThrMode;
    S->E2Was = (gTsE2On != 0) ? 1UL : 0UL;
    S->TsXBad = (ULONG)gTsXBad;
    S->TsBad = (ULONG)gTsBad;
    S->FailMs = (ULONG)gFailMs;
}

static VOID PepSumFlush(_In_ WDFKEY Key)
{
    PEP_SUM sum;

    PepSumFill(&sum);
    PepMaxL(&gTmaxEver, gTmaxDC);
    PutB(Key, L"Pep_Sum", &sum, sizeof(sum));
    PutU(Key, L"Pep_BootSeq", gBootSeq);
    PutU(Key, L"Pep_TmaxEver", (ULONG)gTmaxEver);
    PutU(Key, L"Pep_Clean", (ULONG)gClean);
    PutU(Key, L"Pep_RotSt", gRotSt);
    PutU(Key, L"Pep_D0EntryN", (ULONG)gD0EntryN);
    PutU(Key, L"Pep_D0ExitN", (ULONG)gD0ExitN);
    PutU(Key, L"Pep_NoMmio", (ULONG)gNoMmio);
}

static VOID PepFlushLocked(_In_ WDFDEVICE Device, _In_ BOOLEAN ZwFlush);

/* 3.0.0.19 (review item 6): the timer, D0Exit and IRP_MJ_SHUTDOWN write Device Parameters in turn (PASSIVE, WDFWAITLOCK). */
static VOID PepFlush(_In_ WDFDEVICE Device, _In_ BOOLEAN ZwFlush)
{
    WDFWAITLOCK lk = gFlushLock;
    if (lk != NULL) WdfWaitLockAcquire(lk, NULL);
    PepFlushLocked(Device, ZwFlush);
    if (lk != NULL) WdfWaitLockRelease(lk);
}

static VOID PepFlushLocked(_In_ WDFDEVICE Device, _In_ BOOLEAN ZwFlush)
{
    WDFKEY key;
    ULONG i, known = 0, total = 0, active = 0, ppmTotal = 0;
    ULONG want[PEP_CPUS], cnt[PEP_NCNT];

    if (!NT_SUCCESS(WdfDeviceOpenRegistryKey(Device, PLUGPLAY_REGKEY_DEVICE, KEY_SET_VALUE,
                                             WDF_NO_OBJECT_ATTRIBUTES, &key))) return;

    PutU(key, L"Pep_Ver", PEP_VER);
    PutU(key, L"Pep_Build", PEP_BUILD);
    PutU(key, L"Pep_Ms", PepNowMs());
    PutU(key, L"Pep_Mode", gModeEff);                           /* EFFECTIVE mode */
    PutU(key, L"Pep_ModeRaw", gMode);
    PutU(key, L"Pep_ModeSrc", gModeSrc);
    PutU(key, L"Pep_ModeNextRaw", gModeNextRaw);
    PutU(key, L"Pep_ModeE2Raw", gModeE2Raw);
    PutU(key, L"Pep_ModePepRaw", gModePepRaw);
    PutU(key, L"Pep_E2Ignored", gE2Ignored);
    PutU(key, L"Pep_E2On", (ULONG)gE2On);
    PutU(key, L"Pep_Discrete", gDiscrete);
    PutU(key, L"Pep_MaxIdx", ((ULONG)gMaxIdxPar[2] << 16) | ((ULONG)gMaxIdxPar[1] << 8) | gMaxIdxPar[0]);
    PutU(key, L"Pep_MaxIdxRaw", gMaxIdxRaw);
    PutU(key, L"Pep_TempSoft", gTempSoft);
    PutU(key, L"Pep_TempHard", gTempHard);
    /* 3.0.0.18: effective limiter parameters, boot summary, rotation */
    PutU(key, L"Pep_ThrMode", gThrMode);
    PutU(key, L"Pep_ThrModeRaw", gThrModeRaw);
    PutU(key, L"Pep_TempHyst", gTempHyst);
    PutU(key, L"Pep_TempMid", gTempMid);
    PutU(key, L"Pep_TempHigh", gTempHigh);
    PutU(key, L"Pep_ThrHoldS", gThrHoldS);
    PutU(key, L"Pep_ThrUpS", gThrUpS);
    PutU(key, L"Pep_ThrFloor", ((ULONG)gThrFloorPar[2] << 16) | ((ULONG)gThrFloorPar[1] << 8) | gThrFloorPar[0]);
    PutU(key, L"Pep_ThrFloorRaw", gThrFloorRaw);
    PutU(key, L"Pep_TsSet", gTsSet);
    PepSumFlush(key);
    PutU(key, L"Pep_Pin", (ULONG)gPinStatus);
    PutU(key, L"Pep_Reg", (ULONG)gRegStatus);
    PutU(key, L"Pep_PpmReg", (ULONG)gPpmStatus);
    PutU(key, L"Pep_Plugin", (gKernelInfo.Plugin != NULL) ? 1UL : 0UL);
    PutU(key, L"Pep_ReqWorker", (gKernelInfo.RequestWorker != NULL) ? 1UL : 0UL);
    PutU(key, L"Pep_AllowExtra", gExtraCount);
    PutU(key, L"Pep_MaxIrql", (ULONG)gMaxIrql);

    PutU(key, L"Pep_FailSafe", (ULONG)gFailSafe);
    PutU(key, L"Pep_FailMs", (ULONG)gFailMs);
    PutU(key, L"Pep_FailSrc", (ULONG)gFailSrc);
    PutU(key, L"Pep_SysStateCnt", (ULONG)gSysStateCnt);
    PutU(key, L"Pep_E1DiagN", gE1DiagN);
    PutU(key, L"Pep_E1DiagSt", (ULONG)gE1DiagSt);
    PutU(key, L"Pep_WroteMask", (ULONG)gWroteMask);
    PutU(key, L"Pep_RestoreRetry", (ULONG)gRestoreRetry);
    PutU(key, L"Pep_RestorePost", (ULONG)gRestorePost);
    PutU(key, L"Pep_StageAttempt", gStageAttempt);
    PutU(key, L"Pep_StageDone", gStageDone);
    PutU(key, L"Pep_StagePend", gStagePend);
    PutU(key, L"Pep_SkipMask", gSkipMask);
    PutU(key, L"Pep_SkipReason", gSkipReason);
    PutU(key, L"Pep_StageWrErr", (ULONG)gStageWrErr);
    PutU(key, L"Pep_StageWrLast", (ULONG)gStageWrLast);
    PutU(key, L"Pep_E2TryIdx", gTryPresent ? (((ULONG)gTryIdx[2] << 16) | ((ULONG)gTryIdx[1] << 8) | gTryIdx[0]) : 0xFFFFFFFFUL);
    PutU(key, L"Pep_E2OkIdx", gOkPresent ? (((ULONG)gOkIdx[2] << 16) | ((ULONG)gOkIdx[1] << 8) | gOkIdx[0]) : 0xFFFFFFFFUL);
    PutU(key, L"Pep_E2Fallback", gE2Fallback);
    PutU(key, L"Pep_E2FbReason", gE2FbReason);
    PutU(key, L"Pep_E2TryPend", gTryPend);
    PutU(key, L"Pep_E2OkConfirmed", gOkConfirmed);
    PutU(key, L"Pep_E2LmhBlock", gLmhBlock);
    PutU(key, L"Pep_E2Adv", (ULONG)gE2Adv);
    PutU(key, L"Pep_DelayS", gDelayS);
    PutU(key, L"Pep_HwDone", gHwDone ? 1UL : 0UL);
    PutU(key, L"Pep_DeferStop", gDeferStop);
    PutU(key, L"Pep_E2Arm", gArm);
    PutU(key, L"Pep_E2ArmOk", gArmOk);
    PutU(key, L"Pep_E2ArmSkip", gArmSkip);
    PutU(key, L"Pep_E2ArmAct", gArmAct);
    PutU(key, L"Pep_E2ArmCand", gArmCand ? 1UL : 0UL);
    PutU(key, L"Pep_E2ArmProbeN", gArmProbeN);
    PutU(key, L"Pep_E2ArmProbeSt", (ULONG)gArmProbeSt);
    PutU(key, L"Pep_E2ArmGateMs", gArmGateMs);
    PutU(key, L"Pep_E2ArmCapsMs", PepCapsMs());
    PutU(key, L"Pep_E2ArmOkNo", gArmOkNo);
    PutU(key, L"Pep_E2CapsPerfMs", PepCapsPerfMs());
    PutU(key, L"Pep_E2ArmDurable", gArmDurable ? 1UL : 0UL);
    PutU(key, L"Pep_E2ArmDurMs", gArmDurMs);
    PutU(key, L"Pep_E2ArmEntrySt", (ULONG)gArmEntrySt);
    PutU(key, L"Pep_E2ArmEntryPend", gArmEntryPend ? 1UL : 0UL);
    PutU(key, L"Pep_E2PerfSetOn0", (ULONG)gPerfSetOn0);
    PutU(key, L"Pep_E2ArmWhy12", gArmWhy12 ? 1UL : 0UL);
    PutU(key, L"Pep_E2ArmWhy14", gArmWhy14 ? 1UL : 0UL);   /* 3.0.0.17 (Z3) */
    PutU(key, L"Pep_E2PreBarReq", (ULONG)gPreBarReq);
    PutU(key, L"Pep_E2PreBarLast", (ULONG)gPreBarLast);
    PutU(key, L"Pep_E2PreBarApplied", (ULONG)gPreBarApplied);
    PutU(key, L"Pep_E2PreBarAppIdx", (ULONG)gPreBarAppIdx);
    PutU(key, L"Pep_EarlyFlushN", gEarlyFlushN);
    PutU(key, L"Pep_EarlyFlushSt", (ULONG)gEarlyFlushSt);
    PutU(key, L"Pep_EarlyFlushOkMs", gEfOkMs);
    PutU(key, L"Pep_EarlyFlushFail", gEfFailN);
    PutU(key, L"Pep_StageWrPend", (ULONG)gStageWrPend);
    PutU(key, L"Pep_StageWrPendSt", (ULONG)gStageWrPendSt);
    PutU(key, L"Pep_StageTest", gStageTestSet ? gStageTest : 0xFFFFFFFFUL);
    PutU(key, L"Pep_StageTestIgn", gStageTestIgn);
    if (gStageTestSet && gStageTestIgn == 0) {
        PutU(key, L"Pep_FileOpenSt", (ULONG)gFileOpenSt);
        PutU(key, L"Pep_FileQuerySt", (ULONG)gFileQuerySt);
        PutU(key, L"Pep_FileRdSt", (ULONG)gFileRdSt);
        PutU(key, L"Pep_FileWrSt", (ULONG)gFileWrSt);
        PutU(key, L"Pep_FileFlSt", (ULONG)gFileFlSt);
        PutU(key, L"Pep_FileS0WrSt", (ULONG)gFileS0WrSt);
        PutU(key, L"Pep_FileS0FlSt", (ULONG)gFileS0FlSt);
        PutU(key, L"Pep_FileSeq", gFileSeq);
        PutU(key, L"Pep_FileErr", gFileErr);
        PutU(key, L"Pep_FileBootNo", gFileBootNo);
        PutU(key, L"Pep_FileSize", gFileSize);
        PutU(key, L"Pep_FileClosed", gFileClosed);
    }
    PutU(key, L"Pep_MapMask", gMapMask);
    PutU(key, L"Pep_MapRoFallback", gMapRoFallback);

    /* 3.0.0.14: kill-switch, advertised scale, dcvs_ctrl from DriverEntry, UTC stamps, 0x01 replies per CPU */
    PutU(key, L"Pep_Enable", gEnableRaw);
    PutU(key, L"Pep_EnableSt", (ULONG)gEnableSt);
    PutU(key, L"Pep_AdvTop", ((ULONG)gAdvTop[2] << 16) | ((ULONG)gAdvTop[1] << 8) | gAdvTop[0]);
    PutU(key, L"Pep_CoordKnown", gCoordKnown ? 1UL : 0UL);
    PutU(key, L"Pep_Coord", ((ULONG)gCoord[2] << 16) | ((ULONG)gCoord[1] << 8) | gCoord[0]);
    PutU(key, L"Pep_DcvsWhy", gDcvsWhy);
    PutB(key, L"Pep_DcvsEntry", gDcvsEntry, sizeof(gDcvsEntry));
    PutB(key, L"Pep_EnEntry", gEnEntry, sizeof(gEnEntry));
    PutQ(key, L"Pep_TsDrvEntry", gTsDrvEntry);
    PutQ(key, L"Pep_TsDevAdd", gTsDevAdd);
    PutQ(key, L"Pep_TsPofxPre", gTsPofxPre);
    PutQ(key, L"Pep_TsPofxPost", gTsPofxPost);
    PutQ(key, L"Pep_TsCaps", gTsCaps);
    PutQ(key, L"Pep_TsCapsPerf", gTsCapsPerf);
    PutQ(key, L"Pep_TsPerfCaps", gTsPerfCaps);
    PutQ(key, L"Pep_TsDiscStates", gTsDisc);
    PutQ(key, L"Pep_TsDomInfo", gTsDomInfo);
    PutQ(key, L"Pep_TsConstr", gTsConstr);
    PutQ(key, L"Pep_TsPerfSet", gTsPerfSet);
    PutQ(key, L"Pep_TsPerfSetState", gTsPerfSetState);
    PutQ(key, L"Pep_TsPerfCheck", gTsPerfCheck);
    PutQ(key, L"Pep_TsE2On", gTsE2On);
    {
        ULONG cc[PEP_CPUS], cn[PEP_CPUS];
        for (i = 0; i < PEP_CPUS; i++) {
            cc[i] = (ULONG)gCapsCpu[i];
            cn[i] = (ULONG)gCapsCpuN[i];
        }
        PutB(key, L"Pep_CapsCpu", cc, sizeof(cc));              /* 8 DWORD: 0x80000000 | perf<<8 | DiscreteCount */
        PutB(key, L"Pep_CapsCpuN", cn, sizeof(cn));             /* 8 DWORDs: number of 0x01 */
    }
    PutU(key, L"Pep_PerfCapsMask", (ULONG)gPerfCapsMask);
    PutU(key, L"Pep_DiscMask", (ULONG)gDiscMask);
    PutU(key, L"Pep_DomInfoMask", (ULONG)gDomInfoMask);
    PutU(key, L"Pep_ConstrMask", (ULONG)gConstrMask);
    PutU(key, L"Pep_DiscCntIn", (ULONG)gDiscCntIn);
    PutU(key, L"Pep_DiscCntBad", (ULONG)gDiscCntBad);
    /* 3.0.0.16: feedback counter (0x09/0x0A) and scale check */
    PutQ(key, L"Pep_TsFbQry", gTsFbQry);
    PutQ(key, L"Pep_TsFbRead", gTsFbRead);
    PutU(key, L"Pep_FbQryMask", (ULONG)gFbQryMask);
    PutU(key, L"Pep_FbQryRej", (ULONG)gFbQryRej);
    PutU(key, L"Pep_FbQryCntIn", (ULONG)gFbQryCntIn);
    PutU(key, L"Pep_FbQryRate", (ULONG)gFbQryRate);
    PepFbFlush(key);                                            /* 3.0.0.17: per-CPU 0x0A */
    PutU(key, L"Pep_FbReadLast", (ULONG)gFbReadLast);
    PutU(key, L"Pep_FbReadMask", (ULONG)gFbReadMask);
    PutU(key, L"Pep_MhzBad", gMhzBad);
    PutU(key, L"Pep_MhzBadAt", gMhzBadAt);
    PepUnkFlush(key);                                           /* 3.0.0.15 */

    /* R1 / R2 / LMh per domain */
    for (i = 0; i < EPSS_DOMAINS; i++) {
        const PEP_DOM *D = &gDom[i];
        PutUD(key, i, L"_En", D->En);
        if (gModeEff & PM_R1) {
            if (D->Rows > 0 && D->Rows <= EPSS_ROWS_MAX) PutBD(key, i, L"_ResS", gResS[i], D->Rows * sizeof(ULONG));
            PutUD(key, i, L"_ResIdxMis", gResMis[i]);
            PutUD(key, i, L"_Dcvs", D->Dcvs);
            PutUD(key, i, L"_State", D->State);
            PutUD(key, i, L"_Perf", D->Perf);
            PutUD(key, i, L"_Safe", D->Safe[0]);
            PutBD(key, i, L"_SafeCores", D->Safe, sizeof(D->Safe));
            PutUD(key, i, L"_LmhReq", (ULONG)D->LmhReq);
            PutUD(key, i, L"_LmhL", (ULONG)D->LmhL);
        }
        if (gModeEff & PM_R2) {
            PutBD(key, i, L"_Lut", D->Lut, sizeof(D->Lut));
            PutBD(key, i, L"_Vlut", D->Vlut, sizeof(D->Vlut));
            PutUD(key, i, L"_Rows", D->Rows);
            PutUD(key, i, L"_LutOk", D->LutOk ? 1UL : 0UL);
            PutUD(key, i, L"_LutMatch", D->LutMatch ? 1UL : 0UL);
            PutUD(key, i, L"_RowsRead", D->RowsRead);
            PutUD(key, i, L"_LutErr", D->LutErr);
        }
        if (gModeEff & PM_E2) {
            PutUD(key, i, L"_MaxIdxEff", D->MaxIdx);
            PutUD(key, i, L"_SoftIdx", D->SoftIdx);
            PutUD(key, i, L"_TryRunS", gTryRunS[i]);
            PutUD(key, i, L"_TryRealS", gTryRealS[i]);
            PutUD(key, i, L"_TryLmhS", gTryLmhS[i]);
            PutUD(key, i, L"_Cap", (ULONG)D->Cap);
            PutUD(key, i, L"_LastIdx", (ULONG)D->LastIdx);
            PutUD(key, i, L"_CapMin", gCapMin[i]);                /* 3.0.0.18; 255 - there was no ceiling */
            PutUD(key, i, L"_CapDn", gCapDn[i]);
            PutUD(key, i, L"_CapUp", gCapUp[i]);
            PutUD(key, i, L"_FloorEff", (gThrFloorPar[i] < D->MaxIdx) ? gThrFloorPar[i] : D->MaxIdx);
        }
    }
    if (gModeEff & PM_R1) {
        PutU(key, L"Pep_LmhDiffCnt", (ULONG)gLmhDiffCnt);
        PutU(key, L"Pep_LmhMaxDiff", (ULONG)gLmhMaxDiff);
    }
    if (gModeEff & PM_R2) {
        PutB(key, L"Pep_Ts0Raw", gTsRaw[0], sizeof(gTsRaw[0]));
        PutB(key, L"Pep_Ts1Raw", gTsRaw[1], sizeof(gTsRaw[1]));
        PutU(key, L"Pep_Tlast", (ULONG)gTlast);
        PutU(key, L"Pep_TmaxDC", (ULONG)gTmaxDC);
        PutU(key, L"Pep_TsBad", (ULONG)gTsBad);
        PutU(key, L"Pep_TsBadSensor", (ULONG)gTsBadSensor);
        PutU(key, L"Pep_ThrState", (ULONG)gThrState);
        PutU(key, L"Pep_ThrSoftCnt", (ULONG)gThrSoftCnt);
        PutU(key, L"Pep_ThrHardCnt", (ULONG)gThrHardCnt);
        PutU(key, L"Pep_ThermStale", (ULONG)gThermStale);
        PutU(key, L"Pep_TsBadRun", (ULONG)gTsBadRun);
        /* 3.0.0.18 */
        PutU(key, L"Pep_TlastOld", (ULONG)gTlastOld);
        PutU(key, L"Pep_TsXBad", (ULONG)gTsXBad);
        {
            ULONG td[EPSS_DOMAINS];
            for (i = 0; i < EPSS_DOMAINS; i++) td[i] = (ULONG)gTsDom[i];
            PutB(key, L"Pep_TsDom", td, sizeof(td));             /* 3 DWORD: silver, gold, prime */
        }
        PutU(key, L"Pep_ThrRev", gThr.Rev);
        PutU(key, L"Pep_ThrLatch", (ULONG)gThr.Latch);
        PutU(key, L"Pep_ThrCapS", gThrCapS);
        PutU(key, L"Pep_ThrHardS", gThrHardS);
        PutB(key, L"Pep_ThrTBand", gThrTBand, sizeof(gThrTBand));
        PutB(key, L"Pep_ThrRing", gRing, sizeof(gRing));
        PutU(key, L"Pep_ThrRingPos", gRingPos);
    }

    /* CPU / PPM */
    if (gModeEff & PM_E1) {
        PutU(key, L"Pep_CpuMask", (ULONG)gCpuMask);
        PutU(key, L"Pep_CpuRej", (ULONG)gCpuRej);
        PutU(key, L"Pep_CpuDup", (ULONG)gCpuDup);
        PutU(key, L"Pep_CpuRegComp", (ULONG)gCpuRegComp);
        for (i = 0; i < PEP_NCNT; i++) cnt[i] = (ULONG)gPpmCnt[i];
        cnt[PEP_NOTIFY_PPM_FEEDBACK_READ] += PepFbSum(FIELD_OFFSET(PEP_FBPC, Ok)) +
                                             PepFbSum(FIELD_OFFSET(PEP_FBPC, Rej));   /* 3.0.0.17: 0x0A - from per-CPU */
        for (i = 0; i < PEP_NCNT; i++) ppmTotal += cnt[i];
        PutB(key, L"Pep_PpmCnt", cnt, sizeof(cnt));             /* REG_BINARY: 64 DWORDs, index = notification ID */
        PutU(key, L"Pep_PpmTotal", ppmTotal + (ULONG)gPpmHigh);
        PutU(key, L"Pep_PpmHigh", (ULONG)gPpmHigh);
        PutU(key, L"Pep_PpmLastId", (ULONG)gPpmLastId);
        PutU(key, L"Pep_PpmMaxIrql", ((ULONG)gPpmMaxIrql > PepFbMaxIrql()) ? (ULONG)gPpmMaxIrql : PepFbMaxIrql());
        PutU(key, L"Pep_PpmNoDev", (ULONG)gPpmNoDev);
        PutU(key, L"Pep_CapsPerf", (ULONG)gCapsPerf);
        PutU(key, L"Pep_PerfSetCnt", (ULONG)gPerfSetCnt);
        PutU(key, L"Pep_PerfSetIrql", (ULONG)gPerfSetIrql);
        PutU(key, L"Pep_PerfWrites", (ULONG)gPerfWrites);
        PutU(key, L"Pep_PerfLastDes", (ULONG)gPerfLastDes);
        PutU(key, L"Pep_PerfLastMin", (ULONG)gPerfLastMin);
        PutU(key, L"Pep_PerfLastMax", (ULONG)gPerfLastMax);
        PutU(key, L"Pep_PerfLastIdx", (ULONG)gPerfLastIdx);
        PutU(key, L"Pep_PerfStateLast", (ULONG)gPerfStateLast);
        for (i = 0; i < PEP_CPUS; i++) want[i] = (ULONG)gCpuWant[i];
        PutB(key, L"Pep_CpuWant", want, sizeof(want));
    }

    /* v2 */
    PutU(key, L"Pep_PrepAcc", (ULONG)gPrepAcc);
    PutU(key, L"Pep_PrepRej", (ULONG)gPrepRej);
    PutU(key, L"Pep_DevAccepted", (ULONG)gDevAcc);
    PutU(key, L"Pep_DevRejected", (ULONG)gDevRej);
    PutU(key, L"Pep_NoSlot", (ULONG)gNoSlot);
    PutU(key, L"Pep_BadHandle", (ULONG)gBadHandle);
    PutU(key, L"Pep_NullData", (ULONG)gNullData);
    for (i = 0; i < PEP_MAX_DEV; i++) active += (gDev[i].InUse != 0) ? 1UL : 0UL;
    PutU(key, L"Pep_DevActive", active);

    PutU(key, L"Pep_RegComp", (ULONG)gRegComp);
    PutU(key, L"Pep_RegFlags", (ULONG)gRegFlags);
    PutU(key, L"Pep_RegFStates", (ULONG)gRegFStates);
    PutU(key, L"Pep_DState", (ULONG)gDState);
    PutU(key, L"Pep_DStateCpl", (ULONG)gDStateCpl);
    PutU(key, L"Pep_IdleLast", (ULONG)gIdleLast);

    PutU(key, L"Pep_PerfReg", (ULONG)gPerfReg);
    PutU(key, L"Pep_PerfRegDrv", (ULONG)gPerfRegDrv);
    PutU(key, L"Pep_PerfSets", (ULONG)gPerfSets);
    PutU(key, L"Pep_PerfStates0", (ULONG)gPerfStates0);
    PutU(key, L"Pep_PerfUnitType0", (ULONG)gPerfUnitType0);
    PutU(key, L"Pep_PerfReq", (ULONG)gPerfReq);
    PutU(key, L"Pep_PerfReqLast", (ULONG)gPerfReqLast);
    PutU(key, L"Pep_PerfQry", (ULONG)gPerfQry);
    PutU(key, L"Pep_PwrCtl", (ULONG)gPwrCtl);
    PutU(key, L"Pep_PwrCtlGuid", (ULONG)gPwrCtlGuid);

    for (i = 0; i < ARRAYSIZE(gCntNames); i++) {
        PutU(key, gCntNames[i].Name, (ULONG)gCnt[gCntNames[i].Id]);
        known += (ULONG)gCnt[gCntNames[i].Id];
    }
    for (i = 0; i < PEP_NCNT; i++) total += (ULONG)gCnt[i];
    PutU(key, L"Pep_N_Total", total + (ULONG)gCntHigh);
    PutU(key, L"Pep_N_Other", total - known + (ULONG)gCntHigh);
    PutU(key, L"Pep_N_LastHighId", (ULONG)gLastHighId);

    PutS(key, L"Pep_LastAcc", gLastAcc);
    PutS(key, L"Pep_LastRej", gLastRej);
    for (i = 0; i < PEP_SEEN; i++) {
        PutS(key, gSeenPrepNames[i], gSeenPrep[i]);
        PutS(key, gSeenRegNames[i], gSeenReg[i]);
    }
    for (i = 0; i < PEP_WATCH; i++) PutS(key, gWatchNames[i], gWatchId[i]);

    Se6Flush(key);                                              /* 3.0.0.19 */
    QcFlush(key);                                               /* 3.0.0.22 */
    RpFlush(key);                                               /* 3.0.0.25 */
    TscFlush(key);                                              /* 3.0.0.26 */
    EpsFlush(key);                                              /* 3.0.0.27 */

    if (ZwFlush) InterlockedExchange(&gSe6LastZwSt, (LONG)ZwFlushKey(WdfRegistryWdmGetHandle(key)));   /* 3.0.0.21 */
    WdfRegistryClose(key);
}

/* ------------------------------------------------------------------ E1 diagnostics in Parameters (PASSIVE) */

static VOID PepRegU(_In_ WDFKEY Key, _In_ PCWSTR Name, _In_ ULONG V, _Inout_ NTSTATUS *St)
{
    UNICODE_STRING n;
    NTSTATUS st;

    RtlInitUnicodeString(&n, Name);
    st = WdfRegistryAssignULong(Key, &n, V);
    if (!NT_SUCCESS(st) && NT_SUCCESS(*St)) *St = st;
}

/* All E1_Last* with one key open + one ZwFlushKey. Why: 1 = 60 s, 2 = 30 s, 3 = FailSafe/ENTER_SYSTEM_STATE change,
 * 4 = D0Exit. The first write in a boot increments E1_LastBoot. */
static VOID PepE1DiagWrite(_In_ ULONG Why)
{
    WDFKEY key;
    UNICODE_STRING n;
    NTSTATUS st, w = STATUS_SUCCESS;
    ULONG64 ids = 0;
    ULONG i, fs, fsMs, boot;
    LONG64 now = (LONG64)KeQueryInterruptTime();

    if (!gE1Diag || KeGetCurrentIrql() != PASSIVE_LEVEL) return;
    for (i = 0; i < PEP_NCNT && i < 64; i++) {
        if (gPpmCnt[i] != 0) ids |= 1ULL << i;
    }
    fs = (ULONG)gFailSafe;
    fsMs = PEP_ST_NONE_E1;
    if (fs != 0) {
        LONG64 ms = (LONG64)(ULONG)gFailMs - gDrvStart / 10000;
        fsMs = (ms < 0) ? 0UL : (ULONG)ms;
    }
    if (InterlockedCompareExchange(&gE1BootDone, 1, 0) == 0) gE1BootPrev++;
    boot = gE1BootPrev;

    st = WdfDriverOpenParametersRegistryKey(WdfGetDriver(), KEY_READ | KEY_WRITE, WDF_NO_OBJECT_ATTRIBUTES, &key);
    if (NT_SUCCESS(st)) {
        PepRegU(key, L"E1_LastBoot", boot, &w);
        PepRegU(key, L"E1_LastBuild", PEP_BUILD, &w);
        PepRegU(key, L"E1_LastMode", gModeEff, &w);
        PepRegU(key, L"E1_LastPinSt", (ULONG)gPinStatus, &w);
        PepRegU(key, L"E1_LastPpmSt", (ULONG)gPpmStatus, &w);
        PepRegU(key, L"E1_LastFbSt", (ULONG)gFbStatus, &w);   /* 0xFFFFFFFF - there was no DPM-only fallback */
        PepRegU(key, L"E1_LastFs", fs, &w);
        PepRegU(key, L"E1_LastFsMs", fsMs, &w);               /* ms from DriverEntry to the first FailSafe */
        PepRegU(key, L"E1_LastFsId", (ULONG)gFailSrc, &w);    /* 0x1xx PPM, 0x2xx DPM, 0 - not a callback */
        PepRegU(key, L"E1_LastUpS", (ULONG)(now / 10000000), &w);
        PepRegU(key, L"E1_LastDrvS", (ULONG)((now - gDrvStart) / 10000000), &w);
        PepRegU(key, L"E1_LastWhy", Why, &w);
        PepRegU(key, L"E1_LastSysSt", (ULONG)gSysStateCnt, &w);
        PepRegU(key, L"E1_LastSysIrql", (ULONG)gSysStateIrql, &w);
        PepRegU(key, L"E1_LastPpmHigh", (ULONG)gPpmHigh, &w);
        PepRegU(key, L"E1_LastStWrErr", (ULONG)gStageWrErr, &w);     /* failed Stage_x and E2_x writes (including Done E1) */
        PepRegU(key, L"E1_LastStWrSt", (ULONG)gStageWrLast, &w);
        PepRegU(key, L"E1_LastWrPend", (ULONG)gStageWrPend, &w);    /* DriverEntry writes deferred to the early flush */
        PepRegU(key, L"E1_LastEfMs", gEfOkMs, &w);                  /* first successful early flush, ms since DriverEntry */
        PepRegU(key, L"E1_LastEfFail", gEfFailN, &w);
        PepRegU(key, L"E1_LastDone", gStageDone, &w);
        PepRegU(key, L"E1_LastPpmIdle", (ULONG)(gPpmCnt[PEP_NOTIFY_PPM_IDLE_EXECUTE] + gPpmCnt[PEP_NOTIFY_PPM_IDLE_PRE_EXECUTE]), &w);
        RtlInitUnicodeString(&n, L"E1_LastPpmIds");             /* bit i = a PPM notification with ID i arrived (0x00..0x3F) */
        st = WdfRegistryAssignValue(key, &n, REG_QWORD, sizeof(ids), &ids);
        if (!NT_SUCCESS(st) && NT_SUCCESS(w)) w = st;
        st = ZwFlushKey(WdfRegistryWdmGetHandle(key));
        if (!NT_SUCCESS(st) && NT_SUCCESS(w)) w = st;
        WdfRegistryClose(key);
    } else {
        w = st;
    }
    gE1DiagSt = w;
    gE1DiagN++;
    gE1DiagLast = now;
    gE1DiagFs = fs;
    gE1DiagSys = (ULONG)gSysStateCnt;
}

/* Timer: first tick 60 s after DriverEntry, then every 30 s and on FailSafe / ENTER_SYSTEM_STATE change. */
static VOID PepE1DiagTick(VOID)
{
    LONG64 now = (LONG64)KeQueryInterruptTime();

    if (!gE1Diag || now - gDrvStart < PEP_CONFIRM_100NS) return;
    if (gE1BootDone == 0) {
        PepE1DiagWrite(1);
    } else if (InterlockedExchange(&gE1DiagNow, 0) != 0 || (ULONG)gFailSafe != gE1DiagFs ||
               (ULONG)gSysStateCnt != gE1DiagSys) {
        PepE1DiagWrite(3);
    } else if (now - gE1DiagLast >= (LONG64)((gProd != 0) ? gProdFlushMin * 60UL : 30UL) * 10 * 1000 * 1000) {
        PepE1DiagWrite(2);                                    /* 3.0.0.22: ProdProfile => once per ProdFlushMin min */
    }
}

/* ------------------------------------------------------------------ E1 file experiment (PASSIVE) */

static ULONG PepCrc32(_In_reads_bytes_(Len) const UCHAR *P, _In_ ULONG Len)
{
    ULONG crc = 0xFFFFFFFFUL, i, k;
    for (i = 0; i < Len; i++) {
        crc ^= P[i];
        for (k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320UL & (0UL - (crc & 1UL)));
    }
    return ~crc;
}

static VOID PepStgFill(_In_ ULONG Magic, _In_ ULONG Seq, _In_ ULONG S0, _In_ ULONG S1, _In_ ULONG S2, _In_ ULONG S3)
{
    PEP_STG_REC *r = (PEP_STG_REC *)gFileBuf;
    LARGE_INTEGER t;

    RtlZeroMemory(gFileBuf, PEP_STG_SECTOR);
    KeQuerySystemTimePrecise(&t);
    r->Magic = Magic;
    r->Ver = 1;
    r->BootNo = gFileBootNo;
    r->Seq = Seq;
    r->ITime = KeQueryInterruptTime();
    r->STime = (ULONG64)t.QuadPart;
    r->St[0] = S0;
    r->St[1] = S1;
    r->St[2] = S2;
    r->St[3] = S3;
    r->Build = PEP_BUILD;
    r->Crc = PepCrc32(gFileBuf, FIELD_OFFSET(PEP_STG_REC, Crc));
}

/* One aligned sector from gFileBuf + ZwFlushBuffersFile. Statuses go to gFileWrSt/gFileFlSt. */
static BOOLEAN PepStgWrite(_In_ ULONG Off)
{
    IO_STATUS_BLOCK io;
    LARGE_INTEGER off;
    NTSTATUS st;

    off.QuadPart = Off;
    st = ZwWriteFile(gFile, NULL, NULL, NULL, &io, gFileBuf, PEP_STG_SECTOR, &off, NULL);
    if (NT_SUCCESS(st) && io.Information != PEP_STG_SECTOR) st = STATUS_END_OF_FILE;
    gFileWrSt = st;
    if (!NT_SUCCESS(st)) {
        gFileErr++;
        return FALSE;
    }
    st = ZwFlushBuffersFile(gFile, &io);
    gFileFlSt = st;
    if (!NT_SUCCESS(st)) {
        gFileErr++;
        return FALSE;
    }
    return TRUE;
}

/* Call under gFileMx. */
static VOID PepStgCloseLocked(VOID)
{
    gFileLoop = FALSE;
    if (gFile != NULL) {
        (VOID)ZwClose(gFile);
        gFile = NULL;
        gFileClosed++;
    }
    if (gFileBuf != NULL) {
        ExFreePoolWithTag(gFileBuf, PEP_POOL_TAG);
        gFileBuf = NULL;
    }
}

static VOID PepStgClose(VOID)
{
    if (!gStageTestSet || gStageTestIgn != 0) return;
    (VOID)KeWaitForSingleObject(&gFileMx, Executive, KernelMode, FALSE, NULL);
    PepStgCloseLocked();
    (VOID)KeReleaseMutex(&gFileMx, FALSE);
}

/* 3.0.0.14: PepStgStart (opening the file in DriverEntry) removed - boot-start; the experiment is disabled (Pep_StageTestIgn=3). */

/* Timer: sector 1 once per second for 600 s from DriverEntry (seq 1..600), then close. */
static VOID PepStgTick(VOID)
{
    LONG prevWr, prevFl;

    if (!gFileLoop) return;
    (VOID)KeWaitForSingleObject(&gFileMx, Executive, KernelMode, FALSE, NULL);
    if (gFileLoop && gFile != NULL && gFileBuf != NULL) {
        if (gFileSeq < PEP_STG_SEQ_MAX &&
            (LONG64)KeQueryInterruptTime() - gDrvStart < (LONG64)PEP_STG_SEQ_MAX * 10 * 1000 * 1000) {
            prevWr = gFileWrSt;
            prevFl = gFileFlSt;
            PepStgFill(PEP_STG_MAGIC1, gFileSeq + 1, (ULONG)gFileS0WrSt, (ULONG)gFileS0FlSt, (ULONG)prevWr, (ULONG)prevFl);
            if (PepStgWrite(PEP_STG_SECTOR)) {
                gFileSeq++;
            } else if (gFileErr >= 10) {
                PepStgCloseLocked();                          /* do not torment the disk */
            }
            InterlockedExchange(&gDirty, 1);
        } else {
            PepStgCloseLocked();
        }
    }
    (VOID)KeReleaseMutex(&gFileMx, FALSE);
}

/* 3.0.0.7: deferred initialization (PASSIVE, timer, >= PepDelayS after DriverEntry - after registry initialization,
 * so Attempt + ZwFlushKey really reach the disk). Order of each stage: Attempt+flush -> (only on success) action -> Done+flush. */
static VOID PepDeferredInit(VOID)
{
    ULONG stop = (ULONG)gFailSafe & (FS_D0EXIT | FS_SYSSTATE | FS_UNLOAD);

    gHwTime = (LONG64)KeQueryInterruptTime();
    /* S-2: the system is already shutting down / sleeping / the driver is unloading => no MMIO, no Attempt R1/R2. */
    if (stop != 0) {
        ULONG hw = gModeEff & (PM_R1 | PM_R2);
        gDeferStop = stop;
        if (hw != 0) {
            gModeEff &= ~hw;
            gSkipMask |= hw;
            gSkipReason |= hw << 24;
        }
        PepStageDeps();
        InterlockedExchange(&gFlushNow, 1);
        return;
    }
    if ((gModeEff & (PM_R1 | PM_R2)) != 0) PepHwInit();       /* R1: Attempt -> EPSS -> Done; R2: Attempt -> LUT */
    if ((gModeEff & PM_R2) != 0) {
        PepThermal();                                          /* first TSENS read */
        PepStageEnd(PM_R2);                                    /* LUT + TSENS read and validated */
    }
    PepStageDeps();                                            /* R1/R2 dropped out => E2 too */
    /* 3.0.0.13: boot with Arm=1 - frequency barrier. Not ON (no PPM / Arm=2 write in DriverEntry failed) => no E2;
     * ON, but Arm=2 did not become durable by now (PepArmGate) => E2 of this boot is disabled (ArmSkip=13). PERF_SET afterwards
     * only replies: without gE2On and the RW mapping there is no write. */
    if (gArmCand) {
        if (gE2Adv != PEP_ADV_ON && gArmSkip == 0) gArmSkip = 7;
        if (gE2Adv == PEP_ADV_ON && !gArmDurable && gArmSkip == 0) gArmSkip = 13;
        if ((gE2Adv != PEP_ADV_ON || !gArmDurable) && (gModeEff & PM_E2) != 0) {
            gModeEff &= ~PM_E2;
            gSkipMask |= PM_E2;
            gSkipReason |= ((gE2Adv != PEP_ADV_ON) ? 0x01UL : 0x08UL) << 24;
        }
    }
    /* S-1: first advertisement (ArmOk != 1) - durable Arm=2 (registry already initialized) BEFORE E2Init. Failure => no E2.
     * 3.0.0.11: only a boot where the gate already wrote durable Arm=2 gets here; here - a retry and a fresh gArmT2.
     * 3.0.0.13: also runs with ArmSkip=13 (E2 already disabled) - just writes Arm=2 to disk once more (the safe side). */
    if (gE2Adv == PEP_ADV_ON && gArmOk != 1) {
        if (NT_SUCCESS(PepParamPutU(L"E2_Arm", 2))) {
            gArmT2 = (LONG64)KeQueryInterruptTime();
            gArmAct |= 4;
        } else if ((gModeEff & PM_E2) != 0) {
            gModeEff &= ~PM_E2;
            gSkipMask |= PM_E2;
            gSkipReason |= 0x80UL << 24;
            gArmSkip = 3;
        }
    }
    if ((gModeEff & PM_E2) != 0) PepE2Init();                 /* TryIdx+flush -> Attempt E2+flush -> RW-map -> gE2On */
    InterlockedExchange(&gFlushNow, 1);
}

_Use_decl_annotations_
VOID PepEvtTimer(WDFTIMER Timer)
{
    /* PASSIVE_LEVEL (timer ExecutionLevel); one-shot, we re-arm ourselves. */
    BOOLEAN hw = ((gModeEff & (PM_R1 | PM_R2)) != 0);
    BOOLEAN zw, ring, now;
    ULONG d;
    KIRQL old;

    gTick++;
    Se6Tick();                                                 /* 3.0.0.19: Se6_Tries increment => durable */
    QcTick((WDFDEVICE)WdfTimerGetParentObject(Timer));         /* 3.0.0.22: on-the-fly parameters, WLAN_EN, 4a0, UAR7 */
    RpTick();                                                  /* 3.0.0.25: RpmhMode=0 => immediate exit */
    PepStgTick();
    PepE1DiagTick();
    PepArmGate();                                              /* 3.0.0.11 (K-2): only a boot with Arm=1, until PepDelayS */
    /* K-1: Parameters writes from DriverEntry (Attempt E1, Arm=2) may not have reached disk - flush every tick until PepDelayS. */
    /* until PepDelayS, and if no early flush has succeeded yet - also afterwards, until one does */
    if (gEarlyFlush && (!gHwDone || gEfOkMs == 0xFFFFFFFFUL)) {
        gEarlyFlushSt = PepParamFlush();
        gEarlyFlushN++;
        if (!NT_SUCCESS(gEarlyFlushSt)) {
            gEfFailN++;
        } else if (gEfOkMs == 0xFFFFFFFFUL) {
            gEfOkMs = (ULONG)(((LONG64)KeQueryInterruptTime() - gDrvStart) / 10000);
            InterlockedExchange(&gE1DiagNow, 1);              /* E1_LastEfMs - at once */
        }
    }
    if (!gHwDone && (LONG64)KeQueryInterruptTime() - gDrvStart >= (LONG64)gDelayS * 10 * 1000 * 1000) {
        gHwDone = TRUE;
        PepDeferredInit();
    }
    PepArmWhyTick();
    if (gHwDone) {                                             /* before this - no EPSS/TSENS MMIO at all */
        PepThermal();
        PepLmh();
        TscTick();                                             /* 3.0.0.26: TSENS cap ceiling BEFORE this tick's write */
        EpsTick();                                             /* 3.0.0.27: EpssMode=0 => immediate exit; writes only without E2 */
    }

    /* E2: every second we rewrite the target index with the current ceiling (the thermal ceiling takes effect at once, races are corrected).
     * K1(2): the write section is at DISPATCH_LEVEL - a fail-safe from <= DISPATCH on this CPU cannot interrupt it. */
    if (gE2On != 0) {
        KeRaiseIrql(DISPATCH_LEVEL, &old);
        InterlockedIncrement(&gInFlight);
        if (gFailSafe == 0) {
            for (d = 0; d < EPSS_DOMAINS; d++) PepApplyDomain(d, TRUE);   /* with a gFailSafe post-check */
            /* 3.0.0.13: the first tick after gE2On applied the last pre-barrier requests (already clamped by PepDomCap) */
            if (gPreBarAppIdx == -1 && gFailSafe == 0) {
                ULONG pk = 0;
                for (d = 0; d < EPSS_DOMAINS; d++) pk |= ((ULONG)gDom[d].LastIdx & 0xFFUL) << (8 * d);
                InterlockedExchange(&gPreBarAppIdx, (LONG)pk);
                if (InterlockedCompareExchange(&gPreBarReq, 0, 0) > 0) InterlockedExchange(&gPreBarApplied, 1);
            }
        }
        InterlockedDecrement(&gInFlight);
        KeLowerIrql(old);
    }
    TscVerify();                                               /* 3.0.0.26: +0x320 readback (read only) and rollback */

    PepStageTick();                                            /* Done E1/E2, E2_OkIdx confirmation (PASSIVE) */
    PepArmWhy12(FALSE);                                        /* 3.0.0.13 (Z2): diagnostics only */

    /* K1(3): after fail-safe PEP_RESTORE_RETRY more ticks idempotently rewrite the safe indexes (outside the section),
     * to close any race with a write that got in after the restore. */
    if (gFailSafe != 0 && gWroteMask != 0 && gRestoreRetry < PEP_RESTORE_RETRY) {
        for (d = 0; d < EPSS_DOMAINS; d++) {
            if ((gWroteMask & (1L << d)) != 0) PepHwRestore(d);
        }
        InterlockedIncrement(&gRestoreRetry);
    }

    now = (InterlockedExchange(&gFlushNow, 0) != 0);
    ring = (gSe6On != 0 && Se6RingDirty()) || QcRingsDirty();   /* 3.0.0.22: + Pcie_Ring / Uar7_Ring */
    if (gProd != 0) {
        /* 3.0.0.22 ProdProfile=1: Device Parameters only on event (gFlushNow) or once per ProdFlushMin min (with
         * ZwFlushKey then); new ring events - no more often than QC_PROD_RING_S; Se6RingZw has no effect; the first flush of a boot - at once. */
        ULONG since = gTick - gProdLastTick;
        BOOLEAN per = (gProdFlushN == 0) || (since >= gProdFlushMin * 60UL);
        zw = now || per;
        if (zw || (ring && since >= QC_PROD_RING_S)) {
            gProdLastTick = gTick;
            gProdFlushN++;
            (VOID)InterlockedExchange(&gDirty, 0);
            PepFlush((WDFDEVICE)WdfTimerGetParentObject(Timer), zw);
        }
    } else {
        zw = now || (hw && (gTick % PEP_ZWFLUSH_TICKS) == 0);
        /* 3.0.0.21: new events in the UAR7 ring => flush on this same tick (1 s); Se6RingZw=1 => also ZwFlushKey (while NoGate or the
         * first 600 s of the boot). */
        if ((gSe6On != 0 && Se6RingDirty()) && gSe6RingZw == 1 && !zw && (gSe6NoGate == 1 || PepNowMs() < 600000UL)) {
            zw = TRUE;
            InterlockedIncrement(&gSe6RingZwN);
        }
        if (zw || ring || ((gTick % PEP_FLUSH_TICKS) == 0 && (InterlockedExchange(&gDirty, 0) != 0 || hw))) {
            PepFlush((WDFDEVICE)WdfTimerGetParentObject(Timer), zw);
        }
    }
    (VOID)WdfTimerStart(Timer, WDF_REL_TIMEOUT_IN_MS(PEP_TICK_MS));
}

/* ------------------------------------------------------------------ PnP */

/* 3.0.0.18 (reviewer note on 3.0.0.17): return to D0 => 0x0A reads MMIO (+0x20) again. gNoMmio only:
 * the gFailSafe latch (FS_D0EXIT) stays until reboot - there is no +0x320 write after D0Exit, as before. */
_Use_decl_annotations_
NTSTATUS PepEvtD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE PreviousState)
{
    UNREFERENCED_PARAMETER(Device);
    UNREFERENCED_PARAMETER(PreviousState);
    InterlockedIncrement(&gD0EntryN);
    InterlockedAnd(&gNoMmio, ~(LONG)FS_D0EXIT);
    InterlockedExchange(&gClean, 0);
    InterlockedExchange(&gDirty, 1);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS PepEvtD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE TargetState)
{
    InterlockedIncrement(&gD0ExitN);
    if (TargetState == WdfPowerDeviceD3Final) QcDiOff();   /* 3.0.0.22: turn {55beca03} off before removal */
    InterlockedExchange(&gClean, 1);                /* 3.0.0.18: Pep_Sum.Clean=1 in PepFlush below (with ZwFlushKey) */
    PepFailSafe(FS_D0EXIT);                         /* shutdown / D3: return the safe indexes */
    PepStgClose();                                  /* E1 experiment: close the handle (PASSIVE) */
    PepE1DiagWrite(4);                              /* E1_Last*: state at the moment of D0Exit (and before 60 s too) */
    PepArmWhy12(TRUE);                              /* 3.0.0.13 (Z2): perf=TRUE was seen, E2 not Done => E2_ArmWhy=12 */
    PepFlush(Device, TRUE);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
VOID PepEvtDriverUnload(WDFDRIVER Driver)
{
    UNREFERENCED_PARAMETER(Driver);
    Se6BugUnreg();                                  /* 3.0.0.21 */
    PepFailSafe(FS_UNLOAD);                         /* must not happen (the driver is pinned), but just in case */
    PepStgClose();
    PepUnmapAll();                                  /* P.2 */
}

/* 3.0.0.18: read Pep_Sum; valid => true, *S filled. */
static BOOLEAN PepSumGet(_In_ WDFKEY Key, _In_ PCUNICODE_STRING Name, _Out_ PEP_SUM *S)
{
    ULONG len = 0, type = 0;
    NTSTATUS st;

    PAGED_CODE();
    RtlZeroMemory(S, sizeof(*S));
    st = WdfRegistryQueryValue(Key, Name, sizeof(*S), S, &len, &type);
    if (!NT_SUCCESS(st) || type != REG_BINARY || len != sizeof(*S)) return FALSE;
    return (BOOLEAN)(S->Ver == PEP_SUM_VER && S->Size == sizeof(*S) && S->BootSeq != 0);
}

/* 3.0.0.18: summary rotation at start - in DeviceAdd after WdfDeviceCreate, BEFORE WdfTimerStart (the first
 * PepFlush). Pep_Sum of the previous boot => Pep_SumPrev1 (Prev1 => Prev2 => Prev3) and flat Pep_*Prev, if its BootSeq
 * has not been rotated yet. No ZwFlushKey: if the rotation did not reach disk before a crash, the next boot repeats it (BootSeq prevents
 * duplication). Device Parameters only (Services\elishpep\Parameters is not touched). */
static VOID PepRotate(_In_ WDFDEVICE Device)
{
    DECLARE_CONST_UNICODE_STRING(nSum, L"Pep_Sum");
    DECLARE_CONST_UNICODE_STRING(nP1, L"Pep_SumPrev1");
    DECLARE_CONST_UNICODE_STRING(nP2, L"Pep_SumPrev2");
    DECLARE_CONST_UNICODE_STRING(nSeq, L"Pep_BootSeq");
    DECLARE_CONST_UNICODE_STRING(nEver, L"Pep_TmaxEver");
    DECLARE_CONST_UNICODE_STRING(nRing, L"Pep_ThrRing");
    DECLARE_CONST_UNICODE_STRING(nRingPos, L"Pep_ThrRingPos");
    DECLARE_CONST_UNICODE_STRING(nBuild, L"Pep_Build");
    DECLARE_CONST_UNICODE_STRING(nTmax, L"Pep_TmaxDC");
    DECLARE_CONST_UNICODE_STRING(nSoftC, L"Pep_ThrSoftCnt");
    DECLARE_CONST_UNICODE_STRING(nHardC, L"Pep_ThrHardCnt");
    DECLARE_CONST_UNICODE_STRING(nLmhC, L"Pep_LmhDiffCnt");
    DECLARE_CONST_UNICODE_STRING(nLmhM, L"Pep_LmhMaxDiff");
    DECLARE_CONST_UNICODE_STRING(nMs, L"Pep_Ms");
    WDFKEY key;
    PEP_SUM *cur = &gRotSum[0], *p1 = &gRotSum[1], *p2 = &gRotSum[2];
    BOOLEAN hc, h1, h2;
    ULONG seq = 0, v = 0, len = 0, type = 0;
    LONG tmax = (LONG)0x80000000;

    PAGED_CODE();
    if (gRotated) return;
    gRotated = TRUE;
    if (!NT_SUCCESS(WdfDeviceOpenRegistryKey(Device, PLUGPLAY_REGKEY_DEVICE, KEY_READ | KEY_SET_VALUE,
                                             WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        gRotSt = 4;
        gBootSeq = 1;
        return;
    }
    if (NT_SUCCESS(WdfRegistryQueryULong(key, &nSeq, &v))) seq = v;
    if (NT_SUCCESS(WdfRegistryQueryULong(key, &nEver, &v))) tmax = (LONG)v;
    hc = PepSumGet(key, &nSum, cur);
    h1 = PepSumGet(key, &nP1, p1);
    h2 = PepSumGet(key, &nP2, p2);
    if (hc) {
        if (cur->BootSeq > seq) seq = cur->BootSeq;
        if (cur->TmaxDC > tmax) tmax = cur->TmaxDC;
        if (h1 && p1->BootSeq == cur->BootSeq) {
            gRotSt = 2;                                         /* already rotated (restart without a new Pep_Sum) */
        } else {
            if (h2) PutB(key, L"Pep_SumPrev3", p2, sizeof(*p2));
            if (h1) PutB(key, L"Pep_SumPrev2", p1, sizeof(*p1));
            PutB(key, L"Pep_SumPrev1", cur, sizeof(*cur));
            PutU(key, L"Pep_PrevBootSeq", cur->BootSeq);
            PutU(key, L"Pep_PrevBuild", cur->Build);
            PutU(key, L"Pep_PrevUpS", cur->UpS);
            PutU(key, L"Pep_PrevClean", cur->Clean);
            PutU(key, L"Pep_TmaxPrev", (ULONG)cur->TmaxDC);
            PutU(key, L"Pep_ThrSoftPrev", cur->ThrSoftCnt);
            PutU(key, L"Pep_ThrHardPrev", cur->ThrHardCnt);
            PutU(key, L"Pep_ThrRevPrev", cur->ThrRev);
            PutU(key, L"Pep_LmhDiffPrev", cur->LmhDiffCnt);
            PutU(key, L"Pep_LmhMaxPrev", cur->LmhMaxDiff);
            PutU(key, L"Pep_FailSafePrev", cur->FailSafe);
            len = 0;
            type = 0;
            if (NT_SUCCESS(WdfRegistryQueryValue(key, &nRing, sizeof(gRotRing), gRotRing, &len, &type)) &&
                type == REG_BINARY && len == sizeof(gRotRing)) {
                PutB(key, L"Pep_ThrRingPrev", gRotRing, sizeof(gRotRing));
                if (NT_SUCCESS(WdfRegistryQueryULong(key, &nRingPos, &v))) PutU(key, L"Pep_ThrRingPosPrev", v);
            }
            gRotSt = 1;

        }
    } else {
        /* Pep_Sum is absent: the first 3.0.0.18 boot after an older build => flat Prev from its counters (Clean unknown). */
        gRotSt = 3;
        if (NT_SUCCESS(WdfRegistryQueryULong(key, &nBuild, &v)) && v != 0 && v < PEP_BUILD) {
            PutU(key, L"Pep_PrevBootSeq", 0);
            PutU(key, L"Pep_PrevBuild", v);
            PutU(key, L"Pep_PrevClean", 0xFFFFFFFFUL);
            if (NT_SUCCESS(WdfRegistryQueryULong(key, &nMs, &v))) PutU(key, L"Pep_PrevUpS", v / 1000UL);
            if (NT_SUCCESS(WdfRegistryQueryULong(key, &nTmax, &v))) {
                PutU(key, L"Pep_TmaxPrev", v);
                if ((LONG)v > tmax) tmax = (LONG)v;
            }
            if (NT_SUCCESS(WdfRegistryQueryULong(key, &nSoftC, &v))) PutU(key, L"Pep_ThrSoftPrev", v);
            if (NT_SUCCESS(WdfRegistryQueryULong(key, &nHardC, &v))) PutU(key, L"Pep_ThrHardPrev", v);
            if (NT_SUCCESS(WdfRegistryQueryULong(key, &nLmhC, &v))) PutU(key, L"Pep_LmhDiffPrev", v);
            if (NT_SUCCESS(WdfRegistryQueryULong(key, &nLmhM, &v))) PutU(key, L"Pep_LmhMaxPrev", v);
            gRotSt = 5;
        }
    }
    Se6RotateNote(key);                                        /* 3.0.0.19: log only (Se6_EnablePrev) */
    if (seq == 0xFFFFFFFFUL) seq = 0;
    gBootSeq = seq + 1;
    InterlockedExchange(&gTmaxEver, tmax);
    PutU(key, L"Pep_BootSeq", gBootSeq);
    PutU(key, L"Pep_RotSt", gRotSt);
    PutU(key, L"Pep_TmaxEver", (ULONG)tmax);
    WdfRegistryClose(key);
}

_Use_decl_annotations_
NTSTATUS PepEvtDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT DeviceInit)
{
    WDF_OBJECT_ATTRIBUTES attr;
    WDF_TIMER_CONFIG tcfg;
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDFDEVICE device;
    WDFTIMER timer;
    NTSTATUS status;

    PAGED_CODE();
    UNREFERENCED_PARAMETER(Driver);
    PepStampOnce(&gTsDevAdd);                       /* 3.0.0.14: boot-start => the device may appear later than PoFx */

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDeviceD0Entry = PepEvtD0Entry;           /* 3.0.0.18: clears FS_D0EXIT from gNoMmio */
    pnp.EvtDeviceD0Exit = PepEvtD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);
    QcDeviceInit(DeviceInit);                       /* 3.0.0.22: IRP_MN_QUERY_INTERFACE (decision - by Pep_QcIfaces) */

    status = WdfDeviceCreate(&DeviceInit, WDF_NO_OBJECT_ATTRIBUTES, &device);
    if (!NT_SUCCESS(status)) return status;

    if (NT_SUCCESS(gRegStatus)) WdfDeviceSetStaticStopRemove(device, FALSE);
    if (NT_SUCCESS(gRegStatus)) gPnpDev = device;   /* 3.0.0.19: for PepFlush from IRP_MJ_SHUTDOWN (only the pinned device) */
    PepRotate(device);                              /* 3.0.0.18: BEFORE the first PepFlush (timer below) */

    WDF_TIMER_CONFIG_INIT(&tcfg, PepEvtTimer);
    tcfg.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&attr);
    attr.ParentObject = device;
    attr.ExecutionLevel = WdfExecutionLevelPassive;
    if (NT_SUCCESS(WdfTimerCreate(&tcfg, &attr, &timer))) {
        InterlockedExchange(&gDirty, 1);
        (VOID)WdfTimerStart(timer, WDF_REL_TIMEOUT_IN_MS(500));
    }
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ initialization (INIT, PASSIVE) */

_Use_decl_annotations_
static VOID PepReadParameters(WDFDRIVER Driver)
{
    DECLARE_CONST_UNICODE_STRING(nMode, L"PepMode");
    DECLARE_CONST_UNICODE_STRING(nModeNext, L"PepModeNext");
    DECLARE_CONST_UNICODE_STRING(nModeE2, L"PepModeE2");
    DECLARE_CONST_UNICODE_STRING(nAllow, L"Allow");
    DECLARE_CONST_UNICODE_STRING(nMaxIdx, L"PepMaxIdx");
    DECLARE_CONST_UNICODE_STRING(nSoft, L"PepTempSoft");
    DECLARE_CONST_UNICODE_STRING(nHard, L"PepTempHard");
    DECLARE_CONST_UNICODE_STRING(nDisc, L"PepDiscrete");
    DECLARE_CONST_UNICODE_STRING(nAtt, L"Stage_Attempt");
    DECLARE_CONST_UNICODE_STRING(nDone, L"Stage_Done");
    DECLARE_CONST_UNICODE_STRING(nTry, L"E2_TryIdx");
    DECLARE_CONST_UNICODE_STRING(nOk, L"E2_OkIdx");
    DECLARE_CONST_UNICODE_STRING(nDelay, L"PepDelayS");
    DECLARE_CONST_UNICODE_STRING(nArm, L"E2_Arm");
    DECLARE_CONST_UNICODE_STRING(nArmOk, L"E2_ArmOk");
    DECLARE_CONST_UNICODE_STRING(nStgT, L"PepStageTest");
    DECLARE_CONST_UNICODE_STRING(nE1Boot, L"E1_LastBoot");
    DECLARE_CONST_UNICODE_STRING(nThrMode, L"PepThrMode");     /* 3.0.0.18 */
    DECLARE_CONST_UNICODE_STRING(nHyst, L"PepTempHyst");
    DECLARE_CONST_UNICODE_STRING(nMid, L"PepTempMid");
    DECLARE_CONST_UNICODE_STRING(nHigh, L"PepTempHigh");
    DECLARE_CONST_UNICODE_STRING(nHold, L"PepThrHoldS");
    DECLARE_CONST_UNICODE_STRING(nUp, L"PepThrUpS");
    DECLARE_CONST_UNICODE_STRING(nFloor, L"PepThrFloor");
    DECLARE_CONST_UNICODE_STRING(nTsSet, L"PepTsSet");
    WDFKEY key;
    UCHAR mi[8];
    ULONG v = 0, len = 0, type = 0, p, n = 0, cch, d;
    NTSTATUS status;

    gMaxIdxRaw = 0xFFFFFFFFUL;
    for (d = 0; d < EPSS_DOMAINS; d++) gMaxIdxPar[d] = gMaxIdxDef[d];
    if (!NT_SUCCESS(WdfDriverOpenParametersRegistryKey(Driver, KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key))) return;

    if (NT_SUCCESS(WdfRegistryQueryULong(key, &nMode, &v))) {
        gMode = v;
        gModePepRaw = v;
    }
    /* 3.0.0.10: PepModeNext (DWORD) takes priority over PepMode. The driver does NOT write or delete it (Linux does that
     * on rollback). Old builds (<= 3.0.0.9) do not know it and take PepMode. Invalid bits are handled by the same
     * rules as PepMode (PM_KNOWN, E2 without R1+R2+E1 => Pep_E2Ignored). */
    if (NT_SUCCESS(WdfRegistryQueryULong(key, &nModeNext, &v))) {
        gModeNextRaw = v;
        gMode = v;
        gModeSrc = 1;
    }
    /* 3.0.0.12: PepModeE2 (DWORD) takes priority over PepModeNext and PepMode. Builds <= 3.0.0.11 do not know it, so the E2
     * bit is put only here: an old build that started instead of the new one sees PepModeNext without E2 (gE2Req=FALSE) and
     * does not write E2_Arm. Same validation; the driver does NOT write or delete PepModeE2 (Linux does that on rollback). */
    if (NT_SUCCESS(WdfRegistryQueryULong(key, &nModeE2, &v))) {
        gModeE2Raw = v;
        gMode = v;
        gModeSrc = 2;
    }

    /* PepMaxIdx: REG_BINARY of exactly 3 bytes = silver, gold, prime (e.g. hex:10,0b,0a). Anything else - defaults 16/11/10. */
    len = 0;
    type = 0;
    status = WdfRegistryQueryValue(key, &nMaxIdx, sizeof(mi), mi, &len, &type);
    if (NT_SUCCESS(status) && type == REG_BINARY && len == EPSS_DOMAINS) {
        for (d = 0; d < EPSS_DOMAINS; d++) gMaxIdxPar[d] = mi[d];
        gMaxIdxRaw = ((ULONG)mi[2] << 16) | ((ULONG)mi[1] << 8) | mi[0];
    }

    if (NT_SUCCESS(WdfRegistryQueryULong(key, &nSoft, &v))) gTempSoft = v;
    if (NT_SUCCESS(WdfRegistryQueryULong(key, &nHard, &v))) gTempHard = v;
    if (gTempSoft < 500 || gTempSoft > 950) gTempSoft = 850;          /* sanity limits, C*10 */
    if (gTempHard < gTempSoft || gTempHard > 1000) gTempHard = (gTempSoft < 950) ? 950 : gTempSoft;
    if (NT_SUCCESS(WdfRegistryQueryULong(key, &nDisc, &v))) gDiscrete = (v != 0) ? 1UL : 0UL;

    /* 3.0.0.18: stepped limiter. Values out of range => defaults (as PepTempSoft/Hard). */
    if (NT_SUCCESS(WdfRegistryQueryULong(key, &nThrMode, &v))) {
        gThrModeRaw = v;
        gThrMode = (v <= 1) ? v : 1UL;
    }
    if (NT_SUCCESS(WdfRegistryQueryULong(key, &nHyst, &v)) && v >= 20 && v <= 100) gTempHyst = v;
    gTempMid = (gTempSoft + 30 <= gTempHard) ? gTempSoft + 30 : gTempHard;
    if (NT_SUCCESS(WdfRegistryQueryULong(key, &nMid, &v)) && v >= gTempSoft && v <= gTempHard) gTempMid = v;
    gTempHigh = (gTempSoft + 70 <= gTempHard) ? gTempSoft + 70 : gTempHard;
    if (gTempHigh < gTempMid) gTempHigh = gTempMid;
    if (NT_SUCCESS(WdfRegistryQueryULong(key, &nHigh, &v)) && v >= gTempMid && v <= gTempHard) gTempHigh = v;
    if (NT_SUCCESS(WdfRegistryQueryULong(key, &nHold, &v)) && v >= 1 && v <= 60) gThrHoldS = v;
    if (NT_SUCCESS(WdfRegistryQueryULong(key, &nUp, &v)) && v >= 1 && v <= 30) gThrUpS = v;
    if (NT_SUCCESS(WdfRegistryQueryULong(key, &nTsSet, &v))) gTsSet = (v == 0) ? 0UL : 1UL;
    /* PepThrFloor: REG_BINARY of exactly 3 bytes (silver, gold, prime), each < EPSS_ROWS_MAX; then min(Floor, MaxIdx). */
    len = 0;
    type = 0;
    status = WdfRegistryQueryValue(key, &nFloor, sizeof(mi), mi, &len, &type);
    if (NT_SUCCESS(status) && type == REG_BINARY && len == EPSS_DOMAINS &&
        mi[0] < EPSS_ROWS_MAX && mi[1] < EPSS_ROWS_MAX && mi[2] < EPSS_ROWS_MAX) {
        for (d = 0; d < EPSS_DOMAINS; d++) gThrFloorPar[d] = mi[d];
        gThrFloorRaw = ((ULONG)mi[2] << 16) | ((ULONG)mi[1] << 8) | mi[0];
    }

    /* PepDelayS: minimum 60 (smaller values are ignored), maximum 3600. */
    if (NT_SUCCESS(WdfRegistryQueryULong(key, &nDelay, &v)) && v >= 60 && v <= 3600) gDelayS = v;

    if (NT_SUCCESS(WdfRegistryQueryULong(key, &nStgT, &v))) {
        gStageTest = v;
        gStageTestSet = TRUE;
    }
    if (NT_SUCCESS(WdfRegistryQueryULong(key, &nArm, &v))) gArm = v;
    if (NT_SUCCESS(WdfRegistryQueryULong(key, &nArmOk, &v))) gArmOk = v;
    if (NT_SUCCESS(WdfRegistryQueryULong(key, &nE1Boot, &v))) gE1BootPrev = v;

    /* Safeguard */
    if (NT_SUCCESS(WdfRegistryQueryULong(key, &nAtt, &v))) gStageAttempt = v;
    if (NT_SUCCESS(WdfRegistryQueryULong(key, &nDone, &v))) gStageDone = v;
    len = 0;
    type = 0;
    status = WdfRegistryQueryValue(key, &nTry, sizeof(mi), mi, &len, &type);
    if (NT_SUCCESS(status) && type == REG_BINARY && len == EPSS_DOMAINS) {
        for (d = 0; d < EPSS_DOMAINS; d++) gTryIdx[d] = mi[d];
        gTryPresent = TRUE;
    }
    len = 0;
    type = 0;
    status = WdfRegistryQueryValue(key, &nOk, sizeof(mi), mi, &len, &type);
    if (NT_SUCCESS(status) && type == REG_BINARY && len == EPSS_DOMAINS) {
        for (d = 0; d < EPSS_DOMAINS; d++) gOkIdx[d] = mi[d];
        gOkPresent = TRUE;
    }

    len = 0;
    type = 0;
    status = WdfRegistryQueryValue(key, &nAllow, sizeof(gExtraRaw) - 2 * sizeof(WCHAR), gExtraRaw, &len, &type);
    if (NT_SUCCESS(status) && (type == REG_MULTI_SZ || type == REG_SZ)) {
        cch = len / sizeof(WCHAR);
        if (cch > PEP_EXTRA_RAW_CCH - 2) cch = PEP_EXTRA_RAW_CCH - 2;
        p = 0;
        while (p < cch && gExtraRaw[p] != 0 && n < PEP_EXTRA_MAX) {
            ULONG start = p;
            while (p < cch && gExtraRaw[p] != 0) p++;
            if (p - start <= PEP_ID_CCH) {
                gExtra[n].Text = &gExtraRaw[start];
                gExtra[n].Cch = (USHORT)(p - start);
                gExtra[n].Substring = (gExtraRaw[start] != L'\\');
                n++;
            }
            p++;
        }
        gExtraCount = n;
    } else {
        RtlZeroMemory(gExtraRaw, sizeof(gExtraRaw));
    }
    Se6ReadParameters(key);                                    /* 3.0.0.19 */
    QcReadParameters(key);                                     /* 3.0.0.22 (further - on the fly, QcTick) */
    RpReadParameters(key);                                     /* 3.0.0.25 (RpmhMode further - QcTick) */
    TscReadParameters(key);                                    /* 3.0.0.26 */
    EpsReadParameters(key);                                    /* 3.0.0.27 (after TscReadParameters: takes gTscCfg) */
    WdfRegistryClose(key);
}

_Use_decl_annotations_
static NTSTATUS PepPinDriver(WDFDRIVER Driver, PDRIVER_OBJECT DriverObject)
{
    DECLARE_CONST_UNICODE_STRING(sddl, L"D:P(A;;GA;;;SY)(A;;GA;;;BA)");
    PWDFDEVICE_INIT init;
    WDFDEVICE ctl;
    NTSTATUS status;

    init = WdfControlDeviceInitAllocate(Driver, &sddl);
    if (init == NULL) return STATUS_INSUFFICIENT_RESOURCES;
    /* 3.0.0.19: IRP_MJ_SHUTDOWN arrives BEFORE the registry is closed => Pep_ShutN, Pep_Sum.Clean=1 (diagnostics only). */
    WdfControlDeviceInitSetShutdownNotification(init, PepEvtShutdown, WdfDeviceShutdown);

    status = WdfDeviceCreate(&init, WDF_NO_OBJECT_ATTRIBUTES, &ctl);
    if (!NT_SUCCESS(status)) {
        WdfDeviceInitFree(init);
        return status;
    }
    WdfControlFinishInitializing(ctl);

    ObReferenceObject(DriverObject);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS PepRegister(BOOLEAN WithPpm)
{
    PEP_INFORMATION info;
    NTSTATUS st;

    RtlZeroMemory(&info, sizeof(info));
    info.Version = PEP_INFORMATION_VERSION;                 /* v3 */
    info.Size = sizeof(info);
    info.AcceptDeviceNotification = PepDpmNotify;
    info.AcceptProcessorNotification = WithPpm ? PepPpmNotify : NULL;
    info.AcceptAcpiNotification = NULL;                     /* we never take ACPI notifications (not an ACPI PEP) */

    RtlZeroMemory(&gKernelInfo, sizeof(gKernelInfo));
    gKernelInfo.Version = PEP_KERNEL_INFORMATION_V3;
    gKernelInfo.Size = sizeof(gKernelInfo);

    PepStampOnce(&gTsPofxPre);                      /* 3.0.0.14: first attempt only */
    st = PoFxRegisterPluginEx(&info, 0, &gKernelInfo);
    PepStampOnce(&gTsPofxPost);
    return st;
}

/* 3.0.0.14: kill-switch. ONLY reads <RegistryPath>\Parameters\Enable with plain Zw* (no KMDF objects, no writes).
 * FALSE (disabled) - only if Enable = REG_DWORD 0. No key/value, another type/length, error => TRUE (Enable=1). */
_Use_decl_annotations_
static BOOLEAN PepReadEnable(PUNICODE_STRING RegistryPath)
{
    DECLARE_CONST_UNICODE_STRING(nPar, L"Parameters");
    DECLARE_CONST_UNICODE_STRING(nEn, L"Enable");
    OBJECT_ATTRIBUTES oa;
    HANDLE svc = NULL, par = NULL;
    NTSTATUS st;
    ULONG got = 0;
    union {
        KEY_VALUE_PARTIAL_INFORMATION i;
        UCHAR b[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + 2 * sizeof(ULONG)];
    } u;

    RtlZeroMemory(&u, sizeof(u));                            /* C4701: u is read only after a successful query */
    if (RegistryPath == NULL || RegistryPath->Buffer == NULL) {
        gEnableSt = STATUS_INVALID_PARAMETER;
        return TRUE;
    }
    InitializeObjectAttributes(&oa, RegistryPath, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    st = ZwOpenKey(&svc, KEY_READ, &oa);
    if (NT_SUCCESS(st)) {
        InitializeObjectAttributes(&oa, (PUNICODE_STRING)&nPar, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, svc, NULL);
        st = ZwOpenKey(&par, KEY_READ, &oa);
        if (NT_SUCCESS(st)) {
            st = ZwQueryValueKey(par, (PUNICODE_STRING)&nEn, KeyValuePartialInformation, &u, sizeof(u), &got);
            ZwClose(par);
        }
        ZwClose(svc);
    }
    gEnableSt = st;
    if (!NT_SUCCESS(st) || u.i.Type != REG_DWORD || u.i.DataLength != sizeof(ULONG)) return TRUE;
    gEnableRaw = *(ULONG UNALIGNED *)u.i.Data;
    return (gEnableRaw != 0);
}

/* 3.0.0.14: dcvs_ctrl (+0xB0) and enable (+0x0) of the three domains for 0x2A - READ ONLY (a READONLY mapping that is immediately
 * unmapped), no writes. Only when P-states will be advertised (gE2Adv=ON) and R1 is already Done from previous boots
 * (these same registers were read on hardware) and not in an unfinished attempt. Otherwise CoordinationType is unknown => 0x2A = FALSE. */
_Use_decl_annotations_
static VOID PepEntryDcvs(VOID)
{
    ULONG d;
    BOOLEAN fb;
    PUCHAR p;
    UCHAR c[EPSS_DOMAINS] = { 0, 0, 0 };

    for (d = 0; d < EPSS_DOMAINS; d++) {
        gDcvsEntry[d] = 0xFFFFFFFFUL;
        gEnEntry[d] = 0xFFFFFFFFUL;
    }
    if (gE2Adv != PEP_ADV_ON) { gDcvsWhy = 1; return; }
    if ((gStageDone & PM_R1) == 0 || (gStagePend & PM_R1) != 0 || (gModeEff & PM_R1) == 0) { gDcvsWhy = 2; return; }
    for (d = 0; d < EPSS_DOMAINS; d++) {
        p = PepMap(gEpssPhys[d], FALSE, &fb);
        if (p == NULL) { gDcvsWhy = 3; return; }
        gEnEntry[d] = PepRd(p, EPSS_ENABLE);
        gDcvsEntry[d] = PepRd(p, EPSS_DCVS);
        MmUnmapIoSpace(p, EPSS_MAP_SIZE);
        if ((gEnEntry[d] & 1UL) == 0) { gDcvsWhy = 4; return; }
        c[d] = ((gDcvsEntry[d] & 1UL) != 0) ? PROCESSOR_DOMAIN_COORDINATION_HW_ALL : PROCESSOR_DOMAIN_COORDINATION_SW_ALL;
    }
    for (d = 0; d < EPSS_DOMAINS; d++) gCoord[d] = c[d];
    gCoordKnown = TRUE;
    gDcvsWhy = 0;
}

_Use_decl_annotations_
NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG config;
    WDFDRIVER driver;
    NTSTATUS status;
    ULONG d;

    /* 3.0.0.14: KILL-SWITCH - the FIRST step (before WdfDriverCreate, PoFx, MMIO and any write). Enable=0 => the driver
     * is inert: no WDFDRIVER/AddDevice, ELIS0002 does not start (UCP0 without PEP), boot continues. */
    if (!PepReadEnable(RegistryPath)) return STATUS_SUCCESS;
    PepStampOnce(&gTsDrvEntry);

    WDF_DRIVER_CONFIG_INIT(&config, PepEvtDeviceAdd);
    config.DriverPoolTag = PEP_POOL_TAG;
    config.EvtDriverUnload = PepEvtDriverUnload;
    status = WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &config, &driver);
    if (!NT_SUCCESS(status)) return status;

    KeInitializeSpinLock(&gLock);
    KeInitializeMutex(&gFileMx, 0);
    if (!NT_SUCCESS(WdfWaitLockCreate(WDF_NO_OBJECT_ATTRIBUTES, &gFlushLock))) gFlushLock = NULL;   /* 3.0.0.19 */
    gInEntry = TRUE;
    gDrvStart = (LONG64)KeQueryInterruptTime();
    PepReadParameters(driver);

    /* E1 file experiment: only PepMode == 1 EXACTLY and PepStageTest 0/1; otherwise the file is not opened at all.
     * 3.0.0.14: boot-start => the file system is NEVER touched in DriverEntry (PepStageTest is ignored, Ign=3). */
    if (gStageTestSet) {
        if (gMode != PM_V2) gStageTestIgn = 1;
        else if (gStageTest > 1) gStageTestIgn = 2;
        else gStageTestIgn = 3;
    }

    /* Effective mode: unknown bits are dropped; E2 without R1+R2+E1 is ignored. */
    gModeEff = gMode & PM_KNOWN;
    if ((gModeEff & PM_E2) != 0 && (gModeEff & PM_E2_NEED) != PM_E2_NEED) {
        gModeEff &= ~PM_E2;
        gE2Ignored = 1;
    }
    gE2Req = ((gModeEff & PM_E2) != 0);

    /* Safeguard against a BSOD loop - BEFORE any MMIO/PoFx: stages with Attempt without Done are skipped. */
    PepStageCheck();

    /* E1 and E2 in separate boots: E2 only when E1 is already Done from a previous boot. */
    if ((gModeEff & PM_E2) != 0 && (gStageDone & PM_E1) == 0) {
        gModeEff &= ~PM_E2;
        gSkipMask |= PM_E2;
        gSkipReason |= PM_E2 << 24;
        InterlockedExchange(&gFlushNow, 1);
    }

    /* S-1: advertise P-states only in an "armed" boot (Arm is set by the timer of the previous boot). */
    if ((gModeEff & PM_E2) != 0) {
        ULONG why = 0;
        if (gArm == 2 && gArmOk == 1) {
            why = 0;                                   /* the advertisement already lived >= 60 s */
        } else if (gArm == 1) {
            /* 3.0.0.13: Arm=2 is written by PepArmEntry below (AllowPend), advertising - at once; frequency - only after
             * durable Arm=2 (PepArmGate, before PepDeferredInit). A crash before durable => Arm=1 again => retry. */
            gArmCand = TRUE;
        } else if (gArm == 2) {
            why = 2;                                   /* the previous advertisement did not live to ArmOk */
        } else if (gArm == 0) {
            why = 1;                                   /* not armed yet: this boot only sets Arm (timer) */
        } else {
            why = 4;
        }
        if (why != 0) {
            gArmSkip = why;
            gModeEff &= ~PM_E2;
            gSkipMask |= PM_E2;
            gSkipReason |= ((why == 1) ? 0x20UL : (why == 2) ? 0x40UL : 0x80UL) << 24;
            InterlockedExchange(&gFlushNow, 1);
        }
    }

    /* 3.0.0.7: NO MMIO (EPSS/LUT/TSENS) and no RW mappings in DriverEntry - R1/R2/E2 are deferred to the timer
     * (PepDeferredInit, >= PepDelayS). Here only the expected table for advertising capabilities. */
    PepExpInit();
    /* 3.0.0.14: the advertised scale is frozen here, BEFORE PoFx (0x01/0x0B/0x29/0x2B take gAdvTop, not the current MaxIdx). */
    for (d = 0; d < EPSS_DOMAINS; d++) gAdvTop[d] = (UCHAR)gDom[d].MaxIdx;
    /* 3.0.0.16: the scale must be strictly increasing, otherwise fxppm rejects 0x29 (E0x18) - then P-states are NOT advertised
     * (fail-closed, BEFORE Arm=2 and PoFx): E2 disabled, E2_ArmWhy=14, reason - Pep_MhzBad/Pep_MhzBadAt. */
    if (!PepMhzMonoOk()) {
        if (gE2Req) gArmWhy14 = TRUE;                         /* 3.0.0.17 (Z3): E2_ArmWhy=14 even with another gArmSkip */
        if ((gModeEff & PM_E2) != 0) {
            gModeEff &= ~PM_E2;
            gSkipMask |= PM_E2;
            if (gArmSkip == 0) gArmSkip = 14;
        }
        InterlockedExchange(&gFlushNow, 1);
    }
    /* Attempt E1 - BEFORE PoFxRegisterPluginEx with PPM. Before registry initialization (smss) ZwFlushKey may not reach disk:
     * the safeguard does NOT protect against a crash at this step. */
    if ((gModeEff & PM_E1) != 0) (VOID)PepStageBeginEx(PM_E1, TRUE);   /* the only write with AllowPend */
    PepStageDeps();
    if ((gModeEff & PM_E2) != 0 && gArmCand) PepArmEntry();   /* 3.0.0.13: Arm=2 (AllowPend) BEFORE PoFx; failure => no E2 */
    if ((gModeEff & PM_E2) != 0) InterlockedExchange(&gE2Adv, PEP_ADV_ON);
    PepEntryDcvs();                                           /* 3.0.0.14: read-only +0x0/+0xB0, only with ON and R1 Done */
    Se6Entry();                                               /* 3.0.0.19: auto-kill, SE6 probe (read), marker - BEFORE PoFx */
    QcEntry();                                                /* 3.0.0.22: WLAN_EN auto-kill (WlanEn_Pend), no MMIO */
    RpEntry();                                                /* 3.0.0.25: cmd-db module auto-kill (Rpmh_Pend), no MMIO */
    TscEntry();                                               /* 3.0.0.26: TSENS cap auto-kill (TsCap_Pend), no MMIO */
    EpsEntry();                                               /* 3.0.0.27: EPSS auto-kill (Epss_Pend), no MMIO */

    /*
     * Order matters: first "pin" the driver, then register the PEP. After a successful registration DriverEntry can no longer
     * return an error. Registration with PPM failed => fail-safe (E2 disabled) and, if the V2 bit is set, a retry
     * with DPM only (UCP0 must not be lost). DriverEntry always returns success.
     */
    if ((gModeEff & (PM_V2 | PM_E1)) != 0) {
        gPinStatus = PepPinDriver(driver, DriverObject);
        if (NT_SUCCESS(gPinStatus)) {
            if ((gModeEff & PM_E1) != 0) {
                gE1Diag = TRUE;
                gPpmWanted = TRUE;
                gPpmStatus = PepRegister(TRUE);
                gRegStatus = gPpmStatus;
                gE1Time = (LONG64)KeQueryInterruptTime();
                if (!NT_SUCCESS(gPpmStatus)) {
                    gPpmWanted = FALSE;
                    PepFailSafe(FS_POFX);
                    if ((gModeEff & PM_V2) != 0) {
                        gRegStatus = PepRegister(FALSE);
                        gFbStatus = gRegStatus;
                    }
                }
            } else {
                gRegStatus = PepRegister(FALSE);
                if (!NT_SUCCESS(gRegStatus)) PepFailSafe(FS_POFX);
            }
        } else {
            if ((gModeEff & PM_E1) != 0) gE1Diag = TRUE;   /* E1 wanted, but pinning the driver failed (E1_LastPinSt) */
            if ((gModeEff & PM_E2) != 0) PepFailSafe(FS_POFX);   /* without PoFx there will be no P-states */
        }
    }
    Se6AfterRegister(NT_SUCCESS(gPinStatus), NT_SUCCESS(gRegStatus));   /* 3.0.0.19 */
    if (!gPpmWanted) InterlockedExchange(&gE2Adv, PEP_ADV_NO);
    /* Z1: Rw is unmapped only if the PPM callback was NOT registered (otherwise a race with the callback/fail-safe - keep it). */
    if (!gPpmWanted && gE2On == 0 && gWroteMask == 0) PepUnmapRw();
    gInEntry = FALSE;
    return STATUS_SUCCESS;
}
