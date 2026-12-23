// elish: the HFI message channel to the GMU, after Linux v6.6 a6xx_hfi.c.
//
// Layout inside the 16 KB region the GMU sees at HfiGmuAddress:
//   +0x0000  table header, then one queue header per queue
//   +0x1000  queue 0, commands from us to the GMU
//   +0x2000  queue 1, responses from the GMU to us
// Each queue is a ring of 1024 dwords.  After writing to the command ring we poke the
// GMU, and we poll its interrupt status for the answer instead of taking an interrupt.
//
// This file only does the smallest round trip: ask the GMU its firmware version.  The
// perf and bandwidth tables, which the GMU wants before it will do real work, come next.
#include <ntddk.h>

#include "gmu_regs.h"
#include "gmu_boot.h"
#include "gmu_hfi.h"

VOID (*g_HfiPollHook)(PVOID Context) = NULL;
PVOID g_HfiPollContext = NULL;

// Q1b (2026-12-11): DDR bandwidth through the GMU (pipa method), so no apps RSC TCS is needed
// (QualcommPEP owns those).  0 = one "off" level as before; 1 = second level with the G4 "linux"
// BCM votes, voted together with the GPU frequency.  Set by gpu_boot.c from GmuDdrVote.
ULONG g_HfiDdrLevel = 0;

#define GMU_HOST2GMU_INTR_SET   R(0x5194u)
#define GMU_GMU2HOST_INTR_CLR   R(0x5191u)
#define GMU_GMU2HOST_INTR_INFO  R(0x5192u)
#define GMU_GMU2HOST_INTR_MASK  R(0x5193u)
#define GMU_INTR_INFO_MSGQ      0x00000001u
#define GMU_INTR_INFO_CM3_FAULT 0x00800000u

#define HFI_QUEUE_COUNT         2u
#define HFI_QUEUE_DWORDS        (0x1000u / 4u)
#define HFI_QUEUE_0_OFFSET      0x1000u
#define HFI_QUEUE_1_OFFSET      0x2000u

#define HFI_MSG_CMD             0u
#define HFI_H2F_MSG_FW_VERSION  1u
#define HFI_H2F_MSG_BW_TABLE    3u
#define HFI_H2F_MSG_PERF_TABLE  4u
#define HFI_H2F_MSG_START       10u
#define HFI_H2F_MSG_CORE_FW_START 14u
#define HFI_F2H_MSG_ERROR       100u

#define HFI_HEADER_ID(h)        ((h) & 0xFFu)
#define HFI_HEADER_SIZE(h)      (((h) >> 8) & 0xFFu)
#define HFI_HEADER_SEQNUM(h)    (((h) >> 20) & 0xFFFu)

// The version we claim to speak, the value Linux sends (1.10).
#define HFI_SUPPORTED_VERSION   ((1u << 28) | (1u << 19) | (1u << 17))

#define HFI_RESPONSE_DWORDS     19u     // header, ret_header, error, 16 payload

typedef struct _HFI_STATE {
    GMU_CONTEXT *Gmu;
    HFI_QUEUE_HEADER *Headers;
    ULONG *Command;
    ULONG *Response;
    ULONG Seqnum;
} HFI_STATE;

static ULONG GmuRead(GMU_CONTEXT *gmu, ULONG reg)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(gmu->Mmio + reg));
}

static VOID GmuWrite(GMU_CONTEXT *gmu, ULONG reg, ULONG value)
{
    WRITE_REGISTER_ULONG((volatile ULONG *)(gmu->Mmio + reg), value);
}

static VOID HfiQueueInit(HFI_QUEUE_HEADER *header, ULONG iova, ULONG id)
{
    RtlZeroMemory(header, sizeof(*header));
    header->Iova = iova;
    header->Type = (10u << 8) | id;
    header->Status = 1;
    header->Size = HFI_QUEUE_DWORDS;
    header->RxWatermark = 1;
    header->TxWatermark = 1;
    header->RxRequest = 1;
}

