// elish: first command processor (CP) bring-up on the Adreno 650 (PEP v0.34).
//
// Runs after the GMU has powered GX (OOB GPU_SET acked, GX GDSC on).  Follows the subset
// of Linux v6.6 a6xx_hw_init that the CP needs to fetch and run a ring:
//   - its own SMMU context bank (1) for the GPU's stream (SID 0, mask 0x401), with page
//     tables for the SQE microcode, the ringbuffer and a scratch page, faults stalling;
//   - GBIF / UCHE / CP setup registers with Linux's a650 values;
//   - CP_SQE_INSTR_BASE, CP_RB_BASE, CP_RB_CNTL, CP_SQE_CNTL = 1;
//   - CP_ME_INIT (a6xx_cp_init's 8 dwords), then RBBM_SECVID_TRUST_CNTL = 0 (Linux's
//     fallback when there is no zap shader), then CP_MEM_WRITE of a magic word into the
//     scratch page.  The magic word showing up in memory is "first command executed".
// Every risky register write is logged first, so a hang or reset names the step.  Nothing
// is torn down afterwards: GX, the GMU and the CP are left as they are.
#include <ntddk.h>

#include "gmu_boot.h"
#include "gpu_smmu.h"
#include "gpu_cp.h"

#define GPU_CP_TAG          'pcGe'

#define GPU_BASE            0x03D00000ull
#define GPU_SIZE            0x40000u

// GPU virtual addresses in our bank-1 tables.
#define GPU_VA_SQE          0x01000000u
#define GPU_VA_RING         0x01100000u
#define GPU_VA_SCRATCH      0x01200000u
#define GPU_RING_SIZE       0x8000u         // 32 KB, as Linux MSM_GPU_RINGBUFFER_SZ
#define GPU_TABLE_SIZE      0x8000u

#define GPU_SID             0u
#define GPU_SID_MASK        0x401u

// Register dword offsets (a6xx.xml.h, v6.6).
#define RBBM_GBIF_CLIENT_QOS_CNTL   0x0011u
#define RBBM_GBIF_HALT              0x0016u
#define RBBM_INTERFACE_HANG_INT_CNTL 0x001Fu
#define RBBM_INT_0_MASK             0x0038u
#define RBBM_INT_0_STATUS           0x0201u
#define RBBM_STATUS                 0x0210u
#define RBBM_PERFCTR_CNTL           0x0500u
#define RBBM_PERFCTR_GPU_BUSY_MASKED 0x050Bu
#define CP_RB_BASE                  0x0800u
#define CP_RB_CNTL                  0x0802u
#define CP_RB_RPTR                  0x0806u
#define CP_RB_WPTR                  0x0807u
#define CP_SQE_CNTL                 0x0808u
#define CP_HW_FAULT                 0x0821u
#define CP_INTERRUPT_STATUS         0x0823u
#define CP_PROTECT_STATUS           0x0824u
#define CP_SQE_INSTR_BASE           0x0830u
#define CP_ADDR_MODE_CNTL           0x0842u
#define CP_APRIV_CNTL               0x0844u
#define CP_ROQ_THRESHOLDS_1         0x08C1u
#define CP_ROQ_THRESHOLDS_2         0x08C2u
#define CP_MEM_POOL_SIZE            0x08C3u
#define CP_SQE_STAT_ADDR            0x0908u
#define CP_SQE_STAT_DATA            0x0909u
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
#define UCHE_GMEM_RANGE_MIN         0x0E0Bu
#define UCHE_GMEM_RANGE_MAX         0x0E0Du
#define RBBM_NC_MODE_CNTL           0x0534u
#define RB_NC_MODE_CNTL             0x8E08u
#define SP_NC_MODE_CNTL             0xAE02u
#define TPL1_NC_MODE_CNTL           0xB604u
#define GBIF_QSB_SIDE0              0x3C03u
#define GBIF_HALT                   0x3C45u
#define RBBM_SECVID_TRUST_CNTL      0xF400u
#define RBBM_SECVID_TSB_TRUSTED_BASE 0xF800u
#define RBBM_SECVID_TSB_TRUSTED_SIZE 0xF802u
#define RBBM_SECVID_TSB_CNTL        0xF803u
#define RBBM_SECVID_TSB_ADDR_MODE_CNTL 0xF810u

// MSM_GPU_RB_CNTL_DEFAULT (BUFSZ ilog2(32K/8) = 12, BLKSZ ilog2(32/8) = 2) | NO_UPDATE:
// we poll CP_RB_RPTR instead of giving the CP a shadow to write.
#define CP_RB_CNTL_VALUE            (0x0000020Cu | (1u << 27))

// PM4 type-7 opcodes (adreno_pm4.xml.h).
#define CP_NOP                      0x10u
#define CP_MEM_WRITE                0x3Du
#define CP_ME_INIT                  0x48u

#define GPU_MAGIC                   0xC0FFEE01u

typedef struct _GPU_MEM {
    PMDL Mdl;
    PVOID Virtual;
    ULONG Size;
} GPU_MEM;

typedef struct _GPU_CP {
    GMU_LOG Log;
    PVOID LogContext;
    volatile UCHAR *Gpu;
    GPU_SMMU_CONTEXT Smmu;
    GPU_SMMU_CONTEXT Catch;         // v0.36: bank 2, empty tables, for every other stream
    BOOLEAN CatchOn;
} GPU_CP;

static ULONG GpuRead(GPU_CP *cp, ULONG reg)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(cp->Gpu + reg * 4u));
}

static VOID GpuWrite(GPU_CP *cp, ULONG reg, ULONG value)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(cp->Gpu + reg * 4u), value);
}

