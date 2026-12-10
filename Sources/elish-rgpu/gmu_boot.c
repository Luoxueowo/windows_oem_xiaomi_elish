// elish: bring the Adreno 650 GMU out of reset, after Linux v6.6 a6xx_gmu_resume ->
// a6xx_gmu_fw_start (cold boot, a650 family, idle level ACTIVE).  The caller has already
// turned on the CX rail and the GPU clocks (that is what the PEP does from v0.7 on).
//
// This stops at the point where the GMU firmware reports that it initialized: the first
// milestone.  The HFI queue protocol and the GPU side come after that works.
//
// Every step writes its name and the value it read to the caller's log before the access,
// so a hang or a reset names the register it died on.
#include <ntddk.h>

#include "gmu_fw.h"
#include "gmu_regs.h"
#include "gmu_boot.h"

#define GMU_POLL_US         100u        // Linux polls every 100 us ...
#define GMU_POLL_COUNT      100u        // ... for 10 ms
#define GMU_INIT_POLL_COUNT 2000u       // firmware init: 200 ms, well past Linux's 10 ms

static ULONG GmuRead(volatile UCHAR *base, ULONG reg)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(base + reg));
}

static VOID GmuWrite(volatile UCHAR *base, ULONG reg, ULONG value)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(base + reg), value);
}

// Poll until (value & Mask) == Want, or give up after 10 ms.  Returns the last value read
// through Last, so the caller can log what it actually saw.
static BOOLEAN GmuPollFor(volatile UCHAR *base, ULONG reg, ULONG mask, ULONG want,
                          ULONG *last, ULONG count)
{
    ULONG i, value = 0;

    for (i = 0; i < count; i++) {
        value = READ_REGISTER_ULONG((volatile ULONG *)(base + reg));
        if ((value & mask) == want) {
            *last = value;
            return TRUE;
        }
        KeStallExecutionProcessor(GMU_POLL_US);
    }
    *last = value;
    return FALSE;
}

static BOOLEAN GmuPoll(volatile UCHAR *base, ULONG reg, ULONG mask, ULONG want,
                       ULONG *last)
{
    ULONG i, value = 0;

    for (i = 0; i < GMU_POLL_COUNT; i++) {
        value = GmuRead(base, reg);
        if ((value & mask) == want) {
            *last = value;
            return TRUE;
        }
        KeStallExecutionProcessor(GMU_POLL_US);
    }
    *last = value;
    return FALSE;
}

// One-time RSC and PDC setup (Linux a6xx_gmu_rpmh_init).  On the a650 family the PDC
// power-up sequence already lives in the AOP, so only the RSC side is programmed here.
static VOID GmuRpmhInit(GMU_CONTEXT *gmu)
{
    volatile UCHAR *rscc = gmu->Rscc;
    ULONG value;

    gmu->Log(gmu->LogContext, "gmu rpmh init", 0);
    GmuWrite(rscc, RSCC_RSC_STATUS0_DRV0, RSCC_STATUS_SDE_CG_OFF);
    GmuWrite(rscc, RSCC_PDC_SLAVE_ID_DRV0, 1);
    GmuWrite(rscc, RSCC_HIDDEN_TCS_CMD0_DATA, 0);
    GmuWrite(rscc, RSCC_HIDDEN_TCS_CMD0_ADDR, 0);
    GmuWrite(rscc, RSCC_HIDDEN_TCS_CMD0_DATA + R(2), 0);
    GmuWrite(rscc, RSCC_HIDDEN_TCS_CMD0_ADDR + R(2), 0);
    GmuWrite(rscc, RSCC_HIDDEN_TCS_CMD0_DATA + R(4), 0x80000000u);
    GmuWrite(rscc, RSCC_HIDDEN_TCS_CMD0_ADDR + R(4), 0);
    GmuWrite(rscc, RSCC_OVERRIDE_START_ADDR, 0);
    GmuWrite(rscc, RSCC_PDC_SEQ_START_ADDR, RSCC_PDC_SEQ_START_VALUE);
    GmuWrite(rscc, RSCC_PDC_MATCH_VALUE_LO, RSCC_PDC_MATCH_LO_VALUE);
    GmuWrite(rscc, RSCC_PDC_MATCH_VALUE_HI, RSCC_PDC_MATCH_HI_VALUE);

    GmuWrite(rscc, RSCC_SEQ_MEM_0_DRV0 + R(0), RSCC_SEQ_MEM_A650_0);
    GmuWrite(rscc, RSCC_SEQ_MEM_0_DRV0 + R(1), RSCC_SEQ_MEM_A650_1);
    GmuWrite(rscc, RSCC_SEQ_MEM_0_DRV0 + R(2), RSCC_SEQ_MEM_A650_2);
    GmuWrite(rscc, RSCC_SEQ_MEM_0_DRV0 + R(3), RSCC_SEQ_MEM_A650_3);
    GmuWrite(rscc, RSCC_SEQ_MEM_0_DRV0 + R(4), RSCC_SEQ_MEM_A650_4);

    GmuWrite(gmu->Pdc, PDC_GPU_SEQ_START_ADDR, 0);
    GmuWrite(gmu->Pdc, PDC_GPU_ENABLE_PDC, GMU_PDC_ENABLE_VALUE);
    KeMemoryBarrier();

    // Leave the RSC parked, as Linux does at the end of rpmh_init.
    GmuWrite(gmu->Mmio, GMU_RSCC_CONTROL_REQ, GMU_RSCC_REQ_SLEEP);
    if (!GmuPoll(rscc, RSCC_RSC_STATUS0_DRV0, RSCC_STATUS_RSC_OFF, RSCC_STATUS_RSC_OFF,
                 &value)) {
        gmu->Log(gmu->LogContext, "gmu rsc park timed out, status", value);
    }
    GmuWrite(gmu->Mmio, GMU_RSCC_CONTROL_REQ, 0);
}

