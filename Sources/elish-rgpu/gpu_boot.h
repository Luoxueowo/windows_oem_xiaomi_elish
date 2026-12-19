// elish B1 (2026-12-11): the Adreno 650 bring-up and the DDR vote, moved from the PEP into the KMD.
#pragma once

#include <ntddk.h>

typedef VOID (*EG_BOOT_LOG)(const CHAR *Tag, ULONG64 Value);

// DriverEntry, after DxgkInitialize succeeded.  Registry = the service key DriverEntry got.
VOID EgBootStart(PUNICODE_STRING Registry, ULONG LoadNo, EG_BOOT_LOG Log);

// DriverUnload: stops the threads and waits for them.
VOID EgBootStop(VOID);

// TRUE once GPUCC registers may be read: the GPU AHB clock and CX domain are on (our bring-up
// powered them, or the PEP did at boot).  EgHwPoll must not touch GPUCC before (bus hang).
BOOLEAN EgBootGpuccSafe(VOID);
