/*
 * gpu_bringup.c - Self-contained Adreno 650 hardware bring-up for elishrgpu.sys.
 *
 * Decoupled from qcpep.sys: enables GCC/GPUCC CX clocks & GDSC, sets up GPU SMMU
 * (MMU1 @0x03DA0000) with 36-bit PA, boots the GMU (a650_gmu.bin) + HFI + GX rail,
 * authenticates a650_zap.elf via SCM PAS(13), loads a650_sqe.fw, initializes CP ring
 * and hands live pointers directly to the WDDM KMD.
 */
#include <ntddk.h>
#include <ntstrsafe.h>

#include "gpu_bringup.h"
#include "gmu_fw.h"
#include "gmu_regs.h"
#include "gmu_boot.h"
#include "gmu_hfi.h"
#include "gpu_smmu.h"

#define BRINGUP_LOG(fmt, ...) \
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "elishrgpu: " fmt "\n", __VA_ARGS__)

#define BRINGUP_TAG             'gBlE'

/* Hardware MMIO bases (SM8250 / elish) */
#define GCC_BASE                0x00100000ull
#define GCC_SIZE                0x00080000u
#define GCC_GPU_CFG_AHB         0x00071004u
#define GCC_GPU_MEMNOC_GFX      0x0007100Cu
#define GCC_GPU_SNOC_DVM        0x00071018u
#define GCC_DDRSS_GPU_AXI       0x00071154u

#define GPUCC_BASE              0x03D90000ull
#define GPUCC_SIZE              0x00006000u
#define GPUCC_GX_GDSCR          0x0000100Cu
#define GPUCC_CX_GDSCR          0x0000106Cu
#define GPUCC_CX_GMU_CBCR       0x00001098u
#define GPUCC_CXO_CBCR          0x0000109Cu
#define GPUCC_CX_GDS_HW_CTRL    0x00001540u

#define GPU_BASE                0x03D00000ull
#define GPU_SIZE                0x00040000u

#define CBCR_ENABLE             (1u << 0)
#define CBCR_CLK_OFF            (1u << 31)
#define GDSC_SW_COLLAPSE        (1u << 0)
#define GDSC_PWR_ON             (1u << 31)

/* GMU address space */
#define GMU_ICACHE_ADDRESS      0x00004000u
#define GMU_ICACHE_SIZE         (0x01000000u - 0x4000u)
#define GMU_DUMMY_ADDRESS       0x60000000u
#define GMU_DUMMY_SIZE          0x00001000u
#define GMU_LOG_ADDRESS         0x60001000u
#define GMU_LOG_SIZE            0x00004000u
#define GMU_HFI_ADDRESS         0x60005000u
#define GMU_HFI_SIZE            0x00004000u
#define GMU_TABLE_SIZE          0x00020000u
#define GMU_CHIP_ID_A650        0x06050200u

/* CP virtual addresses in SMMU bank 1 */
#define GPU_VA_SQE              0x01000000u
#define GPU_VA_RING             0x01100000u
#define GPU_VA_SCRATCH          0x01200000u
#define GPU_RING_SIZE           0x00008000u
#define GPU_TABLE_SIZE          0x00008000u
#define GPU_SID                 0u
#define GPU_SID_MASK            0x0401u

/* GPU CP / RBBM / UCHE / GBIF registers (dword offsets) */
#define RBBM_GBIF_CLIENT_QOS_CNTL   0x0011u
#define RBBM_GBIF_HALT              0x0016u
#define GBIF_HALT                   0x3C45u
#define RBBM_PERFCTR_GPU_BUSY_MASKED 0x050Bu
#define CP_SET_SECURE_MODE          0x66u
#define RBBM_INTERFACE_HANG_INT_CNTL 0x001Fu
#define RBBM_INT_0_MASK             0x0038u
#define RBBM_STATUS                 0x0210u
#define RBBM_PERFCTR_CNTL           0x0500u
#define CP_RB_BASE                  0x0800u
#define CP_RB_CNTL                  0x0802u
#define CP_RB_RPTR                  0x0806u
#define CP_RB_WPTR                  0x0807u
#define CP_SQE_CNTL                 0x0808u
#define CP_HW_FAULT                 0x0821u
#define CP_SQE_INSTR_BASE           0x0830u
#define CP_ADDR_MODE_CNTL           0x0842u
#define CP_APRIV_CNTL               0x0844u
#define CP_ROQ_THRESHOLDS_1         0x08C1u
#define CP_ROQ_THRESHOLDS_2         0x08C2u
#define CP_MEM_POOL_SIZE            0x08C3u
#define CP_AHB_CNTL                 0x098Du
#define VSC_ADDR_MODE_CNTL          0x0C01u
#define UCHE_ADDR_MODE_CNTL         0x0E00u
#define UCHE_MODE_CNTL              0x0E01u
#define UCHE_WRITE_RANGE_MAX        0x0E05u
#define UCHE_WRITE_THRU_BASE        0x0E07u
#define UCHE_TRAP_BASE              0x0E09u
#define UCHE_CACHE_WAYS             0x0E17u
#define UCHE_FILTER_CNTL            0x0E18u
#define UCHE_CLIENT_PF              0x0E19u
#define GBIF_QSB_SIDE0              0x3C03u
#define RBBM_SECVID_TRUST_CNTL      0xF400u
#define RBBM_SECVID_TSB_TRUSTED_BASE 0xF800u
#define RBBM_SECVID_TSB_TRUSTED_SIZE 0xF802u
#define RBBM_SECVID_TSB_CNTL        0xF803u
#define RBBM_SECVID_TSB_ADDR_MODE_CNTL 0xF810u

#define CP_RB_CNTL_VALUE            (0x0000020Cu | (1u << 27))
#define CP_NOP                      0x10u
#define CP_MEM_WRITE                0x3Du
#define CP_ME_INIT                  0x48u
#define GPU_MAGIC                   0xC0FFEE01u

/* SCM PAS constants for a650_zap (PAS ID 13) */
#define GPU_PAS_ID                  13u
#define SCM_SIP_STD(svc, cmd)       (0x42000000u | (((svc) & 0xFFu) << 8) | ((cmd) & 0xFFu))
#define SMC_ARG_TYPE_VAL            0u
#define SMC_ARG_TYPE_RW             2u
#define SMC_PARAM_TYPE(n, t)        (((ULONGLONG)(t) & 3ull) << (4 + (n) * 2))

