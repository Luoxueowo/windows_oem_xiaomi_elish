// Elish SM8250 / Adreno 650 WDDM KMD v2.
//
// This file is the MatePad elish-gpu-v2 WDDM/BO/Syncobj implementation adapted to Elish.
// Hardware bring-up remains in this project's Elish-specific gpu_boot.c, gmu_*.c,
// gpu_cp.c and gpu_smmu.c; do not transplant another device's PMIC, clock, GMEM or
// cache-register programming without Elish XBL/DTB and on-device evidence.
//
// The initial configuration remains Render-Only (DisplayEnable=0), with the existing
// Elish SMMU hand-off and 36-bit address-space extension preserved.
#include <ntddk.h>
#include <ntstrsafe.h>
#include <dispmprt.h>
#include "elish_abi.h"
#include "elish_brightness.h"
#include "msm_bo_sync.h"

/* ELISH-GPU v2 Phase 1: Sharky-compatible MSM Escape / BO / Syncobj state */
static ELISH_MSM_STATE g_ElishMsmState;
static KSPIN_LOCK g_ElishMsmLock;
static BOOLEAN g_ElishCrashGuarded = FALSE;
                      // W3: what turnip's tu_knl_wddm hands us
#include "gpu_boot.h"
#include "gmu_hfi.h"                       // B1: GPU bring-up + DDR vote moved here from the PEP

#define EG_TAG              'gGlE'
#define EG_NODE_COUNT       1u
#define EG_APERTURE_ID      1u
#define EG_APERTURE_SIZE    (512u * 1024u * 1024u)
#define EG_PAGING_BUF_SIZE  0x10000u
#define EG_DMA_BUF_SIZE     0x10000u
#define EG_VA_BITS          39u
#define EG_LEVELS           3u

// ---- log -------------------------------------------------------------------------------
// Lock-free: callers at any IRQL claim a slot; a passive thread rewrites the log file.
#define EG_LOG_SLOTS        2048u
#define EG_LOG_KEEP         1280u       // R4b: kept from the start; the other 768 slots are a ring

typedef struct _EG_LOG_ENTRY {
    const CHAR *Tag;
    ULONG64 Value;
    ULONG Tick;
} EG_LOG_ENTRY;

static EG_LOG_ENTRY g_Log[EG_LOG_SLOTS];
static volatile LONG g_LogNext;
static volatile LONG g_LogStop;
static HANDLE g_LogThread;
static PVOID g_LogThreadObj;                // W1f: referenced, Unload waits for it to exit
static KEVENT g_LogWake;
static ULONG g_LoadNo;                      // G4b: elishrgpu loads in this boot (volatile registry key)
static PVOID g_AnyAdapter;                  // G4b: last adapter from AddDevice, cleaned up in DriverUnload

static VOID EgLog(const CHAR *tag, ULONG64 value)
{
    LONG i = InterlockedIncrement(&g_LogNext) - 1;
    LARGE_INTEGER t;

    if (i < 0) {
        return;
    }
    // R4b: the first EG_LOG_KEEP entries stay; after that the rest of the slots are a ring (the boot
    // filled all 2048 slots, so nothing from a later rotation attempt ever reached the file).
    if ((ULONG)i >= EG_LOG_SLOTS) {
        i = (LONG)(EG_LOG_KEEP + ((ULONG)(i - (LONG)EG_LOG_KEEP) % (EG_LOG_SLOTS - EG_LOG_KEEP)));
        g_Log[i].Tag = NULL;
        KeMemoryBarrier();
    }
    KeQueryTickCount(&t);
    g_Log[i].Value = value;
    g_Log[i].Tick = t.LowPart;
    KeMemoryBarrier();
    g_Log[i].Tag = tag;
}

// Every DDI logs its first calls: the W1b log showed StartDevice then StopDevice and nothing
// in between, because the early-out paths wrote nothing.
// W1e: the first calls of every DDI are flushed to disk at once (when at PASSIVE_LEVEL):
// W1d's boot bluescreen lost everything after the last once-a-second write.
static VOID EgLogFlushNow(VOID);
static VOID EgStopLogThread(VOID);
#define EG_TRACE(name) do { static volatile LONG c_; LONG n_ = InterlockedIncrement(&c_); \
                            if (n_ <= 8) { EgLog(name, (ULONG)n_); EgLogFlushNow(); } } while (0)

static KEVENT g_LogLock;                    // synchronization event used as a passive lock

// W2c: W2b7's log file was 0 bytes - the user's power-off cut a rewrite (create/overwrite
// every second).  Now a rewrite happens only when something new was logged, and rewrites
// alternate between two files, so the previous complete copy survives a cut one.
static ULONG g_LogWritten = 0xFFFFFFFFu;
static ULONG g_LogFlip;

static VOID EgLogWrite(VOID)
{
    UNICODE_STRING path;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK io;
    HANDLE file;
    CHAR *text;
    ULONG used = 0, n, i, total;
    NTSTATUS status;

    n = (ULONG)g_LogNext;               // R4b: the raw count (the ring keeps changing past the end)
    if (n == g_LogWritten) {
        return;                             // nothing new (racy read is fine: next pass)
    }
    text = ExAllocatePool2(POOL_FLAG_NON_PAGED, EG_LOG_SLOTS * 96u, EG_TAG);
    if (text == NULL) {
        return;
    }
    KeWaitForSingleObject(&g_LogLock, Executive, KernelMode, FALSE, NULL);
    total = (ULONG)g_LogNext;
    n = (total > EG_LOG_SLOTS) ? EG_LOG_SLOTS : total;
    for (i = 0; i < n; i++) {
        // R4b: past the end, the ring part is written oldest first
        ULONG s = i;
        const CHAR *tag;
        CHAR line[96];
        size_t len;

        if (total > EG_LOG_SLOTS && i >= EG_LOG_KEEP) {
            s = EG_LOG_KEEP + ((total - EG_LOG_KEEP) + (i - EG_LOG_KEEP)) % (EG_LOG_SLOTS - EG_LOG_KEEP);
        }
        tag = g_Log[s].Tag;
        if (tag == NULL) {
            continue;
        }
        if (!NT_SUCCESS(RtlStringCbPrintfA(line, sizeof(line), "%08x %s = %I64x\r\n",
                                           g_Log[s].Tick, tag, g_Log[s].Value))) {
            continue;
        }
        len = strlen(line);
        RtlCopyMemory(text + used, line, len);
        used += (ULONG)len;
    }
    if (g_LoadNo > 1) {                     // G4b: a reload in the same boot keeps the first load's files
        RtlInitUnicodeString(&path, (g_LogFlip++ & 1u) ? L"\\SystemRoot\\elish-gpu-kmd-rb.log"
                                                         : L"\\SystemRoot\\elish-gpu-kmd-r.log");
    } else {
        RtlInitUnicodeString(&path, (g_LogFlip++ & 1u) ? L"\\SystemRoot\\elish-gpu-kmd-b.log"
                                                         : L"\\SystemRoot\\elish-gpu-kmd.log");
    }
    InitializeObjectAttributes(&oa, &path, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    status = ZwCreateFile(&file, GENERIC_WRITE | SYNCHRONIZE, &oa, &io, NULL,
                          FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ, FILE_OVERWRITE_IF,
                          FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE | FILE_WRITE_THROUGH,
                          NULL, 0);
    if (NT_SUCCESS(status)) {
        ZwWriteFile(file, NULL, NULL, NULL, &io, text, used, NULL, NULL);
        ZwClose(file);
        g_LogWritten = total;
    }
    KeSetEvent(&g_LogLock, 0, FALSE);
    ExFreePoolWithTag(text, EG_TAG);
}

static VOID EgLogFlushNow(VOID)
{
    if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
        EgLogWrite();
    }
}

static VOID EgLogThread(PVOID context)
{
    LARGE_INTEGER wait;
    ULONG pass;

    UNREFERENCED_PARAMETER(context);
    for (pass = 0; g_LogStop == 0; pass++) {
        // 0.5 s, then every second for 2 minutes (catch the steps before a boot crash), then 30 s.
        // W2b4: every second for the whole run (W2b2/W2b3 crashed > 2 min after boot, when
        // this was every 30 s, and the last events never reached the file).
        wait.QuadPart = (pass < 1800 ? -1000000LL : -10000000LL);   // G4b: 100 ms for 3 minutes
        KeWaitForSingleObject(&g_LogWake, Executive, KernelMode, FALSE, &wait);
        EgLogWrite();
    }
    EgLogWrite();
    PsTerminateSystemThread(STATUS_SUCCESS);
}

// ---- W2a: hardware state ---------------------------------------------------------------
// The PEP (v0.41) still boots the GMU, powers GX, loads SQE + zap, leaves secure mode and runs
// two test fills, then leaves everything up.  This driver attaches to what it left: the CP
// ring at GPU VA 0x01100000 and SMMU context bank 1's page tables (found through TTBR0).
typedef struct _EG_HW {
    volatile UCHAR *Gpu, *Smmu, *Gpucc;
    ULONG CbBase;                           // context bank 1 registers, offset inside the SMMU
    ULONG64 *Root;                          // bank 1 level 1 table (the PEP's page)
    PMDL RootMdl;
    ULONG *Ring;                            // the PEP's 32 KB ring
    PMDL RingMdl;
    volatile ULONG *Scratch;                // the PEP's scratch page (GPU VA 0x01200000)
    PMDL ScratchMdl;
    ULONG Wptr;
    ULONG Polls, ReadyPolls;
    ULONG64 LastPoll;
    ULONG Seq;                              // W2b: marker written by the CP after each batch
    ULONG Runs, Logged;
    BOOLEAN Done, Attached, SelfTestOk, Broken;
    // D1b-5: the framebuffer as 2 MB blocks in the PEP's level 2 table (GPU VA ELISH_FB_GPU_VA),
    // kept mapped so the bugcheck path can pull the blocks at any IRQL.
    volatile ULONG64 *FbL2;
    PMDL FbL2Mdl;
    volatile LONG FbMapped;
    // G2 (2026-12-08): batch completion waits on a high-resolution timer (callback sets WaitEvent)
    // instead of stall-polling a CPU core for up to 12 ms.  Created at the first wait.
    PEX_TIMER WaitTimer;
    KEVENT WaitEvent;
    BOOLEAN WaitTried;
    ULONG64 WaitSpins, WaitSleeps;          // totals, logged now and then
    // G3 (2026-12-09): measurement only.  GPU performance counters read by the CPU through MMIO
    // (no packets added to the ring): CP_ALWAYS_ON_COUNTER (19.2 MHz), CP0 = GPU core clock
    // cycles, CP1 = CP busy cycles, RBBM0 = GPU busy (RBBM status masked: the counter Linux
    // devfreq uses), RBBM1 = VBIF (memory interface) busy, RBBM2 = UCHE busy.  Totals per
    // 10 s window are logged by EgPerfWindow.
    BOOLEAN PerfOn;
    ULONG64 PerfBase[6];                    // counter values at the window start
    ULONG64 PerfWinStart;                   // KeQueryInterruptTime at the window start
    ULONG64 PerfQpcFreq;
    ULONG PerfResets;                       // windows dropped: a counter went backwards
    ULONG PerfClockChecked;                 // f670: the requested/measured clock pair was logged
    ULONG WinRuns, WinSleepRuns, WinFails;
    ULONG64 WinRunQpc, WinMaxRunQpc;        // EgHwRun wall time (TLB flush .. marker seen)
    ULONG64 WinBusyCyc, WinMaxBusyCyc;      // GPU busy cycles inside a batch (RBBM0 delta)
    ULONG64 LoadStart, LoadRunQpc;          // G4: batch wall time per >= 100 ms, for the PEP's DDR vote
    ULONG64 LoadLastQpc, LoadLastPm;        // G4b: last batch end QPC & last reported permille for fast wake-boost
    ULONG64 LoadBoostUntilQpc;              // G4c: hold high DDR OPP during 120 Hz UI animation bursts (1.5 s)
    ULONG WinHist[6];                       // batches by busy cycles: <100k <250k <500k <1M <2M >=2M
    ULONG64 LastRoot[4];                    // K2: skip redundant TLBIALL when root & paging gen unchanged
    LONG LastPagingGen;
    volatile LONG PagingGen;
} EG_HW;

// W2b: one submission waiting for the worker.  Root[] is the submitting process's level 1
// entries for GPU VA 1-4 GB at submit time (the process may be gone when the worker runs).
typedef struct _EG_SUBMIT {
    UINT Fence;
    BOOLEAN Virtual, RootOk;
    ULONG64 Va;
    UINT Size;
    ULONG64 Root[4];
    ULONG64 Time;                           // W2b4: KeQueryInterruptTime at submit (100 ns)
    // W3: turnip's IB list (elish_abi.h), copied from the submission's private data into
    // pool (freed when the submission runs or is dropped).  NULL: run Va/Size as one IB.
    struct elish_ib *Ibs;
    ULONG IbCount;
} EG_SUBMIT;

// W2b4: dxgmms2 22621 VidSchiSendToExecutionQueue calls DxgkDdiSubmitCommand(Virtual) and only
// afterwards (ETW, profiling, then the ring slot at node+0x580) records the packet as running.
// A DMA_COMPLETED that arrives before that finds no packet and is lost; the packet then never
// completes, dxgkrnl's TDR fires 2 s later and VidSchiResetEngine bugchecks 0x119 (0x800, ring
// index, packets in flight 3, 0) - exactly W2b2/W2b3, whose GPU finished in microseconds.
// So no completion is reported earlier than this after its submission.
// W2c: that theory was wrong (W2b6: DxgkCbSynchronizeExecution never ran the routine); the
// delay is gone.
#define EG_COMPLETE_DELAY   0ull
#define EG_QUEUE            32u
#define EG_INFLIGHT_MAX     16u

typedef struct _EG_INFLIGHT {
    ULONG Seq;
    UINT Fence;
    LONG Epoch;
    ULONG64 SubmitTime;
    ULONG64 QpcStart;
    struct elish_ib *Ibs;
} EG_INFLIGHT;

// ---- adapter state ---------------------------------------------------------------------
typedef struct _EG_ADAPTER {
    EG_HW Hw;
    PDEVICE_OBJECT Pdo;
    DXGKRNL_INTERFACE Dxgk;
    DXGK_START_INFO StartInfo;
    BOOLEAN Started;
    KDPC CompleteDpc;                       // unused since W1e (completion runs in Worker)
    KEVENT WorkEvent;
    PVOID WorkerThread;                     // W1f: referenced KTHREAD, StopDevice waits for it
    volatile LONG WorkerStop;
    volatile LONG Completions;
    volatile LONG LastSubmittedFence;
    volatile LONG LastCompletedFence;
    volatile LONG PendingPreemptFence;
    DXGKARGCB_NOTIFY_INTERRUPT_DATA Notify;
    ULONG64 RootPageTable;
    volatile LONG Submissions;
    volatile LONG PagingOps;
    KSPIN_LOCK QueueLock;                   // W2b
    EG_SUBMIT Queue[EG_QUEUE];
    ULONG QueueHead, QueueTail;
    EG_INFLIGHT Inflight[EG_INFLIGHT_MAX];
    ULONG InflightHead, InflightTail;
    volatile LONG PteLogged, PteErrors, MapLogged;
    volatile LONG Epoch, SeenEpoch;         // W2b3: bumped by ResetEngine / ResetFromTimeout
    volatile LONG TdrCount, TdrRecovered;   // Phase 5: soft TDR recovery counters
    volatile LONG Overflow;
    // ---- D1b: display (only when the registry value DisplayEnable = 1 at driver load) ----
    BOOLEAN Display;                        // one VidPN source + target reported
    volatile UCHAR *Fb;                     // the boot framebuffer, write-combined
    PVOID DisplayThread;                    // referenced KTHREAD (copy + software vsync)
    volatile LONG DisplayStop;
    KEVENT DisplayWake;
    PEX_TIMER DisplayTimer;                 // K1: high-resolution vsync wake-up
    // Primary snapshot written by SetVidPnSourceAddress (any IRQL, one writer): seqlock - odd
    // while being written.  Geometry is copied, the allocation may be destroyed later.
    volatile LONG PrimarySeq;
    volatile UINT PrimarySegment;
    volatile LONGLONG PrimaryAddress;
    volatile ULONG PrimaryPitch, PrimaryWidth, PrimaryHeight;
    volatile ULONG64 PrimarySize;
    volatile LONG PrimaryNoCopy;            // D1b-4a: the shown allocation is an escape-fed primary
    volatile LONG Flips;                    // D1b-4a: SetVidPnSourceAddress calls
    LONG CopiedSeq;
    volatile LONG SystemDisplay;            // bugcheck screen owns the framebuffer
    volatile LONG Visible;
    volatile LONG VsyncOn;                  // ControlInterrupt(CRTC_VSYNC)
    volatile LONG Committed;
    volatile LONG DispRotation;             // R1: committed path rotation (D3DKMDT_VPPR_*, 0/1 = identity)
    DXGKARGCB_NOTIFY_INTERRUPT_DATA VsyncNotify;   // own buffer: the worker owns Notify
    volatile LONG Copies, CopyFails, Vsyncs;
    // G3: worker-side window totals (see EG_HW.Perf*): dxgkrnl's view of the engine (time with a
    // submitted, not yet completed packet: what Task Manager's GPU % is built from), time packets
    // waited in our queue, preemptions, and the counters at the window start.
    ULONG64 PerfLastDone;                   // interrupt time of the last completion reported
    ULONG64 WinInflight, WinQueueWait;
    ULONG WinCompleted, WinPreempts, WinDropped;
    LONG WinSubmitBase, WinFlipBase, WinVsyncBase;
    volatile LONG PreemptLogs;
    // Legacy native DXGK_BRIGHTNESS_INTERFACE v1 bridge to elish-backlight.sys.
    volatile LONG BrightnessRef;
    UCHAR BrightnessPct;
} EG_ADAPTER;

typedef struct _EG_PROCESS {
    HANDLE hDxgkProcess;
    ULONG64 Root[4];                        // W2b: encoded level 1 entries 0-3 (0 unused)
    volatile LONG RootBad;                  // an entry could not be resolved
} EG_PROCESS;

typedef struct _EG_DEVICE {
    EG_ADAPTER *Adapter;
    HANDLE hRtDevice;
    EG_PROCESS *Process;
} EG_DEVICE;

// W2b: frame number behind each page of the aperture segment (0 = nothing mapped), kept from
// MAP_APERTURE_SEGMENT.  Page tables and allocations are addressed as aperture offsets.
#define EG_APERTURE_PAGES   (EG_APERTURE_SIZE >> PAGE_SHIFT)
static ULONG *g_Aperture;

typedef struct _EG_CONTEXT {
    EG_DEVICE *Device;
    UINT Node;
    DXGK_CREATECONTEXTFLAGS Flags;
} EG_CONTEXT;

typedef struct _EG_ALLOCATION {
    SIZE_T Size;
    // D1b: standard allocations (shared primary / shadow / staging / GDI) describe themselves
    // through EG_STDALLOC; Pitch 0 = unknown (treated as the framebuffer pitch).
    ULONG StdType, Width, Height, Pitch, Format;
    // D1b-3a: lets DxgkDdiPresent check a device-specific allocation handle before using it.
    ULONG Magic;
    // D1b-3a: where MAP_APERTURE_SEGMENT put the allocation (page 0 of the allocation at aperture
    // page ApBase), valid while ApMapped != 0.
    volatile LONG ApMapped;
    ULONG ApBase;
    // D1b-4a: a runtime primary made by elishumd (struct elish_primary_info); its own pages are
    // never shown (the frame comes by escape), so the display copy skips it.
    BOOLEAN NoCopy;
    ULONG Rotation;                         // R9: D3DDDI_ROTATION of the mode the primary was made for
    BOOLEAN IsTopaz;                        // Phase 4: created via TOPAZGPU_ALLOC_MAGIC ('TPGA')
    struct topazgpu_alloc Topaz;
} EG_ALLOCATION;
#define EG_ALLOC_MAGIC 0x434c4145u          // 'EALC'
// D1b-3a: a handle dxgkrnl passes back is one of our allocations (kernel address + magic).
static __inline EG_ALLOCATION *EgAsAlloc(HANDLE h)
{
    EG_ALLOCATION *al = (EG_ALLOCATION *)h;
    if ((ULONG_PTR)al < 0xFFFF800000000000ull || ((ULONG_PTR)al & 7) != 0) {
        return NULL;
    }
    return (al->Magic == EG_ALLOC_MAGIC) ? al : NULL;
}

// D1b: private driver data of standard allocations (DxgkDdiGetStandardAllocationDriverData ->
// DxgkDdiCreateAllocation).  Size first: EgCreateAllocation reads every allocation's size there.
#define EG_STDALLOC_MAGIC   0x44545345u     // 'ESTD'
typedef struct _EG_STDALLOC {
    ULONG64 Size;
    ULONG Magic;
    ULONG StdType, Width, Height, Pitch, Format;
} EG_STDALLOC;

// D1b: the boot framebuffer (UEFI GOP, scanned out by DPU VIG0+VIG1; D1a probe + PEP FB_*).
#define EG_FB_PA            0x9C000000ull
#define EG_FB_W             1600u
#define EG_FB_H             2560u
#define EG_FB_PITCH         6400u
#define EG_FB_SIZE          (EG_FB_PITCH * EG_FB_H)     // 0xFA0000
static ULONG g_FbHz = 120u;                 // K1: Parameters\RefreshHz (60 / 120), read in DriverEntry
#define EG_FB_HZ            g_FbHz

typedef struct _EG_ADAPTERINFO {          // DXGKQAITYPE_UMDRIVERPRIVATE, for the future UMD
    ULONG Magic;                          // 'ELGP'
    ULONG Version;
    ULONG ChipId;
} EG_ADAPTERINFO;

// ---- W2a: attach to the GPU the PEP left running, then one fill of our own --------------
#define EG_GPU_PA           0x03D00000ull
#define EG_GPU_LEN          0x40000u
#define EG_SMMU_PA          0x03DA0000ull
#define EG_SMMU_LEN         0x10000u
#define EG_GPUCC_PA         0x03D90000ull
#define EG_GPUCC_LEN        0x2000u
// D1a (2026-11-17): MDSS / DPU 6.0 (SM8250) for a read-only probe of the display UEFI left on.
// DPU = MDSS + 0x1000; SSPP VIG0-3 0x4000/0x6000/0x8000/0xA000, DMA0-3 0x24000-0x2A000, CTL0
// 0x16000 (CTL n at + n*0x1000), INTF1 (DSI) 0x6B800 (Linux dpu_hw_catalog sm8250).
#define EG_MDSS_PA          0x0AE00000ull
#define EG_MDSS_LEN         0x80000u
#define EG_DPU              0x1000u
#define EG_GX_GDSCR         0x100Cu         // bit 31: GX rail on
#define EG_SMMU_SIDR1       0x024u
#define EG_CB_TTBR0_LO      0x020u
#define EG_CB_TTBR0_HI      0x024u
#define EG_CB_FSR           0x058u
#define EG_CB_FAR_LO        0x060u
#define EG_CB_FSYNR0        0x068u

#define EG_RBBM_STATUS      0x0210u
#define EG_CP_RB_BASE       0x0800u
#define EG_CP_RB_RPTR       0x0806u
#define EG_CP_RB_WPTR       0x0807u
#define EG_CP_HW_FAULT      0x0821u

#define EG_PEP_RING_VA      0x01100000u
#define EG_PEP_SCRATCH_VA   0x01200000u
#define EG_PEP_FINAL_WPTR   0x67u           // after the PEP's two fills (v0.41 log)
#define EG_RING_DWORDS      0x2000u
#define EG_TEST_VA          0x40000000u     // level 1 index 1: the PEP only uses index 0
#define EG_TEST_BYTES       0x4000u         // 64 x 64 RGBA8
#define EG_PM4_ME_INIT      0x70C80008u     // first dword of the PEP's ring

#define EG_PTE_TABLE        0x3ull
#define EG_PTE_PAGE         0x3ull
#define EG_PTE_AP_UNPRIV    (1ull << 6)
#define EG_PTE_AF           (1ull << 10)

static ULONG EgGpuRead(EG_HW *hw, ULONG reg)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(hw->Gpu + reg * 4u));
}

static VOID EgGpuWrite(EG_HW *hw, ULONG reg, ULONG value)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(hw->Gpu + reg * 4u), value);
}

static ULONG EgCbRead(EG_HW *hw, ULONG reg)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(hw->Smmu + hw->CbBase + reg));
}

static ULONG EgPm4Parity(ULONG v)
{
    return (0x9669u >> (0xFu & (v ^ (v >> 4) ^ (v >> 8) ^ (v >> 12) ^ (v >> 16) ^
                               (v >> 20) ^ (v >> 24) ^ (v >> 28)))) & 1u;
}

static ULONG EgPkt7(ULONG opcode, ULONG count)
{
    return 0x70000000u | count | (EgPm4Parity(count) << 15) | ((opcode & 0x7Fu) << 16) |
           (EgPm4Parity(opcode) << 23);
}

static ULONG EgPkt4(ULONG reg, ULONG count)
{
    return 0x40000000u | count | (EgPm4Parity(count) << 7) | ((reg & 0x3FFFFu) << 8) |
           (EgPm4Parity(reg) << 27);
}

static VOID EgRingPut(EG_HW *hw, ULONG value)
{
    hw->Ring[hw->Wptr] = value;
    hw->Wptr = (hw->Wptr + 1u) & (EG_RING_DWORDS - 1u);
}

// Map pages that belong to someone else (the PEP's tables and ring) by frame number.
// Uncached, as the PEP mapped them.
static PVOID EgMapPfns(const PFN_NUMBER *pfns, ULONG count, PMDL *mdlOut)
{
    PMDL mdl = IoAllocateMdl(NULL, count * PAGE_SIZE, FALSE, FALSE, NULL);
    PVOID va;

    if (mdl == NULL) {
        return NULL;
    }
    RtlCopyMemory(MmGetMdlPfnArray(mdl), pfns, count * sizeof(PFN_NUMBER));
    mdl->MdlFlags |= MDL_PAGES_LOCKED;
    va = MmMapLockedPagesSpecifyCache(mdl, KernelMode, MmNonCached, NULL, FALSE, NormalPagePriority);
    if (va == NULL) {
        IoFreeMdl(mdl);
        return NULL;
    }
    *mdlOut = mdl;
    return va;
}

static VOID EgUnmapPfns(PVOID va, PMDL mdl)
{
    MmUnmapLockedPages(va, mdl);
    IoFreeMdl(mdl);
}

// W2b7: dxgkrnl writes the GPU page tables through cached CPU mappings, but the SMMU's table
// walk reads DRAM.  W2b6: the leaf PTE of the render target was not seen by the walk
// (translation fault, level 3, write, FAR 0x40001140) although the entry had been written
// before the submission; earlier runs got lucky.  Every written PTE range is now cleaned to
// DRAM.  Exported by ntoskrnl (dxgmms2 imports it too); not in the WDK headers.
NTKERNELAPI VOID KeInvalidateRangeAllCaches(PVOID BaseAddress, ULONG Length);

// The last leaf table written (cached CPU view), for the fault dump in EgHwRun.
static volatile ULONG64 *g_LeafCpu;
static ULONG64 g_LeafVaBase;

// One table entry of someone else's table page: maps the page, reads, unmaps.
static BOOLEAN EgReadTableEntries(ULONG64 tablePa, ULONG index, ULONG count, ULONG64 *out)
{
    PFN_NUMBER pfn = (PFN_NUMBER)(tablePa >> PAGE_SHIFT);
    PMDL mdl = NULL;
    ULONG64 *t = (ULONG64 *)EgMapPfns(&pfn, 1, &mdl);
    ULONG i;

    if (t == NULL) {
        return FALSE;
    }
    for (i = 0; i < count; i++) {
        out[i] = t[index + i];
    }
    EgUnmapPfns(t, mdl);
    return TRUE;
}

// Is the GPU in the state the PEP leaves it in?  GPU registers are read only when the GX
// rail is on (an unpowered read would hang the bus).
static BOOLEAN EgHwReady(EG_HW *hw, BOOLEAN talk)
{
    ULONG gx = READ_REGISTER_ULONG((volatile ULONG *)(hw->Gpucc + EG_GX_GDSCR));
    ULONG base, rptr, wptr, status;

    if (talk) {
        EgLog("hw: gx gdscr", gx);
    }
    if ((gx & 0x80000000u) == 0) {
        return FALSE;
    }
    base = EgGpuRead(hw, EG_CP_RB_BASE);
    rptr = EgGpuRead(hw, EG_CP_RB_RPTR);
    wptr = EgGpuRead(hw, EG_CP_RB_WPTR);
    status = EgGpuRead(hw, EG_RBBM_STATUS);
    if (talk) {
        EgLog("hw: cp rb base", base);
        EgLog("hw: cp rptr", rptr);
        EgLog("hw: cp wptr", wptr);
        EgLog("hw: rbbm status", status);
    }
    return base == EG_PEP_RING_VA && rptr == wptr && wptr == EG_PEP_FINAL_WPTR && status == 1;
}

static BOOLEAN EgHwAttach(EG_HW *hw)
{
    ULONG64 ttbr, e1 = 0, e2 = 0, e3[8];
    PFN_NUMBER pfn, ringPfns[8];
    ULONG i;

    hw->CbBase = (1u << (((READ_REGISTER_ULONG((volatile ULONG *)(hw->Smmu + EG_SMMU_SIDR1)) >> 28) & 7u) + 1u)) *
                 PAGE_SIZE + 1u * PAGE_SIZE;
    ttbr = EgCbRead(hw, EG_CB_TTBR0_LO) | ((ULONG64)EgCbRead(hw, EG_CB_TTBR0_HI) << 32);
    EgLog("hw: bank 1 ttbr0", ttbr);
    EgLog("hw: bank 1 fsr", EgCbRead(hw, EG_CB_FSR));
    EgLogFlushNow();
    ttbr &= 0x0000FFFFFFFFF000ull;
    if (ttbr == 0) {
        return FALSE;
    }
    pfn = (PFN_NUMBER)(ttbr >> PAGE_SHIFT);
    hw->Root = (ULONG64 *)EgMapPfns(&pfn, 1, &hw->RootMdl);
    if (hw->Root == NULL) {
        EgLog("hw: root table map failed", 0);
        return FALSE;
    }
    e1 = hw->Root[0];
    EgLog("hw: root[0]", e1);
    EgLog("hw: root[1]", hw->Root[1]);
    EgLogFlushNow();
    if ((e1 & 3u) != 3u ||
        !EgReadTableEntries(e1 & 0x0000FFFFFFFFF000ull, (EG_PEP_RING_VA >> 21) & 511u, 1, &e2) ||
        (e2 & 3u) != 3u ||
        !EgReadTableEntries(e2 & 0x0000FFFFFFFFF000ull, (EG_PEP_RING_VA >> 12) & 511u, 8, e3)) {
        EgLog("hw: ring walk failed, level 2 entry", e2);
        return FALSE;
    }
    for (i = 0; i < 8; i++) {
        if ((e3[i] & 3u) != 3u) {
            EgLog("hw: ring page not mapped", i);
            return FALSE;
        }
        ringPfns[i] = (PFN_NUMBER)((e3[i] & 0x0000FFFFFFFFF000ull) >> PAGE_SHIFT);
    }
    EgLog("hw: ring first page entry", e3[0]);
    hw->Ring = (ULONG *)EgMapPfns(ringPfns, 8, &hw->RingMdl);
    if (hw->Ring == NULL) {
        EgLog("hw: ring map failed", 0);
        return FALSE;
    }
    EgLog("hw: ring dword 0", hw->Ring[0]);
    if (hw->Ring[0] != EG_PM4_ME_INIT) {
        return FALSE;                       // not the PEP's ring: do not write into it
    }
    // W2b: the PEP's scratch page, where the CP writes our end-of-batch marker.
    if (!EgReadTableEntries(e1 & 0x0000FFFFFFFFF000ull, (EG_PEP_SCRATCH_VA >> 21) & 511u, 1, &e2) ||
        (e2 & 3u) != 3u ||
        !EgReadTableEntries(e2 & 0x0000FFFFFFFFF000ull, (EG_PEP_SCRATCH_VA >> 12) & 511u, 1, e3) ||
        (e3[0] & 3u) != 3u) {
        EgLog("hw: scratch walk failed", e2);
        return FALSE;
    }
    pfn = (PFN_NUMBER)((e3[0] & 0x0000FFFFFFFFF000ull) >> PAGE_SHIFT);
    hw->Scratch = (volatile ULONG *)EgMapPfns(&pfn, 1, &hw->ScratchMdl);
    if (hw->Scratch == NULL) {
        EgLog("hw: scratch map failed", 0);
        return FALSE;
    }
    EgLog("hw: scratch word 0 (PEP magic)", hw->Scratch[0]);
    // W2b2: the PEP set bank 1 to 32-bit physical output (TCR2.PASIZE 0).  Windows hands us
    // memory anywhere in RAM (up to 0x280000000 on 8 GB), so widen it to 36 bits, the SMMU's
    // limit (IDR2 OAS = 1).  The GPU is idle here; existing translations stay valid.
    {
        ULONG tcr2 = EgCbRead(hw, 0x010u);
        EgLog("hw: bank 1 tcr2 before", tcr2);
        EgLog("hw: smmu idr2", READ_REGISTER_ULONG((volatile ULONG *)(hw->Smmu + 0x028u)));
        EgLogFlushNow();
        WRITE_REGISTER_ULONG((volatile ULONG *)(hw->Smmu + hw->CbBase + 0x010u), (tcr2 & ~7u) | 1u);
        WRITE_REGISTER_ULONG((volatile ULONG *)(hw->Smmu + hw->CbBase + 0x618u), 0);    // TLBIALL
        WRITE_REGISTER_ULONG((volatile ULONG *)(hw->Smmu + hw->CbBase + 0x7F0u), 0);    // TLBSYNC
        for (i = 0; i < 1000 && (EgCbRead(hw, 0x7F4u) & 1u) != 0; i++) {
            KeStallExecutionProcessor(1);
        }
        EgLog("hw: bank 1 tcr2 now", EgCbRead(hw, 0x010u));
    }
    hw->Wptr = EgGpuRead(hw, EG_CP_RB_WPTR);
    /* Elish compatibility: do not force UCHE_GMEM_RANGE / UBWC / GBIF SCACHE here.
     * These writes were part of MatePad v2 Phase 5 and have not been validated against
     * the Elish XBL/DTB hand-off. Turnip therefore keeps SYSMEM + NOUBWC by default. */
    hw->Attached = TRUE;
    EgLog("HW ATTACHED: ring and bank 1 tables found, wptr", hw->Wptr);
    EgLogFlushNow();
    return TRUE;
}

// D1b-5: hang the framebuffer (EG_FB_PA, 16 MiB = 8 x 2 MB) into the PEP's level 2 table
// (level 1 entry 0, which every submission keeps: EgHwRun only swaps entries 1-3) as block
// entries at GPU VA ELISH_FB_GPU_VA.  Only if those 8 entries are still empty.  Same attributes as
// our leaf PTEs (AttrIndx 0, unprivileged, no execute).
#define EG_FB_L2_FIRST      ((ULONG)((ELISH_FB_GPU_VA >> 21) & 511u))
// D1b-6b: 32 MiB = 2 scanout buffers (0x9C000000, 0x9D000000).
// f676 (2026-12-21): the UEFI now reserves 48 MiB of display memory
// (Mu-Silicium/Platforms/Xiaomi/elishPkg/Library/MemoryMapLib/MemoryMapLib.c:
//  "Display Reserved" 0x9C000000 / 0x03000000), so a 3rd 16 MiB scanout buffer lives
// at 0x9E000000..0x9F000000.  It is carved out of the OS-RAM hole that the old map
// left free, because the DXE heap is nearly full (the real device shows the UEFI using
// it up to 0x9B008000) and cannot be shrunk to make room.
// Three buffers remove the "wait for the previous flip to latch" stall: with only two
// buffers every frame costs two vsyncs (59 fps on a 120 Hz panel).
#define EG_FB_L2_COUNT_2    16u
#define EG_FB_L2_COUNT_3    24u
#define EG_FB2_PA           0x9E000000ull
#define EG_PTE_BLOCK        0x1ull
#define EG_PTE_XN_BLOCK     (1ull << 54)
static ULONG g_DisplayEnable;               // D1b: registry DisplayEnable (read in DriverEntry)
static ULONG g_FbTriple;                    // 1 if 0x9E000000..0x9F000000 is reserved outside OS RAM
static ULONG g_FbBuffers;                   // D1c: Parameters\FbBuffers (0 auto, 1 single, 2 double, 3 triple)
#define EG_FB1_PA           (EG_FB_PA + 0x1000000ull)
static ULONG EgFbL2Count(VOID)
{
    // D1c: a forced single/double mode must not map the 3rd (0x9E000000) region at all.
    return (g_FbTriple && g_FbBuffers != 1u && g_FbBuffers != 2u) ? EG_FB_L2_COUNT_3 : EG_FB_L2_COUNT_2;
}
static BOOLEAN EgFb2Reserved(VOID)
{
    PPHYSICAL_MEMORY_RANGE ranges;
    ULONG i;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return FALSE;
    }
    ranges = MmGetPhysicalMemoryRanges();
    if (ranges == NULL) {
        return FALSE;
    }
    for (i = 0; ranges[i].BaseAddress.QuadPart != 0 || ranges[i].NumberOfBytes.QuadPart != 0; i++) {
        ULONG64 start = (ULONG64)ranges[i].BaseAddress.QuadPart;
        ULONG64 end = start + (ULONG64)ranges[i].NumberOfBytes.QuadPart;
        if (start < (EG_FB2_PA + 0x1000000ull) && end > EG_FB2_PA) {
            /* f673 (2026-12-21): the 3rd scanout buffer is not carved out of OS RAM on this
             * unit, so the display pipeline runs with 2 buffers and every frame has to wait
             * for the previous flip to latch -> 2 vsyncs per frame -> ~59 fps on a 120 Hz
             * panel.  Log exactly which OS range covers 0x9E000000 so the UEFI side can be
             * given the right hole to carve (FB2 = 0x9E000000..0x9F000000, 16 MiB). */
            EgLog("fbmap: FB2 0x9E000000 is inside OS RAM", 0);
            EgLog("fbmap:   overlapping range base", start);
            EgLog("fbmap:   overlapping range size", end - start);
            EgLog("fbmap:   overlapping range end", end);
            ExFreePool(ranges);
            return FALSE;
        }
    }
    ExFreePool(ranges);
    return TRUE;
}
// f676 (2026-12-21): dump the OS-visible physical memory map in the 2..4 GiB window.
// This is the ground truth for the UEFI memory layout: the elishrgpu FB2 detection has to
// agree with what the firmware actually carved out, and the holes here are exactly the
// places where a third scanout buffer can live.
static VOID EgFbDumpRanges(VOID)
{
    PPHYSICAL_MEMORY_RANGE ranges;
    ULONG i;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }
    ranges = MmGetPhysicalMemoryRanges();
    if (ranges == NULL) {
        return;
    }
    EgLog("fbmap: OS physical ranges in 0x80000000..0x100000000", 0);
    for (i = 0; ranges[i].BaseAddress.QuadPart != 0 || ranges[i].NumberOfBytes.QuadPart != 0; i++) {
        ULONG64 start = (ULONG64)ranges[i].BaseAddress.QuadPart;
        ULONG64 end = start + (ULONG64)ranges[i].NumberOfBytes.QuadPart;
        if (end > 0x80000000ull && start < 0x100000000ull) {
            EgLog("fbmap:   range base", start);
            EgLog("fbmap:   range end", end);
        }
    }
    ExFreePool(ranges);
}

