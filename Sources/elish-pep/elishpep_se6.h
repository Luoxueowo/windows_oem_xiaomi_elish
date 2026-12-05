// SPDX-License-Identifier: MIT
/*
 * elishpep_se6.h -- 3.0.0.19: UART QUP0 SE6 service (\_SB.UAR7, BT QCA6390, qcuart8180.sys) for elishpep.
 * Included ONCE in elishpep.c (before PepDpmNotify). Specification: an earlier stand-alone SE6 UART prototype
 * (wave 3); addresses checked against Linux DTS/drivers (sm8250.dtsi, gcc-sm8250.c, pinctrl-sm8250.c, geni-se.h) and against L0
 * (Linux on this pipa, 2026-11-30, read only).
 *
 * Modes (Services\elishpep\Parameters, read ONLY in DriverEntry => a change takes effect from the next boot):
 *   Se6Enable = 0 (default, INF NOCLOBBER): \_SB.UAR7 is NOT accepted; no writes to GCC/TLMM/SE6. Only a probe (read)
 *              in DriverEntry through a READONLY mapping that is released at once.
 *   Se6Enable = 1: + attempt counter Se6_Tries+1 (before any hardware write), GCC votes (OR, bits 6-9 are never
 *              cleared), SE6 RCG by the PoFxPowerControl index, GPIO16-19 muxed to qup6.
 *   Se6Probe = 0 -- no MMIO/SE6 mappings at all (not even the probe). BtEnMode = 1 -- raise BT_EN (GPIO21) at PREPARE.
 *   AllowHighRates = 1 -- allow indices 10..13 (> 3 Mbaud). Se6GateOnF1 = 1 -- drop the SE6 vote (bit 16) in F1.
 *   Se6ClkHalf = 2 (auto by QUPV3_HW_VER, not read => /2), 1 = always /2, 0 = as qcuart asks (no /2).
 *
 * Auto-protection (design decision 2026-11-30; PrevClean is NOT used -- on hardware Clean=0 on all clean .18 boots):
 *   DriverEntry, Se6Enable=1: Se6_Tries += 1 and a write to Parameters BEFORE any hardware write; if after the increment
 *   Se6_Tries > 1 => Se6Enable=0, Se6_AutoKill=1, SE6 is not enabled in this boot (Se6_AutoKillNow=1). Se6_Tries=0 is reset by
 *   w3.ps1 from Windows after a successful stage; the driver does not reset it. Hardware writes only when the Se6_Tries increment is already
 *   on disk (gSe6Durable: ZwFlushKey succeeded in DriverEntry or later in the timer). Clean shutdown (IRP_MJ_SHUTDOWN)
 *   resets Se6_Tries=0 (review): the counter stays only after a crash/hang.
 *   Separately (diagnostics only): IRP_MJ_SHUTDOWN (control device) writes Pep_Sum with Clean=1 and Pep_ShutN -- to check
 *   whether a clean shutdown arrives (in .18 only D0Exit wrote Clean, which does not come at shutdown).
 *
 * IRQL: PREPARE_DEVICE -- PASSIVE (only there BT_EN and KeDelayExecutionThread); IDLE_STATE/POWER_CONTROL -- <= DISPATCH:
 *   only pre-created mappings, spin lock gSe6Lock, KeStallExecutionProcessor (<= 200 + 200 + 500 us), no
 *   allocations or registry. Hardware writes only after durable Se6_Tries (gSe6Durable), otherwise refused (counter).
 *
 * 3.0.0.20 (analysis of boot 3.2 of wave 3: vote 0x0E3D43C0 held, CBCR s6 enabled, but RCG stayed on
 *   XO 19.2 MHz, and Se6_Live did not read SE):
 *   - "Branch clocked" with hwcg taken into account (Se6BranchOn): s_ahb (0x117008, hwcg_bit 1) in hardware gating mode has
 *     CLK_OFF=1 when idle -- this is not "off". As Linux clk-branch.c clk_branch_in_hwcg_mode() (halt is not checked):
 *     enabled if CLK_OFF=0 or (HW_CTL bit1=1 and our vote bit 7 is set). The other branches -- only CLK_OFF=0.
 *     Evidence on this hardware: touch reads SE4 FW_REVISION (0x101), pipabl -- QUPV3_HW_VER (0x20050000) with s_ahb=0x80000002.
 *   - GPLL0: instead of "APPS vote 0x152018 bit0 already set" we vote OR bit0 ourselves (Linux gcc-sm8250.c gpll0
 *     .enable_reg 0x52018 BIT(0); never cleared) and wait <= 200 us for the PLL state in MODE 0x100000 (Lucid = Trion,
 *     clk-alpha-pll.c clk_trion_pll_enable): FSM (bit20) => ACTIVE_FLAG bit30; without FSM => LOCK_DET bit31 and OUTCTRL bit0.
 *     Page 0x100000 is only a READONLY mapping (only MODE/USER_CTL are read).
 *   - SE6_SNAP 40 DWORD (offsets 0..31 unchanged): [32] MODE GPLL0, [33] USER_CTL GPLL0, [34] mask of skip reasons
 *     (SE6_WHY_*), [35..38] = 0, [39] = PEP_BUILD (layout version).
 *   - New values: Se6_PrepRate, Se6_LastRes, Se6_RateOkN, Se6_Gpll0Wr, Se6_Gpll0Lost, Se6_Gpll0Mode, Se6_VoteLive,
 *     Se6_CbcrLive, Se6_ProbeWhy, Se6_LiveWhy. Se6_Vote / Se6_Cbcr, as before, are the DriverEntry probe (before any write).
 *
 * 3.0.0.21 (wave 3c: the bt stage ended with an ORDERLY OS shutdown ~13 s after QcBluetooth started,
 *   ClkOffN=0, the SE6 clock was alive to the end; the initiator is not visible => UAR7 event log that survives a reset):
 *   - Se6NoGate = 1: F-states > 0 and any UAR7 idle requests are only logged (clock, GCC vote, GPLL0 held while
 *     UAR7 is serviced); PoFx gets Completed=TRUE synchronously, as before (elishpep.c). F0 => clock + GPLL0.
 *     Keep-alive in Se6Tick (1 s, PASSIVE): vote 6-9/16, GPLL0 bit0, CBCR s6 CLK_OFF=0; if lost => restore
 *     (Se6_KeepFix) and a KEEPFIX event. RCG is not rewritten.
 *   - Se6_Ring ring (REG_BINARY, 16 + 64 x 24 bytes): PREPARE/ABANDON/REGISTER/DSTATE/IDLE/PCTL/CLKON/CLKOFF/RATE/BTEN/
 *     KEEPFIX/SHUTDOWN with KeQueryInterruptTime stamps (ms). Lock-free write (<= DISPATCH), flush by the timer every second
 *     if there were new events; Se6RingZw = 1 => also ZwFlushKey (survives a reset losing <= 1 s).
 *     KbCallbackTriageDumpData (KeInitializeTriageDumpDataArray / KeAddTriageDumpDataBlock via MmGetSystemRoutineAddress):
 *     the ring and counters end up in the minidump on a BSOD.
 *   - BtEnLowMs (50..2000, default 100): duration of the BT_EN low level in Se6BtEnHigh.
 *
 * 3.0.0.22 (item 7): Se6WaitDurableMs (0 = as .21; DriverEntry + at runtime from elishpep_qc.h): UAR7 PCTL at
 *   PASSIVE before durable => Se6WaitDurable waits up to N ms (tries ZwFlushKey itself, event gSe6DurEvt), then the deferred
 *   PREPARE/BT_EN and normal handling; timeout => C00000A3 and a latch. WAIT (14) and DURABLE (15) events in Se6_Ring.
 *
 * 3.0.0.22 r2 (design decision 2026-12-01: absence of locks in the PCTL callback is not proven):
 *   - SE6_WAIT_ALLOWED 0: the wait is disabled AT COMPILE TIME. PCTL before durable => C00000A3 at once, as .21;
 *     Se6WaitDurableMs is ignored (gSe6WaitMs is always 0). The Se6WaitDurable code stays under #if. Se6SetDurable and the
 *     DURABLE event (A = 1 DriverEntry / 2 Se6Tick) stay.
 *   - Measurement only: FLUSH event (16) -- only the first failure and first success of
 *     ZwFlushKey for Se6_Tries (Se6Entry, Se6Tick); outside the ring Se6_PcNotDurCount/FirstMs/LastMs, Se6_FlushFirstOkMs,
 *     Se6_FlushN; PCTL refusals through the gate in the ring -- only the 1st and every 16th (the rest only in counters).
 *     Flush polling stays at 1 s (as .21).
 */

/* r2: 0 = PCTL never waits for durable (.21 behaviour). Intentionally without #ifndef -- not overridable from outside. */
#define SE6_WAIT_ALLOWED 0

#include "se6_rcg_tbl.h"

/* {3404daac-8e2c-41e4-8458-3158e5ad442b} — qcuart8180.sys .rdata VA 0x140018630 */
static const GUID GUID_PIPA_QUP_PSTATE =
    { 0x3404daac, 0x8e2c, 0x41e4, { 0x84, 0x58, 0x31, 0x58, 0xe5, 0xad, 0x44, 0x2b } };

/* Pages (4 KB). GCC base 0x100000 (sm8250.dtsi clock-controller@100000). */
#define SE6_PA_GCC00     0x00100000ULL   /* GPLL0 (Lucid = Trion regs, clk-alpha-pll.c): +0x0 MODE, +0xC USER_CTL; RO only */
#define SE6_PA_GCC52     0x00152000ULL   /* +0x008 APCS vote (0x52008), +0x018 GPLL0 vote (0x52018 bit0)            */
#define SE6_PA_GCC17     0x00117000ULL   /* +0x004 wrap0 m_ahb halt, +0x008 s_ahb halt, +0x72C s6 CBCR, +0x730 RCG   */
#define SE6_PA_GCC23     0x00123000ULL   /* +0x000 wrap0 core halt, +0x008 core_2x halt                               */
#define SE6_PA_WRAP0     0x009C0000ULL   /* geniqup@9c0000: +0x4 QUPV3_HW_VER (qcom-geni-se.c)                        */
#define SE6_PA_SE6       0x00998000ULL   /* serial@998000: +0x40 SE_GENI_STATUS, +0x68 GENI_FW_REVISION_RO, +0xE24 HW_PARAM_0 */
#define SE6_PA_TLMM_N    0x0F900000ULL   /* tlmm tile north (pinctrl-sm8250.c: GPIO16..21 NORTH), ctl = +0x1000*n, io = +4 */
#define SE6_GPIO0        16
#define SE6_NPIN         6               /* GPIO16..21 (20 = WLAN_EN -- read only, never written) */
#define SE6_BTEN_GPIO    21

