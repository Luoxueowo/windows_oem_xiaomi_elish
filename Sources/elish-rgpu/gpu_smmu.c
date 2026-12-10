// elish: give the GMU a translation context on the Adreno SMMU (MMU-500 r2p4, ARM
// SMMUv2).  PEP v0.9 read the firmware state: translation is on (sCR0 CLIENTPD = 0),
// unmatched streams fault (USFCFG = 1), and not one of the 6 stream match registers is
// valid, so every GPU and GMU access faults today.  This builds stage-1 ARM LPAE page
// tables for the few regions the GMU needs, programs one context bank with them, and
// points the GMU's stream at that bank.  The GPU's own stream is left alone.
//
// 4 KB granule, 32-bit input address space (the GMU uses addresses below 0x80000000),
// so three levels: level 1 covers 1 GB per entry, level 2 2 MB, level 3 4 KB.
#include <ntddk.h>

#include "gpu_smmu.h"

// Global register space 0.
#define SMMU_SCR0           0x000u
#define SMMU_SIDR0          0x020u
#define SMMU_SIDR1          0x024u
#define SMMU_SGFSR          0x048u
#define SMMU_SMR(n)         (0x800u + 4u * (n))
#define SMMU_S2CR(n)        (0xC00u + 4u * (n))
// Global register space 1 (one 4 KB page further in).
#define SMMU_CBAR(n)        (0x1000u + 4u * (n))
#define SMMU_CBA2R(n)       (0x1800u + 4u * (n))

#define SMMU_SMR_VALID      (1u << 31)
#define SMMU_SMR_MASK_SHIFT 16
#define SMMU_S2CR_TYPE_TRANS 0u             // translate using CBNDX
#define SMMU_CBAR_TYPE_S1_S2_BYPASS (1u << 16)
#define SMMU_CBA2R_VA64     (1u << 0)

// Per context bank, at the context bank page.
#define SMMU_CB_SCTLR       0x000u
#define SMMU_CB_TCR2        0x010u
#define SMMU_CB_TTBR0_LO    0x020u
#define SMMU_CB_TTBR0_HI    0x024u
#define SMMU_CB_TCR         0x030u
#define SMMU_CB_CONTEXTIDR  0x034u
#define SMMU_CB_MAIR0       0x038u
#define SMMU_CB_MAIR1       0x03Cu
#define SMMU_CB_FSR         0x058u
#define SMMU_CB_TLBIALL     0x618u
#define SMMU_CB_TLBSYNC     0x7F0u
#define SMMU_CB_TLBSTATUS   0x7F4u

#define SMMU_CB_SCTLR_M     (1u << 0)       // translation enable
#define SMMU_CB_SCTLR_TRE   (1u << 1)
#define SMMU_CB_SCTLR_AFE   (1u << 2)
#define SMMU_CB_SCTLR_CFIE  (1u << 6)
#define SMMU_CB_SCTLR_CFRE  (1u << 5)

// TCR for a 32-bit input address space, 4 KB granule, 32-bit output.  The table walker
// is told not to cache: the tables live in memory the CPU maps non-cached, so there is
// no cache for the walker and the CPU to disagree about.
#define SMMU_TCR_T0SZ_32    (32u << 0)
#define SMMU_TCR_EPD1       (1u << 23)
#define SMMU_TCR_IRGN0_NC   (0u << 8)
#define SMMU_TCR_ORGN0_NC   (0u << 10)
#define SMMU_TCR_SH0_NONE   (0u << 12)
#define SMMU_TCR_TG0_4K     (0u << 14)
#define SMMU_TCR_PASIZE_36  (1u << 0)       // 36-bit PA in TCR2[2:0] for stage 1
#define SMMU_TCR2_SEP_UPSTREAM (7u << 15)
#define SMMU_TCR2_AS        (1u << 4)

// LPAE descriptors.
#define PTE_VALID           0x1ull
#define PTE_TABLE           0x3ull          // valid + table at levels 1 and 2
#define PTE_PAGE            0x3ull          // valid + page at level 3
#define PTE_ATTRINDX(n)     (((ULONGLONG)(n)) << 2)
#define PTE_NS              (1ull << 5)
#define PTE_AP_RW           (0ull << 6)
#define PTE_AP_UNPRIV       (1ull << 6)     // AP[1]: also accessible unprivileged
#define PTE_SH_NONE         (0ull << 8)
#define PTE_AF              (1ull << 10)