// Lay out the table and the two queues in the shared region.
static VOID HfiLayout(HFI_STATE *hfi)
{
    GMU_CONTEXT *gmu = hfi->Gmu;
    UCHAR *base = gmu->HfiVirtual;
    HFI_TABLE_HEADER *table = (HFI_TABLE_HEADER *)base;

    RtlZeroMemory(base, HFI_QUEUE_1_OFFSET + 0x1000u);
    hfi->Headers = (HFI_QUEUE_HEADER *)(base + sizeof(*table));
    hfi->Command = (ULONG *)(base + HFI_QUEUE_0_OFFSET);
    hfi->Response = (ULONG *)(base + HFI_QUEUE_1_OFFSET);

    table->Version = 0;
    table->Size = (sizeof(*table) + HFI_QUEUE_COUNT * sizeof(HFI_QUEUE_HEADER)) / 4;
    table->Qhdr0Offset = sizeof(*table) / 4;
    table->QhdrSize = sizeof(HFI_QUEUE_HEADER) / 4;
    table->NumQueues = HFI_QUEUE_COUNT;
    table->ActiveQueues = HFI_QUEUE_COUNT;

    HfiQueueInit(&hfi->Headers[0], gmu->HfiGmuAddress + HFI_QUEUE_0_OFFSET, 0);
    HfiQueueInit(&hfi->Headers[1], gmu->HfiGmuAddress + HFI_QUEUE_1_OFFSET, 1);
    KeMemoryBarrier();
}

// Put a message on the command ring and poke the GMU.  Non-legacy queues are padded to
// a multiple of four dwords with a filler the GMU firmware expects.
static BOOLEAN HfiWrite(HFI_STATE *hfi, const ULONG *data, ULONG dwords)
{
    HFI_QUEUE_HEADER *header = &hfi->Headers[0];
    ULONG index = header->WriteIndex;
    ULONG space = (header->ReadIndex - index - 1u) % HFI_QUEUE_DWORDS;
    ULONG i;

    if (space < dwords) {
        header->Dropped++;
        return FALSE;
    }
    for (i = 0; i < dwords; i++) {
        hfi->Command[index] = data[i];
        index = (index + 1) % HFI_QUEUE_DWORDS;
    }
    while (index % 4u != 0) {
        hfi->Command[index] = 0xFAFAFAFAu;
        index = (index + 1) % HFI_QUEUE_DWORDS;
    }
    header->WriteIndex = index;
    KeMemoryBarrier();
    GmuWrite(hfi->Gmu, GMU_HOST2GMU_INTR_SET, 0x01);
    return TRUE;
}

// Take one message off the response ring.  Returns its size in dwords, 0 if empty.
static ULONG HfiRead(HFI_STATE *hfi, ULONG *data, ULONG dwords)
{
    HFI_QUEUE_HEADER *header = &hfi->Headers[1];
    ULONG index = header->ReadIndex;
    ULONG size, i;

    if (index == header->WriteIndex) {
        header->RxRequest = 1;
        return 0;
    }
    size = HFI_HEADER_SIZE(hfi->Response[index]);
    if (size == 0 || size > dwords) {
        // Not something we can hold: drop the queue rather than read past our buffer.
        header->ReadIndex = header->WriteIndex;
        return 0;
    }
    for (i = 0; i < size; i++) {
        data[i] = hfi->Response[index];
        index = (index + 1) % HFI_QUEUE_DWORDS;
    }
    index = (index + 3u) & ~3u;
    header->ReadIndex = index % HFI_QUEUE_DWORDS;
    return size;
}