#define SE6_O_VOTE       0x008
#define SE6_O_GPLL0      0x018
#define SE6_O_AHB_M      0x004
#define SE6_O_AHB_S      0x008
#define SE6_O_CBCR       0x72C
#define SE6_O_RCG        0x730           /* CMD, +4 CFG, +8 M, +0xC N, +0x10 D, +0x14 DFSR, +0x1C+4l PERF_DFSR(l) */
#define SE6_O_DFSR       (SE6_O_RCG + 0x14)   /* clk-rcg2.c SE_CMD_DFSR_OFFSET: bit0 DFS_EN */
#define SE6_O_PERF(l)    (SE6_O_RCG + 0x1C + 4 * (l))   /* SE_PERF_DFSR(l); M = +0x5C+4l, N = +0x9C+4l */
#define SE6_DFS_LEVELS   8
#define SE6_DFS_EN       (1UL << 0)
#define SE6_O_CORE       0x000
#define SE6_O_CORE2X     0x008
#define SE6_O_HWVER      0x004
#define SE6_O_GSTATUS    0x040
#define SE6_O_FWREV      0x068
#define SE6_O_HWPAR0     0xE24

#define SE6_VOTE_MAHB    (1UL << 6)
#define SE6_VOTE_SAHB    (1UL << 7)
#define SE6_VOTE_WRAP0   ((1UL << 6) | (1UL << 7) | (1UL << 8) | (1UL << 9))   /* m_ahb, s_ahb, core, core_2x */
#define SE6_VOTE_S6      (1UL << 16)
#define SE6_CLK_OFF      (1UL << 31)     /* halt/CBCR CLK_OFF (clk-branch.h CBCR_CLK_OFF) */
#define SE6_CBCR_HWCG    (1UL << 1)      /* CBCR HW_CTL: s_ahb .hwcg_reg 0x17008 .hwcg_bit 1 (gcc-sm8250.c) */
#define SE6_RCG_ROOT_OFF (1UL << 31)     /* CMD_RCGR ROOT_OFF */
#define SE6_O_PLL_MODE   0x000
#define SE6_O_PLL_USER   0x00C           /* PLL_OFF_USER_CTL (TRION) = 0x0c */
#define SE6_PLL_OUTCTRL  (1UL << 0)      /* clk-alpha-pll.c PLL_OUTCTRL */
#define SE6_PLL_FSM      (1UL << 20)     /* PLL_VOTE_FSM_ENA */
#define SE6_PLL_ACTIVE   (1UL << 30)     /* PLL_ACTIVE_FLAG */
#define SE6_PLL_LOCK     (1UL << 31)     /* PLL_LOCK_DET */
#define SE6_GPLL0_VOTE   (1UL << 0)      /* gpll0 .enable_reg 0x52018 .enable_mask BIT(0) */
#define SE6_RCG_UPDATE   (1UL << 0)
#define SE6_RCG_CFG_MASK (0x1FUL | (7UL << 8) | (3UL << 12) | (1UL << 20))      /* clk-rcg2.c: SRC_DIV, SRC_SEL, MODE, HW_CLK_CTRL */
#define SE6_MND_MASK     0xFFFFUL
#define SE6_QUP_V25      0x20050000UL    /* QUP_SE_VERSION_2_5 (Linux qcom_geni_serial.c) */

/* TLMM ctl: pull[1:0] | func[5:2] | drv[8:6] | oe[9]. Value = the state BT works with in Linux on this pipa (L0:
 * debugfs gpio: 16 PD, 17 PD, 18 PU, 19 PD, all func1 2 mA; the downstream DTB differs only in 16/19 having no pull). */
#define SE6_TLMM(func, pull, drv, oe) ((ULONG)(pull) | ((ULONG)(func) << 2) | ((ULONG)(drv) << 6) | ((ULONG)(oe) << 9))
static const ULONG gSe6PinCfg[4] = {
    SE6_TLMM(1, 1, 0, 0),    /* 16 CTS  qup6, pull-down, 2 mA = 0x005 */
    SE6_TLMM(1, 1, 0, 0),    /* 17 RTS  qup6, pull-down, 2 mA = 0x005 */
    SE6_TLMM(1, 3, 0, 0),    /* 18 TX   qup6, pull-up,   2 mA = 0x007 */
    SE6_TLMM(1, 1, 0, 0),    /* 19 RX   qup6, pull-down, 2 mA = 0x005 */
};
#define SE6_BTEN_CFG     SE6_TLMM(0, 3, 7, 1)   /* gpio, pull-up, 16 mA, output = 0x3C3 (elish-common bt_en_state; L0) */

/* Probe skips (Se6_ProbeSkip): */
#define SE6_SKIP_AHB     0x01UL          /* wrap0 m_ahb/s_ahb off => wrapper and SE are not read */
#define SE6_SKIP_SE      0x02UL          /* CBCR SE6 or core/core_2x off => SE is not read */
#define SE6_SKIP_NOMAP   0x04UL          /* no mapping */
/* Reasons (SE6_SNAP[34] Why, 3.0.0.20; 0 = everything read): */
#define SE6_WHY_MAHB     0x01UL          /* m_ahb CLK_OFF=1 */
#define SE6_WHY_SAHB     0x02UL          /* s_ahb CLK_OFF=1 and not (HW_CTL + vote bit 7) */
#define SE6_WHY_CORE     0x04UL          /* core CLK_OFF=1 */
#define SE6_WHY_CORE2X   0x08UL          /* core_2x CLK_OFF=1 */
#define SE6_WHY_S6       0x10UL          /* CBCR s6 CLK_OFF=1 */
#define SE6_WHY_ROOT     0x20UL          /* RCG s6 ROOT_OFF=1 */
#define SE6_WHY_NOMAP    0x80UL          /* no mapping */

typedef struct _SE6_SNAP {               /* REG_BINARY Se6_Probe0 / Se6_Live: 32 DWORD */
    ULONG Ms, Skip, Vote, Gpll0, AhbM, AhbS, Core, Core2x;          /* 0..7 */
    ULONG Cbcr, RcgCmd, RcgCfg, RcgM, RcgN, RcgD;                   /* 8..13 */
    ULONG HwVer, GeniStatus, FwRev, HwParam0;                       /* 14..17 (0xFFFFFFFF = not read) */
    ULONG PinCtl[SE6_NPIN], PinIo[SE6_NPIN];                         /* 18..29 GPIO16..21 */
    ULONG Dfsr, PerfDfsr0;                                          /* 30..31 RCG+0x14 (bit0 DFS_EN), PERF_DFSR(0) */
    ULONG Gpll0Mode, Gpll0User, Why;                                /* 32..34 (3.0.0.20): MODE, USER_CTL, SE6_WHY_* */
    ULONG Rsv[4];                                                   /* 35..38 = 0 */
    ULONG Layout;                                                   /* 39 = PEP_BUILD */
} SE6_SNAP;
C_ASSERT(sizeof(SE6_SNAP) == 40 * sizeof(ULONG));
C_ASSERT(FIELD_OFFSET(SE6_SNAP, FwRev) == 16 * sizeof(ULONG));      /* w3.ps1 reads DWORD[16] */
C_ASSERT(FIELD_OFFSET(SE6_SNAP, Gpll0Mode) == 32 * sizeof(ULONG));

typedef struct _SE6_HW {
    PUCHAR G10, G52, G17, G23, Wrap, Se, Pin[SE6_NPIN];          /* G10 is always READONLY */
    BOOLEAN Rw;
} SE6_HW;

#define PEP_KIND_UART_SE6 1

static const PEP_ALLOW gSe6Id[] = { PEP_ALLOW_ENTRY(L"\\_SB.UAR7", FALSE) };

/* Parameters (DriverEntry) */
static ULONG    gSe6EnableRaw = 0xFFFFFFFFUL;    /* Se6Enable as read (absent => 0) */
static ULONG    gSe6ProbePar = 1, gSe6BtEnMode = 0, gSe6AllowHigh = 0, gSe6GateF1 = 0, gSe6HalfPar = 2;
static ULONG    gSe6TriesPrev = 0, gSe6Tries = 0, gSe6AutoKillPar = 0;   /* Se6_Tries / Se6_AutoKill from Parameters */
/* State */
static SE6_HW   gSe6;
static SE6_SNAP gSe6P0;                          /* DriverEntry probe (before any write) */
static KSPIN_LOCK gSe6Lock;
static volatile LONG gSe6On = 0;                 /* 1 -- UAR7 is serviced and hardware is written */
static ULONG    gSe6Why = 0xFFUL;                /* 0 enabled; 1 Se6Enable!=1; 2 auto-kill (Se6_Tries > 1); 4 no V2 bit or
                                                  * PoFx/control device failed; 5 mapping; 6 Se6_Tries not written;
                                                  * 7 Se6Probe=0 */
static ULONG    gSe6AutoKillNow = 0;             /* 1 -- auto-kill happened in this boot */
static NTSTATUS gSe6KillSt = PEP_NOT_TRIED, gSe6TriesSt = PEP_NOT_TRIED;
static NTSTATUS gSe6TriesClrSt = PEP_NOT_TRIED;   /* Se6_Tries=0 in IRP_MJ_SHUTDOWN (clean shutdown) */
static volatile LONG gSe6TriesPend = 0;          /* increment written to the hive, but ZwFlushKey has not yet succeeded */
static volatile LONG gSe6Durable = 0;            /* Se6_Tries increment is guaranteed on disk => hardware writes allowed */
static ULONG    gSe6DurMs = 0xFFFFFFFFUL;
static ULONG    gSe6Half = 1;                    /* actual: 1 -- HALF table */
static volatile LONG gSe6PrepN = 0, gSe6PrepRej = 0, gSe6PrepAcc = 0, gSe6RegComp = -1, gSe6RegFStates = -1;
static volatile LONG gSe6DState = -1, gSe6Fx = -1, gSe6FxN = 0;
static volatile LONG gSe6PcCount = 0, gSe6PcBad = 0, gSe6PcOther = 0, gSe6PcNotDur = 0, gSe6LastIdx = -1;
static volatile LONG gSe6LastHz = 0, gSe6LastFail = 0, gSe6Err = 0, gSe6ClkOnN = 0, gSe6ClkOffN = 0, gSe6VoteWr = 0;
static volatile LONG gSe6PinWr = 0, gSe6BtEn = 0, gSe6MaxIrql = 0;
static volatile LONG gSe6DfsSkip = 0;            /* SetRate did not write CFG/MND: RCG in DFS mode (DFSR bit0) */
static volatile LONG gSe6VoteLost = 0;           /* after writing the vote our bits are not visible (re-read) */
static volatile LONG gSe6PrepDefer = 0;          /* UAR7 PREPARE came before durable => run in Se6Tick */
static volatile LONG gSe6PrepLate = 0;           /* how many times the deferred preparation was run */
/* 3.0.0.20 */
static volatile LONG gSe6PrepRate = -1;          /* result of SetRate(2) in Se6Prepare (0 OK; 5 = clock did not turn on) */
static volatile LONG gSe6LastRes = -1;           /* result of the last frequency attempt (PREPARE or idx >= 2), 0 = OK */
static volatile LONG gSe6RateOkN = 0;            /* how many times the frequency was set */
static volatile LONG gSe6Gpll0Wr = 0, gSe6Gpll0Lost = 0;   /* vote 0x152018 bit0: writes / not visible after write */
static volatile LONG gSe6Gpll0Mode = -1;         /* GPLL0 MODE in the last Se6Gpll0OnLocked check */
static ULONG    gSe6DfsTbl[SE6_DFS_LEVELS * 3];  /* probe: PERF_DFSR/M/N of levels 0..7 (only if DFS_EN) */
static volatile LONG gShutN = 0;                 /* IRP_MJ_SHUTDOWN (Pep_ShutN) */
static WDFDEVICE gPnpDev = NULL;                 /* for PepFlush from the shutdown callback */