// MAIR attribute 0: normal memory, inner and outer non-cacheable.  Linux allocates the
// GMU's buffers write-combine for the same reason: the GMU is not coherent with the
// CPU's caches here, so nothing either side writes may sit in a cache.
#define SMMU_MAIR0_VALUE    0x00000044u

#define LEVEL_BITS          9u
#define ENTRIES_PER_TABLE   512u
#define TABLE_BYTES         (ENTRIES_PER_TABLE * sizeof(ULONGLONG))

static ULONG SmmuRead(GPU_SMMU_CONTEXT *smmu, ULONG reg)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(smmu->Mmio + reg));
}

static VOID SmmuWrite(GPU_SMMU_CONTEXT *smmu, ULONG reg, ULONG value)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(smmu->Mmio + reg), value);
}

// Where the context bank pages start: NUMPAGENDXB in sIDR1 gives 2^(n+1) global pages.
static ULONG SmmuContextBankBase(GPU_SMMU_CONTEXT *smmu)
{
    ULONG idr1 = SmmuRead(smmu, SMMU_SIDR1);

    return (1u << (((idr1 >> 28) & 7u) + 1u)) * PAGE_SIZE;
}

static ULONG SmmuCbReg(GPU_SMMU_CONTEXT *smmu, ULONG reg)
{
    return SmmuContextBankBase(smmu) + smmu->ContextBank * PAGE_SIZE + reg;
}

// Hand out one zeroed 4 KB table from the contiguous block the caller allocated.
static ULONGLONG *SmmuTakeTable(GPU_SMMU_CONTEXT *smmu, PHYSICAL_ADDRESS *physical)
{
    ULONGLONG *table;

    if (smmu->TableUsed + TABLE_BYTES > smmu->TableSize) {
        return NULL;
    }
    table = (ULONGLONG *)((UCHAR *)smmu->TableVirtual + smmu->TableUsed);
    physical->QuadPart = smmu->TablePhysical.QuadPart + smmu->TableUsed;
    RtlZeroMemory(table, TABLE_BYTES);
    smmu->TableUsed += TABLE_BYTES;
    return table;
}

// Walk down from the level 1 table, creating tables as needed, and write one page entry.
static BOOLEAN SmmuMapPage(GPU_SMMU_CONTEXT *smmu, ULONGLONG *level1,
                           ULONG address, ULONGLONG physical)
{
    ULONGLONG *table = level1;
    ULONG level;

    for (level = 1; level < 3; level++) {
        ULONG shift = 39u - level * LEVEL_BITS;      // level 1: 30, level 2: 21
        ULONG index = (address >> shift) & (ENTRIES_PER_TABLE - 1);
        ULONGLONG entry = table[index];
        PHYSICAL_ADDRESS next;

        if ((entry & PTE_VALID) == 0) {
            ULONGLONG *created = SmmuTakeTable(smmu, &next);

            if (created == NULL) {
                return FALSE;
            }
            table[index] = (ULONGLONG)next.QuadPart | PTE_TABLE;
            table = created;
        } else {
            ULONGLONG nextPhysical = entry & 0x0000FFFFFFFFF000ull;

            table = (ULONGLONG *)((UCHAR *)smmu->TableVirtual +
                (ULONG)(nextPhysical - (ULONGLONG)smmu->TablePhysical.QuadPart));
        }
    }
    // v0.41: outside bank 0 (the GMU, proven as it is) pages are also unprivileged-RW, as
    // Linux io-pgtable maps anything without IOMMU_PRIV.  v0.40: the CP (privileged through
    // CP_APRIV_CNTL) read and wrote fine, but the render pipeline's first write took a
    // level 3 permission fault (FSR 0x40000408, FSYNR0 0x00030013, FAR 0x01300100).
    table[(address >> 12) & (ENTRIES_PER_TABLE - 1)] =
        (physical & 0x0000FFFFFFFFF000ull) | PTE_PAGE | PTE_ATTRINDX(0) | PTE_AP_RW |
        (smmu->ContextBank != 0 ? PTE_AP_UNPRIV : 0) | PTE_SH_NONE | PTE_AF;
    return TRUE;
}

// Find a stream match register that is not in use (all 6 read 0 on this device).
static BOOLEAN SmmuFreeStream(GPU_SMMU_CONTEXT *smmu, ULONG *index)
{
    ULONG count = SmmuRead(smmu, SMMU_SIDR0) & 0xFFu;
    ULONG i;

    for (i = 0; i < count; i++) {
        if ((SmmuRead(smmu, SMMU_SMR(i)) & SMMU_SMR_VALID) == 0) {
            *index = i;
            return TRUE;
        }
    }
    return FALSE;
}