// Send one message and wait up to half a second for its acknowledgement.
static BOOLEAN HfiSend(HFI_STATE *hfi, ULONG id, ULONG *message, ULONG dwords,
                       ULONG *payload, ULONG payloadDwords)
{
    GMU_CONTEXT *gmu = hfi->Gmu;
    ULONG response[HFI_RESPONSE_DWORDS];
    ULONG seqnum = (++hfi->Seqnum) % 0xFFFu;
    ULONG wait, size, i, chunk;
    ULONG info = 0;

    message[0] = (seqnum << 20) | (HFI_MSG_CMD << 16) | (dwords << 8) | id;
    gmu->Log(gmu->LogContext, "hfi send id", id);
    if (!HfiWrite(hfi, message, dwords)) {
        gmu->Log(gmu->LogContext, "hfi command queue full", 0);
        return FALSE;
    }

    // v0.20 waited the whole half second in one go and the tablet reset during the very
    // log line that said nothing had come back, so everything after it was lost.  Wait in
    // ten 50 ms chunks instead and record the queue after each one: every chunk reaches
    // the file before the next starts, so whatever the GMU did with our message survives
    // the reset.  The command read index is the one that matters -- if it moves, the GMU
    // took the message off the ring.
    // v0.21: the reset came 50-100 ms after the poke, so v0.22 samples every 5 ms and
    // logs only the command read index (into the small append-only gmu log).
    gmu->Log(gmu->LogContext, "hfi cmd wr", hfi->Headers[0].WriteIndex);
    if (g_HfiPollHook != NULL) {
        g_HfiPollHook(g_HfiPollContext);    // v0.28: SMMU fault state right after the doorbell
    }
    for (chunk = 0; chunk < 40; chunk++) {
        for (wait = 0; wait < 50; wait++) {
            info = GmuRead(gmu, GMU_GMU2HOST_INTR_INFO);
            if ((info & GMU_INTR_INFO_MSGQ) != 0) {
                break;
            }
            if (hfi->Headers[1].WriteIndex != hfi->Headers[1].ReadIndex) {
                gmu->Log(gmu->LogContext, "hfi answer seen without interrupt", wait);
                break;
            }
            KeStallExecutionProcessor(100);
        }
        if (wait < 50) {
            break;
        }
        gmu->Log(gmu->LogContext, "hfi cmd rd", hfi->Headers[0].ReadIndex);
        if (g_HfiPollHook != NULL) {
            g_HfiPollHook(g_HfiPollContext);
        }
        if ((chunk & 7u) == 7u) {
            gmu->Log(gmu->LogContext, "hfi intr", info);
        }
    }
    if (chunk == 40) {
        // Nothing came back.  What the GMU did with our message is in the queue
        // headers: a command read index that moved means it read the message.
        gmu->Log(gmu->LogContext, "hfi no answer, intr info",
                 GmuRead(gmu, GMU_GMU2HOST_INTR_INFO));
        gmu->Log(gmu->LogContext, "hfi cmd status", hfi->Headers[0].Status);
        gmu->Log(gmu->LogContext, "hfi cmd read index", hfi->Headers[0].ReadIndex);
        gmu->Log(gmu->LogContext, "hfi cmd write index", hfi->Headers[0].WriteIndex);
        gmu->Log(gmu->LogContext, "hfi cmd dropped", hfi->Headers[0].Dropped);
        gmu->Log(gmu->LogContext, "hfi rsp status", hfi->Headers[1].Status);
        gmu->Log(gmu->LogContext, "hfi rsp read index", hfi->Headers[1].ReadIndex);
        gmu->Log(gmu->LogContext, "hfi rsp write index", hfi->Headers[1].WriteIndex);
        gmu->Log(gmu->LogContext, "hfi ctrl status now",
                 GmuRead(gmu, GMU_HFI_CTRL_STATUS));
        gmu->Log(gmu->LogContext, "hfi gmu version info",
                 GmuRead(gmu, GMU_HFI_VERSION_INFO));
        return FALSE;
    }
    GmuWrite(gmu, GMU_GMU2HOST_INTR_CLR, GMU_INTR_INFO_MSGQ);

    // Several messages may be waiting: ours is the one carrying our sequence number.
    for (i = 0; i < 8; i++) {
        size = HfiRead(hfi, response, HFI_RESPONSE_DWORDS);
        if (size == 0) {
            gmu->Log(gmu->LogContext, "hfi response queue empty", 0);
            return FALSE;
        }
        if (HFI_HEADER_ID(response[0]) == HFI_F2H_MSG_ERROR) {
            gmu->Log(gmu->LogContext, "hfi gmu reported error", response[1]);
            continue;
        }
        if (size < 3 || HFI_HEADER_SEQNUM(response[1]) != seqnum) {
            gmu->Log(gmu->LogContext, "hfi unexpected message", response[0]);
            continue;
        }
        if (response[2] != 0) {
            gmu->Log(gmu->LogContext, "hfi message returned error", response[2]);
            return FALSE;
        }
        if (payload != NULL) {
            ULONG copy = size - 3u;

            if (copy > payloadDwords) {
                copy = payloadDwords;
            }
            RtlCopyMemory(payload, &response[3], copy * sizeof(ULONG));
        }
        gmu->Log(gmu->LogContext, "hfi acked id", id);
        return TRUE;
    }
    gmu->Log(gmu->LogContext, "hfi no matching answer", seqnum);
    return FALSE;
}

