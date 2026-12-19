// elish B1 (2026-12-11): Adreno 650 bring-up and the automatic DDR vote, moved out of the PEP.
//
// Until B1 the PEP (qcpep8250.sys) powered the GPU CX domain in EvtDeviceAdd
// (ProbeGpuClockController), ran GmuRunOnce ~38 s after boot (GMU boot, HFI, GX, CP, zap,
// secure mode off) and then the G4 DDR vote thread.  The KMD only attached to the GPU it found
// in the PEP's final state (EgHwPoll).  This file does the same three things from the KMD, with
// the same proven code (gmu_*.c, gpu_smmu.c, gpu_cp.c, gmu_run.c copied from src-f525u3), so the
// PEP can later be replaced by Qualcomm's qcpep.  EgHwPoll is unchanged: GmuRunOnce leaves the GPU
// exactly where the PEP left it.
//
// Who brings the GPU up is decided per boot, so an old PEP and this KMD never both do it:
//   Services\elishrgpu\Parameters\SelfBringup (REG_DWORD)
//     0       never (old PEP does it)
//     1 / -   auto: only if the PEP said, this boot, that it no longer does it
//             (volatile value Services\qcpep\BootVolatile\GpuDecoupled = 1, written by f525b1+)
//     2       always (for Qualcomm's qcpep, which writes no marker)
// The GPU is never brought up twice in one boot: a later load of this driver (reload) sees the
// GX power domain on and skips the bring-up.
//
// DDR vote: as the PEP's G4 thread (same levels, thresholds, guard), parameters now in
// Services\elishrgpu\Parameters\DdrVote / DdrGuard.  The KMD's GPU load still arrives through
// \Callback\ElishGpuLoad (the same callback object, now registered here).
//
// GmuRunOnce's detailed log goes to \SystemRoot\elish-gmu-kmd.log (append-only, written through),
// the main KMD log only gets the milestones.
#include <ntddk.h>

#include "gpu_boot.h"
#include "gmu_run.h"
#include "gmu_hfi.h"

#define EB_TAG              'bBgE'

// ---- registers (Linux gcc-sm8250.c / gpucc-sm8250.c, as the PEP's boot probe) ---------------
#define GCC_GPU_PAGE        0x171000ull
#define GCC_GPU_CFG_AHB     0x004u
#define GCC_GPU_MEMNOC_GFX  0x00Cu
#define GCC_GPU_SNOC_DVM    0x018u
#define GCC_DDRSS_GPU_AXI   0x154u
#define CBCR_ENABLE         (1u << 0)
#define CBCR_CLK_OFF        (1u << 31)
#define GPUCC_BASE          0x03D90000ull
#define GPUCC_SIZE          0x9000u
#define GPU_GX_GDSCR        0x100Cu
#define GPU_CX_GDSCR        0x106Cu
#define GPU_CX_GDS_HW_CTRL  0x1540u
#define GPU_CC_CXO_CBCR     0x109Cu
#define GPU_CC_SMMU_VOTE    0x5000u
#define GPU_CC_CX_GMU_CBCR  0x1098u
#define CX_GMU_WAKE_SLEEP   0xFF0u
#define GDSC_INIT_MASK      0xFFF006u
#define GDSC_INIT_VALUE     0x282000u
#define GDSC_SW_COLLAPSE    (1u << 0)
#define GDSC_PWR_ON         (1u << 31)

static EG_BOOT_LOG g_ebLog;
static WCHAR g_ebParams[320];               // absolute path of <service>\Parameters
static KEVENT g_ebStop;
static PVOID g_ebBootThread, g_ebDdrThread;
static ULONG g_ebLoadNo;
static BOOLEAN g_ebStarted;
static volatile LONG g_ebGpuccSafe;         // see EgBootGpuccSafe

BOOLEAN EgBootGpuccSafe(VOID)
{
    return g_ebGpuccSafe != 0;
}

static ULONG EbRd(volatile UCHAR *b, ULONG o) { return READ_REGISTER_ULONG((volatile ULONG *)(b + o)); }
static VOID EbWr(volatile UCHAR *b, ULONG o, ULONG v) { WRITE_REGISTER_ULONG((volatile ULONG *)(b + o), v); }

// ---- parameters ---------------------------------------------------------------------------
static ULONG EbParamReadAt(PCWSTR path, ULONG relativeTo, PCWSTR name, ULONG def)
{
    RTL_QUERY_REGISTRY_TABLE q[2];
    ULONG value = def;

    RtlZeroMemory(q, sizeof(q));
    q[0].Flags = RTL_QUERY_REGISTRY_DIRECT | RTL_QUERY_REGISTRY_TYPECHECK;
    q[0].Name = (PWSTR)name;
    q[0].EntryContext = &value;
    q[0].DefaultType = (REG_DWORD << RTL_QUERY_REGISTRY_TYPECHECK_SHIFT) | REG_NONE;
    if (!NT_SUCCESS(RtlQueryRegistryValues(relativeTo, path, q, NULL, NULL))) {
        return def;
    }
    return value;
}