// The level 1 table is the first one handed out, so it sits at the start of the block.
static ULONGLONG *SmmuLevel1(GPU_SMMU_CONTEXT *smmu, PHYSICAL_ADDRESS *physical)
{
    physical->QuadPart = smmu->TablePhysical.QuadPart;
    return (ULONGLONG *)smmu->TableVirtual;
}

BOOLEAN GpuSmmuBegin(GPU_SMMU_CONTEXT *smmu)
{
    PHYSICAL_ADDRESS physical;

    if (smmu == NULL || smmu->Mmio == NULL || smmu->TableVirtual == NULL) {
        return FALSE;
    }
    smmu->TableUsed = 0;
    return SmmuTakeTable(smmu, &physical) != NULL;
}

BOOLEAN GpuSmmuMap(GPU_SMMU_CONTEXT *smmu, ULONG gmuAddress,
                   PHYSICAL_ADDRESS physical, ULONG size)
{
    PHYSICAL_ADDRESS level1Physical;
    ULONGLONG *level1 = SmmuLevel1(smmu, &level1Physical);
    ULONG page;

    for (page = 0; page < size; page += PAGE_SIZE) {
        if (!SmmuMapPage(smmu, level1, gmuAddress + page,
                         (ULONGLONG)physical.QuadPart + page)) {
            smmu->Log(smmu->LogContext, "smmu out of table memory at",
                      gmuAddress + page);
            return FALSE;
        }
    }
    return TRUE;
}

BOOLEAN GpuSmmuCommit(GPU_SMMU_CONTEXT *smmu, ULONG streamId, ULONG streamMask)
{
    PHYSICAL_ADDRESS level1Physical;
    ULONG i, value;

    (VOID)SmmuLevel1(smmu, &level1Physical);
    KeMemoryBarrier();

    if (!SmmuFreeStream(smmu, &smmu->StreamIndex)) {
        smmu->Log(smmu->LogContext, "smmu no free stream register", 0);
        return FALSE;
    }
    smmu->Log(smmu->LogContext, "smmu stream index", smmu->StreamIndex);
    smmu->Log(smmu->LogContext, "smmu context bank", smmu->ContextBank);

    // Context bank: stage 1 with stage 2 bypass, 64-bit descriptors.
    SmmuWrite(smmu, SMMU_CBAR(smmu->ContextBank), SMMU_CBAR_TYPE_S1_S2_BYPASS);
    SmmuWrite(smmu, SMMU_CBA2R(smmu->ContextBank), SMMU_CBA2R_VA64);

    SmmuWrite(smmu, SmmuCbReg(smmu, SMMU_CB_SCTLR), 0);     // off while programming
    SmmuWrite(smmu, SmmuCbReg(smmu, SMMU_CB_TTBR0_LO),
              (ULONG)(level1Physical.QuadPart & 0xFFFFFFFFull));
    SmmuWrite(smmu, SmmuCbReg(smmu, SMMU_CB_TTBR0_HI),
              (ULONG)((ULONGLONG)level1Physical.QuadPart >> 32));
    SmmuWrite(smmu, SmmuCbReg(smmu, SMMU_CB_TCR),
              SMMU_TCR_T0SZ_32 | SMMU_TCR_EPD1 | SMMU_TCR_IRGN0_NC |
              SMMU_TCR_ORGN0_NC | SMMU_TCR_SH0_NONE | SMMU_TCR_TG0_4K);
    SmmuWrite(smmu, SmmuCbReg(smmu, SMMU_CB_TCR2),
              SMMU_TCR_PASIZE_36 | SMMU_TCR2_SEP_UPSTREAM | SMMU_TCR2_AS);
    SmmuWrite(smmu, SmmuCbReg(smmu, SMMU_CB_MAIR0), SMMU_MAIR0_VALUE);
    SmmuWrite(smmu, SmmuCbReg(smmu, SMMU_CB_MAIR1), 0);
    SmmuWrite(smmu, SmmuCbReg(smmu, SMMU_CB_CONTEXTIDR), 0);
    SmmuWrite(smmu, SmmuCbReg(smmu, SMMU_CB_FSR), 0xFFFFFFFFu);  // clear old faults

    // Invalidate anything stale for this bank before switching it on.
    SmmuWrite(smmu, SmmuCbReg(smmu, SMMU_CB_TLBIALL), 0);
    SmmuWrite(smmu, SmmuCbReg(smmu, SMMU_CB_TLBSYNC), 0);
    for (i = 0; i < 100; i++) {
        if ((SmmuRead(smmu, SmmuCbReg(smmu, SMMU_CB_TLBSTATUS)) & 1u) == 0) {
            break;
        }
        KeStallExecutionProcessor(10);
    }

    SmmuWrite(smmu, SmmuCbReg(smmu, SMMU_CB_SCTLR),
              SMMU_CB_SCTLR_M | SMMU_CB_SCTLR_TRE | SMMU_CB_SCTLR_AFE |
              SMMU_CB_SCTLR_CFIE | SMMU_CB_SCTLR_CFRE);
    value = SmmuRead(smmu, SmmuCbReg(smmu, SMMU_CB_SCTLR));
    smmu->Log(smmu->LogContext, "smmu cb sctlr", value);

    // Route the stream to that bank, then make the match valid: order matters, a valid
    // SMR with an unwritten S2CR would send the stream somewhere else for a moment.
    SmmuWrite(smmu, SMMU_S2CR(smmu->StreamIndex),
              (SMMU_S2CR_TYPE_TRANS << 16) | (smmu->ContextBank & 0xFFu));
    KeMemoryBarrier();
    SmmuWrite(smmu, SMMU_SMR(smmu->StreamIndex),
              SMMU_SMR_VALID | ((streamMask & 0x7FFFu) << SMMU_SMR_MASK_SHIFT) |
              (streamId & 0xFFFFu));

    smmu->Log(smmu->LogContext, "smmu smr", SmmuRead(smmu, SMMU_SMR(smmu->StreamIndex)));
    smmu->Log(smmu->LogContext, "smmu s2cr",
              SmmuRead(smmu, SMMU_S2CR(smmu->StreamIndex)));
    smmu->Log(smmu->LogContext, "smmu sgfsr", SmmuRead(smmu, SMMU_SGFSR));
    return TRUE;
}