typedef struct _BRINGUP_MEM {
    PMDL Mdl;
    PVOID Virtual;
    ULONG Size;
} BRINGUP_MEM;

typedef struct _SMC_RESULT {
    ULONGLONG X0;
    ULONGLONG X1;
    ULONGLONG X2;
    ULONGLONG X3;
} SMC_RESULT;

/* Declared in gmu_boot.c / gmu_hfi.c / gpu_smmu.c */
static VOID BringupLog(PVOID Context, const CHAR *Name, ULONG Value)
{
    UNREFERENCED_PARAMETER(Context);
    BRINGUP_LOG("%s = 0x%08lX", Name, Value);
}

static volatile UCHAR *MapMmio(ULONGLONG pa, ULONG len)
{
    PHYSICAL_ADDRESS a;
    a.QuadPart = (LONGLONG)pa;
    return (volatile UCHAR *)MmMapIoSpaceEx(a, len, PAGE_READWRITE | PAGE_NOCACHE);
}

static ULONG RegRead(volatile UCHAR *base, ULONG off)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(base + off));
}

static VOID RegWrite(volatile UCHAR *base, ULONG off, ULONG val)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(base + off), val);
}

static BOOLEAN EnableCbcr(volatile UCHAR *base, ULONG off, ULONG extraBits)
{
    ULONG v = RegRead(base, off) | extraBits | CBCR_ENABLE;
    ULONG i;
    RegWrite(base, off, v & ~CBCR_CLK_OFF);
    for (i = 0; i < 500; i++) {
        if ((RegRead(base, off) & CBCR_CLK_OFF) == 0) {
            return TRUE;
        }
        KeStallExecutionProcessor(10);
    }
    return (RegRead(base, off) & CBCR_CLK_OFF) == 0;
}

static BOOLEAN EnableCxClocksAndGdsc(volatile UCHAR *gpucc)
{
    volatile UCHAR *gcc = MapMmio(GCC_BASE, GCC_SIZE);
    ULONG i, val;

    if (gcc == NULL) {
        return FALSE;
    }

    /* Enable GCC GPU bus & AHB clocks */
    (VOID)EnableCbcr(gcc, GCC_GPU_CFG_AHB, 0);
    (VOID)EnableCbcr(gcc, GCC_GPU_MEMNOC_GFX, 0);
    (VOID)EnableCbcr(gcc, GCC_GPU_SNOC_DVM, 0);
    (VOID)EnableCbcr(gcc, GCC_DDRSS_GPU_AXI, 0);
    MmUnmapIoSpace((PVOID)gcc, GCC_SIZE);

    /* Enable GPU CX GDSC */
    val = RegRead(gpucc, GPUCC_CX_GDSCR);
    if ((val & GDSC_PWR_ON) == 0) {
        RegWrite(gpucc, GPUCC_CX_GDSCR, val & ~GDSC_SW_COLLAPSE);
        for (i = 0; i < 1000; i++) {
            if ((RegRead(gpucc, GPUCC_CX_GDSCR) & GDSC_PWR_ON) != 0) {
                break;
            }
            KeStallExecutionProcessor(10);
        }
    }
    if ((RegRead(gpucc, GPUCC_CX_GDSCR) & GDSC_PWR_ON) == 0) {
        BRINGUP_LOG("CX GDSC failed to power on: 0x%08lX", RegRead(gpucc, GPUCC_CX_GDSCR));
        return FALSE;
    }

    if (!EnableCbcr(gpucc, GPUCC_CXO_CBCR, 0)) {
        BRINGUP_LOG("CXO CBCR failed", 0);
        return FALSE;
    }
    /* Switch GMU clock RCG (0x1120/0x1124) to 200 MHz (GPLL0_OUT_MAIN_DIV, src=6, div=1.5 -> 2) */
    {
        ULONG f0 = RegRead(gpucc, 0x1124u);
        RegWrite(gpucc, 0x1124u, (f0 & ~0x71Fu) | (6u << 8) | 2u);
        RegWrite(gpucc, 0x1120u, RegRead(gpucc, 0x1120u) | 1u);
        for (i = 0; i < 500 && (RegRead(gpucc, 0x1120u) & 1u) != 0; i++) {
            KeStallExecutionProcessor(1);
        }
    }
    if (!EnableCbcr(gpucc, GPUCC_CX_GMU_CBCR, 0xFF0u)) {
        BRINGUP_LOG("CX GMU CBCR failed", 0);
        return FALSE;
    }
    (VOID)EnableCbcr(gpucc, 0x5000u, 0); /* GPU_CC_SMMU_VOTE */
    return TRUE;
}

static BOOLEAN AllocPages(BRINGUP_MEM *mem, ULONG size, BOOLEAN below4G)
{
    PHYSICAL_ADDRESS low, high, skip;

    low.QuadPart = 0;
    high.QuadPart = below4G ? 0xFFFFFFFFull : 0xFFFFFFFFFull;
    skip.QuadPart = 0;
    mem->Size = size;
    mem->Mdl = MmAllocatePagesForMdlEx(low, high, skip, size, MmNonCached,
                                       MM_ALLOCATE_FULLY_REQUIRED);
    if (mem->Mdl == NULL) {
        return FALSE;
    }
    mem->Virtual = MmMapLockedPagesSpecifyCache(mem->Mdl, KernelMode, MmNonCached,
                                                NULL, FALSE, NormalPagePriority);
    if (mem->Virtual == NULL) {
        MmFreePagesFromMdl(mem->Mdl);
        ExFreePool(mem->Mdl);
        mem->Mdl = NULL;
        return FALSE;
    }
    RtlZeroMemory(mem->Virtual, size);
    return TRUE;
}

static VOID FreePages(BRINGUP_MEM *mem)
{
    if (mem->Mdl == NULL) {
        return;
    }
    if (mem->Virtual != NULL) {
        MmUnmapLockedPages(mem->Virtual, mem->Mdl);
        mem->Virtual = NULL;
    }
    MmFreePagesFromMdl(mem->Mdl);
    ExFreePool(mem->Mdl);
    mem->Mdl = NULL;
}