// The operating points the GMU may pick from, and the RPMh voltage level each needs.
// From Linux sm8250.dtsi gpu_opp_table and gmu_opp_table, with the levels from
// include/dt-bindings/power/qcom-rpmpd.h.  Ascending, as Linux builds the table.
//
// f670 (2026-12-21): the table now follows this tablet's own device tree
// (Mu-Silicium/Resources/DTBs/elish.dtb, node gpu@3d00000/opp-table), which lists seven
// GPU OPPs.  The last two sit above the 525 MHz we used to hard-vote:
//
//   opp-hz 525000000  opp-level 224  opp-supported-hw 0xf   <- every speed bin
//   opp-hz 587000000  opp-level 256  opp-supported-hw 0xb   <- three of the four bins
//   opp-hz 670000000  opp-level 320  opp-supported-hw 0xa   <- two of the four bins
//
// 587/670 are the SD870 (SM8250-AC) high bins, so they are offered to the GMU now, but the
// level actually used is picked at runtime (registry GpuPerfKhz) and falls back to the
// next lower one if the GMU refuses the vote.  The ARC voltage levels 256 and 320 are in
// g_gfxLevels below, and the cmd-db dump of this tablet offers both.
typedef struct _GMU_OPP {
    ULONG FreqKhz;
    ULONG Level;
} GMU_OPP;

// v0.32: index 0 is the "off" level (0 Hz, vote 0), as Linux a6xx_gmu_build_freq_table
// puts it first in both tables ("The OPP table doesn't contain the off frequency level").
// v0.30/v0.31 sent the tables without it: perf and bw were ACKed, then CORE_FW_START hit
// a firmware assert (log record 0x000c02fa, FW_INIT_RESULT 0x100 -> 0x900) 0.35 ms in.
static const GMU_OPP g_gpuOpps[] = {
    { 0, 0 },               // off
    { 305000, 64 },         // LOW_SVS
    { 400000, 128 },        // SVS
    { 441600, 144 },        // SVS_L0
    { 490000, 192 },        // SVS_L1
    { 525000, 224 },        // SVS_L2
    { 587000, 256 },        // SVS_L3
    { 670000, 320 },        // SVX
};
#define ELISH_GPU_PERF_INDEX 5u   // 525 MHz: the highest level every speed bin supports
C_ASSERT(ELISH_GPU_PERF_INDEX < RTL_NUMBER_OF(g_gpuOpps));

// f670: the level that was actually voted, and the frequency it stands for.  The KMD
// reads the frequency back out of the measured core clock (perf: gpu clock khz).
static ULONG g_gpuPerfIndex = ELISH_GPU_PERF_INDEX;
static ULONG g_gpuPerfRequestKhz = 525000u;

// f670: the frequency the caller asked for (registry GpuPerfKhz).  0 means "the level
// that is known good on every speed bin" (525 MHz).
VOID GmuHfiSetPerfRequestKhz(ULONG khz)
{
    g_gpuPerfRequestKhz = khz;
}

// f670: the level that was accepted, and the frequency it stands for.
ULONG GmuHfiGetPerfKhz(VOID)
{
    return g_gpuOpps[g_gpuPerfIndex].FreqKhz;
}

ULONG GmuHfiGetPerfIndex(VOID)
{
    return g_gpuPerfIndex;
}
static const GMU_OPP g_gmuOpps[] = {
    { 0, 0 },               // off
    { 200000, 48 },         // MIN_SVS
};

// The voltage levels each rail offers, from this tablet's own cmd-db dump
// (outputs/acpi-reference/elish-cmddb.bin, parsed offline).
static const USHORT g_gfxLevels[] = { 0, 48, 64, 128, 144, 192, 224, 256, 320, 384, 416 };
static const USHORT g_cxLevels[]  = { 0, 16, 64, 128, 192, 256, 320, 384, 416 };
static const USHORT g_mxLevels[]  = { 0, 16, 128, 192, 224, 256, 320, 384, 416 };