BOOLEAN GpuSmmuSetup(GPU_SMMU_CONTEXT *smmu, ULONG streamId, ULONG streamMask,
                     const GPU_SMMU_MAPPING *mappings, ULONG count)
{
    ULONG i;

    if (!GpuSmmuBegin(smmu)) {
        return FALSE;
    }
    for (i = 0; i < count; i++) {
        if (!GpuSmmuMap(smmu, mappings[i].GmuAddress, mappings[i].Physical,
                        mappings[i].Size)) {
            return FALSE;
        }
        smmu->Log(smmu->LogContext, "smmu mapped", mappings[i].GmuAddress);
    }
    return GpuSmmuCommit(smmu, streamId, streamMask);
}

#define SMMU_CB_FAR_LO      0x060u
#define SMMU_CB_FAR_HI      0x064u
#define SMMU_CB_FSYNR0      0x068u

VOID GpuSmmuReportFaults(GPU_SMMU_CONTEXT *smmu)
{
    if (smmu == NULL || smmu->Mmio == NULL) {
        return;
    }
    smmu->Log(smmu->LogContext, "smmu cb fsr",
              SmmuRead(smmu, SmmuCbReg(smmu, SMMU_CB_FSR)));
    smmu->Log(smmu->LogContext, "smmu cb far lo",
              SmmuRead(smmu, SmmuCbReg(smmu, SMMU_CB_FAR_LO)));
    smmu->Log(smmu->LogContext, "smmu cb far hi",
              SmmuRead(smmu, SmmuCbReg(smmu, SMMU_CB_FAR_HI)));
    smmu->Log(smmu->LogContext, "smmu cb fsynr0",
              SmmuRead(smmu, SmmuCbReg(smmu, SMMU_CB_FSYNR0)));
    smmu->Log(smmu->LogContext, "smmu sgfsr now", SmmuRead(smmu, SMMU_SGFSR));
}

