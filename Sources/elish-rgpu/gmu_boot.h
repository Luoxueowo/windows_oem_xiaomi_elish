// elish: see gmu_boot.c.  The caller maps the three register blocks, allocates the
// memory the GMU needs, sets up the SMMU so the GMU can reach it, and passes all of it
// here.  Log is called before each step, so an access that never returns is named.
#pragma once

typedef VOID (*GMU_LOG)(PVOID Context, const CHAR *Name, ULONG Value);

typedef struct _GMU_CONTEXT {
    volatile UCHAR *Mmio;           // GMU_BASE
    volatile UCHAR *Rscc;           // GMU_RSCC_BASE
    volatile UCHAR *Pdc;            // GMU_PDC_BASE

    UCHAR *IcacheVirtual;           // our mapping of the GMU's icache memory
    ULONG IcacheGmuAddress;         // where the GMU sees it (0x4000)
    ULONG IcacheSize;

    UCHAR *HfiVirtual;              // our mapping of the HFI region
    ULONG HfiGmuAddress;            // HFI queue table, as the GMU sees it
    ULONG LogGmuAddress;            // GMU log buffer, as the GMU sees it
    ULONG LogSize;

    ULONG GmuChipId;                // chip id in the GMU's own packing

    GMU_LOG Log;
    PVOID LogContext;
} GMU_CONTEXT;

BOOLEAN GmuBoot(GMU_CONTEXT *Gmu, const UCHAR *Image, ULONG Length);

// CM3 into reset and the RSC parked, so the next attempt starts from a known state.
VOID GmuStop(GMU_CONTEXT *Gmu);