// Linux a6xx_gmu_rpmh_arc_votes_init: the primary index is the first level that is at
// least the one asked for; the secondary is the same in the MX list, falling back to the
// highest non-zero below it.  The vote carries the primary level and both indexes.
static ULONG GmuArcVote(const USHORT *primary, ULONG primaryCount, ULONG level)
{
    ULONG pindex = 0, sindex = 0, j;

    for (j = 0; j < primaryCount; j++) {
        if (primary[j] >= level) {
            pindex = j;
            break;
        }
    }
    for (j = 0; j < RTL_NUMBER_OF(g_mxLevels); j++) {
        if (g_mxLevels[j] >= level) {
            sindex = j;
            break;
        }
        if (g_mxLevels[j] != 0) {
            sindex = j;
        }
    }
    return ((ULONG)primary[pindex] << 16) | (sindex << 8) | pindex;
}

// HFI_H2F_MSG_PERF_TABLE, the layout of struct a6xx_hfi_msg_perf_table.
#pragma pack(push, 4)
typedef struct _HFI_PERF_GX_LEVEL {
    ULONG Vote;
    ULONG Acd;
    ULONG Freq;
} HFI_PERF_GX_LEVEL;

typedef struct _HFI_PERF_LEVEL {
    ULONG Vote;
    ULONG Freq;
} HFI_PERF_LEVEL;

typedef struct _HFI_MSG_PERF_TABLE {
    ULONG Header;
    ULONG NumGpuLevels;
    ULONG NumGmuLevels;
    HFI_PERF_GX_LEVEL GxVotes[16];
    HFI_PERF_LEVEL CxVotes[4];
} HFI_MSG_PERF_TABLE;

typedef struct _HFI_MSG_BW_TABLE {
    ULONG Header;
    ULONG BwLevelNum;
    ULONG CnocCmdsNum;
    ULONG DdrCmdsNum;
    ULONG CnocWaitBitmask;
    ULONG DdrWaitBitmask;
    ULONG CnocCmdsAddrs[6];
    ULONG CnocCmdsData[2][6];
    ULONG DdrCmdsAddrs[8];
    ULONG DdrCmdsData[16][8];
} HFI_MSG_BW_TABLE;

typedef struct _HFI_MSG_CORE_FW_START {
    ULONG Header;
    ULONG Handle;
} HFI_MSG_CORE_FW_START;
#pragma pack(pop)

static BOOLEAN HfiSendPerfTable(HFI_STATE *hfi)
{
    HFI_MSG_PERF_TABLE msg;
    ULONG i;

    RtlZeroMemory(&msg, sizeof(msg));
    msg.NumGpuLevels = RTL_NUMBER_OF(g_gpuOpps);
    msg.NumGmuLevels = RTL_NUMBER_OF(g_gmuOpps);
    for (i = 0; i < RTL_NUMBER_OF(g_gpuOpps); i++) {
        msg.GxVotes[i].Vote = GmuArcVote(g_gfxLevels, RTL_NUMBER_OF(g_gfxLevels),
                                         g_gpuOpps[i].Level);
        msg.GxVotes[i].Acd = 0xFFFFFFFFu;       // no ACD, as Linux sends
        msg.GxVotes[i].Freq = g_gpuOpps[i].FreqKhz;
    }
    for (i = 0; i < RTL_NUMBER_OF(g_gmuOpps); i++) {
        msg.CxVotes[i].Vote = GmuArcVote(g_cxLevels, RTL_NUMBER_OF(g_cxLevels),
                                         g_gmuOpps[i].Level);
        msg.CxVotes[i].Freq = g_gmuOpps[i].FreqKhz;
    }
    hfi->Gmu->Log(hfi->Gmu->LogContext, "hfi gpu levels", msg.NumGpuLevels);
    hfi->Gmu->Log(hfi->Gmu->LogContext, "hfi gmu levels", msg.NumGmuLevels);
    hfi->Gmu->Log(hfi->Gmu->LogContext, "hfi gx vote 0", msg.GxVotes[0].Vote);
    hfi->Gmu->Log(hfi->Gmu->LogContext, "hfi gx vote 1", msg.GxVotes[1].Vote);
    hfi->Gmu->Log(hfi->Gmu->LogContext, "hfi cx vote 0", msg.CxVotes[0].Vote);
    hfi->Gmu->Log(hfi->Gmu->LogContext, "hfi cx vote 1", msg.CxVotes[1].Vote);
    return HfiSend(hfi, HFI_H2F_MSG_PERF_TABLE, (ULONG *)&msg,
                   sizeof(msg) / sizeof(ULONG), NULL, 0);
}

