/*
 * Elish compatibility surface for the MatePad-derived WDDM v2 KMD.
 *
 * Deliberately does not start a DCVS worker or issue any new HFI / RPMh votes.
 * The GPU OPP is the one gmu_hfi.c voted: f670 (2026-12-21) that is the level from
 * the registry (GpuPerfKhz, default 670 MHz) with a fallback to the level below when
 * the GMU refuses it, so the frequency reported here is the one that really runs.
 * Counters that require the MatePad DCVS worker are reported as 0.
 */
#include <ntddk.h>
#include "gmu_hfi.h"

ULONG GmuHfiGetCurrentFreqKhz(VOID) { return GmuHfiGetPerfKhz(); }
VOID GmuDcvsNotifySubmit(VOID) { }
VOID GmuDcvsNotifyFState(ULONG FState) { UNREFERENCED_PARAMETER(FState); }
VOID GmuDcvsSetSuspended(BOOLEAN Suspended) { UNREFERENCED_PARAMETER(Suspended); }
VOID GmuDcvsGetStats(ULONG *PerfIndex, ULONG *FreqKhz, ULONG *BoostCount, ULONG *IdleCount, ULONG *SubmitSeq)
{
    if (PerfIndex) *PerfIndex = GmuHfiGetPerfIndex();
    if (FreqKhz) *FreqKhz = GmuHfiGetPerfKhz();
    if (BoostCount) *BoostCount = 0u;
    if (IdleCount) *IdleCount = 0u;
    if (SubmitSeq) *SubmitSeq = 0u;
}
VOID GmuDcvsGetPowerStats(ULONG *FState, ULONG *FStateTransitions, ULONG *Suspended, ULONG *HfiFails)
{
    if (FState) *FState = 0u;
    if (FStateTransitions) *FStateTransitions = 0u;
    if (Suspended) *Suspended = 0u;
    if (HfiFails) *HfiFails = 0u;
}