static VOID GpuWrite64(GPU_CP *cp, ULONG reg, ULONGLONG value)
{
    GpuWrite(cp, reg, (ULONG)value);
    GpuWrite(cp, reg + 1u, (ULONG)(value >> 32));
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

static BOOLEAN GpuAlloc(GPU_MEM *mem, ULONG size)
{
    PHYSICAL_ADDRESS low, high, skip;

    low.QuadPart = 0;
    high.QuadPart = 0xFFFFFFFFull;          // our tables output 32-bit addresses
    skip.QuadPart = 0;
    mem->Size = size;
    mem->Mdl = MmAllocatePagesForMdlEx(low, high, skip, size, MmNonCached,
                                       MM_ALLOCATE_FULLY_REQUIRED);
    if (mem->Mdl == NULL) {
        return FALSE;
    }
    mem->Virtual = MmMapLockedPagesSpecifyCache(mem->Mdl, KernelMode, MmNonCached, NULL,
                                                FALSE, NormalPagePriority);
    if (mem->Virtual == NULL) {
        MmFreePagesFromMdl(mem->Mdl);
        ExFreePool(mem->Mdl);
        mem->Mdl = NULL;
        return FALSE;
    }
    RtlZeroMemory(mem->Virtual, size);
    return TRUE;
}

static BOOLEAN GpuMapMem(GPU_CP *cp, GPU_MEM *mem, ULONG va)
{
    PPFN_NUMBER pfn = MmGetMdlPfnArray(mem->Mdl);
    ULONG i;

    for (i = 0; i < mem->Size / PAGE_SIZE; i++) {
        PHYSICAL_ADDRESS pa;

        pa.QuadPart = ((ULONGLONG)pfn[i]) << PAGE_SHIFT;
        if (!GpuSmmuMap(&cp->Smmu, va + i * PAGE_SIZE, pa, PAGE_SIZE)) {
            return FALSE;
        }
    }
    return TRUE;
}

static BOOLEAN GpuReadFile(GPU_CP *cp, PCWSTR name, UCHAR **data, ULONG *length)
{
    UNICODE_STRING path;
    OBJECT_ATTRIBUTES attributes;
    IO_STATUS_BLOCK io;
    FILE_STANDARD_INFORMATION info;
    HANDLE file;
    NTSTATUS status;

    RtlInitUnicodeString(&path, name);
    InitializeObjectAttributes(&attributes, &path, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE,
                               NULL, NULL);
    status = ZwCreateFile(&file, GENERIC_READ | SYNCHRONIZE, &attributes, &io, NULL,
                          FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ, FILE_OPEN,
                          FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0);
    if (!NT_SUCCESS(status)) {
        cp->Log(cp->LogContext, "cp sqe file missing, status", (ULONG)status);
        return FALSE;
    }
    status = ZwQueryInformationFile(file, &io, &info, sizeof(info), FileStandardInformation);
    if (!NT_SUCCESS(status) || info.EndOfFile.QuadPart < 16 ||
        info.EndOfFile.QuadPart > 0x100000) {
        cp->Log(cp->LogContext, "cp sqe size rejected", (ULONG)info.EndOfFile.QuadPart);
        ZwClose(file);
        return FALSE;
    }
    *length = (ULONG)info.EndOfFile.QuadPart;
    *data = ExAllocatePoolWithTag(NonPagedPoolNx, *length, GPU_CP_TAG);
    if (*data == NULL) {
        ZwClose(file);
        return FALSE;
    }
    status = ZwReadFile(file, NULL, NULL, NULL, &io, *data, *length, NULL, NULL);
    ZwClose(file);
    if (!NT_SUCCESS(status) || io.Information != *length) {
        cp->Log(cp->LogContext, "cp sqe read failed, status", (ULONG)status);
        ExFreePoolWithTag(*data, GPU_CP_TAG);
        *data = NULL;
        return FALSE;
    }
    return TRUE;
}

// CP and RBBM state, and our bank's fault registers.
static VOID GpuCpState(GPU_CP *cp, const CHAR *tag)
{
    cp->Log(cp->LogContext, tag, 0);
    cp->Log(cp->LogContext, "  rbbm status", GpuRead(cp, RBBM_STATUS));
    cp->Log(cp->LogContext, "  rbbm int0 status", GpuRead(cp, RBBM_INT_0_STATUS));
    cp->Log(cp->LogContext, "  cp rb rptr", GpuRead(cp, CP_RB_RPTR));
    cp->Log(cp->LogContext, "  cp rb wptr", GpuRead(cp, CP_RB_WPTR));
    cp->Log(cp->LogContext, "  cp hw fault", GpuRead(cp, CP_HW_FAULT));
    cp->Log(cp->LogContext, "  cp int status", GpuRead(cp, CP_INTERRUPT_STATUS));
    cp->Log(cp->LogContext, "  cp protect status", GpuRead(cp, CP_PROTECT_STATUS));
    GpuWrite(cp, CP_SQE_STAT_ADDR, 1);      // SQE program counter, as a6xx_recover dumps
    cp->Log(cp->LogContext, "  cp sqe stat 1", GpuRead(cp, CP_SQE_STAT_DATA));
    cp->Log(cp->LogContext, "  smmu1 fsr", GpuSmmuReadFsr(&cp->Smmu));
    cp->Log(cp->LogContext, "  smmu1 far lo", GpuSmmuReadFarLo(&cp->Smmu));
    cp->Log(cp->LogContext, "  smmu1 fsynr0", GpuSmmuReadFsynr0(&cp->Smmu));
    if (cp->CatchOn) {
        cp->Log(cp->LogContext, "  smmu2 fsr", GpuSmmuReadFsr(&cp->Catch));
        cp->Log(cp->LogContext, "  smmu2 far lo", GpuSmmuReadFarLo(&cp->Catch));
        cp->Log(cp->LogContext, "  smmu2 fsynr0", GpuSmmuReadFsynr0(&cp->Catch));
    }
    cp->Log(cp->LogContext, "  smmu gfsr", GpuSmmuReadGlobalFault(&cp->Smmu, 0));
    cp->Log(cp->LogContext, "  smmu gfsynr0", GpuSmmuReadGlobalFault(&cp->Smmu, 1));
    cp->Log(cp->LogContext, "  smmu gfsynr1", GpuSmmuReadGlobalFault(&cp->Smmu, 2));
}

static ULONG Pkt4(ULONG reg, ULONG count)
{
    return 0x40000000u | count | (Pm4Parity(count) << 7) | ((reg & 0x3FFFFu) << 8) |
           (Pm4Parity(reg) << 27);
}

// Wait up to Ms milliseconds for the read pointer to reach Wptr, logging every change.
static BOOLEAN GpuCpWaitRptr(GPU_CP *cp, ULONG wptr, ULONG ms)
{
    LARGE_INTEGER step;
    ULONG i, rptr, last = 0xFFFFFFFFu;

    step.QuadPart = -10000;                 // 1 ms
    for (i = 0; i < ms; i++) {
        rptr = GpuRead(cp, CP_RB_RPTR);
        if (rptr != last) {
            cp->Log(cp->LogContext, "cp rptr now", rptr);
            last = rptr;
        }
        if (rptr == wptr) {
            cp->Log(cp->LogContext, "cp rptr reached wptr after ms", i);
            return TRUE;
        }
        KeDelayExecutionThread(KernelMode, FALSE, &step);
    }
    return FALSE;
}

// ---- v0.37 fill helpers -----------------------------------------------------------------
#define GPU_VA_TARGET_A     0x01300000u
#define GPU_VA_TSB          0x02000000u     // "trusted" range we declare, bank 2 only
#define GPU_TSB_SIZE        0x01000000u

static BOOLEAN GpuMapMemTo(GPU_SMMU_CONTEXT *smmu, GPU_MEM *mem, ULONG va)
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

static VOID GpuFillPrefill(GPU_MEM *mem)
{
    volatile ULONG *pix = (volatile ULONG *)mem->Virtual;
    ULONG i;

    for (i = 0; i < mem->Size / 4u; i++) {
        pix[i] = 0xDEADBEEFu;
    }
}

// One 64x64 solid fill to destVa (turnip r2d_setup_common, r2d_dst_buffer, r2d_coords,
// r2d_clear_value, r2d_run), the colour cache flush, a visible timestamp, then the pixel
// count.  Colour bytes are c, c+0x11, c+0x22, c+0x33 (R, G, B, A).
static VOID GpuFillOnce(GPU_CP *cp, ULONG *rb, ULONG *wptrInOut, ULONG destVa, ULONG seqnoVa,
                        ULONG c, GPU_MEM *target, ULONG expect)
{
    volatile ULONG *pix = (volatile ULONG *)target->Virtual;
    volatile ULONG *ts = NULL;
    ULONG wptr = *wptrInOut, i, good = 0, first = 0, last = 0;

    rb[wptr++] = Pkt4(0x8C01, 1);           // RB_A2D_PIXEL_CNTL
    rb[wptr++] = 0;
    rb[wptr++] = Pkt4(0x8C00, 1);           // RB_A2D_BLT_CNTL: solid, RGBA8, mask f
    rb[wptr++] = 0x00F03080u;
    rb[wptr++] = Pkt4(0x8400, 1);           // GRAS_A2D_BLT_CNTL
    rb[wptr++] = 0x00F03080u;
    rb[wptr++] = Pkt4(0xACC0, 1);           // SP_A2D_OUTPUT_INFO: RGBA8, mask f
    rb[wptr++] = 0x0000F180u;
    rb[wptr++] = Pkt4(0x8C17, 4);           // RB_A2D_DEST_BUFFER_INFO / BASE / PITCH
    rb[wptr++] = 0x00000030u;               // FMT6_8_8_8_8_UNORM, linear, WZYX
    rb[wptr++] = destVa;
    rb[wptr++] = 0;
    rb[wptr++] = 256u >> 6;                 // 64 px * 4 bytes
    rb[wptr++] = Pkt4(0x8405, 2);           // GRAS_A2D_DEST_TL / BR
    rb[wptr++] = 0;
    rb[wptr++] = 63u | (63u << 16);
    rb[wptr++] = Pkt4(0x8C2C, 4);           // RB_A2D_CLEAR_COLOR_DW0..3
    rb[wptr++] = c;
    rb[wptr++] = c + 0x11u;
    rb[wptr++] = c + 0x22u;
    rb[wptr++] = c + 0x33u;
    rb[wptr++] = Pkt7(0x2C, 1);             // CP_BLIT
    rb[wptr++] = 3;                         // BLIT_OP_SCALE
    KeMemoryBarrier();
    cp->Log(cp->LogContext, "fill blit wptr", wptr);
    GpuWrite(cp, CP_RB_WPTR, wptr);
    if (!GpuCpWaitRptr(cp, wptr, 500)) {
        cp->Log(cp->LogContext, "fill blit not consumed", 0);
    }
    GpuCpState(cp, "fill state after blit");
    // Did the ring's register writes land?  (AHB readback of what the packets set.)
    cp->Log(cp->LogContext, "  rb a2d blt cntl", GpuRead(cp, 0x8C00));
    cp->Log(cp->LogContext, "  gras a2d blt cntl", GpuRead(cp, 0x8400));
    cp->Log(cp->LogContext, "  sp a2d output info", GpuRead(cp, 0xACC0));
    cp->Log(cp->LogContext, "  rb a2d dest info", GpuRead(cp, 0x8C17));
    cp->Log(cp->LogContext, "  rb a2d dest base lo", GpuRead(cp, 0x8C18));
    cp->Log(cp->LogContext, "  rb a2d dest pitch", GpuRead(cp, 0x8C1A));
    cp->Log(cp->LogContext, "  gras a2d dest br", GpuRead(cp, 0x8406));
    cp->Log(cp->LogContext, "  rb a2d clear dw0", GpuRead(cp, 0x8C2C));
    cp->Log(cp->LogContext, "  rb ccu cntl", GpuRead(cp, 0x8E07));
    cp->Log(cp->LogContext, "  rb dbg eco cntl", GpuRead(cp, 0x8E04));

    rb[wptr++] = Pkt7(0x46, 4);             // PC_CCU_FLUSH_COLOR_TS
    rb[wptr++] = 0x1D;
    rb[wptr++] = seqnoVa;
    rb[wptr++] = 0;
    rb[wptr++] = 0;
    rb[wptr++] = Pkt7(0x46, 4);             // CACHE_FLUSH_TS, writes the last dword
    rb[wptr++] = 0x04;
    rb[wptr++] = seqnoVa + 8u;
    rb[wptr++] = 0;
    rb[wptr++] = 0xB17D0000u | c;
    rb[wptr++] = Pkt7(0x26, 0);             // CP_WAIT_FOR_IDLE
    KeMemoryBarrier();
    cp->Log(cp->LogContext, "fill flush wptr", wptr);
    GpuWrite(cp, CP_RB_WPTR, wptr);
    if (!GpuCpWaitRptr(cp, wptr, 500)) {
        cp->Log(cp->LogContext, "fill flush not consumed", 0);
    }
    for (i = 0; i < 200 && pix[4095] != expect; i++) {
        KeStallExecutionProcessor(1000);
    }
    GpuCpState(cp, "fill state after flush");

    for (i = 0; i < 4096; i++) {
        if (pix[i] == expect) {
            if (good == 0) {
                first = i;
            }
            last = i;
            good++;
        }
    }
    (VOID)ts;
    cp->Log(cp->LogContext, "fill pixel 0", pix[0]);
    cp->Log(cp->LogContext, "fill pixel 1", pix[1]);
    cp->Log(cp->LogContext, "fill pixel 2048", pix[2048]);
    cp->Log(cp->LogContext, "fill pixel 4095", pix[4095]);
    cp->Log(cp->LogContext, "fill pixels correct (of 0x1000)", good);
    cp->Log(cp->LogContext, "fill first correct index", first);
    cp->Log(cp->LogContext, "fill last correct index", last);
    cp->Log(cp->LogContext,
            good == 4096 ? "GPU RENDERED: 64x64 FILL CORRECT" : "fill not complete", good);
    *wptrInOut = wptr;
}

// ---- v0.40 zap shader ----------------------------------------------------------------------
// v0.37-v0.39: in secure mode (RBBM_SECVID_TRUST_CNTL = 1, which we may not write) the 2D
// engine drops work outside the trusted range and hangs inside it - even identity-mapped.
// The way out is Linux's: TZ loads the zap shader (PAS id 13), then CP_SET_SECURE_MODE 0.
// Image: the vendor a650_zap.elf (from the stock ROM's vendor partition; its SHA-384 hash
// table checked out).  Calls as Linux qcom_mdt_load + qcom_scm_pas_*: INIT_IMAGE(metadata =
// ELF header+phdrs + hash segment), MEM_SETUP(region), copy segments, AUTH_AND_RESET.
VOID ElishSmc(ULONG64 *regs);

#define SCM_SIP_STD(svc, cmd)   (0x42000000ull | ((ULONG64)(svc) << 8) | (cmd))
#define GPU_PAS_ID              13u
#define ZAP_REGION_PA           0x8681A000ull   // sm8250.dtsi gpu_mem (zap-shader region)
#define ZAP_REGION_SIZE         0x2000u
#define CP_SET_SECURE_MODE      0x66u

typedef struct _ELF32_PHDR {
    ULONG Type, Offset, Vaddr, Paddr, Filesz, Memsz, Flags, Align;
} ELF32_PHDR;

// One SCM call (std, SMC64, SIP), resuming on QCOM_SCM_INTERRUPTED as Linux does.
static BOOLEAN ScmCall(GPU_CP *cp, const CHAR *tag, ULONG64 fn, ULONG64 arginfo,
                       ULONG64 a0, ULONG64 a1, ULONG64 a2, ULONG64 *res1)
{
    ULONG64 r[7];
    ULONG n = 0, busy;
    LARGE_INTEGER ms30;

    cp->Log(cp->LogContext, tag, (ULONG)fn);
    ms30.QuadPart = -300000;
    for (busy = 0; busy < 20; busy++) {     // QCOM_SCM_V2_EBUSY (-12): wait 30 ms, retry
        r[0] = fn;
        r[6] = 0;
        for (n = 0; n < 1000; n++) {
            r[1] = arginfo;
            r[2] = a0;
            r[3] = a1;
            r[4] = a2;
            r[5] = 0;
            ElishSmc(r);
            if (r[0] != 1) {
                break;
            }
            r[0] = 1;                       // resume; x6 (session) as returned
        }
        if ((LONG)r[0] != -12) {
            break;
        }
        KeDelayExecutionThread(KernelMode, FALSE, &ms30);
    }
    cp->Log(cp->LogContext, "  scm a0", (ULONG)r[0]);
    cp->Log(cp->LogContext, "  scm a1", (ULONG)r[1]);
    cp->Log(cp->LogContext, "  scm resumes", n);
    cp->Log(cp->LogContext, "  scm busy retries", busy);
    if (res1 != NULL) {
        *res1 = r[1];
    }
    return r[0] == 0;
}

static BOOLEAN GpuZapLoad(GPU_CP *cp, UCHAR *elf, ULONG len)
{
    ELF32_PHDR *ph;
    ULONG phoff, phnum, i, hash = 0xFFFFFFFFu, mdLen, minPa = 0xFFFFFFFFu, maxPa = 0;
    BOOLEAN reloc = FALSE, inRam = FALSE;
    PHYSICAL_ADDRESS low, high, boundary, mdPa, regionPa;
    PPHYSICAL_MEMORY_RANGE ranges;
    UCHAR *md, *region;
    ULONG64 res = 0;

    if (len < 52 || *(ULONG *)elf != 0x464C457Fu || elf[4] != 1) {
        cp->Log(cp->LogContext, "zap not an elf32", len);
        return FALSE;
    }
    phoff = *(ULONG *)(elf + 28);
    phnum = *(USHORT *)(elf + 44);
    if (*(USHORT *)(elf + 42) != sizeof(ELF32_PHDR) || phnum == 0 || phnum > 16 ||
        phoff + phnum * sizeof(ELF32_PHDR) > len) {
        cp->Log(cp->LogContext, "zap bad phdrs", phnum);
        return FALSE;
    }
    ph = (ELF32_PHDR *)(elf + phoff);
    for (i = 0; i < phnum; i++) {
        if (((ph[i].Flags >> 24) & 7u) == 2u) {
            hash = i;
        } else if (ph[i].Type == 1 && ph[i].Memsz != 0) {
            if (ph[i].Offset + ph[i].Filesz > len || ph[i].Filesz > ph[i].Memsz) {
                cp->Log(cp->LogContext, "zap segment out of file", i);
                return FALSE;
            }
            minPa = min(minPa, ph[i].Paddr);
            maxPa = max(maxPa, (ph[i].Paddr + ph[i].Memsz + 0xFFFu) & ~0xFFFu);
            reloc = reloc || (ph[i].Flags & (1u << 27)) != 0;
        }
    }
    if (hash == 0xFFFFFFFFu || ph[0].Filesz > len || ph[hash].Offset + ph[hash].Filesz > len ||
        !reloc || maxPa <= minPa || maxPa - minPa > ZAP_REGION_SIZE) {
        cp->Log(cp->LogContext, "zap layout rejected, hash index", hash);
        return FALSE;
    }
    mdLen = ph[0].Filesz + ph[hash].Filesz;
    cp->Log(cp->LogContext, "zap metadata bytes", mdLen);
    cp->Log(cp->LogContext, "zap load min pa", minPa);
    cp->Log(cp->LogContext, "zap load max pa", maxPa);

    low.QuadPart = 0;
    high.QuadPart = 0xFFFFFFFFull;
    boundary.QuadPart = 0;
    md = MmAllocateContiguousMemorySpecifyCache((mdLen + 0xFFFu) & ~0xFFFu, low, high, boundary,
                                                MmNonCached);
    if (md == NULL) {
        cp->Log(cp->LogContext, "zap metadata alloc failed", 0);
        return FALSE;
    }
    RtlCopyMemory(md, elf, ph[0].Filesz);
    RtlCopyMemory(md + ph[0].Filesz, elf + ph[hash].Offset, ph[hash].Filesz);
    mdPa = MmGetPhysicalAddress(md);
    cp->Log(cp->LogContext, "zap metadata pa", (ULONG)mdPa.QuadPart);

    // The carveout: map it if Windows does not own it as RAM, else use our own pages.
    ranges = MmGetPhysicalMemoryRanges();
    if (ranges != NULL) {
        for (i = 0; ranges[i].BaseAddress.QuadPart != 0 || ranges[i].NumberOfBytes.QuadPart != 0;
             i++) {
            if ((ULONGLONG)ranges[i].BaseAddress.QuadPart < ZAP_REGION_PA + ZAP_REGION_SIZE &&
                (ULONGLONG)(ranges[i].BaseAddress.QuadPart + ranges[i].NumberOfBytes.QuadPart) >
                    ZAP_REGION_PA) {
                inRam = TRUE;
            }
        }
        ExFreePool(ranges);
    }
    cp->Log(cp->LogContext, "zap carveout inside windows ram", inRam);
    if (!inRam) {
        regionPa.QuadPart = (LONGLONG)ZAP_REGION_PA;
        region = (UCHAR *)MmMapIoSpaceEx(regionPa, ZAP_REGION_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    } else {
        region = MmAllocateContiguousMemorySpecifyCache(ZAP_REGION_SIZE, low, high, boundary,
                                                        MmNonCached);
        regionPa = region != NULL ? MmGetPhysicalAddress(region) : low;
    }
    if (region == NULL) {
        cp->Log(cp->LogContext, "zap region map failed", 0);
        return FALSE;
    }
    cp->Log(cp->LogContext, "zap region pa", (ULONG)regionPa.QuadPart);

    // Harmless probes first: is the PAS call there, is PAS 13 supported.
    ScmCall(cp, "scm is call available (pas init)", SCM_SIP_STD(6, 1), 1,
            0x02000201ull, 0, 0, &res);
    cp->Log(cp->LogContext, "scm pas init available", (ULONG)res);
    ScmCall(cp, "scm pas is supported (13)", SCM_SIP_STD(2, 7), 1, GPU_PAS_ID, 0, 0, &res);
    cp->Log(cp->LogContext, "scm pas 13 supported", (ULONG)res);

    if (!ScmCall(cp, "scm pas init image", SCM_SIP_STD(2, 1), 0x82, GPU_PAS_ID,
                 (ULONG64)mdPa.QuadPart, 0, &res) || res != 0) {
        cp->Log(cp->LogContext, "zap init image failed", (ULONG)res);
        // Perhaps TZ still holds a zap from before the reboot: Linux's resume path,
        // qcom_scm_set_remote_state(SCM_GPU_ZAP_SHADER_RESUME = 0, GPU_PAS_ID).
        if (ScmCall(cp, "scm set remote state (zap resume)", SCM_SIP_STD(1, 0x0A), 2, 0,
                    GPU_PAS_ID, 0, &res) && res == 0) {
            cp->Log(cp->LogContext, "ZAP SHADER RESUMED BY TZ", 1);
            return TRUE;
        }
        cp->Log(cp->LogContext, "zap resume failed", (ULONG)res);
        return FALSE;
    }
    if (!ScmCall(cp, "scm pas mem setup", SCM_SIP_STD(2, 2), 3, GPU_PAS_ID,
                 (ULONG64)regionPa.QuadPart, maxPa - minPa, &res) || res != 0) {
        cp->Log(cp->LogContext, "zap mem setup failed", (ULONG)res);
        return FALSE;
    }
    RtlZeroMemory(region, maxPa - minPa);
    for (i = 0; i < phnum; i++) {
        if (i != hash && ph[i].Type == 1 && ph[i].Memsz != 0) {
            RtlCopyMemory(region + (ph[i].Paddr - minPa), elf + ph[i].Offset, ph[i].Filesz);
            cp->Log(cp->LogContext, "zap segment copied, bytes", ph[i].Filesz);
        }
    }
    KeMemoryBarrier();
    if (!ScmCall(cp, "scm pas auth and reset", SCM_SIP_STD(2, 5), 1, GPU_PAS_ID, 0, 0, &res) ||
        res != 0) {
        cp->Log(cp->LogContext, "zap auth and reset failed", (ULONG)res);
        return FALSE;
    }
    cp->Log(cp->LogContext, "ZAP SHADER LOADED BY TZ", 1);
    return TRUE;
}

BOOLEAN GpuCpRun(GMU_LOG log, PVOID logContext, volatile UCHAR *smmuMmio)
{
    GPU_CP cp;
    GPU_MEM sqe = { 0 }, ring = { 0 }, scratch = { 0 };
    PVOID tables = NULL;
    PHYSICAL_ADDRESS low, high, boundary;
    UCHAR *file = NULL;
    ULONG length = 0, sqeBytes, i, wptr;
    ULONG *rb, *sqeWords;
    volatile ULONG *magic;
    BOOLEAN ok = FALSE;
    LARGE_INTEGER ms10;

    RtlZeroMemory(&cp, sizeof(cp));
    cp.Log = log;
    cp.LogContext = logContext;
    log(logContext, "cp start", 0x41);

    if (!GpuReadFile(&cp, L"\\SystemRoot\\System32\\drivers\\elish-gpu\\a650_sqe.fw", &file, &length)) {
        return FALSE;
    }
    // Linux adreno_fw_create_bo copies the image without its first dword; the version
    // check reads the copy's dword 0 ((& 0xfff) >= 0x095 for a650).
    sqeBytes = (length - 4u + PAGE_SIZE - 1u) & ~(PAGE_SIZE - 1u);
    log(logContext, "cp sqe file bytes", length);
    log(logContext, "cp sqe version dword", ((ULONG *)file)[1]);

    low.QuadPart = 0;
    high.QuadPart = 0xFFFFFFFFull;
    boundary.QuadPart = 0;
    tables = MmAllocateContiguousMemorySpecifyCache(GPU_TABLE_SIZE, low, high, boundary,
                                                    MmNonCached);
    if (tables == NULL || !GpuAlloc(&sqe, sqeBytes) || !GpuAlloc(&ring, GPU_RING_SIZE) ||
        !GpuAlloc(&scratch, PAGE_SIZE)) {
        log(logContext, "cp memory alloc failed", 0);
        goto out;
    }
    RtlZeroMemory(tables, GPU_TABLE_SIZE);
    RtlCopyMemory(sqe.Virtual, file + 4, length - 4u);
    sqeWords = (ULONG *)sqe.Virtual;
    log(logContext, "cp sqe copied, word0", sqeWords[0]);

    low.QuadPart = (LONGLONG)GPU_BASE;
    cp.Gpu = (volatile UCHAR *)MmMapIoSpaceEx(low, GPU_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    if (cp.Gpu == NULL) {
        log(logContext, "cp gpu map failed", 0);
        goto out;
    }

    // SMMU context bank 1 for the GPU stream.
    cp.Smmu.Mmio = smmuMmio;
    cp.Smmu.TableVirtual = tables;
    cp.Smmu.TablePhysical = MmGetPhysicalAddress(tables);
    cp.Smmu.TableSize = GPU_TABLE_SIZE;
    cp.Smmu.ContextBank = 1;
    cp.Smmu.Log = log;
    cp.Smmu.LogContext = logContext;
    if (!GpuSmmuBegin(&cp.Smmu) || !GpuMapMem(&cp, &sqe, GPU_VA_SQE) ||
        !GpuMapMem(&cp, &ring, GPU_VA_RING) || !GpuMapMem(&cp, &scratch, GPU_VA_SCRATCH)) {
        log(logContext, "cp smmu mapping failed", 0);
        goto out;
    }
    log(logContext, "cp smmu committing bank", 1);
    if (!GpuSmmuCommit(&cp.Smmu, GPU_SID, GPU_SID_MASK)) {
        log(logContext, "cp smmu commit failed", 0);
        goto out;
    }
    GpuSmmuSetStallOnFault(&cp.Smmu);

    GpuCpState(&cp, "cp state before init");

    // a6xx_hw_init subset, a650 values, in Linux's order.
    log(logContext, "cp hw init", 0);
    GpuWrite(&cp, GBIF_HALT, 0);
    GpuWrite(&cp, RBBM_GBIF_HALT, 0);
    KeMemoryBarrier();
    GpuWrite(&cp, RBBM_SECVID_TSB_CNTL, 0);
    GpuWrite64(&cp, RBBM_SECVID_TSB_TRUSTED_BASE, 0);
    GpuWrite(&cp, RBBM_SECVID_TSB_TRUSTED_SIZE, 0);
    GpuWrite(&cp, CP_ADDR_MODE_CNTL, 1);
    GpuWrite(&cp, VSC_ADDR_MODE_CNTL, 1);
    GpuWrite(&cp, UCHE_ADDR_MODE_CNTL, 1);
    GpuWrite(&cp, RBBM_SECVID_TSB_ADDR_MODE_CNTL, 1);
    for (i = 0; i < 4; i++) {
        GpuWrite(&cp, GBIF_QSB_SIDE0 + i, 0x00071620u);
    }
    GpuWrite(&cp, RBBM_GBIF_CLIENT_QOS_CNTL, 0x3);
    GpuWrite(&cp, RBBM_PERFCTR_GPU_BUSY_MASKED, 0xFFFFFFFFu);
    GpuWrite64(&cp, UCHE_WRITE_RANGE_MAX, 0x0001FFFFFFFFFFC0ull);
    GpuWrite64(&cp, UCHE_TRAP_BASE, 0x0001FFFFFFFFF000ull);
    GpuWrite64(&cp, UCHE_WRITE_THRU_BASE, 0x0001FFFFFFFFF000ull);
    GpuWrite(&cp, UCHE_FILTER_CNTL, 0x804);
    GpuWrite(&cp, UCHE_CACHE_WAYS, 0x4);
    GpuWrite(&cp, CP_ROQ_THRESHOLDS_2, 0x02000140u);
    GpuWrite(&cp, CP_ROQ_THRESHOLDS_1, 0x8040362Cu);
    GpuWrite(&cp, CP_MEM_POOL_SIZE, 128);
    GpuWrite(&cp, CP_AHB_CNTL, 0x1);
    GpuWrite(&cp, RBBM_PERFCTR_CNTL, 0x1);
    GpuWrite(&cp, UCHE_MODE_CNTL, 0x00600000u);
    // Ported from dby-gpu-v2 (A650 / SM8250 Kona, verified on DBY-W09): 1 MiB GMEM window
    // 0x00100000..0x001FFFFF and UBWC 3.0 NC_MODE_CNTL values (Linux a6xx_gpu.c
    // a6xx_set_ubwc_config with HBB=16).  Turnip only uses GMEM / UBWC when asked to
    // (ELISH_TU_GMEM=1 / ELISH_TU_UBWC=1); the window itself is harmless otherwise.
    GpuWrite64(&cp, UCHE_GMEM_RANGE_MIN, 0x00100000ull);
    GpuWrite64(&cp, UCHE_GMEM_RANGE_MAX, 0x001FFFFFull);
    GpuWrite(&cp, RBBM_NC_MODE_CNTL, 0x00000001u);
    GpuWrite(&cp, RB_NC_MODE_CNTL,   0x00000816u);
    GpuWrite(&cp, TPL1_NC_MODE_CNTL, 0x00000006u);
    GpuWrite(&cp, SP_NC_MODE_CNTL,   0x00000026u);
    log(logContext, "cp rb_nc_mode_cntl readback", GpuRead(&cp, RB_NC_MODE_CNTL));
    // f672 (2026-12-21): this reads back 0 on the A650 and that is expected - the GMEM
    // window is an A5xx feature and is not implemented on A6xx (see the comment at the
    // post-zap write below).  The UBWC 3.0 NC_MODE_CNTL registers above are the ones that
    // actually matter on this chip, and they do read back.
    log(logContext, "cp uche_gmem_min init readback", GpuRead(&cp, UCHE_GMEM_RANGE_MIN));
    GpuWrite(&cp, RBBM_INTERFACE_HANG_INT_CNTL, 0x401FFFFFu);
    GpuWrite(&cp, UCHE_CLIENT_PF, 0x1);
    GpuWrite(&cp, CP_APRIV_CNTL, 0x6E);
    GpuWrite(&cp, RBBM_INT_0_MASK, 0);      // we poll; no interrupt goes anywhere
    log(logContext, "cp hw init done, addr mode readback", GpuRead(&cp, CP_ADDR_MODE_CNTL));

    GpuWrite64(&cp, CP_SQE_INSTR_BASE, GPU_VA_SQE);
    GpuWrite64(&cp, CP_RB_BASE, GPU_VA_RING);
    GpuWrite(&cp, CP_RB_CNTL, CP_RB_CNTL_VALUE);
    log(logContext, "cp sqe base readback", GpuRead(&cp, CP_SQE_INSTR_BASE));
    log(logContext, "cp rb base readback", GpuRead(&cp, CP_RB_BASE));
    log(logContext, "cp rb cntl readback", GpuRead(&cp, CP_RB_CNTL));

    log(logContext, "cp about to start sqe", 0);
    GpuWrite(&cp, CP_SQE_CNTL, 1);
    ms10.QuadPart = -100000;
    KeDelayExecutionThread(KernelMode, FALSE, &ms10);
    GpuCpState(&cp, "cp state 10 ms after sqe start");

    // CP_ME_INIT, the eight dwords of Linux a6xx_cp_init.
    rb = (ULONG *)ring.Virtual;
    wptr = 0;
    rb[wptr++] = Pkt7(CP_ME_INIT, 8);
    rb[wptr++] = 0x0000002F;
    rb[wptr++] = 0x00000003;
    rb[wptr++] = 0x20000000;
    rb[wptr++] = 0x00000000;
    rb[wptr++] = 0x00000000;
    rb[wptr++] = 0x00000000;
    rb[wptr++] = 0x00000000;
    rb[wptr++] = 0x00000000;
    KeMemoryBarrier();
    log(logContext, "cp me_init header", rb[0]);
    log(logContext, "cp about to write wptr", wptr);
    GpuWrite(&cp, CP_RB_WPTR, wptr);
    if (!GpuCpWaitRptr(&cp, wptr, 500)) {
        log(logContext, "cp me_init not consumed", 0);
        GpuCpState(&cp, "cp state after me_init timeout");
        goto out;
    }
    GpuCpState(&cp, "cp state after me_init");

    // No zap shader.  v0.34 tried Linux's fallback (RBBM_SECVID_TRUST_CNTL = 0): it read
    // 1, and the write bluescreened Windows - the register is protected on this production
    // device.  So it is only read now, and the command below runs with it left at 1.
    log(logContext, "cp secvid trust cntl (read only)", GpuRead(&cp, RBBM_SECVID_TRUST_CNTL));

    // The first real command: write a magic word into the scratch page.
    magic = (volatile ULONG *)scratch.Virtual;
    magic[0] = 0;
    rb[wptr++] = Pkt7(CP_MEM_WRITE, 3);
    rb[wptr++] = GPU_VA_SCRATCH;
    rb[wptr++] = 0;
    rb[wptr++] = GPU_MAGIC;
    KeMemoryBarrier();
    log(logContext, "cp mem_write header", rb[9]);
    log(logContext, "cp about to write wptr", wptr);
    GpuWrite(&cp, CP_RB_WPTR, wptr);
    if (!GpuCpWaitRptr(&cp, wptr, 500)) {
        log(logContext, "cp mem_write not consumed", 0);
    }
    for (i = 0; i < 100 && magic[0] != GPU_MAGIC; i++) {
        KeStallExecutionProcessor(1000);
    }
    log(logContext, "cp scratch word", magic[0]);
    GpuCpState(&cp, "cp state after mem_write");
    ok = (magic[0] == GPU_MAGIC);
    log(logContext, ok ? "CP EXECUTED OUR FIRST COMMAND" : "cp command not executed", ok);

    // v0.40: zap shader, then leave secure mode (Linux a6xx_hw_init after a6xx_cp_init).
    // Without it the fills below can only hang (v0.39), so they run only after success.
    if (ok) {
        UCHAR *zap = NULL;
        ULONG zapLength = 0;

        ok = FALSE;
        log(logContext, "zap start", 0x41);
        if (GpuReadFile(&cp, L"\\SystemRoot\\System32\\drivers\\elish-gpu\\a650_zap.elf", &zap, &zapLength)) {
            log(logContext, "zap file bytes", zapLength);
            ok = GpuZapLoad(&cp, zap, zapLength);
            ExFreePoolWithTag(zap, GPU_CP_TAG);
        }
        if (ok) {
            rb[wptr++] = Pkt7(CP_SET_SECURE_MODE, 1);
            rb[wptr++] = 0;
            rb[wptr++] = Pkt7(0x26, 0);     // CP_WAIT_FOR_IDLE
            KeMemoryBarrier();
            log(logContext, "cp set secure mode 0, wptr", wptr);
            GpuWrite(&cp, CP_RB_WPTR, wptr);
            if (!GpuCpWaitRptr(&cp, wptr, 500)) {
                log(logContext, "cp set secure mode not consumed", 0);
                ok = FALSE;
            }
            GpuCpState(&cp, "cp state after set secure mode");
            log(logContext, "cp secvid trust cntl now (read only)",
                GpuRead(&cp, RBBM_SECVID_TRUST_CNTL));
        }
        log(logContext, ok ? "GPU LEFT SECURE MODE" : "zap path failed, fills skipped", ok);
        if (ok) {
            // f672 (2026-12-21): the old comment here claimed that a650_zap.elf /
            // CP_SET_SECURE_MODE(0) clears UCHE_GMEM_RANGE_MIN/MAX (0x0E0B..0x0E0E).
            // That is not what happens: GMEM is an A5xx (A540/A550) feature and the A650
            // does not implement the GMEM window at all - the register reads back 0 both
            // before and after the zap.  Mesa's a6xx.xml still lists the two reg64
            // (variants="A6XX-A7XX"), but the hardware ignores the writes.
            // The writes are kept (harmless, and they document the intended window), but
            // nothing on A650 depends on them: Turnip's A6xx UBWC compression path does
            // not use the GMEM window either.  Do NOT enable ELISH_TU_GMEM on this chip.
            GpuWrite64(&cp, UCHE_GMEM_RANGE_MIN, 0x00100000ull);
            GpuWrite64(&cp, UCHE_GMEM_RANGE_MAX, 0x001FFFFFull);
            KeMemoryBarrier();
            log(logContext, "cp uche_gmem_min post-zap readback", GpuRead(&cp, UCHE_GMEM_RANGE_MIN));
        }
    }

    // ---- first render (v0.36, reworked in v0.37).  A 64x64 solid fill with the 2D engine
    // (turnip's r2d_* clear path) into a linear RGBA8 buffer, read back by the CPU.
    // v0.36: every packet was consumed, the CACHE_FLUSH_TS marker arrived, no SMMU bank and
    // no global fault register saw anything - and not one pixel changed.  The GPU did not
    // even try to write.  With RBBM_SECVID_TRUST_CNTL = 1 (secure mode, no zap shader) the
    // render path is expected to write only inside the "trusted" range
    // (RBBM_SECVID_TSB_TRUSTED_BASE/SIZE, which kgsl points at its secure pagetable) and
    // to use the secure stream (SID 2) for it.  v0.37 therefore fills twice:
    //   A: target at 0x01300000, bank 1 (SID 0), outside the trusted range - as v0.36;
    //   B: target at 0x02000000, mapped ONLY in bank 2 (SID 2), inside a trusted range we
    //      declare ourselves (base 0x02000000, size 16 MB).
    // B working means secure mode can render into ordinary memory through our own tables.
    // B faulting in bank 1 (FAR 0x02000000) means the range is honoured but the stream is
    // still SID 0 - then map it there.  The register readbacks show whether the ring's
    // register writes landed at all.
    // v0.40: by here the GPU has left secure mode, so the fill is the plain Linux/turnip
    // case: trusted range zero (as a6xx_hw_init leaves it), only bank 1, one ordinary
    // target.  Bank 2, the trusted-range experiments and fills B/C (v0.37-v0.39) are gone.
    if (ok) {
        GPU_MEM targetA = { 0 };
        ULONG seqnoVa = GPU_VA_SCRATCH + 0x100u;

        log(logContext, "fill start", 0x41);
        if (!GpuAlloc(&targetA, 0x4000)) {
            log(logContext, "fill alloc failed", 0);
            goto out;
        }
        GpuFillPrefill(&targetA);
        if (!GpuMapMemTo(&cp.Smmu, &targetA, GPU_VA_TARGET_A)) {
            log(logContext, "fill target A map failed", 0);
            goto out;
        }
        KeMemoryBarrier();
        log(logContext, "fill tsb base", GpuRead(&cp, RBBM_SECVID_TSB_TRUSTED_BASE));
        log(logContext, "fill tsb size", GpuRead(&cp, RBBM_SECVID_TSB_TRUSTED_SIZE));

        // CCU to sysmem (flush, invalidate, WFI, RB_CCU_CNTL), RB_DBG_ECO_CNTL - turnip
        // tu_emit_cache_flush_ccu(TU_CMD_CCU_SYSMEM).
        rb[wptr++] = Pkt7(0x46, 4);             // CP_EVENT_WRITE PC_CCU_FLUSH_COLOR_TS
        rb[wptr++] = 0x1D;
        rb[wptr++] = seqnoVa;
        rb[wptr++] = 0;
        rb[wptr++] = 0;
        rb[wptr++] = Pkt7(0x46, 4);             // PC_CCU_FLUSH_DEPTH_TS
        rb[wptr++] = 0x1C;
        rb[wptr++] = seqnoVa;
        rb[wptr++] = 0;
        rb[wptr++] = 0;
        rb[wptr++] = Pkt7(0x46, 1);             // PC_CCU_INVALIDATE_COLOR
        rb[wptr++] = 0x19;
        rb[wptr++] = Pkt7(0x46, 1);             // PC_CCU_INVALIDATE_DEPTH
        rb[wptr++] = 0x18;
        rb[wptr++] = Pkt7(0x26, 0);             // CP_WAIT_FOR_IDLE
        rb[wptr++] = Pkt4(0x8E07, 1);           // RB_CCU_CNTL: sysmem, colour offset 0x30000
        rb[wptr++] = 0x18000000u;
        rb[wptr++] = Pkt4(0x8E04, 1);           // RB_DBG_ECO_CNTL (a650 magic)
        rb[wptr++] = 0x04100000u;
        KeMemoryBarrier();
        log(logContext, "fill ccu setup wptr", wptr);
        GpuWrite(&cp, CP_RB_WPTR, wptr);
        if (!GpuCpWaitRptr(&cp, wptr, 500)) {
            log(logContext, "fill ccu setup not consumed", 0);
            GpuCpState(&cp, "fill state after ccu setup timeout");
            goto out;
        }

        log(logContext, "fill A: bank 1, non-secure mode", GPU_VA_TARGET_A);
        GpuFillOnce(&cp, rb, &wptr, GPU_VA_TARGET_A, seqnoVa, 0x11, &targetA, 0x44332211u);
        log(logContext, "fill A rbbm status at end", GpuRead(&cp, RBBM_STATUS));
        if (GpuRead(&cp, CP_RB_RPTR) == wptr && (GpuSmmuReadFsr(&cp.Smmu) & 0x40000000u) == 0) {
            // Same target, another colour: shows the result is repeatable, not left over.
            log(logContext, "fill A second colour", GPU_VA_TARGET_A);
            GpuFillOnce(&cp, rb, &wptr, GPU_VA_TARGET_A, seqnoVa, 0x55, &targetA, 0x88776655u);
            log(logContext, "fill A2 rbbm status at end", GpuRead(&cp, RBBM_STATUS));
        }
    }

out:
    // Deliberately no teardown: on success the CP keeps the ring; on failure, freeing
    // memory the GPU might still fetch from would be worse than leaking it.
    if (file != NULL) {
        ExFreePoolWithTag(file, GPU_CP_TAG);
    }
    return ok;
}
