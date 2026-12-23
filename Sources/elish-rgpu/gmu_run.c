// elish: put the pieces together and try to bring the Adreno 650 GMU up once.
// Called from the PEP's log thread, at PASSIVE_LEVEL, minutes after boot, so the file
// system is up and large allocations are possible.  Everything is undone on the way out,
// whether it worked or not: the SMMU stream goes back to 0 and the memory is freed.
//
// The caller's Log writes to \SystemRoot\elish-pep.log, which is rewritten every couple
// of seconds, so the last line in the file after a hang or a reset names the step.
#include <ntddk.h>

#include "gmu_fw.h"
#include "gmu_regs.h"
#include "gmu_boot.h"
#include "gmu_hfi.h"
#include "gpu_smmu.h"
#include "gmu_run.h"
#include "gpu_cp.h"

#define GMU_RUN_TAG         'rumG'

// HFI is off until the message sequence is the one the a650 firmware expects.
// v0.24: HFI off.  v0.21-v0.23 reset at 2:07-2:08 every time, wherever the sequence was
// (50 ms after the poke, 5 ms after it, or 2 s after a full stop): time-based, not HFI.
// The monitor below watches the GMU alone to see when it dies and which bit goes first.
#define ELISH_GMU_HFI       0
#define ELISH_GMU_KEEP_AFTER_HFI 1  // v0.23: skip stop/teardown after HFI (see below)
#define ELISH_GMU_MONITOR   1
#define GMU_MON_STEPS       160     // x 50 ms = 8 s

#define GMU_MON_REG(gmu, dword) \
    READ_REGISTER_ULONG((volatile ULONG *)((gmu)->Mmio + ((dword) << 2)))
#define GMU_AO_HOST_INTR_STATUS_DW  0x9305u     // bit 0 WDOG_BITE, 3 FENCE_ERR, 5 AHB err
#define GMU_GMU2HOST_INTR_INFO_DW   0x5192u     // bit 23 CM3_FAULT
#define GMU_AHB_FENCE_STATUS_DW     0x9313u
#define GMU_FW_INIT_RESULT_DW       0x501Cu
#define GMU_RSCC_CONTROL_ACK_DW     0x9308u
#define GMU_AO_COUNTER_L_DW         0x5088u
#define GMU_HFI_CTRL_STATUS_DW      0x5180u

// Watch the GMU for Steps x 50 ms.  Each register is logged when it changes, a tick every
// 100 ms ((phase << 16) | step), and the always-on counter (19.2 MHz) every second, so the
// last lines on disk say when the SoC died and what changed just before.
static VOID GmuRunMonitor(VOID (*log)(PVOID, const CHAR *, ULONG), PVOID logContext,
                          GMU_CONTEXT *gmu, GPU_SMMU_CONTEXT *smmu, ULONG steps, ULONG phase)
{
    ULONG lastFsr = 0xFFFFFFFFu, fsr;
    static const ULONG regs[6] = {
        GMU_AO_HOST_INTR_STATUS_DW, GMU_GMU2HOST_INTR_INFO_DW, GMU_AHB_FENCE_STATUS_DW,
        GMU_FW_INIT_RESULT_DW, GMU_RSCC_CONTROL_ACK_DW, GMU_HFI_CTRL_STATUS_DW,
    };
    static const CHAR *names[6] = {
        "mon ao host intr status", "mon gmu2host intr info", "mon ahb fence status",
        "mon fw init result", "mon rscc control ack", "mon hfi ctrl status",
    };
    ULONG last[6] = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu,
                      0xFFFFFFFFu };
    LARGE_INTEGER step50ms;
    ULONG step, r, value;

    log(logContext, "mon phase", phase);
    step50ms.QuadPart = -500000;
    for (step = 0; step < steps; step++) {
        for (r = 0; r < 6; r++) {
            value = GMU_MON_REG(gmu, regs[r]);
            if (value != last[r]) {
                log(logContext, names[r], value);
                last[r] = value;
            }
        }
        // Our bank's fault status: TF (bit 1) / PF (bit 3) with FAR = a GMU access our
        // tables did not cover.
        fsr = GpuSmmuReadFsr(smmu);
        if (fsr != lastFsr) {
            log(logContext, "mon smmu cb fsr", fsr);
            log(logContext, "mon smmu cb far lo", GpuSmmuReadFarLo(smmu));
            lastFsr = fsr;
        }
        if ((step % 2u) == 0) {
            log(logContext, "mon tick", (phase << 16) | step);
        }
        if ((step % 20u) == 0) {
            log(logContext, "mon ao counter", GMU_MON_REG(gmu, GMU_AO_COUNTER_L_DW));
        }
        KeDelayExecutionThread(KernelMode, FALSE, &step50ms);
    }
}

