// elish: see gpu_smmu.c.  One stage-1 context bank on the Adreno SMMU (MMU1, 0x3DA0000)
// for the GMU stream, with page tables this driver builds itself.
#pragma once

#define GPU_SMMU_BASE       0x03DA0000ull
#define GPU_SMMU_SIZE       0x10000u        // DSDT MMU1 _CRS length

// Streams, from the SM8250 device tree (iommus = <&adreno_smmu N mask>).
#define GPU_SMMU_SID_GPU    0u
#define GPU_SMMU_SID_GMU    5u
#define GPU_SMMU_SID_MASK   0x400u

typedef struct _GPU_SMMU_MAPPING {
    ULONG GmuAddress;       // address as the GMU will use it
    PHYSICAL_ADDRESS Physical;
    ULONG Size;             // multiple of PAGE_SIZE
} GPU_SMMU_MAPPING;

typedef struct _GPU_SMMU_CONTEXT {
    volatile UCHAR *Mmio;           // GPU_SMMU_BASE
    ULONG ContextBank;              // which context bank we took
    ULONG StreamIndex;              // which SMR/S2CR pair we took

    PVOID TableVirtual;             // page table memory (contiguous)
    PHYSICAL_ADDRESS TablePhysical;
    ULONG TableSize;
    ULONG TableUsed;

    VOID (*Log)(PVOID Context, const CHAR *Name, ULONG Value);
    PVOID LogContext;
} GPU_SMMU_CONTEXT;

// Use these three in order: Begin, one Map per run of pages (the runs need not be
// contiguous with each other, and memory from an MDL can be mapped a page at a time),
// then Commit, which programs the context bank and the stream.
BOOLEAN GpuSmmuBegin(GPU_SMMU_CONTEXT *Smmu);
BOOLEAN GpuSmmuMap(GPU_SMMU_CONTEXT *Smmu, ULONG GmuAddress,
                   PHYSICAL_ADDRESS Physical, ULONG Size);
BOOLEAN GpuSmmuCommit(GPU_SMMU_CONTEXT *Smmu, ULONG StreamId, ULONG StreamMask);

// Convenience: Begin, Map every entry, Commit.
BOOLEAN GpuSmmuSetup(GPU_SMMU_CONTEXT *Smmu, ULONG StreamId, ULONG StreamMask,
                     const GPU_SMMU_MAPPING *Mappings, ULONG Count);
VOID GpuSmmuTeardown(GPU_SMMU_CONTEXT *Smmu);

// Fault status of our context bank, and the address that faulted.  Non-zero status
// means the GMU asked for something the page tables do not cover.
VOID GpuSmmuReportFaults(GPU_SMMU_CONTEXT *Smmu);

// v0.26 diagnostics: the firmware's global SMMU state, a hardware translation through our
// bank (PAR, bit 0 = fault), the context fault interrupt switch, and FSR/FAR reads.
VOID GpuSmmuDumpGlobal(GPU_SMMU_CONTEXT *Smmu);
ULONGLONG GpuSmmuTranslate(GPU_SMMU_CONTEXT *Smmu, ULONG Va);
VOID GpuSmmuSetFaultInterrupt(GPU_SMMU_CONTEXT *Smmu, BOOLEAN Enable);
ULONG GpuSmmuReadFsr(GPU_SMMU_CONTEXT *Smmu);
ULONG GpuSmmuReadFarLo(GPU_SMMU_CONTEXT *Smmu);

// v0.28: take pages out of the tables again, and make faults stall instead of terminate.
BOOLEAN GpuSmmuUnmap(GPU_SMMU_CONTEXT *Smmu, ULONG Va, ULONG Size);
VOID GpuSmmuSetStallOnFault(GPU_SMMU_CONTEXT *Smmu);
ULONG GpuSmmuReadFsynr0(GPU_SMMU_CONTEXT *Smmu);
ULONG GpuSmmuReadGlobalFault(GPU_SMMU_CONTEXT *Smmu, ULONG Which);  // 0 GFSR, 1 GFSYNR0, 2 GFSYNR1