/* ---------------- 3.0.0.21: NoGate, keep-alive, UAR7 event ring, triage dump ---------------- */
static ULONG    gSe6NoGate = 0;                  /* Parameters\Se6NoGate: 1 -- F>0 log only, the clock is held */
static ULONG    gSe6RingZw = 0;                  /* Parameters\Se6RingZw: 1 -- ZwFlushKey every second if the ring has something new */
static ULONG    gSe6BtEnLowMs = 100;             /* Parameters\BtEnLowMs: 50..2000 ms of BT_EN low level */
static volatile LONG gSe6IgnF = 0;               /* how many F>0 were ignored (NoGate) */
static volatile LONG gSe6KeepN = 0, gSe6KeepFix = 0;   /* keep-alive checks / restores */
static volatile LONG gSe6KeepLast = 0;           /* vote 0x152008 at the last restore (before it) */
static volatile LONG gSe6RingZwN = 0;            /* flushes (ZwFlushKey) due to new ring events */
static volatile LONG gSe6LastZwSt = 0x7FFFFFFF;  /* status of the last ZwFlushKey in PepFlushLocked (previous flush) */
static volatile LONG gSe6TriageN = 0;            /* how many times the triage-dump callback handed out the ring */
static NTSTATUS gSe6BugCbSt = PEP_NOT_TRIED;     /* KbCallbackTriageDumpData registration: 0 OK, otherwise the reason */

/* ---------------- 3.0.0.22: Se6WaitDurableMs (cold boot: qcbtfmuart opens UAR7 before durable) ---------------- */
static ULONG    gSe6WaitMs = 0;                  /* Parameters\Se6WaitDurableMs 0..60000 (DriverEntry + at runtime) */
static KEVENT   gSe6DurEvt;                      /* NotificationEvent: durable reached (Se6SetDurable) */
static volatile LONG gSe6WaitN = 0, gSe6WaitOk = 0, gSe6WaitTo = 0, gSe6WaitMaxMs = 0, gSe6WaitSelf = 0;
static volatile LONG gSe6WaitGaveUp = 0;         /* 1 -- one wait has already timed out => as .21 from now on */

/* ---------------- 3.0.0.22 r2: measuring the durable moment (gate logic unchanged) ---------------- */
static volatile LONG gSe6FlushN = 0;             /* ZwFlushKey attempts for Se6_Tries (Se6Entry + Se6Tick) */
static volatile LONG gSe6FlushFailEv = 0, gSe6FlushOkEv = 0;   /* latches: FLUSH event only for the 1st failure / 1st success */
static volatile LONG gSe6FlushFirstOkMs = -1;    /* PepNowMs of the first successful flush (-1 = none yet) */
static volatile LONG gSe6PcNotDurN = 0;          /* PCTL refusals through the gate (PCTL only, not PREPARE) */
static volatile LONG gSe6PcNotDurFirstMs = -1, gSe6PcNotDurLastMs = -1;   /* PepNowMs of the first / last refusal */

/* Event types (Se6_Ring, Type in the upper 16 bits of the Tci word). A/B/C: see README.md. */
#define SE6_EV_PREPARE   1   /* A: 1 accepted / 0 rejected / 2 deferred until durable, B: Se6_PrepRate, C: PrepN      */
#define SE6_EV_ABANDON   2   /* A: accepted                                                                          */
#define SE6_EV_REGISTER  3   /* A: components, B: F-states of component 0                                            */
#define SE6_EV_DSTATE    4   /* A: DEVICE_POWER_STATE (1 = D0), B: Complete (0 before / 1 after), C: SystemTransition   */
#define SE6_EV_IDLE      5   /* A: DN<<31 | Comp<<16 | F, B: action (0 nothing, 1 clock on, 2 did not turn on, 3 turned off,
                              *    4 ignored by NoGate, 5 not durable), C: Vote 0x152008 after                     */
#define SE6_EV_PCTL      6   /* A: idx (0xFFFFFFFF = bad buffers), B: fail code (0 OK), C: NTSTATUS                  */
#define SE6_EV_PCTL_OTH  7   /* A: GUID.Data1 of a foreign control code                                                  */
#define SE6_EV_CLKON     8   /* A: Vote before, B: CBCR s6 before, C: 1 turned on within <= 200 us / 0 no (only if it was off) */
#define SE6_EV_CLKOFF    9   /* A: Vote after, B: CBCR s6 after                                                       */
#define SE6_EV_RATE     10   /* A: idx, B: code (0 OK), C: Hz (0 on failure)                                         */
#define SE6_EV_BTEN     11   /* A: phase (0 low, 1 high, 2 done), B: TLMM ctl GPIO21, C: in_out GPIO21        */
#define SE6_EV_KEEPFIX  12   /* A: Vote before, B: CBCR s6 before, C: GPLL0 vote 0x152018 before                                 */
#define SE6_EV_SHUTDOWN 13   /* A: Pep_ShutN                                                                         */
#define SE6_EV_WAIT     14   /* 3.0.0.22, A: 0 durable+done / 1 durable, BT_EN not 2 / 2 timeout / 3 did not wait (latch),
                              *    B: waited ms, C: PCTL idx                                                           */
#define SE6_EV_DURABLE  15   /* 3.0.0.22, A: who (1 DriverEntry, 2 Se6Tick, 3 the waiting PCTL thread), B: Se6_DurMs, C: 0   */
#define SE6_EV_FLUSH    16   /* 3.0.0.22 r2, ZwFlushKey Se6_Tries: only the 1st failure and 1st success. A: who (1 Se6Entry,
                              *    2 Se6Tick), B: NTSTATUS, C: attempt no. (Se6_FlushN)                                  */

#define SE6_RING_N       64
#define SE6_RING_MAGIC   0x47525336UL    /* "6SRG" */
typedef struct _SE6_REC {                /* 24 bytes */
    ULONG Seq;                           /* 1.. (0 = record empty or being written); slot = (Seq - 1) % 64 */
    ULONG Ms;                            /* KeQueryInterruptTime / 10000 (ms since OS start) */
    ULONG Tci;                           /* Type << 16 | CPU << 8 | IRQL */
    ULONG A, B, C;
} SE6_REC;
typedef struct _SE6_RING {               /* REG_BINARY Se6_Ring = 16 + 64 * 24 = 1552 bytes */
    ULONG Magic;                         /* SE6_RING_MAGIC */
    ULONG Layout;                        /* PEP_BUILD */
    ULONG Seq;                           /* total number of events (next = Seq + 1) */
    ULONG Torn;                          /* records that were being rewritten during the snapshot (Seq zeroed in the snapshot) */
    SE6_REC R[SE6_RING_N];
} SE6_RING;
C_ASSERT(sizeof(SE6_REC) == 24);
C_ASSERT(sizeof(SE6_RING) == 16 + SE6_RING_N * 24);

static SE6_REC  gSe6Ring[SE6_RING_N];            /* live ring (driver non-pageable memory) */
static volatile LONG gSe6RingSeq = 0;            /* last issued Seq */
static volatile LONG gSe6RingFlushed = 0;        /* Seq at the time of the last Se6Flush */
static SE6_RING gSe6RingSnap;                    /* snapshot for the registry (only under gFlushLock, PASSIVE) */

/* Any IRQL <= HIGH_LEVEL, no blocking and no allocations. */
static VOID Se6Ring(_In_ ULONG Type, _In_ ULONG A, _In_ ULONG B, _In_ ULONG C)
{
    LONG s = InterlockedIncrement(&gSe6RingSeq);
    SE6_REC *r = &gSe6Ring[((ULONG)s - 1UL) % SE6_RING_N];

    InterlockedExchange((volatile LONG *)&r->Seq, 0);         /* full barrier: "being written" is visible before the fields */
    r->Ms = (ULONG)(KeQueryInterruptTime() / 10000);
    r->Tci = ((Type & 0xFFFFUL) << 16) | ((KeGetCurrentProcessorNumberEx(NULL) & 0xFFUL) << 8) |
             ((ULONG)KeGetCurrentIrql() & 0xFFUL);
    r->A = A;
    r->B = B;
    r->C = C;
    InterlockedExchange((volatile LONG *)&r->Seq, s);         /* full barrier: the fields are visible before Seq */
}

/* PASSIVE (Se6Flush under gFlushLock): consistent snapshot; a record that was being rewritten -- Seq = 0 and Torn++. */
static VOID Se6RingSnapshot(VOID)
{
    ULONG i, s1, s2;
    SE6_RING *d = &gSe6RingSnap;

    d->Magic = SE6_RING_MAGIC;
    d->Layout = PEP_BUILD;
    d->Seq = (ULONG)InterlockedCompareExchange(&gSe6RingSeq, 0, 0);
    d->Torn = 0;
    for (i = 0; i < SE6_RING_N; i++) {
        s1 = (ULONG)InterlockedCompareExchange((volatile LONG *)&gSe6Ring[i].Seq, 0, 0);
        d->R[i].Ms = gSe6Ring[i].Ms;
        d->R[i].Tci = gSe6Ring[i].Tci;
        d->R[i].A = gSe6Ring[i].A;
        d->R[i].B = gSe6Ring[i].B;
        d->R[i].C = gSe6Ring[i].C;
        s2 = (ULONG)InterlockedCompareExchange((volatile LONG *)&gSe6Ring[i].Seq, 0, 0);
        if (s1 != s2 || (s1 != 0 && ((s1 - 1UL) % SE6_RING_N) != i)) {
            d->R[i].Seq = 0;
            d->Torn++;
        } else {
            d->R[i].Seq = s1;
        }
    }
}

static BOOLEAN Se6RingDirty(VOID)
{
    return (BOOLEAN)(InterlockedCompareExchange(&gSe6RingSeq, 0, 0) != InterlockedCompareExchange(&gSe6RingFlushed, 0, 0));
}

/* ---- KbCallbackTriageDumpData: the ring, counter and SE6 probe end up in the minidump (BSOD). ----
 * Ke{InitializeTriageDumpDataArray,AddTriageDumpDataBlock} via MmGetSystemRoutineAddress (absent => no callback,
 * the driver still loads). The array is static (a callback at HIGH_LEVEL cannot allocate), filled once at registration. */
typedef NTSTATUS (NTAPI *PFN_KE_TDD_INIT)(PKTRIAGE_DUMP_DATA_ARRAY, ULONG);
typedef NTSTATUS (NTAPI *PFN_KE_TDD_ADD)(PKTRIAGE_DUMP_DATA_ARRAY, PVOID, SIZE_T);
#define SE6_TDD_BLOCKS 4
static ULONG64  gSe6TddBuf[(sizeof(KTRIAGE_DUMP_DATA_ARRAY) + SE6_TDD_BLOCKS * sizeof(KADDRESS_RANGE) + 7) / 8];
static KBUGCHECK_REASON_CALLBACK_RECORD gSe6BugRec;
static volatile LONG gSe6BugOn = 0;

/* Without "KBUGCHECK_REASON_CALLBACK_ROUTINE Se6BugCb;": in wdm.h the Record parameter is a struct declared in the prototype (in clang this is a
 * different type from PKBUGCHECK_REASON_CALLBACK_RECORD) => explicit cast at registration; the ABI is the same. */