// Linux a650_build_bw_table: one "off" entry, no bus scaling yet.
static BOOLEAN HfiSendBwTable(HFI_STATE *hfi)
{
    HFI_MSG_BW_TABLE msg;

    RtlZeroMemory(&msg, sizeof(msg));
    msg.BwLevelNum = 1;
    msg.DdrCmdsNum = 3;
    msg.DdrWaitBitmask = 0x01;
    msg.DdrCmdsAddrs[0] = 0x50000;
    msg.DdrCmdsAddrs[1] = 0x50004;
    msg.DdrCmdsAddrs[2] = 0x5007C;
    msg.DdrCmdsData[0][0] = 0x40000000;
    msg.DdrCmdsData[0][1] = 0x40000000;
    msg.DdrCmdsData[0][2] = 0x40000000;
    msg.CnocCmdsNum = 1;
    msg.CnocWaitBitmask = 0x01;
    msg.CnocCmdsAddrs[0] = 0x500A4;
    msg.CnocCmdsData[0][0] = 0x40000000;
    msg.CnocCmdsData[1][0] = 0x60000001;
    if (g_HfiDdrLevel == 1u) {
        // Level 1: same BCM votes the G4 PEP thread sent on the apps RSC (MC0 / SH0 / ACV),
        // BCM_TCS_CMD(commit, valid, x, y) = (1<<30) | (1<<29) | x<<14 | y.
        msg.BwLevelNum = 2;
        msg.DdrCmdsData[1][0] = (1u << 30) | (1u << 29) | 10690u;
        msg.DdrCmdsData[1][1] = (1u << 30) | (1u << 29) | 7216u;
        msg.DdrCmdsData[1][2] = (1u << 30) | (1u << 29) | (8u << 14) | 8u;
    }
    hfi->Gmu->Log(hfi->Gmu->LogContext, "hfi bw levels (Q1b GmuDdrVote)", msg.BwLevelNum);
    return HfiSend(hfi, HFI_H2F_MSG_BW_TABLE, (ULONG *)&msg,
                   sizeof(msg) / sizeof(ULONG), NULL, 0);
}

// v0.25 runs HFI in three steps with a pause (the caller's monitor) between them, to find
// which one starts the countdown to the reset that v0.19-v0.23 hit and v0.24 (no HFI) did
// not.  The state lives here between the calls.
static HFI_STATE g_hfi;

// v0.29: lay out the table and queues BEFORE the GMU boots.  v0.28 proved the GMU reads
// the queue table once, at boot (that is why HFI_CTRL_STATUS was already 1): with the
// layout done afterwards it had cached whatever stale bytes the fresh pages held, and on
// the doorbell it went for the command queue at 0x203a2020 (ASCII "  : ") -- a fault on an
// unmapped address, which with faults terminating reset the SoC.  Linux does the same:
// a6xx_hfi_init lays the queues out at probe, long before a6xx_gmu_fw_start.
VOID GmuHfiPrepare(GMU_CONTEXT *gmu)
{
    RtlZeroMemory(&g_hfi, sizeof(g_hfi));
    g_hfi.Gmu = gmu;
    HfiLayout(&g_hfi);
    gmu->Log(gmu->LogContext, "hfi queues laid out (before boot) at", gmu->HfiGmuAddress);
    gmu->Log(gmu->LogContext, "hfi qhdr0 iova", g_hfi.Headers[0].Iova);
    gmu->Log(gmu->LogContext, "hfi qhdr1 iova", g_hfi.Headers[1].Iova);
}

// Step 1: clear and unmask the GMU-to-host interrupts (the layout is GmuHfiPrepare's job).
VOID GmuHfiStep1Unmask(GMU_CONTEXT *gmu)
{
    GmuWrite(gmu, GMU_GMU2HOST_INTR_CLR, 0xFFFFFFFFu);
    GmuWrite(gmu, GMU_GMU2HOST_INTR_MASK, 0);
    gmu->Log(gmu->LogContext, "hfi step 1 unmasked, mask now", GmuRead(gmu, GMU_GMU2HOST_INTR_MASK));
}