static ULONG64 EgFbBlock(ULONG i)
{
    ULONG64 pa = (i < EG_FB_L2_COUNT_2) ? (EG_FB_PA + ((ULONG64)i << 21))
                                        : (EG_FB2_PA + ((ULONG64)(i - EG_FB_L2_COUNT_2) << 21));
    return pa | EG_PTE_BLOCK | EG_PTE_AF | EG_PTE_AP_UNPRIV | EG_PTE_XN_BLOCK;
}

static VOID EgHwTlbFlush(EG_HW *hw)
{
    ULONG i;

    KeMemoryBarrier();
    WRITE_REGISTER_ULONG((volatile ULONG *)(hw->Smmu + hw->CbBase + 0x618u), 0);    // TLBIALL
    WRITE_REGISTER_ULONG((volatile ULONG *)(hw->Smmu + hw->CbBase + 0x7F0u), 0);    // TLBSYNC
    for (i = 0; i < 1000 && (EgCbRead(hw, 0x7F4u) & 1u) != 0; i++) {
        KeStallExecutionProcessor(1);
    }
}

static VOID EgHwMapFb(EG_HW *hw)
{
    ULONG64 e1;
    PFN_NUMBER pfn;
    ULONG i;

    if (!hw->Attached || hw->Root == NULL || g_DisplayEnable == 0) {
        return;
    }
    e1 = hw->Root[0];
    if ((e1 & 3u) != 3u) {
        EgLog("fbmap: root[0] not a table", e1);
        return;
    }
    pfn = (PFN_NUMBER)((e1 & 0x0000FFFFFFFFF000ull) >> PAGE_SHIFT);
    hw->FbL2 = (volatile ULONG64 *)EgMapPfns(&pfn, 1, &hw->FbL2Mdl);
    if (hw->FbL2 == NULL) {
        EgLog("fbmap: level 2 map failed", 0);
        return;
    }
    g_FbTriple = (g_FbBuffers == 1u || g_FbBuffers == 2u) ? 0u : (EgFb2Reserved() ? 1u : 0u);
    EgFbDumpRanges();
    for (i = 0; i < EgFbL2Count(); i++) {
        if (hw->FbL2[EG_FB_L2_FIRST + i] != 0) {
            if (g_FbTriple && i >= EG_FB_L2_COUNT_2) {
                EgLog("fbmap: FB2 L2 entry in use, falling back to 2-buffer, index", EG_FB_L2_FIRST + i);
                g_FbTriple = 0u;
                break;
            }
            EgLog("fbmap: level 2 entry in use, index", EG_FB_L2_FIRST + i);
            EgLog("fbmap:   entry", hw->FbL2[EG_FB_L2_FIRST + i]);
            EgUnmapPfns((PVOID)hw->FbL2, hw->FbL2Mdl);
            hw->FbL2 = NULL;
            return;
        }
    }
    for (i = 0; i < EgFbL2Count(); i++) {
        hw->FbL2[EG_FB_L2_FIRST + i] = EgFbBlock(i);
    }
    EgHwTlbFlush(hw);
    InterlockedExchange(&hw->FbMapped, 1);
    EgLog("FBMAP: framebuffer mapped for the GPU at va", ELISH_FB_GPU_VA);
    EgLog("fbmap:   first block entry", EgFbBlock(0));
    EgLog("fbmap:   triple buffer active (0x9E000000)", g_FbTriple);
}

// Still in place?  (Nobody else should touch these entries; checked before each answer.)
static BOOLEAN EgHwFbOk(EG_HW *hw)
{
    ULONG i;

    if (!hw->FbMapped || hw->FbL2 == NULL) {
        return FALSE;
    }
    for (i = 0; i < EgFbL2Count(); i++) {
        if (hw->FbL2[EG_FB_L2_FIRST + i] != EgFbBlock(i)) {
            return FALSE;
        }
    }
    return TRUE;
}

// Bugcheck / display handed back: pull the blocks so no GPU work can draw over the screen.
static VOID EgHwUnmapFb(EG_HW *hw)
{
    ULONG i;

    if (InterlockedExchange(&hw->FbMapped, 0) == 0 || hw->FbL2 == NULL) {
        return;
    }
    for (i = 0; i < EgFbL2Count(); i++) {
        hw->FbL2[EG_FB_L2_FIRST + i] = 0;
    }
    EgHwTlbFlush(hw);
}

// D1b-6b: double buffering.  elishumd blits a frame into the buffer that is NOT scanned out, then
// asks for a flip: both source pipes of the boot screen (VIG0 = left half, VIG1 = right half; same
// base address, VIG1 offset by its SRC_XY) get the other buffer's address and the active CTL(s)
// get CTL_FLUSH = VIG0|VIG1 (bits 0, 1); the DPU latches the double-buffered SSPP registers at the
// next frame start and clears the flush bits - that is "flip done" (Linux dpu_encoder_phys_vid
// wait_for_commit_done polls CTL_FLUSH == 0).  Register map: Linux dpu_6_0_sm8250.h / dpu_hw_ctl.c /
// dpu_hw_sspp.c; DPU = MDSS 0x0AE00000 + 0x1000; CTL_n at 0x1000 + n * 0x200, VIG0 0x4000, VIG1
// 0x6000; SSPP_SRC0_ADDR 0x14; CTL_TOP 0x14, CTL_FLUSH 0x18, CTL_INTF_ACTIVE 0xF4,
// CTL_FETCH_PIPE_ACTIVE 0xFC.  Buffer 0 is the boot framebuffer every CPU path (escape present,
// primary copy, Present blt, bugcheck screen) writes, so they flip back to it first.
#define EG_DPU_CTL_PAGE_PA  0x0AE02000ull           // DPU + 0x1000
#define EG_DPU_VIG0_PAGE_PA 0x0AE05000ull           // DPU + 0x4000
#define EG_DPU_VIG1_PAGE_PA 0x0AE07000ull           // DPU + 0x6000
#define EG_SSPP_SRC0_ADDR   0x14u
#define EG_CTL_TOP          0x14u
#define EG_CTL_FLUSH        0x18u
#define EG_CTL_INTF_ACTIVE  0xF4u
#define EG_CTL_FETCH_ACTIVE 0xFCu
#define EG_FLIP_FLUSH_BITS  0x3u                    // SSPP VIG0 | VIG1
static volatile UCHAR *g_DpuCtl, *g_DpuVig0, *g_DpuVig1;
static ULONG g_FlipCtl[2];                          // offsets of the active CTLs in the CTL page
static ULONG g_FlipCtls;
static volatile LONG g_FlipState;                   // 0 untried, 2 setting up, 1 ok, -1 refused
static volatile LONG g_FbFront;                     // buffer programmed last (latched or pending)
static volatile LONG g_FlipTimeouts;
static volatile LONG g_Flips;                 // low-level DPU register flip count
static volatile LONG g_EflpFlips;              // UMD ELISH_ESCAPE_FLIP request count
static PEX_TIMER g_FlipTimer;
static KEVENT g_FlipEv;

static VOID EgFlipTimerCb(PEX_TIMER Timer, PVOID Context)
{
    UNREFERENCED_PARAMETER(Timer);
    UNREFERENCED_PARAMETER(Context);
    KeSetEvent(&g_FlipEv, IO_NO_INCREMENT, FALSE);
}

#define DPU_RD(b, o)        READ_REGISTER_ULONG((volatile ULONG *)((b) + (o)))
#define DPU_WR(b, o, v)     WRITE_REGISTER_ULONG((volatile ULONG *)((b) + (o)), (v))

// D1c diagnostics: second scanout buffer mapped write-combined so the display thread can
// sample what is actually in both buffers (and the DPU's live source addresses) every 10 s.
static volatile UCHAR *g_DiagFb1;
static VOID EgFbDiagSample(volatile UCHAR *fb, ULONG *nzOut, ULONG *hashOut)
{
    static const ULONG rows[5] = { 64u, 640u, 1280u, 1920u, 2496u };
    static const ULONG cols[7] = { 8u, 200u, 400u, 800u, 1200u, 1400u, 1592u };
    ULONG nz = 0, h = 2166136261u, r, c;

    if (fb == NULL) {
        *nzOut = 0;
        *hashOut = 0;
        return;
    }
    for (r = 0; r < 5; r++) {
        const volatile ULONG *row = (const volatile ULONG *)(fb + (SIZE_T)rows[r] * EG_FB_PITCH);
        for (c = 0; c < 7; c++) {
            ULONG v = row[cols[c]];
            if (v != 0 && v != 0xFFFFFFFFu) {
                nz++;
            }
            h = (h ^ v) * 16777619u;
        }
    }
    *nzOut = nz;
    *hashOut = h;
}