static VOID Se6BugCb(KBUGCHECK_CALLBACK_REASON Reason, PKBUGCHECK_REASON_CALLBACK_RECORD Record, PVOID Data, ULONG Len)
{
    PKBUGCHECK_TRIAGE_DUMP_DATA t = (PKBUGCHECK_TRIAGE_DUMP_DATA)Data;
    UNREFERENCED_PARAMETER(Record);
    if (Reason != KbCallbackTriageDumpData || t == NULL || Len < sizeof(KBUGCHECK_TRIAGE_DUMP_DATA)) return;
    if ((t->Flags & KB_TRIAGE_DUMP_DATA_FLAG_BUGCHECK_ACTIVE) == 0) return;
    gSe6TriageN++;                                   /* HIGH_LEVEL, one processor: no interlocked */
    t->DataArray = (PKTRIAGE_DUMP_DATA_ARRAY)gSe6TddBuf;
}

static VOID Se6BugReg(VOID)
{
    DECLARE_CONST_UNICODE_STRING(nInit, L"KeInitializeTriageDumpDataArray");
    DECLARE_CONST_UNICODE_STRING(nAdd, L"KeAddTriageDumpDataBlock");
    PFN_KE_TDD_INIT fInit;
    PFN_KE_TDD_ADD fAdd;
    PKTRIAGE_DUMP_DATA_ARRAY a = (PKTRIAGE_DUMP_DATA_ARRAY)gSe6TddBuf;
    NTSTATUS st;

    if (gSe6BugOn != 0) return;
    fInit = (PFN_KE_TDD_INIT)MmGetSystemRoutineAddress((PUNICODE_STRING)&nInit);
    fAdd = (PFN_KE_TDD_ADD)MmGetSystemRoutineAddress((PUNICODE_STRING)&nAdd);
    if (fInit == NULL || fAdd == NULL) { gSe6BugCbSt = STATUS_PROCEDURE_NOT_FOUND; return; }
    st = fInit(a, (ULONG)sizeof(gSe6TddBuf));
    if (NT_SUCCESS(st)) st = fAdd(a, gSe6Ring, sizeof(gSe6Ring));
    if (NT_SUCCESS(st)) st = fAdd(a, (PVOID)&gSe6RingSeq, sizeof(gSe6RingSeq));
    if (NT_SUCCESS(st)) st = fAdd(a, &gSe6P0, sizeof(gSe6P0));
    if (!NT_SUCCESS(st)) { gSe6BugCbSt = st; return; }
    KeInitializeCallbackRecord(&gSe6BugRec);
    if (!KeRegisterBugCheckReasonCallback(&gSe6BugRec, (PKBUGCHECK_REASON_CALLBACK_ROUTINE)Se6BugCb, KbCallbackTriageDumpData, (PUCHAR)"elishpep_se6")) {
        gSe6BugCbSt = STATUS_UNSUCCESSFUL;
        return;
    }
    InterlockedExchange(&gSe6BugOn, 1);
    gSe6BugCbSt = STATUS_SUCCESS;
}

static VOID Se6BugUnreg(VOID)                        /* PepEvtDriverUnload */
{
    if (InterlockedExchange(&gSe6BugOn, 0) != 0) (VOID)KeDeregisterBugCheckReasonCallback(&gSe6BugRec);
}

static BOOLEAN PepIsUar7(_In_opt_ PCUNICODE_STRING Id)
{
    return PepMatch(Id, gSe6Id, ARRAYSIZE(gSe6Id));
}

static ULONG Se6Rd(_In_opt_ PUCHAR Base, _In_ ULONG Off)
{
    return (Base != NULL) ? PepRd(Base, Off) : 0xFFFFFFFFUL;
}

static VOID Se6Wr(_In_ PUCHAR Base, _In_ ULONG Off, _In_ ULONG V)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(Base + (Off & ~3UL)), V);
}

static VOID Se6Unmap(VOID)
{
    ULONG i;
    PepUnmap(&gSe6.G10);
    PepUnmap(&gSe6.G52);
    PepUnmap(&gSe6.G17);
    PepUnmap(&gSe6.G23);
    PepUnmap(&gSe6.Wrap);
    PepUnmap(&gSe6.Se);
    for (i = 0; i < SE6_NPIN; i++) PepUnmap(&gSe6.Pin[i]);
    gSe6.Rw = FALSE;
}

/* PASSIVE (DriverEntry). Rw: GCC 0x152000/0x117000 and TLMM are RW; the rest (0x100000, 0x123000, wrapper, SE6) is always READONLY. */
static BOOLEAN Se6Map(_In_ BOOLEAN Rw)
{
    BOOLEAN fb;
    ULONG i;

    gSe6.Rw = Rw;
    gSe6.G10 = PepMap(SE6_PA_GCC00, FALSE, &fb);
    gSe6.G52 = PepMap(SE6_PA_GCC52, Rw, &fb);
    gSe6.G17 = PepMap(SE6_PA_GCC17, Rw, &fb);
    gSe6.G23 = PepMap(SE6_PA_GCC23, FALSE, &fb);
    gSe6.Wrap = PepMap(SE6_PA_WRAP0, FALSE, &fb);
    gSe6.Se = PepMap(SE6_PA_SE6, FALSE, &fb);
    for (i = 0; i < SE6_NPIN; i++) gSe6.Pin[i] = PepMap(SE6_PA_TLMM_N + 0x1000ULL * (SE6_GPIO0 + i), Rw, &fb);
    for (i = 0; i < SE6_NPIN; i++) if (gSe6.Pin[i] == NULL) return FALSE;
    return (gSe6.G10 != NULL && gSe6.G52 != NULL && gSe6.G17 != NULL && gSe6.G23 != NULL && gSe6.Wrap != NULL && gSe6.Se != NULL);
}

/* 3.0.0.20: is the branch clocked? CLK_OFF=0 -- yes. For a branch with hwcg (s_ahb only): HW_CTL=1 and our vote bit => yes, even
 * if CLK_OFF=1 (hardware gating when idle; a bus access turns the clock on by itself) -- Linux clk_branch_wait() does not check
 * halt in hwcg mode (clk-branch.c clk_branch_in_hwcg_mode). Without a vote the HW_CTL bit means nothing => off. */
static BOOLEAN Se6BranchOn(_In_ ULONG Cbcr, _In_ BOOLEAN Hwcg, _In_ ULONG Vote, _In_ ULONG VoteBit)
{
    if (Cbcr == 0xFFFFFFFFUL) return FALSE;
    if ((Cbcr & SE6_CLK_OFF) == 0) return TRUE;
    return (Hwcg && (Cbcr & SE6_CBCR_HWCG) != 0 && (Vote & VoteBit) == VoteBit);
}

/* READ only. GCC/TLMM -- always (GCC and TLMM are always alive). Wrapper -- only if m_ahb/s_ahb are clocked (Se6BranchOn);
 * SE6 -- only if core, core_2x, CBCR s6 (CLK_OFF=0) and the root RCG s6 are also enabled (an unclocked QUP access =
 * bus hang). */
static VOID Se6Snap(_Out_ SE6_SNAP *s)
{
    ULONG i, w = 0;

    RtlFillMemory(s, sizeof(*s), 0xFF);
    RtlZeroMemory(s->Rsv, sizeof(s->Rsv));
    s->Layout = PEP_BUILD;
    s->Ms = PepNowMs();
    s->Skip = 0;
    if (gSe6.G52 == NULL || gSe6.G17 == NULL || gSe6.G23 == NULL) {
        s->Skip = SE6_SKIP_NOMAP;
        s->Why = SE6_WHY_NOMAP;
        return;
    }
    s->Vote = Se6Rd(gSe6.G52, SE6_O_VOTE);
    s->Gpll0 = Se6Rd(gSe6.G52, SE6_O_GPLL0);
    s->Gpll0Mode = Se6Rd(gSe6.G10, SE6_O_PLL_MODE);
    s->Gpll0User = Se6Rd(gSe6.G10, SE6_O_PLL_USER);
    s->AhbM = Se6Rd(gSe6.G17, SE6_O_AHB_M);
    s->AhbS = Se6Rd(gSe6.G17, SE6_O_AHB_S);
    s->Core = Se6Rd(gSe6.G23, SE6_O_CORE);
    s->Core2x = Se6Rd(gSe6.G23, SE6_O_CORE2X);
    s->Cbcr = Se6Rd(gSe6.G17, SE6_O_CBCR);
    s->RcgCmd = Se6Rd(gSe6.G17, SE6_O_RCG);
    s->RcgCfg = Se6Rd(gSe6.G17, SE6_O_RCG + 0x4);
    s->RcgM = Se6Rd(gSe6.G17, SE6_O_RCG + 0x8);
    s->RcgN = Se6Rd(gSe6.G17, SE6_O_RCG + 0xC);
    s->RcgD = Se6Rd(gSe6.G17, SE6_O_RCG + 0x10);
    s->Dfsr = Se6Rd(gSe6.G17, SE6_O_DFSR);
    s->PerfDfsr0 = Se6Rd(gSe6.G17, SE6_O_PERF(0));
    for (i = 0; i < SE6_NPIN; i++) {
        s->PinCtl[i] = Se6Rd(gSe6.Pin[i], 0x0);
        s->PinIo[i] = Se6Rd(gSe6.Pin[i], 0x4);
    }
    if (!Se6BranchOn(s->AhbM, FALSE, s->Vote, SE6_VOTE_MAHB)) w |= SE6_WHY_MAHB;
    if (!Se6BranchOn(s->AhbS, TRUE, s->Vote, SE6_VOTE_SAHB)) w |= SE6_WHY_SAHB;
    if (!Se6BranchOn(s->Core, FALSE, 0, 0)) w |= SE6_WHY_CORE;
    if (!Se6BranchOn(s->Core2x, FALSE, 0, 0)) w |= SE6_WHY_CORE2X;
    if (!Se6BranchOn(s->Cbcr, FALSE, 0, 0)) w |= SE6_WHY_S6;
    if (s->RcgCmd == 0xFFFFFFFFUL || (s->RcgCmd & SE6_RCG_ROOT_OFF) != 0) w |= SE6_WHY_ROOT;
    s->Why = w;
    if ((w & (SE6_WHY_MAHB | SE6_WHY_SAHB)) != 0) {
        s->Skip |= SE6_SKIP_AHB | SE6_SKIP_SE;
        return;
    }
    s->HwVer = Se6Rd(gSe6.Wrap, SE6_O_HWVER);
    if (w != 0) {
        s->Skip |= SE6_SKIP_SE;
        return;
    }
    s->GeniStatus = Se6Rd(gSe6.Se, SE6_O_GSTATUS);
    s->FwRev = Se6Rd(gSe6.Se, SE6_O_FWREV);
    s->HwParam0 = Se6Rd(gSe6.Se, SE6_O_HWPAR0);
}

/* ---------------- hardware write: only gSe6On && gSe6Durable && RW mapping; call under gSe6Lock ---------------- */

static BOOLEAN Se6CanWrite(VOID)
{
    return (gSe6On != 0 && gSe6Durable != 0 && gSe6.Rw && gSe6.G52 != NULL && gSe6.G17 != NULL);
}

/* Vote (Off = 0x008: 0x152008 is shared -- touch ORs 6-9,14, pipabl ORs 18-21,25; Off = 0x018: GPLL0, nobody else in HLOS):
 * a read+write pair at HIGH_LEVEL (no interrupts or preemption on this CPU, the window is two instructions), then
 * a re-read; our bits not visible => one more attempt. */