static BOOLEAN AllocContiguous(BRINGUP_MEM *mem, ULONG size)
{
    PHYSICAL_ADDRESS low, high, boundary;

    low.QuadPart = 0;
    high.QuadPart = 0xFFFFFFFFull;
    boundary.QuadPart = 0;
    mem->Mdl = NULL;
    mem->Size = size;
    mem->Virtual = MmAllocateContiguousMemorySpecifyCache(size, low, high, boundary, MmNonCached);
    if (mem->Virtual == NULL) {
        return FALSE;
    }
    RtlZeroMemory(mem->Virtual, size);
    return TRUE;
}

static VOID FreeContiguous(BRINGUP_MEM *mem)
{
    if (mem->Virtual != NULL && mem->Mdl == NULL) {
        MmFreeContiguousMemorySpecifyCache(mem->Virtual, mem->Size, MmNonCached);
        mem->Virtual = NULL;
    }
}

static BOOLEAN MapMemToSmmu(GPU_SMMU_CONTEXT *smmu, BRINGUP_MEM *mem, ULONG va)
{
    PPFN_NUMBER pfn = MmGetMdlPfnArray(mem->Mdl);
    ULONG i;

    for (i = 0; i < mem->Size / PAGE_SIZE; i++) {
        PHYSICAL_ADDRESS pa;
        pa.QuadPart = ((ULONGLONG)pfn[i]) << PAGE_SHIFT;
        if (!GpuSmmuMap(smmu, va + i * PAGE_SIZE, pa, PAGE_SIZE)) {
            return FALSE;
        }
    }
    return TRUE;
}