// Put the GMU back where a cold boot can start from: CM3 in reset and the RSC parked.
// v0.14 failed on a second attempt where v0.13 had succeeded and left the GMU running,
// so every boot now begins from a known state.  Linux a6xx_rpmh_stop.
VOID GmuStop(GMU_CONTEXT *gmu)
{
    ULONG value;

    if (gmu == NULL || gmu->Mmio == NULL || gmu->Rscc == NULL) {
        return;
    }
    gmu->Log(gmu->LogContext, "gmu stop, sysreset was",
             GmuRead(gmu->Mmio, GMU_CM3_SYSRESET));
    GmuWrite(gmu->Mmio, GMU_CM3_SYSRESET, 1);
    GmuWrite(gmu->Mmio, GMU_RSCC_CONTROL_REQ, GMU_RSCC_REQ_SLEEP);
    if (!GmuPoll(gmu->Rscc, RSCC_RSC_STATUS0_DRV0, RSCC_STATUS_RSC_OFF,
                 RSCC_STATUS_RSC_OFF, &value)) {
        gmu->Log(gmu->LogContext, "gmu rsc not parked, status", value);
    }
    GmuWrite(gmu->Mmio, GMU_RSCC_CONTROL_REQ, 0);
}

// Linux a6xx_rpmh_start: ask the RSC to wake the GPU rails.
static BOOLEAN GmuRpmhStart(GMU_CONTEXT *gmu)
{
    ULONG value;

    gmu->Log(gmu->LogContext, "gmu rpmh start", 0);
    GmuWrite(gmu->Mmio, GMU_RSCC_CONTROL_REQ, GMU_RSCC_REQ_WAKE);
    KeMemoryBarrier();
    if (!GmuPoll(gmu->Mmio, GMU_RSCC_CONTROL_ACK, GMU_RSCC_REQ_WAKE, GMU_RSCC_REQ_WAKE,
                 &value)) {
        gmu->Log(gmu->LogContext, "gmu rsc wake not acked, ack", value);
        return FALSE;
    }
    if (!GmuPoll(gmu->Rscc, RSCC_SEQ_BUSY_DRV0, 0xFFFFFFFFu, 0, &value)) {
        gmu->Log(gmu->LogContext, "gmu rsc sequence stuck, busy", value);
        return FALSE;
    }
    GmuWrite(gmu->Mmio, GMU_RSCC_CONTROL_REQ, 0);
    gmu->Log(gmu->LogContext, "gmu rpmh started", 0);
    return TRUE;
}

typedef struct _GMU_FW_LOAD_STATE {
    GMU_CONTEXT *Gmu;
    ULONG Written;
    ULONG Unmatched;
    ULONG Mismatched;       // words that did not read back as written
} GMU_FW_LOAD_STATE;