static VOID Se6VoteSetLocked(_In_ ULONG Off, _In_ ULONG Bits, _In_ BOOLEAN Set, _Inout_ volatile LONG *Wr,
                             _Inout_ volatile LONG *Lost)
{
    KIRQL old;
    ULONG v, try_;

    for (try_ = 0; try_ < 2; try_++) {
        KeRaiseIrql(HIGH_LEVEL, &old);
        v = Se6Rd(gSe6.G52, Off);
        if (Set ? ((v & Bits) != Bits) : ((v & Bits) != 0)) {
            Se6Wr(gSe6.G52, Off, Set ? (v | Bits) : (v & ~Bits));
            InterlockedIncrement(Wr);
        }
        v = Se6Rd(gSe6.G52, Off);
        KeLowerIrql(old);
        if (Set ? ((v & Bits) == Bits) : ((v & Bits) == 0)) return;
        InterlockedIncrement(Lost);
    }
}

/* 3.0.0.20: GPLL0 (parent gpll0_out_even for RCG s6). The APPS vote is only OR, NEVER cleared (Linux does the same,
 * clk_enable_regmap for gpll0); then the PLL state as in clk-alpha-pll.c clk_trion_pll_enable(): FSM mode => ACTIVE_FLAG,
 * otherwise LOCK_DET + OUTCTRL (we do not enable the PLL ourselves -- only check). <= 200 us. */
static BOOLEAN Se6Gpll0OnLocked(VOID)
{
    ULONG t, m = 0xFFFFFFFFUL, want;

    if (gSe6.G10 == NULL) return FALSE;
    Se6VoteSetLocked(SE6_O_GPLL0, SE6_GPLL0_VOTE, TRUE, &gSe6Gpll0Wr, &gSe6Gpll0Lost);
    for (t = 0; t < 200; t++) {
        m = Se6Rd(gSe6.G10, SE6_O_PLL_MODE);
        want = (m & SE6_PLL_FSM) ? SE6_PLL_ACTIVE : (SE6_PLL_LOCK | SE6_PLL_OUTCTRL);
        if (m != 0xFFFFFFFFUL && (m & want) == want) {
            InterlockedExchange(&gSe6Gpll0Mode, (LONG)m);
            return TRUE;
        }
        KeStallExecutionProcessor(1);
    }
    InterlockedExchange(&gSe6Gpll0Mode, (LONG)m);
    return FALSE;
}

static BOOLEAN Se6ClockOnLocked(VOID)
{
    ULONG t;
    ULONG v0 = Se6Rd(gSe6.G52, SE6_O_VOTE), c0 = Se6Rd(gSe6.G17, SE6_O_CBCR);   /* 3.0.0.21: for the ring */
    BOOLEAN was = ((v0 & (SE6_VOTE_WRAP0 | SE6_VOTE_S6)) == (SE6_VOTE_WRAP0 | SE6_VOTE_S6) && (c0 & SE6_CLK_OFF) == 0);

    Se6VoteSetLocked(SE6_O_VOTE, SE6_VOTE_WRAP0 | SE6_VOTE_S6, TRUE, &gSe6VoteWr, &gSe6VoteLost);   /* OR only; 6-9 and touch */
    for (t = 0; t < 200; t++) {                                          /* <= 200 us */
        if ((Se6Rd(gSe6.G17, SE6_O_CBCR) & SE6_CLK_OFF) == 0) {
            InterlockedIncrement(&gSe6ClkOnN);
            if (!was) Se6Ring(SE6_EV_CLKON, v0, c0, 1);                  /* only a real turn-on */
            return TRUE;
        }
        KeStallExecutionProcessor(1);
    }
    InterlockedIncrement(&gSe6Err);
    Se6Ring(SE6_EV_CLKON, v0, c0, 0);
    return FALSE;
}

static VOID Se6ClockOffLocked(VOID)                                     /* bit 16 only */
{
    Se6VoteSetLocked(SE6_O_VOTE, SE6_VOTE_S6, FALSE, &gSe6VoteWr, &gSe6VoteLost);
    InterlockedIncrement(&gSe6ClkOffN);
    Se6Ring(SE6_EV_CLKOFF, Se6Rd(gSe6.G52, SE6_O_VOTE), Se6Rd(gSe6.G17, SE6_O_CBCR), 0);
}

static const SE6_RCG *Se6Row(_In_ ULONG Idx)
{
    const SE6_RCG *t = gSe6Half ? gSe6RcgHalf : gSe6RcgFull;
    ULONG i, n = gSe6Half ? ARRAYSIZE(gSe6RcgHalf) : ARRAYSIZE(gSe6RcgFull);
    for (i = 0; i < n; i++) if (t[i].Idx == Idx) return &t[i];
    return NULL;
}

/* 1 = no row, 2 = forbidden row, 3 = GPLL0 not active after our vote (0x152018 bit0 + MODE, 3.0.0.20),
 * 4 = UPDATE did not clear within 500 us,
 * 6 = RCG in DFS mode (DFSR bit0): the hardware ignores CFG/M/N, the SE chooses the frequency (SE_GENI_CLK_SEL) => not written */
static ULONG Se6SetRateLocked0(_In_ ULONG Idx)
{
    const SE6_RCG *r = Se6Row(Idx);
    ULONG cfg, t, o = SE6_O_RCG;

    if (r == NULL) return 1;
    if (r->Origin == SE6_ORIGIN_CALC) return 2;
    if ((Idx >= 10 || r->Origin == SE6_ORIGIN_S0) && gSe6AllowHigh != 1) return 2;
    if (!Se6Gpll0OnLocked()) return 3;                                    /* 3.0.0.20: we vote ourselves + MODE */
    if ((Se6Rd(gSe6.G17, SE6_O_DFSR) & SE6_DFS_EN) != 0) {               /* review item 2 */
        InterlockedIncrement(&gSe6DfsSkip);
        return 6;
    }
    Se6Wr(gSe6.G17, o + 0x8, (Se6Rd(gSe6.G17, o + 0x8) & ~SE6_MND_MASK) | (r->M & SE6_MND_MASK));
    Se6Wr(gSe6.G17, o + 0xC, (Se6Rd(gSe6.G17, o + 0xC) & ~SE6_MND_MASK) | (r->N & SE6_MND_MASK));
    Se6Wr(gSe6.G17, o + 0x10, (Se6Rd(gSe6.G17, o + 0x10) & ~SE6_MND_MASK) | (r->D & SE6_MND_MASK));
    cfg = (Se6Rd(gSe6.G17, o + 0x4) & ~SE6_RCG_CFG_MASK) | (r->Cfg & SE6_RCG_CFG_MASK);
    Se6Wr(gSe6.G17, o + 0x4, cfg);
    Se6Wr(gSe6.G17, o, Se6Rd(gSe6.G17, o) | SE6_RCG_UPDATE);
    for (t = 0; t < 500; t++) {                                           /* clk-rcg2.c update_config: 500 x 1 us */
        if ((Se6Rd(gSe6.G17, o) & SE6_RCG_UPDATE) == 0) {
            InterlockedExchange(&gSe6LastHz, (LONG)r->Hz);
            InterlockedIncrement(&gSe6RateOkN);
            return 0;
        }
        KeStallExecutionProcessor(1);
    }
    InterlockedIncrement(&gSe6Err);
    return 4;
}

/* 3.0.0.21: same logic + RATE event (idx, code, Hz). */
static ULONG Se6SetRateLocked(_In_ ULONG Idx)
{
    ULONG res = Se6SetRateLocked0(Idx);
    Se6Ring(SE6_EV_RATE, Idx, res, (res == 0) ? (ULONG)gSe6LastHz : 0UL);
    return res;
}

static VOID Se6PinsLocked(VOID)                                        /* idx 0 and 1 (identical in DTB and DSDT) */
{
    ULONG i;
    for (i = 0; i < 4; i++) {
        if (Se6Rd(gSe6.Pin[i], 0x0) != gSe6PinCfg[i]) {
            Se6Wr(gSe6.Pin[i], 0x0, gSe6PinCfg[i]);
            InterlockedIncrement(&gSe6PinWr);
        }
    }
}

/* PASSIVE, outside the lock. BtEnMode=1 only, once per boot. GPIO20 (WLAN_EN) is not touched. */
static VOID Se6BtEnHigh(VOID)
{
    LARGE_INTEGER d;
    PUCHAR p = gSe6.Pin[SE6_BTEN_GPIO - SE6_GPIO0];

    if (gSe6BtEnMode != 1 || p == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL || !Se6CanWrite()) return;
    if (InterlockedCompareExchange(&gSe6BtEn, 1, 0) != 0) return;
    Se6Wr(p, 0x4, 0);                                  /* io: out = 0 */
    Se6Wr(p, 0x0, SE6_BTEN_CFG);                       /* output, 16 mA */
    Se6Ring(SE6_EV_BTEN, 0, Se6Rd(p, 0x0), Se6Rd(p, 0x4));
    d.QuadPart = -10LL * 1000 * (LONGLONG)gSe6BtEnLowMs;   /* 3.0.0.21: BtEnLowMs (default 100 ms, pwrseq) */
    KeDelayExecutionThread(KernelMode, FALSE, &d);
    Se6Wr(p, 0x4, 2);                                  /* io bit1 = 1 => BT_EN high */
    Se6Ring(SE6_EV_BTEN, 1, Se6Rd(p, 0x0), Se6Rd(p, 0x4));
    d.QuadPart = -10LL * 1000 * 100;
    KeDelayExecutionThread(KernelMode, FALSE, &d);     /* +100 ms for the chip ROM start [guess] */
    InterlockedExchange(&gSe6BtEn, 2);
    Se6Ring(SE6_EV_BTEN, 2, Se6Rd(p, 0x0), Se6Rd(p, 0x4));
}

/* PREPARE_DEVICE (PASSIVE): clock + 7.37/3.69 MHz (index 2) + pins; then BT_EN (BtEnMode=1). */
static VOID Se6Prepare(VOID)
{
    KIRQL old;
    ULONG res;
    if (!Se6CanWrite()) {
        InterlockedIncrement(&gSe6PcNotDur);
        if (gSe6On == 0) return;
        InterlockedExchange(&gSe6PrepDefer, 1);              /* review item 7: Se6Tick will run it after durable */
        Se6Ring(SE6_EV_PREPARE, 2, (ULONG)gSe6PrepRate, (ULONG)gSe6PrepN);   /* 3.0.0.21 */
        /* r2 (race): durable may have become 1 between the check above and the flag -- check again; whoever takes
         * the flag first (here or Se6Tick) does the preparation. Repeating is safe: a write only if the value differs, BT_EN once. */
        if (!Se6CanWrite() || InterlockedExchange(&gSe6PrepDefer, 0) == 0) return;
        InterlockedIncrement(&gSe6PrepLate);
    }
    KeAcquireSpinLock(&gSe6Lock, &old);
    res = Se6ClockOnLocked() ? Se6SetRateLocked(2) : 5UL;              /* 3.0.0.20: the result is not discarded */
    InterlockedExchange(&gSe6PrepRate, (LONG)res);
    InterlockedExchange(&gSe6LastRes, (LONG)res);
    Se6PinsLocked();
    KeReleaseSpinLock(&gSe6Lock, old);
    Se6BtEnHigh();
}

