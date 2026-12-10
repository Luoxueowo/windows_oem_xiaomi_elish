#pragma once

#include <ntddk.h>

typedef struct _ELISH_BRINGUP_STATE {
    BOOLEAN Ready;
    volatile UCHAR *Gpucc;
    volatile UCHAR *Smmu;
    volatile UCHAR *Gpu;
    ULONG CbBase;
    ULONG64 *Root;
    ULONG *Ring;
    volatile ULONG *Scratch;
    ULONG Wptr;
    ULONG FailStage;
    ULONG FailCode;
} ELISH_BRINGUP_STATE;

BOOLEAN ElishGpuBringUp(ELISH_BRINGUP_STATE *State);