// Put the stream and the bank back the way they were, so a failed experiment leaves the
// SMMU as the firmware had it.
VOID GpuSmmuTeardown(GPU_SMMU_CONTEXT *smmu)
{
    if (smmu == NULL || smmu->Mmio == NULL) {
        return;
    }
    SmmuWrite(smmu, SMMU_SMR(smmu->StreamIndex), 0);
    SmmuWrite(smmu, SMMU_S2CR(smmu->StreamIndex), 0);
    SmmuWrite(smmu, SmmuCbReg(smmu, SMMU_CB_SCTLR), 0);
    SmmuWrite(smmu, SmmuCbReg(smmu, SMMU_CB_TLBIALL), 0);
    SmmuWrite(smmu, SmmuCbReg(smmu, SMMU_CB_TLBSYNC), 0);
}

// ---- v0.26 diagnostics ----------------------------------------------------------------
#define SMMU_SIDR2          0x028u
#define SMMU_CB_PAR         0x050u          // 64-bit
#define SMMU_CB_ATS1PR      0x800u          // 64-bit
#define SMMU_CB_ATSR        0x8F0u
#define SMMU_CB_PAR_F       0x1ull

// The global state as the firmware left it, before we take a bank: ID registers, every
// stream match and route, and every bank's type/VMID, format and control.  Logged in
// index order.
VOID GpuSmmuDumpGlobal(GPU_SMMU_CONTEXT *smmu)
{
    ULONG n, base = SmmuContextBankBase(smmu);

    smmu->Log(smmu->LogContext, "smmu dump scr0", SmmuRead(smmu, SMMU_SCR0));
    smmu->Log(smmu->LogContext, "smmu dump idr0", SmmuRead(smmu, SMMU_SIDR0));
    smmu->Log(smmu->LogContext, "smmu dump idr1", SmmuRead(smmu, SMMU_SIDR1));
    smmu->Log(smmu->LogContext, "smmu dump idr2", SmmuRead(smmu, SMMU_SIDR2));
    for (n = 0; n < 6; n++) {
        smmu->Log(smmu->LogContext, "smmu dump smr", SmmuRead(smmu, SMMU_SMR(n)));
        smmu->Log(smmu->LogContext, "smmu dump s2cr", SmmuRead(smmu, SMMU_S2CR(n)));
    }
    for (n = 0; n < 5; n++) {
        smmu->Log(smmu->LogContext, "smmu dump bank", n);
        smmu->Log(smmu->LogContext, "  cbar", SmmuRead(smmu, SMMU_CBAR(n)));
        smmu->Log(smmu->LogContext, "  cba2r", SmmuRead(smmu, SMMU_CBA2R(n)));
        smmu->Log(smmu->LogContext, "  sctlr",
                  SmmuRead(smmu, base + n * PAGE_SIZE + SMMU_CB_SCTLR));
        smmu->Log(smmu->LogContext, "  ttbr0 lo",
                  SmmuRead(smmu, base + n * PAGE_SIZE + SMMU_CB_TTBR0_LO));
    }
}

// Ask the SMMU itself to translate a GMU address through our bank (ATS1PR, as Linux
// arm_smmu_iova_to_phys_hard).  Returns the PAR: bit 0 set means the walk faulted.
ULONGLONG GpuSmmuTranslate(GPU_SMMU_CONTEXT *smmu, ULONG va)
{
    ULONG i;

    WRITE_REGISTER_ULONG64((volatile ULONG64 *)(smmu->Mmio + SmmuCbReg(smmu, SMMU_CB_ATS1PR)),
                           (ULONG64)(va & ~0xFFFu));
    for (i = 0; i < 5000; i++) {
        if ((SmmuRead(smmu, SmmuCbReg(smmu, SMMU_CB_ATSR)) & 1u) == 0) {
            break;
        }
        KeStallExecutionProcessor(1);
    }
    if (i == 5000) {
        return 0xFFFFFFFFFFFFFFFFull;   // the operation never finished
    }
    return READ_REGISTER_ULONG64((volatile ULONG64 *)(smmu->Mmio +
                                                      SmmuCbReg(smmu, SMMU_CB_PAR)));
}

// Context fault interrupt on or off; fault recording (CFRE) stays on either way.
VOID GpuSmmuSetFaultInterrupt(GPU_SMMU_CONTEXT *smmu, BOOLEAN enable)
{
    ULONG reg = SmmuCbReg(smmu, SMMU_CB_SCTLR);
    ULONG value = SmmuRead(smmu, reg);

    value = enable ? (value | SMMU_CB_SCTLR_CFIE) : (value & ~SMMU_CB_SCTLR_CFIE);
    SmmuWrite(smmu, reg, value);
    smmu->Log(smmu->LogContext, "smmu cb sctlr now", SmmuRead(smmu, reg));
}