// Copy one firmware block to its destination.  ITCM and DTCM are register windows, so
// they are written a dword at a time; the rest goes to the memory the GMU maps itself.
static VOID GmuFwPlace(PVOID context, const GMU_FW_BLOCK *block)
{
    GMU_FW_LOAD_STATE *state = (GMU_FW_LOAD_STATE *)context;
    GMU_CONTEXT *gmu = state->Gmu;
    ULONG reg, i;

    if (block->Where == GmuFwItcm || block->Where == GmuFwDtcm) {
        reg = (block->Where == GmuFwItcm ? GMU_CM3_ITCM_START : GMU_CM3_DTCM_START) +
              block->Offset;
        for (i = 0; i + 4 <= block->Size; i += 4) {
            ULONG word;

            RtlCopyMemory(&word, block->Data + i, sizeof(word));
            GmuWrite(gmu->Mmio, reg + i, word);
        }
        // Read the code back: if these register windows do not hold what we wrote,
        // the CM3 has no firmware to run and nothing later can work.
        for (i = 0; i + 4 <= block->Size; i += 4) {
            ULONG word;

            RtlCopyMemory(&word, block->Data + i, sizeof(word));
            if (GmuRead(gmu->Mmio, reg + i) != word) {
                if (state->Mismatched == 0) {
                    gmu->Log(gmu->LogContext, "gmu fw first mismatch at",
                             block->Address + i);
                }
                state->Mismatched++;
            }
        }
        state->Written += block->Size;
        return;
    }
    // Memory block: it must fall inside the region we gave the GMU (icache at 0x4000).
    if (gmu->IcacheVirtual != NULL &&
        block->Offset >= gmu->IcacheGmuAddress &&
        block->Offset - gmu->IcacheGmuAddress < gmu->IcacheSize &&
        block->Size <= gmu->IcacheSize - (block->Offset - gmu->IcacheGmuAddress)) {
        RtlCopyMemory(gmu->IcacheVirtual + (block->Offset - gmu->IcacheGmuAddress),
                      block->Data, block->Size);
        state->Written += block->Size;
        return;
    }
    gmu->Log(gmu->LogContext, "gmu fw block unplaced at", block->Address);
    state->Unmatched++;
}

