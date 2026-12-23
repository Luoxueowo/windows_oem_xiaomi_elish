// elish: see gmu_hfi.c.  HFI is the message channel between the CPU and the GMU: a
// table and two ring queues in memory both can see, plus one interrupt each way.
#pragma once

#include "gmu_boot.h"

// Queue headers are what the GMU reads to find each ring.
#pragma pack(push, 4)
typedef struct _HFI_TABLE_HEADER {
    ULONG Version;
    ULONG Size;             // dwords, header plus every queue header
    ULONG Qhdr0Offset;      // dwords from the start of the table
    ULONG QhdrSize;         // dwords
    ULONG NumQueues;
    ULONG ActiveQueues;
} HFI_TABLE_HEADER;

typedef struct _HFI_QUEUE_HEADER {
    ULONG Status;
    ULONG Iova;             // the queue's data, as the GMU sees it
    ULONG Type;
    ULONG Size;             // dwords
    ULONG MsgSize;
    ULONG Dropped;
    ULONG RxWatermark;
    ULONG TxWatermark;
    ULONG RxRequest;
    ULONG TxRequest;
    ULONG ReadIndex;
    ULONG WriteIndex;
} HFI_QUEUE_HEADER;
#pragma pack(pop)

// Ask the GMU for its firmware version over HFI.  Returns TRUE when the GMU answered;
// Version then holds what it reported.  This is the smallest round trip there is, so it
// shows the channel works without changing any GMU state.
BOOLEAN GmuHfiStart(GMU_CONTEXT *Gmu, ULONG *Version);

// The same channel bring-up in three separate steps (v0.25), so the caller can watch the
// GMU between them.
VOID GmuHfiPrepare(GMU_CONTEXT *Gmu);       // v0.29: before GmuBoot
VOID GmuHfiStep1Unmask(GMU_CONTEXT *Gmu);
BOOLEAN GmuHfiStep2CtrlInit(GMU_CONTEXT *Gmu);
BOOLEAN GmuHfiStep3Send(GMU_CONTEXT *Gmu);
BOOLEAN GmuHfiStepMessage(GMU_CONTEXT *Gmu, ULONG Step);   // 4 bw, 5 core fw start, 6 start, 7 set freq
BOOLEAN GmuHfiOobGpuSet(GMU_CONTEXT *Gmu);                 // v0.33: GX on via the GMU

// v0.28: called right after the doorbell and after every 5 ms wait chunk, when set.
extern VOID (*g_HfiPollHook)(PVOID Context);
extern PVOID g_HfiPollContext;
extern ULONG g_HfiDdrLevel;     // Q1b: 0 = bw table "off" only, 1 = + DDR level voted with the GPU freq


/* KMD v2 compatibility surface. These routines expose Elish's existing fixed HFI OPP
 * without starting a DCVS worker or changing the verified GMU power/clock sequence. */
ULONG GmuHfiGetCurrentFreqKhz(VOID);

// f670 (2026-12-21): the GPU performance level that was actually voted (see gmu_hfi.c).
// The level is picked from the registry (GpuPerfKhz) and falls back one step down when the
// GMU refuses the vote, so the frequency that ends up running is not known before the
// vote; these two calls report it.
VOID  GmuHfiSetPerfRequestKhz(ULONG khz);
ULONG GmuHfiGetPerfKhz(VOID);
ULONG GmuHfiGetPerfIndex(VOID);
VOID GmuDcvsNotifySubmit(VOID);
VOID GmuDcvsNotifyFState(ULONG FState);
VOID GmuDcvsSetSuspended(BOOLEAN Suspended);
VOID GmuDcvsGetStats(ULONG *PerfIndex, ULONG *FreqKhz, ULONG *BoostCount, ULONG *IdleCount, ULONG *SubmitSeq);
VOID GmuDcvsGetPowerStats(ULONG *FState, ULONG *FStateTransitions, ULONG *Suspended, ULONG *HfiFails);