// One hardware translation: logs the GMU address, the PAR the SMMU returned (low and high
// words) and the physical address the CPU sees for that memory (0 for an unmapped probe).
// v0.28: our bank's fault registers, logged whenever they change, from inside the HFI wait
// (right after the doorbell and every 5 ms).
typedef struct _GMU_RUN_POLL {
    VOID (*Log)(PVOID, const CHAR *, ULONG);
    PVOID LogContext;
    GPU_SMMU_CONTEXT *Smmu;
    ULONG Fsr, Far, Fsynr0, Calls;
} GMU_RUN_POLL;

static GMU_RUN_POLL g_poll;

static VOID GmuRunPollSmmu(PVOID context)
{
    GMU_RUN_POLL *poll = (GMU_RUN_POLL *)context;
    ULONG fsr = GpuSmmuReadFsr(poll->Smmu);
    ULONG far = GpuSmmuReadFarLo(poll->Smmu);
    ULONG fsynr0 = GpuSmmuReadFsynr0(poll->Smmu);

    poll->Calls++;
    if (poll->Calls == 1 || fsr != poll->Fsr || far != poll->Far || fsynr0 != poll->Fsynr0) {
        poll->Log(poll->LogContext, "poll call", poll->Calls);
        poll->Log(poll->LogContext, "poll fsr", fsr);
        poll->Log(poll->LogContext, "poll far lo", far);
        poll->Log(poll->LogContext, "poll fsynr0", fsynr0);
        poll->Fsr = fsr;
        poll->Far = far;
        poll->Fsynr0 = fsynr0;
    }
}

static VOID GmuRunCheckXlate(VOID (*log)(PVOID, const CHAR *, ULONG), PVOID logContext,
                             GPU_SMMU_CONTEXT *smmu, ULONG gmuAddress, PVOID virt)
{
    ULONGLONG par = GpuSmmuTranslate(smmu, gmuAddress);
    PHYSICAL_ADDRESS expected;

    expected.QuadPart = 0;
    if (virt != NULL) {
        expected = MmGetPhysicalAddress(virt);
    }
    log(logContext, "xlate gmu address", gmuAddress);
    log(logContext, "  par lo", (ULONG)par);
    log(logContext, "  par hi", (ULONG)(par >> 32));
    log(logContext, "  cpu physical lo", (ULONG)expected.QuadPart);
    log(logContext, "  cpu physical hi", (ULONG)((ULONGLONG)expected.QuadPart >> 32));
}

// How many words of a buffer are non-zero, and the first four.  Used after the HFI
// attempt to see whether the GMU wrote anything into memory we gave it.
static VOID GmuRunReportMemory(VOID (*log)(PVOID, const CHAR *, ULONG), PVOID logContext,
                               const CHAR *name, PVOID virt, ULONG bytes)
{
    const ULONG *words = (const ULONG *)virt;
    ULONG count = bytes / sizeof(ULONG), nonzero = 0, first = 0xFFFFFFFFu, i;

    if (virt == NULL) {
        return;
    }
    for (i = 0; i < count; i++) {
        if (words[i] != 0) {
            if (nonzero == 0) {
                first = i;
            }
            nonzero++;
        }
    }
    log(logContext, name, nonzero);
    log(logContext, "  first non-zero word index", first);
    if (nonzero != 0) {
        log(logContext, "  word", words[first]);
        if (first + 1 < count) {
            log(logContext, "  word", words[first + 1]);
        }
    }
}