// Linux a6xx_gmu_fw_start + a6xx_gmu_start, cold boot.
BOOLEAN GmuBoot(GMU_CONTEXT *gmu, const UCHAR *Image, ULONG Length)
{
    GMU_FW_LOAD_STATE state;
    ULONG value, want, mask;

    if (gmu == NULL || gmu->Mmio == NULL || gmu->Rscc == NULL || gmu->Pdc == NULL) {
        return FALSE;
    }

    // Start from a defined state even if a previous attempt left the GMU running.
    // Only the CM3 reset here: the RSC cannot be parked before its microcode is
    // loaded, which is what GmuRpmhInit does next (and it parks the RSC at its end).
    gmu->Log(gmu->LogContext, "gmu sysreset at entry",
             GmuRead(gmu->Mmio, GMU_CM3_SYSRESET));
    GmuWrite(gmu->Mmio, GMU_CM3_SYSRESET, 1);

    GmuRpmhInit(gmu);

    // Interrupts stay masked: this driver polls.
    GmuWrite(gmu->Mmio, GMU_AO_HOST_INTERRUPT_CLR, 0xFFFFFFFFu);
    GmuWrite(gmu->Mmio, GMU_AO_HOST_INTERRUPT_MASK, 0xFFFFFFFFu);

    GmuWrite(gmu->Mmio, GMU_CX_FALNEXT_INTF, 1);
    GmuWrite(gmu->Mmio, GMU_CX_FAL_INTF, 1);
    GmuWrite(gmu->Mmio, GMU_GENERAL_7, 1);      // register retention

    if (!GmuRpmhStart(gmu)) {
        return FALSE;
    }

    state.Gmu = gmu;
    state.Written = 0;
    state.Unmatched = 0;
    state.Mismatched = 0;
    gmu->Log(gmu->LogContext, "gmu fw load", Length);
    if (!GmuFwWalk(Image, Length, GmuFwPlace, &state)) {
        gmu->Log(gmu->LogContext, "gmu fw image malformed", Length);
        return FALSE;
    }
    gmu->Log(gmu->LogContext, "gmu fw bytes written", state.Written);
    gmu->Log(gmu->LogContext, "gmu fw words mismatched", state.Mismatched);
    if (state.Unmatched != 0) {
        gmu->Log(gmu->LogContext, "gmu fw blocks unplaced", state.Unmatched);
        return FALSE;
    }

    GmuWrite(gmu->Mmio, GMU_CM3_FW_INIT_RESULT, 0);
    GmuWrite(gmu->Mmio, GMU_CM3_BOOT_CONFIG, GMU_BOOT_CONFIG_VALUE);
    GmuWrite(gmu->Mmio, GMU_HFI_QTBL_ADDR, gmu->HfiGmuAddress);
    GmuWrite(gmu->Mmio, GMU_HFI_QTBL_INFO, 1);
    GmuWrite(gmu->Mmio, GMU_AHB_FENCE_RANGE_0, GMU_AHB_FENCE_RANGE_VALUE);
    GmuWrite(gmu->Mmio, GMU_CM3_CFG, GMU_CM3_CFG_VALUE);
    GmuWrite(gmu->Mmio, GMU_HFI_SFR_ADDR, gmu->GmuChipId);
    GmuWrite(gmu->Mmio, GMU_PWR_COL_CP_MSG,
             gmu->LogGmuAddress | (gmu->LogSize / PAGE_SIZE - 1));

    // Idle level ACTIVE: write-back buffers off, no power collapse, RPMh votes on.
    GmuWrite(gmu->Mmio, GMU_SYS_BUS_CONFIG, 1);
    GmuWrite(gmu->Mmio, GMU_ICACHE_CONFIG, 1);
    GmuWrite(gmu->Mmio, GMU_DCACHE_CONFIG, 1);
    GmuWrite(gmu->Mmio, GMU_PWR_COL_INTER_FRAME_CTRL, GMU_PWR_COL_IFC_ACTIVE);
    value = GmuRead(gmu->Mmio, GMU_RPMH_CTRL);
    GmuWrite(gmu->Mmio, GMU_RPMH_CTRL, value |
             GMU_RPMH_INTERFACE_ENABLE | GMU_RPMH_LLC_VOTE_ENABLE |
             GMU_RPMH_DDR_VOTE_ENABLE | GMU_RPMH_MX_VOTE_ENABLE |
             GMU_RPMH_CX_VOTE_ENABLE | GMU_RPMH_GFX_VOTE_ENABLE);

    // Which ready value to expect depends on the firmware version in DTCM.
    value = GmuRead(gmu->Mmio, GMU_CM3_DTCM_START + GMU_FW_VERSION_AT_DTCM);
    gmu->Log(gmu->LogContext, "gmu fw version word", value);
    if (value <= GMU_FW_VERSION_OLD_MAX) {
        mask = 0xFFFFFFFFu;
        want = GMU_FW_READY_OLD;
    } else {
        mask = GMU_FW_READY_NEW_MASK;
        want = GMU_FW_READY_NEW;
    }

    gmu->Log(gmu->LogContext, "gmu release reset, expecting", want);
    gmu->Log(gmu->LogContext, "gmu counter before release",
             GmuRead(gmu->Mmio, GMU_ALWAYS_ON_COUNTER_L));
    gmu->Log(gmu->LogContext, "gmu sptprac status",
             GmuRead(gmu->Mmio, GMU_SPTPRAC_PWR_CLK_STATUS));
    // Confirm the configuration registers kept what we put in them.
    gmu->Log(gmu->LogContext, "gmu boot config readback",
             GmuRead(gmu->Mmio, GMU_CM3_BOOT_CONFIG));
    gmu->Log(gmu->LogContext, "gmu hfi qtbl readback",
             GmuRead(gmu->Mmio, GMU_HFI_QTBL_ADDR));
    gmu->Log(gmu->LogContext, "gmu cm3 cfg readback",
             GmuRead(gmu->Mmio, GMU_CM3_CFG));

    GmuWrite(gmu->Mmio, GMU_CM3_SYSRESET, 1);
    GmuWrite(gmu->Mmio, GMU_PWR_COL_CP_RESP, 0);
    GmuWrite(gmu->Mmio, GMU_CM3_SYSRESET, 0);

    if (!GmuPollFor(gmu->Mmio, GMU_CM3_FW_INIT_RESULT, mask, want, &value,
                    GMU_INIT_POLL_COUNT)) {
        gmu->Log(gmu->LogContext, "gmu fw init timed out, result", value);
        // What the GMU looks like when it did not come up, to tell "no clock" from
        // "firmware ran and stopped".
        gmu->Log(gmu->LogContext, "gmu counter after timeout",
                 GmuRead(gmu->Mmio, GMU_ALWAYS_ON_COUNTER_L));
        gmu->Log(gmu->LogContext, "gmu sysreset readback",
                 GmuRead(gmu->Mmio, GMU_CM3_SYSRESET));
        gmu->Log(gmu->LogContext, "gmu hfi ctrl status",
                 GmuRead(gmu->Mmio, GMU_HFI_CTRL_STATUS));
        gmu->Log(gmu->LogContext, "gmu rscc status",
                 READ_REGISTER_ULONG((volatile ULONG *)(gmu->Rscc +
                     RSCC_RSC_STATUS0_DRV0)));
        return FALSE;
    }
    gmu->Log(gmu->LogContext, "gmu fw init result", value);
    gmu->Log(gmu->LogContext, "gmu counter after init",
             GmuRead(gmu->Mmio, GMU_ALWAYS_ON_COUNTER_L));
    return TRUE;
}