// ---- v0.28 diagnostics ----------------------------------------------------------------
#define SMMU_CB_SCTLR_CFCFG (1u << 7)       // 1: a context fault stalls the transaction

// Remove page entries again (level 3 entry = 0) and flush the bank's TLB, so the GMU's next
// access to that range faults instead of reaching memory.
BOOLEAN GpuSmmuUnmap(GPU_SMMU_CONTEXT *smmu, ULONG va, ULONG size)
{
    PHYSICAL_ADDRESS level1Physical;
    ULONGLONG *level1 = SmmuLevel1(smmu, &level1Physical);
    ULONG page, level, i;

    for (page = 0; page < size; page += PAGE_SIZE) {
        ULONG address = va + page;
        ULONGLONG *table = level1;

        for (level = 1; level < 3; level++) {
            ULONG shift = 39u - level * LEVEL_BITS;
            ULONGLONG entry = table[(address >> shift) & (ENTRIES_PER_TABLE - 1)];

            if ((entry & PTE_VALID) == 0) {
                smmu->Log(smmu->LogContext, "smmu unmap: not mapped", address);
                return FALSE;
            }
            table = (ULONGLONG *)((UCHAR *)smmu->TableVirtual +
                (ULONG)((entry & 0x0000FFFFFFFFF000ull) -
                        (ULONGLONG)smmu->TablePhysical.QuadPart));
        }
        table[(address >> 12) & (ENTRIES_PER_TABLE - 1)] = 0;
    }
    KeMemoryBarrier();
    SmmuWrite(smmu, SmmuCbReg(smmu, SMMU_CB_TLBIALL), 0);
    SmmuWrite(smmu, SmmuCbReg(smmu, SMMU_CB_TLBSYNC), 0);
    for (i = 0; i < 100; i++) {
        if ((SmmuRead(smmu, SmmuCbReg(smmu, SMMU_CB_TLBSTATUS)) & 1u) == 0) {
            break;
        }
        KeStallExecutionProcessor(10);
    }
    smmu->Log(smmu->LogContext, "smmu unmapped", va);
    smmu->Log(smmu->LogContext, "smmu unmapped bytes", size);
    smmu->Log(smmu->LogContext, "smmu tlb sync waits", i);
    return TRUE;
}

// Faults stall instead of terminating: the GMU's access is held in the SMMU (no bus error
// back to the GMU, nothing reaches memory), FSR gets SS and FAR the address.
VOID GpuSmmuSetStallOnFault(GPU_SMMU_CONTEXT *smmu)
{
    ULONG reg = SmmuCbReg(smmu, SMMU_CB_SCTLR);

    SmmuWrite(smmu, reg, SMMU_CB_SCTLR_M | SMMU_CB_SCTLR_TRE | SMMU_CB_SCTLR_AFE |
                         SMMU_CB_SCTLR_CFRE | SMMU_CB_SCTLR_CFCFG);
    SmmuWrite(smmu, SmmuCbReg(smmu, SMMU_CB_FSR), 0xFFFFFFFFu);
    smmu->Log(smmu->LogContext, "smmu cb sctlr stall", SmmuRead(smmu, reg));
    smmu->Log(smmu->LogContext, "smmu cb fsr cleared", SmmuRead(smmu, SmmuCbReg(smmu, SMMU_CB_FSR)));
}

ULONG GpuSmmuReadFsynr0(GPU_SMMU_CONTEXT *smmu)
{
    return SmmuRead(smmu, SmmuCbReg(smmu, SMMU_CB_FSYNR0));
}

// v0.36: global fault registers.  0 = sGFSR, 1 = sGFSYNR0, 2 = sGFSYNR1 (stream id of an
// unmatched-stream fault in its low 16 bits).
ULONG GpuSmmuReadGlobalFault(GPU_SMMU_CONTEXT *smmu, ULONG which)
{
    static const ULONG regs[3] = { 0x048u, 0x050u, 0x054u };

    return SmmuRead(smmu, regs[which % 3u]);
}

ULONG GpuSmmuReadFsr(GPU_SMMU_CONTEXT *smmu)
{
    return SmmuRead(smmu, SmmuCbReg(smmu, SMMU_CB_FSR));
}

ULONG GpuSmmuReadFarLo(GPU_SMMU_CONTEXT *smmu)
{
    return SmmuRead(smmu, SmmuCbReg(smmu, SMMU_CB_FAR_LO));
}