// GMU address space, as Linux lays it out for the a650 family.
#define GMU_ICACHE_ADDRESS  0x00004000u
#define GMU_ICACHE_SIZE     (0x1000000u - 0x4000u)      // 16 MB - 16 KB
#define GMU_DUMMY_ADDRESS   0x60000000u
#define GMU_DUMMY_SIZE      0x1000u
#define GMU_LOG_ADDRESS     0x60001000u
#define GMU_LOG_SIZE        0x4000u
#define GMU_HFI_ADDRESS     0x60005000u
#define GMU_HFI_SIZE        0x4000u

// Page tables: one level 1, one level 2 per gigabyte touched, one level 3 per 2 MB.
// 16 MB of icache needs 8, the 0x60000000 regions 1 more, plus the two level 2 tables.
#define GMU_TABLE_SIZE      0x20000u                    // 128 KB, generous

// A650 chip id as the GMU wants it: upper 16 bits of the chip id, minor in bits 15-12,
// patch in bits 11-8.  Linux reads the chip id from the hardware once GX is on; until
// then this is the published value for A650 (6.5.0.0), so it stays a guess.
// v0.31: the device tree compatible is "qcom,adreno-650.2" (core 6, major 5, minor 0,
// patch 2), which Linux turns into 0x06050200.  v0.30 sent 0x06050000 and the GMU ACKed
// the perf and bw tables but never answered CORE_FW_START, the first message that needs
// to know which chip it runs on.
#define GMU_CHIP_ID_A650    0x06050200u

// v0.31: every non-zero word (index, value) of a buffer, up to Max, to read what the GMU
// wrote into its log buffer.
static VOID GmuRunDumpWords(VOID (*log)(PVOID, const CHAR *, ULONG), PVOID logContext,
                            const CHAR *name, PVOID virt, ULONG bytes, ULONG max)
{
    const ULONG *words = (const ULONG *)virt;
    ULONG count = bytes / sizeof(ULONG), shown = 0, i;

    if (virt == NULL) {
        return;
    }
    log(logContext, name, bytes);
    for (i = 0; i < count && shown < max; i++) {
        if (words[i] != 0) {
            log(logContext, "  idx", i);
            log(logContext, "  val", words[i]);
            shown++;
        }
    }
}

typedef struct _GMU_RUN_MEMORY {
    PMDL Mdl;
    PVOID Virtual;
    ULONG Size;
} GMU_RUN_MEMORY;

static BOOLEAN GmuRunAllocPages(GMU_RUN_MEMORY *memory, ULONG size)
{
    PHYSICAL_ADDRESS low, high, skip;

    low.QuadPart = 0;
    high.QuadPart = 0xFFFFFFFFull;      // the GMU's output addresses are 32-bit
    skip.QuadPart = 0;
    memory->Size = size;
    memory->Mdl = MmAllocatePagesForMdlEx(low, high, skip, size, MmNonCached,
                                          MM_ALLOCATE_FULLY_REQUIRED);
    if (memory->Mdl == NULL) {
        return FALSE;
    }
    memory->Virtual = MmMapLockedPagesSpecifyCache(memory->Mdl, KernelMode, MmNonCached,
                                                   NULL, FALSE, NormalPagePriority);
    if (memory->Virtual == NULL) {
        MmFreePagesFromMdl(memory->Mdl);
        ExFreePool(memory->Mdl);
        memory->Mdl = NULL;
        return FALSE;
    }
    RtlZeroMemory(memory->Virtual, size);
    return TRUE;
}

static VOID GmuRunFreePages(GMU_RUN_MEMORY *memory)
{
    if (memory->Mdl == NULL) {
        return;
    }
    if (memory->Virtual != NULL) {
        MmUnmapLockedPages(memory->Virtual, memory->Mdl);
        memory->Virtual = NULL;
    }
    MmFreePagesFromMdl(memory->Mdl);
    ExFreePool(memory->Mdl);
    memory->Mdl = NULL;
}