static BOOLEAN EgFlipInit(VOID)
{
    PHYSICAL_ADDRESS pa;
    ULONG n, v0, v1;

    if (g_FlipState == 1) {
        return TRUE;
    }
    if (g_FlipState != 0 || InterlockedCompareExchange(&g_FlipState, 2, 0) != 0) {
        return FALSE;
    }
    pa.QuadPart = (LONGLONG)EG_DPU_CTL_PAGE_PA;
    g_DpuCtl = (volatile UCHAR *)MmMapIoSpaceEx(pa, PAGE_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    pa.QuadPart = (LONGLONG)EG_DPU_VIG0_PAGE_PA;
    g_DpuVig0 = (volatile UCHAR *)MmMapIoSpaceEx(pa, PAGE_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    pa.QuadPart = (LONGLONG)EG_DPU_VIG1_PAGE_PA;
    g_DpuVig1 = (volatile UCHAR *)MmMapIoSpaceEx(pa, PAGE_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    if (g_DpuCtl == NULL || g_DpuVig0 == NULL || g_DpuVig1 == NULL) {
        EgLog("flip: dpu map failed", 0);
        InterlockedExchange(&g_FlipState, -1);
        return FALSE;
    }
    v0 = DPU_RD(g_DpuVig0, EG_SSPP_SRC0_ADDR);
    v1 = DPU_RD(g_DpuVig1, EG_SSPP_SRC0_ADDR);
    EgLog("flip: vig0 / vig1 src0 addr", ((ULONG64)v0 << 32) | v1);
    EgLogFlushNow();
    g_FlipCtls = 0;
    for (n = 0; n < 6; n++) {
        ULONG o = n * 0x200u;
        ULONG intf = DPU_RD(g_DpuCtl, o + EG_CTL_INTF_ACTIVE);
        ULONG fetch = DPU_RD(g_DpuCtl, o + EG_CTL_FETCH_ACTIVE);
        ULONG top = DPU_RD(g_DpuCtl, o + EG_CTL_TOP);
        ULONG flush = DPU_RD(g_DpuCtl, o + EG_CTL_FLUSH);
        EgLog("flip: ctl", n);
        EgLog("flip:   intf active / fetch active", ((ULONG64)intf << 32) | fetch);
        EgLog("flip:   top / flush", ((ULONG64)top << 32) | flush);
        if ((intf & 0x6u) != 0 && g_FlipCtls < 2) {      // INTF_1 / INTF_2 (the two DSI links)
            g_FlipCtl[g_FlipCtls++] = o;
        }
    }
    EgLog("flip: active ctls", g_FlipCtls);
    EgLog("flip: triple active / FbBuffers knob (0 auto 1 single 2 double 3 triple)",
          ((ULONG64)g_FbTriple << 32) | g_FbBuffers);
    EgLogFlushNow();
    if (v0 != (ULONG)EG_FB_PA || v1 != (ULONG)EG_FB_PA || g_FlipCtls == 0) {
        EgLog("flip: not the expected boot screen setup, double buffering refused", 0);
        InterlockedExchange(&g_FlipState, -1);
        return FALSE;
    }
    KeInitializeEvent(&g_FlipEv, NotificationEvent, FALSE);
    g_FlipTimer = ExAllocateTimer(EgFlipTimerCb, NULL, EX_TIMER_HIGH_RESOLUTION);
    InterlockedExchange(&g_FbFront, 0);
    InterlockedExchange(&g_FlipState, 1);
    return TRUE;
}

static BOOLEAN EgFlipPending(VOID)
{
    ULONG i;

    for (i = 0; i < g_FlipCtls; i++) {
        if ((DPU_RD(g_DpuCtl, g_FlipCtl[i] + EG_CTL_FLUSH) & EG_FLIP_FLUSH_BITS) != 0) {
            return TRUE;
        }
    }
    return FALSE;
}

// any IRQL (also the bugcheck path): program buffer b, latched at the next frame start
static VOID EgFlipWrite(ULONG b)
{
    ULONG i;
    ULONG addr = (ULONG)((b == 2u && g_FbTriple) ? EG_FB2_PA : (b ? EG_FB1_PA : EG_FB_PA));

    DPU_WR(g_DpuVig0, EG_SSPP_SRC0_ADDR, addr);
    DPU_WR(g_DpuVig1, EG_SSPP_SRC0_ADDR, addr);
    KeMemoryBarrier();
    for (i = 0; i < g_FlipCtls; i++) {
        DPU_WR(g_DpuCtl, g_FlipCtl[i] + EG_CTL_FLUSH, EG_FLIP_FLUSH_BITS);
    }
    InterlockedExchange(&g_FbFront, (LONG)b);
    InterlockedIncrement(&g_Flips);
}

// wait until the last flip latched; sleeps with 250us high-res timer at PASSIVE_LEVEL (0% CPU spin)
static ULONG EgFlipWait(ULONG maxUs)
{
    LARGE_INTEGER freq, t0, t1;
    ULONG elapsed = 0;

    if (!EgFlipPending()) {
        return 0;
    }
    t0 = KeQueryPerformanceCounter(&freq);
    if (KeGetCurrentIrql() == PASSIVE_LEVEL && g_FlipTimer != NULL) {
        EXT_SET_PARAMETERS params;
        ExInitializeSetTimerParameters(&params);
        while (EgFlipPending()) {
            t1 = KeQueryPerformanceCounter(NULL);
            elapsed = (ULONG)(((t1.QuadPart - t0.QuadPart) * 1000000LL) / freq.QuadPart);
            if (elapsed >= maxUs) {
                InterlockedIncrement(&g_FlipTimeouts);
                return ~0u;
            }
            KeClearEvent(&g_FlipEv);
            ExSetTimer(g_FlipTimer, -1000LL, 0, &params);   // 100 us high-res sleep
            KeWaitForSingleObject(&g_FlipEv, Executive, KernelMode, FALSE, NULL);
        }
        t1 = KeQueryPerformanceCounter(NULL);
        return (ULONG)(((t1.QuadPart - t0.QuadPart) * 1000000LL) / freq.QuadPart);
    }
    while (EgFlipPending()) {
        if (elapsed >= maxUs) {
            InterlockedIncrement(&g_FlipTimeouts);
            return ~0u;
        }
        KeStallExecutionProcessor(25);
        elapsed += 25;
    }
    return elapsed;
}

// CPU paths write buffer 0: make sure it is the one on screen (passive callers)
static VOID EgFbFront0(VOID)
{
    if (g_FlipState != 1) {
        return;
    }
    if (g_FbFront != 0) {
        EgFlipWait(20000);
        EgFlipWrite(0);
        EgFlipWait(20000);
        EgLog("flip: back to buffer 0 for a CPU write", 0);
    }
}

// Elish DPU INTF_1 (DSI 0) timing and frame/line counters.
// Absolute address = MDSS 0x0AE00000 + DPU 0x1000 + INTF_1 0x6A800.
// Only INTF_1 is mapped and read after its timing engine is enabled.
#define EG_INTF1_PAGE_PA     0x0AE6B000ull
#define EG_INTF1_OFS         0x800u
#define EG_INTF_TE_EN        0x000u
#define EG_INTF_HSYNC_CTL    0x008u
#define EG_INTF_VSYNC_PERIOD 0x00Cu
#define EG_INTF_V_START      0x01Cu
#define EG_INTF_V_END        0x024u
#define EG_INTF_FLC_EN       0x0A8u
#define EG_INTF_FRAME_COUNT  0x0ACu
#define EG_INTF_LINE_COUNT   0x0B0u
#define EG_INTF_PROG_FETCH   0x170u

static volatile UCHAR *g_Intf1;
static volatile LONG g_Intf1State;          // 0 untried, 2 setting up, 1 ok, -1 refused
static ULONG g_Intf1Htotal, g_Intf1Vtotal, g_Intf1Vstart, g_Intf1Vend;

static __forceinline VOID EgIntf1ReadPos(ULONG *outFrame, ULONG *outLine);





static BOOLEAN EgIntf1Init(VOID)
{
    PHYSICAL_ADDRESS pa;
    ULONG te, hs, vp, vs, ve, flc;

    if (g_Intf1State == 1) {
        return TRUE;
    }
    if (g_Intf1State != 0 || InterlockedCompareExchange(&g_Intf1State, 2, 0) != 0) {
        return FALSE;
    }
    pa.QuadPart = (LONGLONG)EG_INTF1_PAGE_PA;
    g_Intf1 = (volatile UCHAR *)MmMapIoSpaceEx(pa, PAGE_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    if (g_Intf1 == NULL) {
        EgLog("scan: intf1 map failed", 0);
        InterlockedExchange(&g_Intf1State, -1);
        return FALSE;
    }
    g_Intf1 += EG_INTF1_OFS;
    te = READ_REGISTER_ULONG((volatile ULONG *)(g_Intf1 + EG_INTF_TE_EN));
    EgLog("scan: intf1 timing engine en", te);
    EgLogFlushNow();
    if ((te & 1u) == 0) {
        InterlockedExchange(&g_Intf1State, -1);
        return FALSE;
    }
    hs = READ_REGISTER_ULONG((volatile ULONG *)(g_Intf1 + EG_INTF_HSYNC_CTL));
    vp = READ_REGISTER_ULONG((volatile ULONG *)(g_Intf1 + EG_INTF_VSYNC_PERIOD));
    vs = READ_REGISTER_ULONG((volatile ULONG *)(g_Intf1 + EG_INTF_V_START));
    ve = READ_REGISTER_ULONG((volatile ULONG *)(g_Intf1 + EG_INTF_V_END));
    flc = READ_REGISTER_ULONG((volatile ULONG *)(g_Intf1 + EG_INTF_FLC_EN));
    EgLog("scan: intf1 hsync ctl", hs);
    EgLog("scan: intf1 vsync period (pclk)", vp);
    EgLog("scan: intf1 v start / v end (pclk)", ((ULONG64)vs << 32) | ve);
    EgLog("scan: intf1 frame/line count en", flc);
    g_Intf1Htotal = hs >> 16;
    if (g_Intf1Htotal < 500 || g_Intf1Htotal > 8000) {
        EgLog("scan: implausible htotal, refused", g_Intf1Htotal);
        InterlockedExchange(&g_Intf1State, -1);
        return FALSE;
    }
    g_Intf1Vtotal = vp / g_Intf1Htotal;
    g_Intf1Vstart = vs / g_Intf1Htotal;
    g_Intf1Vend = (ve + 1u) / g_Intf1Htotal;
    EgLog("scan: htotal / vtotal", ((ULONG64)g_Intf1Htotal << 32) | g_Intf1Vtotal);
    EgLog("scan: active lines start / end", ((ULONG64)g_Intf1Vstart << 32) | g_Intf1Vend);
    if (g_Intf1Vtotal < 1000 || g_Intf1Vtotal > 8000 ||
        g_Intf1Vend <= g_Intf1Vstart || g_Intf1Vend > g_Intf1Vtotal) {
        EgLog("scan: implausible timing, refused", 0);
        InterlockedExchange(&g_Intf1State, -1);
        return FALSE;
    }
    if ((flc & 3u) != 3u) {
        // the counters are off (Linux sets 0x3 when it programs the timing engine); counters only
        WRITE_REGISTER_ULONG((volatile ULONG *)(g_Intf1 + EG_INTF_FLC_EN), flc | 3u);
        EgLog("scan: frame/line counters enabled, was", flc);
    }
    EgLog("disp: panel timing left to Elish boot firmware", 0);
    EgLog("msmmu: keeping XBL/firmware MDSS mapping; user VA scanout disabled", 0);
    EgLogFlushNow();
    InterlockedExchange(&g_Intf1State, 1);
    return TRUE;
}

static __forceinline VOID EgIntf1ReadPos(ULONG *outFrame, ULONG *outLine)
{
    ULONG f1 = READ_REGISTER_ULONG((volatile ULONG *)(g_Intf1 + EG_INTF_FRAME_COUNT));
    ULONG ln = READ_REGISTER_ULONG((volatile ULONG *)(g_Intf1 + EG_INTF_LINE_COUNT));
    ULONG f2 = READ_REGISTER_ULONG((volatile ULONG *)(g_Intf1 + EG_INTF_FRAME_COUNT));
    if (f2 != f1) {
        ln = READ_REGISTER_ULONG((volatile ULONG *)(g_Intf1 + EG_INTF_LINE_COUNT));
        f1 = f2;
    }
    *outFrame = f1;
    *outLine = ln;
}

static __forceinline ULONG64 EgQpcTo100ns(ULONG64 ticks, ULONG64 freq)
{
    return (ticks / freq) * 10000000ull + ((ticks % freq) * 10000000ull) / freq;
}

// Wait until the CP has read everything up to our write pointer.
static BOOLEAN EgHwWaitIdle(EG_HW *hw, ULONG ms)
{
    LARGE_INTEGER step;
    ULONG i;

    step.QuadPart = -10000;                 // 1 ms
    for (i = 0; i < ms; i++) {
        if (EgGpuRead(hw, EG_CP_RB_RPTR) == hw->Wptr) {
            EgLog("hw: rptr reached wptr after ms", i);
            return TRUE;
        }
        KeDelayExecutionThread(KernelMode, FALSE, &step);
    }
    return FALSE;
}

// The PEP's 64x64 solid fill (turnip r2d path), submitted by this driver into memory this
// driver mapped: target at GPU VA 0x40000000 through our own level 2 / level 3 tables hung
// on the PEP's level 1 table.  Bank 1 outputs 32-bit physical addresses, so all of it is
// allocated below 4 GB.  Nothing is freed afterwards (the GPU keeps the mappings).
static VOID EgHwSelfTest(EG_HW *hw)
{
    PHYSICAL_ADDRESS low, high, skip;
    PMDL mdl;
    PPFN_NUMBER pfn;
    volatile ULONG *pix;
    ULONG64 *tables, tablesPa;
    const ULONG c = 0x21, expect = 0x54433221u, seqno = EG_PEP_SCRATCH_VA + 0x100u;
    ULONG i, good = 0;
    LARGE_INTEGER ms1;

    if (hw->Root[1] != 0) {
        EgLog("selftest: root[1] already used, skipped", hw->Root[1]);
        return;
    }
    low.QuadPart = 0;
    high.QuadPart = 0xFFFFFFFFull;
    skip.QuadPart = 0;
    mdl = MmAllocatePagesForMdlEx(low, high, skip, EG_TEST_BYTES, MmNonCached, MM_ALLOCATE_FULLY_REQUIRED);
    if (mdl == NULL) {
        EgLog("selftest: target alloc failed", 0);
        return;
    }
    pix = (volatile ULONG *)MmMapLockedPagesSpecifyCache(mdl, KernelMode, MmNonCached, NULL, FALSE,
                                                         NormalPagePriority);
    tables = (ULONG64 *)MmAllocateContiguousMemorySpecifyCache(2 * PAGE_SIZE, low, high, skip, MmNonCached);
    if (pix == NULL || tables == NULL) {
        EgLog("selftest: map or table alloc failed", 0);
        return;
    }
    for (i = 0; i < EG_TEST_BYTES / 4u; i++) {
        pix[i] = 0xDEADBEEFu;
    }
    RtlZeroMemory(tables, 2 * PAGE_SIZE);
    tablesPa = (ULONG64)MmGetPhysicalAddress(tables).QuadPart;
    pfn = MmGetMdlPfnArray(mdl);
    for (i = 0; i < EG_TEST_BYTES / PAGE_SIZE; i++) {       // level 3: second page of 'tables'
        tables[512 + i] = ((ULONG64)pfn[i] << PAGE_SHIFT) | EG_PTE_PAGE | EG_PTE_AP_UNPRIV | EG_PTE_AF;
    }
    tables[0] = (tablesPa + PAGE_SIZE) | EG_PTE_TABLE;      // level 2 entry 0 -> level 3
    KeMemoryBarrier();
    EgLog("selftest: target first page pa", (ULONG64)pfn[0] << PAGE_SHIFT);
    EgLog("selftest: tables pa, about to link root[1]", tablesPa);
    EgLogFlushNow();
    hw->Root[1] = tablesPa | EG_PTE_TABLE;                  // was invalid: no TLB entry to flush
    KeMemoryBarrier();

    EgRingPut(hw, EgPkt4(0x8C01, 1));       // RB_A2D_PIXEL_CNTL
    EgRingPut(hw, 0);
    EgRingPut(hw, EgPkt4(0x8C00, 1));       // RB_A2D_BLT_CNTL: solid, RGBA8, mask f
    EgRingPut(hw, 0x00F03080u);
    EgRingPut(hw, EgPkt4(0x8400, 1));       // GRAS_A2D_BLT_CNTL
    EgRingPut(hw, 0x00F03080u);
    EgRingPut(hw, EgPkt4(0xACC0, 1));       // SP_A2D_OUTPUT_INFO
    EgRingPut(hw, 0x0000F180u);
    EgRingPut(hw, EgPkt4(0x8C17, 4));       // RB_A2D_DEST_BUFFER_INFO / BASE / PITCH
    EgRingPut(hw, 0x00000030u);
    EgRingPut(hw, EG_TEST_VA);
    EgRingPut(hw, 0);
    EgRingPut(hw, 256u >> 6);
    EgRingPut(hw, EgPkt4(0x8405, 2));       // GRAS_A2D_DEST_TL / BR
    EgRingPut(hw, 0);
    EgRingPut(hw, 63u | (63u << 16));
    EgRingPut(hw, EgPkt4(0x8C2C, 4));       // RB_A2D_CLEAR_COLOR_DW0..3
    EgRingPut(hw, c);
    EgRingPut(hw, c + 0x11u);
    EgRingPut(hw, c + 0x22u);
    EgRingPut(hw, c + 0x33u);
    EgRingPut(hw, EgPkt7(0x2C, 1));         // CP_BLIT
    EgRingPut(hw, 3);                       // BLIT_OP_SCALE
    EgRingPut(hw, EgPkt7(0x46, 4));         // CP_EVENT_WRITE PC_CCU_FLUSH_COLOR_TS
    EgRingPut(hw, 0x1D);
    EgRingPut(hw, seqno);
    EgRingPut(hw, 0);
    EgRingPut(hw, 0);
    EgRingPut(hw, EgPkt7(0x46, 4));         // CACHE_FLUSH_TS
    EgRingPut(hw, 0x04);
    EgRingPut(hw, seqno + 8u);
    EgRingPut(hw, 0);
    EgRingPut(hw, 0xE1150000u | c);
    EgRingPut(hw, EgPkt7(0x26, 0));         // CP_WAIT_FOR_IDLE
    KeMemoryBarrier();
    EgLog("selftest: about to write wptr", hw->Wptr);
    EgLogFlushNow();
    EgGpuWrite(hw, EG_CP_RB_WPTR, hw->Wptr);
    if (!EgHwWaitIdle(hw, 1000)) {
        EgLog("selftest: commands not consumed, rptr", EgGpuRead(hw, EG_CP_RB_RPTR));
    }
    ms1.QuadPart = -10000;
    for (i = 0; i < 200 && pix[4095] != expect; i++) {
        KeDelayExecutionThread(KernelMode, FALSE, &ms1);
    }
    for (i = 0; i < 4096; i++) {
        if (pix[i] == expect) {
            good++;
        }
    }
    EgLog("selftest: rbbm status", EgGpuRead(hw, EG_RBBM_STATUS));
    EgLog("selftest: cp hw fault", EgGpuRead(hw, EG_CP_HW_FAULT));
    EgLog("selftest: bank 1 fsr", EgCbRead(hw, EG_CB_FSR));
    EgLog("selftest: bank 1 far lo", EgCbRead(hw, EG_CB_FAR_LO));
    EgLog("selftest: bank 1 fsynr0", EgCbRead(hw, EG_CB_FSYNR0));
    EgLog("selftest: pixel 0", pix[0]);
    EgLog("selftest: pixel 4095", pix[4095]);
    EgLog("selftest: pixels correct (of 0x1000)", good);
    hw->SelfTestOk = (good == 4096);
    EgLog(hw->SelfTestOk ? "KMD RENDERED: 64x64 FILL CORRECT" : "selftest: fill not complete", good);
    EgLogFlushNow();
}

// ---- W2b: run one submission on the GPU -------------------------------------------------
#define EG_CB_TLBIALL       0x618u
#define EG_CB_TLBSYNC       0x7F0u
#define EG_CB_TLBSTATUS     0x7F4u
#define EG_MARK_VA          (EG_PEP_SCRATCH_VA + 0x200u)
#define EG_MARK_INDEX       (0x200u / 4u)

// ---- G3: performance counters (read only through MMIO by the CPU) ---------------------------
// Register offsets: Mesa a6xx.xml / a6xx_perfcntrs.xml (A6XX variants).  RBBM_PERFCTR_CNTL = 1 and
// RBBM_PERFCTR_GPU_BUSY_MASKED = ~0 are already written by the PEP (gpu_cp.c, as Linux hw_init).
#define EG_CP_ALWAYS_ON     0x0980u         // 64-bit, 19.2 MHz
#define EG_PERF_CP0         0x0400u         // RBBM_PERFCTR_CP(0), 64-bit
#define EG_PERF_CP1         0x0402u
#define EG_PERF_RBBM0       0x041Cu         // RBBM_PERFCTR_RBBM(0)
#define EG_PERF_RBBM1       0x041Eu
#define EG_PERF_RBBM2       0x0420u
#define EG_CP_PERF_SEL0     0x08D0u         // CP_PERFCTR_CP_SEL(0)
#define EG_RBBM_PERF_SEL0   0x0507u         // RBBM_PERFCTR_RBBM_SEL(0)
#define EG_RBBM_PERFCTR_CNTL 0x0500u
#define EG_PERF_WINDOW      300000000ull    // G4: 30 s (100 ns units; G3 10 s - the log ring kept only 80 s)

static ULONG64 EgGpuRead64(EG_HW *hw, ULONG reg)
{
    ULONG hi, lo, hi2, n;

    hi = EgGpuRead(hw, reg + 1u);
    for (n = 0; n < 4; n++) {
        lo = EgGpuRead(hw, reg);
        hi2 = EgGpuRead(hw, reg + 1u);
        if (hi2 == hi) {
            break;
        }
        hi = hi2;
    }
    return ((ULONG64)hi << 32) | lo;
}

// v[0] always-on, v[1] gpu cycles, v[2] cp busy, v[3] gpu busy, v[4] vbif busy, v[5] uche busy
static VOID EgPerfRead(EG_HW *hw, ULONG64 v[6])
{
    v[0] = EgGpuRead64(hw, EG_CP_ALWAYS_ON);
    v[1] = EgGpuRead64(hw, EG_PERF_CP0);
    v[2] = EgGpuRead64(hw, EG_PERF_CP1);
    v[3] = EgGpuRead64(hw, EG_PERF_RBBM0);
    v[4] = EgGpuRead64(hw, EG_PERF_RBBM1);
    v[5] = EgGpuRead64(hw, EG_PERF_RBBM2);
}

static VOID EgPerfStart(EG_HW *hw)
{
    LARGE_INTEGER f;

    hw->PerfOn = TRUE;
    (VOID)KeQueryPerformanceCounter(&f);
    hw->PerfQpcFreq = (ULONG64)f.QuadPart;
    EgLog("perf: G3 counters, qpc frequency", hw->PerfQpcFreq);
    EgLog("perf:   perfctr cntl (PEP wrote 1)", EgGpuRead(hw, EG_RBBM_PERFCTR_CNTL));
    EgLog("perf:   cp sel 0 / 1 before", ((ULONG64)EgGpuRead(hw, EG_CP_PERF_SEL0) << 32) |
                                         EgGpuRead(hw, EG_CP_PERF_SEL0 + 1u));
    EgLog("perf:   rbbm sel 0 / 1 / 2 before", ((ULONG64)EgGpuRead(hw, EG_RBBM_PERF_SEL0) << 40) |
                                              ((ULONG64)EgGpuRead(hw, EG_RBBM_PERF_SEL0 + 1u) << 20) |
                                              EgGpuRead(hw, EG_RBBM_PERF_SEL0 + 2u));
    EgGpuWrite(hw, EG_CP_PERF_SEL0, 0);             // PERF_CP_ALWAYS_COUNT: core clock cycles
    EgGpuWrite(hw, EG_CP_PERF_SEL0 + 1u, 2);        // PERF_CP_BUSY_CYCLES
    EgGpuWrite(hw, EG_RBBM_PERF_SEL0, 6);           // PERF_RBBM_STATUS_MASKED: GPU busy
    EgGpuWrite(hw, EG_RBBM_PERF_SEL0 + 1u, 9);      // PERF_RBBM_VBIF_BUSY
    EgGpuWrite(hw, EG_RBBM_PERF_SEL0 + 2u, 12);     // PERF_RBBM_UCHE_BUSY
    KeMemoryBarrier();
    EgPerfRead(hw, hw->PerfBase);
    hw->PerfWinStart = KeQueryInterruptTime();
    EgLog("perf:   always-on at start", hw->PerfBase[0]);
    EgLog("perf:   gpu cycles at start", hw->PerfBase[1]);
    EgLogFlushNow();
}

static VOID EgHwState(EG_HW *hw)
{
    EgLog("  hw rptr", EgGpuRead(hw, EG_CP_RB_RPTR));
    EgLog("  hw wptr", hw->Wptr);
    EgLog("  hw rbbm status", EgGpuRead(hw, EG_RBBM_STATUS));
    EgLog("  hw cp hw fault", EgGpuRead(hw, EG_CP_HW_FAULT));
    EgLog("  hw bank 1 fsr", EgCbRead(hw, EG_CB_FSR));
    EgLog("  hw bank 1 far lo", EgCbRead(hw, EG_CB_FAR_LO));
    EgLog("  hw bank 1 fsynr0", EgCbRead(hw, EG_CB_FSYNR0));
}

// The process's level 1 entries for 1-4 GB go into the hardware's level 1 table (entry 0,
// below 1 GB, stays the PEP's: SQE, ring, scratch), the bank's TLB is flushed, and the
// command buffer runs as an indirect buffer.  Only one submission runs at a time, and the
// GPU is idle whenever the tables change.  A batch that does not finish in 2 s marks the
// hardware broken; later submissions are then completed in software again.
// G2: high-resolution timer expiry (DISPATCH_LEVEL) wakes the batch wait in EgHwRun.
_Function_class_(EXT_CALLBACK)
static VOID EgWaitTimerCallback(PEX_TIMER timer, PVOID context)
{
    UNREFERENCED_PARAMETER(timer);
    KeSetEvent(&((EG_HW *)context)->WaitEvent, 0, FALSE);
}

// G4: GPU load for the PEP (qcpep f525g4), which votes DDR bandwidth from it.  Permille of batch
// wall time over windows of >= 200 ms, sent through the named callback object both drivers create.
static PCALLBACK_OBJECT g_LoadCb;
static BOOLEAN g_LoadTried;

static VOID EgLoadSend(EG_HW *hw, ULONG64 pm)
{
    if (!g_LoadTried && KeGetCurrentIrql() == PASSIVE_LEVEL) {
        UNICODE_STRING name = RTL_CONSTANT_STRING(L"\\Callback\\ElishGpuLoad");
        OBJECT_ATTRIBUTES oa;
        NTSTATUS st;

        g_LoadTried = TRUE;
        InitializeObjectAttributes(&oa, &name, OBJ_CASE_INSENSITIVE | OBJ_PERMANENT, NULL, NULL);
        st = ExCreateCallback(&g_LoadCb, &oa, TRUE, TRUE);
        if (!NT_SUCCESS(st)) {
            g_LoadCb = NULL;
        }
        EgLog("load: callback object for the pep ddr vote, status", (ULONG)st);
    }
    if (g_LoadCb != NULL) {
        ULONG64 clamped = pm > 1000u ? 1000u : pm;
        hw->LoadLastPm = clamped;
        ExNotifyCallback(g_LoadCb, (PVOID)(ULONG_PTR)clamped, NULL);
    }
}

// G4c: Pre-submit DDR wake-boost before Frame 1 hits VBIF so waking from idle never runs
// a 2560x1600 Acrylic/XAML frame on cold low-speed LPDDR.
static VOID EgLoadPreBoost(EG_HW *hw, ULONG64 qpc0)
{
    ULONG64 idleGap;

    if (hw->PerfQpcFreq == 0) {
        return;
    }
    idleGap = (hw->LoadLastQpc != 0 && qpc0 > hw->LoadLastQpc) ? (qpc0 - hw->LoadLastQpc) : 0u;
    if (hw->LoadStart == 0 || idleGap >= hw->PerfQpcFreq / 20u ||
        (qpc0 <= hw->LoadBoostUntilQpc && hw->LoadLastPm < 850u)) {
        hw->LoadStart = qpc0;
        hw->LoadRunQpc = 0;
        hw->LoadBoostUntilQpc = qpc0 + (hw->PerfQpcFreq * 3ULL) / 2ULL; // 1.5 s hold
        EgLoadSend(hw, 850u);
    }
}

static VOID EgLoadReport(EG_HW *hw, ULONG64 qpc0, ULONG64 qpc1)
{
    ULONG64 pm;
    ULONG64 batchQpc = (qpc1 >= qpc0) ? (qpc1 - qpc0) : 0u;
    ULONG64 idleGap = (hw->LoadLastQpc != 0 && qpc0 > hw->LoadLastQpc) ? (qpc0 - hw->LoadLastQpc) : 0u;
    BOOLEAN wakeBoost = FALSE;

    if (hw->PerfQpcFreq == 0) {
        return;
    }
    hw->LoadLastQpc = qpc1;
    if (hw->LoadStart == 0 || idleGap >= hw->PerfQpcFreq / 20u) {
        // Waking from >= 50 ms idle gap: reset window and hold high DDR OPP for 1.5 s.
        hw->LoadStart = qpc0;
        hw->LoadRunQpc = 0;
        hw->LoadBoostUntilQpc = qpc1 + (hw->PerfQpcFreq * 3ULL) / 2ULL;
        wakeBoost = TRUE;
    } else if (batchQpc >= hw->PerfQpcFreq / 667u) {
        // Any non-trivial UI/Acrylic batch (>= 1.5 ms): extend the 1.5 s DDR hold window so
        // 15-25% GPU-busy 120 Hz shell animations (95% memory-bound) never drop DDR mid-flight.
        hw->LoadBoostUntilQpc = qpc1 + (hw->PerfQpcFreq * 3ULL) / 2ULL;
        if (hw->LoadLastPm < 850u) {
            hw->LoadStart = qpc1;
            hw->LoadRunQpc = 0;
            wakeBoost = TRUE;
        }
    }
    hw->LoadRunQpc += batchQpc;
    if (wakeBoost) {
        pm = 850u;
    } else {
        if (qpc1 <= hw->LoadStart || qpc1 - hw->LoadStart < hw->PerfQpcFreq / 10u) {
            return;
        }
        pm = hw->LoadRunQpc * 1000u / (qpc1 - hw->LoadStart);
        if (qpc1 < hw->LoadBoostUntilQpc && pm < 850u) {
            pm = 850u;
        }
        hw->LoadStart = qpc1;
        hw->LoadRunQpc = 0;
    }
    EgLoadSend(hw, pm);
}

static BOOLEAN EgHwRun(EG_HW *hw, const EG_SUBMIT *s)
{
    LARGE_INTEGER ms1;
    ULONG i, seq;
    BOOLEAN talk = hw->Logged < 12;
    ULONG64 busy0, qpc0, sleeps0;

    if (!hw->Attached || !hw->SelfTestOk || hw->Broken || !s->Virtual || !s->RootOk) {
        return FALSE;
    }
    if (s->Ibs == NULL &&                   // W3: an IB list is checked entry by entry
        (s->Size < 4 || (s->Size & 3u) != 0 || s->Size > 0x100000u ||
         s->Va < 0x40000000ull || s->Va + s->Size > 0x100000000ull)) {
        return FALSE;
    }
    if ((READ_REGISTER_ULONG((volatile ULONG *)(hw->Gpucc + EG_GX_GDSCR)) & 0x80000000u) == 0) {
        EgLog("hw run: gx is off", 0);
        hw->Broken = TRUE;
        return FALSE;
    }
    // G3: GX is on (checked just above), so the counters can be read
    if (!hw->PerfOn) {
        EgPerfStart(hw);
    }
    busy0 = EgGpuRead64(hw, EG_PERF_RBBM0);
    qpc0 = (ULONG64)KeQueryPerformanceCounter(NULL).QuadPart;
    EgLoadPreBoost(hw, qpc0);
    sleeps0 = hw->WaitSleeps;
    if (talk) {
        hw->Logged++;
        EgLog("hw run: va", s->Va);
        EgLog("hw run: bytes", s->Size);
        EgLog("hw run: root[1]", s->Root[1]);
        EgLogFlushNow();
    }
    BOOLEAN ptSwitched = FALSE;
    {
        LONG pgen = hw->PagingGen;
        if (hw->LastRoot[1] != s->Root[1] || hw->LastRoot[2] != s->Root[2] ||
            hw->LastRoot[3] != s->Root[3] || hw->LastPagingGen != pgen) {
            ptSwitched = TRUE;
            hw->Root[1] = s->Root[1];
            hw->Root[2] = s->Root[2];
            hw->Root[3] = s->Root[3];
            KeMemoryBarrier();
            WRITE_REGISTER_ULONG((volatile ULONG *)(hw->Smmu + hw->CbBase + EG_CB_TLBIALL), 0);
            WRITE_REGISTER_ULONG((volatile ULONG *)(hw->Smmu + hw->CbBase + EG_CB_TLBSYNC), 0);
            for (i = 0; i < 1000 && (EgCbRead(hw, EG_CB_TLBSTATUS) & 1u) != 0; i++) {
                KeStallExecutionProcessor(1);
            }
            hw->LastRoot[1] = s->Root[1];
            hw->LastRoot[2] = s->Root[2];
            hw->LastRoot[3] = s->Root[3];
            hw->LastPagingGen = pgen;
        }
    }

    seq = ++hw->Seq | 0xE1000000u;
    // D1b-6c: start every submission with clean GPU caches, as Linux msm does (a6xx_set_pagetable:
    // CACHE_INVALIDATE after every page table switch, "to be sure there isn't anything lingering";
    // a6xx_submit: PC_CCU_INVALIDATE_DEPTH + _COLOR before the IBs).  turnip relies on it (its own
    // start-of-command-buffer invalidates are only "pending" and emitted lazily).  Without them the
    // GPU could read UCHE / CCU lines left by the previous submission - another process's data at
    // the same GPU VA (every process allocates from the same 1-4 GB range), or stale texture lines of
    // GDI surfaces that win32k rewrote on the CPU: suspected cause of the colour blocks, offset /
    // ghost tiles and stale window contents on the desktop.
    // Only invalidate UCHE/CCU when switching page tables / paging generation (matches Linux
    // msm a6xx_set_pagetable). Back-to-back same-process batches (e.g. DWM animation/blur)
    // keep warm cache lines instead of thrashing DDR on every submission.
    if (ptSwitched) {
        EgRingPut(hw, EgPkt7(0x46, 1));         // CP_EVENT_WRITE
        EgRingPut(hw, 0x31u);                   // CACHE_INVALIDATE (UCHE)
        EgRingPut(hw, EgPkt7(0x46, 1));
        EgRingPut(hw, 0x18u);                   // PC_CCU_INVALIDATE_DEPTH
        EgRingPut(hw, EgPkt7(0x46, 1));
        EgRingPut(hw, 0x19u);                   // PC_CCU_INVALIDATE_COLOR
    }
    if (s->Ibs != NULL) {
        // W3: turnip's command streams, each as IB1 (they call their own IB2s).
        ULONG k;
        for (k = 0; k < s->IbCount; k++) {
            ULONG64 va = s->Ibs[k].iova;
            ULONG dw = s->Ibs[k].dwords;
            if (dw == 0 || dw > 0x100000u || va < ELISH_GPU_VA_MIN ||
                va + (ULONG64)dw * 4u > ELISH_GPU_VA_MAX) {
                EgLog("hw run: ib outside 1-4 GB, skipped, index", k);
                EgLog("  ib va", va);
                continue;
            }
            EgRingPut(hw, EgPkt7(0x3F, 3)); // CP_INDIRECT_BUFFER
            EgRingPut(hw, (ULONG)va);
            EgRingPut(hw, (ULONG)(va >> 32));
            EgRingPut(hw, dw);
        }
    } else {
        EgRingPut(hw, EgPkt7(0x3F, 3));     // CP_INDIRECT_BUFFER
        EgRingPut(hw, (ULONG)s->Va);
        EgRingPut(hw, (ULONG)(s->Va >> 32));
        EgRingPut(hw, s->Size / 4u);
    }
    EgRingPut(hw, EgPkt7(0x26, 0));         // CP_WAIT_FOR_IDLE
    // W3: CP_EVENT_WRITE CACHE_FLUSH_TS (as Linux msm's fence write): flushes the GPU's
    // caches to memory, then writes the marker, so the CPU sees the batch's results.
    EgRingPut(hw, EgPkt7(0x46, 4));
    EgRingPut(hw, 0x04u);                   // CACHE_FLUSH_TS
    EgRingPut(hw, EG_MARK_VA);
    EgRingPut(hw, 0);
    EgRingPut(hw, seq);
    KeMemoryBarrier();
    EgGpuWrite(hw, EG_CP_RB_WPTR, hw->Wptr);
    ms1.QuadPart = -10000;
    // W2b3: given up (and the hardware path switched off) before dxgkrnl's 2 s TDR resets
    // the engine.  W3: 1.5 s (real Vulkan batches are longer than the W2 fills).
    // D1b-6z9 (2026-11-28): D1b-6z8 measured ~4.4 ms per pipe->flush with 3 per frame: a batch longer
    // than the 1 ms stall phase slept in KeDelayExecutionThread, whose 1 ms request ends on the next
    // timer tick (up to 15.6 ms).  Stall-poll in 25 us steps for up to 12 ms (desktop batches take
    // 1-5 ms on the GPU), only then sleep.  Same ~1.5 s total before the batch is given up.
    // G2 (2026-12-08): the 12 ms stall phase kept one core busy for as long as the GPU worked
    // (desktop batches 1-5 ms each, several per frame).  Now: stall 300 us (short batches), then
    // sleep in 250 us steps on a high-resolution timer; ~1.5 s total as before.  Without the
    // timer (allocation failed): the D1b-6z9 loop.
    if (!hw->WaitTried) {
        hw->WaitTried = TRUE;
        KeInitializeEvent(&hw->WaitEvent, SynchronizationEvent, FALSE);
        hw->WaitTimer = ExAllocateTimer(EgWaitTimerCallback, hw, EX_TIMER_HIGH_RESOLUTION);
        EgLog("hw wait: high resolution timer", (ULONG64)(ULONG_PTR)hw->WaitTimer);
    }
    if (hw->WaitTimer != NULL) {
        // Low-latency wait without GIC IRQ:
        // Spin briefly (up to ~600 us) for fast desktop batches to avoid timer-wakeup jitter,
        // then sleep in 50 us high-res timer steps with an exact QPC deadline (~1.5 s).
        LARGE_INTEGER qf;
        ULONG64 qStart = (ULONG64)KeQueryPerformanceCounter(&qf).QuadPart;
        ULONG64 qDeadline = qStart + (ULONG64)(qf.QuadPart * 3LL) / 2ULL;
        for (i = 0; hw->Scratch[EG_MARK_INDEX] != seq; i++) {
            if (i < 40) {
                if (i < 8) {
                    YieldProcessor();
                } else {
                    KeStallExecutionProcessor(15);
                }
                hw->WaitSpins++;
            } else {
                KeClearEvent(&hw->WaitEvent);
                ExSetTimer(hw->WaitTimer, -500LL, 0, NULL);  // 50 us high-res step
                (VOID)KeWaitForSingleObject(&hw->WaitEvent, Executive, KernelMode, FALSE, &ms1);
                hw->WaitSleeps++;
            }
            if ((ULONG64)KeQueryPerformanceCounter(NULL).QuadPart > qDeadline) {
                break;
            }
        }
        if ((hw->Runs & 0x3FFFu) == 0) {
            EgLog("hw wait: runs", hw->Runs);
            EgLog("  stall steps", hw->WaitSpins);
            EgLog("  timer sleeps", hw->WaitSleeps);
        }
    } else {
        for (i = 0; i < 1980 && hw->Scratch[EG_MARK_INDEX] != seq; i++) {
            if (i < 480) {
                KeStallExecutionProcessor(25);
            } else {
                KeDelayExecutionThread(KernelMode, FALSE, &ms1);
            }
        }
    }
    hw->Runs++;
    {
        // G3: per batch: wall time of the run, and GPU busy cycles in it (the GPU is idle
        // before the run - one batch at a time - and after its marker)
        ULONG64 qpc1 = (ULONG64)KeQueryPerformanceCounter(NULL).QuadPart;
        ULONG64 busy1 = EgGpuRead64(hw, EG_PERF_RBBM0);
        ULONG64 d = busy1 >= busy0 ? busy1 - busy0 : 0;
        ULONG64 w = qpc1 - qpc0;

        hw->WinRuns++;
        if (hw->WaitSleeps != sleeps0) {
            hw->WinSleepRuns++;
        }
        if (hw->Scratch[EG_MARK_INDEX] != seq) {
            hw->WinFails++;
        }
        hw->WinRunQpc += w;
        if (w > hw->WinMaxRunQpc) {
            hw->WinMaxRunQpc = w;
        }
        hw->WinBusyCyc += d;
        if (d > hw->WinMaxBusyCyc) {
            hw->WinMaxBusyCyc = d;
        }
        hw->WinHist[d < 100000 ? 0 : d < 250000 ? 1 : d < 500000 ? 2 : d < 1000000 ? 3 : d < 2000000 ? 4 : 5]++;
        EgLoadReport(hw, qpc0, qpc1);
    }
    if (hw->Scratch[EG_MARK_INDEX] != seq) {
        EgLog("hw run: BATCH DID NOT FINISH, hardware path off; seq", seq);
        EgHwState(hw);
        {
            // W2b7: the translation of the fault address as the SMMU sees it (DRAM, uncached
            // reads) next to the CPU's cached view of the last leaf table written.
            ULONG64 fva = EgCbRead(hw, EG_CB_FAR_LO);
            ULONG64 e1, e2 = 0, e3 = 0;
            const ULONG64 mask = 0x0000FFFFFFFFF000ull;

            e1 = (fva >> 30) < 4 ? hw->Root[fva >> 30] : 0;
            EgLog("  fault walk: level 1 entry", e1);
            if ((e1 & 3u) == 3u && EgReadTableEntries(e1 & mask, (ULONG)((fva >> 21) & 511u), 1, &e2)) {
                EgLog("  fault walk: level 2 entry (dram)", e2);
                if ((e2 & 3u) == 3u && EgReadTableEntries(e2 & mask, (ULONG)((fva >> 12) & 511u), 1, &e3)) {
                    EgLog("  fault walk: leaf entry (dram)", e3);
                }
            }
            if (g_LeafCpu != NULL && fva >= g_LeafVaBase && fva < g_LeafVaBase + 0x200000ull) {
                EgLog("  fault walk: leaf entry (cpu cached view)",
                      g_LeafCpu[(fva - g_LeafVaBase) >> 12]);
            }
        }
        EgLogFlushNow();
        hw->Broken = TRUE;
        return FALSE;
    }
    if (talk) {
        EgLog("hw run: finished, wait steps", i);
        EgHwState(hw);
        EgLogFlushNow();
    }
    return TRUE;
}

// D1a (2026-11-17): read-only probe of the display state UEFI left (the screen is on, so the MDSS
// AHB/core clocks run).  Logs the boot framebuffer pipe (address, size, stride, format), CTL /
// INTF1 state and every interrupt enable/status the D1 display takeover must handle (W1: binding a
// driver to GPU0 reset the SoC ~1 s later, most likely a storm on level interrupt GSIV 115 MDSS).
// Nothing is written.  Runs once, at the first poll.
// D1b: compiled out (it bugchecked 0x124: CTL0/1 or INTF1 unclocked).  Kept for reference.
#if 0
static VOID EgDisplayProbe(VOID)
{
    static const ULONG sspp[8] = { 0x4000, 0x6000, 0x8000, 0xA000, 0x24000, 0x26000, 0x28000, 0x2A000 };
    PHYSICAL_ADDRESS pa;
    volatile UCHAR *m;
    ULONG i, o;

    pa.QuadPart = (LONGLONG)EG_MDSS_PA;
    m = (volatile UCHAR *)MmMapIoSpaceEx(pa, EG_MDSS_LEN, PAGE_READWRITE | PAGE_NOCACHE);
    if (m == NULL) {
        EgLog("disp: mdss map failed", 0);
        return;
    }
#define RD(off) READ_REGISTER_ULONG((volatile ULONG *)(m + (off)))
    EgLog("disp: mdss hw version", RD(0x0));
    EgLog("disp: mdss hw intr status", RD(0x10));
    EgLogFlushNow();
    // DPU top: first 32 registers (hw version, split / clock control, interrupt en/status/clear).
    for (o = 0; o < 0x80; o += 4) {
        EgLog("disp: top reg", o);
        EgLog("disp:   value", RD(EG_DPU + o));
    }
    EgLogFlushNow();
    for (i = 0; i < 8; i++) {
        ULONG b = EG_DPU + sspp[i];
        ULONG addr = RD(b + 0x14);
        EgLog("disp: sspp (0-3 vig, 4-7 dma)", i);
        EgLog("disp:   src size (h<<16|w)", RD(b + 0x00));
        EgLog("disp:   src img size", RD(b + 0x04));
        EgLog("disp:   out size", RD(b + 0x0C));
        EgLog("disp:   src0 addr", addr);
        EgLog("disp:   ystride0", RD(b + 0x24));
        EgLog("disp:   src format", RD(b + 0x30));
        EgLog("disp:   unpack pattern", RD(b + 0x34));
        EgLog("disp:   op mode", RD(b + 0x38));
    }
    EgLogFlushNow();
    for (i = 0; i < 2; i++) {
        ULONG b = EG_DPU + 0x16000 + i * 0x1000;
        EgLog("disp: ctl", i);
        EgLog("disp:   layer lm0", RD(b + 0x00));
        EgLog("disp:   top", RD(b + 0x14));
        EgLog("disp:   flush", RD(b + 0x18));
        EgLog("disp:   start", RD(b + 0x1C));
    }
    // INTF1 (DSI): timing engine enable, config, sizes, interrupt en/status (0x1C0 / 0x1C4).
    for (o = 0; o < 0x40; o += 4) {
        EgLog("disp: intf1 reg", o);
        EgLog("disp:   value", RD(EG_DPU + 0x6B800 + o));
    }
    EgLog("disp: intf1 intr en", RD(EG_DPU + 0x6B800 + 0x1C0));
    EgLog("disp: intf1 intr status", RD(EG_DPU + 0x6B800 + 0x1C4));
#undef RD
    EgLogFlushNow();
    MmUnmapIoSpace((PVOID)m, EG_MDSS_LEN);
}
#endif

// Called by the worker every 200 ms (10 minutes total) until the GPU is found (or 10 minutes have passed).
// The GPU is brought up by gpu_boot.c a few seconds after boot; the ring pointer
// must sit at the final value, idle, for five polls in a row (~1 s) before anything is written.
static VOID EgHwPoll(EG_ADAPTER *a)
{
    EG_HW *hw = &a->Hw;
    BOOLEAN talk, ready;

    hw->Polls++;
    // B1: the PEP no longer powers the GPU AHB clock / CX domain at boot; a GPUCC read before
    // gpu_boot.c has done it would hang the bus.  Wait (the 10 minute limit still applies).
    if (!EgBootGpuccSafe()) {
        if (hw->Polls == 1 || hw->Polls == 60) {
            EgLog("hw: waiting for the GPU power-up (gpu_boot)", hw->Polls);
        }
        if (hw->Polls >= 3000) {
            EgLog("hw: GPU never powered up, giving up", hw->Polls);
            hw->Done = TRUE;
        }
        return;
    }
    if (hw->Gpucc == NULL) {
        PHYSICAL_ADDRESS pa;

        pa.QuadPart = (LONGLONG)EG_GPUCC_PA;
        hw->Gpucc = (volatile UCHAR *)MmMapIoSpaceEx(pa, EG_GPUCC_LEN, PAGE_READWRITE | PAGE_NOCACHE);
        pa.QuadPart = (LONGLONG)EG_SMMU_PA;
        hw->Smmu = (volatile UCHAR *)MmMapIoSpaceEx(pa, EG_SMMU_LEN, PAGE_READWRITE | PAGE_NOCACHE);
        pa.QuadPart = (LONGLONG)EG_GPU_PA;
        hw->Gpu = (volatile UCHAR *)MmMapIoSpaceEx(pa, EG_GPU_LEN, PAGE_READWRITE | PAGE_NOCACHE);
        if (hw->Gpucc == NULL || hw->Smmu == NULL || hw->Gpu == NULL) {
            EgLog("hw: register map failed", 0);
            hw->Done = TRUE;
            return;
        }
        EgLog("hw: registers mapped, about to read gx gdscr", 1);
        EgLogFlushNow();
    }
#if 0
    // D1a probe: bugchecked 0x124 on every boot (CTL0/1 or INTF1 unclocked).  NEVER re-enable.
    if (hw->Polls == 1) {
        EgDisplayProbe();
    }
#endif
    talk = hw->Polls == 1 || hw->Polls == 60 || hw->Polls == 600;
    ready = EgHwReady(hw, talk);
    if (talk) {
        EgLogFlushNow();
    }
    if (!ready) {
        hw->ReadyPolls = 0;
        if (hw->Polls >= 3000) {
            EgLog("hw: gpu never reached the PEP's final state, giving up", hw->Polls);
            EgLogFlushNow();
            hw->Done = TRUE;
        }
        return;
    }
    if (++hw->ReadyPolls < 5) {
        return;
    }
    hw->Done = TRUE;
    EgLog("hw: gpu idle in the PEP's final state, poll", hw->Polls);
    (VOID)EgHwReady(hw, TRUE);
    EgLogFlushNow();
    if (EgHwAttach(hw)) {
        EgHwSelfTest(hw);
        EgHwMapFb(hw);                      // D1b-5
    } else {
        EgLog("hw: attach failed", 0);
    }
    EgLogFlushNow();
}

// ---- software completion ---------------------------------------------------------------
static BOOLEAN EgSyncNotify(PVOID context)
{
    EG_ADAPTER *a = (EG_ADAPTER *)context;
    static volatile LONG calls;
    BOOLEAN queued;
    LONG n = InterlockedIncrement(&calls);

    // W2b5 diagnostics.  dxgkrnl 22621 DxgNotifyInterruptCB drops the notification unless bit 1
    // of the scheduler callback state (FDO extension + 0xF50, DeviceHandle + 0x40 = extension;
    // DpiGetSchedulerCallbackState) is set.
    if (n <= 12) {
        // G1: no read of dxgkrnl's FDO extension (+0xF50 is 22621 only; BSOD risk on 26100+).
        EgLog("isr-sync: irql", KeGetCurrentIrql());
        EgLog("isr-sync: interrupt type", a->Notify.InterruptType);
        EgLog("isr-sync: fence", a->Notify.DmaCompleted.SubmissionFenceId);
    }
    a->Dxgk.DxgkCbNotifyInterrupt(a->Dxgk.DeviceHandle, &a->Notify);
    queued = a->Dxgk.DxgkCbQueueDpc(a->Dxgk.DeviceHandle);
    if (n <= 12) {
        EgLog("isr-sync: queue dpc returned", queued);
    }
    return TRUE;
}

// W2b6 (2026-11-16): the cause of the W2b2-W2b4 0x119 bugchecks.  dxgkrnl 22621
// DpSynchronizeExecution (DxgkCbSynchronizeExecution) on an adapter with no interrupt object
// runs the routine only when one of the FDO extension flags +0xA84..0xA89 / +0x487 is set,
// else it returns STATUS_UNSUCCESSFUL without calling it.  The status was ignored, so
// EgSyncNotify never ran and no completion ever reached dxgkrnl.  dxgmms2 VidSchiResetEngine
// snapshots the ring indices through the same call; the snapshot stays zeroed, hence
// 0x119 (0x800, 0, 3, 0) = (ring index 0 = 0, 3 packets in flight).  +0xA84 is set in
// DpiAddDevice from the PnP registry value "SoftGPUAdapter" (Microsoft's interrupt-less
// SoftGPU test drivers); the install job and the INF now write it.  With it, the routine
// runs at IRQL 3 under dxgkrnl's spin lock.  Fallback if the flag is missing: call the
// routine at DISPATCH_LEVEL ourselves (completions still flow; dxgmms2's own synchronized
// snapshots keep failing, so TDR must stay off in that case).
static KSPIN_LOCK g_SyncFallbackLock;
static volatile LONG g_SyncCalls;

static VOID EgSync(EG_ADAPTER *a)
{
    BOOLEAN ret = FALSE;
    NTSTATUS st;
    LONG n = InterlockedIncrement(&g_SyncCalls);

    st = a->Dxgk.DxgkCbSynchronizeExecution(a->Dxgk.DeviceHandle, EgSyncNotify, a, 0, &ret);
    if (n <= 8) {
        EgLog("sync execution status", (ULONG)st);
        EgLog("  routine returned", ret);
    }
    if (!NT_SUCCESS(st)) {
        KIRQL irql;
        if (n <= 8) {
            EgLog("sync execution failed: fallback at dispatch level", (ULONG)st);
        }
        KeAcquireSpinLock(&g_SyncFallbackLock, &irql);
        (VOID)EgSyncNotify(a);
        KeReleaseSpinLock(&g_SyncFallbackLock, irql);
    }
}

// W1e: completion at PASSIVE_LEVEL in a worker thread (as Microsoft's render-only sample),
// each of the first steps logged and flushed, so a crash inside the notify path is pinned.
static VOID EgNotifyCompleted(EG_ADAPTER *a, UINT fence)
{
    RtlZeroMemory(&a->Notify, sizeof(a->Notify));
    a->Notify.InterruptType = DXGK_INTERRUPT_DMA_COMPLETED;
    a->Notify.DmaCompleted.SubmissionFenceId = fence;
    a->Notify.DmaCompleted.NodeOrdinal = 0;
    a->Notify.DmaCompleted.EngineOrdinal = 0;
    a->LastCompletedFence = (LONG)fence;
    EgSync(a);
}

// W2b3: the queue is dropped (and nothing in it reported) after a preemption or an engine
// reset: dxgkrnl resubmits or aborts those fences itself.  W2b2 bugchecked 0x119 2-3 min
// after boot (the test client's time) - most likely by reporting DMA_COMPLETED for fences
// already aborted by ResetEngine or covered by a DMA_PREEMPTED.
static ULONG EgDropQueue(EG_ADAPTER *a, const CHAR *why, BOOLEAN log)
{
    KIRQL irql;
    ULONG n;

    KeAcquireSpinLock(&a->QueueLock, &irql);
    n = a->QueueTail - a->QueueHead;
    while (a->QueueHead != a->QueueTail) {  // W3: free the dropped IB lists
        EG_SUBMIT *d = &a->Queue[a->QueueHead % EG_QUEUE];
        if (d->Ibs != NULL) {
            ExFreePoolWithTag(d->Ibs, EG_TAG);
            d->Ibs = NULL;
        }
        a->QueueHead++;
    }
    KeReleaseSpinLock(&a->QueueLock, irql);
    if (log) {
        EgLog(why, n);
    }
    return n;
}

// G3: every 10 s (checked after each batch, worker thread): the window's counter deltas and
// worker totals.  Units in the log: permille of the window / of GPU cycles, kHz, microseconds.
static ULONG64 EgPm(ULONG64 part, ULONG64 whole)
{
    return whole != 0 ? (part * 1000u) / whole : 0;
}

static VOID EgPerfWindow(EG_ADAPTER *a)
{
    EG_HW *hw = &a->Hw;
    ULONG64 now = KeQueryInterruptTime(), win, v[6], d[6], khz, qf;
    ULONG k;
    BOOLEAN back = FALSE;
    LONG subs, flips, vs;

    if (!hw->PerfOn || now - hw->PerfWinStart < EG_PERF_WINDOW) {
        return;
    }
    if ((READ_REGISTER_ULONG((volatile ULONG *)(hw->Gpucc + EG_GX_GDSCR)) & 0x80000000u) == 0) {
        return;                             // GX off: try after the next batch
    }
    win = now - hw->PerfWinStart;
    EgPerfRead(hw, v);
    for (k = 0; k < 6; k++) {
        if (v[k] < hw->PerfBase[k]) {
            back = TRUE;
        }
        d[k] = v[k] - hw->PerfBase[k];
    }
    subs = a->Submissions;
    flips = a->Flips;
    vs = a->Vsyncs;
    qf = hw->PerfQpcFreq != 0 ? hw->PerfQpcFreq : 1;
    if (back) {
        hw->PerfResets++;
        EgLog("perf: counter went backwards (gpu reset / collapse?), window dropped", hw->PerfResets);
    } else {
        khz = d[0] != 0 ? (d[1] * 19200u) / d[0] : 0;
        EgLog("perf: ---- window ms", win / 10000u);
        EgLog("perf: gpu clock khz (cycles / always-on)", khz);
        if (hw->PerfClockChecked == 0) {
            /* f670 (2026-12-21): the level the GMU accepted against the core clock the
             * GPU actually runs at.  A vote the GMU took but the hardware could not serve
             * shows up here as a measured clock far below the requested one. */
            hw->PerfClockChecked = 1;
            EgLog("perf: gpu clock requested / measured khz",
                  ((ULONG64)GmuHfiGetCurrentFreqKhz() << 32) | (khz & 0xFFFFFFFFu));
        }
        EgLog("perf: gpu cycles per ms of window (avg khz incl. clock-off time)", d[1] * 10000u / win);
        EgLog("perf: gpu busy permille of cycles (rbbm status masked)", EgPm(d[3], d[1]));
        EgLog("perf: cp busy permille of cycles", EgPm(d[2], d[1]));
        EgLog("perf: vbif (memory) busy permille of cycles", EgPm(d[4], d[1]));
        EgLog("perf: uche busy permille of cycles", EgPm(d[5], d[1]));
        EgLog("perf: always-on ticks permille of window (19.2 MHz check)", EgPm(d[0] * 25u / 48u, win));
        EgLog("perf: dxgkrnl in-flight permille of window (task manager basis)", EgPm(a->WinInflight, win));
        EgLog("perf: queue wait permille of window", EgPm(a->WinQueueWait, win));
        EgLog("perf: batches / with timer sleeps / not finished",
              ((ULONG64)hw->WinRuns << 40) | ((ULONG64)hw->WinSleepRuns << 20) | hw->WinFails);
        EgLog("perf: batch wall permille of window (EgHwRun)", EgPm(hw->WinRunQpc * 10000000u / qf, win));
        EgLog("perf: batch wall avg us", hw->WinRuns ? hw->WinRunQpc * 1000000u / qf / hw->WinRuns : 0);
        EgLog("perf: batch wall max us", hw->WinMaxRunQpc * 1000000u / qf);
        EgLog("perf: batch gpu busy avg us", (hw->WinRuns && khz) ? hw->WinBusyCyc * 1000u / khz / hw->WinRuns : 0);
        EgLog("perf: batch gpu busy max us", khz ? hw->WinMaxBusyCyc * 1000u / khz : 0);
        EgLog("perf: busy-cycle hist <100k / <250k / <500k",
              ((ULONG64)hw->WinHist[0] << 40) | ((ULONG64)hw->WinHist[1] << 20) | hw->WinHist[2]);
        EgLog("perf: busy-cycle hist <1M / <2M / >=2M",
              ((ULONG64)hw->WinHist[3] << 40) | ((ULONG64)hw->WinHist[4] << 20) | hw->WinHist[5]);
        EgLog("perf: submits / completed / preempts",
              ((ULONG64)(ULONG)(subs - a->WinSubmitBase) << 40) | ((ULONG64)a->WinCompleted << 20) | a->WinPreempts);
        EgLog("perf: dropped by preempt / flips / vsyncs",
              ((ULONG64)a->WinDropped << 40) | ((ULONG64)(ULONG)(flips - a->WinFlipBase) << 20) |
              (ULONG)(vs - a->WinVsyncBase));
        EgLog("perf: MDSS user-VA direct flip disabled / EFLP count",
              (ULONG64)(ULONG)g_EflpFlips);
    }
    RtlCopyMemory(hw->PerfBase, v, sizeof(v));
    hw->PerfWinStart = now;
    hw->WinRuns = hw->WinSleepRuns = hw->WinFails = 0;
    hw->WinRunQpc = hw->WinMaxRunQpc = hw->WinBusyCyc = hw->WinMaxBusyCyc = 0;
    RtlZeroMemory(hw->WinHist, sizeof(hw->WinHist));
    a->WinInflight = a->WinQueueWait = 0;
    a->WinCompleted = a->WinPreempts = a->WinDropped = 0;
    a->WinSubmitBase = subs;
    a->WinFlipBase = flips;
    a->WinVsyncBase = vs;
}

static BOOLEAN EgHwSeqDone(ULONG curSeq, ULONG targetSeq)
{
    if ((curSeq & 0xFF000000u) != 0xE1000000u) {
        return FALSE;
    }
    return (LONG)((curSeq << 8) - (targetSeq << 8)) >= 0;
}

static BOOLEAN EgHwSubmitAsync(EG_HW *hw, const EG_SUBMIT *s, ULONG *seqOut, ULONG64 *qpcOut)
{
    ULONG i, seq, rptr, used, need;
    BOOLEAN ptSwitched = FALSE;
    ULONG64 qpc0;

    if (!hw->Attached || !hw->SelfTestOk || hw->Broken || !s->Virtual || !s->RootOk) {
        return FALSE;
    }
    if (s->Ibs == NULL &&
        (s->Size < 4 || (s->Size & 3u) != 0 || s->Size > 0x100000u ||
         s->Va < 0x40000000ull || s->Va + s->Size > 0x100000000ull)) {
        return FALSE;
    }
    if ((READ_REGISTER_ULONG((volatile ULONG *)(hw->Gpucc + EG_GX_GDSCR)) & 0x80000000u) == 0) {
        EgLog("hw run: gx is off", 0);
        hw->Broken = TRUE;
        return FALSE;
    }
    need = (s->Ibs != NULL ? s->IbCount * 4u : 4u) + 32u;
    rptr = EgGpuRead(hw, EG_CP_RB_RPTR);
    used = (hw->Wptr - rptr) & (EG_RING_DWORDS - 1u);
    if (used + need >= EG_RING_DWORDS) {
        return FALSE;
    }
    if (!hw->PerfOn) {
        EgPerfStart(hw);
    }
    qpc0 = (ULONG64)KeQueryPerformanceCounter(NULL).QuadPart;
    EgLoadPreBoost(hw, qpc0);
    {
        LONG pgen = hw->PagingGen;
        if (hw->LastRoot[1] != s->Root[1] || hw->LastRoot[2] != s->Root[2] ||
            hw->LastRoot[3] != s->Root[3] || hw->LastPagingGen != pgen) {
            ptSwitched = TRUE;
            hw->Root[1] = s->Root[1];
            hw->Root[2] = s->Root[2];
            hw->Root[3] = s->Root[3];
            KeMemoryBarrier();
            WRITE_REGISTER_ULONG((volatile ULONG *)(hw->Smmu + hw->CbBase + EG_CB_TLBIALL), 0);
            WRITE_REGISTER_ULONG((volatile ULONG *)(hw->Smmu + hw->CbBase + EG_CB_TLBSYNC), 0);
            for (i = 0; i < 1000 && (EgCbRead(hw, EG_CB_TLBSTATUS) & 1u) != 0; i++) {
                KeStallExecutionProcessor(1);
            }
            hw->LastRoot[1] = s->Root[1];
            hw->LastRoot[2] = s->Root[2];
            hw->LastRoot[3] = s->Root[3];
            hw->LastPagingGen = pgen;
        }
    }
    seq = ((++hw->Seq) & 0x00FFFFFFu) | 0xE1000000u;
    if (ptSwitched) {
        EgRingPut(hw, EgPkt7(0x46, 1));         // CP_EVENT_WRITE
        EgRingPut(hw, 0x31u);                   // CACHE_INVALIDATE (UCHE)
        EgRingPut(hw, EgPkt7(0x46, 1));
        EgRingPut(hw, 0x18u);                   // PC_CCU_INVALIDATE_DEPTH
        EgRingPut(hw, EgPkt7(0x46, 1));
        EgRingPut(hw, 0x19u);                   // PC_CCU_INVALIDATE_COLOR
    }
    if (s->Ibs != NULL) {
        ULONG k;
        for (k = 0; k < s->IbCount; k++) {
            ULONG64 va = s->Ibs[k].iova;
            ULONG dw = s->Ibs[k].dwords;
            if (dw == 0 || dw > 0x100000u || va < ELISH_GPU_VA_MIN ||
                va + (ULONG64)dw * 4u > ELISH_GPU_VA_MAX) {
                continue;
            }
            EgRingPut(hw, EgPkt7(0x3F, 3)); // CP_INDIRECT_BUFFER
            EgRingPut(hw, (ULONG)va);
            EgRingPut(hw, (ULONG)(va >> 32));
            EgRingPut(hw, dw);
        }
    } else {
        EgRingPut(hw, EgPkt7(0x3F, 3));     // CP_INDIRECT_BUFFER
        EgRingPut(hw, (ULONG)s->Va);
        EgRingPut(hw, (ULONG)(s->Va >> 32));
        EgRingPut(hw, s->Size / 4u);
    }
    EgRingPut(hw, EgPkt7(0x26, 0));         // CP_WAIT_FOR_IDLE
    EgRingPut(hw, EgPkt7(0x46, 4));
    EgRingPut(hw, 0x04u);                   // CACHE_FLUSH_TS
    EgRingPut(hw, EG_MARK_VA);
    EgRingPut(hw, 0);
    EgRingPut(hw, seq);
    KeMemoryBarrier();
    EgGpuWrite(hw, EG_CP_RB_WPTR, hw->Wptr);
    if (!hw->WaitTried) {
        hw->WaitTried = TRUE;
        KeInitializeEvent(&hw->WaitEvent, SynchronizationEvent, FALSE);
        hw->WaitTimer = ExAllocateTimer(EgWaitTimerCallback, hw, EX_TIMER_HIGH_RESOLUTION);
        EgLog("hw wait: high resolution timer", (ULONG64)(ULONG_PTR)hw->WaitTimer);
    }
    *seqOut = seq;
    *qpcOut = qpc0;
    return TRUE;
}

static ULONG EgDrainInflight(EG_ADAPTER *a, BOOLEAN waitAll, BOOLEAN discard)
{
    EG_HW *hw = &a->Hw;
    ULONG completed = 0;
    LARGE_INTEGER ms1;
    LARGE_INTEGER qf;
    ULONG64 qStart = 0, qDeadline = 0;
    ULONG spin = 0;

    ms1.QuadPart = -10000;
    if (waitAll && !discard && a->InflightHead != a->InflightTail) {
        qStart = (ULONG64)KeQueryPerformanceCounter(&qf).QuadPart;
        qDeadline = qStart + (ULONG64)(qf.QuadPart * 3LL) / 2ULL;
    }

    while (a->InflightHead != a->InflightTail) {
        EG_INFLIGHT *e = &a->Inflight[a->InflightHead % EG_INFLIGHT_MAX];
        ULONG curSeq = hw->Scratch[EG_MARK_INDEX];
        BOOLEAN done = discard || EgHwSeqDone(curSeq, e->Seq);

        if (!done) {
            if (!waitAll) {
                break;
            }
            if ((ULONG64)KeQueryPerformanceCounter(NULL).QuadPart > qDeadline) {
                EgLog("hw async: DRAIN TIMEOUT, hardware path off; seq", e->Seq);
                EgHwState(hw);
                hw->WinFails++;
                hw->Broken = TRUE;
                discard = TRUE;
                done = TRUE;
            } else {
                if (hw->WaitTimer != NULL) {
                    if (spin < 40) {
                        if (spin < 8) {
                            YieldProcessor();
                        } else {
                            KeStallExecutionProcessor(15);
                        }
                        hw->WaitSpins++;
                    } else {
                        KeClearEvent(&hw->WaitEvent);
                        ExSetTimer(hw->WaitTimer, -500LL, 0, NULL);
                        (VOID)KeWaitForSingleObject(&hw->WaitEvent, Executive, KernelMode, FALSE, &ms1);
                        hw->WaitSleeps++;
                    }
                    spin++;
                } else {
                    KeStallExecutionProcessor(25);
                }
                continue;
            }
        }
        {
            ULONG64 qpc1 = (ULONG64)KeQueryPerformanceCounter(NULL).QuadPart;
            ULONG64 w = qpc1 >= e->QpcStart ? qpc1 - e->QpcStart : 0;
            ULONG64 t1 = KeQueryInterruptTime();
            ULONG64 from = e->SubmitTime > a->PerfLastDone ? e->SubmitTime : a->PerfLastDone;

            hw->WinRuns++;
            hw->WinRunQpc += w;
            if (w > hw->WinMaxRunQpc) {
                hw->WinMaxRunQpc = w;
            }
            EgLoadReport(hw, e->QpcStart, qpc1);
            if (e->Ibs != NULL) {
                ExFreePoolWithTag(e->Ibs, EG_TAG);
                e->Ibs = NULL;
            }
            if (!discard && e->Epoch == a->Epoch &&
                (LONG)(e->Fence - (UINT)a->LastCompletedFence) > 0) {
                EgNotifyCompleted(a, e->Fence);
                a->WinInflight += t1 > from ? t1 - from : 0;
                a->PerfLastDone = t1;
                a->WinCompleted++;
                completed++;
            }
        }
        a->InflightHead++;
        spin = 0;
    }
    return completed;
}

static VOID EgCompleteOnce(EG_ADAPTER *a)
{
    BOOLEAN talk;

    for (;;) {
        EG_SUBMIT s = { 0 };                // G3: zeroed (C4701 on s.Time)
        KIRQL irql;
        BOOLEAN have = FALSE, needSwitch;
        LONG epoch = a->Epoch;
        LONG preempt = InterlockedExchange(&a->PendingPreemptFence, 0);

        (VOID)EgDrainInflight(a, FALSE, FALSE);
        EgPerfWindow(a);

        if (epoch != a->SeenEpoch) {        // ResetEngine / ResetFromTimeout happened
            a->SeenEpoch = epoch;
            (VOID)EgDrainInflight(a, TRUE, TRUE);
            (VOID)EgDropQueue(a, "engine reset: queued submissions dropped", TRUE);
        }
        if (preempt != 0) {
            // Drain any already-finished (and in-flight) GPU batches before answering preemption
            // so we preserve forward progress and report the exact LastCompletedFence.
            BOOLEAN plog = InterlockedIncrement(&a->PreemptLogs) <= 16;
            (VOID)EgDrainInflight(a, TRUE, FALSE);
            a->WinDropped += EgDropQueue(a, "preempt: queued submissions dropped", plog);
            a->WinPreempts++;
            RtlZeroMemory(&a->Notify, sizeof(a->Notify));
            a->Notify.InterruptType = DXGK_INTERRUPT_DMA_PREEMPTED;
            a->Notify.DmaPreempted.PreemptionFenceId = (UINT)preempt;
            a->Notify.DmaPreempted.LastCompletedFenceId = (UINT)a->LastCompletedFence;
            a->Notify.DmaPreempted.NodeOrdinal = 0;
            a->Notify.DmaPreempted.EngineOrdinal = 0;
            EgSync(a);
            if (plog) {
                EgLog("preempt answered, fence", (ULONG)preempt);
                EgLog("  last completed", (ULONG)a->LastCompletedFence);
            }
            continue;
        }
        if ((a->InflightTail - a->InflightHead) >= EG_INFLIGHT_MAX) {
            (VOID)EgDrainInflight(a, TRUE, FALSE);
            continue;
        }
        KeAcquireSpinLock(&a->QueueLock, &irql);
        if (a->QueueHead != a->QueueTail) {
            s = a->Queue[a->QueueHead % EG_QUEUE];
            a->QueueHead++;
            have = TRUE;
        }
        KeReleaseSpinLock(&a->QueueLock, irql);
        if (!have) {
            if (a->InflightHead != a->InflightTail) {
                // Wait briefly for in-flight batches without blocking new submissions long.
                LARGE_INTEGER w50;
                w50.QuadPart = -500LL;
                if (a->Hw.WaitTimer != NULL) {
                    KeClearEvent(&a->Hw.WaitEvent);
                    ExSetTimer(a->Hw.WaitTimer, -500LL, 0, NULL);
                    (VOID)KeWaitForSingleObject(&a->Hw.WaitEvent, Executive, KernelMode, FALSE, &w50);
                    a->Hw.WaitSleeps++;
                } else {
                    KeStallExecutionProcessor(25);
                }
                if (EgDrainInflight(a, FALSE, FALSE) > 0 || a->QueueHead != a->QueueTail ||
                    a->PendingPreemptFence != 0 || a->Epoch != a->SeenEpoch) {
                    continue;
                }
                continue;
            }
            break;
        }
        {
            ULONG64 t0 = KeQueryInterruptTime();
            a->WinQueueWait += t0 > s.Time ? t0 - s.Time : 0;
        }
        needSwitch = (a->InflightHead != a->InflightTail) &&
                     (a->Hw.LastRoot[1] != s.Root[1] || a->Hw.LastRoot[2] != s.Root[2] ||
                      a->Hw.LastRoot[3] != s.Root[3] || a->Hw.LastPagingGen != a->Hw.PagingGen);
        if (needSwitch) {
            (VOID)EgDrainInflight(a, TRUE, FALSE);
        }
        {
            ULONG seq = 0;
            ULONG64 qpc0 = 0;
            if (EgHwSubmitAsync(&a->Hw, &s, &seq, &qpc0)) {
                EG_INFLIGHT *slot = &a->Inflight[a->InflightTail % EG_INFLIGHT_MAX];
                slot->Seq = seq;
                slot->Fence = s.Fence;
                slot->Epoch = epoch;
                slot->SubmitTime = s.Time;
                slot->QpcStart = qpc0;
                slot->Ibs = s.Ibs;
                a->InflightTail++;
                talk = InterlockedIncrement(&a->Completions) <= 16;
                if (talk) {
                    EgLog("async submit: queued on GPU, fence", s.Fence);
                    EgLogFlushNow();
                }
                continue;
            }
        }
        // Fallback (non-GPU / ring full / broken): drain in-flight first to keep fence order.
        (VOID)EgDrainInflight(a, TRUE, FALSE);
        if (s.Ibs != NULL) {
            ExFreePoolWithTag(s.Ibs, EG_TAG);
            s.Ibs = NULL;
        }
        talk = InterlockedIncrement(&a->Completions) <= 16;
        if (a->Epoch != epoch) {
            continue;
        }
        if ((LONG)(s.Fence - (UINT)a->LastCompletedFence) <= 0) {
            continue;
        }
        if (talk) {
            EgLog("complete: software only, fence", s.Fence);
        }
        EgNotifyCompleted(a, s.Fence);
        a->WinCompleted++;
        if (talk) {
            EgLogFlushNow();
        }
    }
    // Queue overflow (never seen): report the newest submitted fence.
    if (a->Overflow != 0 && a->QueueHead == a->QueueTail && a->InflightHead == a->InflightTail &&
        (LONG)((UINT)a->LastSubmittedFence - (UINT)a->LastCompletedFence) > 0) {
        InterlockedExchange(&a->Overflow, 0);
        EgLog("complete: after queue overflow, fence", (ULONG)a->LastSubmittedFence);
        EgNotifyCompleted(a, (UINT)a->LastSubmittedFence);
    }
}
static VOID EgWorker(PVOID context)
{
    EG_ADAPTER *a = (EG_ADAPTER *)context;
    LARGE_INTEGER wait;

    wait.QuadPart = -1000000LL;             // 100 ms: also catches a missed wake-up
    KeSetPriorityThread(KeGetCurrentThread(), LOW_REALTIME_PRIORITY);
    EgLog("worker running", 1);
    // W1e bluescreen: this loop never ended, so after dxgkrnl's Stop/Remove/Unload the thread
    // ran on in the unloaded image.  W1f: it leaves when StopDevice sets WorkerStop.
    while (a->WorkerStop == 0) {
        KeWaitForSingleObject(&a->WorkEvent, Executive, KernelMode, FALSE, &wait);
        if (a->Started && a->WorkerStop == 0) {
            EgCompleteOnce(a);
            if (!a->Hw.Done) {              // W2a: every 200 ms until the GPU is attached
                ULONG64 now = KeQueryInterruptTime();
                if (now - a->Hw.LastPoll >= 2000000ull) {
                    a->Hw.LastPoll = now;
                    EgHwPoll(a);
                }
            }
        }
    }
    EgLog("worker exit", 1);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static VOID EgStopWorker(EG_ADAPTER *a)
{
    a->Started = FALSE;
    InterlockedExchange(&a->WorkerStop, 1);
    KeSetEvent(&a->WorkEvent, 0, FALSE);
    if (a->WorkerThread != NULL) {
        KeWaitForSingleObject(a->WorkerThread, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(a->WorkerThread);
        a->WorkerThread = NULL;
        EgLog("worker joined", 1);
    }
    if (a->Hw.WaitTimer != NULL) {          // G2: nothing waits on it once the worker is gone
        ExDeleteTimer(a->Hw.WaitTimer, TRUE, TRUE, NULL);
        a->Hw.WaitTimer = NULL;
    }
    a->Hw.WaitTried = FALSE;
}

static VOID EgQueueSubmit(EG_ADAPTER *a, const EG_SUBMIT *s)
{
    LONG n = InterlockedIncrement(&a->Submissions);
    KIRQL irql;

    KeAcquireSpinLock(&a->QueueLock, &irql);
    if (a->QueueTail - a->QueueHead < EG_QUEUE) {
        a->Queue[a->QueueTail % EG_QUEUE] = *s;
        a->Queue[a->QueueTail % EG_QUEUE].Time = KeQueryInterruptTime();
        a->QueueTail++;
    } else {
        InterlockedExchange(&a->Overflow, 1);
        if (s->Ibs != NULL) {               // W3: not queued, so not run: free it here
            ExFreePoolWithTag(s->Ibs, EG_TAG);
        }
    }
    KeReleaseSpinLock(&a->QueueLock, irql);
    InterlockedExchange(&a->LastSubmittedFence, (LONG)s->Fence);
    if (n <= 32 || (n & 0xFF) == 0) {
        EgLog("submit, fence", s->Fence);
        EgLog("  submit va", s->Va);
        EgLog("  submit bytes", s->Size);
    }
    if (s->IbCount > 0) {
        GmuDcvsNotifySubmit();
    }
    KeSetEvent(&a->WorkEvent, 0, FALSE);
}

// ---- PTE format: ARM LPAE, as the PEP's gpu_smmu.c (AP[1] for the render pipeline) -----
#define EG_PTE_TABLE        0x3ull
#define EG_PTE_PAGE         0x3ull
#define EG_PTE_AP_UNPRIV    (1ull << 6)
#define EG_PTE_AP_RO        (1ull << 7)
#define EG_PTE_AF           (1ull << 10)
#define EG_PTE_XN           (1ull << 54)

// W2b: where a DXGK_PTE points, as a CPU physical address the SMMU can output.  Segment 0 is
// system memory; the aperture segment's offsets go through the map kept from
// MAP_APERTURE_SEGMENT.  The header leaves the unit of PageAddress unclear ("high 52 bits"),
// so both readings are accepted: RAM here starts at 0x80000000, so a byte address is at
// least that, a frame number far below; an aperture offset in bytes is page aligned and, past
// the first 32 pages, larger than any page index.  Bank 1 outputs 32-bit addresses.
static BOOLEAN EgPtePhysical(const DXGK_PTE *p, ULONG64 *pa)
{
    ULONG64 v = p->PageAddress;

    if (p->Segment == 0) {
        *pa = (v >= 0x80000000ull) ? (v & ~0xFFFull) : (v << PAGE_SHIFT);
    } else {
        ULONG64 page = ((v & 0xFFFull) == 0 && v >= EG_APERTURE_PAGES) ? (v >> PAGE_SHIFT) : v;
        if (p->Segment != EG_APERTURE_ID || g_Aperture == NULL || page >= EG_APERTURE_PAGES ||
            g_Aperture[page] == 0) {
            return FALSE;
        }
        *pa = (ULONG64)g_Aperture[page] << PAGE_SHIFT;
    }
    return *pa != 0 && *pa < 0x1000000000ull;      // 36 bits: bank 1 after EgHwAttach
}

static ULONG64 EgEncodePte(EG_ADAPTER *a, const DXGK_PTE *p, UINT level)
{
    ULONG64 pa;

    if (InterlockedIncrement(&a->PteLogged) <= 24) {
        EgLog("pte flags", p->Flags);
        EgLog("  pte address", p->PageAddress);
        EgLog("  pte level", level);
    }
    if (!p->Valid) {
        return 0;
    }
    if (!EgPtePhysical(p, &pa)) {
        if (InterlockedIncrement(&a->PteErrors) <= 16) {
            EgLog("pte NOT RESOLVED, flags", p->Flags);
            EgLog("  pte address", p->PageAddress);
        }
        return 0;
    }
    if (level != 0) {                       // level 0 = leaf
        return pa | EG_PTE_TABLE;
    }
    return pa | EG_PTE_PAGE | EG_PTE_AF | EG_PTE_AP_UNPRIV |
           (p->ReadOnly ? EG_PTE_AP_RO : 0) | (p->NoExecute ? EG_PTE_XN : 0);
}

// ---- D1b: display (2026-11-20) ---------------------------------------------------------
// With the registry value Services\elishrgpu\Parameters\DisplayEnable = 1 the adapter reports
// one VidPN source and one target (the tablet panel, 1600x2560 portrait, 60 Hz) and shows the
// primary surface by COPYING it with the CPU into the boot framebuffer the firmware left
// scanning out (PA 0x9C000000, stride 6400, 32 bpp; DPU VIG0+VIG1).  No MDSS/DPU register is
// touched (D1a: reading CTL/INTF bugchecked 0x124).  VSync is a 60 Hz software tick.  Without
// the value (default) nothing here runs: 0 sources, render only, exactly as build 0x0300.
// The BasicDisplay adapter on GPU0 must be disabled for Windows to use this one (install job);
// the revert job clears DisplayEnable and re-enables GPU0.
// (g_DisplayEnable is defined above EgHwMapFb.)

// K1: Parameters\RefreshHz (REG_DWORD 60 or 120); anything else = 120 (the panel's real rate).
static ULONG EgReadRefreshHz(PUNICODE_STRING registry)
{
    WCHAR buf[300];
    UNICODE_STRING path;
    RTL_QUERY_REGISTRY_TABLE q[2];
    ULONG value = 0;
    NTSTATUS st;

    if (registry == NULL || registry->Buffer == NULL ||
        registry->Length + 32u * sizeof(WCHAR) > sizeof(buf)) {
        return 120u;
    }
    RtlInitEmptyUnicodeString(&path, buf, sizeof(buf));
    RtlCopyUnicodeString(&path, registry);
    if (!NT_SUCCESS(RtlAppendUnicodeToString(&path, L"\\Parameters")) ||
        path.Length + sizeof(WCHAR) > path.MaximumLength) {
        return 120u;
    }
    buf[path.Length / sizeof(WCHAR)] = L'\0';
    RtlZeroMemory(q, sizeof(q));
    q[0].Flags = RTL_QUERY_REGISTRY_DIRECT | RTL_QUERY_REGISTRY_REQUIRED | RTL_QUERY_REGISTRY_TYPECHECK;
    q[0].Name = L"RefreshHz";
    q[0].EntryContext = &value;
    q[0].DefaultType = (REG_DWORD << RTL_QUERY_REGISTRY_TYPECHECK_SHIFT) | REG_NONE;
    st = RtlQueryRegistryValues(RTL_REGISTRY_ABSOLUTE, buf, q, NULL, NULL);
    EgLog("disp: registry RefreshHz status", (ULONG)st);
    if (!NT_SUCCESS(st) || (value != 60u && value != 120u)) {
        value = 120u;
    }
    EgLog("disp: refresh Hz", value);
    return value;
}

static ULONG EgReadDisplayEnable(PUNICODE_STRING registry)
{
    WCHAR buf[300];
    UNICODE_STRING path;
    RTL_QUERY_REGISTRY_TABLE q[2];
    ULONG value = 0;
    NTSTATUS st;

    if (registry == NULL || registry->Buffer == NULL ||
        registry->Length + 32u * sizeof(WCHAR) > sizeof(buf)) {
        return 0;
    }
    RtlInitEmptyUnicodeString(&path, buf, sizeof(buf));
    RtlCopyUnicodeString(&path, registry);
    if (!NT_SUCCESS(RtlAppendUnicodeToString(&path, L"\\Parameters")) ||
        path.Length + sizeof(WCHAR) > path.MaximumLength) {
        return 0;
    }
    buf[path.Length / sizeof(WCHAR)] = L'\0';
    RtlZeroMemory(q, sizeof(q));
    q[0].Flags = RTL_QUERY_REGISTRY_DIRECT | RTL_QUERY_REGISTRY_REQUIRED | RTL_QUERY_REGISTRY_TYPECHECK;
    q[0].Name = L"DisplayEnable";
    q[0].EntryContext = &value;
    q[0].DefaultType = (REG_DWORD << RTL_QUERY_REGISTRY_TYPECHECK_SHIFT) | REG_NONE;
    st = RtlQueryRegistryValues(RTL_REGISTRY_ABSOLUTE, buf, q, NULL, NULL);
    EgLog("disp: registry DisplayEnable status", (ULONG)st);
    EgLog("disp: registry DisplayEnable value", NT_SUCCESS(st) ? value : 0);
    return NT_SUCCESS(st) ? value : 0;
}

// D1c: Parameters\FbBuffers (REG_DWORD): 0 / missing = auto (triple if 0x9E000000..0x9F000000 is
// outside OS RAM, else double), 1 = single buffer (UMD writes buffer 0 only, no flips),
// 2 = double (never use FB2), 3 = triple (only if FB2 is really reserved).
static ULONG EgReadFbBuffers(PUNICODE_STRING registry)
{
    WCHAR buf[300];
    UNICODE_STRING path;
    RTL_QUERY_REGISTRY_TABLE q[2];
    ULONG value = 0;
    NTSTATUS st;

    if (registry == NULL || registry->Buffer == NULL ||
        registry->Length + 32u * sizeof(WCHAR) > sizeof(buf)) {
        return 0;
    }
    RtlInitEmptyUnicodeString(&path, buf, sizeof(buf));
    RtlCopyUnicodeString(&path, registry);
    if (!NT_SUCCESS(RtlAppendUnicodeToString(&path, L"\\Parameters")) ||
        path.Length + sizeof(WCHAR) > path.MaximumLength) {
        return 0;
    }
    buf[path.Length / sizeof(WCHAR)] = L'\0';
    RtlZeroMemory(q, sizeof(q));
    q[0].Flags = RTL_QUERY_REGISTRY_DIRECT | RTL_QUERY_REGISTRY_REQUIRED | RTL_QUERY_REGISTRY_TYPECHECK;
    q[0].Name = L"FbBuffers";
    q[0].EntryContext = &value;
    q[0].DefaultType = (REG_DWORD << RTL_QUERY_REGISTRY_TYPECHECK_SHIFT) | REG_NONE;
    st = RtlQueryRegistryValues(RTL_REGISTRY_ABSOLUTE, buf, q, NULL, NULL);
    if (!NT_SUCCESS(st) || value > 3u) {
        value = 0;
    }
    EgLog("disp: registry FbBuffers (0 auto 1 single 2 double 3 triple) status / value",
          ((ULONG64)(ULONG)st << 32) | value);
    return value;
}

// Software vsync: own notify buffer (the worker's Notify is for DMA completions); dxgkrnl
// serialises the routines, the display thread is the only writer of VsyncNotify.
static BOOLEAN EgSyncVsync(PVOID context)
{
    EG_ADAPTER *a = (EG_ADAPTER *)context;

    a->Dxgk.DxgkCbNotifyInterrupt(a->Dxgk.DeviceHandle, &a->VsyncNotify);
    a->Dxgk.DxgkCbQueueDpc(a->Dxgk.DeviceHandle);
    return TRUE;
}

static VOID EgVsync(EG_ADAPTER *a, LONGLONG address)
{
    BOOLEAN ret = FALSE;
    NTSTATUS st;

    RtlZeroMemory(&a->VsyncNotify, sizeof(a->VsyncNotify));
    a->VsyncNotify.InterruptType = DXGK_INTERRUPT_CRTC_VSYNC;
    a->VsyncNotify.CrtcVsync.VidPnTargetId = 0;
    a->VsyncNotify.CrtcVsync.PhysicalAddress.QuadPart = address;
    st = a->Dxgk.DxgkCbSynchronizeExecution(a->Dxgk.DeviceHandle, EgSyncVsync, a, 0, &ret);
    if (!NT_SUCCESS(st)) {
        KIRQL irql;
        KeAcquireSpinLock(&g_SyncFallbackLock, &irql);
        (VOID)EgSyncVsync(a);
        KeReleaseSpinLock(&g_SyncFallbackLock, irql);
    }
    if (InterlockedIncrement(&a->Vsyncs) <= 4) {
        EgLog("disp: vsync notified, sync status", (ULONG)st);
    }
}

// Read the primary snapshot consistently (seqlock).
static BOOLEAN EgPrimarySnapshot(EG_ADAPTER *a, UINT *seg, LONGLONG *addr, ULONG *pitch,
                                 ULONG *width, ULONG *height, ULONG64 *size, LONG *seq)
{
    ULONG tries;

    for (tries = 0; tries < 64; tries++) {
        LONG s1 = a->PrimarySeq;
        KeMemoryBarrier();
        if ((s1 & 1) == 0) {
            *seg = a->PrimarySegment;
            *addr = a->PrimaryAddress;
            *pitch = a->PrimaryPitch;
            *width = a->PrimaryWidth;
            *height = a->PrimaryHeight;
            *size = a->PrimarySize;
            KeMemoryBarrier();
            if (a->PrimarySeq == s1) {
                *seq = s1;
                return TRUE;
            }
        }
        YieldProcessor();
    }
    return FALSE;
}

// R1 (2026-12-06, landscape): the panel is native portrait (EG_FB_W x EG_FB_H) and the DPU cannot
// rotate by 90 degrees, so a rotated VidPN path is rotated by the CPU on its way into the framebuffer.
// Values are the path's D3DKMDT_VPPR_* (clockwise, like DISPLAYCONFIG_ROTATION); 90 / 270 have a
// landscape desktop (EG_FB_H x EG_FB_W).
static __forceinline ULONG EgRot(const EG_ADAPTER *a)
{
    LONG r = a->DispRotation;
    return (r == D3DKMDT_VPPR_ROTATE90 || r == D3DKMDT_VPPR_ROTATE180 || r == D3DKMDT_VPPR_ROTATE270)
               ? (ULONG)r : (ULONG)D3DKMDT_VPPR_IDENTITY;
}

static __forceinline BOOLEAN EgRotSwaps(ULONG r)
{
    return r == D3DKMDT_VPPR_ROTATE90 || r == D3DKMDT_VPPR_ROTATE270;
}

// Rotation to apply to a frame of `width` pixels: a portrait-wide frame while a 90 / 270 path is
// committed is already in panel orientation (pre-rotated by DWM, or a frame from before the switch).
static __forceinline ULONG EgRotFor(const EG_ADAPTER *a, ULONG width)
{
    ULONG r = EgRot(a);
    return (EgRotSwaps(r) && width == EG_FB_W) ? (ULONG)D3DKMDT_VPPR_IDENTITY : r;
}

// Desktop rectangle (dx, dy, w, h) -> framebuffer, rotated.  `s0` = the source pixel of desktop
// point (dx, dy), source rows `pitch` bytes apart; the caller makes sure every source pixel of the
// clipped rectangle can be read (and catches faults for user memory).  Framebuffer writes go along
// its rows (write-combined); the source is read with a stride (cached memory).
static VOID EgRotCopy(EG_ADAPTER *a, ULONG rot, const UCHAR *s0, SIZE_T pitch,
                      ULONG dx, ULONG dy, ULONG w, ULONG h, BOOLEAN rgba)
{
    const ULONG ws = EgRotSwaps(rot) ? EG_FB_H : EG_FB_W;
    const ULONG hs = EgRotSwaps(rot) ? EG_FB_W : EG_FB_H;
    ULONG dx0, dy0, dw, dh, px, py;

    if (a->Fb == NULL || dx >= ws || dy >= hs || w == 0 || h == 0) {
        return;
    }
    if (w > ws - dx) {
        w = ws - dx;
    }
    if (h > hs - dy) {
        h = hs - dy;
    }
    switch (rot) {
    case D3DKMDT_VPPR_ROTATE90:  dx0 = hs - dy - h; dy0 = dx;          dw = h; dh = w; break;
    case D3DKMDT_VPPR_ROTATE180: dx0 = ws - dx - w; dy0 = hs - dy - h; dw = w; dh = h; break;
    case D3DKMDT_VPPR_ROTATE270: dx0 = dy;          dy0 = ws - dx - w; dw = h; dh = w; break;
    default:                     dx0 = dx;          dy0 = dy;          dw = w; dh = h; break;
    }
    for (py = dy0; py < dy0 + dh && a->SystemDisplay == 0; py++) {
        ULONG *d = (ULONG *)((PUCHAR)a->Fb + (SIZE_T)py * EG_FB_PITCH) + dx0;
        const UCHAR *s;
        LONG_PTR step;
        switch (rot) {
        case D3DKMDT_VPPR_ROTATE90:      // panel (px, py) = desktop (py, hs - 1 - px)
            s = s0 + (SIZE_T)(h - 1) * pitch + (SIZE_T)(py - dx) * 4u;
            step = -(LONG_PTR)pitch;
            break;
        case D3DKMDT_VPPR_ROTATE180:     // panel (px, py) = desktop (ws - 1 - px, hs - 1 - py)
            s = s0 + (SIZE_T)(hs - 1 - py - dy) * pitch + (SIZE_T)(w - 1) * 4u;
            step = -4;
            break;
        case D3DKMDT_VPPR_ROTATE270:     // panel (px, py) = desktop (ws - 1 - py, px)
            s = s0 + (SIZE_T)(ws - 1 - py - dx) * 4u;
            step = (LONG_PTR)pitch;
            break;
        default:
            s = s0 + (SIZE_T)(py - dy) * pitch;
            step = 4;
            break;
        }
        if (rot == D3DKMDT_VPPR_IDENTITY && !rgba) {
            RtlCopyMemory(d, s, (SIZE_T)dw * 4u);
            continue;
        }
        for (px = 0; px < dw; px++, s += step) {
            ULONG v = *(const ULONG UNALIGNED *)s;
            if (rgba) {
                v = (v & 0xFF00FF00u) | ((v & 0xFFu) << 16) | ((v >> 16) & 0xFFu);   // RGBA -> BGRX
            }
            d[px] = v;
        }
    }
}

// D1b-3a: copy a rectangle of a 32 bpp surface that lives in the aperture segment (offset
// `addr`, row pitch `pitch`, `size` bytes, 0 = unknown) into the framebuffer at (dx, dy).
// Only the pages of the rows touched are mapped (write-combined, from the aperture map kept by
// MAP_APERTURE_SEGMENT).  PASSIVE..DISPATCH.
static BOOLEAN EgApertureToFb(EG_ADAPTER *a, LONGLONG addr, ULONG pitch, ULONG64 size,
                              ULONG sx, ULONG sy, ULONG dx, ULONG dy, ULONG w, ULONG h, BOOLEAN cached)
{
    ULONG64 start, end;
    ULONG first, last, pages, i, rowBytes;
    PMDL mdl;
    PPFN_NUMBER pfn;
    PUCHAR va;

    if (a->Fb == NULL || g_Aperture == NULL || addr < 0 || (addr & (PAGE_SIZE - 1)) != 0 || w == 0 || h == 0) {
        return FALSE;
    }
    const ULONG rot = EgRot(a);             // R1: desktop coordinates are rotated
    const ULONG ws = EgRotSwaps(rot) ? EG_FB_H : EG_FB_W;
    const ULONG hs = EgRotSwaps(rot) ? EG_FB_W : EG_FB_H;

    if (pitch == 0) {
        pitch = EG_FB_PITCH;
    }
    if (dx >= ws || dy >= hs) {
        return FALSE;
    }
    if (w > ws - dx) {
        w = ws - dx;
    }
    if (h > hs - dy) {
        h = hs - dy;
    }
    rowBytes = w * 4u;
    if ((ULONG64)sx * 4u + rowBytes > pitch) {
        return FALSE;
    }
    start = (ULONG64)sy * pitch + (ULONG64)sx * 4u;
    end = (ULONG64)(sy + h - 1) * pitch + (ULONG64)sx * 4u + rowBytes;
    if (size != 0 && end > size) {
        return FALSE;
    }
    first = (ULONG)(((ULONG64)addr + start) >> PAGE_SHIFT);
    last = (ULONG)(((ULONG64)addr + end - 1) >> PAGE_SHIFT);
    pages = last - first + 1;
    if ((ULONG64)last >= EG_APERTURE_PAGES) {
        return FALSE;
    }
    mdl = IoAllocateMdl((PVOID)(ULONG_PTR)0x10000000ull, pages << PAGE_SHIFT, FALSE, FALSE, NULL);
    if (mdl == NULL) {
        return FALSE;
    }
    pfn = MmGetMdlPfnArray(mdl);
    for (i = 0; i < pages; i++) {
        ULONG f = g_Aperture[first + i];
        if (f == 0) {
            IoFreeMdl(mdl);
            if (InterlockedIncrement(&a->CopyFails) <= 8) {
                EgLog("disp: copy skipped, page not mapped", first + i);
            }
            return FALSE;
        }
        pfn[i] = f;
    }
    mdl->MdlFlags |= MDL_PAGES_LOCKED;
    // D1b-5c: GDI surfaces are Cached allocations - map them the same way (no mismatched alias)
    va = (PUCHAR)MmMapLockedPagesSpecifyCache(mdl, KernelMode, cached ? MmCached : MmWriteCombined, NULL, FALSE,
                                              NormalPagePriority | MdlMappingNoExecute);
    if (va == NULL) {
        mdl->MdlFlags &= ~MDL_PAGES_LOCKED;
        IoFreeMdl(mdl);
        return FALSE;
    }
    // va maps page `first`; the source byte at aperture offset X is va[X - first * PAGE_SIZE].
    {
        ULONG64 base = (ULONG64)addr + start - ((ULONG64)first << PAGE_SHIFT);
        if (rot != D3DKMDT_VPPR_IDENTITY) {
            EgRotCopy(a, rot, va + base, pitch, dx, dy, w, h, FALSE);
        } else {
            for (i = 0; i < h && a->SystemDisplay == 0; i++) {
                RtlCopyMemory((PUCHAR)a->Fb + (SIZE_T)(dy + i) * EG_FB_PITCH + (SIZE_T)dx * 4u,
                              va + base + (SIZE_T)i * pitch, rowBytes);
            }
        }
    }
    MmUnmapLockedPages(va, mdl);
    // The pages were never probed/locked by us (dxgkrnl owns them): drop the flag we set so
    // IoFreeMdl does not see a locked MDL.
    mdl->MdlFlags &= ~MDL_PAGES_LOCKED;
    IoFreeMdl(mdl);
    return TRUE;
}

// Copy the current primary (aperture segment allocation) into the framebuffer.  The pages
// come from the aperture map kept by MAP_APERTURE_SEGMENT; they are mapped write-combined
// like dxgkrnl's own CPU mappings of these (non-Cached) allocations.
static BOOLEAN EgDisplayCopy(EG_ADAPTER *a, LONG *seqOut)
{
    UINT seg;
    LONGLONG addr;
    ULONG pitch, width, height, rows, rowBytes, pages, first, i;
    ULONG64 size, need;
    LONG seq;
    PMDL mdl;
    PPFN_NUMBER pfn;
    PUCHAR va;

    if (a->Fb == NULL || a->Visible == 0 || a->SystemDisplay != 0 ||
        !EgPrimarySnapshot(a, &seg, &addr, &pitch, &width, &height, &size, &seq)) {
        return FALSE;
    }
    *seqOut = seq;
    // D1b-4a: an elishumd primary - the frame already came through the escape; its own pages are
    // empty and must never overwrite the framebuffer.
    if (a->PrimaryNoCopy) {
        return TRUE;
    }
    if (seg != EG_APERTURE_ID || addr < 0 || (addr & (PAGE_SIZE - 1)) != 0 || g_Aperture == NULL) {
        if (InterlockedIncrement(&a->CopyFails) <= 8) {
            EgLog("disp: copy skipped, primary segment", seg);
            EgLog("disp:   primary address", (ULONG64)addr);
        }
        return FALSE;
    }
    if (pitch == 0) {
        pitch = EG_FB_PITCH;
    }
    const ULONG rot = EgRotFor(a, width);   // R1
    const ULONG ws = EgRotSwaps(rot) ? EG_FB_H : EG_FB_W;
    const ULONG hs = EgRotSwaps(rot) ? EG_FB_W : EG_FB_H;
    rowBytes = (width != 0 && width < ws) ? width * 4u : ws * 4u;
    if (rowBytes > pitch) {
        rowBytes = pitch & ~3u;
    }
    rows = (height != 0 && height < hs) ? height : hs;
    need = (ULONG64)pitch * (rows - 1) + rowBytes;
    if (size != 0 && need > size) {
        rows = (ULONG)(size / pitch);
        if (rows == 0) {
            return FALSE;
        }
        need = (ULONG64)pitch * (rows - 1) + rowBytes;
    }
    first = (ULONG)(addr >> PAGE_SHIFT);
    pages = (ULONG)((need + PAGE_SIZE - 1) >> PAGE_SHIFT);
    if ((ULONG64)first + pages > EG_APERTURE_PAGES) {
        return FALSE;
    }
    mdl = IoAllocateMdl((PVOID)(ULONG_PTR)0x10000000ull, pages << PAGE_SHIFT, FALSE, FALSE, NULL);
    if (mdl == NULL) {
        return FALSE;
    }
    pfn = MmGetMdlPfnArray(mdl);
    for (i = 0; i < pages; i++) {
        ULONG f = g_Aperture[first + i];
        if (f == 0) {
            IoFreeMdl(mdl);
            if (InterlockedIncrement(&a->CopyFails) <= 8) {
                EgLog("disp: copy skipped, primary page not mapped", first + i);
            }
            return FALSE;
        }
        pfn[i] = f;
    }
    mdl->MdlFlags |= MDL_PAGES_LOCKED;
    va = (PUCHAR)MmMapLockedPagesSpecifyCache(mdl, KernelMode, MmWriteCombined, NULL, FALSE,
                                              NormalPagePriority | MdlMappingNoExecute);
    if (va == NULL) {
        mdl->MdlFlags &= ~MDL_PAGES_LOCKED;
        IoFreeMdl(mdl);
        return FALSE;
    }
    EgFbFront0();                           // D1b-6b
    if (rot != D3DKMDT_VPPR_IDENTITY) {
        EgRotCopy(a, rot, va, pitch, 0, 0, rowBytes / 4u, rows, FALSE);
    } else {
        for (i = 0; i < rows && a->SystemDisplay == 0; i++) {
            RtlCopyMemory((PUCHAR)a->Fb + (SIZE_T)i * EG_FB_PITCH, va + (SIZE_T)i * pitch, rowBytes);
        }
    }
    MmUnmapLockedPages(va, mdl);
    // The pages were never probed/locked by us (dxgkrnl owns them): drop the flag we set so
    // IoFreeMdl does not see a locked MDL.
    mdl->MdlFlags &= ~MDL_PAGES_LOCKED;
    IoFreeMdl(mdl);
    if (InterlockedIncrement(&a->Copies) <= 4) {
        EgLog("disp: primary copied, aperture offset", (ULONG64)addr);
        EgLog("disp:   pitch", pitch);
        EgLog("disp:   rows", rows);
    }
    return TRUE;
}

// K1: wakes the display thread at the next software vsync (DISPATCH_LEVEL).
_Function_class_(EXT_CALLBACK)
static VOID EgDisplayTimerCallback(PEX_TIMER timer, PVOID context)
{
    UNREFERENCED_PARAMETER(timer);
    KeSetEvent(&((EG_ADAPTER *)context)->DisplayWake, 0, FALSE);
}

// Copies the primary after every flip (and every 0.5 s, for CPU writes into the primary) and
// raises VSync phase-locked to MDSS INTF_1 hardware VBlank (auto-detecting the real panel
// refresh rate, e.g. 60 Hz or 120 Hz, and falling back to software timer only if INTF_1 stalls).
static VOID EgDisplayThread(PVOID context)
{
    EG_ADAPTER *a = (EG_ADAPTER *)context;
    LARGE_INTEGER qpcFreq, qpcStart;
    ULONG64 lastCopy = 0, nextVsync = 0, lastLog = 0, lastVsyncTime = 0, prevFrameStart = 0;
    const ULONG64 nomFrame = 10000000ull / EG_FB_HZ;   // 100 ns units
    ULONG64 hwFrame = 0;                               // auto-measured from real INTF_1 edges
    BOOLEAN hwLocked, haveLastFrame = FALSE;
    ULONG lastVsyncFrame = 0, prevCalFrame = 0;
    ULONG hwLocks = 0, hwFallbacks = 0;

    qpcStart = KeQueryPerformanceCounter(&qpcFreq);
    if (qpcFreq.QuadPart <= 0) {
        qpcFreq.QuadPart = 19200000LL;
    }
    EgLog("disp: thread start", 1);
    KeSetPriorityThread(KeGetCurrentThread(), LOW_REALTIME_PRIORITY);
    a->DisplayTimer = ExAllocateTimer(EgDisplayTimerCallback, a, EX_TIMER_HIGH_RESOLUTION);
    hwLocked = EgIntf1Init();
    if (hwLocked && g_Intf1Vtotal >= 4000u) {
        hwFrame = 166667ull;                           // 60 Hz initial seed when VFP is long
    } else {
        hwFrame = nomFrame;
    }
    EgLog("disp: vsync Hz / high resolution timer", ((ULONG64)EG_FB_HZ << 32) | (a->DisplayTimer != NULL));
    EgLog("disp: hw vsync intf1 ready / vtotal", ((ULONG64)hwLocked << 32) | g_Intf1Vtotal);
    EgLogFlushNow();
    while (a->DisplayStop == 0) {
        LARGE_INTEGER wait;
        ULONG64 now;
        LONG seq = a->PrimarySeq;

        if (a->DisplayTimer != NULL) {
            LONGLONG due;
            if (hwLocked && a->SystemDisplay == 0) {
                ULONG curF, curLn, remLines;
                ULONG64 rem100ns;
                EgIntf1ReadPos(&curF, &curLn);
                if (haveLastFrame && curF != lastVsyncFrame) {
                    // Hardware VBlank edge already crossed (e.g. after a long copy): wake quickly
                    due = 1000;
                } else {
                    remLines = (curLn < g_Intf1Vtotal) ? (g_Intf1Vtotal - curLn) : 1u;
                    rem100ns = (hwFrame * (ULONG64)remLines) / (ULONG64)g_Intf1Vtotal;
                    // +100 us margin so timer wakes cleanly right after FRAME_COUNT increments
                    due = (LONGLONG)(rem100ns + 1000ull);
                }
                if (due < 1000) {
                    due = 1000;
                } else if (due > (LONGLONG)(hwFrame + 20000ull)) {
                    due = (LONGLONG)(hwFrame + 20000ull);
                }
            } else {
                ULONG64 t0 = EgQpcTo100ns(
                    (ULONG64)(KeQueryPerformanceCounter(NULL).QuadPart - qpcStart.QuadPart),
                    (ULONG64)qpcFreq.QuadPart);
                due = (nextVsync > t0) ? (LONGLONG)(nextVsync - t0) : 1000;
                if (due < 1000) {
                    due = 1000;                            // >= 0.1 ms
                }
            }
            ExSetTimer(a->DisplayTimer, -due, 0, NULL);
            wait.QuadPart = -(LONGLONG)(hwFrame * 2u);
        } else {
            wait.QuadPart = -(LONGLONG)(nomFrame / 4u);    // old ~2-4 ms ticks
        }
        KeWaitForSingleObject(&a->DisplayWake, Executive, KernelMode, FALSE, &wait);
        if (a->DisplayStop != 0) {
            break;
        }
        now = EgQpcTo100ns(
            (ULONG64)(KeQueryPerformanceCounter(NULL).QuadPart - qpcStart.QuadPart),
            (ULONG64)qpcFreq.QuadPart);
        if (seq != a->CopiedSeq || now - lastCopy >= 5000000ull) {
            LONG copied = seq;
            lastCopy = now;
            if (EgDisplayCopy(a, &copied)) {
                a->CopiedSeq = copied;
            } else {
                a->CopiedSeq = seq;
            }
        }
        if (hwLocked && a->SystemDisplay == 0) {
            ULONG curF, curLn;
            EgIntf1ReadPos(&curF, &curLn);
            if (!haveLastFrame || curF != lastVsyncFrame) {
                if (curLn < g_Intf1Vtotal) {
                    ULONG64 frameStart = now - (hwFrame * (ULONG64)curLn) / (ULONG64)g_Intf1Vtotal;
                    if (haveLastFrame && curF == prevCalFrame + 1u &&
                        prevFrameStart != 0 && frameStart > prevFrameStart) {
                        ULONG64 meas = frameStart - prevFrameStart;
                        // Accept any realistic panel frame period (50 Hz..144 Hz: 6.9 ms..20 ms)
                        if (meas >= 69000ull && meas <= 200000ull) {
                            hwFrame = (hwFrame * 3ull + meas) / 4ull;
                        }
                    }
                    prevFrameStart = frameStart;
                }
                prevCalFrame = curF;
                lastVsyncFrame = curF;
                haveLastFrame = TRUE;
                lastVsyncTime = now;
                nextVsync = now + hwFrame;
                hwLocks++;
                if (a->VsyncOn != 0 && a->Committed != 0 && a->SystemDisplay == 0) {
                    EgVsync(a, a->PrimaryAddress);
                }
            } else if (now >= lastVsyncTime + hwFrame + (hwFrame / 2ull)) {
                // Safety fallback if INTF_1 counter pauses (e.g., screen off / blanked)
                lastVsyncTime = now;
                nextVsync = now + hwFrame;
                hwFallbacks++;
                if (a->VsyncOn != 0 && a->Committed != 0 && a->SystemDisplay == 0) {
                    EgVsync(a, a->PrimaryAddress);
                }
            }
        } else if (now >= nextVsync) {
            nextVsync = (now - nextVsync > nomFrame * 4u) ? now + nomFrame : nextVsync + nomFrame;
            if (a->VsyncOn != 0 && a->Committed != 0 && a->SystemDisplay == 0) {
                EgVsync(a, a->PrimaryAddress);
            }
        }
        if (now - lastLog >= 100000000ull) {           // every 10 s
            lastLog = now;
            EgLog("disp: copies", (ULONG)a->Copies);
            EgLog("disp:   copy fails", (ULONG)a->CopyFails);
            EgLog("disp:   vsyncs", (ULONG)a->Vsyncs);
            EgLog("disp:   hwvsync locks / period100ns", ((ULONG64)hwLocks << 32) | (ULONG)hwFrame);
            if (hwFallbacks != 0) {
                EgLog("disp:   hwvsync fallbacks", hwFallbacks);
            }
            EgLog("disp:   flips (primary seq / 2)", (ULONG)a->PrimarySeq / 2u);
            EgLog("disp:   flips (calls) / umd primary shown", ((ULONG64)(ULONG)a->Flips << 32) | (ULONG)a->PrimaryNoCopy);
            // D1c diagnostics: live DPU source addresses, flip counters and the content of both
            // scanout buffers (FB0 = EG_FB_PA, FB1 = EG_FB1_PA), sampled without touching anything.
            if (g_FlipState == 1 && g_DpuVig0 != NULL && g_DpuVig1 != NULL) {
                ULONG a0 = DPU_RD(g_DpuVig0, EG_SSPP_SRC0_ADDR);
                ULONG a1 = DPU_RD(g_DpuVig1, EG_SSPP_SRC0_ADDR);
                ULONG nz0 = 0, h0 = 0, nz1 = 0, h1 = 0;
                EgLog("disp:   diag vig0 / vig1 src0", ((ULONG64)a0 << 32) | a1);
                EgLog("disp:   diag front / flips / eflp",
                      ((ULONG64)(ULONG)g_FbFront << 52) | ((ULONG64)(ULONG)g_Flips << 20) |
                      ((ULONG)g_EflpFlips & 0xFFFFFu));
                EgLog("disp:   diag timeouts / pending / triple",
                      ((ULONG64)(ULONG)g_FlipTimeouts << 32) | ((ULONG64)(EgFlipPending() ? 1u : 0u) << 16) |
                      (ULONG)(g_FbTriple ? 1u : 0u));
                EgFbDiagSample(a->Fb, &nz0, &h0);
                EgFbDiagSample(g_DiagFb1, &nz1, &h1);
                EgLog("disp:   diag fb0 nz / hash", ((ULONG64)nz0 << 32) | h0);
                EgLog("disp:   diag fb1 nz / hash", ((ULONG64)nz1 << 32) | h1);
                if (a->Fb != NULL && g_DiagFb1 != NULL) {
                    ULONG v0 = *(const volatile ULONG *)(a->Fb + (SIZE_T)1280u * EG_FB_PITCH + 400u);
                    ULONG v1 = *(const volatile ULONG *)(g_DiagFb1 + (SIZE_T)1280u * EG_FB_PITCH + 400u);
                    EgLog("disp:   diag pixel fb0 / fb1", ((ULONG64)v0 << 32) | v1);
                }
            }
        }
    }
    if (a->DisplayTimer != NULL) {
        ExDeleteTimer(a->DisplayTimer, TRUE, TRUE, NULL);
        a->DisplayTimer = NULL;
    }
    EgLog("disp: thread exit", 1);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static VOID EgDisplayStart(EG_ADAPTER *a)
{
    PHYSICAL_ADDRESS pa;
    OBJECT_ATTRIBUTES oa;
    HANDLE h;

    a->Display = FALSE;
    if (g_DisplayEnable != 1) {
        return;
    }
    if (a->Fb == NULL) {
        pa.QuadPart = (LONGLONG)EG_FB_PA;
        a->Fb = (volatile UCHAR *)MmMapIoSpaceEx(pa, EG_FB_SIZE, PAGE_READWRITE | PAGE_WRITECOMBINE);
    }
    EgLog("disp: framebuffer mapped", (ULONG_PTR)a->Fb);
    if (a->Fb == NULL) {
        return;                             // stay render only
    }
    if (g_DiagFb1 == NULL) {                // D1c diagnostics: second buffer for sampling
        pa.QuadPart = (LONGLONG)EG_FB1_PA;
        g_DiagFb1 = (volatile UCHAR *)MmMapIoSpaceEx(pa, EG_FB_SIZE, PAGE_READWRITE | PAGE_WRITECOMBINE);
        EgLog("disp: second framebuffer mapped (diag)", (ULONG_PTR)g_DiagFb1);
    }
    KeInitializeEvent(&a->DisplayWake, SynchronizationEvent, FALSE);
    a->Visible = 1;
    a->DisplayStop = 0;
    if (a->DisplayThread == NULL) {
        InitializeObjectAttributes(&oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
        if (NT_SUCCESS(PsCreateSystemThread(&h, THREAD_ALL_ACCESS, &oa, NULL, NULL,
                                            EgDisplayThread, a))) {
            ObReferenceObjectByHandle(h, SYNCHRONIZE, *PsThreadType, KernelMode,
                                      &a->DisplayThread, NULL);
            ZwClose(h);
        }
    }
    a->Display = TRUE;
}

static VOID EgDisplayStop(EG_ADAPTER *a)
{
    InterlockedExchange(&a->DisplayStop, 1);
    if (a->DisplayThread != NULL) {
        KeSetEvent(&a->DisplayWake, 0, FALSE);
        KeWaitForSingleObject(a->DisplayThread, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(a->DisplayThread);
        a->DisplayThread = NULL;
        EgLog("disp: thread joined", 1);
    }
}

static VOID EgFillSignal(D3DKMDT_VIDEO_SIGNAL_INFO *s)
{
    s->VideoStandard = D3DKMDT_VSS_OTHER;
    s->TotalSize.cx = EG_FB_W;
    s->TotalSize.cy = EG_FB_H;
    s->ActiveSize = s->TotalSize;
    s->VSyncFreq.Numerator = EG_FB_HZ;
    s->VSyncFreq.Denominator = 1;
    s->HSyncFreq.Numerator = EG_FB_HZ * EG_FB_H;
    s->HSyncFreq.Denominator = 1;
    s->PixelRate = (SIZE_T)EG_FB_W * EG_FB_H * EG_FB_HZ;
    s->ScanLineOrdering = D3DDDI_VSSLO_PROGRESSIVE;
}

// R1: *landscape (optional) = the pinned source mode is wider than tall.
static BOOLEAN EgSourcePinnedEx(const DXGK_VIDPN_INTERFACE *vi, D3DKMDT_HVIDPN vidpn,
                                D3DDDI_VIDEO_PRESENT_SOURCE_ID src, BOOLEAN *landscape)
{
    D3DKMDT_HVIDPNSOURCEMODESET hs;
    const DXGK_VIDPNSOURCEMODESET_INTERFACE *si;
    const D3DKMDT_VIDPN_SOURCE_MODE *pin = NULL;

    if (landscape != NULL) {
        *landscape = FALSE;
    }
    if (!NT_SUCCESS(vi->pfnAcquireSourceModeSet(vidpn, src, &hs, &si))) {
        return FALSE;
    }
    (VOID)si->pfnAcquirePinnedModeInfo(hs, &pin);
    if (pin != NULL) {
        if (landscape != NULL && pin->Type == D3DKMDT_RMT_GRAPHICS) {
            *landscape = pin->Format.Graphics.PrimSurfSize.cx > pin->Format.Graphics.PrimSurfSize.cy;
        }
        si->pfnReleaseModeInfo(hs, pin);
    }
    vi->pfnReleaseSourceModeSet(vidpn, hs);
    return pin != NULL;
}

static BOOLEAN EgTargetPinned(const DXGK_VIDPN_INTERFACE *vi, D3DKMDT_HVIDPN vidpn,
                              D3DDDI_VIDEO_PRESENT_TARGET_ID tgt)
{
    D3DKMDT_HVIDPNTARGETMODESET ht;
    const DXGK_VIDPNTARGETMODESET_INTERFACE *ti;
    const D3DKMDT_VIDPN_TARGET_MODE *pin = NULL;

    if (!NT_SUCCESS(vi->pfnAcquireTargetModeSet(vidpn, tgt, &ht, &ti))) {
        return FALSE;
    }
    (VOID)ti->pfnAcquirePinnedModeInfo(ht, &pin);
    if (pin != NULL) {
        ti->pfnReleaseModeInfo(ht, pin);
    }
    vi->pfnReleaseTargetModeSet(vidpn, ht);
    return pin != NULL;
}

// R1: landscape = the desktop of a 90 / 270 degree path (EG_FB_H x EG_FB_W, rotated by EgRotCopy).
// R4: `modes` bit 0 = portrait, bit 1 = landscape (R3 offered only one, and Settings failed with
// "cannot save" choosing landscape: the 2560x1600 source mode was never in a set it could pick from).
static NTSTATUS EgAssignSourceMode(const DXGK_VIDPN_INTERFACE *vi, D3DKMDT_HVIDPN vidpn,
                                   D3DDDI_VIDEO_PRESENT_SOURCE_ID src, ULONG modes)
{
    D3DKMDT_HVIDPNSOURCEMODESET hs;
    const DXGK_VIDPNSOURCEMODESET_INTERFACE *si;
    D3DKMDT_VIDPN_SOURCE_MODE *m;
    NTSTATUS st;
    ULONG k;

    st = vi->pfnCreateNewSourceModeSet(vidpn, src, &hs, &si);
    if (!NT_SUCCESS(st)) {
        return st;
    }
    for (k = 0; k < 2; k++) {
        BOOLEAN landscape = (k == 1);
        if ((modes & (1u << k)) == 0) {
            continue;
        }
        st = si->pfnCreateNewModeInfo(hs, &m);
        if (!NT_SUCCESS(st)) {
            vi->pfnReleaseSourceModeSet(vidpn, hs);
            return st;
        }
        m->Type = D3DKMDT_RMT_GRAPHICS;
        m->Format.Graphics.PrimSurfSize.cx = landscape ? EG_FB_H : EG_FB_W;
        m->Format.Graphics.PrimSurfSize.cy = landscape ? EG_FB_W : EG_FB_H;
        m->Format.Graphics.VisibleRegionSize = m->Format.Graphics.PrimSurfSize;
        m->Format.Graphics.Stride = landscape ? EG_FB_H * 4u : EG_FB_PITCH;
        m->Format.Graphics.PixelFormat = D3DDDIFMT_A8R8G8B8;
        m->Format.Graphics.ColorBasis = D3DKMDT_CB_SRGB;
        m->Format.Graphics.PixelValueAccessMode = D3DKMDT_PVAM_DIRECT;
        st = si->pfnAddMode(hs, m);
        if (!NT_SUCCESS(st)) {
            si->pfnReleaseModeInfo(hs, m);
            vi->pfnReleaseSourceModeSet(vidpn, hs);
            return st;
        }
    }
    st = vi->pfnAssignSourceModeSet(vidpn, src, hs);
    if (!NT_SUCCESS(st)) {
        vi->pfnReleaseSourceModeSet(vidpn, hs);
    }
    return st;
}

static NTSTATUS EgAssignTargetMode(const DXGK_VIDPN_INTERFACE *vi, D3DKMDT_HVIDPN vidpn,
                                   D3DDDI_VIDEO_PRESENT_TARGET_ID tgt)
{
    D3DKMDT_HVIDPNTARGETMODESET ht;
    const DXGK_VIDPNTARGETMODESET_INTERFACE *ti;
    D3DKMDT_VIDPN_TARGET_MODE *m;
    NTSTATUS st;

    st = vi->pfnCreateNewTargetModeSet(vidpn, tgt, &ht, &ti);
    if (!NT_SUCCESS(st)) {
        return st;
    }
    st = ti->pfnCreateNewModeInfo(ht, &m);
    if (!NT_SUCCESS(st)) {
        vi->pfnReleaseTargetModeSet(vidpn, ht);
        return st;
    }
    EgFillSignal(&m->VideoSignalInfo);
    m->Preference = D3DKMDT_MP_PREFERRED;
    st = ti->pfnAddMode(ht, m);
    if (!NT_SUCCESS(st)) {
        ti->pfnReleaseModeInfo(ht, m);
        vi->pfnReleaseTargetModeSet(vidpn, ht);
        return st;
    }
    st = vi->pfnAssignTargetModeSet(vidpn, tgt, ht);
    if (!NT_SUCCESS(st)) {
        vi->pfnReleaseTargetModeSet(vidpn, ht);
    }
    return st;
}

static NTSTATUS APIENTRY EgIsSupportedVidPn(HANDLE hAdapter, DXGKARG_ISSUPPORTEDVIDPN *p)
{
    EG_TRACE("ddi IsSupportedVidPn");
    EG_ADAPTER *a = (EG_ADAPTER *)hAdapter;
    const DXGK_VIDPN_INTERFACE *vi;
    D3DKMDT_HVIDPNTOPOLOGY ht;
    const DXGK_VIDPNTOPOLOGY_INTERFACE *ti;
    const D3DKMDT_VIDPN_PRESENT_PATH *path = NULL, *next = NULL;
    NTSTATUS st;

    p->IsVidPnSupported = TRUE;
    if (p->hDesiredVidPn == 0) {
        return STATUS_SUCCESS;
    }
    st = a->Dxgk.DxgkCbQueryVidPnInterface(p->hDesiredVidPn, DXGK_VIDPN_INTERFACE_VERSION_V1, &vi);
    if (!NT_SUCCESS(st) || !NT_SUCCESS(vi->pfnGetTopology(p->hDesiredVidPn, &ht, &ti))) {
        EgLog("disp: is supported vidpn: no topology", (ULONG)st);
        return st;
    }
    st = ti->pfnAcquireFirstPathInfo(ht, &path);
    while (st == STATUS_SUCCESS && path != NULL) {
        if (path->VidPnSourceId != 0 || path->VidPnTargetId != 0) {
            p->IsVidPnSupported = FALSE;
        } else {
            // R1: a pinned source mode must fit a pinned rotation (landscape <=> 90 / 270)
            D3DKMDT_VIDPN_PRESENT_PATH_ROTATION rot = path->ContentTransformation.Rotation;
            BOOLEAN land = FALSE;
            if ((rot == D3DKMDT_VPPR_IDENTITY || rot == D3DKMDT_VPPR_ROTATE90 ||
                 rot == D3DKMDT_VPPR_ROTATE180 || rot == D3DKMDT_VPPR_ROTATE270) &&
                EgSourcePinnedEx(vi, p->hDesiredVidPn, 0, &land) && land) {
                // R8: the source mode keeps the panel shape (1600x2560) whatever the rotation - Windows
                // asked for 270 with a portrait source (R7 log: verdict 0 there = "cannot save"), and the
                // saved R5 config was Rotation 4 + PrimSurfSize 1600x2560.  Only a landscape source is wrong.
                p->IsVidPnSupported = FALSE;
            }
            // R7: rotations allowed again (R6 rejected them); dwm pre-rotates (elishumd refuses NONPREROTATED)

            {
                static volatile LONG rlogged;   // R4: every rotation decision (the 8-line log below runs out at boot)
                if (rot != D3DKMDT_VPPR_IDENTITY && InterlockedIncrement(&rlogged) <= 400) {
                    EgLog("disp: is supported: rotation / landscape source / verdict",
                          ((ULONG64)rot << 32) | ((ULONG64)land << 16) | p->IsVidPnSupported);
                }
            }
        }
        st = ti->pfnAcquireNextPathInfo(ht, path, &next);
        ti->pfnReleasePathInfo(ht, path);
        path = (st == STATUS_SUCCESS) ? next : NULL;
    }
    {
        static volatile LONG logged;
        if (InterlockedIncrement(&logged) <= 8) {
            EgLog("disp: is supported vidpn", p->IsVidPnSupported);
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY EgRecommendFunctionalVidPn(HANDLE hAdapter, const DXGKARG_RECOMMENDFUNCTIONALVIDPN *p)
{
    EG_TRACE("ddi RecommendFunctionalVidPn");
    EG_ADAPTER *a = (EG_ADAPTER *)hAdapter;
    const DXGK_VIDPN_INTERFACE *vi = NULL;
    D3DKMDT_HVIDPNTOPOLOGY ht = 0;
    const DXGK_VIDPNTOPOLOGY_INTERFACE *ti = NULL;
    D3DKMDT_VIDPN_PRESENT_PATH *path = NULL;
    D3DKMDT_HVIDPNSOURCEMODESET hs = 0;
    const DXGK_VIDPNSOURCEMODESET_INTERFACE *si = NULL;
    D3DKMDT_VIDPN_SOURCE_MODE *sm = NULL;
    D3DKMDT_VIDEO_PRESENT_SOURCE_MODE_ID sid;
    D3DKMDT_HVIDPNTARGETMODESET htm = 0;
    const DXGK_VIDPNTARGETMODESET_INTERFACE *tmi = NULL;
    D3DKMDT_VIDPN_TARGET_MODE *tm = NULL;
    D3DKMDT_VIDEO_PRESENT_TARGET_MODE_ID tid;
    NTSTATUS st;

    if (a == NULL || !a->Display || p == NULL || p->hRecommendedFunctionalVidPn == 0) {
        return STATUS_GRAPHICS_NO_RECOMMENDED_FUNCTIONAL_VIDPN;
    }
    st = a->Dxgk.DxgkCbQueryVidPnInterface(p->hRecommendedFunctionalVidPn, DXGK_VIDPN_INTERFACE_VERSION_V1, &vi);
    if (!NT_SUCCESS(st)) {
        return st;
    }
    st = vi->pfnGetTopology(p->hRecommendedFunctionalVidPn, &ht, &ti);
    if (!NT_SUCCESS(st)) {
        return st;
    }
    st = ti->pfnCreateNewPathInfo(ht, &path);
    if (!NT_SUCCESS(st)) {
        return st;
    }
    path->VidPnSourceId = 0;
    path->VidPnTargetId = 0;
    path->ImportanceOrdinal = D3DKMDT_VPPI_PRIMARY;
    path->ContentTransformation.Scaling = D3DKMDT_VPPS_IDENTITY;
    RtlZeroMemory(&path->ContentTransformation.ScalingSupport,
                  sizeof(path->ContentTransformation.ScalingSupport));
    path->ContentTransformation.ScalingSupport.Identity = 1;
    // Default landscape Windows mode (ROTATE270); the Elish panel itself is native portrait
    path->ContentTransformation.Rotation = D3DKMDT_VPPR_ROTATE270;
    RtlZeroMemory(&path->ContentTransformation.RotationSupport,
                  sizeof(path->ContentTransformation.RotationSupport));
    path->ContentTransformation.RotationSupport.Identity = 1;
    path->ContentTransformation.RotationSupport.Rotate90 = 1;
    path->ContentTransformation.RotationSupport.Rotate180 = 1;
    path->ContentTransformation.RotationSupport.Rotate270 = 1;
    path->ContentTransformation.RotationSupport.Offset0 = 1;
    path->VisibleFromActiveTLOffset.cx = 0;
    path->VisibleFromActiveTLOffset.cy = 0;
    path->VisibleFromActiveBROffset.cx = 0;
    path->VisibleFromActiveBROffset.cy = 0;
    path->VidPnTargetColorBasis = D3DKMDT_CB_SRGB;
    path->VidPnTargetColorCoeffDynamicRanges.FirstChannel = 8;
    path->VidPnTargetColorCoeffDynamicRanges.SecondChannel = 8;
    path->VidPnTargetColorCoeffDynamicRanges.ThirdChannel = 8;
    path->VidPnTargetColorCoeffDynamicRanges.FourthChannel = 8;
    path->Content = D3DKMDT_VPPC_GRAPHICS;
    path->CopyProtection.CopyProtectionType = D3DKMDT_VPPMT_NOPROTECTION;
    path->GammaRamp.Type = D3DDDI_GAMMARAMP_DEFAULT;
    st = ti->pfnAddPath(ht, path);
    if (!NT_SUCCESS(st)) {
        ti->pfnReleasePathInfo(ht, path);
        EgLog("disp: recommend vidpn: AddPath failed", (ULONG)st);
        return STATUS_GRAPHICS_NO_RECOMMENDED_FUNCTIONAL_VIDPN;
    }

    // Source mode: panel shape 1600x2560 (R8: DWM pre-rotates for ROTATE270)
    st = vi->pfnCreateNewSourceModeSet(p->hRecommendedFunctionalVidPn, 0, &hs, &si);
    if (!NT_SUCCESS(st)) {
        return STATUS_GRAPHICS_NO_RECOMMENDED_FUNCTIONAL_VIDPN;
    }
    st = si->pfnCreateNewModeInfo(hs, &sm);
    if (!NT_SUCCESS(st)) {
        vi->pfnReleaseSourceModeSet(p->hRecommendedFunctionalVidPn, hs);
        return STATUS_GRAPHICS_NO_RECOMMENDED_FUNCTIONAL_VIDPN;
    }
    sm->Type = D3DKMDT_RMT_GRAPHICS;
    sm->Format.Graphics.PrimSurfSize.cx = EG_FB_W;
    sm->Format.Graphics.PrimSurfSize.cy = EG_FB_H;
    sm->Format.Graphics.VisibleRegionSize = sm->Format.Graphics.PrimSurfSize;
    sm->Format.Graphics.Stride = EG_FB_PITCH;
    sm->Format.Graphics.PixelFormat = D3DDDIFMT_A8R8G8B8;
    sm->Format.Graphics.ColorBasis = D3DKMDT_CB_SRGB;
    sm->Format.Graphics.PixelValueAccessMode = D3DKMDT_PVAM_DIRECT;
    sid = sm->Id;
    st = si->pfnAddMode(hs, sm);
    if (!NT_SUCCESS(st)) {
        si->pfnReleaseModeInfo(hs, sm);
        vi->pfnReleaseSourceModeSet(p->hRecommendedFunctionalVidPn, hs);
        return STATUS_GRAPHICS_NO_RECOMMENDED_FUNCTIONAL_VIDPN;
    }
    st = si->pfnPinMode(hs, sid);
    if (!NT_SUCCESS(st)) {
        vi->pfnReleaseSourceModeSet(p->hRecommendedFunctionalVidPn, hs);
        return STATUS_GRAPHICS_NO_RECOMMENDED_FUNCTIONAL_VIDPN;
    }
    st = vi->pfnAssignSourceModeSet(p->hRecommendedFunctionalVidPn, 0, hs);
    if (!NT_SUCCESS(st)) {
        vi->pfnReleaseSourceModeSet(p->hRecommendedFunctionalVidPn, hs);
        return STATUS_GRAPHICS_NO_RECOMMENDED_FUNCTIONAL_VIDPN;
    }

    // Target mode: 1600x2560 @ 120 Hz
    st = vi->pfnCreateNewTargetModeSet(p->hRecommendedFunctionalVidPn, 0, &htm, &tmi);
    if (!NT_SUCCESS(st)) {
        return STATUS_GRAPHICS_NO_RECOMMENDED_FUNCTIONAL_VIDPN;
    }
    st = tmi->pfnCreateNewModeInfo(htm, &tm);
    if (!NT_SUCCESS(st)) {
        vi->pfnReleaseTargetModeSet(p->hRecommendedFunctionalVidPn, htm);
        return STATUS_GRAPHICS_NO_RECOMMENDED_FUNCTIONAL_VIDPN;
    }
    EgFillSignal(&tm->VideoSignalInfo);
    tm->Preference = D3DKMDT_MP_PREFERRED;
    tid = tm->Id;
    st = tmi->pfnAddMode(htm, tm);
    if (!NT_SUCCESS(st)) {
        tmi->pfnReleaseModeInfo(htm, tm);
        vi->pfnReleaseTargetModeSet(p->hRecommendedFunctionalVidPn, htm);
        return STATUS_GRAPHICS_NO_RECOMMENDED_FUNCTIONAL_VIDPN;
    }
    st = tmi->pfnPinMode(htm, tid);
    if (!NT_SUCCESS(st)) {
        vi->pfnReleaseTargetModeSet(p->hRecommendedFunctionalVidPn, htm);
        return STATUS_GRAPHICS_NO_RECOMMENDED_FUNCTIONAL_VIDPN;
    }
    st = vi->pfnAssignTargetModeSet(p->hRecommendedFunctionalVidPn, 0, htm);
    if (!NT_SUCCESS(st)) {
        vi->pfnReleaseTargetModeSet(p->hRecommendedFunctionalVidPn, htm);
        return STATUS_GRAPHICS_NO_RECOMMENDED_FUNCTIONAL_VIDPN;
    }
    EgLog("disp: recommend functional vidpn -> landscape ROTATE270", 4);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY EgEnumVidPnCofuncModality(HANDLE hAdapter, const DXGKARG_ENUMVIDPNCOFUNCMODALITY *p)
{
    EG_TRACE("ddi EnumVidPnCofuncModality");
    EG_ADAPTER *a = (EG_ADAPTER *)hAdapter;
    const DXGK_VIDPN_INTERFACE *vi;
    D3DKMDT_HVIDPNTOPOLOGY ht;
    const DXGK_VIDPNTOPOLOGY_INTERFACE *ti;
    const D3DKMDT_VIDPN_PRESENT_PATH *path = NULL, *next = NULL;
    D3DKMDT_HVIDPN vidpn = p->hConstrainingVidPn;
    NTSTATUS st;

    st = a->Dxgk.DxgkCbQueryVidPnInterface(vidpn, DXGK_VIDPN_INTERFACE_VERSION_V1, &vi);
    if (!NT_SUCCESS(st)) {
        EgLog("disp: cofunc: no vidpn interface", (ULONG)st);
        return st;
    }
    st = vi->pfnGetTopology(vidpn, &ht, &ti);
    if (!NT_SUCCESS(st)) {
        EgLog("disp: cofunc: no topology", (ULONG)st);
        return st;
    }
    st = ti->pfnAcquireFirstPathInfo(ht, &path);
    while (st == STATUS_SUCCESS && path != NULL) {
        D3DDDI_VIDEO_PRESENT_SOURCE_ID src = path->VidPnSourceId;
        D3DDDI_VIDEO_PRESENT_TARGET_ID tgt = path->VidPnTargetId;
        BOOLEAN srcPivot = p->EnumPivotType == D3DKMDT_EPT_VIDPNSOURCE && p->EnumPivot.VidPnSourceId == src;
        BOOLEAN tgtPivot = p->EnumPivotType == D3DKMDT_EPT_VIDPNTARGET && p->EnumPivot.VidPnTargetId == tgt;
        BOOLEAN pathPivot = (p->EnumPivotType == D3DKMDT_EPT_SCALING ||
                             p->EnumPivotType == D3DKMDT_EPT_ROTATION) &&
                            p->EnumPivot.VidPnSourceId == src && p->EnumPivot.VidPnTargetId == tgt;
        NTSTATUS s2;
        // R1: a 90 / 270 path has a landscape source, identity / 180 a portrait one
        D3DKMDT_VIDPN_PRESENT_PATH_ROTATION rot = path->ContentTransformation.Rotation;
        BOOLEAN rotPinned = rot == D3DKMDT_VPPR_IDENTITY || rot == D3DKMDT_VPPR_ROTATE90 ||
                            rot == D3DKMDT_VPPR_ROTATE180 || rot == D3DKMDT_VPPR_ROTATE270;
        BOOLEAN srcLandscape = FALSE;
        BOOLEAN srcPinned = EgSourcePinnedEx(vi, vidpn, src, &srcLandscape);
        {
            static volatile LONG rlogged;       // R4
            if ((rot != D3DKMDT_VPPR_IDENTITY || p->EnumPivotType == D3DKMDT_EPT_ROTATION) &&
                InterlockedIncrement(&rlogged) <= 400) {
                EgLog("disp: cofunc: pivot / rotation / source pinned / landscape",
                      ((ULONG64)p->EnumPivotType << 48) | ((ULONG64)(rot & 0xFFFF) << 32) |
                      ((ULONG64)srcPinned << 16) | srcLandscape);
            }
        }

        if (!srcPivot && !srcPinned) {
            // R4: both sizes whatever the rotation (IsSupportedVidPn rejects a mismatched pinned pair).
            UNREFERENCED_PARAMETER(rotPinned);
            s2 = EgAssignSourceMode(vi, vidpn, src, 1u);   // R8: portrait only (panel shape)
            if (!NT_SUCCESS(s2)) {
                EgLog("disp: cofunc: source mode set failed", (ULONG)s2);
            }
        }
        if (!tgtPivot && !EgTargetPinned(vi, vidpn, tgt)) {
            s2 = EgAssignTargetMode(vi, vidpn, tgt);
            if (!NT_SUCCESS(s2)) {
                EgLog("disp: cofunc: target mode set failed", (ULONG)s2);
            }
        }
        if (!pathPivot) {
            D3DKMDT_VIDPN_PRESENT_PATH upd = *path;
            BOOLEAN change = FALSE;
            if (path->ContentTransformation.Scaling == D3DKMDT_VPPS_UNPINNED) {
                RtlZeroMemory(&upd.ContentTransformation.ScalingSupport,
                              sizeof(upd.ContentTransformation.ScalingSupport));
                upd.ContentTransformation.ScalingSupport.Identity = 1;
                change = TRUE;
            }
            if (path->ContentTransformation.Rotation == D3DKMDT_VPPR_UNPINNED) {
                RtlZeroMemory(&upd.ContentTransformation.RotationSupport,
                              sizeof(upd.ContentTransformation.RotationSupport));
                // R3: always all four.  R1/R2 offered only 0/180 with the portrait source pinned, and
                // Settings derives its orientation list from exactly that (user saw only "portrait
                // flipped").  Windows swaps the source mode itself for 90/270; IsSupportedVidPn still
                // rejects a pinned portrait source with a pinned 90/270 rotation.
                UNREFERENCED_PARAMETER(srcLandscape);
                upd.ContentTransformation.RotationSupport.Identity = 1;
                // R7: all four again; frames arrive pre-rotated by dwm, DispRotation stays identity
                upd.ContentTransformation.RotationSupport.Rotate180 = 1;
                upd.ContentTransformation.RotationSupport.Rotate90 = 1;
                upd.ContentTransformation.RotationSupport.Rotate270 = 1;
                upd.ContentTransformation.RotationSupport.Offset0 = 1;
                change = TRUE;
            }
            if (change) {
                s2 = ti->pfnUpdatePathSupportInfo(ht, &upd);
                if (!NT_SUCCESS(s2)) {
                    EgLog("disp: cofunc: path support update failed", (ULONG)s2);
                }
            }
        }
        st = ti->pfnAcquireNextPathInfo(ht, path, &next);
        ti->pfnReleasePathInfo(ht, path);
        path = (st == STATUS_SUCCESS) ? next : NULL;
    }
    {
        static volatile LONG logged;
        if (InterlockedIncrement(&logged) <= 8) {
            EgLog("disp: cofunc done, pivot type", p->EnumPivotType);
            EgLog("disp:   last path status", (ULONG)st);
        }
    }
    if (st == STATUS_GRAPHICS_NO_MORE_ELEMENTS_IN_DATASET || st == STATUS_GRAPHICS_DATASET_IS_EMPTY) {
        st = STATUS_SUCCESS;
    }
    return st;
}

static NTSTATUS APIENTRY EgSetVidPnSourceAddress(HANDLE hAdapter, const DXGKARG_SETVIDPNSOURCEADDRESS *p)
{
    EG_ADAPTER *a = (EG_ADAPTER *)hAdapter;
    const EG_ALLOCATION *al = (const EG_ALLOCATION *)p->hAllocation;
    LONG n;

    if (p->VidPnSourceId != 0) {
        return STATUS_INVALID_PARAMETER;
    }
    // Any IRQL: no locks, no waits.  Seqlock write (odd while writing).
    InterlockedIncrement(&a->PrimarySeq);
    a->PrimarySegment = p->PrimarySegment;
    a->PrimaryAddress = p->PrimaryAddress.QuadPart;
    a->PrimaryPitch = (al != NULL) ? al->Pitch : 0;
    a->PrimaryWidth = (al != NULL) ? al->Width : 0;
    a->PrimaryHeight = (al != NULL) ? al->Height : 0;
    a->PrimarySize = (al != NULL) ? al->Size : 0;
    a->PrimaryNoCopy = (EgAsAlloc(p->hAllocation) != NULL && al->NoCopy) ? 1 : 0;   // D1b-4a
    InterlockedIncrement(&a->PrimarySeq);
    InterlockedIncrement(&a->Flips);
    if (KeGetCurrentIrql() <= DISPATCH_LEVEL && a->Display) {
        KeSetEvent(&a->DisplayWake, 0, FALSE);
    }
    n = a->PrimarySeq / 2;
    if (n <= 12) {
        EgLog("disp: set source address, segment", p->PrimarySegment);
        EgLog("disp:   address", (ULONG64)p->PrimaryAddress.QuadPart);
        EgLog("disp:   allocation std type", (al != NULL) ? al->StdType : 0xFFFFFFFFu);
        EgLog("disp:   flags", p->Flags.Value);
        // D1b-2a: which allocation (size/pitch) is shown while segment/address are 0
        EgLog("disp:   allocation", (ULONG_PTR)al);
        EgLog("disp:   allocation size", (al != NULL) ? al->Size : 0);
        EgLog("disp:   allocation pitch", (al != NULL) ? al->Pitch : 0);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY EgSetVidPnSourceVisibility(HANDLE hAdapter, const DXGKARG_SETVIDPNSOURCEVISIBILITY *p)
{
    EG_TRACE("ddi SetVidPnSourceVisibility");
    EG_ADAPTER *a = (EG_ADAPTER *)hAdapter;

    if (p->VidPnSourceId == 0) {
        InterlockedExchange(&a->Visible, p->Visible ? 1 : 0);
        EgLog("disp: source visible", p->Visible);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY EgCommitVidPn(HANDLE hAdapter, const DXGKARG_COMMITVIDPN *p)
{
    EG_TRACE("ddi CommitVidPn");
    EG_ADAPTER *a = (EG_ADAPTER *)hAdapter;
    const DXGK_VIDPN_INTERFACE *vi = NULL;
    D3DKMDT_HVIDPNTOPOLOGY ht = 0;
    const DXGK_VIDPNTOPOLOGY_INTERFACE *ti = NULL;
    SIZE_T paths = 0;
    NTSTATUS st;

    st = a->Dxgk.DxgkCbQueryVidPnInterface(p->hFunctionalVidPn, DXGK_VIDPN_INTERFACE_VERSION_V1, &vi);
    if (NT_SUCCESS(st)) {
        st = vi->pfnGetTopology(p->hFunctionalVidPn, &ht, &ti);
    }
    if (NT_SUCCESS(st)) {
        st = ti->pfnGetNumPathsFromSource(ht, 0, &paths);
        if (!NT_SUCCESS(st)) {
            paths = 0;                      // no path from source 0: display off
            st = STATUS_SUCCESS;
        }
    }
    if (paths != 0) {
        // R1: the committed rotation (CPU rotation into the framebuffer)
        const D3DKMDT_VIDPN_PRESENT_PATH *path = NULL;
        if (NT_SUCCESS(ti->pfnAcquireFirstPathInfo(ht, &path)) && path != NULL) {
            D3DKMDT_VIDPN_PRESENT_PATH_ROTATION rot = path->ContentTransformation.Rotation;
            InterlockedExchange(&a->DispRotation, (LONG)D3DKMDT_VPPR_IDENTITY);   // R6
            EgLog("disp:   committed rotation", (ULONG)rot);
            ti->pfnReleasePathInfo(ht, path);
        }
    }
    InterlockedExchange(&a->Committed, paths != 0 ? 1 : 0);
    EgLog("disp: commit vidpn, paths from source 0", paths);
    EgLog("disp:   affected source", p->AffectedVidPnSourceId);
    EgLog("disp:   primary allocation", (ULONG_PTR)p->hPrimaryAllocation);
    EgLog("disp:   status", (ULONG)st);
    EgLogFlushNow();
    return st;
}

static NTSTATUS APIENTRY EgUpdateActiveVidPnPresentPath(HANDLE hAdapter,
                                                        const DXGKARG_UPDATEACTIVEVIDPNPRESENTPATH *p)
{
    EG_TRACE("ddi UpdateActiveVidPnPresentPath");
    EG_ADAPTER *a = (EG_ADAPTER *)hAdapter;
    D3DKMDT_VIDPN_PRESENT_PATH_ROTATION rot = p->VidPnPresentPathInfo.ContentTransformation.Rotation;

    // R1: a rotation change without a new commit (same source mode: identity <-> 180, 90 <-> 270)
    if (p->VidPnPresentPathInfo.VidPnSourceId == 0 &&
        (rot == D3DKMDT_VPPR_IDENTITY || rot == D3DKMDT_VPPR_ROTATE90 ||
         rot == D3DKMDT_VPPR_ROTATE180 || rot == D3DKMDT_VPPR_ROTATE270)) {
        InterlockedExchange(&a->DispRotation, (LONG)D3DKMDT_VPPR_IDENTITY);   // R6
        if (a->Display) {
            KeSetEvent(&a->DisplayWake, 0, FALSE);
        }
    }
    EgLog("disp: update active path, rotation", (ULONG)rot);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY EgRecommendMonitorModes(HANDLE hAdapter, const DXGKARG_RECOMMENDMONITORMODES *p)
{
    EG_TRACE("ddi RecommendMonitorModes");
    D3DKMDT_MONITOR_SOURCE_MODE *m;
    NTSTATUS st;

    UNREFERENCED_PARAMETER(hAdapter);
    st = p->pMonitorSourceModeSetInterface->pfnCreateNewModeInfo(p->hMonitorSourceModeSet, &m);
    if (!NT_SUCCESS(st)) {
        EgLog("disp: monitor mode info failed", (ULONG)st);
        return st;
    }
    EgFillSignal(&m->VideoSignalInfo);
    m->ColorBasis = D3DKMDT_CB_SRGB;
    m->ColorCoeffDynamicRanges.FirstChannel = 8;
    m->ColorCoeffDynamicRanges.SecondChannel = 8;
    m->ColorCoeffDynamicRanges.ThirdChannel = 8;
    m->ColorCoeffDynamicRanges.FourthChannel = 8;
    m->Origin = D3DKMDT_MCO_DRIVER;
    m->Preference = D3DKMDT_MP_PREFERRED;
    st = p->pMonitorSourceModeSetInterface->pfnAddMode(p->hMonitorSourceModeSet, m);
    if (!NT_SUCCESS(st)) {
        p->pMonitorSourceModeSetInterface->pfnReleaseModeInfo(p->hMonitorSourceModeSet, m);
        if (st == STATUS_GRAPHICS_MODE_ALREADY_IN_MODESET) {
            st = STATUS_SUCCESS;
        }
    }
    EgLog("disp: monitor mode 1600x2560 added (Hz in high word)", ((ULONG64)EG_FB_HZ << 32) | (ULONG)st);
    return st;
}

static NTSTATUS APIENTRY EgRecommendVidPnTopology(HANDLE hAdapter, const DXGKARG_RECOMMENDVIDPNTOPOLOGY *p)
{
    EG_TRACE("ddi RecommendVidPnTopology");
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(p);
    return STATUS_GRAPHICS_NO_RECOMMENDED_VIDPN_TOPOLOGY;
}

static NTSTATUS APIENTRY EgGetScanLine(HANDLE hAdapter, DXGKARG_GETSCANLINE *p)
{
    const ULONG64 frame = 10000000ull / EG_FB_HZ;
    ULONG64 t = KeQueryInterruptTime() % frame;

    UNREFERENCED_PARAMETER(hAdapter);
    p->InVerticalBlank = FALSE;
    p->ScanLine = (UINT)(t * EG_FB_H / frame);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY EgQueryVidPnHWCapability(HANDLE hAdapter, DXGKARG_QUERYVIDPNHWCAPABILITY *p)
{
    EG_TRACE("ddi QueryVidPnHWCapability");
    UNREFERENCED_PARAMETER(hAdapter);
    RtlZeroMemory(&p->VidPnHWCaps, sizeof(p->VidPnHWCaps));
    p->VidPnHWCaps.DriverRotation = 1;
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY EgStopDeviceAndReleasePostDisplayOwnership(PVOID ctx, D3DDDI_VIDEO_PRESENT_TARGET_ID tgt,
                                                                    PDXGK_DISPLAY_INFORMATION info)
{
    EG_TRACE("ddi StopDeviceAndReleasePostDisplayOwnership");
    EG_ADAPTER *a = (EG_ADAPTER *)ctx;

    UNREFERENCED_PARAMETER(tgt);
    EgHwUnmapFb(&a->Hw);                    // D1b-5: the next owner gets the framebuffer alone
    EgFbFront0();                           // D1b-6b: ... and buffer 0 on screen
    EgDisplayStop(a);
    EgStopWorker(a);
    RtlZeroMemory(info, sizeof(*info));
    info->Width = EG_FB_W;
    info->Height = EG_FB_H;
    info->Pitch = EG_FB_PITCH;
    info->ColorFormat = D3DDDIFMT_A8R8G8B8;
    info->PhysicAddress.QuadPart = (LONGLONG)EG_FB_PA;
    info->TargetId = 0;
    EgLog("disp: released post display ownership", 1);
    EgLogFlushNow();
    return STATUS_SUCCESS;
}

// Bugcheck screen: dxgkrnl draws into the framebuffer through these (any IRQL, no locks).
static NTSTATUS APIENTRY EgSystemDisplayEnable(PVOID ctx, D3DDDI_VIDEO_PRESENT_TARGET_ID tgt,
                                               PDXGKARG_SYSTEM_DISPLAY_ENABLE_FLAGS flags,
                                               UINT *width, UINT *height, D3DDDIFORMAT *format)
{
    EG_ADAPTER *a = (EG_ADAPTER *)ctx;

    UNREFERENCED_PARAMETER(tgt);
    UNREFERENCED_PARAMETER(flags);
    if (a == NULL || a->Fb == NULL) {
        return STATUS_UNSUCCESSFUL;
    }
    a->SystemDisplay = 1;
    EgHwUnmapFb(&a->Hw);                    // D1b-5: no GPU blit over the bugcheck screen
    if (g_FlipState == 1 && g_FbFront != 0) {
        EgFlipWrite(0);                     // D1b-6b: the bugcheck screen is drawn into buffer 0
    }
    *width = EG_FB_W;
    *height = EG_FB_H;
    *format = D3DDDIFMT_A8R8G8B8;
    return STATUS_SUCCESS;
}

static VOID APIENTRY EgSystemDisplayWrite(PVOID ctx, PVOID src, UINT srcWidth, UINT srcHeight,
                                          UINT srcStride, UINT x, UINT y)
{
    EG_ADAPTER *a = (EG_ADAPTER *)ctx;
    UINT row, w, h;

    if (a == NULL || a->Fb == NULL || src == NULL || x >= EG_FB_W || y >= EG_FB_H) {
        return;
    }
    w = (srcWidth > EG_FB_W - x) ? EG_FB_W - x : srcWidth;
    h = (srcHeight > EG_FB_H - y) ? EG_FB_H - y : srcHeight;
    for (row = 0; row < h; row++) {
        RtlCopyMemory((PUCHAR)a->Fb + (SIZE_T)(y + row) * EG_FB_PITCH + (SIZE_T)x * 4u,
                      (PUCHAR)src + (SIZE_T)row * srcStride, (SIZE_T)w * 4u);
    }
}

static NTSTATUS APIENTRY EgSetPointerPosition(HANDLE hAdapter, const DXGKARG_SETPOINTERPOSITION *p)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(p);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY EgSetPointerShape(HANDLE hAdapter, const DXGKARG_SETPOINTERSHAPE *p)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(p);
    return STATUS_NOT_SUPPORTED;            // no hardware cursor: software cursor
}

// ---- DDIs: device lifetime -------------------------------------------------------------
static NTSTATUS APIENTRY EgAddDevice(PDEVICE_OBJECT pdo, PVOID *ctx)
{
    EG_TRACE("ddi AddDevice");
    EG_ADAPTER *a = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(EG_ADAPTER), EG_TAG);

    EgLog("add device", (ULONG_PTR)pdo);
    if (a == NULL) {
        return STATUS_NO_MEMORY;
    }
    g_AnyAdapter = a;
    a->Pdo = pdo;
    a->BrightnessPct = 50u;
    KeInitializeSpinLock(&a->QueueLock);
    if (g_Aperture == NULL) {               // W2b: 512 KB, zeroed, kept for the driver's life
        g_Aperture = ExAllocatePool2(POOL_FLAG_NON_PAGED, EG_APERTURE_PAGES * sizeof(ULONG), EG_TAG);
        EgLog("aperture map allocated", g_Aperture != NULL);
    }
    KeInitializeEvent(&a->WorkEvent, SynchronizationEvent, FALSE);
    *ctx = a;
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY EgStartDevice(PVOID ctx, PDXGK_START_INFO start, PDXGKRNL_INTERFACE dxgk,
                                       PULONG sources, PULONG children)
{
    EG_TRACE("ddi StartDevice");
    EG_ADAPTER *a = (EG_ADAPTER *)ctx;
    DXGK_DEVICE_INFO info;

    NTSTATUS st;

    a->StartInfo = *start;
    a->Dxgk = *dxgk;
    *sources = 0;                           // render only: no display
    *children = 0;
    // W1f: what dxgkrnl handed us (it stopped the adapter in the same tick in W1b and W1e,
    // without one QueryAdapterInfo call).
    EgLog("start: dxgkrnl interface size", dxgk->Size);
    EgLog("start: dxgkrnl interface version", dxgk->Version);
    EgLog("start: required dma queue entry", start->RequiredDmaQueueEntry);
    EgLog("start: adapter luid low", start->AdapterLuid.LowPart);
    st = a->Dxgk.DxgkCbGetDeviceInformation(a->Dxgk.DeviceHandle, &info);
    EgLog("start: get device information status", (ULONG)st);
    if (NT_SUCCESS(st)) {
        EgLog("start: translated resources", info.TranslatedResourceList != NULL ?
              info.TranslatedResourceList->List[0].PartialResourceList.Count : 0);
    }
    if (a->WorkerThread == NULL) {
        OBJECT_ATTRIBUTES oa;
        HANDLE h;
        InitializeObjectAttributes(&oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
        a->WorkerStop = 0;
        if (NT_SUCCESS(PsCreateSystemThread(&h, THREAD_ALL_ACCESS, &oa, NULL, NULL,
                                            EgWorker, a))) {
            ObReferenceObjectByHandle(h, SYNCHRONIZE, *PsThreadType, KernelMode,
                                      &a->WorkerThread, NULL);
            ZwClose(h);
        }
    }
    {
        // W2b6: dxgkrnl's SoftGPU flag (FDO extension +0xA84, from "SoftGPUAdapter"); 1 means
        // DxgkCbSynchronizeExecution will run our routine (see EgSync).
        // G1: the FDO extension (+0xA84) is no longer read (22621 layout only).
        EgLog("start: G1 build (no dxgkrnl private reads)", 1);
    }
    a->Started = TRUE;
    // D1b: display only when DisplayEnable = 1 and the framebuffer mapped.
    EgDisplayStart(a);
    if (a->Display) {
        *sources = 1;
        *children = 1;
        EgLog("START DEVICE OK (render + display: 1 source, 1 target)", 1);
    } else {
        EgLog("START DEVICE OK (render only)", 1);
    }
    EgLogFlushNow();
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY EgStopDevice(PVOID ctx)
{
    EG_TRACE("ddi StopDevice");
    EgLog("stop device", 0);
    EgLogFlushNow();
    EgHwUnmapFb(&((EG_ADAPTER *)ctx)->Hw);  // D1b-5
    EgFbFront0();                           // D1b-6b
    EgDisplayStop((EG_ADAPTER *)ctx);       // D1b
    EgStopWorker((EG_ADAPTER *)ctx);
    EgLogFlushNow();
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY EgRemoveDevice(PVOID ctx)
{
    EG_TRACE("ddi RemoveDevice");
    // W1d: the adapter block is kept (leaked) - rules out a late dxgkrnl callback touching
    // freed memory, a candidate for the boot-time bluescreen of W1c's first boot.
    EgDisplayStop((EG_ADAPTER *)ctx);       // D1b
    EgStopWorker((EG_ADAPTER *)ctx);        // in case Remove comes without Stop
    EgLog("remove device", 0);
    EgLogFlushNow();
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY EgDispatchIoRequest(PVOID ctx, ULONG vidPnSourceId, PVIDEO_REQUEST_PACKET vrp)
{
    EG_TRACE("ddi DispatchIoRequest");
    UNREFERENCED_PARAMETER(ctx);
    UNREFERENCED_PARAMETER(vidPnSourceId);
    UNREFERENCED_PARAMETER(vrp);
    return STATUS_NOT_SUPPORTED;
}

// GPU0 _CRS interrupts, in order: GSIV 115 (MDSS), 332 (GPU), 206, 207 (video).  W1 enables
// none of them; this only counts, so a storm left armed by firmware shows in the log.
static volatile LONG g_IsrCount[8];

static BOOLEAN APIENTRY EgInterruptRoutine(PVOID ctx, ULONG messageNumber)
{
    LONG n;

    UNREFERENCED_PARAMETER(ctx);
    n = InterlockedIncrement(&g_IsrCount[messageNumber & 7u]);
    if (n <= 4 || n == 1000 || n == 100000) {
        EgLog("isr message", messageNumber);
        EgLog("  count", (ULONG)n);
    }
    return FALSE;                           // not ours: W1 raises no interrupts
}

static VOID APIENTRY EgDpcRoutine(PVOID ctx)
{
    EG_ADAPTER *a = (EG_ADAPTER *)ctx;
    static volatile LONG calls;
    LONG n = InterlockedIncrement(&calls);

    if (n <= 12) {
        EgLog("dpc routine called, n", (ULONG)n);
    }
    a->Dxgk.DxgkCbNotifyDpc(a->Dxgk.DeviceHandle);
    if (n <= 12) {
        EgLog("dpc routine: notify dpc returned, n", (ULONG)n);
    }
}

static NTSTATUS APIENTRY EgQueryChildRelations(PVOID ctx, PDXGK_CHILD_DESCRIPTOR rel, ULONG size)
{
    EG_TRACE("ddi QueryChildRelations");
    EG_ADAPTER *a = (EG_ADAPTER *)ctx;

    // D1b: one internal panel (the tablet screen), always connected.  Render only: none.
    if (a == NULL || !a->Display) {
        return STATUS_SUCCESS;
    }
    if (rel == NULL || size < sizeof(DXGK_CHILD_DESCRIPTOR)) {
        EgLog("disp: child relations buffer too small", size);
        return STATUS_BUFFER_TOO_SMALL;
    }
    RtlZeroMemory(rel, sizeof(DXGK_CHILD_DESCRIPTOR));
    rel[0].ChildDeviceType = TypeVideoOutput;
    rel[0].ChildCapabilities.HpdAwareness = HpdAwarenessAlwaysConnected;
    rel[0].ChildCapabilities.Type.VideoOutput.InterfaceTechnology = D3DKMDT_VOT_INTERNAL;
    rel[0].ChildCapabilities.Type.VideoOutput.MonitorOrientationAwareness = D3DKMDT_MOA_NONE;
    rel[0].ChildCapabilities.Type.VideoOutput.SupportsSdtvModes = FALSE;
    rel[0].AcpiUid = 0;
    rel[0].ChildUid = 0;
    EgLog("disp: child relations: 1 internal panel", 1);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY EgQueryChildStatus(PVOID ctx, PDXGK_CHILD_STATUS status, BOOLEAN nonDestructive)
{
    EG_TRACE("ddi QueryChildStatus");
    EG_ADAPTER *a = (EG_ADAPTER *)ctx;

    UNREFERENCED_PARAMETER(nonDestructive);
    if (a == NULL || !a->Display || status == NULL || status->ChildUid != 0) {
        return STATUS_NOT_SUPPORTED;
    }
    switch (status->Type) {
    case StatusConnection:
        status->HotPlug.Connected = TRUE;
        return STATUS_SUCCESS;
    case StatusRotation:
        status->Rotation.Angle = 0;
        return STATUS_SUCCESS;
    default:
        EgLog("disp: child status type not handled", status->Type);
        return STATUS_NOT_SUPPORTED;
    }
}

static NTSTATUS APIENTRY EgQueryDeviceDescriptor(PVOID ctx, ULONG childUid, PDXGK_DEVICE_DESCRIPTOR d)
{
    EG_TRACE("ddi QueryDeviceDescriptor");
    UNREFERENCED_PARAMETER(ctx);
    UNREFERENCED_PARAMETER(childUid);
    UNREFERENCED_PARAMETER(d);
    return STATUS_MONITOR_NO_DESCRIPTOR;
}

static NTSTATUS APIENTRY EgSetPowerState(PVOID ctx, ULONG uid, DEVICE_POWER_STATE dstate, POWER_ACTION action)
{
    EG_TRACE("ddi SetPowerState");
    UNREFERENCED_PARAMETER(ctx);
    UNREFERENCED_PARAMETER(action);
    EgLog("set power state uid", uid);
    EgLog("set power state D", dstate);
    if (uid == DISPLAY_ADAPTER_HW_ID) {
        if (dstate >= PowerDeviceD3) {
            GmuDcvsSetSuspended(TRUE);
        } else if (dstate == PowerDeviceD0) {
            GmuDcvsSetSuspended(FALSE);
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY EgNotifyAcpiEvent(PVOID ctx, DXGK_EVENT_TYPE type, ULONG ev, PVOID arg, PULONG req)
{
    EG_TRACE("ddi NotifyAcpiEvent");
    UNREFERENCED_PARAMETER(ctx);
    UNREFERENCED_PARAMETER(type);
    UNREFERENCED_PARAMETER(ev);
    UNREFERENCED_PARAMETER(arg);
    *req = 0;
    return STATUS_SUCCESS;
}

static VOID APIENTRY EgResetDevice(PVOID ctx)
{
    EG_TRACE("ddi ResetDevice");
    UNREFERENCED_PARAMETER(ctx);
}

static VOID EgStopLogThread(VOID)
{
    // W1f: the log thread must be gone before the image is unmapped (W1e bluescreen).
    InterlockedExchange(&g_LogStop, 1);
    KeSetEvent(&g_LogWake, 0, FALSE);
    if (g_LogThreadObj != NULL) {
        KeWaitForSingleObject(g_LogThreadObj, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(g_LogThreadObj);
        g_LogThreadObj = NULL;
    }
}

static VOID APIENTRY EgUnload(VOID)
{
    EG_TRACE("ddi Unload");
    EgLog("ddi unload", 1);
    EgStopLogThread();
}

static PDRIVER_UNLOAD g_DxgkDriverUnload;  // G4a: dxgkrnl's routine, called from ours

static VOID EgDriverUnload(PDRIVER_OBJECT driver)
{
    EgLog("driver unload", 1);
    EgLogFlushNow();
    if (g_DxgkDriverUnload != NULL) {
        g_DxgkDriverUnload(driver);         // calls DxgkDdiUnload when an adapter existed
    }
    if (g_AnyAdapter != NULL) {             // G4b: threads/timer of an adapter never stopped/removed
        EgDisplayStop((EG_ADAPTER *)g_AnyAdapter);
        EgStopWorker((EG_ADAPTER *)g_AnyAdapter);
        EgLog("driver unload: adapter threads stopped", 1);
    }
    EgBootStop();                           // B1: bring-up / DDR threads (they log through EgLog)
    EgLog("driver unload done", 1);
    EgStopLogThread();                     // no-op if EgUnload already did it (then the file lacks the last lines)
}

// G4b: count elishrgpu loads in this boot in a volatile subkey of the service key.
static VOID EgCountLoad(PUNICODE_STRING registry)
{
    WCHAR buf[300];
    UNICODE_STRING path, name = RTL_CONSTANT_STRING(L"Loads");
    OBJECT_ATTRIBUTES oa;
    HANDLE key;
    ULONG disp, n = 0, got;
    UCHAR info[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];
    NTSTATUS st;

    g_LoadNo = 1;
    if (registry == NULL || registry->Buffer == NULL || registry->Length + 32u * sizeof(WCHAR) > sizeof(buf)) {
        return;
    }
    RtlInitEmptyUnicodeString(&path, buf, sizeof(buf));
    RtlCopyUnicodeString(&path, registry);
    if (!NT_SUCCESS(RtlAppendUnicodeToString(&path, L"\\BootVolatile"))) {
        return;
    }
    InitializeObjectAttributes(&oa, &path, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    st = ZwCreateKey(&key, KEY_QUERY_VALUE | KEY_SET_VALUE, &oa, 0, NULL, REG_OPTION_VOLATILE, &disp);
    if (!NT_SUCCESS(st)) {
        EgLog("load count: key status", (ULONG)st);
        return;
    }
    if (NT_SUCCESS(ZwQueryValueKey(key, &name, KeyValuePartialInformation, info, sizeof(info), &got)) &&
        ((PKEY_VALUE_PARTIAL_INFORMATION)info)->Type == REG_DWORD) {
        n = *(ULONG *)((PKEY_VALUE_PARTIAL_INFORMATION)info)->Data;
    }
    n++;
    ZwSetValueKey(key, &name, 0, REG_DWORD, &n, sizeof(n));
    ZwClose(key);
    g_LoadNo = n;
}

// ---- DXGK_BRIGHTNESS_INTERFACE (v1) -> elish-backlight.sys (\??\ElishBacklight) ----
// The display path is still opt-in (DisplayEnable=1). This interface does not start or
// reconfigure the KTZ8866 hardware itself; the dedicated elishbl.sys owns the I2C/SPB device.
#define EG_FILE_DEVICE_ELISHBL_V2  0x8A11u
#define EG_IOCTL_ELISHBL_V2_INFO   CTL_CODE(EG_FILE_DEVICE_ELISHBL_V2, 0x900, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define EG_IOCTL_ELISHBL_V2_SET    CTL_CODE(EG_FILE_DEVICE_ELISHBL_V2, 0x901, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define EG_FILE_DEVICE_ELISHBL     0x8B11u
#define EG_IOCTL_ELISHBL_SET       CTL_CODE(EG_FILE_DEVICE_ELISHBL, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define EG_IOCTL_ELISHBL_GET       CTL_CODE(EG_FILE_DEVICE_ELISHBL, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS)

typedef struct _EG_ELISHBL_V2_SET {
    ULONG Level;
    ULONG Flags;
} EG_ELISHBL_V2_SET;

typedef struct _EG_ELISHBL_STATE {
    ULONG Level;
    ULONG LastStatus;
    ULONG FwRevision;
    ULONG LastIrq;
} EG_ELISHBL_STATE;

// GUID_DEVINTERFACE_BRIGHTNESS {FDE5BBA4-B3F9-46FB-BDAA-0728CE3100B4}
static const GUID EG_GUID_BRIGHTNESS = {
    0xFDE5BBA4u, 0xB3F9u, 0x46FBu,
    { 0xBDu, 0xAAu, 0x07u, 0x28u, 0xCEu, 0x31u, 0x00u, 0xB4u }
};

static NTSTATUS EgBacklightIoctl(ULONG code, PVOID inBuf, ULONG inLen, PVOID outBuf, ULONG outLen)
{
    UNICODE_STRING path;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK io;
    HANDLE h = NULL;
    NTSTATUS status;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL) return STATUS_INVALID_LEVEL;
    RtlInitUnicodeString(&path, L"\\??\\ElishBacklight");
    InitializeObjectAttributes(&oa, &path, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    status = ZwCreateFile(&h, GENERIC_READ | GENERIC_WRITE | SYNCHRONIZE, &oa, &io, NULL, 0,
                          FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN,
                          FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
    if (!NT_SUCCESS(status)) return status;
    status = ZwDeviceIoControlFile(h, NULL, NULL, NULL, &io, code, inBuf, inLen, outBuf, outLen);
    ZwClose(h);
    return status;
}

static VOID APIENTRY EgBrightnessRef(PVOID ctx)
{
    EG_ADAPTER *a = (EG_ADAPTER *)ctx;
    if (a != NULL) InterlockedIncrement(&a->BrightnessRef);
}

static VOID APIENTRY EgBrightnessDeref(PVOID ctx)
{
    EG_ADAPTER *a = (EG_ADAPTER *)ctx;
    if (a != NULL) InterlockedDecrement(&a->BrightnessRef);
}

static NTSTATUS APIENTRY EgGetPossibleBrightness(PVOID ctx, ULONG bufSize, PUCHAR levelCount, PUCHAR levels)
{
    ULONG i;
    UNREFERENCED_PARAMETER(ctx);
    if (levelCount == NULL || levels == NULL) return STATUS_INVALID_PARAMETER;
    *levelCount = 101u;
    if (bufSize < 101u) return STATUS_BUFFER_TOO_SMALL;
    for (i = 0u; i <= 100u; i++) levels[i] = (UCHAR)i;
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY EgSetBrightness(PVOID ctx, UCHAR brightness)
{
    EG_ADAPTER *a = (EG_ADAPTER *)ctx;
    EG_ELISHBL_V2_SET v2;
    ULONG level;
    NTSTATUS status;
    if (a == NULL) return STATUS_INVALID_PARAMETER;
    if (brightness > 100u) brightness = 100u;
    a->BrightnessPct = brightness;
    level = EgBrightnessPctToLevel(brightness);
    v2.Level = level;
    v2.Flags = 3u; /* persist + allow the full 0..2047 hardware range */
    status = EgBacklightIoctl(EG_IOCTL_ELISHBL_V2_SET, &v2, sizeof(v2), NULL, 0u);
    if (status == STATUS_INVALID_DEVICE_REQUEST) {
        status = EgBacklightIoctl(EG_IOCTL_ELISHBL_SET, &level, sizeof(level), NULL, 0u);
    }
    if (!NT_SUCCESS(status)) {
        EgLog("disp: bl set status", (ULONG)status);
        if (status == STATUS_OBJECT_NAME_NOT_FOUND || status == STATUS_NO_SUCH_DEVICE) return STATUS_SUCCESS;
        return status;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY EgGetBrightness(PVOID ctx, PUCHAR brightness)
{
    EG_ADAPTER *a = (EG_ADAPTER *)ctx;
    ULONG info[15];
    EG_ELISHBL_STATE st;
    NTSTATUS status;
    if (a == NULL || brightness == NULL) return STATUS_INVALID_PARAMETER;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        *brightness = a->BrightnessPct;
        return STATUS_SUCCESS;
    }
    RtlZeroMemory(info, sizeof(info));
    status = EgBacklightIoctl(EG_IOCTL_ELISHBL_V2_INFO, NULL, 0u, info, sizeof(info));
    if (NT_SUCCESS(status)) {
        UCHAR pct = EgBrightnessLevelToPct(info[2]);
        a->BrightnessPct = pct;
        *brightness = pct;
        return STATUS_SUCCESS;
    }
    if (status == STATUS_INVALID_DEVICE_REQUEST) {
        RtlZeroMemory(&st, sizeof(st));
        status = EgBacklightIoctl(EG_IOCTL_ELISHBL_GET, NULL, 0u, &st, sizeof(st));
        if (NT_SUCCESS(status) && st.LastStatus == 0u) {
            UCHAR pct = EgBrightnessLevelToPct(st.Level);
            a->BrightnessPct = pct;
            *brightness = pct;
            return STATUS_SUCCESS;
        }
    }
    *brightness = a->BrightnessPct;
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY EgQueryInterface(PVOID ctx, PQUERY_INTERFACE qi)
{
    EG_ADAPTER *a = (EG_ADAPTER *)ctx;
    EG_TRACE("ddi QueryInterface");
    if (a == NULL || !a->Display || qi == NULL || qi->InterfaceType == NULL || qi->Interface == NULL) {
        return STATUS_NOT_SUPPORTED;
    }
    if (RtlCompareMemory(qi->InterfaceType, &EG_GUID_BRIGHTNESS, sizeof(GUID)) == sizeof(GUID)) {
        PDXGK_BRIGHTNESS_INTERFACE bi;
        if (qi->Version != DXGK_BRIGHTNESS_INTERFACE_VERSION_1 || qi->Size < sizeof(DXGK_BRIGHTNESS_INTERFACE)) {
            return STATUS_NOT_SUPPORTED;
        }
        bi = (PDXGK_BRIGHTNESS_INTERFACE)qi->Interface;
        bi->Size = sizeof(DXGK_BRIGHTNESS_INTERFACE);
        bi->Version = DXGK_BRIGHTNESS_INTERFACE_VERSION_1;
        bi->Context = a;
        bi->InterfaceReference = EgBrightnessRef;
        bi->InterfaceDereference = EgBrightnessDeref;
        bi->GetPossibleBrightness = EgGetPossibleBrightness;
        bi->SetBrightness = EgSetBrightness;
        bi->GetBrightness = EgGetBrightness;
        EgBrightnessRef(a);
        EgLog("disp: brightness interface v1 granted", a->BrightnessPct);
        return STATUS_SUCCESS;
    }
    return STATUS_NOT_SUPPORTED;
}

static VOID APIENTRY EgControlEtwLogging(BOOLEAN enable, ULONG flags, UCHAR level)
{
    EG_TRACE("ddi ControlEtwLogging");
    UNREFERENCED_PARAMETER(enable);
    UNREFERENCED_PARAMETER(flags);
    UNREFERENCED_PARAMETER(level);
}

// ---- QueryAdapterInfo ------------------------------------------------------------------
// dxgkrnl's buffer may be smaller (no tail padding, older layout) or larger than our struct:
// zero it and copy what fits.
static VOID EgCopyOut(const DXGKARG_QUERYADAPTERINFO *q, const VOID *src, SIZE_T size)
{
    if (q->OutputDataSize != size) {
        EgLog("qai out size differs, ours", (ULONG)size);
    }
    RtlZeroMemory(q->pOutputData, q->OutputDataSize);
    RtlCopyMemory(q->pOutputData, src, min((SIZE_T)q->OutputDataSize, size));
}

#define EG_IS_PERF_QAI(t)   ((ULONG)(t) >= 24u && (ULONG)(t) <= 26u)

static NTSTATUS EgQueryAdapterInfoInner(HANDLE hAdapter, const DXGKARG_QUERYADAPTERINFO *q)
{

    switch (q->Type) {
    case DXGKQAITYPE_UMDRIVERPRIVATE: {
        // W3: turnip asks for struct elish_adapter_info; eltest still asks for 12 bytes.
        if (q->OutputDataSize >= sizeof(struct elish_adapter_info)) {
            struct elish_adapter_info *o = (struct elish_adapter_info *)q->pOutputData;
            RtlZeroMemory(o, sizeof(*o));
            o->magic = 'ELGP';
            o->version = ELISH_ABI_VERSION;
            o->chip_id = 0x06050002u;       // A650: gpu id 650, as turnip's device table
            o->gmem_size = 0x100000u;       // 1 MB
            o->va_min = ELISH_GPU_VA_MIN;
            o->va_max = ELISH_GPU_VA_MAX;
            return STATUS_SUCCESS;
        }
        {
            EG_ADAPTERINFO *o = (EG_ADAPTERINFO *)q->pOutputData;
            if (q->OutputDataSize < sizeof(*o)) {
                return STATUS_BUFFER_TOO_SMALL;
            }
            o->Magic = 'ELGP';
            o->Version = 1;
            o->ChipId = 0x06050002u;
        }
        return STATUS_SUCCESS;
    }
    case DXGKQAITYPE_DRIVERCAPS: {
        // Filled locally, then as much as dxgkrnl's buffer holds (its size may differ from
        // our compile-time struct; W1b's start was dropped right after StartDevice).
        DXGK_DRIVERCAPS caps, *c = &caps;
        if (q->OutputDataSize < FIELD_OFFSET(DXGK_DRIVERCAPS, WDDMVersion) + sizeof(c->WDDMVersion)) {
            EgLog("qai drivercaps buffer too small", q->OutputDataSize);
            return STATUS_BUFFER_TOO_SMALL;
        }
        if (q->OutputDataSize != sizeof(DXGK_DRIVERCAPS)) {
            EgLog("qai drivercaps size differs, ours", sizeof(DXGK_DRIVERCAPS));
        }
        RtlZeroMemory(c, sizeof(*c));
        // W2b run 1: 0xFFFFFFFF here (bank 1's 32-bit output as the PEP programs it) made
        // dxgkrnl stop the adapter right after GetNodeMetadata (Code 43).  Back to 36 bits,
        // the SMMU's output size (IDR2 OAS); EgHwAttach widens bank 1 to match.
        c->HighestAcceptableAddress.QuadPart = 0xFFFFFFFFFull;
        c->MaxAllocationListSlotId = 16;
        c->ApertureSegmentCommitLimit = EG_APERTURE_SIZE;
        c->PresentationCaps.SupportSoftwareDeviceBitmaps = 1;
        c->PresentationCaps.NoScreenToScreenBlt = 1;
        c->PresentationCaps.NoOverlapScreenBlt = 1;
        c->PresentationCaps.MaxTextureWidthShift = 3;
        c->PresentationCaps.MaxTextureHeightShift = 3;
        // W1j: CreateRenderCore rejects a WDDM 2.0+ driver without FlipOnVSyncMmIo.
        c->FlipCaps.FlipOnVSyncMmIo = 1;
        c->SchedulingCaps.MultiEngineAware = 1;
        c->SchedulingCaps.PreemptionAware = 1;
        c->SchedulingCaps.CancelCommandAware = 1;
        c->MemoryManagementCaps.VirtualAddressingSupported = 1;
        c->MemoryManagementCaps.GpuMmuSupported = 1;
        c->MemoryManagementCaps.PagingNode = 0;
        c->GpuEngineTopology.NbAsymetricProcessingNodes = EG_NODE_COUNT;
        c->WDDMVersion = DXGKDDI_WDDMv2;
        c->PreemptionCaps.GraphicsPreemptionGranularity = D3DKMDT_GRAPHICS_PREEMPTION_DMA_BUFFER_BOUNDARY;
        c->PreemptionCaps.ComputePreemptionGranularity = D3DKMDT_COMPUTE_PREEMPTION_DMA_BUFFER_BOUNDARY;
        c->SupportNonVGA = TRUE;
        c->SupportPerEngineTDR = TRUE;
        c->SupportRuntimePowerManagement = FALSE;
        RtlZeroMemory(q->pOutputData, q->OutputDataSize);
        RtlCopyMemory(q->pOutputData, c, min(q->OutputDataSize, (UINT)sizeof(*c)));
        EgLog("qai drivercaps", c->MemoryManagementCaps.Value);
        return STATUS_SUCCESS;
    }
    case DXGKQAITYPE_QUERYSEGMENT4: {
        DXGK_QUERYSEGMENTOUT4 *o = (DXGK_QUERYSEGMENTOUT4 *)q->pOutputData;
        DXGK_SEGMENTDESCRIPTOR4 *d;
        if (q->OutputDataSize < sizeof(*o)) {
            EgLog("qai segment4 too small", q->OutputDataSize);
            return STATUS_BUFFER_TOO_SMALL;
        }
        // Two calls: first the count, then the descriptors.  dxgmms2 22621 passes its own
        // stride (0x68; ours is 0x60 at 0x5023) and buffer in the second call: keep it.
        if (o->pSegmentDescriptor == NULL) {
            o->NbSegment = 1;
            if (o->SegmentDescriptorStride == 0) {
                o->SegmentDescriptorStride = sizeof(DXGK_SEGMENTDESCRIPTOR4);
            }
            EgLog("qai segment4 count", 1);
            return STATUS_SUCCESS;
        }
        EgLog("qai segment4 stride in", (ULONG)o->SegmentDescriptorStride);
        if (o->SegmentDescriptorStride < sizeof(DXGK_SEGMENTDESCRIPTOR4)) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        d = (DXGK_SEGMENTDESCRIPTOR4 *)o->pSegmentDescriptor;
        RtlZeroMemory(d, o->SegmentDescriptorStride);
        // W1k: no CpuVisible.  W1j (Aperture|CpuVisible, CpuTranslatedAddress 0) bugchecked in
        // VidMm right after this query; aperture pages are system memory reached through MDLs.
        d->Flags.Aperture = 1;
        // (D1b-5c set Flags.CacheCoherent here: dxgkrnl then never committed a VidPn nor created an
        //  allocation - desktop fell back to the CPU.  Removed in D1b-6a.)
        d->BaseAddress.QuadPart = 0;
        d->Size = EG_APERTURE_SIZE;
        d->CommitLimit = EG_APERTURE_SIZE;
        o->NbSegment = 1;
        o->PagingBufferSegmentId = EG_APERTURE_ID;
        o->PagingBufferSize = EG_PAGING_BUF_SIZE;
        o->PagingBufferPrivateDataSize = 0;
        EgLog("qai segment4 described", d->Flags.Value);
        return STATUS_SUCCESS;
    }
    case DXGKQAITYPE_GPUMMUCAPS: {
        DXGK_GPUMMUCAPS caps, *c = &caps;
        if (q->OutputDataSize < FIELD_OFFSET(DXGK_GPUMMUCAPS, PageTableLevelCount) + sizeof(UINT)) {
            EgLog("qai gpummucaps too small", q->OutputDataSize);
            return STATUS_BUFFER_TOO_SMALL;
        }
        RtlZeroMemory(c, sizeof(*c));
        c->ReadOnlyMemorySupported = 1;
        c->NoExecuteMemorySupported = 1;
        c->PageTableUpdateMode = DXGK_PAGETABLEUPDATE_CPU_VIRTUAL;
        c->VirtualAddressBitCount = EG_VA_BITS;
        c->LeafPageTableSizeFor64KPagesInBytes = 256;   // 2 MB / 64 KB * 8
        c->PageTableLevelCount = EG_LEVELS;
        EgCopyOut(q, c, sizeof(*c));
        EgLog("qai gpummucaps levels", EG_LEVELS);
        return STATUS_SUCCESS;
    }
    case DXGKQAITYPE_PAGETABLELEVELDESC: {
        const DXGK_QUERYPAGETABLELEVELDESCIN *in = (const DXGK_QUERYPAGETABLELEVELDESCIN *)q->pInputData;
        DXGK_PAGE_TABLE_LEVEL_DESC *d = (DXGK_PAGE_TABLE_LEVEL_DESC *)q->pOutputData;
        if (q->OutputDataSize < sizeof(*d) || in == NULL ||
            q->InputDataSize < sizeof(*in) || in->LevelIndex >= EG_LEVELS) {
            return STATUS_INVALID_PARAMETER;
        }
        RtlZeroMemory(d, sizeof(*d));
        d->PageTableIndexBitCount = 9;                  // 512 entries at every level
        d->PageTableSegmentId = EG_APERTURE_ID;
        d->PagingProcessPageTableSegmentId = EG_APERTURE_ID;
        d->PageTableSizeInBytes = 4096;
        d->PageTableAlignmentInBytes = 4096;
        EgLog("qai level desc", in->LevelIndex);
        return STATUS_SUCCESS;
    }
    case DXGKQAITYPE_PHYSICALADAPTERCAPS: {
        // W1h: dxgkrnl 22621 passes 0x14 bytes (the struct without its 8-byte tail padding,
        // sizeof is 0x18 here), and W1g's "< sizeof" check returned BUFFER_TOO_SMALL: Code 43.
        DXGK_PHYSICALADAPTERCAPS caps, *c = &caps;
        if (q->OutputDataSize < FIELD_OFFSET(DXGK_PHYSICALADAPTERCAPS, Flags) + sizeof(c->Flags)) {
            EgLog("qai physical caps too small", q->OutputDataSize);
            return STATUS_BUFFER_TOO_SMALL;
        }
        RtlZeroMemory(c, sizeof(*c));
        c->NumExecutionNodes = EG_NODE_COUNT;
        c->PagingNodeIndex = 0;
        // W1l: a DXGK-side handle, not ours.  dxgmms2 VIDMM_GLOBAL::ReadPhysicalAdapterConfiguration
        // passes it to dxgkrnl DpiGetPnpRegistryKeyName, which reads [handle+0x40] as a
        // DEVICE_OBJECT's DeviceExtension (as DpGetDeviceInformation does with DXGKRNL_INTERFACE.
        // DeviceHandle; dxgkrnl's own default is its FDO).  W1h-W1k put our EG_ADAPTER here: the
        // bugcheck right after QUERYSEGMENT4.
        c->DxgkPhysicalAdapterHandle = ((EG_ADAPTER *)hAdapter)->Dxgk.DeviceHandle;
        c->Flags.GpuMmuSupported = 1;
        EgCopyOut(q, c, sizeof(*c));
        EgLog("qai physical adapter caps", 1);
        return STATUS_SUCCESS;
    }
    case DXGKQAITYPE_NUMPOWERCOMPONENTS:
        if (q->OutputDataSize < sizeof(UINT)) {
            return STATUS_INVALID_PARAMETER;
        }
        *(UINT *)q->pOutputData = 1u;
        return STATUS_SUCCESS;
    case DXGKQAITYPE_POWERCOMPONENTINFO: {
        UINT compIdx = 0u;
        DXGK_POWER_RUNTIME_COMPONENT *pc = (DXGK_POWER_RUNTIME_COMPONENT *)q->pOutputData;
        if (q->OutputDataSize < sizeof(DXGK_POWER_RUNTIME_COMPONENT)) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        if (q->pInputData != NULL && q->InputDataSize >= sizeof(UINT)) {
            compIdx = *(const UINT *)q->pInputData;
        }
        if (compIdx != 0u) {
            return STATUS_INVALID_PARAMETER;
        }
        RtlZeroMemory(pc, sizeof(*pc));
        pc->StateCount = 3u;
        pc->States[0].TransitionLatency = 0ULL;
        pc->States[0].ResidencyRequirement = 0ULL;
        pc->States[0].NominalPower = 3500000u;      // F0: 525 MHz active (Elish OPP index 5)
        pc->States[1].TransitionLatency = 1000ULL;     // 100 us
        pc->States[1].ResidencyRequirement = 5000000ULL; // 500 ms light idle
        pc->States[1].NominalPower = 800000u;          // F1: 490 MHz
        pc->States[2].TransitionLatency = 10000ULL;    // 1 ms
        pc->States[2].ResidencyRequirement = 30000000ULL; // 3 s deep idle
        pc->States[2].NominalPower = 150000u;          // F2: 305 MHz idle
        pc->ComponentMapping.ComponentType = DXGK_POWER_COMPONENT_ENGINE;
        pc->ComponentMapping.EngineDesc.NodeIndex = 0u;
        pc->Flags.Value = 0u;
        RtlCopyMemory(pc->ComponentName, "ADRENO650_3D_IFPC", 18);
        return STATUS_SUCCESS;
    }
    case DXGKQAITYPE_HISTORYBUFFERPRECISION: {
        DXGKARG_HISTORYBUFFERPRECISION *p = (DXGKARG_HISTORYBUFFERPRECISION *)q->pOutputData;
        UINT i;
        for (i = 0; i < q->OutputDataSize / sizeof(*p); i++) {
            p[i].PrecisionBits = 64;
        }
        return STATUS_SUCCESS;
    }
    default:
        // W2a: NODEPERFDATA (24), ADAPTERPERFDATA (25), ADAPTERPERFDATA_CAPS (26) - not in the
        // 0x5023 headers.  Task Manager asks once a second.  Nothing to report yet: all zero.
        if (EG_IS_PERF_QAI(q->Type)) {
            if (q->pOutputData != NULL) {
                RtlZeroMemory(q->pOutputData, q->OutputDataSize);
                if ((ULONG)q->Type == 24u && q->OutputDataSize >= 24u) {
                    ULONGLONG *np = (ULONGLONG *)q->pOutputData;
                    np[0] = (ULONGLONG)GmuHfiGetCurrentFreqKhz() * 1000ULL;
                    np[1] = ELISH_A650_MAX_FREQ;
                    np[2] = ELISH_A650_MAX_FREQ;
                }
            }
            return STATUS_SUCCESS;
        }
        EgLog("qai unsupported type", (ULONG)q->Type);
        return STATUS_NOT_SUPPORTED;
    }
}

static NTSTATUS APIENTRY EgQueryAdapterInfo(HANDLE hAdapter, const DXGKARG_QUERYADAPTERINFO *q)
{
    NTSTATUS status;

    if (EG_IS_PERF_QAI(q->Type)) {
        static volatile LONG perfCalls;     // polled every second: log the first few only
        if (InterlockedIncrement(&perfCalls) > 4) {
            return EgQueryAdapterInfoInner(hAdapter, q);
        }
    }
    EgLog("qai type", (ULONG)q->Type);
    EgLog("  in size", q->InputDataSize);
    EgLog("  out size", q->OutputDataSize);
    status = EgQueryAdapterInfoInner(hAdapter, q);
    EgLog("  status", (ULONG)status);
    EgLogFlushNow();
    return status;
}

// ---- GpuMmu DDIs -----------------------------------------------------------------------
static SIZE_T APIENTRY EgGetRootPageTableSize(HANDLE hAdapter, DXGKARG_GETROOTPAGETABLESIZE *a)
{
    EG_TRACE("ddi GetRootPageTableSize");
    UNREFERENCED_PARAMETER(hAdapter);
    if (a->NumberOfPte == 0 || a->NumberOfPte > 512) {
        a->NumberOfPte = 512;
    }
    return (SIZE_T)a->NumberOfPte * 8u;
}

static VOID APIENTRY EgSetRootPageTable(HANDLE hAdapter, const DXGKARG_SETROOTPAGETABLE *a)
{
    EG_TRACE("ddi SetRootPageTable");
    UNREFERENCED_PARAMETER(hAdapter);
    EgLog("set root page table, segment", a->Address.SegmentId);
    EgLog("set root page table, offset", a->Address.SegmentOffset);
}

static NTSTATUS APIENTRY EgCreateProcess(PVOID ctx, DXGKARG_CREATEPROCESS *a)
{
    EG_TRACE("ddi CreateProcess");
    EG_PROCESS *p = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(EG_PROCESS), EG_TAG);

    UNREFERENCED_PARAMETER(ctx);
    if (p == NULL) {
        return STATUS_NO_MEMORY;
    }
    p->hDxgkProcess = a->hDxgkProcess;
    a->hKmdProcess = p;
    EgLog("create process, flags", a->Flags.Value);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY EgDestroyProcess(PVOID ctx, HANDLE hKmdProcess)
{
    EG_TRACE("ddi DestroyProcess");
    UNREFERENCED_PARAMETER(ctx);
    if (hKmdProcess != NULL) {
        ExFreePoolWithTag(hKmdProcess, EG_TAG);
    }
    return STATUS_SUCCESS;
}

// W1j: ADAPTER_RENDER::CreateRenderCore (dxgkrnl 22621) treats the adapter as render capable
// only if StopCapture and CreateOverlay are present too ("Not all the render relevant DDIs are
// NULL" otherwise), and overlays are all-or-none.  No overlay planes are reported (MaxOverlays 0),
// so these are never used.
static NTSTATUS APIENTRY EgStopCapture(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_STOPCAPTURE p)
{
    EG_TRACE("ddi StopCapture");
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(p);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY EgCreateOverlay(IN_CONST_HANDLE hAdapter, INOUT_PDXGKARG_CREATEOVERLAY p)
{
    EG_TRACE("ddi CreateOverlay");
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(p);
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS APIENTRY EgUpdateOverlay(IN_CONST_HANDLE hOverlay, IN_CONST_PDXGKARG_UPDATEOVERLAY p)
{
    EG_TRACE("ddi UpdateOverlay");
    UNREFERENCED_PARAMETER(hOverlay);
    UNREFERENCED_PARAMETER(p);
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS APIENTRY EgFlipOverlay(IN_CONST_HANDLE hOverlay, IN_CONST_PDXGKARG_FLIPOVERLAY p)
{
    EG_TRACE("ddi FlipOverlay");
    UNREFERENCED_PARAMETER(hOverlay);
    UNREFERENCED_PARAMETER(p);
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS APIENTRY EgDestroyOverlay(IN_CONST_HANDLE hOverlay)
{
    EG_TRACE("ddi DestroyOverlay");
    UNREFERENCED_PARAMETER(hOverlay);
    return STATUS_SUCCESS;
}

// W1i: dxgkrnl 22621 fails adapter init for DDI version >= WDDM2_0_M2_2_1 without
// pfnCalibrateGpuClock and pfnSetStablePowerState (triage text in DXGADAPTER::Initialize).
static VOID APIENTRY EgSetStablePowerState(IN_CONST_HANDLE hAdapter,
                                           IN_CONST_PDXGKARG_SETSTABLEPOWERSTATE p)
{
    EG_TRACE("ddi SetStablePowerState");
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(p);
}

static NTSTATUS APIENTRY EgCalibrateGpuClock(HANDLE hAdapter, UINT32 node, UINT32 engine,
                                             DXGKARG_CALIBRATEGPUCLOCK *c)
{
    EG_TRACE("ddi CalibrateGpuClock");
    LARGE_INTEGER freq, now;

    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(node);
    UNREFERENCED_PARAMETER(engine);
    now = KeQueryPerformanceCounter(&freq);
    c->GpuFrequency = (UINT64)freq.QuadPart;
    c->GpuClockCounter = (UINT64)now.QuadPart;
    c->CpuClockCounter = (UINT64)now.QuadPart;
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY EgGetNodeMetadata(HANDLE hAdapter, UINT node, DXGKARG_GETNODEMETADATA *m)
{
    EG_TRACE("ddi GetNodeMetadata");
    UNREFERENCED_PARAMETER(hAdapter);
    RtlZeroMemory(m, sizeof(*m));
    m->EngineType = DXGK_ENGINE_TYPE_3D;
    RtlStringCbCopyW(m->FriendlyName, sizeof(m->FriendlyName), L"Adreno 650 3D");
    m->GpuMmuSupported = TRUE;
    EgLog("node metadata", node);
    return STATUS_SUCCESS;
}

// ---- devices, allocations, contexts ----------------------------------------------------
static NTSTATUS APIENTRY EgCreateDevice(HANDLE hAdapter, DXGKARG_CREATEDEVICE *a)
{
    EG_TRACE("ddi CreateDevice");
    EG_DEVICE *d = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(EG_DEVICE), EG_TAG);

    if (d == NULL) {
        return STATUS_NO_MEMORY;
    }
    d->Adapter = (EG_ADAPTER *)hAdapter;
    d->hRtDevice = a->hDevice;
    d->Process = (EG_PROCESS *)a->hKmdProcess;
    EgLog("create device, process", (ULONG_PTR)a->hKmdProcess);
    a->hDevice = d;
    EgLog("create device, flags", a->Flags.Value);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY EgDestroyDevice(HANDLE hDevice)
{
    EG_TRACE("ddi DestroyDevice");
    ExFreePoolWithTag(hDevice, EG_TAG);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY EgCreateAllocation(HANDLE hAdapter, DXGKARG_CREATEALLOCATION *a)
{
    EG_TRACE("ddi CreateAllocation");
    UINT i;

    UNREFERENCED_PARAMETER(hAdapter);
    for (i = 0; i < a->NumAllocations; i++) {
        DXGK_ALLOCATIONINFO *info = &a->pAllocationInfo[i];
        EG_ALLOCATION *al;
        ELISH_TOPAZ_ALLOC_PARSED tp;
        int tp_rc;
        SIZE_T size = 0;

        /* Phase 4: Sharky/Pure-DXVK TOPAZGPU_ALLOC_MAGIC ('TPGA') shared surface protocol */
        tp_rc = ElishParseTopazAlloc(info->pPrivateDriverData, info->PrivateDriverDataSize,
                                   EG_APERTURE_SIZE, &tp);
        if (tp_rc == 0) {
            tp_rc = ElishParseTopazAlloc(a->pPrivateDriverData, a->PrivateDriverDataSize,
                                       EG_APERTURE_SIZE, &tp);
        }
        if (tp_rc < 0) {
            EgLog("create allocation rejected (topaz invalid)", info->PrivateDriverDataSize);
            return STATUS_INVALID_PARAMETER;
        }
        if (tp_rc > 0) {
            const struct topazgpu_alloc *raw_tp =
                (info->pPrivateDriverData != NULL &&
                 info->PrivateDriverDataSize >= sizeof(struct topazgpu_alloc) &&
                 ((const struct topazgpu_alloc *)info->pPrivateDriverData)->magic == TOPAZGPU_ALLOC_MAGIC)
                ? (const struct topazgpu_alloc *)info->pPrivateDriverData
                : (const struct topazgpu_alloc *)a->pPrivateDriverData;

            al = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(EG_ALLOCATION), EG_TAG);
            if (al == NULL) {
                return STATUS_NO_MEMORY;
            }
            al->Size     = (SIZE_T)tp.size_aligned;
            al->Magic    = EG_ALLOC_MAGIC;
            al->StdType  = tp.std_type;
            al->Width    = tp.width;
            al->Height   = tp.height;
            al->Pitch    = tp.pitch;
            al->Format   = tp.format;
            al->NoCopy   = tp.no_copy ? TRUE : FALSE;
            al->Rotation = tp.rotation;
            al->IsTopaz  = TRUE;
            if (raw_tp != NULL) {
                al->Topaz = *raw_tp;
            }

            info->hAllocation = al;
            info->Alignment = 0;
            info->EvictionSegmentSet = 0;
            info->PreferredSegment.Value = 0;
            info->Flags.Value = 0;
            info->Flags.CpuVisible = 1;
            info->AllocationPriority = D3DDDI_ALLOCATIONPRIORITY_NORMAL;
            if (tp.is_sysmem) {
                info->Size = al->Size;
                info->SupportedReadSegmentSet = 0;
                info->SupportedWriteSegmentSet = 0;
                info->Flags.ExistingSysMem = 1;
                info->Flags.Cached = 1;
            } else {
                info->Size = tp.compact_vidmm ? PAGE_SIZE : al->Size;
                info->SupportedReadSegmentSet = 1u << (EG_APERTURE_ID - 1);
                info->SupportedWriteSegmentSet = 1u << (EG_APERTURE_ID - 1);
            }
            {
                static volatile LONG tlogged;
                if (InterlockedIncrement(&tlogged) <= 16) {
                    EgLog("elishgpu: topaz alloc kind/flags", ((ULONG64)tp.kind << 32) | tp.flags);
                    EgLog("elishgpu:   width x height", ((ULONG64)tp.width << 32) | tp.height);
                    EgLog("elishgpu:   bo / bytes", ((ULONG64)tp.bo << 32) | (ULONG)al->Size);
                }
            }
            continue;
        }

        if (info->pPrivateDriverData != NULL && info->PrivateDriverDataSize >= sizeof(ULONG64)) {
            size = (SIZE_T)*(const ULONG64 *)info->pPrivateDriverData;
        }
        if (size == 0 || size > EG_APERTURE_SIZE) {
            EgLog("create allocation rejected, size", size);
            return STATUS_INVALID_PARAMETER;
        }
        al = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(EG_ALLOCATION), EG_TAG);
        if (al == NULL) {
            return STATUS_NO_MEMORY;
        }
        al->Size = (size + PAGE_SIZE - 1) & ~((SIZE_T)PAGE_SIZE - 1);
        al->Magic = EG_ALLOC_MAGIC;
        // D1b: standard allocations carry their geometry (EG_STDALLOC).
        if (info->PrivateDriverDataSize >= sizeof(EG_STDALLOC) &&
            ((const EG_STDALLOC *)info->pPrivateDriverData)->Magic == EG_STDALLOC_MAGIC) {
            const EG_STDALLOC *sd = (const EG_STDALLOC *)info->pPrivateDriverData;
            al->StdType = sd->StdType;
            al->Width = sd->Width;
            al->Height = sd->Height;
            al->Pitch = sd->Pitch;
            al->Format = sd->Format;
            {
                static volatile LONG logged;
                if (InterlockedIncrement(&logged) <= 16) {
                    EgLog("disp: std allocation type", sd->StdType);
                    EgLog("disp:   width x height", ((ULONG64)sd->Width << 32) | sd->Height);
                    EgLog("disp:   pitch", sd->Pitch);
                    EgLog("disp:   bytes", al->Size);
                }
            }
        }
        al->NoCopy = FALSE;
        // D1b-4a: elishumd's runtime primaries (DWM flip chain), see elish_abi.h.
        if (info->PrivateDriverDataSize >= (UINT)FIELD_OFFSET(struct elish_primary_info, rotation) &&
            ((const struct elish_primary_info *)info->pPrivateDriverData)->magic == ELISH_PRIMARY_MAGIC) {
            const struct elish_primary_info *pi = (const struct elish_primary_info *)info->pPrivateDriverData;
            al->StdType = 0;
            al->Width = pi->width;
            al->Height = pi->height;
            al->Pitch = pi->pitch;
            al->Format = pi->format;
            al->NoCopy = (pi->flags & 1u) ? TRUE : FALSE;
            al->Rotation = (info->PrivateDriverDataSize >= sizeof(struct elish_primary_info) && pi->version >= 2 &&
                            pi->rotation >= 1 && pi->rotation <= 4) ? pi->rotation : (ULONG)D3DDDI_ROTATION_IDENTITY;
            {
                static volatile LONG plogged;
                if (InterlockedIncrement(&plogged) <= 8) {
                    EgLog("disp: umd primary, width x height", ((ULONG64)pi->width << 32) | pi->height);
                    EgLog("disp:   pitch / format", ((ULONG64)pi->pitch << 32) | pi->format);
                    EgLog("disp:   bytes / flags", ((ULONG64)al->Size << 8) | (pi->flags & 0xFFu));
                }
            }
        }
        info->hAllocation = al;
        info->Size = al->Size;
        info->Alignment = 0;
        info->SupportedReadSegmentSet = 1u << (EG_APERTURE_ID - 1);
        info->SupportedWriteSegmentSet = 1u << (EG_APERTURE_ID - 1);
        info->EvictionSegmentSet = 0;
        info->PreferredSegment.Value = 0;
        info->Flags.Value = 0;
        info->Flags.CpuVisible = 1;
        // (D1b-5c made GDI surfaces Cached; needs a CacheCoherent segment, removed in D1b-6a.  Since
        //  D1b-6 the GPU samples GDI surfaces in place anyway.)
        // (D1b-4a: there is no "primary" allocation flag for the KMD - the UMD marks a primary in
        //  D3DDDI_ALLOCATIONINFO.Flags.Primary and dxgkrnl describes it through
        //  DxgkDdiDescribeAllocation, implemented below.)
        info->AllocationPriority = D3DDDI_ALLOCATIONPRIORITY_NORMAL;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY EgDestroyAllocation(HANDLE hAdapter, const DXGKARG_DESTROYALLOCATION *a)
{
    EG_TRACE("ddi DestroyAllocation");
    UINT i;

    UNREFERENCED_PARAMETER(hAdapter);
    for (i = 0; i < a->NumAllocations; i++) {
        if (a->pAllocationList[i] != NULL) {
            ExFreePoolWithTag(a->pAllocationList[i], EG_TAG);
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY EgDescribeAllocation(HANDLE hAdapter, DXGKARG_DESCRIBEALLOCATION *a)
{
    EG_TRACE("ddi DescribeAllocation");
    UNREFERENCED_PARAMETER(hAdapter);
    // D1b-4a: dxgkrnl asks for the geometry of primaries (elishumd's flip chain, the shared
    // primary surface) before it flips to them.
    {
        const EG_ALLOCATION *al = EgAsAlloc(a->hAllocation);
        static volatile LONG dlogged;
        // elishumd's primaries and Phase 4 TOPAZGPU_ALLOC_F_PRIMARY allocations
        if (al == NULL ||
            (!al->NoCopy && !(al->IsTopaz && (al->Topaz.flags & TOPAZGPU_ALLOC_F_PRIMARY) != 0u)) ||
            al->Width == 0 || al->Height == 0) {
            if (InterlockedIncrement(&dlogged) <= 8) {
                EgLog("disp: describe allocation, no geometry", (ULONG_PTR)a->hAllocation);
            }
            return STATUS_NOT_SUPPORTED;
        }
        a->Width = al->Width;
        a->Height = al->Height;
        a->Format = (al->Format != 0) ? (D3DDDIFORMAT)al->Format : D3DDDIFMT_A8R8G8B8;
        a->MultisampleMethod.NumSamples = 0;
        a->MultisampleMethod.NumQualityLevels = 0;
        a->RefreshRate.Numerator = EG_FB_HZ;
        a->RefreshRate.Denominator = 1;
        a->PrivateDriverFormatAttribute = 0;
        a->Flags.Value = 0;
        // R9: the rotation of the mode the primary was made for (R5: IDENTITY for a rotated mode's primary
        // made dwm recreate it every ~80 ms; R8: refusing NONPREROTATED made Windows revert the mode)
        a->Rotation = (D3DDDI_ROTATION)((al->Rotation >= 1 && al->Rotation <= 4) ? al->Rotation : D3DDDI_ROTATION_IDENTITY);
        if (al->Rotation > 1 || InterlockedIncrement(&dlogged) <= 8) {
            static volatile LONG rl;
            if (al->Rotation > 1 && InterlockedIncrement(&rl) <= 40) {
                EgLog("disp: describe allocation, rotation", al->Rotation);
            }
        }
        if (InterlockedIncrement(&dlogged) <= 8) {
            EgLog("disp: describe allocation, width x height", ((ULONG64)al->Width << 32) | al->Height);
            EgLog("disp:   format / nocopy", ((ULONG64)a->Format << 32) | al->NoCopy);
        }
        return STATUS_SUCCESS;
    }
}

static NTSTATUS APIENTRY EgGetStandardAllocationDriverData(HANDLE hAdapter,
                                                           DXGKARG_GETSTANDARDALLOCATIONDRIVERDATA *a)
{
    EG_TRACE("ddi GetStandardAllocationDriverData");
    EG_ADAPTER *ad = (EG_ADAPTER *)hAdapter;
    EG_STDALLOC sd;
    UINT w = 0, h = 0, pitch = 0, fmt = D3DDDIFMT_A8R8G8B8;

    // D1b: only a display adapter has standard allocations (render only: unchanged).
    if (ad == NULL || !ad->Display) {
        return STATUS_NOT_SUPPORTED;
    }
    switch (a->StandardAllocationType) {
    case D3DKMDT_STANDARDALLOCATION_SHAREDPRIMARYSURFACE:
        w = a->pCreateSharedPrimarySurfaceData->Width;
        h = a->pCreateSharedPrimarySurfaceData->Height;
        fmt = a->pCreateSharedPrimarySurfaceData->Format;
        pitch = w * 4u;
        break;
    case D3DKMDT_STANDARDALLOCATION_SHADOWSURFACE:
        w = a->pCreateShadowSurfaceData->Width;
        h = a->pCreateShadowSurfaceData->Height;
        fmt = a->pCreateShadowSurfaceData->Format;
        pitch = w * 4u;
        a->pCreateShadowSurfaceData->Pitch = pitch;
        break;
    case D3DKMDT_STANDARDALLOCATION_STAGINGSURFACE:
        w = a->pCreateStagingSurfaceData->Width;
        h = a->pCreateStagingSurfaceData->Height;
        pitch = w * 4u;
        a->pCreateStagingSurfaceData->Pitch = pitch;
        break;
    case D3DKMDT_STANDARDALLOCATION_GDISURFACE:
        w = a->pCreateGdiSurfaceData->Width;
        h = a->pCreateGdiSurfaceData->Height;
        fmt = a->pCreateGdiSurfaceData->Format;
        pitch = (w * 4u + 255u) & ~255u;
        // D1b-6f: cross-adapter GDI surfaces (apps refused by the UMD gate render on another
        // adapter - WARP - and share their window content with dwm through these) are written by
        // that adapter with D3DKMT_CROSS_ADAPTER_RESOURCE_PITCH_ALIGNMENT (128 B) and 4-row height
        // alignment.  Our 256 B pitch made every row of e.g. 849 / 973 / 1502 / 1626 wide windows
        // 128 B (32 px) off: the diagonally sheared Settings window of D1b-6c..6e.
        if (a->pCreateGdiSurfaceData->Type == D3DKMDT_GDISURFACE_TEXTURE_CROSSADAPTER ||
            a->pCreateGdiSurfaceData->Type == D3DKMDT_GDISURFACE_TEXTURE_CPUVISIBLE_CROSSADAPTER) {
            pitch = (w * 4u + 127u) & ~127u;
            h = (h + 3u) & ~3u;
        }
        a->pCreateGdiSurfaceData->Pitch = pitch;
        {
            static volatile LONG gdiLogged;
            if (InterlockedIncrement(&gdiLogged) <= 40) {
                EgLog("disp: gdi surface type", a->pCreateGdiSurfaceData->Type);
                EgLog("disp:   width / pitch", ((ULONG64)w << 32) | pitch);
            }
        }
        break;
    default:
        EgLog("disp: std allocation type not supported", a->StandardAllocationType);
        return STATUS_NOT_SUPPORTED;
    }
    if (w == 0 || h == 0) {
        w = (w == 0) ? 1u : w;
        h = (h == 0) ? 1u : h;
        pitch = (pitch == 0) ? w * 4u : pitch;
    }
    RtlZeroMemory(&sd, sizeof(sd));
    if (a->StandardAllocationType == D3DKMDT_STANDARDALLOCATION_GDISURFACE) {
        // Keep the CPU-visible GDI staging allocation 16-row/page aligned with one
        // conservative guard page. Elish uses Lock2 + staging copy; ESTD-ZC is disabled.
        ULONG h_pad = (h + 15u) & ~15u;
        sd.Size = (((ULONG64)pitch * h_pad + PAGE_SIZE - 1u) & ~((ULONG64)PAGE_SIZE - 1u)) + PAGE_SIZE;
    } else {
        sd.Size = (ULONG64)pitch * h;
    }
    sd.Magic = EG_STDALLOC_MAGIC;
    sd.StdType = a->StandardAllocationType;
    sd.Width = w;
    sd.Height = h;
    sd.Pitch = pitch;
    sd.Format = fmt;
    if (a->pAllocationPrivateDriverData != NULL) {
        RtlCopyMemory(a->pAllocationPrivateDriverData, &sd, sizeof(sd));
    }
    a->AllocationPrivateDriverDataSize = sizeof(sd);
    a->ResourcePrivateDriverDataSize = 0;
    {
        static volatile LONG logged;
        if (InterlockedIncrement(&logged) <= 16) {
            EgLog("disp: std allocation data, type", a->StandardAllocationType);
            EgLog("disp:   bytes", sd.Size);
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY EgOpenAllocation(HANDLE hDevice, const DXGKARG_OPENALLOCATION *a)
{
    EG_TRACE("ddi OpenAllocation");
    UINT i;

    EG_DEVICE *dev = (EG_DEVICE *)hDevice;
    for (i = 0; i < a->NumAllocations; i++) {
        // D1b-3a: the device-specific handle is our EG_ALLOCATION (DxgkDdiPresent's allocation
        // list hands it back for the blt source / destination).  Before: any non-NULL value.
        PVOID al = NULL;
        if (dev != NULL && dev->Adapter != NULL && dev->Adapter->Dxgk.DxgkCbGetHandleData != NULL) {
            DXGKARGCB_GETHANDLEDATA gh;
            RtlZeroMemory(&gh, sizeof(gh));
            gh.hObject = a->pOpenAllocation[i].hAllocation;
            gh.Type = DXGK_HANDLE_ALLOCATION;
            al = dev->Adapter->Dxgk.DxgkCbGetHandleData(&gh);
        }
        a->pOpenAllocation[i].hDeviceSpecificAllocation =
            (al != NULL) ? (HANDLE)al : (HANDLE)(ULONG_PTR)(a->pOpenAllocation[i].hAllocation | 0x80000000u);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY EgCloseAllocation(HANDLE hDevice, const DXGKARG_CLOSEALLOCATION *a)
{
    EG_TRACE("ddi CloseAllocation");
    UNREFERENCED_PARAMETER(hDevice);
    UNREFERENCED_PARAMETER(a);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY EgCreateContext(HANDLE hDevice, DXGKARG_CREATECONTEXT *a)
{
    EG_TRACE("ddi CreateContext");
    EG_CONTEXT *c = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(EG_CONTEXT), EG_TAG);

    if (c == NULL) {
        return STATUS_NO_MEMORY;
    }
    c->Device = (EG_DEVICE *)hDevice;
    c->Node = a->NodeOrdinal;
    c->Flags = a->Flags;
    RtlZeroMemory(&a->ContextInfo, sizeof(a->ContextInfo));
    a->ContextInfo.DmaBufferSize = EG_DMA_BUF_SIZE;
    a->ContextInfo.DmaBufferSegmentSet = 1u << (EG_APERTURE_ID - 1);
    a->ContextInfo.DmaBufferPrivateDataSize = sizeof(struct elish_submit);   // W3: IB list
    if (a->Flags.SystemContext || a->Flags.VirtualAddressing) {
        a->ContextInfo.AllocationListSize = 0;
        a->ContextInfo.PatchLocationListSize = 0;
    } else {
        a->ContextInfo.AllocationListSize = 64;
        a->ContextInfo.PatchLocationListSize = 256;
    }
    a->ContextInfo.Caps.NoPatchingRequired = 1;
    a->hContext = c;
    EgLog("create context, flags", a->Flags.Value);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY EgDestroyContext(HANDLE hContext)
{
    EG_TRACE("ddi DestroyContext");
    ExFreePoolWithTag(hContext, EG_TAG);
    return STATUS_SUCCESS;
}

// ---- scheduling ------------------------------------------------------------------------
static NTSTATUS APIENTRY EgPatch(HANDLE hAdapter, const DXGKARG_PATCH *a)
{
    EG_TRACE("ddi Patch");
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(a);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY EgSubmitCommand(HANDLE hAdapter, const DXGKARG_SUBMITCOMMAND *a)
{
    EG_SUBMIT s;

    RtlZeroMemory(&s, sizeof(s));
    s.Fence = a->SubmissionFenceId;
    EgQueueSubmit((EG_ADAPTER *)hAdapter, &s);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY EgSubmitCommandVirtual(HANDLE hAdapter, const DXGKARG_SUBMITCOMMANDVIRTUAL *a)
{
    EG_CONTEXT *c = (EG_CONTEXT *)a->hContext;
    EG_PROCESS *p = (c != NULL && c->Device != NULL) ? c->Device->Process : NULL;
    EG_SUBMIT s;

    RtlZeroMemory(&s, sizeof(s));
    s.Fence = a->SubmissionFenceId;
    s.Virtual = TRUE;
    s.Va = a->DmaBufferVirtualAddress;
    s.Size = a->DmaBufferSize;
    // W3: an IB list from turnip (elish_abi.h).  Copied: dxgkrnl's private data buffer is
    // not ours after this call returns.
    if (a->pDmaBufferPrivateData != NULL &&
        (SIZE_T)a->DmaBufferPrivateDataSize >= FIELD_OFFSET(struct elish_submit, ibs)) {
        const struct elish_submit *in = (const struct elish_submit *)a->pDmaBufferPrivateData;
        if (in->magic == ELISH_SUBMIT_MAGIC && in->count > 0 && in->count <= ELISH_SUBMIT_MAX_IBS &&
            (SIZE_T)a->DmaBufferPrivateDataSize >= FIELD_OFFSET(struct elish_submit, ibs) +
                                                   in->count * sizeof(struct elish_ib)) {
            s.Ibs = ExAllocatePool2(POOL_FLAG_NON_PAGED, in->count * sizeof(struct elish_ib), EG_TAG);
            if (s.Ibs != NULL) {
                RtlCopyMemory(s.Ibs, in->ibs, in->count * sizeof(struct elish_ib));
                s.IbCount = in->count;
            }
        }
    }
    if (p != NULL && p->RootBad == 0 && (p->Root[1] | p->Root[2] | p->Root[3]) != 0) {
        s.Root[1] = p->Root[1];
        s.Root[2] = p->Root[2];
        s.Root[3] = p->Root[3];
        s.RootOk = TRUE;
    }
    EgQueueSubmit((EG_ADAPTER *)hAdapter, &s);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY EgPreemptCommand(HANDLE hAdapter, const DXGKARG_PREEMPTCOMMAND *a)
{
    EG_TRACE("ddi PreemptCommand");
    EG_ADAPTER *ad = (EG_ADAPTER *)hAdapter;

    InterlockedExchange(&ad->PendingPreemptFence, (LONG)a->PreemptionFenceId);
    KeSetEvent(&ad->WorkEvent, 0, FALSE);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY EgCancelCommand(HANDLE hAdapter, const DXGKARG_CANCELCOMMAND *a)
{
    EG_TRACE("ddi CancelCommand");
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(a);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY EgBuildPagingBuffer(HANDLE hAdapter, DXGKARG_BUILDPAGINGBUFFER *a)
{
    EG_ADAPTER *ad = (EG_ADAPTER *)hAdapter;
    LONG n = InterlockedIncrement(&ad->PagingOps);

    if (n <= 64) {
        EgLog("paging op", a->Operation);
        EgLogFlushNow();
    }
    switch (a->Operation) {
    case DXGK_OPERATION_UPDATE_PAGE_TABLE: {
        const DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE *u = &a->UpdatePageTable;
        ULONG64 *table = (ULONG64 *)u->PageTableAddress.CpuVirtual;
        UINT i;

        if (u->UpdateMode != DXGK_PAGETABLEUPDATE_CPU_VIRTUAL || table == NULL ||
            u->pPageTableEntries == NULL) {
            EgLog("update page table: unexpected mode", u->UpdateMode);
            return STATUS_SUCCESS;
        }
        for (i = 0; i < u->NumPageTableEntries && u->StartIndex + i < 512u; i++) {
            const DXGK_PTE *p = &u->pPageTableEntries[u->Flags.Repeat ? 0 : i];
            ULONG64 e = EgEncodePte(ad, p, u->PageTableLevel);
            UINT index = u->StartIndex + i;

            table[index] = e;
            // W2b: the root level is also kept per process, for the hardware's level 1 table.
            if (u->PageTableLevel == EG_LEVELS - 1u && u->hProcess != NULL) {
                EG_PROCESS *proc = (EG_PROCESS *)u->hProcess;
                if (index >= 1 && index <= 3) {
                    proc->Root[index] = e;
                    if (e == 0 && p->Valid) {
                        InterlockedExchange(&proc->RootBad, 1);
                    }
                } else if (p->Valid) {
                    EgLog("root entry outside 1-4 GB, index", index);
                }
            }
        }
        // W2b7: clean the written entries to DRAM for the SMMU's table walk.
        if (i > 0) {
            KeMemoryBarrier();
            KeInvalidateRangeAllCaches(&table[u->StartIndex], i * (ULONG)sizeof(ULONG64));
            InterlockedIncrement(&ad->Hw.PagingGen);
        }
        if (u->PageTableLevel == 0) {
            g_LeafVaBase = u->FirstPteVirtualAddress - (ULONG64)u->StartIndex * PAGE_SIZE;
            g_LeafCpu = table;
        }
        if (n <= 64) {
            EgLog("  level", u->PageTableLevel);
            EgLog("  start index", u->StartIndex);
            EgLog("  entries", u->NumPageTableEntries);
            EgLog("  process", (ULONG_PTR)u->hProcess);
            EgLog("  first pte va", u->FirstPteVirtualAddress);
            EgLog("  first entry written", i > 0 ? table[u->StartIndex] : 0);
            EgLog("  table cpu va", (ULONG_PTR)table);
        }
        return STATUS_SUCCESS;
    }
    case DXGK_OPERATION_MAP_APERTURE_SEGMENT: {
        PPFN_NUMBER pfn;
        SIZE_T i;

        if (InterlockedIncrement(&ad->MapLogged) <= 24) {
            EgLog("map aperture, offset pages", a->MapApertureSegment.OffsetInPages);
            EgLog("  pages", a->MapApertureSegment.NumberOfPages);
            EgLog("  mdl offset", a->MapApertureSegment.MdlOffset);
            EgLog("  mdl", (ULONG_PTR)a->MapApertureSegment.pMdl);
        }
        if (g_Aperture == NULL || a->MapApertureSegment.pMdl == NULL ||
            a->MapApertureSegment.OffsetInPages + a->MapApertureSegment.NumberOfPages > EG_APERTURE_PAGES) {
            return STATUS_SUCCESS;
        }
        pfn = MmGetMdlPfnArray(a->MapApertureSegment.pMdl);
        for (i = 0; i < a->MapApertureSegment.NumberOfPages; i++) {
            g_Aperture[a->MapApertureSegment.OffsetInPages + i] =
                (ULONG)pfn[a->MapApertureSegment.MdlOffset + i];
        }
        // D1b-3a: remember where this allocation lives (for DxgkDdiPresent blts)
        {
            EG_ALLOCATION *mal = EgAsAlloc(a->MapApertureSegment.hAllocation);
            if (mal != NULL && a->MapApertureSegment.OffsetInPages >= a->MapApertureSegment.MdlOffset) {
                mal->ApBase = (ULONG)(a->MapApertureSegment.OffsetInPages - a->MapApertureSegment.MdlOffset);
                InterlockedExchange(&mal->ApMapped, 1);
            }
        }
        if (ad->MapLogged <= 24) {
            EgLog("  first frame", pfn[a->MapApertureSegment.MdlOffset]);
        }
        return STATUS_SUCCESS;
    }
    case DXGK_OPERATION_UNMAP_APERTURE_SEGMENT: {
        SIZE_T i;

        if (g_Aperture != NULL &&
            a->UnmapApertureSegment.OffsetInPages + a->UnmapApertureSegment.NumberOfPages <= EG_APERTURE_PAGES) {
            for (i = 0; i < a->UnmapApertureSegment.NumberOfPages; i++) {
                g_Aperture[a->UnmapApertureSegment.OffsetInPages + i] = 0;
            }
        }
        {
            EG_ALLOCATION *ual = EgAsAlloc(a->UnmapApertureSegment.hAllocation);
            if (ual != NULL) {
                InterlockedExchange(&ual->ApMapped, 0);
            }
        }
        return STATUS_SUCCESS;
    }
    case DXGK_OPERATION_FLUSH_TLB:
    case DXGK_OPERATION_NOTIFY_RESIDENCY:
    case DXGK_OPERATION_DISCARD_CONTENT:
    case DXGK_OPERATION_INIT_CONTEXT_RESOURCE:
    case DXGK_OPERATION_UPDATE_CONTEXT_ALLOCATION:
        return STATUS_SUCCESS;
    default:
        // TRANSFER/FILL/VIRTUAL_*/COPY_PAGE_TABLE_ENTRIES: W1 has no real memory traffic yet.
        EgLog("paging op not executed", a->Operation);
        return STATUS_SUCCESS;
    }
}

static NTSTATUS APIENTRY EgRender(HANDLE hContext, DXGKARG_RENDER *a)
{
    EG_TRACE("ddi Render");
    UNREFERENCED_PARAMETER(hContext);
    UNREFERENCED_PARAMETER(a);
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS APIENTRY EgPresent(HANDLE hContext, DXGKARG_PRESENT *a)
{
    EG_TRACE("ddi Present");
    UNREFERENCED_PARAMETER(hContext);
    // D1b: not implemented yet (blts go through flips/CPU copies); log what dxgkrnl asks for.
    {
        static volatile LONG logged;
        if (InterlockedIncrement(&logged) <= 16) {
            EgLog("disp: present (not supported), flags", a->Flags.Value);
            EgLog("disp:   src rect right/bottom", ((ULONG64)a->SrcRect.right << 32) | (ULONG)a->SrcRect.bottom);
            EgLog("disp:   sub rects", a->SubRectCnt);
            // D1b-2a: where the blt source / destination live (GpuMmu: pAllocationInfo).
            EgLog("disp:   dma size", a->DmaSize);
            EgLog("disp:   src / dst allocations", ((ULONG64)a->NumSrcAllocations << 32) | a->NumDstAllocations);
            if (a->pAllocationInfo != NULL) {
                UINT k;
                // never past NumSrc + NumDst entries (an overread here would bugcheck)
                for (k = 0; k < 3 && k < a->NumSrcAllocations + a->NumDstAllocations; k++) {
                    const DXGK_PRESENTALLOCATIONINFO *pi = &a->pAllocationInfo[k];
                    EgLog("disp:   alloc info index", k);
                    EgLog("disp:     device allocation", (ULONG_PTR)pi->hDeviceSpecificAllocation);
                    EgLog("disp:     gpu va", pi->AllocationVirtualAddress);
                    EgLog("disp:     segment", pi->SegmentId);
                    EgLog("disp:     physical", (ULONG64)pi->PhysicalAddress.QuadPart);
                }
            }
        }
    }

    // D1b-3a: a Blt whose destination is the shared primary = CPU copy of the source's aperture
    // pages into the framebuffer (the D1b-2g run: 8 full-screen blts while DWM was down, all
    // refused -> black screen).  No GPU commands: the DMA buffer stays empty and the submission
    // only signals its fence (EgSubmitCommand).  Anything else is still NOT_SUPPORTED.
    {
        EG_CONTEXT *ctx = (EG_CONTEXT *)hContext;
        EG_ADAPTER *ad = (ctx != NULL && ctx->Device != NULL) ? ctx->Device->Adapter : NULL;
        EG_ALLOCATION *src = NULL, *dst = NULL;
        UINT srcSeg = 0;
        LONGLONG srcPhys = 0, addr = -1;
        ULONG pitch, n, k, done = 0;
        static volatile LONG blogged;
        BOOLEAN talk;

        // D1b-4a: a flip handed to DdiPresent (FlipOnVSyncMmIo drivers normally only see
        // SetVidPnSourceAddress): nothing to put in the DMA buffer, dxgkrnl programs the flip.
        // D1b-6m: an app's flip-model present redirected to DWM (apps may now run on the Adreno):
        // DWM composes the buffer itself, nothing for us to copy or flip.
        if (a->Flags.RedirectedFlip) {
            static volatile LONG rlogged;
            g_ElishMsmState.present_serial++;
            if (InterlockedIncrement(&rlogged) <= 8) {
                EgLog("disp: present redirected flip accepted (empty dma), flags", a->Flags.Value);
            }
            return STATUS_SUCCESS;
        }
        if (a->Flags.Flip && ad != NULL && ad->Display) {
            static volatile LONG flogged;
            g_ElishMsmState.present_serial++;
            if (InterlockedIncrement(&flogged) <= 8) {
                EgLog("disp: present flip accepted (empty dma), flags", a->Flags.Value);
            }
            return STATUS_SUCCESS;
        }
        if (ElishPresentShouldAccept(0, 0, a->Flags.Blt ? 1u : 0u, a->NumSrcAllocations, a->NumDstAllocations, (ad != NULL && ad->Display) ? 1u : 0u)) {
            static volatile LONG dclogged;
            g_ElishMsmState.present_serial++;
            if (InterlockedIncrement(&dclogged) <= 8) {
                EgLog("elishgpu: present dcomp zero-copy blt accepted, flags", a->Flags.Value);
            }
            return STATUS_SUCCESS;
        }
        if (!a->Flags.Blt || ad == NULL || !ad->Display || ad->Fb == NULL) {
            return STATUS_NOT_SUPPORTED;
        }
        if (a->NumSrcAllocations + a->NumDstAllocations > 0) {
            if (a->pAllocationInfo == NULL || a->NumSrcAllocations == 0 || a->NumDstAllocations == 0) {
                return STATUS_NOT_SUPPORTED;
            }
            src = EgAsAlloc(a->pAllocationInfo[0].hDeviceSpecificAllocation);
            dst = EgAsAlloc(a->pAllocationInfo[a->NumSrcAllocations].hDeviceSpecificAllocation);
            srcSeg = a->pAllocationInfo[0].SegmentId;
            srcPhys = a->pAllocationInfo[0].PhysicalAddress.QuadPart;
        } else {
            if (a->pAllocationList == NULL) {
                return STATUS_NOT_SUPPORTED;
            }
            src = EgAsAlloc(a->pAllocationList[DXGK_PRESENT_SOURCE_INDEX].hDeviceSpecificAllocation);
            dst = EgAsAlloc(a->pAllocationList[DXGK_PRESENT_DESTINATION_INDEX].hDeviceSpecificAllocation);
            srcSeg = a->pAllocationList[DXGK_PRESENT_SOURCE_INDEX].SegmentId;
            srcPhys = a->pAllocationList[DXGK_PRESENT_SOURCE_INDEX].PhysicalAddress.QuadPart;
        }
        talk = InterlockedIncrement(&blogged) <= 8;
        if (talk) {
            EgLog("disp: blt src allocation", (ULONG_PTR)src);
            EgLog("disp:   src std type / mapped", src != NULL ? ((ULONG64)src->StdType << 32) | (ULONG)src->ApMapped : 0xFFFFFFFFull);
            EgLog("disp:   src list segment / physical", ((ULONG64)srcSeg << 48) | (ULONG64)srcPhys);
            EgLog("disp:   dst allocation", (ULONG_PTR)dst);
            EgLog("disp:   dst std type", dst != NULL ? dst->StdType : 0xFFFFFFFFu);
        }
        if (src == NULL || dst == NULL || dst->StdType != D3DKMDT_STANDARDALLOCATION_SHAREDPRIMARYSURFACE) {
            return STATUS_NOT_SUPPORTED;
        }
        /*
         * f681 (2026-12-21): the "blt to shared primary" that dxgkrnl hands us after the
         * compositor's own present is a frame we have ALREADY put into the framebuffer:
         * the DWM swap chain is rendered by our own UMD, which does the full-screen GPU
         * copy into the FB and then flips the DPU onto it (the EFLP escape).  The
         * allocation carries NoCopy, exactly like the primary does.
         *
         * Copying it a second time was not just wasted work: the old code called
         * EgFbFront0() first, which forced the DPU back to buffer 0 and then waited two
         * frame times (2 x 20 ms) for the flip to latch - and that flip also overwrote
         * the buffer the UMD had just programmed.  Measured on the 6 GB unit:
         *   EFLP requests  ~85 /s   (the real frames)
         *   DPU flips     ~250 /s   (85 real + 165 bogus ones from EgFbFront0)
         * i.e. 41 ms of stall per bogus flip, and the image was torn apart because the
         * DPU was pointed at a different buffer than the one being written.
         *
         * So: accept the present, do not touch the DPU, do not copy.
         */
        if (src->NoCopy) {
            static volatile LONG nclogged;
            g_ElishMsmState.present_serial++;
            if (InterlockedIncrement(&nclogged) <= 8) {
                EgLog("disp: present accepted without copy (UMD already in FB), flags", a->Flags.Value);
            }
            return STATUS_SUCCESS;
        }
        if (src->ApMapped) {
            addr = (LONGLONG)src->ApBase << PAGE_SHIFT;
        } else if (srcSeg == EG_APERTURE_ID && srcPhys > 0) {
            addr = srcPhys;
        }
        if (addr < 0) {
            if (talk) {
                EgLog("disp:   blt source not in the aperture", srcSeg);
            }
            return STATUS_NOT_SUPPORTED;
        }
        pitch = src->Pitch ? src->Pitch : (src->Width ? src->Width * 4u : EG_FB_PITCH);
        EgFbFront0();                       // D1b-6b: the blt writes buffer 0
        n = a->SubRectCnt;
        for (k = 0; k < (n ? n : 1); k++) {
            RECT r = n ? a->pDstSubRects[k] : a->DstRect;
            LONG sx = r.left + (a->SrcRect.left - a->DstRect.left);
            LONG sy = r.top + (a->SrcRect.top - a->DstRect.top);
            if (r.left < 0 || r.top < 0 || sx < 0 || sy < 0 || r.right <= r.left || r.bottom <= r.top) {
                continue;
            }
            if (EgApertureToFb(ad, addr, pitch, src->Size, (ULONG)sx, (ULONG)sy, (ULONG)r.left, (ULONG)r.top,
                               (ULONG)(r.right - r.left), (ULONG)(r.bottom - r.top),
                               FALSE /* D1b-6a: no Cached allocations any more */)) {
                done++;
            }
        }
        if (talk) {
            EgLog("disp:   blt aperture offset", (ULONG64)addr);
            EgLog("disp:   blt pitch", pitch);
            EgLog("disp:   blt rects copied", ((ULONG64)done << 32) | (n ? n : 1));
        }
        InterlockedIncrement(&ad->Copies);
        return STATUS_SUCCESS;
    }
}

static NTSTATUS APIENTRY EgResetFromTimeout(HANDLE hAdapter)
{
    EG_TRACE("ddi ResetFromTimeout");
    EG_ADAPTER *a = (EG_ADAPTER *)hAdapter;
    LONG tdr = InterlockedIncrement(&a->TdrCount);

    EgLog("reset from timeout", a->LastSubmittedFence);
    EgLog("  last completed", a->LastCompletedFence);
    EgLog("  tdr count", (ULONG)tdr);
    a->LastCompletedFence = a->LastSubmittedFence;
    InterlockedIncrement(&a->Epoch);        // W2b3: the worker drops its queue
    if (tdr <= 3 && a->Hw.Gpu != NULL) {
        a->Hw.Wptr = EgGpuRead(&a->Hw, EG_CP_RB_WPTR);
        InterlockedIncrement(&a->TdrRecovered);
        EgLog("  tdr soft recovery ok", (ULONG)a->TdrRecovered);
    } else {
        a->Hw.Broken = TRUE;                // repeated hangs: fail-safe off
    }
    KeSetEvent(&a->WorkEvent, 0, FALSE);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY EgRestartFromTimeout(HANDLE hAdapter)
{
    EG_TRACE("ddi RestartFromTimeout");
    EG_ADAPTER *a = (EG_ADAPTER *)hAdapter;
    if (a != NULL && !a->Hw.Broken) {
        GmuDcvsNotifySubmit();
    }
    return STATUS_SUCCESS;
}

static NTSTATUS EgScanPos(EG_ADAPTER *ad, struct elish_escape_scanpos *q)
{
    static volatile LONG logged;
    LARGE_INTEGER f, now;
    ULONG line, frame;
    BOOLEAN talk;

    if (ad == NULL || !ad->Display || ad->SystemDisplay != 0 || !g_DisplayEnable ||
        KeGetCurrentIrql() != PASSIVE_LEVEL || !EgIntf1Init()) {
        return STATUS_NOT_SUPPORTED;
    }
    talk = InterlockedIncrement(&logged) <= 4;
    EgIntf1ReadPos(&frame, &line);
    now = KeQueryPerformanceCounter(&f);
    q->version = 1;
    q->line = line;
    q->frame = frame;
    q->vtotal = g_Intf1Vtotal;
    q->htotal = g_Intf1Htotal;
    q->v_active_start = g_Intf1Vstart;
    q->v_active_end = g_Intf1Vend;
    q->qpc = (unsigned long long)now.QuadPart;
    q->qpc_freq = (unsigned long long)f.QuadPart;
    if (talk) {
        EgLog("scan: line / frame", ((ULONG64)line << 32) | frame);
        EgLogFlushNow();
    }
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY EgEscape(HANDLE hAdapter, const DXGKARG_ESCAPE *a)
{
    if (a != NULL && a->pPrivateDriverData != NULL && a->PrivateDriverDataSize >= 24u && ((const ULONG *)a->pPrivateDriverData)[0] == 0x44435653u) {
        ULONG *out = (ULONG *)a->pPrivateDriverData;
        EG_ADAPTER *ad = (EG_ADAPTER *)hAdapter;
        GmuDcvsGetStats(&out[1], &out[2], &out[3], &out[4], &out[5]);
        if (a->PrivateDriverDataSize >= 40u) {
            GmuDcvsGetPowerStats(&out[6], &out[7], &out[8], &out[9]);
        }
        if (a->PrivateDriverDataSize >= 48u && ad != NULL) {
            out[10] = (ULONG)ad->TdrCount;
            out[11] = (ULONG)ad->TdrRecovered;
        }
        return STATUS_SUCCESS;
    }
    if (a != NULL && a->pPrivateDriverData != NULL &&
        a->PrivateDriverDataSize >= sizeof(struct topazgpu_escape) &&
        ((const struct topazgpu_escape *)a->pPrivateDriverData)->magic == TOPAZGPU_ESC_MAGIC) {
        KLOCK_QUEUE_HANDLE lh;
        LARGE_INTEGER now = KeQueryPerformanceCounter(NULL);
        KeAcquireInStackQueuedSpinLock(&g_ElishMsmLock, &lh);
        ElishMsmHandleEscape(&g_ElishMsmState, (struct topazgpu_escape *)a->pPrivateDriverData, (ULONG64)now.QuadPart);
        KeReleaseInStackQueuedSpinLock(&lh);
        return STATUS_SUCCESS;
    }

    EG_TRACE("ddi Escape");
    // D1b: user-mode log lines (struct elish_escape_log).  Each message gets its own slot (the
    // log keeps the tag pointer); after 96 messages the rest are dropped.
    static CHAR msgs[96][128];
    static volatile LONG next;
    const struct elish_escape_log *m = (const struct elish_escape_log *)a->pPrivateDriverData;
    LONG n;
    ULONG i;

    // D1b-3e: a frame from the calling process (elishumd's Present of DWM's window-less swap chain)
    if (a->pPrivateDriverData != NULL && a->PrivateDriverDataSize >= sizeof(struct elish_escape_present) &&
        ((const struct elish_escape_present *)a->pPrivateDriverData)->magic == ELISH_ESCAPE_PRESENT_MAGIC) {
        const struct elish_escape_present *p = (const struct elish_escape_present *)a->pPrivateDriverData;
        EG_ADAPTER *ad = (EG_ADAPTER *)hAdapter;
        static volatile LONG plogged;
        const ULONG rot = (ad != NULL) ? EgRotFor(ad, p->width) : (ULONG)D3DKMDT_VPPR_IDENTITY;   // R1
        const ULONG ws = EgRotSwaps(rot) ? EG_FB_H : EG_FB_W;
        const ULONG hs = EgRotSwaps(rot) ? EG_FB_W : EG_FB_H;
        ULONG w = p->width < ws ? p->width : ws;
        ULONG h = p->height < hs ? p->height : hs;
        ULONG y, x;
        NTSTATUS st = STATUS_SUCCESS;
        static volatile LONG lastRot = D3DKMDT_VPPR_IDENTITY;
        BOOLEAN talk = InterlockedIncrement(&plogged) <= 6;
        if (InterlockedExchange(&lastRot, (LONG)rot) != (LONG)rot) {
            talk = TRUE;                    // R1: log the first frame after every rotation change
        }

        if (ad == NULL || !ad->Display || ad->Fb == NULL || ad->SystemDisplay != 0 || w == 0 || h == 0 ||
            p->pitch < w * 4u || p->pixels == 0 || KeGetCurrentIrql() != PASSIVE_LEVEL) {
            if (talk) {
                EgLog("disp: escape present refused, width", p->width);
            }
            return STATUS_INVALID_PARAMETER;
        }
        // D1b-4k: flags bit 1 = copy only rows [reserved, height) (rows the UMD saw change);
        // the rows below `reserved` are not mapped by the UMD and must not be touched.
        ULONG y0 = (p->flags & ELISH_ESCAPE_PRESENT_ROWS) ? p->reserved : 0;
        if (y0 >= h) {
            return STATUS_SUCCESS;
        }
        EgFbFront0();                       // D1b-6b: CPU frames go to buffer 0
        __try {
            const UCHAR *src = (const UCHAR *)(ULONG_PTR)p->pixels;
            ProbeForRead((PVOID)(src + (SIZE_T)y0 * p->pitch),
                         (SIZE_T)p->pitch * (h - 1 - y0) + (SIZE_T)w * 4u, 1);
            if (rot != D3DKMDT_VPPR_IDENTITY) {
                EgRotCopy(ad, rot, src + (SIZE_T)y0 * p->pitch, p->pitch, 0, y0, w, h - y0, (p->flags & 1u) != 0);
            }
            for (y = y0; y < h && ad->SystemDisplay == 0 && rot == D3DKMDT_VPPR_IDENTITY; y++) {
                PUCHAR dst = (PUCHAR)ad->Fb + (SIZE_T)y * EG_FB_PITCH;
                const UCHAR *row = src + (SIZE_T)y * p->pitch;
                if (p->flags & 1u) {
                    // RGBA source -> BGRX framebuffer
                    for (x = 0; x < w; x++) {
                        ULONG v = ((const ULONG UNALIGNED *)row)[x];
                        ((ULONG *)dst)[x] = (v & 0xFF00FF00u) | ((v & 0xFFu) << 16) | ((v >> 16) & 0xFFu);
                    }
                } else {
                    RtlCopyMemory(dst, row, (SIZE_T)w * 4u);
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            st = GetExceptionCode();
        }
        InterlockedIncrement(&ad->Copies);
        if (talk) {
            EgLog("disp: escape present, width x height", ((ULONG64)p->width << 32) | p->height);
            EgLog("disp:   pitch / flags", ((ULONG64)p->pitch << 32) | p->flags);
            EgLog("disp:   rotation used", rot);
            EgLog("disp:   status", (ULONG)st);
            EgLogFlushNow();
        }
        return NT_SUCCESS(st) ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
    }

    // D1b-5b: compare framebuffer rows with the caller's copy of the frame (diagnostics).
    if (a->pPrivateDriverData != NULL && a->PrivateDriverDataSize >= sizeof(struct elish_escape_fbcheck) &&
        ((const struct elish_escape_fbcheck *)a->pPrivateDriverData)->magic == ELISH_ESCAPE_FBCHECK_MAGIC) {
        struct elish_escape_fbcheck *c = (struct elish_escape_fbcheck *)a->pPrivateDriverData;
        EG_ADAPTER *ad = (EG_ADAPTER *)hAdapter;
        ULONG r, x, nrows = c->nrows < 32 ? c->nrows : 32;
        NTSTATUS st = STATUS_SUCCESS;

        if (ad == NULL || ad->Fb == NULL || c->pixels == 0 || c->pitch < EG_FB_W * 4u ||
            KeGetCurrentIrql() != PASSIVE_LEVEL || g_FbFront != 0 /* D1b-6b: buffer 0 not shown */) {
            return STATUS_INVALID_PARAMETER;
        }
        c->mismatches = c->bad_rows = 0;
        c->first_y = c->first_x = c->fb_value = c->src_value = 0;
        __try {
            for (r = 0; r < nrows; r++) {
                ULONG y = c->rows[r];
                const ULONG *src;
                const volatile ULONG *fb;
                BOOLEAN bad = FALSE;
                if (y >= EG_FB_H) {
                    continue;
                }
                src = (const ULONG *)(ULONG_PTR)(c->pixels + (ULONG64)y * c->pitch);
                ProbeForRead((PVOID)src, EG_FB_W * 4u, 1);
                fb = (const volatile ULONG *)(ad->Fb + (SIZE_T)y * EG_FB_PITCH);
                for (x = 0; x < EG_FB_W; x++) {
                    ULONG s = src[x], f = fb[x];
                    if (c->flags & 1u) {
                        s = (s & 0x0000FF00u) | ((s & 0xFFu) << 16) | ((s >> 16) & 0xFFu);
                    }
                    if (((s ^ f) & 0x00FFFFFFu) != 0) {
                        if (c->mismatches == 0) {
                            c->first_y = y;
                            c->first_x = x;
                            c->fb_value = f;
                            c->src_value = src[x];
                        }
                        c->mismatches++;
                        bad = TRUE;
                    }
                }
                if (bad) {
                    c->bad_rows++;
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            st = GetExceptionCode();
        }
        return NT_SUCCESS(st) ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
    }

    // D1b-6b: double/triple buffering (query / flip / wait), see elish_abi.h.
    if (a->pPrivateDriverData != NULL &&
        a->PrivateDriverDataSize >= (sizeof(struct elish_escape_flip) - sizeof(unsigned long long)) &&
        ((const struct elish_escape_flip *)a->pPrivateDriverData)->magic == ELISH_ESCAPE_FLIP_MAGIC) {
        struct elish_escape_flip *q = (struct elish_escape_flip *)a->pPrivateDriverData;
        EG_ADAPTER *ad = (EG_ADAPTER *)hAdapter;
        static volatile LONG flogged;
        ULONG w = 0;
        ULONG maxBuf = g_FbTriple ? 2u : 1u;

        if (ad == NULL || !ad->Display || ad->Fb == NULL || ad->SystemDisplay != 0 || !g_DisplayEnable ||
            KeGetCurrentIrql() != PASSIVE_LEVEL || !EgHwFbOk(&ad->Hw) || !EgFlipInit()) {
            return STATUS_NOT_SUPPORTED;
        }
        if (q->buffer == ELISH_FLIP_QUERY) {
            // nothing more
        } else if (q->buffer == ELISH_FLIP_WAIT) {
            w = EgFlipWait(q->max_wait_us < 50000u ? q->max_wait_us : 50000u);
        } else if (q->buffer <= maxBuf) {
            // f677 (2026-12-21): with three scanout buffers the DPU does not need the
            // previous flip to have latched before a new address is programmed: the buffer
            // we point at is neither the one being scanned out nor the one pending, and
            // the hardware samples SSPP_SRC0_ADDR at the next frame start on its own.
            // Waiting here anyway cost a full vsync per frame (66 fps on a 120 Hz panel
            // instead of the panel rate), because the previous flip only latches at the
            // next frame boundary.  With two buffers the wait is still required: the
            // back buffer may well be the one currently on screen.
            w = g_FbTriple ? 0u : EgFlipWait(20000);   // the previous flip must have latched
            EgFlipWrite(q->buffer);
            InterlockedIncrement(&g_EflpFlips);
            if (InterlockedIncrement(&flogged) <= 6) {
                EgLog("flip: buffer", q->buffer);
                EgLog("flip:   waited us before", w);
                EgLogFlushNow();
            }
        } else {
            return STATUS_INVALID_PARAMETER;
        }
        q->version = g_FbTriple ? 2u : 1u;
        q->front = (unsigned)g_FbFront;
        q->pending = EgFlipPending() ? 1u : 0u;
        q->waited_us = w;
        q->timeouts = (unsigned)g_FlipTimeouts;
        q->gpu_va1 = (g_FbBuffers == 1u) ? 0ull : ELISH_FB1_GPU_VA;
        if (a->PrivateDriverDataSize >= sizeof(struct elish_escape_flip)) {
            q->gpu_va2 = (g_FbTriple && g_FbBuffers != 1u && g_FbBuffers != 2u) ? ELISH_FB2_GPU_VA : 0ull;
        }
        return STATUS_SUCCESS;
    }

    // D1b-6a: panel scan position (INTF_1 line counter), see elish_abi.h.
    if (a->pPrivateDriverData != NULL && a->PrivateDriverDataSize >= sizeof(struct elish_escape_scanpos) &&
        ((const struct elish_escape_scanpos *)a->pPrivateDriverData)->magic == ELISH_ESCAPE_SCANPOS_MAGIC) {
        struct elish_escape_scanpos *q = (struct elish_escape_scanpos *)a->pPrivateDriverData;
        EG_ADAPTER *ad = (EG_ADAPTER *)hAdapter;
        return EgScanPos(ad, q);
    }

    // R2: the committed path rotation, for elishumd's rotated GPU presents (see elish_abi.h).
    if (a->pPrivateDriverData != NULL && a->PrivateDriverDataSize >= sizeof(struct elish_escape_rot) &&
        ((const struct elish_escape_rot *)a->pPrivateDriverData)->magic == ELISH_ESCAPE_ROT_MAGIC) {
        struct elish_escape_rot *q = (struct elish_escape_rot *)a->pPrivateDriverData;
        EG_ADAPTER *ad = (EG_ADAPTER *)hAdapter;
        if (ad == NULL) {
            return STATUS_NOT_SUPPORTED;
        }
        q->version = 1;
        q->rotation = EgRot(ad);
        q->reserved = 0;
        return STATUS_SUCCESS;
    }

    // D1b-5: is the framebuffer mapped for the GPU (ELISH_FB_GPU_VA)?  In/out.
    if (a->pPrivateDriverData != NULL && a->PrivateDriverDataSize >= sizeof(struct elish_escape_fbinfo) &&
        ((const struct elish_escape_fbinfo *)a->pPrivateDriverData)->magic == ELISH_ESCAPE_FBINFO_MAGIC) {
        struct elish_escape_fbinfo *q = (struct elish_escape_fbinfo *)a->pPrivateDriverData;
        EG_ADAPTER *ad = (EG_ADAPTER *)hAdapter;
        static volatile LONG qlogged;
        BOOLEAN ok = ad != NULL && ad->Display && ad->Fb != NULL && ad->SystemDisplay == 0 &&
                     EgHwFbOk(&ad->Hw);

        if (InterlockedIncrement(&qlogged) <= 8) {
            EgLog("fbmap: escape query, answer", ok);
            EgLogFlushNow();
        }
        if (!ok) {
            return STATUS_NOT_SUPPORTED;
        }
        q->version = 1;
        q->width = EG_FB_W;
        q->height = EG_FB_H;
        q->pitch = EG_FB_PITCH;
        q->format = D3DDDIFMT_A8R8G8B8;
        q->gpu_va = ELISH_FB_GPU_VA;
        q->size = EG_FB_SIZE;
        return STATUS_SUCCESS;
    }

    if (m == NULL || a->PrivateDriverDataSize < sizeof(*m) || m->magic != ELISH_ESCAPE_LOG_MAGIC) {
        return STATUS_NOT_SUPPORTED;
    }
    n = InterlockedIncrement(&next) - 1;
    if (n < 0 || n >= 96) {
        return STATUS_SUCCESS;
    }
    for (i = 0; i < sizeof(m->text) && i < sizeof(msgs[0]) - 1 && m->text[i] != '\0'; i++) {
        CHAR c = m->text[i];
        msgs[n][i] = (c >= 0x20 && c < 0x7F) ? c : '?';
    }
    msgs[n][i] = '\0';
    EgLog(msgs[n], m->pid);
    EgLogFlushNow();
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY EgCollectDbgInfo(HANDLE hAdapter, const DXGKARG_COLLECTDBGINFO *a)
{
    EG_TRACE("ddi CollectDbgInfo");
    UNREFERENCED_PARAMETER(hAdapter);
    if (a->pBuffer != NULL && a->BufferSize > 0) {
        ((CHAR *)a->pBuffer)[0] = 0;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY EgQueryCurrentFence(HANDLE hAdapter, DXGKARG_QUERYCURRENTFENCE *a)
{
    EG_TRACE("ddi QueryCurrentFence");
    a->CurrentFence = (UINT)((EG_ADAPTER *)hAdapter)->LastCompletedFence;
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY EgControlInterrupt(HANDLE hAdapter, const DXGK_INTERRUPT_TYPE type, BOOLEAN enable)
{
    EG_TRACE("ddi ControlInterrupt");
    EG_ADAPTER *a = (EG_ADAPTER *)hAdapter;

    // D1b: the software vsync of the display thread follows CRTC_VSYNC.
    if (a != NULL && type == DXGK_INTERRUPT_CRTC_VSYNC) {
        InterlockedExchange(&a->VsyncOn, enable ? 1 : 0);
        {
            static volatile LONG logged;
            if (InterlockedIncrement(&logged) <= 16) {
                EgLog("disp: vsync interrupt enable", enable);
            }
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY EgQueryDependentEngineGroup(HANDLE hAdapter, DXGKARG_QUERYDEPENDENTENGINEGROUP *a)
{
    EG_TRACE("ddi QueryDependentEngineGroup");
    UNREFERENCED_PARAMETER(hAdapter);
    a->DependentNodeOrdinalMask = 0;
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY EgQueryEngineStatus(HANDLE hAdapter, DXGKARG_QUERYENGINESTATUS *a)
{
    EG_TRACE("ddi QueryEngineStatus");
    UNREFERENCED_PARAMETER(hAdapter);
    a->EngineStatus.Value = 0;
    a->EngineStatus.Responsive = 1;
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY EgResetEngine(HANDLE hAdapter, DXGKARG_RESETENGINE *a)
{
    EG_TRACE("ddi ResetEngine");
    EG_ADAPTER *ad = (EG_ADAPTER *)hAdapter;
    LONG tdr = InterlockedIncrement(&ad->TdrCount);

    EgLog("reset engine", ad->LastSubmittedFence);
    EgLog("  last completed", ad->LastCompletedFence);
    EgLog("  tdr count", (ULONG)tdr);
    a->LastAbortedFenceId = (UINT)ad->LastSubmittedFence;
    ad->LastCompletedFence = ad->LastSubmittedFence;
    InterlockedIncrement(&ad->Epoch);       // W2b3: the worker drops its queue
    if (tdr <= 3 && ad->Hw.Gpu != NULL) {
        ad->Hw.Wptr = EgGpuRead(&ad->Hw, EG_CP_RB_WPTR);
        InterlockedIncrement(&ad->TdrRecovered);
        EgLog("  tdr engine soft recovery ok", (ULONG)ad->TdrRecovered);
    } else {
        ad->Hw.Broken = TRUE;
    }
    KeSetEvent(&ad->WorkEvent, 0, FALSE);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY EgSetPowerComponentFState(HANDLE hAdapter, UINT component, UINT fstate)
{
    EG_TRACE("ddi SetPowerComponentFState");
    EG_ADAPTER *ad = (EG_ADAPTER *)hAdapter;
    if (component == 0u) {
        GmuDcvsNotifyFState(fstate);
    }
    if (ad != NULL && ad->Dxgk.DxgkCbCompleteFStateTransition != NULL) {
        ad->Dxgk.DxgkCbCompleteFStateTransition(ad->Dxgk.DeviceHandle, component);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY EgPowerRuntimeControlRequest(HANDLE hAdapter, LPCGUID code, PVOID in,
                                                      SIZE_T inSize, PVOID out, SIZE_T outSize,
                                                      PSIZE_T written)
{
    EG_TRACE("ddi PowerRuntimeControlRequest");
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(code);
    UNREFERENCED_PARAMETER(in);
    UNREFERENCED_PARAMETER(inSize);
    UNREFERENCED_PARAMETER(out);
    UNREFERENCED_PARAMETER(outSize);
    if (written != NULL) {
        *written = 0;
    }
    return STATUS_SUCCESS;
}

// ---- entry ------------------------------------------------------------------------------
NTSTATUS DriverEntry(PDRIVER_OBJECT driver, PUNICODE_STRING registry)
{
    DRIVER_INITIALIZATION_DATA init;
    NTSTATUS status;
    OBJECT_ATTRIBUTES oa;

    KeInitializeEvent(&g_LogLock, SynchronizationEvent, TRUE);
    KeInitializeEvent(&g_LogWake, SynchronizationEvent, FALSE);
    EgLog("elish-rgpu Adreno 650 WDDM KMD v2 entry, build", 0x051E);
    KeInitializeSpinLock(&g_ElishMsmLock);
    ElishMsmStateInit(&g_ElishMsmState);
    g_ElishCrashGuarded = ElishCheckCrashGuardDisabled();
    if (g_ElishCrashGuarded) {
        EgLog("elish-rgpu: crash guard active (C:\\elishgpu\\gpu.disable)", 1);
    }   // 0x0416 K1: 120 Hz mode + vsync (Parameters\RefreshHz 60/120, default 120), vsync on a high-resolution timer; 0x0415 B1: GPU bring-up + DDR vote from the KMD (gpu_boot.c) when the PEP says it is decoupled (SelfBringup 0/1/2); 0x0414 G4b: log every 100 ms for 3 min, reload in one boot logs to -r/-rb files (volatile load counter), DriverUnload stops adapter threads; 0x0413 G4a: DriverUnload wrapped (log thread always stopped, also after a failed DxgkInitialize), log written at DriverEntry; G4: GPU load (batch wall permille per 200 ms) to the PEP's DDR vote via \Callback\ElishGpuLoad, perf window 30 s; 0x0411 G3: GPU perf counters (clock, busy, memory busy) + dxgkrnl in-flight logged per 10 s window, preempt logs capped at 16; 0x0410 G2: batch waits on a high-resolution timer after 300 us (was 12 ms stall-poll); 0x040F R9: DescribeAllocation returns the primary's mode rotation (elish_primary_info v2); 0x040E R8: source mode always the panel shape, any rotation accepted with it; 0x040D R7: rotations offered again, no rotation in the driver (dwm pre-rotates); 0x040C R6: rotation off (identity only, 90/180/270 rejected), log ring kept; 0x040B R5: log ring after 1280 entries, IsSupportedVidPn accepts mismatched rotation/source; 0x040A R4: source mode set always portrait + landscape, rotation logs; 0x0409 R3: rotation support always 0/90/180/270; 0x0408 R2: escape EROT (rotation for elishumd's GPU rotation); 0x0407 R1: rotated paths (landscape), CPU rotation into the framebuffer; 0x0406 D1b-6z9: batch completion stall-polled up to 12 ms (was 1 ms, then timer-tick sleeps); 0x0405 D1b-6m: RedirectedFlip presents accepted (empty DMA); 0x0404 D1b-6f: cross-adapter GDI surfaces get 128 B pitch / 4-row height; 0x0403 D1b-6c: UCHE + CCU invalidate before every submission; 0x0402 D1b-6b: double buffering (EFLP, 32 MiB GPU window); 0x0401 D1b-6a: scan position escape (INTF_1), D1b-5c cache flags removed; 0x0400 D1b-4a: runtime primaries (elish_primary_info), DescribeAllocation, flips skip the escape-fed primary; 0x0313:   // D1b-3e: escape present (UMD frame -> fb); 0x0312: Present Blt into the framebuffer (0x0311: + present/source-address allocation logs (0x0310: display behind DisplayEnable, D1a probe compiled out)
    KeInitializeSpinLock(&g_SyncFallbackLock);
    EgCountLoad(registry);                  // G4b: before the first file write (picks the file names)
    EgLog("load number in this boot", g_LoadNo);
    g_DisplayEnable = EgReadDisplayEnable(registry);
    g_FbHz = EgReadRefreshHz(registry);          // K1  // D1b: 1 = take the screen (default off)
    g_FbBuffers = EgReadFbBuffers(registry);     // D1c: 0 auto (default)
    InitializeObjectAttributes(&oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
    if (NT_SUCCESS(PsCreateSystemThread(&g_LogThread, THREAD_ALL_ACCESS, &oa, NULL, NULL,
                                        EgLogThread, NULL))) {
        ObReferenceObjectByHandle(g_LogThread, SYNCHRONIZE, *PsThreadType, KernelMode,
                                  &g_LogThreadObj, NULL);
        ZwClose(g_LogThread);
    }

    RtlZeroMemory(&init, sizeof(init));
    init.Version = DXGKDDI_INTERFACE_VERSION_WDDM2_0;
    init.DxgkDdiAddDevice = EgAddDevice;
    init.DxgkDdiStartDevice = EgStartDevice;
    init.DxgkDdiStopDevice = EgStopDevice;
    init.DxgkDdiRemoveDevice = EgRemoveDevice;
    init.DxgkDdiDispatchIoRequest = EgDispatchIoRequest;
    init.DxgkDdiInterruptRoutine = EgInterruptRoutine;
    init.DxgkDdiDpcRoutine = EgDpcRoutine;
    init.DxgkDdiQueryChildRelations = EgQueryChildRelations;
    init.DxgkDdiQueryChildStatus = EgQueryChildStatus;
    init.DxgkDdiQueryDeviceDescriptor = EgQueryDeviceDescriptor;
    init.DxgkDdiSetPowerState = EgSetPowerState;
    init.DxgkDdiNotifyAcpiEvent = EgNotifyAcpiEvent;
    init.DxgkDdiResetDevice = EgResetDevice;
    init.DxgkDdiUnload = EgUnload;
    init.DxgkDdiQueryInterface = EgQueryInterface;
    init.DxgkDdiControlEtwLogging = EgControlEtwLogging;
    init.DxgkDdiQueryAdapterInfo = EgQueryAdapterInfo;
    init.DxgkDdiCreateDevice = EgCreateDevice;
    init.DxgkDdiCreateAllocation = EgCreateAllocation;
    init.DxgkDdiDestroyAllocation = EgDestroyAllocation;
    init.DxgkDdiDescribeAllocation = EgDescribeAllocation;
    init.DxgkDdiGetStandardAllocationDriverData = EgGetStandardAllocationDriverData;
    init.DxgkDdiPatch = EgPatch;
    init.DxgkDdiSubmitCommand = EgSubmitCommand;
    init.DxgkDdiPreemptCommand = EgPreemptCommand;
    init.DxgkDdiBuildPagingBuffer = EgBuildPagingBuffer;
    init.DxgkDdiResetFromTimeout = EgResetFromTimeout;
    init.DxgkDdiRestartFromTimeout = EgRestartFromTimeout;
    init.DxgkDdiEscape = EgEscape;
    init.DxgkDdiCollectDbgInfo = EgCollectDbgInfo;
    init.DxgkDdiQueryCurrentFence = EgQueryCurrentFence;
    init.DxgkDdiControlInterrupt = EgControlInterrupt;
    // D1b display DDIs (only called when StartDevice reports a source, i.e. DisplayEnable = 1).
    init.DxgkDdiIsSupportedVidPn = EgIsSupportedVidPn;
    init.DxgkDdiRecommendFunctionalVidPn = EgRecommendFunctionalVidPn;
    init.DxgkDdiEnumVidPnCofuncModality = EgEnumVidPnCofuncModality;
    init.DxgkDdiSetVidPnSourceAddress = EgSetVidPnSourceAddress;
    init.DxgkDdiSetVidPnSourceVisibility = EgSetVidPnSourceVisibility;
    init.DxgkDdiCommitVidPn = EgCommitVidPn;
    init.DxgkDdiUpdateActiveVidPnPresentPath = EgUpdateActiveVidPnPresentPath;
    init.DxgkDdiRecommendMonitorModes = EgRecommendMonitorModes;
    init.DxgkDdiRecommendVidPnTopology = EgRecommendVidPnTopology;
    init.DxgkDdiGetScanLine = EgGetScanLine;
    init.DxgkDdiQueryVidPnHWCapability = EgQueryVidPnHWCapability;
    init.DxgkDdiStopDeviceAndReleasePostDisplayOwnership = EgStopDeviceAndReleasePostDisplayOwnership;
    init.DxgkDdiSystemDisplayEnable = EgSystemDisplayEnable;
    init.DxgkDdiSystemDisplayWrite = EgSystemDisplayWrite;
    init.DxgkDdiSetPointerPosition = EgSetPointerPosition;
    init.DxgkDdiSetPointerShape = EgSetPointerShape;
    init.DxgkDdiDestroyDevice = EgDestroyDevice;
    init.DxgkDdiOpenAllocation = EgOpenAllocation;
    init.DxgkDdiCloseAllocation = EgCloseAllocation;
    init.DxgkDdiRender = EgRender;
    init.DxgkDdiPresent = EgPresent;
    init.DxgkDdiCreateContext = EgCreateContext;
    init.DxgkDdiDestroyContext = EgDestroyContext;
    init.DxgkDdiCancelCommand = EgCancelCommand;
    init.DxgkDdiQueryDependentEngineGroup = EgQueryDependentEngineGroup;
    init.DxgkDdiQueryEngineStatus = EgQueryEngineStatus;
    init.DxgkDdiResetEngine = EgResetEngine;
    init.DxgkDdiSetPowerComponentFState = EgSetPowerComponentFState;
    init.DxgkDdiPowerRuntimeControlRequest = EgPowerRuntimeControlRequest;
    init.DxgkDdiGetNodeMetadata = EgGetNodeMetadata;
    init.DxgkDdiSubmitCommandVirtual = EgSubmitCommandVirtual;
    init.DxgkDdiCreateProcess = EgCreateProcess;
    init.DxgkDdiDestroyProcess = EgDestroyProcess;
    init.DxgkDdiCalibrateGpuClock = EgCalibrateGpuClock;
    init.DxgkDdiSetStablePowerState = EgSetStablePowerState;
    init.DxgkDdiStopCapture = EgStopCapture;
    init.DxgkDdiCreateOverlay = EgCreateOverlay;
    init.DxgkDdiUpdateOverlay = EgUpdateOverlay;
    init.DxgkDdiFlipOverlay = EgFlipOverlay;
    init.DxgkDdiDestroyOverlay = EgDestroyOverlay;
    init.DxgkDdiSetRootPageTable = EgSetRootPageTable;
    init.DxgkDdiGetRootPageTableSize = EgGetRootPageTableSize;

    status = DxgkInitialize(driver, registry, &init);
    EgLog("DxgkInitialize status", (ULONG)status);
    if (!NT_SUCCESS(status)) {
        // G4a: the image is unmapped right after a failed DriverEntry - the log thread must go first.
        EgStopLogThread();
        return status;
    }
    // G4a (lgsu6 bluescreen 0xCE in elishgpu.sys): the driver can be unloaded without
    // DxgkDdiUnload ever running (device failed before AddDevice), leaving the log thread in the
    // unloaded image.  Wrap dxgkrnl's DriverUnload so the thread is always stopped, and write the
    // log once now so a boot that dies early still leaves a file.
    g_DxgkDriverUnload = driver->DriverUnload;
    driver->DriverUnload = EgDriverUnload;
    EgLog("driver unload wrapped", g_DxgkDriverUnload != NULL);
    // B1: the GPU bring-up (CX power, GMU, HFI, GX, CP, zap) and the DDR vote now start here, in
    // their own thread, when the PEP of this boot no longer does them (gpu_boot.c).
    EgBootStart(registry, g_LoadNo, EgLog);
    EgLogFlushNow();
    return status;
}
