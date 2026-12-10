// elish: render-only WDDM 2.0 kernel-mode driver for the Adreno 650 (W1 skeleton).
//
// Goal of W1: the adapter starts under dxgkrnl, so it shows in Device Manager and in Task
// Manager's GPU page (which needs WDDM 2.0 => GPU virtual addressing; we declare GpuMmu).
// Hardware bring-up still lives in the PEP (qcpep8250.sys); this driver touches no GPU
// register yet.  Work submitted to it is completed in software (as Microsoft's render-only
// sample does): a DPC reports DMA_COMPLETED for the newest fence.
//
// GpuMmu layout chosen to match the SMMU format already proven by the PEP (W2 will hand
// dxgkrnl's page tables straight to SMMU context bank 1): 39-bit GPU VA, 4 KB pages,
// three levels of 512 eight-byte entries, ARM LPAE descriptors written by the CPU.
#include <ntddk.h>
#include <ntstrsafe.h>
#include <dispmprt.h>
#include "elish_abi.h"
#include "gpu_bringup.h"                      // W3: what turnip's tu_knl_wddm hands us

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

static ULONG g_DebugLog = 0;
static VOID EgLog(const CHAR *tag, ULONG64 value)
{
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL, "elishrgpu: %s = 0x%llX\n", tag, value);
    LONG i = InterlockedIncrement(&g_LogNext) - 1;
    LARGE_INTEGER t;

    if (i < 0 || (ULONG)i >= EG_LOG_SLOTS) {
        return;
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
    if (g_DebugLog == 0) { return; }
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK io;
    HANDLE file;
    CHAR *text;
    ULONG used = 0, n, i;
    NTSTATUS status;

    n = (ULONG)g_LogNext;
    if (n > EG_LOG_SLOTS) {
        n = EG_LOG_SLOTS;
    }
    if (n == g_LogWritten) {
        return;                             // nothing new (racy read is fine: next pass)
    }
    text = ExAllocatePool2(POOL_FLAG_NON_PAGED, EG_LOG_SLOTS * 96u, EG_TAG);
    if (text == NULL) {
        return;
    }
    KeWaitForSingleObject(&g_LogLock, Executive, KernelMode, FALSE, NULL);
    n = (ULONG)g_LogNext;
    if (n > EG_LOG_SLOTS) {
        n = EG_LOG_SLOTS;
    }
    for (i = 0; i < n; i++) {
        const CHAR *tag = g_Log[i].Tag;
        CHAR line[96];
        size_t len;

        if (tag == NULL) {
            continue;
        }
        if (!NT_SUCCESS(RtlStringCbPrintfA(line, sizeof(line), "%08x %s = %I64x\r\n",
                                           g_Log[i].Tick, tag, g_Log[i].Value))) {
            continue;
        }
        len = strlen(line);
        RtlCopyMemory(text + used, line, len);
        used += (ULONG)len;
    }
    RtlInitUnicodeString(&path, (g_LogFlip++ & 1u) ? L"\\SystemRoot\\elish-gpu-kmd-b.log"
                                                     : L"\\SystemRoot\\elish-gpu-kmd.log");
    InitializeObjectAttributes(&oa, &path, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    status = ZwCreateFile(&file, GENERIC_WRITE | SYNCHRONIZE, &oa, &io, NULL,
                          FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ, FILE_OVERWRITE_IF,
                          FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE | FILE_WRITE_THROUGH,
                          NULL, 0);
    if (NT_SUCCESS(status)) {
        ZwWriteFile(file, NULL, NULL, NULL, &io, text, used, NULL, NULL);
        ZwClose(file);
        g_LogWritten = n;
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
        wait.QuadPart = (pass == 0 ? -5000000LL : -10000000LL);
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
    ULONG64 *Root;                          // bank 1 level 1 table
    ULONG64 LastRoot[4];                    // cached root[1..3] to skip redundant TLB flushes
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
    volatile LONG PteLogged, PteErrors, MapLogged;
    volatile LONG Epoch, SeenEpoch;         // W2b3: bumped by ResetEngine / ResetFromTimeout
    volatile LONG Overflow;
    // ---- D1b: display (only when the registry value DisplayEnable = 1 at driver load) ----
    BOOLEAN Display;                        // one VidPN source + target reported
    volatile UCHAR *Fb;                     // the boot framebuffer, write-combined
    PVOID DisplayThread;                    // referenced KTHREAD (copy + software vsync)
    volatile LONG DisplayStop;
    KEVENT DisplayWake;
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
    DXGKARGCB_NOTIFY_INTERRUPT_DATA VsyncNotify;   // own buffer: the worker owns Notify
    volatile LONG Copies, CopyFails, Vsyncs;
} EG_ADAPTER;

#define EG_PROC_LOW_BYTES   (128ull * 1024ull * 1024ull)
#define EG_PROC_LOW_PAGES   (EG_PROC_LOW_BYTES >> PAGE_SHIFT)

typedef struct _EG_PROCESS {
    HANDLE hDxgkProcess;
    ULONG64 Root[4];                        // W2b: encoded level 1 entries 0-3 (0 unused)
    volatile LONG RootBad;                  // an entry could not be resolved
    ULONG *LowPfns;                         // GpuMmu leaf PFNs for GPU VA < 128 MB (for Blt Present)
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
#define EG_FB_HZ            60u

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
#if 0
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
    hw->Attached = TRUE;
    EgLog("HW ATTACHED: ring and bank 1 tables found, wptr", hw->Wptr);
    EgLogFlushNow();
    return TRUE;
}
#endif

// D1b-5: hang the framebuffer (EG_FB_PA, 16 MiB = 8 x 2 MB) into the PEP's level 2 table
// (level 1 entry 0, which every submission keeps: EgHwRun only swaps entries 1-3) as block
// entries at GPU VA ELISH_FB_GPU_VA.  Only if those 8 entries are still empty.  Same attributes as
// our leaf PTEs (AttrIndx 0, unprivileged, no execute).
#define EG_FB_L2_FIRST      ((ULONG)((ELISH_FB_GPU_VA >> 21) & 511u))
// D1b-6b: 32 MiB = both scanout buffers (EG_FB_PA and EG_FB1_PA = +16 MiB, both inside the
// bootloader's Display Reserved region 0x9C000000 + 0x2400000)
#define EG_FB_L2_COUNT      ((ULONG)((ELISH_FB1_GPU_VA + ELISH_FB_GPU_SPAN - ELISH_FB_GPU_VA) >> 21))
#define EG_PTE_BLOCK        0x1ull
#define EG_PTE_XN_BLOCK     (1ull << 54)
static ULONG g_DisplayEnable;               // D1b: registry DisplayEnable (read in DriverEntry)
static ULONG64 EgFbBlock(ULONG i)
{
    return (EG_FB_PA + ((ULONG64)i << 21)) | EG_PTE_BLOCK | EG_PTE_AF | EG_PTE_AP_UNPRIV | EG_PTE_XN_BLOCK;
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
    for (i = 0; i < EG_FB_L2_COUNT; i++) {
        if (hw->FbL2[EG_FB_L2_FIRST + i] != 0) {
            EgLog("fbmap: level 2 entry in use, index", EG_FB_L2_FIRST + i);
            EgLog("fbmap:   entry", hw->FbL2[EG_FB_L2_FIRST + i]);
            EgUnmapPfns((PVOID)hw->FbL2, hw->FbL2Mdl);
            hw->FbL2 = NULL;
            return;
        }
    }
    for (i = 0; i < EG_FB_L2_COUNT; i++) {
        hw->FbL2[EG_FB_L2_FIRST + i] = EgFbBlock(i);
    }
    EgHwTlbFlush(hw);
    InterlockedExchange(&hw->FbMapped, 1);
    EgLog("FBMAP: framebuffer mapped for the GPU at va", ELISH_FB_GPU_VA);
    EgLog("fbmap:   first block entry", EgFbBlock(0));
}

// Still in place?  (Nobody else should touch these entries; checked before each answer.)
static BOOLEAN EgHwFbOk(EG_HW *hw)
{
    ULONG i;

    if (!hw->FbMapped || hw->FbL2 == NULL) {
        return FALSE;
    }
    for (i = 0; i < EG_FB_L2_COUNT; i++) {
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
    for (i = 0; i < EG_FB_L2_COUNT; i++) {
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
#define EG_FB1_PA           (EG_FB_PA + 0x1000000ull)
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
static volatile LONG g_Flips;

#define DPU_RD(b, o)        READ_REGISTER_ULONG((volatile ULONG *)((b) + (o)))
#define DPU_WR(b, o, v)     WRITE_REGISTER_ULONG((volatile ULONG *)((b) + (o)), (v))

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
    EgLogFlushNow();
    if (v0 != (ULONG)EG_FB_PA || v1 != (ULONG)EG_FB_PA || g_FlipCtls == 0) {
        EgLog("flip: not the expected boot screen setup, double buffering refused", 0);
        InterlockedExchange(&g_FlipState, -1);
        return FALSE;
    }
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
    ULONG addr = (ULONG)(b ? EG_FB1_PA : EG_FB_PA);

    DPU_WR(g_DpuVig0, EG_SSPP_SRC0_ADDR, addr);
    DPU_WR(g_DpuVig1, EG_SSPP_SRC0_ADDR, addr);
    KeMemoryBarrier();
    for (i = 0; i < g_FlipCtls; i++) {
        DPU_WR(g_DpuCtl, g_FlipCtl[i] + EG_CTL_FLUSH, EG_FLIP_FLUSH_BITS);
    }
    InterlockedExchange(&g_FbFront, (LONG)b);
    InterlockedIncrement(&g_Flips);
}

// wait (polling) until the last flip latched; returns microseconds waited, ~0u on timeout
static ULONG EgFlipWait(ULONG maxUs)
{
    ULONG us = 0;

    while (EgFlipPending()) {
        if (us >= maxUs) {
            InterlockedIncrement(&g_FlipTimeouts);
            return ~0u;
        }
        KeStallExecutionProcessor(25);
        us += 25;
    }
    return us;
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
static BOOLEAN EgHwRun(EG_HW *hw, const EG_SUBMIT *s)
{
    LARGE_INTEGER ms1;
    ULONG i, seq;
    BOOLEAN talk = hw->Logged < 12;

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
    if (talk) {
        hw->Logged++;
        EgLog("hw run: va", s->Va);
        EgLog("hw run: bytes", s->Size);
        EgLog("hw run: root[1]", s->Root[1]);
        EgLogFlushNow();
    }
    if (hw->LastRoot[1] != s->Root[1] || hw->LastRoot[2] != s->Root[2] || hw->LastRoot[3] != s->Root[3]) {
        hw->Root[1] = s->Root[1];
        hw->Root[2] = s->Root[2];
        hw->Root[3] = s->Root[3];
        hw->LastRoot[1] = s->Root[1];
        hw->LastRoot[2] = s->Root[2];
        hw->LastRoot[3] = s->Root[3];
        KeMemoryBarrier();
        WRITE_REGISTER_ULONG((volatile ULONG *)(hw->Smmu + hw->CbBase + EG_CB_TLBIALL), 0);
        WRITE_REGISTER_ULONG((volatile ULONG *)(hw->Smmu + hw->CbBase + EG_CB_TLBSYNC), 0);
        for (i = 0; i < 1000 && (EgCbRead(hw, EG_CB_TLBSTATUS) & 1u) != 0; i++) {
            KeStallExecutionProcessor(1);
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
    EgRingPut(hw, EgPkt7(0x46, 1));         // CP_EVENT_WRITE
    EgRingPut(hw, 0x31u);                   // CACHE_INVALIDATE (UCHE)
    EgRingPut(hw, EgPkt7(0x46, 1));
    EgRingPut(hw, 0x18u);                   // PC_CCU_INVALIDATE_DEPTH
    EgRingPut(hw, EgPkt7(0x46, 1));
    EgRingPut(hw, 0x19u);                   // PC_CCU_INVALIDATE_COLOR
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
    ms1.QuadPart = -5000; /* 500 us sleep step after 500 us micro-spin */
    for (i = 0; i < 3050 && hw->Scratch[EG_MARK_INDEX] != seq; i++) {
        if (i < 50) {
            KeStallExecutionProcessor(10);
        } else {
            KeDelayExecutionThread(KernelMode, FALSE, &ms1);
        }
    }
    hw->Runs++;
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

// Called by the worker once a second until the GPU is found (or 10 minutes have passed).
// The PEP starts its GMU run 30 s or more after boot and takes a while; its ring pointer
// must sit at the final value, idle, for five polls in a row before anything is written.
#if 0
static VOID EgHwPoll(EG_ADAPTER *a)
{
    EG_HW *hw = &a->Hw;
    BOOLEAN talk, ready;

    hw->Polls++;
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
        if (hw->Polls >= 600) {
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
#endif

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
static VOID EgDropQueue(EG_ADAPTER *a, const CHAR *why)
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
    EgLog(why, n);
}

static VOID EgWriteBringUpParams(ULONG ok, ULONG stage, ULONG code)
{
    UNICODE_STRING keyPath, valName;
    OBJECT_ATTRIBUTES oa;
    HANDLE hKey = NULL;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) return;
    RtlInitUnicodeString(&keyPath, L"\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Services\\elishrgpu\\Parameters");
    InitializeObjectAttributes(&oa, &keyPath, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    if (NT_SUCCESS(ZwCreateKey(&hKey, KEY_WRITE, &oa, 0, NULL, REG_OPTION_NON_VOLATILE, NULL))) {
        RtlInitUnicodeString(&valName, L"BringUpOk");
        ZwSetValueKey(hKey, &valName, 0, REG_DWORD, &ok, sizeof(ok));
        RtlInitUnicodeString(&valName, L"BringUpStage");
        ZwSetValueKey(hKey, &valName, 0, REG_DWORD, &stage, sizeof(stage));
        RtlInitUnicodeString(&valName, L"BringUpCode");
        ZwSetValueKey(hKey, &valName, 0, REG_DWORD, &code, sizeof(code));
        ZwClose(hKey);
    }
}

static VOID EgCompleteOnce(EG_ADAPTER *a)
{
    BOOLEAN talk;

    for (;;) {
        EG_SUBMIT s;
        KIRQL irql;
        BOOLEAN have = FALSE, onGpu;
        LONG epoch = a->Epoch;
        LONG preempt = InterlockedExchange(&a->PendingPreemptFence, 0);

        if (epoch != a->SeenEpoch) {        // ResetEngine / ResetFromTimeout happened
            a->SeenEpoch = epoch;
            EgDropQueue(a, "engine reset: queued submissions dropped");
        }
        if (preempt != 0) {
            // Everything up to LastCompletedFence is done; the rest is dxgkrnl's again.
            EgDropQueue(a, "preempt: queued submissions dropped");
            RtlZeroMemory(&a->Notify, sizeof(a->Notify));
            a->Notify.InterruptType = DXGK_INTERRUPT_DMA_PREEMPTED;
            a->Notify.DmaPreempted.PreemptionFenceId = (UINT)preempt;
            a->Notify.DmaPreempted.LastCompletedFenceId = (UINT)a->LastCompletedFence;
            a->Notify.DmaPreempted.NodeOrdinal = 0;
            a->Notify.DmaPreempted.EngineOrdinal = 0;
            EgSync(a);
            EgLog("preempt answered, fence", (ULONG)preempt);
            EgLog("  last completed", (ULONG)a->LastCompletedFence);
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
            break;
        }
        onGpu = EgHwRun(&a->Hw, &s);
        if (s.Ibs != NULL) {                // W3: the IB list is done with
            ExFreePoolWithTag(s.Ibs, EG_TAG);
            s.Ibs = NULL;
        }
        talk = InterlockedIncrement(&a->Completions) <= 16;
        {
            ULONG64 now = KeQueryInterruptTime();
            if (now < s.Time + EG_COMPLETE_DELAY) {
                LARGE_INTEGER d;
                d.QuadPart = -(LONGLONG)(s.Time + EG_COMPLETE_DELAY - now);
                KeDelayExecutionThread(KernelMode, FALSE, &d);
            }
            if (talk) {
                EgLog("complete: 100ns since submit", KeQueryInterruptTime() - s.Time);
            }
        }
        if (a->Epoch != epoch) {            // reset while it ran: dxgkrnl aborted it
            EgLog("complete: reset during run, not reported, fence", s.Fence);
            continue;
        }
        if ((LONG)(s.Fence - (UINT)a->LastCompletedFence) <= 0) {
            EgLog("complete: fence not newer than last completed, skipped", s.Fence);
            continue;
        }
        if (talk) {
            EgLog(onGpu ? "complete: ran on the GPU, fence" : "complete: software only, fence", s.Fence);
        }
        EgNotifyCompleted(a, s.Fence);
        if (talk) {
            EgLogFlushNow();
        }
    }
    // Queue overflow (never seen): report the newest submitted fence.
    if (a->Overflow != 0 && a->QueueHead == a->QueueTail &&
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
    EgLog("worker running", 1);
    // W1e bluescreen: this loop never ended, so after dxgkrnl's Stop/Remove/Unload the thread
    // ran on in the unloaded image.  W1f: it leaves when StopDevice sets WorkerStop.
    while (a->WorkerStop == 0) {
        KeWaitForSingleObject(&a->WorkEvent, Executive, KernelMode, FALSE, &wait);
        if (a->Started && a->WorkerStop == 0) {
            if (!a->Hw.Done) {
                a->Hw.Done = TRUE;
                {
                    ELISH_BRINGUP_STATE bs;
                    if (ElishGpuBringUp(&bs) && bs.Ready) {
                        EgWriteBringUpParams(1u, 0u, bs.Wptr);
                        a->Hw.Gpucc = bs.Gpucc;
                        a->Hw.Smmu = bs.Smmu;
                        a->Hw.Gpu = bs.Gpu;
                        a->Hw.CbBase = bs.CbBase;
                        a->Hw.Root = bs.Root;
                        a->Hw.Ring = bs.Ring;
                        a->Hw.Scratch = bs.Scratch;
                        a->Hw.Wptr = bs.Wptr;
                        a->Hw.Attached = TRUE;
                        EgLog("HW BRINGUP OK (decoupled), wptr", a->Hw.Wptr);
                        EgHwSelfTest(&a->Hw);
                        EgHwMapFb(&a->Hw);
                    } else {
                        EgLog("hw: decoupled bring-up failed stage", bs.FailStage);
                        EgLog("hw: decoupled bring-up fail code", bs.FailCode);
                        EgWriteBringUpParams(0u, bs.FailStage, bs.FailCode);
                        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL,
                                   "elishrgpu: bring-up FAILED stage=%lu code=0x%lX\n",
                                   bs.FailStage, bs.FailCode);
                    }
                }
            }
            EgCompleteOnce(a);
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

static ULONG EgReadParamDword(PUNICODE_STRING registry, PCWSTR name, NTSTATUS *outSt)
{
    WCHAR buf[300];
    UNICODE_STRING path;
    RTL_QUERY_REGISTRY_TABLE q[2];
    ULONG value = 0;
    NTSTATUS st;

    if (outSt != NULL) {
        *outSt = STATUS_INVALID_PARAMETER;
    }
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
    q[0].Name = (PWSTR)name;
    q[0].EntryContext = &value;
    q[0].DefaultType = (REG_DWORD << RTL_QUERY_REGISTRY_TYPECHECK_SHIFT) | REG_NONE;
    st = RtlQueryRegistryValues(RTL_REGISTRY_ABSOLUTE, buf, q, NULL, NULL);
    if (outSt != NULL) {
        *outSt = st;
    }
    return NT_SUCCESS(st) ? value : 0;
}

static ULONG EgReadDisplayEnable(PUNICODE_STRING registry)
{
    NTSTATUS st = STATUS_SUCCESS;
    ULONG value = EgReadParamDword(registry, L"DisplayEnable", &st);
    EgLog("disp: registry DisplayEnable status", (ULONG)st);
    EgLog("disp: registry DisplayEnable value", value);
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
    if (pitch == 0) {
        pitch = EG_FB_PITCH;
    }
    if (dx >= EG_FB_W || dy >= EG_FB_H) {
        return FALSE;
    }
    if (w > EG_FB_W - dx) {
        w = EG_FB_W - dx;
    }
    if (h > EG_FB_H - dy) {
        h = EG_FB_H - dy;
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
        for (i = 0; i < h && a->SystemDisplay == 0; i++) {
            RtlCopyMemory((PUCHAR)a->Fb + (SIZE_T)(dy + i) * EG_FB_PITCH + (SIZE_T)dx * 4u,
                          va + base + (SIZE_T)i * pitch, rowBytes);
        }
    }
    MmUnmapLockedPages(va, mdl);
    // The pages were never probed/locked by us (dxgkrnl owns them): drop the flag we set so
    // IoFreeMdl does not see a locked MDL.
    mdl->MdlFlags &= ~MDL_PAGES_LOCKED;
    IoFreeMdl(mdl);
    return TRUE;
}

// GpuMmu variant of EgApertureToFb: resolves source pages from EG_PROCESS::LowPfns.
static BOOLEAN EgVaToFb(EG_ADAPTER *a, const EG_PROCESS *proc, ULONG64 baseVa, ULONG pitch,
                        ULONG64 size, ULONG sx, ULONG sy, ULONG dx, ULONG dy, ULONG w, ULONG h)
{
    ULONG64 start, end;
    ULONG first, last, pages, i, rowBytes;
    PMDL mdl;
    PPFN_NUMBER pfn;
    PUCHAR va;

    if (a->Fb == NULL || proc == NULL || proc->LowPfns == NULL ||
        (baseVa & (PAGE_SIZE - 1)) != 0 || w == 0 || h == 0) {
        return FALSE;
    }
    if (pitch == 0) {
        pitch = EG_FB_PITCH;
    }
    if (dx >= EG_FB_W || dy >= EG_FB_H) {
        return FALSE;
    }
    if (w > EG_FB_W - dx) {
        w = EG_FB_W - dx;
    }
    if (h > EG_FB_H - dy) {
        h = EG_FB_H - dy;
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
    first = (ULONG)((baseVa + start) >> PAGE_SHIFT);
    last = (ULONG)((baseVa + end - 1) >> PAGE_SHIFT);
    pages = last - first + 1;
    if ((ULONG64)last >= EG_PROC_LOW_PAGES) {
        return FALSE;
    }
    mdl = IoAllocateMdl((PVOID)(ULONG_PTR)0x10000000ull, pages << PAGE_SHIFT, FALSE, FALSE, NULL);
    if (mdl == NULL) {
        return FALSE;
    }
    pfn = MmGetMdlPfnArray(mdl);
    for (i = 0; i < pages; i++) {
        ULONG f = proc->LowPfns[first + i];
        if (f == 0) {
            IoFreeMdl(mdl);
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
    {
        ULONG64 base = baseVa + start - ((ULONG64)first << PAGE_SHIFT);
        for (i = 0; i < h && a->SystemDisplay == 0; i++) {
            RtlCopyMemory((PUCHAR)a->Fb + (SIZE_T)(dy + i) * EG_FB_PITCH + (SIZE_T)dx * 4u,
                          va + base + (SIZE_T)i * pitch, rowBytes);
        }
    }
    MmUnmapLockedPages(va, mdl);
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
    rowBytes = (width != 0 && width * 4u < EG_FB_PITCH) ? width * 4u : EG_FB_PITCH;
    if (rowBytes > pitch) {
        rowBytes = pitch;
    }
    rows = (height != 0 && height < EG_FB_H) ? height : EG_FB_H;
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
    for (i = 0; i < rows && a->SystemDisplay == 0; i++) {
        RtlCopyMemory((PUCHAR)a->Fb + (SIZE_T)i * EG_FB_PITCH, va + (SIZE_T)i * pitch, rowBytes);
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

// Copies the primary after every flip (and every 0.5 s, for CPU writes into the primary) and
// raises the 60 Hz software vsync while dxgkrnl has CRTC_VSYNC enabled.
static VOID EgDisplayThread(PVOID context)
{
    EG_ADAPTER *a = (EG_ADAPTER *)context;
    ULONG64 lastCopy = 0, nextVsync = 0, lastLog = 0;
    const ULONG64 frame = 10000000ull / EG_FB_HZ;      // 100 ns units

    EgLog("disp: thread start", 1);
    EgLogFlushNow();
    while (a->DisplayStop == 0) {
        LARGE_INTEGER wait;
        ULONG64 now;
        LONG seq = a->PrimarySeq;

        wait.QuadPart = -(LONGLONG)(frame / 4u);       // ~4 ms ticks
        KeWaitForSingleObject(&a->DisplayWake, Executive, KernelMode, FALSE, &wait);
        if (a->DisplayStop != 0) {
            break;
        }
        now = KeQueryInterruptTime();
        if (seq != a->CopiedSeq || now - lastCopy >= 5000000ull) {
            LONG copied = seq;
            lastCopy = now;
            if (EgDisplayCopy(a, &copied)) {
                a->CopiedSeq = copied;
            } else {
                a->CopiedSeq = seq;
            }
        }
        if (now >= nextVsync) {
            nextVsync = (now - nextVsync > frame * 4u) ? now + frame : nextVsync + frame;
            if (a->VsyncOn != 0 && a->Committed != 0 && a->SystemDisplay == 0) {
                EgVsync(a, a->PrimaryAddress);
            }
        }
        if (now - lastLog >= 100000000ull) {           // every 10 s
            lastLog = now;
            EgLog("disp: copies", (ULONG)a->Copies);
            EgLog("disp:   copy fails", (ULONG)a->CopyFails);
            EgLog("disp:   vsyncs", (ULONG)a->Vsyncs);
            EgLog("disp:   flips (primary seq / 2)", (ULONG)a->PrimarySeq / 2u);
            EgLog("disp:   flips (calls) / umd primary shown", ((ULONG64)(ULONG)a->Flips << 32) | (ULONG)a->PrimaryNoCopy);
        }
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

static BOOLEAN EgSourcePinned(const DXGK_VIDPN_INTERFACE *vi, D3DKMDT_HVIDPN vidpn,
                              D3DDDI_VIDEO_PRESENT_SOURCE_ID src)
{
    D3DKMDT_HVIDPNSOURCEMODESET hs;
    const DXGK_VIDPNSOURCEMODESET_INTERFACE *si;
    const D3DKMDT_VIDPN_SOURCE_MODE *pin = NULL;

    if (!NT_SUCCESS(vi->pfnAcquireSourceModeSet(vidpn, src, &hs, &si))) {
        return FALSE;
    }
    (VOID)si->pfnAcquirePinnedModeInfo(hs, &pin);
    if (pin != NULL) {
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

static NTSTATUS EgAssignSourceMode(const DXGK_VIDPN_INTERFACE *vi, D3DKMDT_HVIDPN vidpn,
                                   D3DDDI_VIDEO_PRESENT_SOURCE_ID src)
{
    D3DKMDT_HVIDPNSOURCEMODESET hs;
    const DXGK_VIDPNSOURCEMODESET_INTERFACE *si;
    D3DKMDT_VIDPN_SOURCE_MODE *m;
    NTSTATUS st;

    st = vi->pfnCreateNewSourceModeSet(vidpn, src, &hs, &si);
    if (!NT_SUCCESS(st)) {
        return st;
    }
    st = si->pfnCreateNewModeInfo(hs, &m);
    if (!NT_SUCCESS(st)) {
        vi->pfnReleaseSourceModeSet(vidpn, hs);
        return st;
    }
    m->Type = D3DKMDT_RMT_GRAPHICS;
    m->Format.Graphics.PrimSurfSize.cx = EG_FB_W;
    m->Format.Graphics.PrimSurfSize.cy = EG_FB_H;
    m->Format.Graphics.VisibleRegionSize = m->Format.Graphics.PrimSurfSize;
    m->Format.Graphics.Stride = EG_FB_PITCH;
    m->Format.Graphics.PixelFormat = D3DDDIFMT_A8R8G8B8;
    m->Format.Graphics.ColorBasis = D3DKMDT_CB_SRGB;
    m->Format.Graphics.PixelValueAccessMode = D3DKMDT_PVAM_DIRECT;
    st = si->pfnAddMode(hs, m);
    if (!NT_SUCCESS(st)) {
        si->pfnReleaseModeInfo(hs, m);
        vi->pfnReleaseSourceModeSet(vidpn, hs);
        return st;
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
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(p);
    return STATUS_GRAPHICS_NO_RECOMMENDED_FUNCTIONAL_VIDPN;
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

        if (!srcPivot && !EgSourcePinned(vi, vidpn, src)) {
            s2 = EgAssignSourceMode(vi, vidpn, src);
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
                upd.ContentTransformation.RotationSupport.Identity = 1;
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
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(p);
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
    EgLog("disp: monitor mode 1600x2560@60 added", (ULONG)st);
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
    a->Pdo = pdo;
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
    EgLog("start: softgpu adapter mode", 1);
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

static VOID APIENTRY EgUnload(VOID)
{
    EG_TRACE("ddi Unload");
    // W1f: the log thread must be gone before the image is unmapped (W1e bluescreen).
    InterlockedExchange(&g_LogStop, 1);
    KeSetEvent(&g_LogWake, 0, FALSE);
    if (g_LogThreadObj != NULL) {
        KeWaitForSingleObject(g_LogThreadObj, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(g_LogThreadObj);
        g_LogThreadObj = NULL;
    }
}

static NTSTATUS APIENTRY EgQueryInterface(PVOID ctx, PQUERY_INTERFACE qi)
{
    EG_TRACE("ddi QueryInterface");
    UNREFERENCED_PARAMETER(ctx);
    UNREFERENCED_PARAMETER(qi);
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
        *(UINT *)q->pOutputData = 0;
        return STATUS_SUCCESS;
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
        EG_PROCESS *p = (EG_PROCESS *)hKmdProcess;
        if (p->LowPfns != NULL) {
            ExFreePoolWithTag(p->LowPfns, EG_TAG);
        }
        ExFreePoolWithTag(p, EG_TAG);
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
        SIZE_T size = 0;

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
        if (info->PrivateDriverDataSize >= sizeof(struct elish_primary_info) &&
            ((const struct elish_primary_info *)info->pPrivateDriverData)->magic == ELISH_PRIMARY_MAGIC) {
            const struct elish_primary_info *pi = (const struct elish_primary_info *)info->pPrivateDriverData;
            al->StdType = 0;
            al->Width = pi->width;
            al->Height = pi->height;
            al->Pitch = pi->pitch;
            al->Format = pi->format;
            al->NoCopy = (pi->flags & 1u) ? TRUE : FALSE;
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
        // only elishumd's primaries: the standard allocations keep the D1b-3 answer
        if (al == NULL || !al->NoCopy || al->Width == 0 || al->Height == 0) {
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
        a->Rotation = D3DDDI_ROTATION_IDENTITY;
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
    sd.Size = (ULONG64)pitch * h;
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
        }
        if (u->PageTableLevel == 0) {
            g_LeafVaBase = u->FirstPteVirtualAddress - (ULONG64)u->StartIndex * PAGE_SIZE;
            g_LeafCpu = table;
            if (u->hProcess != NULL && u->FirstPteVirtualAddress < EG_PROC_LOW_BYTES) {
                EG_PROCESS *proc = (EG_PROCESS *)u->hProcess;
                if (proc->LowPfns == NULL) {
                    proc->LowPfns = ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                                    (SIZE_T)EG_PROC_LOW_PAGES * sizeof(ULONG), EG_TAG);
                }
                if (proc->LowPfns != NULL) {
                    UINT k;
                    for (k = 0; k < i; k++) {
                        ULONG64 va = u->FirstPteVirtualAddress + (ULONG64)k * PAGE_SIZE;
                        if (va < EG_PROC_LOW_BYTES) {
                            ULONG64 ent = table[u->StartIndex + k];
                            proc->LowPfns[va >> PAGE_SHIFT] =
                                (ent != 0) ? (ULONG)((ent & 0x0000FFFFFFFFF000ull) >> PAGE_SHIFT) : 0;
                        }
                    }
                }
            }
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
            if (InterlockedIncrement(&rlogged) <= 8) {
                EgLog("disp: present redirected flip accepted (empty dma), flags", a->Flags.Value);
            }
            return STATUS_SUCCESS;
        }
        if (a->Flags.Flip && ad != NULL && ad->Display) {
            static volatile LONG flogged;
            if (InterlockedIncrement(&flogged) <= 8) {
                EgLog("disp: present flip accepted (empty dma), flags", a->Flags.Value);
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
            // WDDM 2.0 GpuMmu Blt Present: pAllocationList[SRC] carries SegmentId=0 and GPU VA in PhysicalAddress.
            if (srcSeg == 0 && (ULONG64)srcPhys >= PAGE_SIZE && (ULONG64)srcPhys < EG_PROC_LOW_BYTES &&
                ctx != NULL && ctx->Device != NULL && ctx->Device->Process != NULL &&
                ctx->Device->Process->LowPfns != NULL) {
                static volatile LONG gmulogged;
                EgFbFront0();
                n = a->SubRectCnt;
                for (k = 0; k < (n ? n : 1); k++) {
                    RECT r = n ? a->pDstSubRects[k] : a->DstRect;
                    LONG sx = r.left + (a->SrcRect.left - a->DstRect.left);
                    LONG sy = r.top + (a->SrcRect.top - a->DstRect.top);
                    if (r.left < 0 || r.top < 0 || sx < 0 || sy < 0 || r.right <= r.left || r.bottom <= r.top) {
                        continue;
                    }
                    if (EgVaToFb(ad, ctx->Device->Process, (ULONG64)srcPhys, EG_FB_PITCH, EG_FB_SIZE,
                                 (ULONG)sx, (ULONG)sy, (ULONG)r.left, (ULONG)r.top,
                                 (ULONG)(r.right - r.left), (ULONG)(r.bottom - r.top))) {
                        done++;
                    }
                }
                if (InterlockedIncrement(&gmulogged) <= 8) {
                    EgLog("disp: gpummu blt src va", (ULONG64)srcPhys);
                    EgLog("disp:   gpummu blt rects copied", ((ULONG64)done << 32) | (n ? n : 1));
                }
                InterlockedIncrement(&ad->Copies);
                return STATUS_SUCCESS;
            }
            return STATUS_NOT_SUPPORTED;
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

    EgLog("reset from timeout", a->LastSubmittedFence);
    EgLog("  last completed", a->LastCompletedFence);
    a->LastCompletedFence = a->LastSubmittedFence;
    InterlockedIncrement(&a->Epoch);        // W2b3: the worker drops its queue
    a->Hw.Broken = TRUE;                    // a hang: no more hardware submissions
    KeSetEvent(&a->WorkEvent, 0, FALSE);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY EgRestartFromTimeout(HANDLE hAdapter)
{
    EG_TRACE("ddi RestartFromTimeout");
    UNREFERENCED_PARAMETER(hAdapter);
    return STATUS_SUCCESS;
}

// D1b-6a: the DPU INTF_1 block (DSI 0, active while the panel shows anything).  Absolute address =
// MDSS 0x0AE00000 + DPU 0x1000 + INTF_1 0x6A800 (Linux dpu_6_0_sm8250.h; D1a's probe read 0x6B800 =
// INTF_3, the unused DP interface, and CTL at a wrong offset - that probe bugchecked with 0x124).
// Only INTF_1 is touched, only after its timing engine reads as enabled.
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

static NTSTATUS EgScanPos(EG_ADAPTER *ad, struct elish_escape_scanpos *q)
{
    static volatile UCHAR *intf;            // mapped once, never unmapped (tiny)
    static volatile LONG state;             // 0 untried, 1 ok, -1 refused for good
    static volatile LONG logged;
    static ULONG htotal, vtotal, vstart, vend;
    LARGE_INTEGER f, now;
    ULONG line, frame;
    BOOLEAN talk;

    if (ad == NULL || !ad->Display || ad->SystemDisplay != 0 || !g_DisplayEnable ||
        KeGetCurrentIrql() != PASSIVE_LEVEL || state < 0) {
        return STATUS_NOT_SUPPORTED;
    }
    talk = InterlockedIncrement(&logged) <= 4;
    if (state != 1) {
        PHYSICAL_ADDRESS pa;
        ULONG te, hs, vp, vs, ve, flc;
        if (InterlockedCompareExchange(&state, 2, 0) != 0) {
            return STATUS_NOT_SUPPORTED;    // another thread is setting up (state 2)
        }
        pa.QuadPart = (LONGLONG)EG_INTF1_PAGE_PA;
        intf = (volatile UCHAR *)MmMapIoSpaceEx(pa, PAGE_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
        if (intf == NULL) {
            EgLog("scan: intf1 map failed", 0);
            InterlockedExchange(&state, -1);
            return STATUS_NOT_SUPPORTED;
        }
        intf += EG_INTF1_OFS;
        te = READ_REGISTER_ULONG((volatile ULONG *)(intf + EG_INTF_TE_EN));
        EgLog("scan: intf1 timing engine en", te);
        EgLogFlushNow();
        if ((te & 1u) == 0) {
            InterlockedExchange(&state, -1);
            return STATUS_NOT_SUPPORTED;
        }
        hs = READ_REGISTER_ULONG((volatile ULONG *)(intf + EG_INTF_HSYNC_CTL));
        vp = READ_REGISTER_ULONG((volatile ULONG *)(intf + EG_INTF_VSYNC_PERIOD));
        vs = READ_REGISTER_ULONG((volatile ULONG *)(intf + EG_INTF_V_START));
        ve = READ_REGISTER_ULONG((volatile ULONG *)(intf + EG_INTF_V_END));
        flc = READ_REGISTER_ULONG((volatile ULONG *)(intf + EG_INTF_FLC_EN));
        EgLog("scan: intf1 hsync ctl", hs);
        EgLog("scan: intf1 vsync period (pclk)", vp);
        EgLog("scan: intf1 v start / v end (pclk)", ((ULONG64)vs << 32) | ve);
        EgLog("scan: intf1 frame/line count en", flc);
        htotal = hs >> 16;
        if (htotal < 500 || htotal > 8000) {
            EgLog("scan: implausible htotal, refused", htotal);
            InterlockedExchange(&state, -1);
            return STATUS_NOT_SUPPORTED;
        }
        vtotal = vp / htotal;
        vstart = vs / htotal;
        vend = (ve + 1u) / htotal;
        EgLog("scan: htotal / vtotal", ((ULONG64)htotal << 32) | vtotal);
        EgLog("scan: active lines start / end", ((ULONG64)vstart << 32) | vend);
        if (vtotal < 1000 || vtotal > 8000 || vend <= vstart || vend > vtotal) {
            EgLog("scan: implausible timing, refused", 0);
            InterlockedExchange(&state, -1);
            return STATUS_NOT_SUPPORTED;
        }
        if ((flc & 3u) != 3u) {
            // the counters are off (Linux sets 0x3 when it programs the timing engine); counters only
            WRITE_REGISTER_ULONG((volatile ULONG *)(intf + EG_INTF_FLC_EN), flc | 3u);
            EgLog("scan: frame/line counters enabled, was", flc);
        }
        EgLogFlushNow();
        InterlockedExchange(&state, 1);
    }
    line = READ_REGISTER_ULONG((volatile ULONG *)(intf + EG_INTF_LINE_COUNT));
    frame = READ_REGISTER_ULONG((volatile ULONG *)(intf + EG_INTF_FRAME_COUNT));
    now = KeQueryPerformanceCounter(&f);
    q->version = 1;
    q->line = line;
    q->frame = frame;
    q->vtotal = vtotal;
    q->htotal = htotal;
    q->v_active_start = vstart;
    q->v_active_end = vend;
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
        ULONG w = p->width < EG_FB_W ? p->width : EG_FB_W;
        ULONG h = p->height < EG_FB_H ? p->height : EG_FB_H;
        ULONG y, x;
        NTSTATUS st = STATUS_SUCCESS;
        BOOLEAN talk = InterlockedIncrement(&plogged) <= 6;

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
            for (y = y0; y < h && ad->SystemDisplay == 0; y++) {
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

    // D1b-6b: double buffering (query / flip / wait), see elish_abi.h.
    if (a->pPrivateDriverData != NULL && a->PrivateDriverDataSize >= sizeof(struct elish_escape_flip) &&
        ((const struct elish_escape_flip *)a->pPrivateDriverData)->magic == ELISH_ESCAPE_FLIP_MAGIC) {
        struct elish_escape_flip *q = (struct elish_escape_flip *)a->pPrivateDriverData;
        EG_ADAPTER *ad = (EG_ADAPTER *)hAdapter;
        static volatile LONG flogged;
        ULONG w = 0;

        if (ad == NULL || !ad->Display || ad->Fb == NULL || ad->SystemDisplay != 0 || !g_DisplayEnable ||
            KeGetCurrentIrql() != PASSIVE_LEVEL || !EgHwFbOk(&ad->Hw) || !EgFlipInit()) {
            return STATUS_NOT_SUPPORTED;
        }
        if (q->buffer == ELISH_FLIP_QUERY) {
            // nothing more
        } else if (q->buffer == ELISH_FLIP_WAIT) {
            w = EgFlipWait(q->max_wait_us < 50000u ? q->max_wait_us : 50000u);
        } else if (q->buffer <= 1u) {
            w = EgFlipWait(20000);          // the previous flip must have latched
            EgFlipWrite(q->buffer);
            if (InterlockedIncrement(&flogged) <= 6) {
                EgLog("flip: buffer", q->buffer);
                EgLog("flip:   waited us before", w);
                EgLogFlushNow();
            }
        } else {
            return STATUS_INVALID_PARAMETER;
        }
        q->version = 1;
        q->front = (unsigned)g_FbFront;
        q->pending = EgFlipPending() ? 1u : 0u;
        q->waited_us = w;
        q->timeouts = (unsigned)g_FlipTimeouts;
        q->gpu_va1 = ELISH_FB1_GPU_VA;
        return STATUS_SUCCESS;
    }

    // D1b-6a: panel scan position (INTF_1 line counter), see elish_abi.h.
    if (a->pPrivateDriverData != NULL && a->PrivateDriverDataSize >= sizeof(struct elish_escape_scanpos) &&
        ((const struct elish_escape_scanpos *)a->pPrivateDriverData)->magic == ELISH_ESCAPE_SCANPOS_MAGIC) {
        struct elish_escape_scanpos *q = (struct elish_escape_scanpos *)a->pPrivateDriverData;
        EG_ADAPTER *ad = (EG_ADAPTER *)hAdapter;
        return EgScanPos(ad, q);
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

    EgLog("reset engine", ad->LastSubmittedFence);
    EgLog("  last completed", ad->LastCompletedFence);
    a->LastAbortedFenceId = (UINT)ad->LastSubmittedFence;
    ad->LastCompletedFence = ad->LastSubmittedFence;
    InterlockedIncrement(&ad->Epoch);       // W2b3: the worker drops its queue
    ad->Hw.Broken = TRUE;
    KeSetEvent(&ad->WorkEvent, 0, FALSE);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY EgSetPowerComponentFState(HANDLE hAdapter, UINT component, UINT fstate)
{
    EG_TRACE("ddi SetPowerComponentFState");
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(component);
    UNREFERENCED_PARAMETER(fstate);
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
    return STATUS_NOT_SUPPORTED;
}

// ---- entry ------------------------------------------------------------------------------
NTSTATUS DriverEntry(PDRIVER_OBJECT driver, PUNICODE_STRING registry)
{
    DRIVER_INITIALIZATION_DATA init;
    NTSTATUS status;
    OBJECT_ATTRIBUTES oa;

    KeInitializeEvent(&g_LogLock, SynchronizationEvent, TRUE);
    KeInitializeEvent(&g_LogWake, SynchronizationEvent, FALSE);
    EgLog("elishgpu driver entry, build", 0x0408);   // 0x0407: read Parameters\DebugLog; D1b-6z9: batch completion stall-polled up to 12 ms (was 1 ms, then timer-tick sleeps); 0x0405 D1b-6m: RedirectedFlip presents accepted (empty DMA); 0x0404 D1b-6f: cross-adapter GDI surfaces get 128 B pitch / 4-row height; 0x0403 D1b-6c: UCHE + CCU invalidate before every submission; 0x0402 D1b-6b: double buffering (EFLP, 32 MiB GPU window); 0x0401 D1b-6a: scan position escape (INTF_1), D1b-5c cache flags removed; 0x0400 D1b-4a: runtime primaries (elish_primary_info), DescribeAllocation, flips skip the escape-fed primary; 0x0313:   // D1b-3e: escape present (UMD frame -> fb); 0x0312: Present Blt into the framebuffer (0x0311: + present/source-address allocation logs (0x0310: display behind DisplayEnable, D1a probe compiled out)
    KeInitializeSpinLock(&g_SyncFallbackLock);
    g_DebugLog = EgReadParamDword(registry, L"DebugLog", NULL);
    if (g_DebugLog != 0) {
        EgLog("elishgpu debug log enabled", g_DebugLog);
    }
    g_DisplayEnable = EgReadDisplayEnable(registry);  // D1b: 1 = take the screen (default off)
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
    return status;
}
