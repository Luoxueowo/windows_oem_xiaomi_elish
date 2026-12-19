// elish: see gpu_cp.c.  First CP bring-up on the Adreno 650 once the GMU has GX on.
#pragma once

#include "gmu_boot.h"

// SmmuMmio is the Adreno SMMU mapping the GMU code already uses (bank 0 / SMR 0 are the
// GMU's).  Returns TRUE when the CP executed our CP_MEM_WRITE.
BOOLEAN GpuCpRun(GMU_LOG Log, PVOID LogContext, volatile UCHAR *SmmuMmio);