static ULONG EbParamRead(PCWSTR name, ULONG def)
{
    if (g_ebParams[0] == 0) {
        return def;
    }
    return EbParamReadAt(g_ebParams, RTL_REGISTRY_ABSOLUTE, name, def);
}

// Written and flushed, so it is on disk after a hang and a forced restart.
static NTSTATUS EbParamWrite(PCWSTR name, ULONG value, BOOLEAN flush)
{
    NTSTATUS st;

    if (g_ebParams[0] == 0) {
        return STATUS_INVALID_PARAMETER;
    }
    (VOID)RtlCreateRegistryKey(RTL_REGISTRY_ABSOLUTE, g_ebParams);
    st = RtlWriteRegistryValue(RTL_REGISTRY_ABSOLUTE, g_ebParams, name, REG_DWORD, &value, sizeof(value));
    if (NT_SUCCESS(st) && flush) {
        UNICODE_STRING path;
        OBJECT_ATTRIBUTES oa;
        HANDLE key;

        RtlInitUnicodeString(&path, g_ebParams);
        InitializeObjectAttributes(&oa, &path, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
        st = ZwOpenKey(&key, KEY_WRITE, &oa);
        if (NT_SUCCESS(st)) {
            st = ZwFlushKey(key);
            ZwClose(key);
        }
    }
    return st;
}

// ---- GMU log file (as the PEP's elish-gmu.log: append-only, one small write per line) -------
#define EB_GMU_LOG_SIZE     0x10000u
static CHAR *g_gmuLog;
static ULONG g_gmuUsed, g_gmuWritten;
static HANDLE g_gmuFile;
static ULONG g_gmuLines;

static ULONG EbAppendText(CHAR *to, ULONG used, ULONG size, const CHAR *text)
{
    while (*text != 0 && used < size) {
        to[used++] = *text++;
    }
    return used;
}

static ULONG EbAppendHex(CHAR *to, ULONG used, ULONG size, ULONG value)
{
    INT bit;

    for (bit = 28; bit >= 0 && used < size; bit -= 4) {
        to[used++] = "0123456789abcdef"[(value >> bit) & 0xF];
    }
    return used;
}

static VOID EbGmuWrite(VOID)
{
    static const UNICODE_STRING path = RTL_CONSTANT_STRING(L"\\SystemRoot\\elish-gmu-kmd.log");
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK io;
    LARGE_INTEGER at;

    if (g_gmuLog == NULL || g_gmuUsed <= g_gmuWritten) {
        return;
    }
    if (g_gmuFile == NULL) {
        InitializeObjectAttributes(&oa, (PUNICODE_STRING)&path, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
        if (!NT_SUCCESS(ZwCreateFile(&g_gmuFile, GENERIC_WRITE | SYNCHRONIZE, &oa, &io, NULL, FILE_ATTRIBUTE_NORMAL,
                                     FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_OVERWRITE_IF,
                                     FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE | FILE_WRITE_THROUGH,
                                     NULL, 0))) {
            g_gmuFile = NULL;
            return;
        }
        g_gmuWritten = 0;
    }
    at.QuadPart = g_gmuWritten;
    if (NT_SUCCESS(ZwWriteFile(g_gmuFile, NULL, NULL, NULL, &io, g_gmuLog + g_gmuWritten,
                               g_gmuUsed - g_gmuWritten, &at, NULL))) {
        g_gmuWritten = g_gmuUsed;
    }
}

// gmu_run.c / gpu_cp.c log through this (PASSIVE_LEVEL, one thread).
static VOID EbGmuLog(PVOID context, const CHAR *name, ULONG value)
{
    UNREFERENCED_PARAMETER(context);
    if (g_gmuLog != NULL) {
        ULONG used = EbAppendText(g_gmuLog, g_gmuUsed, EB_GMU_LOG_SIZE, name);

        used = EbAppendText(g_gmuLog, used, EB_GMU_LOG_SIZE, " = ");
        used = EbAppendHex(g_gmuLog, used, EB_GMU_LOG_SIZE, value);
        used = EbAppendText(g_gmuLog, used, EB_GMU_LOG_SIZE, "\r\n");
        g_gmuUsed = used;
        EbGmuWrite();
    }
    g_gmuLines++;
}

static VOID EbNote(const CHAR *tag, ULONG64 value)
{
    if (g_ebLog != NULL) {
        g_ebLog(tag, value);
    }
    EbGmuLog(NULL, tag, (ULONG)value);
}

// ---- GPU CX domain and clocks (the PEP's ProbeGpuClockController, writes only) --------------
static BOOLEAN EbBranch(volatile UCHAR *base, ULONG reg, ULONG set)
{
    ULONG value = EbRd(base, reg) | set | CBCR_ENABLE, wait;

    EbWr(base, reg, value & ~CBCR_CLK_OFF);
    for (wait = 0; wait < 150; wait++) {
        value = EbRd(base, reg);
        if ((value & CBCR_CLK_OFF) == 0) {
            break;
        }
        KeStallExecutionProcessor(10);
    }
    return (value & CBCR_CLK_OFF) == 0;
}

// Returns TRUE when the CX domain is on and the GMU / DDR path clocks run.
static BOOLEAN EbGpuPowerUp(volatile UCHAR *gcc, volatile UCHAR *gpucc)
{
    ULONG value, wait, status = 0;

    value = EbRd(gcc, GCC_GPU_CFG_AHB);
    if ((value & CBCR_ENABLE) == 0) {
        EbWr(gcc, GCC_GPU_CFG_AHB, value | CBCR_ENABLE);
    }
    for (wait = 0; wait < 150; wait++) {
        value = EbRd(gcc, GCC_GPU_CFG_AHB);
        if ((value & CBCR_CLK_OFF) == 0) {
            break;
        }
        KeStallExecutionProcessor(10);
    }
    EbNote("boot: gcc gpu cfg ahb", value);
    if ((value & CBCR_CLK_OFF) != 0) {
        return FALSE;               // GPUCC unclocked: its registers must not be touched
    }
    value = EbRd(gpucc, GPU_CX_GDSCR);
    EbNote("boot: cx gdscr before", value);
    if ((value & GDSC_SW_COLLAPSE) != 0) {
        // Linux gdsc_init + gdsc_enable for gpu_cx_gdsc; status from gds_hw_ctrl.
        EbWr(gpucc, GPU_CX_GDSCR, (value & ~GDSC_INIT_MASK) | GDSC_INIT_VALUE);
        EbWr(gpucc, GPU_CX_GDSCR, EbRd(gpucc, GPU_CX_GDSCR) & ~GDSC_SW_COLLAPSE);
        KeStallExecutionProcessor(1);
    }
    for (wait = 0; wait < 150; wait++) {
        status = EbRd(gpucc, GPU_CX_GDS_HW_CTRL);
        if ((status & GDSC_PWR_ON) != 0) {
            break;
        }
        KeStallExecutionProcessor(10);
    }
    EbNote("boot: cx gds status", status);
    if ((status & GDSC_PWR_ON) == 0) {
        return FALSE;
    }
    if (!EbBranch(gpucc, GPU_CC_CXO_CBCR, 0) || !EbBranch(gpucc, GPU_CC_CX_GMU_CBCR, CX_GMU_WAKE_SLEEP)) {
        EbNote("boot: gmu clock stayed off", EbRd(gpucc, GPU_CC_CX_GMU_CBCR));
        return FALSE;
    }
    (VOID)EbBranch(gcc, GCC_GPU_MEMNOC_GFX, 0);
    (VOID)EbBranch(gcc, GCC_GPU_SNOC_DVM, 0);
    (VOID)EbBranch(gcc, GCC_DDRSS_GPU_AXI, 0);       // GMU/GPU -> DDR (PEP v0.27)
    (VOID)EbBranch(gpucc, GPU_CC_SMMU_VOTE, 0);
    EbNote("boot: cx gmu cbcr", EbRd(gpucc, GPU_CC_CX_GMU_CBCR));
    EbNote("boot: ddrss gpu axi", EbRd(gcc, GCC_DDRSS_GPU_AXI));
    return TRUE;
}

static BOOLEAN EbFileThere(PCWSTR name)
{
    UNICODE_STRING us;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK io;
    HANDLE h;

    RtlInitUnicodeString(&us, name);
    InitializeObjectAttributes(&oa, &us, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    if (!NT_SUCCESS(ZwCreateFile(&h, GENERIC_READ | SYNCHRONIZE, &oa, &io, NULL, FILE_ATTRIBUTE_NORMAL,
                                 FILE_SHARE_READ, FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE,
                                 NULL, 0))) {
        return FALSE;
    }
    ZwClose(h);
    return TRUE;
}

// ---- DDR vote (the PEP's G4 thread: RPMh BCM votes on apps RSC drv 2, TCS 0) ----------------
#define APPS_RSC_DRV2       0x18220000ull
#define APPS_RSC_SIZE       0x2000u
#define RSC_DRV_ID          0x000u
#define TCS_BASE            0xD00u
#define TCS_STRIDE          0x2A0u
#define TCS_IRQ_CLEAR       0x008u
#define TCS_WAIT_FOR_CMPL   0x010u
#define TCS_CONTROL         0x014u
#define TCS_STATUS          0x018u
#define TCS_CMD_ENABLE      0x01Cu
#define TCS_CMD_MSGID       0x030u
#define TCS_CMD_ADDR        0x034u
#define TCS_CMD_DATA        0x038u
#define TCS_CMD_STATUS      0x03Cu
#define TCS_CMD_STRIDE      0x014u
#define CMD_MSGID_LEN       8u
#define CMD_MSGID_RESP_REQ  (1u << 8)
#define CMD_MSGID_WRITE     (1u << 16)
#define CMD_STATUS_COMPL    (1u << 16)
#define TCS_AMC_ENABLE      (1u << 16)
#define TCS_AMC_TRIGGER     (1u << 24)
#define BCM_MC0             0x50000u
#define BCM_SH0             0x50004u
#define BCM_ACV             0x5007Cu
#define BCM_CMD(valid, x, y) ((1u << 30) | ((valid) ? (1u << 29) : 0u) | (((x) & 0x3FFFu) << 14) | ((y) & 0x3FFFu))
#define DDR_GIVE_UP         8u
#define DDR_TICK_100NS      2500000ll       // 250 ms
#define DDR_DOWN_TICKS      8u              // 2 s
#define DDR_GUARD_TICKS     480u            // 120 s
#define GPU_LOAD_STALE      6000000ull      // 600 ms
#define EB_CPUS_MAX         16u

typedef struct _EB_CPU_PERF {               // SYSTEM_PROCESSOR_PERFORMANCE_INFORMATION
    LARGE_INTEGER IdleTime;
    LARGE_INTEGER KernelTime;
    LARGE_INTEGER UserTime;
    LARGE_INTEGER DpcTime;
    LARGE_INTEGER InterruptTime;
    ULONG InterruptCount;
} EB_CPU_PERF;

NTSYSAPI NTSTATUS NTAPI ZwQuerySystemInformation(ULONG Class, PVOID Info, ULONG Length, PULONG Returned);

static volatile UCHAR *g_rsc;
static ULONG g_ddrVote, g_ddrFails, g_ddrSwitches, g_ddrTicks[3];
static volatile LONG g_gpuLoad;
static volatile LONG64 g_gpuLoadAt;
static PCALLBACK_OBJECT g_loadCb;
static PVOID g_loadReg;

static CALLBACK_FUNCTION EbGpuLoadCallback;

static VOID EbGpuLoadCallback(PVOID Context, PVOID Argument1, PVOID Argument2)
{
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(Argument2);
    g_gpuLoad = (LONG)(ULONG_PTR)Argument1;
    g_gpuLoadAt = (LONG64)KeQueryInterruptTime();
}

static ULONG EbTcsReg(ULONG reg)
{
    return TCS_BASE + reg;                  // TCS 0
}

static BOOLEAN EbTcsSend(const ULONG *addr, const ULONG *data, ULONG n, BOOLEAN quiet)
{
    ULONG i, ctl, done = 0, polls, all = (1u << n) - 1u;

    if (EbRd(g_rsc, EbTcsReg(TCS_STATUS)) == 0 || EbRd(g_rsc, EbTcsReg(TCS_CMD_ENABLE)) != 0) {
        EbNote("ddr vote: tcs 0 busy, nothing sent", 0xBAD0BAD0u);
        return FALSE;
    }
    for (i = 0; i < n; i++) {
        EbWr(g_rsc, EbTcsReg(TCS_CMD_MSGID + i * TCS_CMD_STRIDE), CMD_MSGID_LEN | CMD_MSGID_RESP_REQ | CMD_MSGID_WRITE);
        EbWr(g_rsc, EbTcsReg(TCS_CMD_ADDR + i * TCS_CMD_STRIDE), addr[i]);
        EbWr(g_rsc, EbTcsReg(TCS_CMD_DATA + i * TCS_CMD_STRIDE), data[i]);
    }
    EbWr(g_rsc, EbTcsReg(TCS_WAIT_FOR_CMPL), all);
    EbWr(g_rsc, EbTcsReg(TCS_CMD_ENABLE), all);
    ctl = EbRd(g_rsc, EbTcsReg(TCS_CONTROL)) & ~(TCS_AMC_TRIGGER | TCS_AMC_ENABLE);
    EbWr(g_rsc, EbTcsReg(TCS_CONTROL), ctl);
    EbWr(g_rsc, EbTcsReg(TCS_CONTROL), TCS_AMC_ENABLE);
    EbWr(g_rsc, EbTcsReg(TCS_CONTROL), TCS_AMC_ENABLE | TCS_AMC_TRIGGER);
    for (polls = 0; polls < 1000 && done != all; polls++) {
        for (i = 0; i < n; i++) {
            if (EbRd(g_rsc, EbTcsReg(TCS_CMD_STATUS + i * TCS_CMD_STRIDE)) & CMD_STATUS_COMPL) {
                done |= 1u << i;
            }
        }
        if (done != all) {
            KeStallExecutionProcessor(10);
        }
    }
    if (!quiet || done != all) {
        EbNote("ddr vote: completed mask (7 = all)", done);
        EbNote("  polls", polls);
    }
    EbWr(g_rsc, EbTcsReg(TCS_CMD_ENABLE), 0);       // release as Linux tcs_tx_done
    EbWr(g_rsc, EbTcsReg(TCS_WAIT_FOR_CMPL), 0);
    EbWr(g_rsc, TCS_BASE + TCS_IRQ_CLEAR, 1u);
    EbWr(g_rsc, EbTcsReg(TCS_CONTROL), 0);
    return done == all;
}

static BOOLEAN EbDdrSend(ULONG level, BOOLEAN quiet)
{
    static const ULONG addr[3] = { BCM_MC0, BCM_SH0, BCM_ACV };
    ULONG data[3];

    if (g_rsc == NULL) {
        PHYSICAL_ADDRESS pa;
        ULONG id;

        pa.QuadPart = (LONGLONG)APPS_RSC_DRV2;
        g_rsc = (volatile UCHAR *)MmMapIoSpaceEx(pa, APPS_RSC_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
        if (g_rsc == NULL) {
            EbNote("ddr vote: rsc map failed", 0);
            g_ddrFails = DDR_GIVE_UP;
            return FALSE;
        }
        id = EbRd(g_rsc, RSC_DRV_ID);
        EbNote("ddr vote: rsc id", id);
        if (((id >> 16) & 0xFFu) != 2u) {
            EbNote("ddr vote: not RSC v2, never voting", 0);
            g_ddrFails = DDR_GIVE_UP;
            return FALSE;
        }
    }
    if (level == 1u) {                      // Linux's GPU vote (7216 MB/s peak)
        data[0] = BCM_CMD(1, 0, 10690);
        data[1] = BCM_CMD(1, 0, 7216);
        data[2] = BCM_CMD(1, 8, 8);
    } else if (level == 2u) {               // the largest vote the BCM accepts
        data[0] = BCM_CMD(1, 0x3FFF, 0x3FFF);
        data[1] = BCM_CMD(1, 0x3FFF, 0x3FFF);
        data[2] = BCM_CMD(1, 8, 8);
    } else {                                // released
        data[0] = BCM_CMD(0, 0, 0);
        data[1] = BCM_CMD(0, 0, 0);
        data[2] = BCM_CMD(0, 0, 0);
    }
    if (!quiet) {
        EbNote("ddr vote: setting", level);
    }
    if (EbTcsSend(addr, data, 3, quiet)) {
        if (level != g_ddrVote) {
            g_ddrSwitches++;
        }
        g_ddrVote = level;
        g_ddrFails = 0;
        return TRUE;
    }
    g_ddrFails++;
    EbNote("ddr vote: FAILED, consecutive", g_ddrFails);
    return FALSE;
}

static ULONG EbCpuLoad(VOID)
{
    static EB_CPU_PERF prev[EB_CPUS_MAX];
    static ULONG prevN;
    EB_CPU_PERF cur[EB_CPUS_MAX];
    ULONG len = 0, n, i;
    ULONG64 busy = 0, total = 0;

    if (!NT_SUCCESS(ZwQuerySystemInformation(8u, cur, sizeof(cur), &len))) {
        return 0;
    }
    n = len / sizeof(EB_CPU_PERF);
    if (n > EB_CPUS_MAX) {
        n = EB_CPUS_MAX;
    }
    if (n == prevN) {
        for (i = 0; i < n; i++) {
            LONG64 dt = (cur[i].KernelTime.QuadPart + cur[i].UserTime.QuadPart) -
                        (prev[i].KernelTime.QuadPart + prev[i].UserTime.QuadPart);
            LONG64 di = cur[i].IdleTime.QuadPart - prev[i].IdleTime.QuadPart;

            if (dt <= 0) {
                continue;
            }
            if (di < 0) {
                di = 0;
            }
            if (di > dt) {
                di = dt;
            }
            total += (ULONG64)dt;
            busy += (ULONG64)(dt - di);
        }
    }
    RtlCopyMemory(prev, cur, n * sizeof(EB_CPU_PERF));
    prevN = n;
    return total ? (ULONG)(busy * 1000u / total) : 0;
}

static KSTART_ROUTINE EbDdrThread;

static VOID EbDdrThread(PVOID Context)
{
    LARGE_INTEGER tick;
    ULONG guard, mode, lastMode = 0xFFFFFFFFu, below = 0, ticks = 0, firstVote = 0, summaries = 0;
    ULONG gpu, cpu, want, maxGpu = 0, maxCpu = 0;
    BOOLEAN guarded, voted = FALSE, guardCleared = FALSE;
    NTSTATUS st;

    UNREFERENCED_PARAMETER(Context);
    tick.QuadPart = -DDR_TICK_100NS;
    // Every boot starts in auto mode: a forced level that hung the tablet is not sent again.
    st = EbParamWrite(L"DdrVote", 0, FALSE);
    EbNote("ddr: mode set to auto at start, status", (ULONG)st);
    guard = EbParamRead(L"DdrGuard", 0);
    EbNote("ddr: guard at start", guard);
    guarded = guard >= 2u;
    if (guarded) {
        EbNote("ddr: AUTO OFF - two boots ended within 120 s of the first vote; set DdrGuard 0", guard);
    }
    {
        UNICODE_STRING name = RTL_CONSTANT_STRING(L"\\Callback\\ElishGpuLoad");
        OBJECT_ATTRIBUTES oa;

        InitializeObjectAttributes(&oa, &name, OBJ_CASE_INSENSITIVE | OBJ_PERMANENT, NULL, NULL);
        st = ExCreateCallback(&g_loadCb, &oa, TRUE, TRUE);
        if (NT_SUCCESS(st)) {
            g_loadReg = ExRegisterCallback(g_loadCb, EbGpuLoadCallback, NULL);
        }
        EbNote("ddr: gpu load callback, status", (ULONG)st);
        EbNote("ddr: gpu load callback registered", g_loadReg != NULL);
    }
    (VOID)EbCpuLoad();
    for (;; ticks++) {
        LONG64 at;

        if (KeWaitForSingleObject(&g_ebStop, Executive, KernelMode, FALSE, &tick) == STATUS_SUCCESS) {
            break;
        }
        mode = EbParamRead(L"DdrVote", 0);
        if (mode > 3u) {
            mode = 3u;
        }
        if (mode != lastMode) {
            EbNote("ddr: mode (0 auto, 1 linux, 2 max, 3 off)", mode);
            lastMode = mode;
            below = 0;
        }
        if (guarded && (ticks & 15u) == 0 && EbParamRead(L"DdrGuard", 2) == 0) {
            guarded = FALSE;
            guard = 0;
            EbNote("ddr: guard reset by the user, auto on", 0);
        }
        at = g_gpuLoadAt;
        gpu = (at != 0 && KeQueryInterruptTime() - (ULONG64)at < GPU_LOAD_STALE) ? (ULONG)g_gpuLoad : 0;
        cpu = EbCpuLoad();
        if (gpu > maxGpu) {
            maxGpu = gpu;
        }
        if (cpu > maxCpu) {
            maxCpu = cpu;
        }
        if (mode == 1u || mode == 2u) {
            want = mode;
        } else if (mode == 3u || guarded) {
            want = 0;
        } else {
            ULONG target = (gpu >= 250u || cpu >= 600u) ? 2u : (gpu >= 60u || cpu >= 300u) ? 1u : 0u;

            if (target >= g_ddrVote) {
                want = target;
                below = 0;
            } else if (++below >= DDR_DOWN_TICKS) {
                want = g_ddrVote - 1u;
                below = 0;
            } else {
                want = g_ddrVote;
            }
        }
        if (want != g_ddrVote && g_ddrFails < DDR_GIVE_UP) {
            BOOLEAN quiet = g_ddrSwitches >= 24u;

            if (!voted && want != 0) {
                voted = TRUE;
                firstVote = ticks;
                st = EbParamWrite(L"DdrGuard", guard + 1u, TRUE);
                EbNote("ddr: guard raised before the first vote, status", (ULONG)st);
            }
            if (!quiet) {
                EbNote("ddr: gpu load permille", gpu);
                EbNote("ddr: cpu load permille", cpu);
            }
            (VOID)EbDdrSend(want, quiet);
        }
        g_ddrTicks[g_ddrVote < 3u ? g_ddrVote : 0]++;
        if (voted && !guardCleared && ticks - firstVote >= DDR_GUARD_TICKS) {
            guardCleared = TRUE;
            st = EbParamWrite(L"DdrGuard", 0, TRUE);
            EbNote("ddr: 120 s after the first vote, guard cleared, status", (ULONG)st);
        }
        if ((ticks % 480u) == 479u && summaries < 30u) {
            summaries++;
            EbNote("ddr: summary, switches", g_ddrSwitches);
            EbNote("  seconds at none", g_ddrTicks[0] / 4u);
            EbNote("  seconds at linux", g_ddrTicks[1] / 4u);
            EbNote("  seconds at max", g_ddrTicks[2] / 4u);
            EbNote("  max gpu / cpu load permille", (maxGpu << 16) | (maxCpu & 0xFFFFu));
            maxGpu = maxCpu = 0;
        }
    }
    // Unload: the vote stays as it is (releasing it under a running desktop would only slow it).
    if (g_loadReg != NULL) {
        ExUnregisterCallback(g_loadReg);
        g_loadReg = NULL;
    }
    if (g_loadCb != NULL) {
        ObDereferenceObject(g_loadCb);
        g_loadCb = NULL;
    }
    EbNote("ddr: thread stopped", g_ddrVote);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static BOOLEAN EbQualcommPep(VOID);

static VOID EbStartDdr(VOID)
{
    HANDLE h;
    OBJECT_ATTRIBUTES oa;

    if (EbParamRead(L"DdrThread", 1) == 0) {
        EbNote("ddr: thread off (DdrThread = 0)", 0);
        return;
    }
    if (EbQualcommPep()) {
        // TODO(qcpep): vote GFX3D -> EBI1 through QualcommPEP's ICB instead of a raw TCS.
        EbNote("ddr: thread off, QualcommPEP owns the RSC TCSs", 0);
        return;
    }
    InitializeObjectAttributes(&oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
    if (NT_SUCCESS(PsCreateSystemThread(&h, THREAD_ALL_ACCESS, &oa, NULL, NULL, EbDdrThread, NULL))) {
        (VOID)ObReferenceObjectByHandle(h, SYNCHRONIZE, *PsThreadType, KernelMode, &g_ebDdrThread, NULL);
        ZwClose(h);
    } else {
        EbNote("ddr: thread not started", 0);
    }
}

// ---- the bring-up thread ------------------------------------------------------------------
static BOOLEAN EbPepDecoupled(VOID)
{
    return EbParamReadAt(L"qcpep\\BootVolatile", RTL_REGISTRY_SERVICES, L"GpuDecoupled", 0) == 1u;
}

// QualcommPEP (open-source PEP, service qcpep_8480) installed and enabled: it never touches the GPU,
// so we must bring it up; and it owns apps RSC DRV2 TCS 0-6 (AMC 0-2, sleep 3-4, wake 5-6), so our
// direct TCS 0 DDR vote would collide with it.
static BOOLEAN EbQualcommPep(VOID)
{
    ULONG start = EbParamReadAt(L"qcpep_8480", RTL_REGISTRY_SERVICES, L"Start", 0xFFFFu);

    return start <= 3u;
}

static KSTART_ROUTINE EbBootThread;

static VOID EbBootThread(PVOID Context)
{
    PHYSICAL_ADDRESS pa;
    volatile UCHAR *gcc = NULL, *gpucc = NULL;
    ULONG self, gx, i;
    LARGE_INTEGER second;
    BOOLEAN ok;

    UNREFERENCED_PARAMETER(Context);
    second.QuadPart = -10000000ll;
    self = EbParamRead(L"SelfBringup", 1);
    EbNote("boot: SelfBringup (0 never, 1 auto, 2 always)", self);
    EbNote("boot: pep says decoupled this boot", EbPepDecoupled());
    EbNote("boot: QualcommPEP (qcpep_8480) enabled", EbQualcommPep());
    if (self == 0 || (self == 1 && !EbPepDecoupled() && !EbQualcommPep())) {
        EbNote("boot: the PEP brings the GPU up (nothing done here)", 0);
        InterlockedExchange(&g_ebGpuccSafe, 1);     // its boot probe powered CX in EvtDeviceAdd
        goto out;
    }
    pa.QuadPart = (LONGLONG)GCC_GPU_PAGE;
    gcc = (volatile UCHAR *)MmMapIoSpaceEx(pa, PAGE_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    pa.QuadPart = (LONGLONG)GPUCC_BASE;
    gpucc = (volatile UCHAR *)MmMapIoSpaceEx(pa, GPUCC_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    if (gcc == NULL || gpucc == NULL) {
        EbNote("boot: register map failed", 0);
        goto out;
    }
    if (!EbGpuPowerUp(gcc, gpucc)) {
        EbNote("boot: GPU CX power up FAILED, no bring-up", 0);
        goto out;                   // GPUCC stays "unsafe": EgHwPoll never reads it
    }
    InterlockedExchange(&g_ebGpuccSafe, 1);
    // Once per boot: the GMU powers GX on during the run, so GX on means it already ran
    // (an earlier load of this driver).  Then only the DDR vote is restarted.
    gx = EbRd(gpucc, GPU_GX_GDSCR);
    EbNote("boot: gx gdscr", gx);
    EbNote("boot: load number", g_ebLoadNo);
    if ((gx & GDSC_PWR_ON) != 0 || g_ebLoadNo > 1u) {
        EbNote("boot: GPU already brought up in this boot, skipped", gx);
        EbStartDdr();
        goto out;
    }
    // The firmware files live on the boot volume; wait up to 2 minutes for it.
    for (i = 0; i < 120; i++) {
        if (EbFileThere(L"\\SystemRoot\\System32\\drivers\\elish-gpu\\a650_gmu.bin") && EbFileThere(L"\\SystemRoot\\System32\\drivers\\elish-gpu\\a650_sqe.fw")) {
            break;
        }
        if (KeWaitForSingleObject(&g_ebStop, Executive, KernelMode, FALSE, &second) == STATUS_SUCCESS) {
            goto out;
        }
    }
    EbNote("boot: firmware wait seconds", i);
    EbNote("boot: zap present", EbFileThere(L"\\SystemRoot\\System32\\drivers\\elish-gpu\\a650_zap.elf"));
    if (i >= 120) {
        EbNote("boot: firmware never readable, no bring-up", 0);
        goto out;
    }
    // The PEP only ever ran GmuRunOnce ~38 s after boot (GMU_RUN_PASS 5).  Earlier has never been
    // tried, so B1 keeps that: wait until the uptime reaches BringupDelaySec (default 35, max 300).
    {
        ULONG delay = EbParamRead(L"BringupDelaySec", 35);
        ULONG64 want;

        if (delay > 300u) {
            delay = 300u;
        }
        want = (ULONG64)delay * 10000000ull;
        EbNote("boot: uptime ms before the delay", (ULONG)(KeQueryInterruptTime() / 10000ull));
        while (KeQueryInterruptTime() < want) {
            if (KeWaitForSingleObject(&g_ebStop, Executive, KernelMode, FALSE, &second) == STATUS_SUCCESS) {
                goto out;
            }
        }
        EbNote("boot: uptime ms at GmuRunOnce", (ULONG)(KeQueryInterruptTime() / 10000ull));
    }
    // Q1b: GmuDdrVote 1 = DDR level in the GMU bandwidth table (no apps RSC TCS), 0 / missing = off.
    g_HfiDdrLevel = (EbParamRead(L"GmuDdrVote", 0) == 1u) ? 1u : 0u;
    EbNote("boot: GmuDdrVote (Q1b, 1 = DDR through the GMU)", g_HfiDdrLevel);
    EbNote("boot: GmuRunOnce start", 0);
    ok = GmuRunOnce(EbGmuLog, NULL);
    EbNote("boot: GmuRunOnce done (1 = ok)", ok);
    EbNote("boot: gmu log lines", g_gmuLines);
    EbStartDdr();
out:
    if (gpucc != NULL) {
        MmUnmapIoSpace((PVOID)gpucc, GPUCC_SIZE);
    }
    if (gcc != NULL) {
        MmUnmapIoSpace((PVOID)gcc, PAGE_SIZE);
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

VOID EgBootStart(PUNICODE_STRING Registry, ULONG LoadNo, EG_BOOT_LOG Log)
{
    HANDLE h;
    OBJECT_ATTRIBUTES oa;
    UNICODE_STRING path;

    g_ebLog = Log;
    g_ebLoadNo = LoadNo;
    KeInitializeEvent(&g_ebStop, NotificationEvent, FALSE);
    g_ebParams[0] = 0;
    if (Registry != NULL && Registry->Buffer != NULL &&
        Registry->Length + 16u * sizeof(WCHAR) < sizeof(g_ebParams)) {
        RtlInitEmptyUnicodeString(&path, g_ebParams, sizeof(g_ebParams) - sizeof(WCHAR));
        RtlCopyUnicodeString(&path, Registry);
        if (NT_SUCCESS(RtlAppendUnicodeToString(&path, L"\\Parameters"))) {
            g_ebParams[path.Length / sizeof(WCHAR)] = 0;
        } else {
            g_ebParams[0] = 0;
        }
    }
    g_gmuLog = (CHAR *)ExAllocatePool2(POOL_FLAG_NON_PAGED, EB_GMU_LOG_SIZE, EB_TAG);
    InitializeObjectAttributes(&oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
    if (NT_SUCCESS(PsCreateSystemThread(&h, THREAD_ALL_ACCESS, &oa, NULL, NULL, EbBootThread, NULL))) {
        (VOID)ObReferenceObjectByHandle(h, SYNCHRONIZE, *PsThreadType, KernelMode, &g_ebBootThread, NULL);
        ZwClose(h);
        g_ebStarted = TRUE;
        if (Log != NULL) {
            Log("boot: bring-up thread started", 1);
        }
    } else if (Log != NULL) {
        Log("boot: bring-up thread NOT started", 0);
    }
}

VOID EgBootStop(VOID)
{
    if (!g_ebStarted) {
        return;
    }
    KeSetEvent(&g_ebStop, IO_NO_INCREMENT, FALSE);
    // The bring-up thread can be inside GmuRunOnce (~20 s, not interruptible): wait for it
    // first, it may still start the DDR thread on its way out.
    if (g_ebBootThread != NULL) {
        (VOID)KeWaitForSingleObject(g_ebBootThread, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(g_ebBootThread);
        g_ebBootThread = NULL;
    }
    if (g_ebDdrThread != NULL) {
        (VOID)KeWaitForSingleObject(g_ebDdrThread, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(g_ebDdrThread);
        g_ebDdrThread = NULL;
    }
    if (g_gmuFile != NULL) {
        ZwClose(g_gmuFile);
        g_gmuFile = NULL;
    }
    g_ebStarted = FALSE;
}