/* NOTIFY_COMPONENT_IDLE_STATE (<= DISPATCH). Component 0: F0 before the driver => clock; F1 after the driver => only with Se6GateOnF1.
 * 3.0.0.21: Se6NoGate=1 => any F>0 is log only (clock/vote/GPLL0 held), F0 => also the GPLL0 vote. Completed=TRUE
 * is set by the caller (elishpep.c) synchronously -- PoFx does not wait for the PEP. Every UAR7 notification => an IDLE event. */
static VOID Se6IdleState(_In_ ULONG Component, _In_ ULONG IdleState, _In_ BOOLEAN DriverNotified)
{
    KIRQL old;
    ULONG act = 0, fx = ((DriverNotified ? 1UL : 0UL) << 31) | ((Component & 0x7FFFUL) << 16) | (IdleState & 0xFFFFUL);

    InterlockedExchange(&gSe6Fx, (LONG)fx);
    InterlockedIncrement(&gSe6FxN);
    if (Component != 0) {
        act = 0;
    } else if (!Se6CanWrite()) {
        act = 5;
    } else if (IdleState == 0 && !DriverNotified) {
        KeAcquireSpinLock(&gSe6Lock, &old);
        act = Se6ClockOnLocked() ? 1UL : 2UL;
        if (gSe6NoGate == 1) (VOID)Se6Gpll0OnLocked();
        KeReleaseSpinLock(&gSe6Lock, old);
    } else if (IdleState >= 1 && gSe6NoGate == 1) {
        InterlockedIncrement(&gSe6IgnF);
        act = 4;
    } else if (IdleState == 1 && DriverNotified && gSe6GateF1 == 1) {
        KeAcquireSpinLock(&gSe6Lock, &old);
        Se6ClockOffLocked();
        KeReleaseSpinLock(&gSe6Lock, old);
        act = 3;
    }
    Se6Ring(SE6_EV_IDLE, fx, act, (gSe6.G52 != NULL) ? Se6Rd(gSe6.G52, SE6_O_VOTE) : 0xFFFFFFFFUL);
}

/* 3.0.0.22: durable exactly once (whoever is first): stamp, ring event, signal to waiters, flush. <= DISPATCH. */
static VOID Se6SetDurable(_In_ ULONG Who)
{
    if (InterlockedCompareExchange(&gSe6Durable, 1, 0) != 0) return;
    gSe6DurMs = (Who == 1) ? 0UL : PepNowMs();
    Se6Ring(SE6_EV_DURABLE, Who, gSe6DurMs, 0);
    (VOID)KeSetEvent(&gSe6DurEvt, IO_NO_INCREMENT, FALSE);
    InterlockedExchange(&gFlushNow, 1);
}

/* 3.0.0.22 r2: accounting of the ZwFlushKey attempt for Se6_Tries; into the ring -- only the first failure and first success. <= DISPATCH. */
static VOID Se6FlushNote(_In_ ULONG Who, _In_ NTSTATUS St)
{
    LONG n = InterlockedIncrement(&gSe6FlushN);

    if (NT_SUCCESS(St)) {
        if (InterlockedCompareExchange(&gSe6FlushOkEv, 1, 0) == 0) {
            InterlockedExchange(&gSe6FlushFirstOkMs, (LONG)PepNowMs());
            Se6Ring(SE6_EV_FLUSH, Who, (ULONG)St, (ULONG)n);
        }
    } else if (InterlockedCompareExchange(&gSe6FlushFailEv, 1, 0) == 0) {
        Se6Ring(SE6_EV_FLUSH, Who, (ULONG)St, (ULONG)n);
    }
}

#if SE6_WAIT_ALLOWED

/* 3.0.0.22: UAR7 PCTL before durable at PASSIVE_LEVEL and Se6WaitDurableMs > 0 => wait instead of C00000A3.
 * No deadlock: durable does NOT depend on the timer thread -- this thread itself tries ZwFlushKey on Services\elishpep\Parameters
 * (the same as Se6Tick: PepParamFlush), every <= 200 ms; in parallel Se6Tick (WDF passive timer, OS worker thread) may also
 * set durable and wake us through gSe6DurEvt. No PEP locks are held here (called from PepDpmNotify without gLock/
 * gSe6Lock). After durable the deferred PREPARE (clock, row 2, pins, BT_EN) is run by this same thread if Se6Tick has not yet
 * taken it, otherwise we wait for Se6_BtEn=2. Timeout => latch gSe6WaitGaveUp (from then on as .21 at once, without 49 x N). */
static BOOLEAN Se6WaitDurable(_In_ ULONG Idx)
{
    ULONG lim = gSe6WaitMs, t0, el, step, res;
    LARGE_INTEGER to;

    if (lim == 0 || KeGetCurrentIrql() != PASSIVE_LEVEL || gSe6On == 0 || !gSe6.Rw) return FALSE;
    if (gSe6WaitGaveUp != 0) {
        Se6Ring(SE6_EV_WAIT, 3, 0, Idx);
        return FALSE;
    }
    InterlockedIncrement(&gSe6WaitN);
    t0 = PepNowMs();
    for (;;) {
        if (gSe6Durable == 0 && gSe6TriesPend != 0 && NT_SUCCESS(PepParamFlush())) {
            InterlockedIncrement(&gSe6WaitSelf);
            Se6SetDurable(3);
        }
        el = PepNowMs() - t0;
        if (gSe6Durable != 0 || el >= lim) break;
        step = lim - el;
        if (step > 200) step = 200;
        to.QuadPart = -10LL * 1000 * (LONGLONG)step;
        (VOID)KeWaitForSingleObject(&gSe6DurEvt, Executive, KernelMode, FALSE, &to);
    }
    if (gSe6Durable == 0) {
        InterlockedExchange(&gSe6WaitGaveUp, 1);
        InterlockedIncrement(&gSe6WaitTo);
        PepMaxL(&gSe6WaitMaxMs, (LONG)el);
        Se6Ring(SE6_EV_WAIT, 2, el, Idx);
        return FALSE;
    }
    if (gSe6PrepDefer != 0 && InterlockedExchange(&gSe6PrepDefer, 0) != 0 && gSe6On != 0) {
        InterlockedIncrement(&gSe6PrepLate);
        Se6Prepare();                                         /* PASSIVE; BT_EN -- once per boot (gSe6BtEn) */
    }
    while (gSe6BtEnMode == 1 && gSe6PrepAcc != 0 && gSe6BtEn != 2 && PepNowMs() - t0 < lim) {
        to.QuadPart = -10LL * 1000 * 50;
        (VOID)KeDelayExecutionThread(KernelMode, FALSE, &to);
    }
    res = (gSe6BtEnMode != 1 || gSe6PrepAcc == 0 || gSe6BtEn == 2) ? 0UL : 1UL;
    el = PepNowMs() - t0;
    InterlockedIncrement(&gSe6WaitOk);
    PepMaxL(&gSe6WaitMaxMs, (LONG)el);
    Se6Ring(SE6_EV_WAIT, res, el, Idx);
    return Se6CanWrite();
}
#endif /* SE6_WAIT_ALLOWED */

/* POWER_CONTROL_REQUEST (<= DISPATCH). qcuart8180 contract: In = {0, idx}, success <=> STATUS_SUCCESS and
 * Out = {3, 0, idx}. idx 0/1 = pins, 2..13 = SE frequency (FULL/HALF table). Another GUID -- as .18 (NOT_SUPPORTED). */