static BOOLEAN ReadKernelFilePath(PCWSTR pathStr, UCHAR **data, ULONG *length)
{
    UNICODE_STRING path;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK io;
    FILE_STANDARD_INFORMATION info;
    HANDLE file = NULL;
    NTSTATUS st;
    UCHAR *buf;

    RtlInitUnicodeString(&path, pathStr);
    InitializeObjectAttributes(&oa, &path, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    st = ZwCreateFile(&file, GENERIC_READ, &oa, &io, NULL, FILE_ATTRIBUTE_NORMAL,
                      FILE_SHARE_READ, FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
    if (!NT_SUCCESS(st)) {
        return FALSE;
    }
    st = ZwQueryInformationFile(file, &io, &info, sizeof(info), FileStandardInformation);
    if (!NT_SUCCESS(st) || info.EndOfFile.QuadPart <= 0 || info.EndOfFile.QuadPart > 0x400000) {
        ZwClose(file);
        return FALSE;
    }
    *length = (ULONG)info.EndOfFile.QuadPart;
    buf = (UCHAR *)ExAllocatePool2(POOL_FLAG_NON_PAGED, *length, BRINGUP_TAG);
    if (buf == NULL) {
        ZwClose(file);
        return FALSE;
    }
    st = ZwReadFile(file, NULL, NULL, NULL, &io, buf, *length, NULL, NULL);
    ZwClose(file);
    if (!NT_SUCCESS(st) || io.Information != *length) {
        ExFreePoolWithTag(buf, BRINGUP_TAG);
        return FALSE;
    }
    *data = buf;
    return TRUE;
}

static BOOLEAN ReadFirmwareFile(PCWSTR primary, PCWSTR fallback, UCHAR **data, ULONG *length)
{
    if (ReadKernelFilePath(primary, data, length)) {
        return TRUE;
    }
    if (fallback != NULL && ReadKernelFilePath(fallback, data, length)) {
        return TRUE;
    }
    return FALSE;
}

/* ---- ARM64 SMC thunk for Qualcomm PAS(13) zap authentication ---- */
static const ULONG g_SmcThunk[] = {
    0xa9be7bfd, /* stp x29,x30,[sp,#-32]! */  0xf9000bf3, /* str x19,[sp,#16] */  0xaa0003f3, /* mov x19,x0 */
    0xa9400660, 0xa9410e62, 0xa9421664, 0xa9431e66,   /* ldp x0..x7,[x19..] */
    0xd4000003, /* smc #0 */
    0xa9000660, 0xa9010e62, 0xa9021664, 0xa9031e66,   /* stp x0..x7,[x19..] */
    0xf9400bf3, /* ldr x19,[sp,#16] */  0xa8c27bfd, /* ldp x29,x30,[sp],#32 */  0xd65f03c0 /* ret */
};
typedef VOID (*SMC_FN)(ULONG64 *regs);
typedef NTSTATUS (NTAPI *FLUSH_ICACHE_FN)(HANDLE, PVOID, SIZE_T);
static PVOID g_SmcMem = NULL;

static BOOLEAN InitSmcThunk(VOID)
{
    UNICODE_STRING fn;
    union { PVOID ptr; FLUSH_ICACHE_FN fn; } fl;
    if (g_SmcMem != NULL) {
        return TRUE;
    }
    g_SmcMem = ExAllocatePool2(POOL_FLAG_NON_PAGED_EXECUTE, sizeof(g_SmcThunk), BRINGUP_TAG);
    if (g_SmcMem == NULL) {
        return FALSE;
    }
    RtlCopyMemory(g_SmcMem, g_SmcThunk, sizeof(g_SmcThunk));
    RtlInitUnicodeString(&fn, L"ZwFlushInstructionCache");
    fl.ptr = MmGetSystemRoutineAddress(&fn);
    KeMemoryBarrier();
    if (fl.fn != NULL) {
        (VOID)fl.fn(NtCurrentProcess(), g_SmcMem, sizeof(g_SmcThunk));
    }
    return TRUE;
}

static BOOLEAN InvokeSmc(ULONGLONG fn, ULONGLONG argInfo, ULONGLONG a1, ULONGLONG a2,
                         ULONGLONG a3, ULONGLONG a4, SMC_RESULT *res)
{
    ULONG64 regs[8];
    ULONG busy = 0;
    union { PVOID ptr; SMC_FN fn; } smc;

    if (!InitSmcThunk()) {
        return FALSE;
    }
    smc.ptr = g_SmcMem;

    for (;;) {
        RtlZeroMemory(regs, sizeof(regs));
        regs[0] = fn;
        regs[1] = argInfo;
        regs[2] = a1;
        regs[3] = a2;
        regs[4] = a3;
        regs[5] = a4;
        smc.fn(regs);
        while (regs[0] == 1) {
            ULONG64 x6 = regs[6];
            regs[0] = 1;
            regs[1] = argInfo;
            regs[2] = a1;
            regs[3] = a2;
            regs[4] = a3;
            regs[5] = a4;
            regs[6] = x6;
            regs[7] = 0;
            smc.fn(regs);
        }
        if ((LONG64)regs[0] == -12 && busy++ < 20) {
            LARGE_INTEGER d;
            d.QuadPart = -300000;
            KeDelayExecutionThread(KernelMode, FALSE, &d);
            continue;
        }
        break;
    }
    if (res != NULL) {
        res->X0 = regs[0];
        res->X1 = regs[1];
        res->X2 = regs[2];
        res->X3 = regs[3];
    }
    return (LONG64)regs[0] >= 0;
}

typedef struct _ELF32_EHDR {
    UCHAR e_ident[16];
    USHORT e_type, e_machine;
    ULONG e_version, e_entry, e_phoff, e_shoff, e_flags;
    USHORT e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx;
} ELF32_EHDR;

typedef struct _ELF32_PHDR {
    ULONG p_type, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_flags, p_align;
} ELF32_PHDR;

#define ZAP_REGION_PA   0x8681A000ull
#define ZAP_REGION_SIZE 0x2000u

static BOOLEAN AuthenticateZapElf(const UCHAR *elf, ULONG elfLen)
{
    const ELF32_EHDR *eh;
    const ELF32_PHDR *ph;
    ULONG i, minAddr = 0xFFFFFFFFu, maxAddr = 0, metaLen, regionSize;
    PHYSICAL_ADDRESS low, high, skip;
    PPHYSICAL_MEMORY_RANGE ranges;
    UCHAR *meta = NULL;
    UCHAR *region = NULL;
    BOOLEAN inRam = FALSE;
    PHYSICAL_ADDRESS metaPa, regionPa;
    SMC_RESULT res;
    BOOLEAN ok = FALSE;

    if (elfLen < sizeof(ELF32_EHDR) || elf[0] != 0x7F || elf[1] != 'E' || elf[2] != 'L' || elf[3] != 'F') {
        BRINGUP_LOG("zap: invalid ELF header", 0);
        return FALSE;
    }
    eh = (const ELF32_EHDR *)elf;
    if (eh->e_phoff + (ULONG)eh->e_phnum * sizeof(ELF32_PHDR) > elfLen || eh->e_phnum == 0) {
        return FALSE;
    }
    ph = (const ELF32_PHDR *)(elf + eh->e_phoff);

    metaLen = sizeof(ELF32_EHDR) + (ULONG)eh->e_phnum * sizeof(ELF32_PHDR);
    for (i = 0; i < eh->e_phnum; i++) {
        if ((ph[i].p_flags & 0x07000000u) == 0x02000000u && ph[i].p_filesz > 0) {
            if (ph[i].p_offset + ph[i].p_filesz <= elfLen) {
                metaLen += ph[i].p_filesz;
            }
        }
        if (ph[i].p_type == 1 && ph[i].p_memsz > 0) {
            if (ph[i].p_paddr < minAddr) minAddr = ph[i].p_paddr;
            if (ph[i].p_paddr + ph[i].p_memsz > maxAddr) maxAddr = ph[i].p_paddr + ph[i].p_memsz;
        }
    }
    if (minAddr >= maxAddr) {
        return FALSE;
    }
    regionSize = (maxAddr - minAddr + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    if (regionSize < ZAP_REGION_SIZE) {
        regionSize = ZAP_REGION_SIZE;
    }

    low.QuadPart = 0;
    high.QuadPart = 0xFFFFFFFFull;
    skip.QuadPart = 0;
    meta = (UCHAR *)MmAllocateContiguousMemorySpecifyCache(metaLen, low, high, skip, MmNonCached);
    if (meta == NULL) {
        goto cleanup;
    }

    RtlCopyMemory(meta, elf, sizeof(ELF32_EHDR) + (ULONG)eh->e_phnum * sizeof(ELF32_PHDR));
    {
        ULONG pos = sizeof(ELF32_EHDR) + (ULONG)eh->e_phnum * sizeof(ELF32_PHDR);
        for (i = 0; i < eh->e_phnum; i++) {
            if ((ph[i].p_flags & 0x07000000u) == 0x02000000u && ph[i].p_filesz > 0 &&
                ph[i].p_offset + ph[i].p_filesz <= elfLen) {
                RtlCopyMemory(meta + pos, elf + ph[i].p_offset, ph[i].p_filesz);
                pos += ph[i].p_filesz;
            }
        }
    }
    KeMemoryBarrier();
    metaPa = MmGetPhysicalAddress(meta);

    ranges = MmGetPhysicalMemoryRanges();
    if (ranges != NULL) {
        for (i = 0; ranges[i].BaseAddress.QuadPart != 0 || ranges[i].NumberOfBytes.QuadPart != 0; i++) {
            ULONGLONG rStart = (ULONGLONG)ranges[i].BaseAddress.QuadPart;
            ULONGLONG rEnd = rStart + (ULONGLONG)ranges[i].NumberOfBytes.QuadPart;
            if (rStart < ZAP_REGION_PA + regionSize && rEnd > ZAP_REGION_PA) {
                inRam = TRUE;
                break;
            }
        }
        ExFreePool(ranges);
    }
    BRINGUP_LOG("zap carveout inRam=%u", (ULONG)inRam);
    if (!inRam) {
        regionPa.QuadPart = (LONGLONG)ZAP_REGION_PA;
        region = (UCHAR *)MmMapIoSpaceEx(regionPa, regionSize, PAGE_READWRITE | PAGE_NOCACHE);
    } else {
        region = (UCHAR *)MmAllocateContiguousMemorySpecifyCache(regionSize, low, high, skip, MmNonCached);
        regionPa = (region != NULL) ? MmGetPhysicalAddress(region) : low;
    }
    if (region == NULL) {
        BRINGUP_LOG("zap region map failed", 0);
        goto cleanup;
    }
    {
        ULONG setupSize = (maxAddr - minAddr + PAGE_SIZE - 1u) & ~(PAGE_SIZE - 1u);
        BRINGUP_LOG("zap region pa=0x%llX size=0x%lX (setup=0x%lX)", regionPa.QuadPart, maxAddr - minAddr, setupSize);
    }

    if (!InvokeSmc(SCM_SIP_STD(2, 1), 2u | SMC_PARAM_TYPE(0, SMC_ARG_TYPE_VAL) | SMC_PARAM_TYPE(1, SMC_ARG_TYPE_RW),
                   GPU_PAS_ID, (ULONGLONG)metaPa.QuadPart, 0, 0, &res) || res.X0 != 0) {
        BRINGUP_LOG("zap PAS_INIT_IMAGE failed: 0x%llX (trying resume)", res.X0);
        if (InvokeSmc(SCM_SIP_STD(1, 0x0A), 2u | SMC_PARAM_TYPE(0, SMC_ARG_TYPE_VAL) | SMC_PARAM_TYPE(1, SMC_ARG_TYPE_VAL),
                      0, GPU_PAS_ID, 0, 0, &res) && res.X0 == 0) {
            BRINGUP_LOG("zap resumed by TZ (PAS 13)", 0);
            ok = TRUE;
        }
        goto cleanup;
    }
    if (!InvokeSmc(SCM_SIP_STD(2, 2), 3u | SMC_PARAM_TYPE(0, SMC_ARG_TYPE_VAL) |
                   SMC_PARAM_TYPE(1, SMC_ARG_TYPE_VAL) | SMC_PARAM_TYPE(2, SMC_ARG_TYPE_VAL),
                   GPU_PAS_ID, (ULONGLONG)regionPa.QuadPart,
                   (ULONGLONG)((maxAddr - minAddr + PAGE_SIZE - 1u) & ~(PAGE_SIZE - 1u)), 0, &res) || res.X0 != 0) {
        BRINGUP_LOG("zap PAS_MEM_SETUP failed: 0x%llX", res.X0);
        goto cleanup;
    }

    RtlZeroMemory(region, maxAddr - minAddr);
    for (i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type == 1 && ph[i].p_filesz > 0 && ph[i].p_offset + ph[i].p_filesz <= elfLen) {
            RtlCopyMemory(region + (ph[i].p_paddr - minAddr), elf + ph[i].p_offset, ph[i].p_filesz);
        }
    }
    KeMemoryBarrier();

    if (!InvokeSmc(SCM_SIP_STD(2, 5), 1u | SMC_PARAM_TYPE(0, SMC_ARG_TYPE_VAL),
                   GPU_PAS_ID, 0, 0, 0, &res) || res.X0 != 0) {
        BRINGUP_LOG("zap PAS_AUTH_AND_RESET failed: 0x%llX", res.X0);
        goto cleanup;
    }
    BRINGUP_LOG("zap authenticated and loaded (PAS 13)", 0);
    ok = TRUE;

cleanup:
    if (meta != NULL) MmFreeContiguousMemorySpecifyCache(meta, metaLen, MmNonCached);
    if (region != NULL) {
        if (!inRam) MmUnmapIoSpace(region, regionSize);
        else MmFreeContiguousMemorySpecifyCache(region, regionSize, MmNonCached);
    }
    return ok;
}

static ULONG Pm4Parity(ULONG v)
{
    return (0x9669u >> (0xFu & (v ^ (v >> 4) ^ (v >> 8) ^ (v >> 12) ^ (v >> 16) ^
                               (v >> 20) ^ (v >> 24) ^ (v >> 28)))) & 1u;
}

static ULONG Pkt7(ULONG opcode, ULONG count)
{
    return 0x70000000u | count | (Pm4Parity(count) << 15) | ((opcode & 0x7Fu) << 16) |
           (Pm4Parity(opcode) << 23);
}

static ULONG Pkt4(ULONG reg, ULONG count)
{
    return 0x40000000u | count | (Pm4Parity(count) << 7) | ((reg & 0x3FFFFu) << 8) |
           (Pm4Parity(reg) << 27);
}

static VOID GpuW(volatile UCHAR *gpu, ULONG reg, ULONG val)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(gpu + reg * 4u), val);
}

