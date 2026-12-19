/*
 * Elish compatibility surface for the MatePad-derived WDDM v2 KMD.
 *
 * Deliberately does not start a DCVS worker or issue any new HFI / RPMh votes.
 * Elish's known-good GPU OPP remains g_gpuOpps[5] = 525000 kHz, selected by
 * gmu_hfi.c. Counters that require the MatePad DCVS worker are reported as 0.
 */
#include <ntddk.h>
#include "gmu_hfi.h"

ULONG GmuHfiGetCurrentFreqKhz(VOID) { return 525000u; }
VOID GmuDcvsNotifySubmit(VOID) { }
VOID GmuDcvsNotifyFState(ULONG FState) { UNREFERENCED_PARAMETER(FState); }
VOID GmuDcvsSetSuspended(BOOLEAN Suspended) { UNREFERENCED_PARAMETER(Suspended); }
VOID GmuDcvsGetStats(ULONG *PerfIndex, ULONG *FreqKhz, ULONG *BoostCount, ULONG *IdleCount, ULONG *SubmitSeq)
{
    if (PerfIndex) *PerfIndex = 5u;
    if (FreqKhz) *FreqKhz = 525000u;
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