// Step 2: HFI_CTRL_INIT and wait for the GMU to say the channel is up.
BOOLEAN GmuHfiStep2CtrlInit(GMU_CONTEXT *gmu)
{
    ULONG value = 0, wait;

    GmuWrite(gmu, GMU_HFI_CTRL_INIT, 1);
    for (wait = 0; wait < 100; wait++) {
        value = GmuRead(gmu, GMU_HFI_CTRL_STATUS);
        if ((value & 1u) != 0) {
            break;
        }
        KeStallExecutionProcessor(100);
    }
    gmu->Log(gmu->LogContext, "hfi step 2 ctrl status", value);
    return (value & 1u) != 0;
}

// Step 3: one message, the perf table, and the 200 ms watch on the read index.
BOOLEAN GmuHfiStep3Send(GMU_CONTEXT *gmu)
{
    gmu->Log(gmu->LogContext, "hfi step 3 send", 0);
    return HfiSendPerfTable(&g_hfi);
}

// v0.30: the rest of Linux's non-legacy start, one message per call so the caller can
// watch between them.  4 = bw table, 5 = core fw start, 6 = start.
BOOLEAN GmuHfiStepMessage(GMU_CONTEXT *gmu, ULONG step)
{
    HFI_MSG_CORE_FW_START coreStart;
    ULONG message[2];
    ULONG vote[4];

    gmu->Log(gmu->LogContext, "hfi step", step);
    switch (step) {
    case 4:
        return HfiSendBwTable(&g_hfi);
    case 5:
        RtlZeroMemory(&coreStart, sizeof(coreStart));
        return HfiSend(&g_hfi, HFI_H2F_MSG_CORE_FW_START, (ULONG *)&coreStart,
                       sizeof(coreStart) / sizeof(ULONG), NULL, 0);
    case 6:
        message[1] = 0;
        if (!HfiSend(&g_hfi, HFI_H2F_MSG_START, message, 1, NULL, 0)) {
            return FALSE;
        }
        gmu->Log(gmu->LogContext, "hfi sequence complete, version info",
                 GmuRead(gmu, GMU_HFI_VERSION_INFO));
        return TRUE;
    case 7:
        // Linux a6xx_hfi_set_freq (HFI_H2F_MSG_GX_BW_PERF_VOTE = 30): ack_type 1, the
        // perf table index, bw 0.  Index 1 = 305 MHz, the lowest real level.
        // f525 (2026-12-08): index 5 = 525 MHz SVS_L2, the highest level every speed bin
        // supports (g_gpuOpps).  The desktop ran at 305 MHz since v0.33.
        // f670 (2026-12-21): the level comes from the registry (GpuPerfKhz) and the vote
        // is retried one level down when the GMU refuses it, so a tablet whose speed bin
        // does not offer 587/670 MHz still comes up.  The accepted level is remembered for
        // GmuHfiGetCurrentFreqKhz().
        {
            ULONG want = g_gpuPerfRequestKhz;
            ULONG idx = 0, i;
            BOOLEAN ok = FALSE;

            for (i = 1; i < RTL_NUMBER_OF(g_gpuOpps); i++) {
                if (g_gpuOpps[i].FreqKhz == want) {
                    idx = i;
                    break;
                }
            }
            if (idx == 0u) {
                gmu->Log(gmu->LogContext, "hfi gpu perf khz not in the opp table", want);
                idx = ELISH_GPU_PERF_INDEX;
            }
            for (; idx >= ELISH_GPU_PERF_INDEX; idx--) {
                vote[1] = 1;
                vote[2] = idx;
                vote[3] = (g_HfiDdrLevel == 1u) ? 1u : 0u;     // Q1b: bw table index
                gmu->Log(gmu->LogContext, "hfi gpu perf index", idx);
                gmu->Log(gmu->LogContext, "  khz", g_gpuOpps[idx].FreqKhz);
                gmu->Log(gmu->LogContext, "hfi bw index", vote[3]);
                if (HfiSend(&g_hfi, 30, vote, 4, NULL, 0)) {
                    g_gpuPerfIndex = idx;
                    ok = TRUE;
                    break;
                }
                gmu->Log(gmu->LogContext, "hfi gpu perf vote refused, trying a lower level", idx);
            }
            if (!ok) {
                gmu->Log(gmu->LogContext, "hfi gpu perf vote failed at every level", 0);
                return FALSE;
            }
            return TRUE;
        }
    default:
        return FALSE;
    }
}