static ULONG GpuR(volatile UCHAR *gpu, ULONG reg)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(gpu + reg * 4u));
}

static VOID GpuW64(volatile UCHAR *gpu, ULONG reg, ULONGLONG val)
{
    GpuW(gpu, reg, (ULONG)val);
    GpuW(gpu, reg + 1u, (ULONG)(val >> 32));
}

BOOLEAN ElishGpuBringUp(ELISH_BRINGUP_STATE *State)
{
    volatile UCHAR *gpucc = NULL, *smmuMmio = NULL, *gpu = NULL;
    UCHAR *gmuFw = NULL, *sqeFw = NULL, *zapFw = NULL;
    ULONG gmuFwLen = 0, sqeFwLen = 0, zapFwLen = 0;
    BRINGUP_MEM gmuTable = {0}, gmuIcache = {0}, gmuDummy = {0}, gmuLog = {0}, gmuHfi = {0};
    BRINGUP_MEM cpTable = {0}, cpSqe = {0}, cpRing = {0}, cpScratch = {0};
    GPU_SMMU_CONTEXT gmuSmmu = {0}, cpSmmu = {0};
    GMU_CONTEXT gmu = {0};
    ULONG i, wptr = 0, step;
    BOOLEAN ok = FALSE;

    if (State == NULL) {
        return FALSE;
    }
    RtlZeroMemory(State, sizeof(*State));

    gpucc = MapMmio(GPUCC_BASE, GPUCC_SIZE);
    smmuMmio = MapMmio(GPU_SMMU_BASE, GPU_SMMU_SIZE);
    gpu = MapMmio(GPU_BASE, GPU_SIZE);
    if (gpucc == NULL || smmuMmio == NULL || gpu == NULL) {
        BRINGUP_LOG("MMIO map failed", 0);
        goto fail;
    }

    if (!EnableCxClocksAndGdsc(gpucc)) {
        State->FailStage = 1; State->FailCode = RegRead(gpucc, GPUCC_CX_GDSCR); goto fail;
    }

    if (!ReadFirmwareFile(L"\\SystemRoot\\System32\\drivers\\a650_gmu.bin",
                          L"\\SystemRoot\\elish-a650-gmu.bin", &gmuFw, &gmuFwLen) ||
        !ReadFirmwareFile(L"\\SystemRoot\\System32\\drivers\\a650_sqe.fw",
                          L"\\SystemRoot\\elish-a650-sqe.fw", &sqeFw, &sqeFwLen)) {
        BRINGUP_LOG("Missing a650_gmu.bin or a650_sqe.fw", 0);
        State->FailStage = 2; goto fail;
    }

    /* Setup GMU SMMU (Bank 0, SID 5, mask 0x400) */
    if (!AllocContiguous(&gmuTable, GMU_TABLE_SIZE) ||
        !AllocPages(&gmuIcache, GMU_ICACHE_SIZE, TRUE) ||
        !AllocPages(&gmuDummy, GMU_DUMMY_SIZE, TRUE) ||
        !AllocPages(&gmuLog, GMU_LOG_SIZE, TRUE) ||
        !AllocPages(&gmuHfi, GMU_HFI_SIZE, TRUE)) {
        BRINGUP_LOG("GMU memory allocation failed", 0);
        goto fail;
    }

    gmuSmmu.Mmio = smmuMmio;
    gmuSmmu.ContextBank = 0;
    gmuSmmu.StreamIndex = 0;
    gmuSmmu.TableVirtual = gmuTable.Virtual;
    gmuSmmu.TablePhysical = MmGetPhysicalAddress(gmuTable.Virtual);
    gmuSmmu.TableSize = gmuTable.Size;
    gmuSmmu.Log = BringupLog;

    if (!GpuSmmuBegin(&gmuSmmu) ||
        !MapMemToSmmu(&gmuSmmu, &gmuIcache, GMU_ICACHE_ADDRESS) ||
        !MapMemToSmmu(&gmuSmmu, &gmuDummy, GMU_DUMMY_ADDRESS) ||
        !MapMemToSmmu(&gmuSmmu, &gmuLog, GMU_LOG_ADDRESS) ||
        !MapMemToSmmu(&gmuSmmu, &gmuHfi, GMU_HFI_ADDRESS) ||
        !GpuSmmuCommit(&gmuSmmu, GPU_SMMU_SID_GMU, GPU_SMMU_SID_MASK)) {
        BRINGUP_LOG("GMU SMMU setup failed", 0);
        State->FailStage = 3; goto fail;
    }
    GpuSmmuSetStallOnFault(&gmuSmmu);

    gmu.Mmio = MapMmio(GMU_BASE, GMU_SIZE);
    gmu.Rscc = MapMmio(GMU_RSCC_BASE, GMU_RSCC_SIZE);
    gmu.Pdc = MapMmio(GMU_PDC_BASE, GMU_PDC_SIZE);
    if (gmu.Mmio == NULL || gmu.Rscc == NULL || gmu.Pdc == NULL) {
        BRINGUP_LOG("GMU/RSCC/PDC MMIO map failed", 0);
        goto fail;
    }

    gmu.IcacheVirtual = (UCHAR *)gmuIcache.Virtual;
    gmu.IcacheGmuAddress = GMU_ICACHE_ADDRESS;
    gmu.IcacheSize = GMU_ICACHE_SIZE;
    gmu.HfiVirtual = (UCHAR *)gmuHfi.Virtual;
    gmu.HfiGmuAddress = GMU_HFI_ADDRESS;
    gmu.LogGmuAddress = GMU_LOG_ADDRESS;
    gmu.LogSize = GMU_LOG_SIZE;
    gmu.GmuChipId = GMU_CHIP_ID_A650;
    gmu.Log = BringupLog;

    /* Warm-reboot recovery: if CM3 was not in reset, stop GMU & park RSC cleanly first */
    if (RegRead(gmu.Mmio, GMU_CM3_SYSRESET) == 0) {
        BRINGUP_LOG("GMU was running (warm reboot?), stopping before re-boot", 0);
        GmuStop(&gmu);
    }

    GmuHfiPrepare(&gmu);
    if (!GmuBoot(&gmu, gmuFw, gmuFwLen)) {
        BRINGUP_LOG("GmuBoot failed", 0);
        State->FailStage = 4; goto fail;
    }

    GmuHfiStep1Unmask(&gmu);
    if (!GmuHfiStep2CtrlInit(&gmu) || !GmuHfiStep3Send(&gmu)) {
        BRINGUP_LOG("GMU HFI init/perf failed", 0);
        State->FailStage = 5; goto fail;
    }
    for (step = 4; step <= 7; step++) {
        if (!GmuHfiStepMessage(&gmu, step)) {
            BRINGUP_LOG("GMU HFI step %lu failed", step);
            State->FailStage = 6; State->FailCode = step; goto fail;
        }
    }
    if (!GmuHfiOobGpuSet(&gmu) || (RegRead(gpucc, GPUCC_GX_GDSCR) & GDSC_PWR_ON) == 0) {
        BRINGUP_LOG("GX rail failed to power on: 0x%08lX", RegRead(gpucc, GPUCC_GX_GDSCR));
        State->FailStage = 7; State->FailCode = RegRead(gpucc, GPUCC_GX_GDSCR); goto fail;
    }

    /* Setup GPU CP SMMU (Bank 1, SID 0, mask 0x401).
     * a650_sqe.fw has a 4-byte header dword at offset 0 (skipped by Linux adreno_fw_create_bo). */
    if (sqeFwLen <= 4u) {
        BRINGUP_LOG("Invalid a650_sqe.fw length: %lu", sqeFwLen);
        State->FailStage = 2; goto fail;
    }
    if (!AllocContiguous(&cpTable, GPU_TABLE_SIZE) ||
        !AllocPages(&cpSqe, ((sqeFwLen - 4u) + PAGE_SIZE - 1u) & ~(PAGE_SIZE - 1u), TRUE) ||
        !AllocPages(&cpRing, GPU_RING_SIZE, TRUE) ||
        !AllocPages(&cpScratch, PAGE_SIZE, TRUE)) {
        BRINGUP_LOG("CP memory allocation failed", 0);
        goto fail;
    }

    RtlCopyMemory(cpSqe.Virtual, sqeFw + 4, sqeFwLen - 4u);
    KeMemoryBarrier();
    BRINGUP_LOG("cpSqe word0=0x%08lX (len=%lu)", ((ULONG *)cpSqe.Virtual)[0], sqeFwLen - 4u);

    cpSmmu.Mmio = smmuMmio;
    cpSmmu.ContextBank = 1;
    cpSmmu.StreamIndex = 1;
    cpSmmu.TableVirtual = cpTable.Virtual;
    cpSmmu.TablePhysical = MmGetPhysicalAddress(cpTable.Virtual);
    cpSmmu.TableSize = cpTable.Size;
    cpSmmu.Log = BringupLog;

    if (!GpuSmmuBegin(&cpSmmu) ||
        !MapMemToSmmu(&cpSmmu, &cpSqe, GPU_VA_SQE) ||
        !MapMemToSmmu(&cpSmmu, &cpRing, GPU_VA_RING) ||
        !MapMemToSmmu(&cpSmmu, &cpScratch, GPU_VA_SCRATCH) ||
        !GpuSmmuCommit(&cpSmmu, GPU_SID, GPU_SID_MASK)) {
        BRINGUP_LOG("CP SMMU setup failed", 0);
        State->FailStage = 8; goto fail;
    }
    GpuSmmuSetStallOnFault(&cpSmmu);

    /* Configure GBIF / UCHE / CP registers (matching proven a650 gpu_cp.c sequence) */
    GpuW(gpu, GBIF_HALT, 0u);
    GpuW(gpu, RBBM_GBIF_HALT, 0u);
    KeMemoryBarrier();
    GpuW(gpu, RBBM_SECVID_TSB_CNTL, 0u);
    GpuW64(gpu, RBBM_SECVID_TSB_TRUSTED_BASE, 0ull);
    GpuW(gpu, RBBM_SECVID_TSB_TRUSTED_SIZE, 0u);
    GpuW(gpu, CP_ADDR_MODE_CNTL, 1u);
    GpuW(gpu, VSC_ADDR_MODE_CNTL, 1u);
    GpuW(gpu, UCHE_ADDR_MODE_CNTL, 1u);
    GpuW(gpu, RBBM_SECVID_TSB_ADDR_MODE_CNTL, 1u);
    for (i = 0; i < 4; i++) {
        GpuW(gpu, GBIF_QSB_SIDE0 + i, 0x00071620u);
    }
    GpuW(gpu, RBBM_GBIF_CLIENT_QOS_CNTL, 3u);
    GpuW(gpu, RBBM_PERFCTR_GPU_BUSY_MASKED, 0xFFFFFFFFu);
    GpuW64(gpu, UCHE_WRITE_RANGE_MAX, 0x0001FFFFFFFFFFC0ull);
    GpuW64(gpu, UCHE_TRAP_BASE, 0x0001FFFFFFFFF000ull);
    GpuW64(gpu, UCHE_WRITE_THRU_BASE, 0x0001FFFFFFFFF000ull);
    GpuW(gpu, UCHE_FILTER_CNTL, 0x804u);
    GpuW(gpu, UCHE_CACHE_WAYS, 0x4u);
    GpuW(gpu, CP_ROQ_THRESHOLDS_2, 0x02000140u);
    GpuW(gpu, CP_ROQ_THRESHOLDS_1, 0x8040362Cu);
    GpuW(gpu, CP_MEM_POOL_SIZE, 128u);
    GpuW(gpu, CP_AHB_CNTL, 1u);
    GpuW(gpu, RBBM_PERFCTR_CNTL, 1u);
    GpuW(gpu, UCHE_MODE_CNTL, 0x00600000u);
    GpuW(gpu, RBBM_INTERFACE_HANG_INT_CNTL, 0x401FFFFFu);
    GpuW(gpu, UCHE_CLIENT_PF, 1u);
    GpuW(gpu, CP_APRIV_CNTL, 0x6Eu);
    GpuW(gpu, RBBM_INT_0_MASK, 0u);

    GpuW64(gpu, CP_SQE_INSTR_BASE, GPU_VA_SQE);
    GpuW64(gpu, CP_RB_BASE, GPU_VA_RING);
    GpuW(gpu, CP_RB_CNTL, CP_RB_CNTL_VALUE);
    GpuW(gpu, CP_SQE_CNTL, 1u);
    {
        LARGE_INTEGER ms10;
        ms10.QuadPart = -100000;
        KeDelayExecutionThread(KernelMode, FALSE, &ms10);
    }

    {
        ULONG *ring = (ULONG *)cpRing.Virtual;
        volatile ULONG *scratch = (volatile ULONG *)cpScratch.Virtual;

        LARGE_INTEGER ms1;
        ms1.QuadPart = -10000; /* 1 ms */

        /* CP_ME_INIT first, waiting up to 500 ms (matching gpu_cp.c) */
        ring[wptr++] = Pkt7(CP_ME_INIT, 8u);
        ring[wptr++] = 0x0000002Fu;
        ring[wptr++] = 0x00000003u;
        ring[wptr++] = 0x20000000u;
        ring[wptr++] = 0x00000000u;
        ring[wptr++] = 0x00000000u;
        ring[wptr++] = 0x00000000u;
        ring[wptr++] = 0x00000000u;
        ring[wptr++] = 0x00000000u;
        KeMemoryBarrier();
        GpuW(gpu, CP_RB_WPTR, wptr);

        for (i = 0; i < 500 && GpuR(gpu, CP_RB_RPTR) != wptr; i++) {
            KeDelayExecutionThread(KernelMode, FALSE, &ms1);
        }
        if (GpuR(gpu, CP_RB_RPTR) != wptr) {
            ULONG fsr = GpuSmmuReadFsr(&cpSmmu);
            GpuW(gpu, 0x0908u, 1u); /* CP_SQE_STAT_ADDR = 1 (PC) */
            BRINGUP_LOG("CP_ME_INIT failed: rptr=0x%lX status=0x%lX fault=0x%lX sqe_pc=0x%lX",
                        GpuR(gpu, CP_RB_RPTR), GpuR(gpu, RBBM_STATUS), GpuR(gpu, CP_HW_FAULT),
                        GpuR(gpu, 0x0909u));
            BRINGUP_LOG("CP_ME_INIT smmu1: fsr=0x%lX far=0x%lX fsynr0=0x%lX gfsr=0x%lX",
                        fsr, GpuSmmuReadFarLo(&cpSmmu), GpuSmmuReadFsynr0(&cpSmmu),
                        GpuSmmuReadGlobalFault(&cpSmmu, 0));
            State->FailStage = 9; State->FailCode = fsr ? fsr : GpuR(gpu, RBBM_STATUS); goto fail;
        }

        /* Self-test CP_MEM_WRITE before leaving secure mode */
        ring[wptr++] = Pkt7(CP_MEM_WRITE, 3u);
        ring[wptr++] = GPU_VA_SCRATCH;
        ring[wptr++] = 0u;
        ring[wptr++] = GPU_MAGIC;
        KeMemoryBarrier();
        GpuW(gpu, CP_RB_WPTR, wptr);

        for (i = 0; i < 500 && (GpuR(gpu, CP_RB_RPTR) != wptr || scratch[0] != GPU_MAGIC); i++) {
            KeDelayExecutionThread(KernelMode, FALSE, &ms1);
        }
        if (scratch[0] != GPU_MAGIC) {
            ULONG fsr = GpuSmmuReadFsr(&cpSmmu);
            BRINGUP_LOG("CP self-test failed: rptr=0x%lX status=0x%lX fault=0x%lX scratch=0x%lX fsr=0x%lX",
                        GpuR(gpu, CP_RB_RPTR), GpuR(gpu, RBBM_STATUS), GpuR(gpu, CP_HW_FAULT),
                        scratch[0], fsr);
            State->FailStage = 9; State->FailCode = fsr ? fsr : GpuR(gpu, CP_HW_FAULT); goto fail;
        }

        /* Authenticate zap shader via TZ PAS(13), then leave secure mode via CP_SET_SECURE_MODE(0).
         * NEVER write RBBM_SECVID_TRUST_CNTL directly from HLOS (protected register -> BSOD). */
        if (!ReadFirmwareFile(L"\\SystemRoot\\System32\\drivers\\a650_zap.elf",
                              L"\\SystemRoot\\elish-a650-zap.elf", &zapFw, &zapFwLen) ||
            !AuthenticateZapElf(zapFw, zapFwLen)) {
            BRINGUP_LOG("zap auth failed", 0);
            State->FailStage = 10; State->FailCode = 0; goto fail;
        }

        ring[wptr++] = Pkt7(CP_SET_SECURE_MODE, 1u);
        ring[wptr++] = 0u;
        ring[wptr++] = Pkt7(0x26u, 0u); /* CP_WAIT_FOR_IDLE */
        /* RB_CCU_CNTL + RB_DBG_ECO_CNTL (type-4 register writes, a650 sysmem/offset) */
        ring[wptr++] = Pkt4(0x8E07u, 1u);
        ring[wptr++] = 0x18000000u;
        ring[wptr++] = Pkt4(0x8E04u, 1u);
        ring[wptr++] = 0x04100000u;
        KeMemoryBarrier();
        GpuW(gpu, CP_RB_WPTR, wptr);
        for (i = 0; i < 500 && GpuR(gpu, CP_RB_RPTR) != wptr; i++) {
            KeDelayExecutionThread(KernelMode, FALSE, &ms1);
        }
        if (GpuR(gpu, CP_RB_RPTR) != wptr) {
            BRINGUP_LOG("CP_SET_SECURE_MODE timed out", 0);
            State->FailStage = 11; State->FailCode = GpuR(gpu, CP_RB_RPTR); goto fail;
        }
    }

    State->Ready = TRUE;
    State->Gpucc = gpucc;
    State->Smmu = smmuMmio;
    State->Gpu = gpu;
    State->CbBase = (1u << (((RegRead(smmuMmio, 0x024u) >> 28) & 7u) + 1u)) * PAGE_SIZE + PAGE_SIZE;
    State->Root = (ULONG64 *)cpTable.Virtual;
    State->Ring = (ULONG *)cpRing.Virtual;
    State->Scratch = (volatile ULONG *)cpScratch.Virtual;
    State->Wptr = wptr;
    ok = TRUE;
    BRINGUP_LOG("Adreno 650 bring-up complete (wptr=0x%lX)", wptr);

fail:
    if (gmu.Mmio != NULL) MmUnmapIoSpace((PVOID)gmu.Mmio, GMU_SIZE);
    if (gmu.Rscc != NULL) MmUnmapIoSpace((PVOID)gmu.Rscc, GMU_RSCC_SIZE);
    if (gmu.Pdc != NULL) MmUnmapIoSpace((PVOID)gmu.Pdc, GMU_PDC_SIZE);
    if (gmuFw != NULL) ExFreePoolWithTag(gmuFw, BRINGUP_TAG);
    if (sqeFw != NULL) ExFreePoolWithTag(sqeFw, BRINGUP_TAG);
    if (zapFw != NULL) ExFreePoolWithTag(zapFw, BRINGUP_TAG);
    if (!ok) {
        FreePages(&cpScratch);
        FreePages(&cpRing);
        FreePages(&cpSqe);
        FreeContiguous(&cpTable);
        FreePages(&gmuHfi);
        FreePages(&gmuLog);
        FreePages(&gmuDummy);
        FreePages(&gmuIcache);
        FreeContiguous(&gmuTable);
        if (gpu != NULL) MmUnmapIoSpace((PVOID)gpu, GPU_SIZE);
        if (smmuMmio != NULL) MmUnmapIoSpace((PVOID)smmuMmio, GPU_SMMU_SIZE);
        if (gpucc != NULL) MmUnmapIoSpace((PVOID)gpucc, GPUCC_SIZE);
    }
    return ok;
}