// Map every page of an MDL-backed region, which need not be physically contiguous.
static BOOLEAN GmuRunMapRegion(GPU_SMMU_CONTEXT *smmu, GMU_RUN_MEMORY *memory,
                               ULONG gmuAddress)
{
    PPFN_NUMBER pfn = MmGetMdlPfnArray(memory->Mdl);
    ULONG pages = memory->Size / PAGE_SIZE;
    ULONG i;

    for (i = 0; i < pages; i++) {
        PHYSICAL_ADDRESS physical;

        physical.QuadPart = ((ULONGLONG)pfn[i]) << PAGE_SHIFT;
        if (!GpuSmmuMap(smmu, gmuAddress + i * PAGE_SIZE, physical, PAGE_SIZE)) {
            return FALSE;
        }
    }
    return TRUE;
}

// Read the GMU firmware from a file the install job put next to the driver.
static BOOLEAN GmuRunReadFirmware(GMU_LOG log, PVOID logContext,
                                  UCHAR **image, ULONG *length)
{
    static const UNICODE_STRING path =
        RTL_CONSTANT_STRING(L"\\SystemRoot\\System32\\drivers\\elish-gpu\\a650_gmu.bin");
    OBJECT_ATTRIBUTES attributes;
    IO_STATUS_BLOCK io;
    FILE_STANDARD_INFORMATION info;
    HANDLE file;
    NTSTATUS status;
    UCHAR *buffer;

    InitializeObjectAttributes(&attributes, (PUNICODE_STRING)&path,
                               OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    status = ZwCreateFile(&file, GENERIC_READ | SYNCHRONIZE, &attributes, &io, NULL,
                          FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ, FILE_OPEN,
                          FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE,
                          NULL, 0);
    if (!NT_SUCCESS(status)) {
        log(logContext, "gmu firmware file missing, status", (ULONG)status);
        return FALSE;
    }
    status = ZwQueryInformationFile(file, &io, &info, sizeof(info),
                                    FileStandardInformation);
    if (!NT_SUCCESS(status) || info.EndOfFile.QuadPart == 0 ||
        info.EndOfFile.QuadPart > 0x100000) {
        log(logContext, "gmu firmware size rejected", (ULONG)info.EndOfFile.QuadPart);
        ZwClose(file);
        return FALSE;
    }
    *length = (ULONG)info.EndOfFile.QuadPart;
    buffer = ExAllocatePoolWithTag(NonPagedPoolNx, *length, GMU_RUN_TAG);
    if (buffer == NULL) {
        ZwClose(file);
        return FALSE;
    }
    status = ZwReadFile(file, NULL, NULL, NULL, &io, buffer, *length, NULL, NULL);
    ZwClose(file);
    if (!NT_SUCCESS(status) || io.Information != *length) {
        log(logContext, "gmu firmware read failed, status", (ULONG)status);
        ExFreePoolWithTag(buffer, GMU_RUN_TAG);
        return FALSE;
    }
    log(logContext, "gmu firmware bytes", *length);
    *image = buffer;
    return TRUE;
}

static volatile UCHAR *GmuRunMap(ULONGLONG physical, ULONG size)
{
    PHYSICAL_ADDRESS pa;

    pa.QuadPart = (LONGLONG)physical;
    return MmMapIoSpaceEx(pa, size, PAGE_READWRITE | PAGE_NOCACHE);
}

// One attempt.  Returns TRUE only when the GMU firmware reported that it initialized.
BOOLEAN GmuRunOnce(GMU_LOG log, PVOID logContext)
{
    GPU_SMMU_CONTEXT smmu;
    GMU_CONTEXT gmu;
    GMU_RUN_MEMORY tables = { 0 }, icache = { 0 }, dummy = { 0 };
    GMU_RUN_MEMORY gmulog = { 0 }, hfi = { 0 };
    PHYSICAL_ADDRESS tablePhysical;
    UCHAR *image = NULL;
    ULONG length = 0;
    BOOLEAN started = FALSE, committed = FALSE;

    RtlZeroMemory(&smmu, sizeof(smmu));
    RtlZeroMemory(&gmu, sizeof(gmu));
    // Which build is actually loaded.  v0.20's log was indistinguishable from v0.19's and
    // it cost a whole device cycle to prove which one had run; never again.
    log(logContext, "gmu build", 0x41);
    log(logContext, "gmu run start", 0);

    if (!GmuRunReadFirmware(log, logContext, &image, &length)) {
        return FALSE;
    }

    // Page tables must be contiguous: the mapping code converts a table's physical
    // address back to a virtual one by offset within the block.
    tables.Size = GMU_TABLE_SIZE;
    {
        PHYSICAL_ADDRESS low, high, boundary;

        low.QuadPart = 0;
        high.QuadPart = 0xFFFFFFFFull;
        boundary.QuadPart = 0;
        tables.Virtual = MmAllocateContiguousMemorySpecifyCache(
            tables.Size, low, high, boundary, MmNonCached);
    }
    if (tables.Virtual == NULL) {
        log(logContext, "gmu page table alloc failed", tables.Size);
        goto out;
    }
    RtlZeroMemory(tables.Virtual, tables.Size);
    tablePhysical = MmGetPhysicalAddress(tables.Virtual);
    log(logContext, "gmu page tables at", (ULONG)tablePhysical.QuadPart);

    if (!GmuRunAllocPages(&icache, GMU_ICACHE_SIZE) ||
        !GmuRunAllocPages(&dummy, GMU_DUMMY_SIZE) ||
        !GmuRunAllocPages(&gmulog, GMU_LOG_SIZE) ||
        !GmuRunAllocPages(&hfi, GMU_HFI_SIZE)) {
        log(logContext, "gmu memory alloc failed", 0);
        goto out;
    }
    log(logContext, "gmu memory allocated", GMU_ICACHE_SIZE);

    smmu.Mmio = GmuRunMap(GPU_SMMU_BASE, GPU_SMMU_SIZE);
    gmu.Mmio = GmuRunMap(GMU_BASE, GMU_SIZE);
    gmu.Rscc = GmuRunMap(GMU_RSCC_BASE, GMU_RSCC_SIZE);
    gmu.Pdc = GmuRunMap(GMU_PDC_BASE, GMU_PDC_SIZE);
    if (smmu.Mmio == NULL || gmu.Mmio == NULL || gmu.Rscc == NULL || gmu.Pdc == NULL) {
        log(logContext, "gmu register map failed", 0);
        goto out;
    }
    log(logContext, "gmu registers mapped", 0);

    smmu.TableVirtual = tables.Virtual;
    smmu.TablePhysical = tablePhysical;
    smmu.TableSize = tables.Size;
    smmu.ContextBank = 0;
    smmu.Log = log;
    smmu.LogContext = logContext;

    if (!GpuSmmuBegin(&smmu) ||
        !GmuRunMapRegion(&smmu, &icache, GMU_ICACHE_ADDRESS) ||
        !GmuRunMapRegion(&smmu, &dummy, GMU_DUMMY_ADDRESS) ||
        !GmuRunMapRegion(&smmu, &gmulog, GMU_LOG_ADDRESS) ||
        !GmuRunMapRegion(&smmu, &hfi, GMU_HFI_ADDRESS)) {
        log(logContext, "gmu smmu mapping failed", 0);
        goto out;
    }
    log(logContext, "gmu smmu tables built, bytes used", smmu.TableUsed);

    GpuSmmuDumpGlobal(&smmu);
    if (!GpuSmmuCommit(&smmu, GPU_SMMU_SID_GMU, GPU_SMMU_SID_MASK)) {
        log(logContext, "gmu smmu commit failed", 0);
        goto out;
    }
    committed = TRUE;

    // Does the SMMU itself agree with our tables?  Translate a few GMU addresses through
    // the bank and compare with where the CPU put the memory.
    GmuRunCheckXlate(log, logContext, &smmu, GMU_ICACHE_ADDRESS, icache.Virtual);
    GmuRunCheckXlate(log, logContext, &smmu, GMU_DUMMY_ADDRESS, dummy.Virtual);
    GmuRunCheckXlate(log, logContext, &smmu, GMU_LOG_ADDRESS, gmulog.Virtual);
    GmuRunCheckXlate(log, logContext, &smmu, GMU_HFI_ADDRESS, hfi.Virtual);
    GmuRunCheckXlate(log, logContext, &smmu, GMU_HFI_ADDRESS + 0x1000u,
                     (UCHAR *)hfi.Virtual + 0x1000u);
    GmuRunCheckXlate(log, logContext, &smmu, GMU_HFI_ADDRESS + 0x2000u,
                     (UCHAR *)hfi.Virtual + 0x2000u);
    GmuRunCheckXlate(log, logContext, &smmu, 0x50000000u, NULL);  // unmapped: must fault

    gmu.IcacheVirtual = (UCHAR *)icache.Virtual;
    gmu.IcacheGmuAddress = GMU_ICACHE_ADDRESS;
    gmu.IcacheSize = GMU_ICACHE_SIZE;
    gmu.HfiVirtual = (UCHAR *)hfi.Virtual;
    gmu.HfiGmuAddress = GMU_HFI_ADDRESS;
    gmu.LogGmuAddress = GMU_LOG_ADDRESS;
    gmu.LogSize = GMU_LOG_SIZE;
    gmu.GmuChipId = GMU_CHIP_ID_A650;
    gmu.Log = log;
    gmu.LogContext = logContext;

    // v0.29: the GMU reads the HFI table at boot, so it must be in place first.  And from
    // here on every fault stalls in the SMMU instead of terminating: v0.28 showed a
    // stalled fault leaves the tablet alive and names the address.
    GmuHfiPrepare(&gmu);
    GpuSmmuSetStallOnFault(&smmu);
    started = GmuBoot(&gmu, image, length);
    log(logContext, "gmu boot returned", started);
    // Whether it came up or not: did the GMU ask for memory the tables do not cover?
    GpuSmmuReportFaults(&smmu);

#if ELISH_GMU_MONITOR
    if (started) {
        // v0.24: the GMU alone ran 8 s (and the tablet 4 min) with nothing changing.  v0.25
        // adds the HFI bring-up one step at a time, watching between steps, to find which
        // step starts the countdown to the reset and how long it takes.
        // v0.25: phases 0-2 all survived; the reset follows the first doorbell within
        // 5 ms to ~2 s.  v0.26 shortens 0-2 and, before the doorbell, turns the context
        // fault interrupt off (recording stays on): if the reset is that interrupt landing
        // somewhere that cannot take it, the tablet lives and FSR/FAR name the address.
        GmuRunMonitor(log, logContext, &gmu, &smmu, 2, 0);    // 100 ms settle
        GmuHfiStep1Unmask(&gmu);
        GmuRunMonitor(log, logContext, &gmu, &smmu, 2, 1);    // 100 ms after unmasking
        if (GmuHfiStep2CtrlInit(&gmu)) {
            GmuRunMonitor(log, logContext, &gmu, &smmu, 2, 2);    // 100 ms after CTRL_INIT
            // v0.27 had the axi clock on and still reset within ~5 ms of the doorbell.
            // v0.28: take the HFI table and both queues out of the tables and make faults
            // stall, so the GMU's first access to them is held in the SMMU and never
            // reaches DDR.  No reset + FSR SS/TF with FAR 0x60005xxx-0x60007xxx = the DDR
            // access itself (its PA / its permission) is what kills the SoC.  Reset anyway
            // = something else the GMU does after the doorbell.
            // v0.29: queues stay mapped (the table is now laid out before boot); faults
            // still stall (set before boot).
            g_poll.Log = log;
            g_poll.LogContext = logContext;
            g_poll.Smmu = &smmu;
            g_HfiPollContext = &g_poll;
            g_HfiPollHook = GmuRunPollSmmu;
            {
                // v0.27: the GPU bus clocks as they are right before the doorbell
                // (bit 31 = clock off).  0x71154 axi is the one v0.26 never enabled.
                PHYSICAL_ADDRESS gccPa;
                volatile UCHAR *gcc;

                gccPa.QuadPart = 0x171000;
                gcc = (volatile UCHAR *)MmMapIoSpaceEx(gccPa, PAGE_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
                if (gcc != NULL) {
                    log(logContext, "gcc ddrss gpu axi cbcr", READ_REGISTER_ULONG((volatile ULONG *)(gcc + 0x154)));
                    log(logContext, "gcc gpu memnoc gfx cbcr", READ_REGISTER_ULONG((volatile ULONG *)(gcc + 0x00C)));
                    log(logContext, "gcc gpu snoc dvm cbcr", READ_REGISTER_ULONG((volatile ULONG *)(gcc + 0x018)));
                    MmUnmapIoSpace((PVOID)gcc, PAGE_SIZE);
                }
            }
            // v0.29: the perf table was ACKed (HFI works).  v0.30 sends the rest of Linux's
            // start sequence, watching 1 s after each message: 4 bw table, 5 core fw
            // start, 6 start.  Stops at the first one that is not acked.
            if (GmuHfiStep3Send(&gmu)) {
                ULONG step;

                GmuRunMonitor(log, logContext, &gmu, &smmu, 2, 3);
                for (step = 4; step <= 6; step++) {
                    if (!GmuHfiStepMessage(&gmu, step)) {
                        log(logContext, "hfi step failed", step);
                        break;
                    }
                    GmuRunMonitor(log, logContext, &gmu, &smmu, 2, step);
                }
                // v0.32: all four start messages ACKed.  v0.33: pick the lowest real
                // frequency (HFI set freq, index 1), then ask the GMU for GX power
                // (OOB GPU_SET) and look at the GX GDSC.  A GPU register is read only
                // when the GDSC says the rail is on.
                if (step == 7 && GmuHfiStepMessage(&gmu, 7)) {
                    PHYSICAL_ADDRESS pa;
                    volatile UCHAR *gpucc, *gpu;
                    BOOLEAN oob;
                    ULONG gx = 0;

                    GmuRunMonitor(log, logContext, &gmu, &smmu, 2, 7);
                    pa.QuadPart = 0x03D90000;
                    gpucc = (volatile UCHAR *)MmMapIoSpaceEx(pa, 0x2000, PAGE_READWRITE | PAGE_NOCACHE);
                    if (gpucc != NULL) {
                        log(logContext, "gx gdscr before oob", READ_REGISTER_ULONG((volatile ULONG *)(gpucc + 0x100C)));
                    }
                    oob = GmuHfiOobGpuSet(&gmu);
                    log(logContext, "oob gpu set result", oob);
                    GmuRunMonitor(log, logContext, &gmu, &smmu, 6, 8);    // 300 ms for GX to settle
                    if (gpucc != NULL) {
                        gx = READ_REGISTER_ULONG((volatile ULONG *)(gpucc + 0x100C));
                        log(logContext, "gx gdscr after oob", gx);
                        log(logContext, "gpucc gx gmu cbcr", READ_REGISTER_ULONG((volatile ULONG *)(gpucc + 0x1064)));
                        MmUnmapIoSpace((PVOID)gpucc, 0x2000);
                    }
                    log(logContext, "sptprac status after oob",
                        READ_REGISTER_ULONG((volatile ULONG *)(gmu.Mmio + (0x50D0u << 2))));
                    if (oob && (gx & 0x80000000u) != 0) {
                        pa.QuadPart = 0x03D00000;
                        gpu = (volatile UCHAR *)MmMapIoSpaceEx(pa, 0x1000, PAGE_READWRITE | PAGE_NOCACHE);
                        if (gpu != NULL) {
                            log(logContext, "about to read gpu rbbm status", 0);
                            log(logContext, "gpu rbbm status", READ_REGISTER_ULONG((volatile ULONG *)(gpu + (0x210u << 2))));
                            MmUnmapIoSpace((PVOID)gpu, 0x1000);
                        }
                        // v0.34: GX is on - SQE, CP start, first command.
                        log(logContext, "cp run returned", GpuCpRun(log, logContext, smmu.Mmio));
                    } else {
                        log(logContext, "gx not on, gpu not read", gx);
                    }
                }
            }
            g_HfiPollHook = NULL;
            GmuRunMonitor(log, logContext, &gmu, &smmu, 4, 7);    // 200 ms after the last message
            GpuSmmuReportFaults(&smmu);
            GmuRunReportMemory(log, logContext, "gmu log buffer", gmulog.Virtual, GMU_LOG_SIZE);
            GmuRunReportMemory(log, logContext, "hfi response ring",
                               (UCHAR *)hfi.Virtual + 0x2000u, 0x1000u);
            GmuRunDumpWords(log, logContext, "dump gmu log buffer", gmulog.Virtual,
                            GMU_LOG_SIZE, 0x80);
            GmuRunDumpWords(log, logContext, "dump hfi response ring",
                            (UCHAR *)hfi.Virtual + 0x2000u, 0x1000u, 0x40);
            log(logContext, "end fw init result",
                READ_REGISTER_ULONG((volatile ULONG *)(gmu.Mmio + (0x501Cu << 2))));
        }
        log(logContext, "mon all phases survived", 1);
        GpuSmmuReportFaults(&smmu);
#if ELISH_GMU_KEEP_AFTER_HFI
        log(logContext, "gmu left running, no stop, no teardown", 1);
        return started;
#endif
    }
#endif

#if ELISH_GMU_HFI
    if (started) {
        ULONG version = 0;

        // Two-way messaging.  A failure here leaves the GMU running; the teardown
        // below still puts the SMMU back.
        //
        // Off by default since v0.18: with v0.17 the GMU booted and then the tablet
        // froze right after an unanswered FW_VERSION message.  That message belongs to
        // Linux's legacy HFI path and the a650 firmware probably does not implement it,
        // so this needs the real non-legacy sequence (perf table, bw table,
        // core_fw_start, start) before it is turned on again.
        log(logContext, "hfi start", 0);
        if (GmuHfiStart(&gmu, &version)) {
            log(logContext, "hfi ok, gmu firmware version", version);
        } else {
            log(logContext, "hfi failed", 0);
        }

        // v0.22: the GMU never moved the command read index in 200 ms, while every
        // register and structure matches Linux.  So: can the GMU reach our memory at all?
        // It writes trace into its log buffer (PWR_COL_CP_MSG points there) and would write
        // the read index and responses into the HFI region.  Non-zero words in the log
        // buffer mean its DDR writes through the SMMU land where we look.
        GpuSmmuReportFaults(&smmu);
        GmuRunReportMemory(log, logContext, "gmu log buffer", gmulog.Virtual, GMU_LOG_SIZE);
        GmuRunReportMemory(log, logContext, "gmu dummy page", dummy.Virtual, GMU_DUMMY_SIZE);
        GmuRunReportMemory(log, logContext, "hfi response ring",
                           (UCHAR *)hfi.Virtual + 0x2000u, 0x1000u);

#if ELISH_GMU_KEEP_AFTER_HFI
        // v0.19-v0.22 all reset within about 2 s of the stop and teardown that follow an
        // HFI attempt, while v0.18 (no HFI) stopped and tore down cleanly.  Leave the GMU
        // running, its memory allocated and the SMMU context in place to see whether the
        // teardown is what kills the SoC.  This leaks about 16 MB, once.
        log(logContext, "gmu left running, no stop, no teardown", 1);
        return started;
#endif
    }
#endif

    // Leave the GMU down: its memory and the SMMU context go away below, so it must
    // not keep running against mappings that are about to disappear.
    if (gmu.Mmio != NULL && gmu.Rscc != NULL) {
        GmuStop(&gmu);
    }

out:
    if (committed) {
        GpuSmmuTeardown(&smmu);
        log(logContext, "gmu smmu torn down", 0);
    }
    if (smmu.Mmio != NULL) {
        MmUnmapIoSpace((PVOID)smmu.Mmio, GPU_SMMU_SIZE);
    }
    if (gmu.Mmio != NULL) {
        MmUnmapIoSpace((PVOID)gmu.Mmio, GMU_SIZE);
    }
    if (gmu.Rscc != NULL) {
        MmUnmapIoSpace((PVOID)gmu.Rscc, GMU_RSCC_SIZE);
    }
    if (gmu.Pdc != NULL) {
        MmUnmapIoSpace((PVOID)gmu.Pdc, GMU_PDC_SIZE);
    }
    GmuRunFreePages(&hfi);
    GmuRunFreePages(&gmulog);
    GmuRunFreePages(&dummy);
    GmuRunFreePages(&icache);
    if (tables.Virtual != NULL) {
        MmFreeContiguousMemory(tables.Virtual);
    }
    if (image != NULL) {
        ExFreePoolWithTag(image, GMU_RUN_TAG);
    }
    log(logContext, "gmu run done", started);
    return started;
}