// v0.33: Linux a6xx_gmu_set_oob(GMU_OOB_GPU_SET), new style: request bit 30, ack bit 31.
// The GMU powers the GX rail and keeps it on until the request is cleared.
BOOLEAN GmuHfiOobGpuSet(GMU_CONTEXT *gmu)
{
    ULONG value = 0, wait;

    GmuWrite(gmu, GMU_HOST2GMU_INTR_SET, 1u << 30);
    for (wait = 0; wait < 1000; wait++) {           // Linux: 10 ms; here up to 100 ms
        value = GmuRead(gmu, GMU_GMU2HOST_INTR_INFO);
        if ((value & (1u << 31)) != 0) {
            break;
        }
        KeStallExecutionProcessor(100);
    }
    gmu->Log(gmu->LogContext, "oob gpu set waits", wait);
    gmu->Log(gmu->LogContext, "oob gpu set intr info", value);
    if ((value & (1u << 31)) == 0) {
        return FALSE;
    }
    GmuWrite(gmu, GMU_GMU2HOST_INTR_CLR, 1u << 31);
    return TRUE;
}

BOOLEAN GmuHfiStart(GMU_CONTEXT *gmu, ULONG *version)
{
    HFI_STATE hfi;
    HFI_MSG_CORE_FW_START coreStart;
    ULONG message[2];
    ULONG value, wait;

    if (gmu == NULL || gmu->HfiVirtual == NULL) {
        return FALSE;
    }
    RtlZeroMemory(&hfi, sizeof(hfi));
    hfi.Gmu = gmu;
    HfiLayout(&hfi);
    gmu->Log(gmu->LogContext, "hfi queues laid out at", gmu->HfiGmuAddress);

    // Nothing is masked: we poll the status register, and a masked bit might not show
    // there.  CM3_FAULT in particular has to be visible, it is how the GMU says its
    // firmware died.
    GmuWrite(gmu, GMU_GMU2HOST_INTR_CLR, 0xFFFFFFFFu);
    GmuWrite(gmu, GMU_GMU2HOST_INTR_MASK, 0);

    GmuWrite(gmu, GMU_HFI_CTRL_INIT, 1);
    for (wait = 0; wait < 100; wait++) {
        value = GmuRead(gmu, GMU_HFI_CTRL_STATUS);
        if ((value & 1u) != 0) {
            break;
        }
        KeStallExecutionProcessor(100);
    }
    gmu->Log(gmu->LogContext, "hfi ctrl status", value);
    if ((value & 1u) == 0) {
        return FALSE;
    }

    // What the GMU is being shown, and what it says before we poke it.  If the table is
    // wrong the GMU has no way to find the rings, and nothing else we log would say so.
    gmu->Log(gmu->LogContext, "hfi table size", ((HFI_TABLE_HEADER *)gmu->HfiVirtual)->Size);
    gmu->Log(gmu->LogContext, "hfi qhdr0 iova", hfi.Headers[0].Iova);
    gmu->Log(gmu->LogContext, "hfi qhdr0 type", hfi.Headers[0].Type);
    gmu->Log(gmu->LogContext, "hfi qhdr1 iova", hfi.Headers[1].Iova);
    gmu->Log(gmu->LogContext, "hfi intr info before send",
             GmuRead(gmu, GMU_GMU2HOST_INTR_INFO));

    // Linux's order for the a650 family (a6xx_hfi_start, non-legacy): the two tables
    // first, then the two starts.  v0.14 sent FW_VERSION instead, which belongs to the
    // legacy path; the GMU never answered and the tablet froze.
    if (!HfiSendPerfTable(&hfi)) {
        return FALSE;
    }
    if (!HfiSendBwTable(&hfi)) {
        return FALSE;
    }
    RtlZeroMemory(&coreStart, sizeof(coreStart));
    if (!HfiSend(&hfi, HFI_H2F_MSG_CORE_FW_START, (ULONG *)&coreStart,
                 sizeof(coreStart) / sizeof(ULONG), NULL, 0)) {
        return FALSE;
    }
    message[1] = 0;
    if (!HfiSend(&hfi, HFI_H2F_MSG_START, message, 1, NULL, 0)) {
        return FALSE;
    }
    if (version != NULL) {
        *version = GmuRead(gmu, GMU_HFI_VERSION_INFO);
    }
    gmu->Log(gmu->LogContext, "hfi sequence complete", 0);
    return TRUE;
}