static VOID Se6PowerControl(_Inout_ PPEP_POWER_CONTROL_REQUEST c)
{
    const ULONG *in = (const ULONG *)c->InBuffer;
    ULONG *out = (ULONG *)c->OutBuffer;
    ULONG idx, fail = 0, now;
    LONG nd;
    KIRQL old;

    c->BytesReturned = 0;
    if (c->PowerControlCode == NULL || !IsEqualGUID(c->PowerControlCode, &GUID_PIPA_QUP_PSTATE)) {
        InterlockedIncrement(&gSe6PcOther);
        c->Status = STATUS_NOT_SUPPORTED;
        Se6Ring(SE6_EV_PCTL_OTH, (c->PowerControlCode != NULL) ? c->PowerControlCode->Data1 : 0UL, 0, (ULONG)c->Status);
        return;
    }
    InterlockedIncrement(&gSe6PcCount);
    if (in == NULL || out == NULL || c->InBufferSize < 8 || c->OutBufferSize < 12 || in[0] != 0) {
        InterlockedIncrement(&gSe6PcBad);
        InterlockedExchange(&gSe6LastFail, 0x10);
        c->Status = STATUS_INVALID_PARAMETER;
        Se6Ring(SE6_EV_PCTL, 0xFFFFFFFFUL, 0x10, (ULONG)c->Status);
        return;
    }
    idx = in[1];
    InterlockedExchange(&gSe6LastIdx, (LONG)idx);
#if SE6_WAIT_ALLOWED
    if (!Se6CanWrite() && !Se6WaitDurable(idx)) {          /* 3.0.0.22: Se6WaitDurableMs > 0 and PASSIVE => wait */
#else
    if (!Se6CanWrite()) {                                    /* r2: as .21 -- C00000A3 at once, no wait */
#endif
        nd = InterlockedIncrement(&gSe6PcNotDurN);
        now = PepNowMs();
        (VOID)InterlockedCompareExchange(&gSe6PcNotDurFirstMs, (LONG)now, -1);
        InterlockedExchange(&gSe6PcNotDurLastMs, (LONG)now);
        InterlockedIncrement(&gSe6PcNotDur);
        InterlockedExchange(&gSe6LastFail, (LONG)(0x20UL | (idx << 8)));
        c->Status = STATUS_DEVICE_NOT_READY;
        if (nd == 1 || (nd & 15) == 0) {                     /* r2: only the 1st and every 16th refusal go to the ring */
            Se6Ring(SE6_EV_PCTL, idx, 0x20, (ULONG)c->Status);
        }
        return;
    }
    if (idx > 13) {
        fail = 1;
    } else {
        KeAcquireSpinLock(&gSe6Lock, &old);
        if (idx <= 1) {
            Se6PinsLocked();
        } else if (!Se6ClockOnLocked()) {
            fail = 5;
        } else {
            fail = Se6SetRateLocked(idx);
        }
        if (idx >= 2) InterlockedExchange(&gSe6LastRes, (LONG)fail);
        KeReleaseSpinLock(&gSe6Lock, old);
    }
    if (fail != 0) {
        InterlockedIncrement(&gSe6PcBad);
        InterlockedExchange(&gSe6LastFail, (LONG)(fail | (idx << 8)));
        c->Status = STATUS_UNSUCCESSFUL;                     /* qcuart logs it and does not change the speed */
        Se6Ring(SE6_EV_PCTL, idx, fail, (ULONG)c->Status);
        return;
    }
    out[0] = 3;                                               /* the exact reply that qcuart checks (@0x1400148ec) */
    out[1] = 0;
    out[2] = idx;
    c->BytesReturned = 12;
    c->Status = STATUS_SUCCESS;
    Se6Ring(SE6_EV_PCTL, idx, 0, (ULONG)c->Status);
}

/* ---------------- PASSIVE: DriverEntry / timer / shutdown / PepRotate ---------------- */

static VOID Se6ReadParameters(_In_ WDFKEY Key)
{
    DECLARE_CONST_UNICODE_STRING(nEn, L"Se6Enable");
    DECLARE_CONST_UNICODE_STRING(nProbe, L"Se6Probe");
    DECLARE_CONST_UNICODE_STRING(nBtEn, L"BtEnMode");
    DECLARE_CONST_UNICODE_STRING(nHigh, L"AllowHighRates");
    DECLARE_CONST_UNICODE_STRING(nGate, L"Se6GateOnF1");
    DECLARE_CONST_UNICODE_STRING(nHalf, L"Se6ClkHalf");
    DECLARE_CONST_UNICODE_STRING(nTries, L"Se6_Tries");
    DECLARE_CONST_UNICODE_STRING(nKill, L"Se6_AutoKill");
    DECLARE_CONST_UNICODE_STRING(nNoGate, L"Se6NoGate");          /* 3.0.0.21 */
    DECLARE_CONST_UNICODE_STRING(nRingZw, L"Se6RingZw");
    DECLARE_CONST_UNICODE_STRING(nBtLow, L"BtEnLowMs");
#if SE6_WAIT_ALLOWED
    DECLARE_CONST_UNICODE_STRING(nWait, L"Se6WaitDurableMs");    /* 3.0.0.22 */
#endif
    ULONG v = 0;

    if (NT_SUCCESS(WdfRegistryQueryULong(Key, &nEn, &v))) gSe6EnableRaw = v;
    if (NT_SUCCESS(WdfRegistryQueryULong(Key, &nProbe, &v))) gSe6ProbePar = v;
    if (NT_SUCCESS(WdfRegistryQueryULong(Key, &nBtEn, &v))) gSe6BtEnMode = v;
    if (NT_SUCCESS(WdfRegistryQueryULong(Key, &nHigh, &v))) gSe6AllowHigh = v;
    if (NT_SUCCESS(WdfRegistryQueryULong(Key, &nGate, &v))) gSe6GateF1 = v;
    if (NT_SUCCESS(WdfRegistryQueryULong(Key, &nHalf, &v)) && v <= 2) gSe6HalfPar = v;
    if (NT_SUCCESS(WdfRegistryQueryULong(Key, &nTries, &v))) gSe6TriesPrev = v;
    if (NT_SUCCESS(WdfRegistryQueryULong(Key, &nKill, &v))) gSe6AutoKillPar = v;
    if (NT_SUCCESS(WdfRegistryQueryULong(Key, &nNoGate, &v))) gSe6NoGate = (v == 1) ? 1UL : 0UL;
    if (NT_SUCCESS(WdfRegistryQueryULong(Key, &nRingZw, &v))) gSe6RingZw = (v == 1) ? 1UL : 0UL;
    if (NT_SUCCESS(WdfRegistryQueryULong(Key, &nBtLow, &v))) gSe6BtEnLowMs = (v < 50) ? 50UL : ((v > 2000) ? 2000UL : v);
#if SE6_WAIT_ALLOWED
    if (NT_SUCCESS(WdfRegistryQueryULong(Key, &nWait, &v))) gSe6WaitMs = (v > 60000) ? 60000UL : v;
#else
    gSe6WaitMs = 0;                                              /* r2: Se6WaitDurableMs is ignored */
#endif
}

/* Auto-kill (DriverEntry): Se6Enable=0 + Se6_AutoKill=1 in Services\elishpep\Parameters. */
static VOID Se6AutoKill(VOID)
{
    ULONG z = 0, one = 1;
    gSe6AutoKillNow = 1;
    gSe6Why = 2;
    InterlockedExchange(&gSe6On, 0);
    gSe6KillSt = PepParamPutEx(L"Se6Enable", REG_DWORD, &z, sizeof(z), TRUE);
    if (NT_SUCCESS(PepParamPutEx(L"Se6_AutoKill", REG_DWORD, &one, sizeof(one), TRUE))) gSe6AutoKillPar = 1;
    InterlockedExchange(&gFlushNow, 1);
}

/* DriverEntry, after PepReadParameters, BEFORE PoFxRegisterPluginEx. */
static VOID Se6Entry(VOID)
{
    BOOLEAN want = (gSe6EnableRaw == 1);
    LONG pend0;

    KeInitializeSpinLock(&gSe6Lock);
    KeInitializeEvent(&gSe6DurEvt, NotificationEvent, FALSE);    /* 3.0.0.22 */
    gSe6Why = want ? 0UL : 1UL;
    if (want && (gModeEff & PM_V2) == 0) {
        want = FALSE;
        gSe6Why = 4;
    }
    gSe6Tries = gSe6TriesPrev;
    if (want) {                                              /* attempt counter -- BEFORE any hardware write */
        gSe6Tries = (gSe6TriesPrev < 0xFFFFUL) ? gSe6TriesPrev + 1 : gSe6TriesPrev;
        pend0 = InterlockedCompareExchange(&gStageWrPend, 0, 0);
        gSe6TriesSt = PepParamPutEx(L"Se6_Tries", REG_DWORD, &gSe6Tries, sizeof(gSe6Tries), TRUE);
        /* r2: flush result (deferred => gStageWrPendSt, usually REGISTRY_IO_FAILED) -- FLUSH event */
        Se6FlushNote(1, !NT_SUCCESS(gSe6TriesSt) ? gSe6TriesSt :
                        ((InterlockedCompareExchange(&gStageWrPend, 0, 0) != pend0) ? gStageWrPendSt : STATUS_SUCCESS));
        if (!NT_SUCCESS(gSe6TriesSt)) {
            want = FALSE;
            gSe6Why = 6;
        } else if (gSe6Tries > 1) {             /* review: 2 failed boots => WinRE, so the threshold is 1 */
            Se6AutoKill();
            want = FALSE;
        } else if (InterlockedCompareExchange(&gStageWrPend, 0, 0) == pend0) {   /* the flush really succeeded */
            Se6SetDurable(1);                                /* 3.0.0.22: DurMs = 0 + event + signal */
        } else {
            InterlockedExchange(&gSe6TriesPend, 1);          /* the timer will finish the flush (Se6Tick) */
        }
    }
    if (gSe6ProbePar == 0) {
        if (want) gSe6Why = 7;
        RtlFillMemory(&gSe6P0, sizeof(gSe6P0), 0xFF);
        gSe6P0.Skip = SE6_SKIP_NOMAP;
        return;                                              /* no mappings or MMIO; Se6_Enable=0 */
    }
    if (!Se6Map(want)) {
        if (want) gSe6Why = 5;
        want = FALSE;
    }
    Se6Snap(&gSe6P0);                                        /* read only, before any write */
    RtlFillMemory(gSe6DfsTbl, sizeof(gSe6DfsTbl), 0xFF);
    if ((gSe6P0.Skip & SE6_SKIP_NOMAP) == 0) {
        if (gSe6P0.Dfsr != 0xFFFFFFFFUL && (gSe6P0.Dfsr & SE6_DFS_EN) != 0) {    /* DFS level table -- read only */
            ULONG l;
            for (l = 0; l < SE6_DFS_LEVELS; l++) {
                gSe6DfsTbl[l * 3] = Se6Rd(gSe6.G17, SE6_O_PERF(l));
                gSe6DfsTbl[l * 3 + 1] = Se6Rd(gSe6.G17, SE6_O_RCG + 0x5C + 4 * l);
                gSe6DfsTbl[l * 3 + 2] = Se6Rd(gSe6.G17, SE6_O_RCG + 0x9C + 4 * l);
            }
        }
    }
    if (gSe6HalfPar == 2) {
        gSe6Half = (gSe6P0.HwVer != 0xFFFFFFFFUL) ? ((gSe6P0.HwVer >= SE6_QUP_V25) ? 1UL : 0UL) : 1UL;
    } else {
        gSe6Half = gSe6HalfPar;
    }
    if (!want) {
        Se6Unmap();                                          /* mode 0: mapping only for the duration of the probe */
        return;
    }
    InterlockedExchange(&gSe6On, 1);
    Se6BugReg();                                             /* 3.0.0.21: ring in the minidump (mode 1 only) */
}

/* DriverEntry after PepPinDriver/PepRegister: without the control device or PoFx, UAR7 cannot be serviced anyway => SE6 off. */
static VOID Se6AfterRegister(_In_ BOOLEAN PinOk, _In_ BOOLEAN RegOk)
{
    if (gSe6On == 0 || (PinOk && RegOk)) return;
    InterlockedExchange(&gSe6On, 0);
    gSe6Why = 4;
}

/* 3.0.0.21: keep-alive (timer, PASSIVE, once per 1 s). Se6NoGate=1 only, UAR7 prepared, writes allowed, D-state
 * unknown (-1, no notifications yet) or D0. Vote 6-9 + 16, GPLL0 vote bit0, CBCR s6 CLK_OFF=0; if anything is lost =>
 * restore (OR, as Se6ClockOnLocked) and a KEEPFIX event with the state BEFORE. RCG/frequency are not touched. */
static VOID Se6Keep(VOID)
{
    KIRQL old;
    ULONG v, c, g;
    LONG ds = InterlockedCompareExchange(&gSe6DState, 0, 0);

    if (gSe6NoGate != 1 || gSe6PrepAcc == 0 || !Se6CanWrite()) return;
    if (ds != -1 && ds != (LONG)PowerDeviceD0) return;
    KeAcquireSpinLock(&gSe6Lock, &old);
    v = Se6Rd(gSe6.G52, SE6_O_VOTE);
    g = Se6Rd(gSe6.G52, SE6_O_GPLL0);
    c = Se6Rd(gSe6.G17, SE6_O_CBCR);
    InterlockedIncrement(&gSe6KeepN);
    if ((v & (SE6_VOTE_WRAP0 | SE6_VOTE_S6)) != (SE6_VOTE_WRAP0 | SE6_VOTE_S6) || (g & SE6_GPLL0_VOTE) == 0 ||
        (c & SE6_CLK_OFF) != 0) {
        InterlockedIncrement(&gSe6KeepFix);
        InterlockedExchange(&gSe6KeepLast, (LONG)v);
        (VOID)Se6Gpll0OnLocked();
        (VOID)Se6ClockOnLocked();
        Se6Ring(SE6_EV_KEEPFIX, v, c, g);
    }
    KeReleaseSpinLock(&gSe6Lock, old);
}

/* Timer (PASSIVE): the Se6_Tries increment from DriverEntry is not yet on disk => ZwFlushKey until it succeeds. */
static VOID Se6Tick(VOID)
{
    NTSTATUS st;

    if (gSe6TriesPend != 0 && gSe6Durable == 0) {
        st = PepParamFlush();
        Se6FlushNote(2, st);                                  /* r2: FLUSH event -- only the 1st failure / 1st success */
        if (NT_SUCCESS(st)) Se6SetDurable(2);                 /* 3.0.0.22: + DURABLE event, signal to PCTL waiters */
    }
    /* r2: the deferred PREPARE is checked EVERY TICK once durable (not only on the transition tick) -- otherwise a flag
     * set after the transition would never be picked up. */
    if (gSe6Durable != 0 && gSe6PrepDefer != 0 && InterlockedExchange(&gSe6PrepDefer, 0) != 0 && gSe6On != 0) {
        InterlockedIncrement(&gSe6PrepLate);
        Se6Prepare();                                         /* PASSIVE (timer) */
    }
    Se6Keep();                                                /* 3.0.0.21 */
}

/* PepRotate (log only): Se6_Enable of the previous boot (before this boot's first PepFlush). There is NO auto-kill by PrevClean. */
static VOID Se6RotateNote(_In_ WDFKEY Key)
{
    DECLARE_CONST_UNICODE_STRING(nPrevOn, L"Se6_Enable");
    ULONG v = 0;
    if (!NT_SUCCESS(WdfRegistryQueryULong(Key, &nPrevOn, &v))) v = 0xFFFFFFFFUL;
    PutU(Key, L"Se6_EnablePrev", v);
}

/* IRP_MJ_SHUTDOWN (control device, PASSIVE; registry still writable): Pep_ShutN, Pep_Sum.Clean=1 and -- on a clean shutdown of a boot
 * with Se6Enable=1 without auto-kill -- Se6_Tries=0 with ZwFlushKey (a crash between start and shutdown leaves the counter => kill). */
static VOID QcShutdown(VOID);                                /* 3.0.0.22: elishpep_qc.h */
static VOID TscShutdown(VOID);                               /* 3.0.0.26: elishpep_tscap.h */
static VOID EpsShutdown(VOID);                               /* 3.0.0.27: elishpep_epss.h */

_Use_decl_annotations_
VOID PepEvtShutdown(WDFDEVICE Device)
{
    ULONG z = 0;
    WDFDEVICE dev = gPnpDev;
    UNREFERENCED_PARAMETER(Device);
    InterlockedIncrement(&gShutN);
    Se6Ring(SE6_EV_SHUTDOWN, (ULONG)gShutN, 0, 0);           /* 3.0.0.21 */
    if (gSe6EnableRaw == 1 && gSe6AutoKillNow == 0 && NT_SUCCESS(gSe6TriesSt)) {
        gSe6TriesClrSt = PepParamPut(L"Se6_Tries", REG_DWORD, &z, sizeof(z));
    }
    QcShutdown();                                            /* 3.0.0.22: WlanEn_Pend=0 on clean shutdown */
    TscShutdown();                                           /* 3.0.0.26: TsCap_Pend=0 on clean shutdown */
    EpsShutdown();                                           /* 3.0.0.27: Epss_Pend=0 on clean shutdown */
    InterlockedExchange(&gClean, 1);
    if (dev != NULL) PepFlush(dev, TRUE);
}

static VOID Se6Flush(_In_ WDFKEY Key)
{
    SE6_SNAP live;
    KIRQL old;

    PutU(Key, L"Se6_Enable", (ULONG)gSe6On);
    PutU(Key, L"Se6_EnableRaw", gSe6EnableRaw);
    PutU(Key, L"Se6_Why", gSe6Why);
    PutU(Key, L"Se6_AutoKill", gSe6AutoKillPar);
    PutU(Key, L"Se6_AutoKillNow", gSe6AutoKillNow);
    PutU(Key, L"Se6_KillSt", (ULONG)gSe6KillSt);
    PutU(Key, L"Se6_Tries", gSe6Tries);
    PutU(Key, L"Se6_TriesSt", (ULONG)gSe6TriesSt);
    PutU(Key, L"Se6_TriesPend", (ULONG)gSe6TriesPend);
    PutU(Key, L"Se6_TriesClrSt", (ULONG)gSe6TriesClrSt);
    PutU(Key, L"Se6_Durable", (ULONG)gSe6Durable);
    PutU(Key, L"Se6_DurMs", gSe6DurMs);
    PutU(Key, L"Se6_Half", gSe6Half);
    PutU(Key, L"Se6_Par", (gSe6ProbePar & 0xFUL) | ((gSe6BtEnMode & 0xFUL) << 4) | ((gSe6AllowHigh & 0xFUL) << 8) |
                          ((gSe6GateF1 & 0xFUL) << 12) | ((gSe6HalfPar & 0xFUL) << 16) | ((gSe6NoGate & 0xFUL) << 20) |
                          ((gSe6RingZw & 0xFUL) << 24));
    PutU(Key, L"Se6_FwRev", gSe6P0.FwRev);
    PutU(Key, L"Se6_HwVer", gSe6P0.HwVer);
    PutU(Key, L"Se6_GeniStatus", gSe6P0.GeniStatus);
    PutU(Key, L"Se6_Cbcr", gSe6P0.Cbcr);
    PutU(Key, L"Se6_Vote", gSe6P0.Vote);
    PutU(Key, L"Se6_RcgCfg", gSe6P0.RcgCfg);
    PutU(Key, L"Se6_ProbeSkip", gSe6P0.Skip);
    PutB(Key, L"Se6_Probe0", &gSe6P0, sizeof(gSe6P0));
    PutU(Key, L"Se6_PrepN", (ULONG)gSe6PrepN);
    PutU(Key, L"Se6_PrepAcc", (ULONG)gSe6PrepAcc);
    PutU(Key, L"Se6_PrepRej", (ULONG)gSe6PrepRej);
    PutU(Key, L"Se6_RegComp", (ULONG)gSe6RegComp);
    PutU(Key, L"Se6_RegFStates", (ULONG)gSe6RegFStates);
    PutU(Key, L"Se6_DState", (ULONG)gSe6DState);
    PutU(Key, L"Se6_Fx", (ULONG)gSe6Fx);
    PutU(Key, L"Se6_FxN", (ULONG)gSe6FxN);
    PutU(Key, L"Se6_PcCount", (ULONG)gSe6PcCount);
    PutU(Key, L"Se6_PcBad", (ULONG)gSe6PcBad);
    PutU(Key, L"Se6_PcOther", (ULONG)gSe6PcOther);
    PutU(Key, L"Se6_PcNotDur", (ULONG)gSe6PcNotDur);
    PutU(Key, L"Se6_LastIdx", (ULONG)gSe6LastIdx);
    PutU(Key, L"Se6_LastHz", (ULONG)gSe6LastHz);
    PutU(Key, L"Se6_LastFail", (ULONG)gSe6LastFail);
    PutU(Key, L"Se6_Err", (ULONG)gSe6Err);
    PutU(Key, L"Se6_ClkOnN", (ULONG)gSe6ClkOnN);
    PutU(Key, L"Se6_ClkOffN", (ULONG)gSe6ClkOffN);
    PutU(Key, L"Se6_VoteWr", (ULONG)gSe6VoteWr);
    PutU(Key, L"Se6_PinWr", (ULONG)gSe6PinWr);
    PutU(Key, L"Se6_BtEn", (ULONG)gSe6BtEn);
    PutU(Key, L"Se6_MaxIrql", (ULONG)gSe6MaxIrql);
    PutU(Key, L"Pep_ShutN", (ULONG)gShutN);
    PutU(Key, L"Se6_Dfsr", gSe6P0.Dfsr);
    PutB(Key, L"Se6_DfsTbl", gSe6DfsTbl, sizeof(gSe6DfsTbl));
    PutU(Key, L"Se6_DfsSkip", (ULONG)gSe6DfsSkip);
    PutU(Key, L"Se6_VoteLost", (ULONG)gSe6VoteLost);
    PutU(Key, L"Se6_PrepDefer", (ULONG)gSe6PrepDefer);
    PutU(Key, L"Se6_PrepLate", (ULONG)gSe6PrepLate);
    PutU(Key, L"Se6_PrepRate", (ULONG)gSe6PrepRate);         /* 3.0.0.20 */
    PutU(Key, L"Se6_LastRes", (ULONG)gSe6LastRes);
    PutU(Key, L"Se6_RateOkN", (ULONG)gSe6RateOkN);
    PutU(Key, L"Se6_Gpll0Wr", (ULONG)gSe6Gpll0Wr);
    PutU(Key, L"Se6_Gpll0Lost", (ULONG)gSe6Gpll0Lost);
    PutU(Key, L"Se6_Gpll0Mode", (ULONG)gSe6Gpll0Mode);
    PutU(Key, L"Se6_ProbeWhy", gSe6P0.Why);
    /* 3.0.0.21 */
    PutU(Key, L"Se6_NoGate", gSe6NoGate);
    PutU(Key, L"Se6_RingZw", gSe6RingZw);
    PutU(Key, L"Se6_BtEnLowMs", gSe6BtEnLowMs);
    PutU(Key, L"Se6_IgnF", (ULONG)gSe6IgnF);
    PutU(Key, L"Se6_KeepN", (ULONG)gSe6KeepN);
    PutU(Key, L"Se6_KeepFix", (ULONG)gSe6KeepFix);
    PutU(Key, L"Se6_KeepLast", (ULONG)gSe6KeepLast);
    PutU(Key, L"Se6_RingZwN", (ULONG)gSe6RingZwN);
    PutU(Key, L"Se6_LastZwSt", (ULONG)gSe6LastZwSt);
    PutU(Key, L"Se6_TriageN", (ULONG)gSe6TriageN);
    PutU(Key, L"Se6_BugCbSt", (ULONG)gSe6BugCbSt);
    PutU(Key, L"Se6_WaitMs", gSe6WaitMs);                   /* 3.0.0.22 */
    PutU(Key, L"Se6_WaitN", (ULONG)gSe6WaitN);
    PutU(Key, L"Se6_WaitOk", (ULONG)gSe6WaitOk);
    PutU(Key, L"Se6_WaitTo", (ULONG)gSe6WaitTo);
    PutU(Key, L"Se6_WaitMaxMs", (ULONG)gSe6WaitMaxMs);
    PutU(Key, L"Se6_WaitSelf", (ULONG)gSe6WaitSelf);
    PutU(Key, L"Se6_WaitGaveUp", (ULONG)gSe6WaitGaveUp);
    PutU(Key, L"Se6_WaitAllowed", (ULONG)SE6_WAIT_ALLOWED);  /* 3.0.0.22 r2: 0 = wait disabled at compile time */
    PutU(Key, L"Se6_PcNotDurCount", (ULONG)gSe6PcNotDurN);
    PutU(Key, L"Se6_PcNotDurFirstMs", (ULONG)gSe6PcNotDurFirstMs);
    PutU(Key, L"Se6_PcNotDurLastMs", (ULONG)gSe6PcNotDurLastMs);
    PutU(Key, L"Se6_FlushFirstOkMs", (ULONG)gSe6FlushFirstOkMs);
    PutU(Key, L"Se6_FlushN", (ULONG)gSe6FlushN);
    Se6RingSnapshot();
    PutU(Key, L"Se6_RingSeq", gSe6RingSnap.Seq);
    PutB(Key, L"Se6_Ring", &gSe6RingSnap, sizeof(gSe6RingSnap));
    InterlockedExchange(&gSe6RingFlushed, (LONG)gSe6RingSnap.Seq);
    if (gSe6On != 0) {                                       /* mode 1 only: mappings alive */
        KeAcquireSpinLock(&gSe6Lock, &old);                  /* review item 4: not in the middle of an RCG/vote write */
        Se6Snap(&live);
        KeReleaseSpinLock(&gSe6Lock, old);
        PutB(Key, L"Se6_Live", &live, sizeof(live));
        PutU(Key, L"Se6_VoteLive", live.Vote);
        PutU(Key, L"Se6_CbcrLive", live.Cbcr);
        PutU(Key, L"Se6_LiveWhy", live.Why);
    }
}
