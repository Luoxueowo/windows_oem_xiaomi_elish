/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * venus_dec.c - SM8250 Venus (IRIS2 / HFI v6xx) hardware video decoder session engine.
 * Ported from the dby-gpu-v2 reference implementation (others/dby-gpu-v2/venus).
 */
/*
 * venus_dec.c - SM8250 Venus (IRIS2 / HFI v6xx) hardware video decoder session engine
 */

#include "venus_priv.h"

#define VENUS_MAX_SESSIONS      4u
#define VENUS_MAX_IN_BUFS       4u
#define VENUS_MAX_OUT_BUFS      32u
#define VENUS_MAX_INT_BUFS      16u
#define VENUS_READY_Q_SIZE      32u

#undef ALIGN_UP
#define ALIGN_UP(v, a)          (((v) + ((a) - 1u)) & ~((a) - 1u))

/* HFI v6xx command packets */
typedef struct _HFI_SESSION_INIT_PKT {
    HFI_SESSION_HDR_PKT shdr;
    ULONG               session_domain;
    ULONG               session_codec;
} HFI_SESSION_INIT_PKT;

typedef struct _HFI_SESSION_PKT {
    HFI_SESSION_HDR_PKT shdr;
} HFI_SESSION_PKT;

typedef struct _HFI_SESSION_FLUSH_PKT {
    HFI_SESSION_HDR_PKT shdr;
    ULONG               flush_type;
} HFI_SESSION_FLUSH_PKT;

typedef struct _HFI_SESSION_GET_PROPERTY_PKT {
    HFI_SESSION_HDR_PKT shdr;
    ULONG               num_properties;
    ULONG               data[1];
} HFI_SESSION_GET_PROPERTY_PKT;

typedef struct _HFI_SESSION_SET_PROPERTY_PKT {
    HFI_SESSION_HDR_PKT shdr;
    ULONG               num_properties;
    ULONG               data[8];
} HFI_SESSION_SET_PROPERTY_PKT;

typedef struct _HFI_SESSION_SET_BUFFERS_PKT {
    HFI_SESSION_HDR_PKT shdr;
    ULONG               buffer_type;
    ULONG               buffer_size;
    ULONG               extradata_size;
    ULONG               min_buffer_size;
    ULONG               num_buffers;
    ULONG               buffer_info[32];
} HFI_SESSION_SET_BUFFERS_PKT;

typedef struct _HFI_SESSION_ETB_COMP_PKT {
    HFI_SESSION_HDR_PKT shdr;
    ULONG               time_stamp_hi;
    ULONG               time_stamp_lo;
    ULONG               flags;
    ULONG               mark_target;
    ULONG               mark_data;
    ULONG               offset;
    ULONG               alloc_len;
    ULONG               filled_len;
    ULONG               input_tag;
    ULONG               packet_buffer;
    ULONG               extradata_buffer;
    ULONG               data;
} HFI_SESSION_ETB_COMP_PKT;

typedef struct _HFI_SESSION_FTB_PKT {
    HFI_SESSION_HDR_PKT shdr;
    ULONG               stream_id;
    ULONG               offset;
    ULONG               alloc_len;
    ULONG               filled_len;
    ULONG               output_tag;
    ULONG               packet_buffer;
    ULONG               extra_data_buffer;
    ULONG               data;
} HFI_SESSION_FTB_PKT;

/* HFI v6xx message payloads */
typedef struct _HFI_BUFFER_REQUIREMENTS {
    ULONG type;
    ULONG size;
    ULONG region_size;
    ULONG hold_count;
    ULONG count_min;
    ULONG count_actual;
    ULONG contiguous;
    ULONG alignment;
} HFI_BUFFER_REQUIREMENTS;

typedef struct _HFI_MSG_SESSION_EBD_PKT {
    HFI_SESSION_HDR_PKT shdr;
    ULONG               error_type;
    ULONG               offset;
    ULONG               filled_len;
    ULONG               input_tag;
    ULONG               packet_buffer;
    ULONG               extradata_buffer;
    ULONG               data;
} HFI_MSG_SESSION_EBD_PKT;

typedef struct _HFI_MSG_SESSION_FBD_UNCOMP_PKT {
    HFI_SESSION_HDR_PKT shdr;
    ULONG               stream_id;
    ULONG               view_id;
    ULONG               error_type;
    ULONG               time_stamp_hi;
    ULONG               time_stamp_lo;
    ULONG               flags;
    ULONG               mark_target;
    ULONG               mark_data;
    ULONG               stats;
    ULONG               alloc_len;
    ULONG               filled_len;
    ULONG               offset;
    ULONG               frame_width;
    ULONG               frame_height;
    ULONG               start_x_coord;
    ULONG               start_y_coord;
    ULONG               input_tag;
    ULONG               input_tag2;
    ULONG               output_tag;
    ULONG               picture_type;
    ULONG               packet_buffer;
    ULONG               extradata_buffer;
    ULONG               data;
} HFI_MSG_SESSION_FBD_UNCOMP_PKT;

typedef struct _HFI_MSG_EVENT_NOTIFY_PKT {
    HFI_SESSION_HDR_PKT shdr;
    ULONG               event_id;
    ULONG               event_data1;
    ULONG               event_data2;
    ULONG               ext_event_data[1];
} HFI_MSG_EVENT_NOTIFY_PKT;

C_ASSERT(sizeof(HFI_SESSION_INIT_PKT) == 20);
C_ASSERT(sizeof(HFI_SESSION_ETB_COMP_PKT) == 60);
C_ASSERT(sizeof(HFI_SESSION_FTB_PKT) == 44);
C_ASSERT(sizeof(HFI_BUFFER_REQUIREMENTS) == 32);
C_ASSERT(sizeof(HFI_MSG_SESSION_FBD_UNCOMP_PKT) == 104);

typedef struct _VENUS_DMA_BUF {
    PVOID   va;
    ULONG64 pa;
    PMDL    mdl;
    ULONG   size;
    ULONG   bufType;
    BOOLEAN cached;
    BOOLEAN queued;
    BOOLEAN registered;
    BOOLEAN fromReserved;   /* f680: carved out of the UEFI "Venus Reserved" block */
} VENUS_DMA_BUF;

typedef struct _VENUS_FBD_ENTRY {
    ULONG   bufIdx;
    ULONG   filledLen;
    ULONG   offset;
    ULONG   flags;
    ULONG   picType;
    ULONG64 pts;
    ULONG   width;
    ULONG   height;
} VENUS_FBD_ENTRY;

typedef struct _VENUS_BUFREQ_CACHE {
    ULONG size;
    ULONG countMin;
    ULONG countActual;
} VENUS_BUFREQ_CACHE;

typedef struct _VENUS_SESSION {
    BOOLEAN         active;
    ULONG           sessionId;
    ULONG           codec;
    ULONG           hfiCodec;
    ULONG           width;
    ULONG           height;
    ULONG           yStride;
    ULONG           yScanlines;
    ULONG           outBufSize;
    ULONG           openFlags;

    VENUS_DMA_BUF   inBufs[VENUS_MAX_IN_BUFS];
    ULONG           inBufCount;
    VENUS_DMA_BUF   dpbBufs[VENUS_MAX_OUT_BUFS];
    ULONG           dpbBufCount;
    VENUS_DMA_BUF   outBufs[VENUS_MAX_OUT_BUFS];
    ULONG           outBufCount;
    VENUS_DMA_BUF   intBufs[VENUS_MAX_INT_BUFS];
    ULONG           intBufCount;

    VENUS_BUFREQ_CACHE req[10]; /* indexed by HFI_BUFFER_* (1..8) */

    VENUS_FBD_ENTRY readyQ[VENUS_READY_Q_SIZE];
    ULONG           readyHead;
    ULONG           readyTail;
    ULONG           readyCount;

    BOOLEAN         started;
    BOOLEAN         seqChanged;
    BOOLEAN         seqInsufficient;
    BOOLEAN         eosSeen;
    BOOLEAN         sessionError;
    ULONG           lastSessionErr;
    ULONG           ebdCount;
    ULONG           fbdCount;
} VENUS_SESSION;

static KMUTEX        g_decLock;
static BOOLEAN       g_decLockInit = FALSE;
static VENUS_SESSION g_sessions[VENUS_MAX_SESSIONS];
static ULONG         g_nextSeq = 1u;

static VOID VenusCalcNv12Layout(ULONG w, ULONG h, ULONG *yStride, ULONG *yScanlines, ULONG *totalSize)
{
    /* SM8250 Venus v6 linear NV12 (OUTPUT2) requires 512-byte Y/UV stride, 32-line Y scanlines */
    ULONG ys = ALIGN_UP(w, 512u);
    ULONG ysc = ALIGN_UP(h, 32u);
    ULONG uvsc = ALIGN_UP((h + 1u) / 2u, 16u);
    ULONG sz = ALIGN_UP(ys * ysc + ys * uvsc, 4096u);
    *yStride = ys;
    *yScanlines = ysc;
    *totalSize = sz;
}

/*
 * f680 (2026-12-21): the UEFI carves a dedicated, physically contiguous 48 MiB block
 * out of the OS RAM for Venus:
 *
 *     "Venus Reserved"  0x95000000  0x03000000
 *
 * (Mu-Silicium/Platforms/Xiaomi/elishPkg/Library/MemoryMapLib/MemoryMapLib.c).
 *
 * Why this exists: the Venus SMMU runs in stage-2 BYPASS mode, so the addresses the
 * firmware sees are raw physical addresses - there is no IOVA translation and a buffer
 * cannot be assembled from non-contiguous pages.  The 4K firmware asks for a 48 MiB
 * scratch buffer; MmAllocateContiguousMemorySpecifyCache() cannot return one on a
 * 6 GB tablet because the 0x26000000..0xD8FFFFFF window is fragmented, so the session
 * aborts and the clip falls back to software decoding.
 *
 * The block is only usable if the UEFI really reserves it, so the allocator verifies
 * with MmGetPhysicalMemoryRanges() that the range is NOT part of the live OS RAM -
 * on a tablet that still runs the old UEFI the range *is* OS RAM and we simply keep
 * using the normal allocator (never scribble over Windows' pages).
 *
 * Note the limit: 48 MiB is exactly the 4K scratch buffer.  scratch1 (96 MiB) and the
 * 4K DPB (~249 MiB) still do not fit - closing that gap needs SMMU stage-1 translation
 * (the same mechanism Android/Linux use), not more UEFI memory.
 */
#define VENUS_RESERVED_PA     0x95000000ull
#define VENUS_RESERVED_SIZE   0x03000000ull          /* 48 MiB */
#define VENUS_RESERVED_PAGES  (VENUS_RESERVED_SIZE / 0x1000ull)
#define VENUS_RESERVED_WORDS  ((VENUS_RESERVED_PAGES + 63ull) / 64ull)
#define VENUS_RESV_MIN_ALLOC  (4ull * 1024ull * 1024ull)   /* only serve >= 4 MiB */

static volatile LONG64 g_venus_resv_bits[VENUS_RESERVED_WORDS];
static KSPIN_LOCK      g_venus_resvLock;
static BOOLEAN         g_venus_resvLockInit = FALSE;
static BOOLEAN         g_venus_resvUsable = FALSE;
static BOOLEAN         g_venus_resvProbed = FALSE;

/* TRUE when [pa, pa+len) is completely outside the live OS physical memory ranges. */
static BOOLEAN VenusPaOutsideOsRam(ULONG64 pa, ULONG64 len)
{
    PPHYSICAL_MEMORY_RANGE ranges = MmGetPhysicalMemoryRanges();
    BOOLEAN clean = TRUE;
    ULONG i;

    if (ranges == NULL) {
        return FALSE;
    }
    for (i = 0; ranges[i].BaseAddress.QuadPart != 0 || ranges[i].NumberOfBytes.QuadPart != 0; i++) {
        ULONG64 base = (ULONG64)ranges[i].BaseAddress.QuadPart;
        ULONG64 end  = base + (ULONG64)ranges[i].NumberOfBytes.QuadPart;
        if (base < pa + len && end > pa) {
            clean = FALSE;
            break;
        }
    }
    ExFreePool(ranges);
    return clean;
}

/* Probe (once) whether the UEFI really carved the block out of OS RAM. */
static BOOLEAN VenusReservedUsable(VOID)
{
    KIRQL irql;

    if (!g_venus_resvLockInit) {
        return FALSE;
    }
    KeAcquireSpinLock(&g_venus_resvLock, &irql);
    if (!g_venus_resvProbed) {
        g_venus_resvProbed = TRUE;
        g_venus_resvUsable = VenusPaOutsideOsRam(VENUS_RESERVED_PA, VENUS_RESERVED_SIZE);
        VLog("[mem] Venus Reserved 0x%llX+%llu usable=%u\r\n",
             VENUS_RESERVED_PA, VENUS_RESERVED_SIZE, g_venus_resvUsable ? 1u : 0u);
        if (!g_venus_resvUsable) {
            VLog("[mem]   still inside OS RAM - the UEFI must reserve it (MemoryMapLib.c)\r\n");
        }
    }
    KeReleaseSpinLock(&g_venus_resvLock, irql);
    return g_venus_resvUsable;
}

/* Carve `size` bytes out of the reserved block.  Returns the virtual address. */
static PVOID VenusReservedAlloc(ULONG64 size, ULONG64 *paOut)
{
    KIRQL irql;
    ULONG64 pages = (size + 0xFFFull) >> 12;
    ULONG64 first = 0;
    BOOLEAN found = FALSE;
    ULONG64 i, w;

    if (pages == 0 || pages > VENUS_RESERVED_PAGES) {
        return NULL;
    }
    if (!VenusReservedUsable()) {
        return NULL;
    }

    KeAcquireSpinLock(&g_venus_resvLock, &irql);
    for (w = 0; w < VENUS_RESERVED_WORDS && !found; w++) {
        ULONG64 word = g_venus_resv_bits[w];
        ULONG64 base = w * 64ull;
        ULONG64 bit;
        for (bit = 0; bit < 64ull; bit++) {
            if (base + bit >= VENUS_RESERVED_PAGES) {
                break;
            }
            if (word & (1ull << bit)) {
                continue;
            }
            /* candidate run starting at base+bit */
            {
                ULONG64 run = 0;
                ULONG64 j;
                for (j = bit; j < 64ull && base + j < VENUS_RESERVED_PAGES; j++) {
                    if (g_venus_resv_bits[w] & (1ull << j)) {
                        break;
                    }
                    run++;
                }
                if (run >= pages) {
                    first = base + bit;
                    found = TRUE;
                    break;
                }
                /* skip the whole free run */
                bit += (run > 0) ? (run - 1) : 0;
            }
        }
    }
    if (found) {
        for (i = 0; i < pages; i++) {
            ULONG64 idx = first + i;
            g_venus_resv_bits[idx >> 6] |= (1ull << (idx & 63ull));
        }
    }
    KeReleaseSpinLock(&g_venus_resvLock, irql);

    if (!found) {
        return NULL;
    }
    *paOut = VENUS_RESERVED_PA + (first << 12);
    {
        PHYSICAL_ADDRESS pa;
        pa.QuadPart = (LONGLONG)*paOut;
        return MmMapIoSpaceEx(pa, (SIZE_T)(pages << 12), PAGE_READWRITE | PAGE_NOCACHE);
    }
}

static VOID VenusReservedFree(ULONG64 pa, ULONG64 size)
{
    KIRQL irql;
    ULONG64 first, pages, i;

    if (pa < VENUS_RESERVED_PA || pa >= VENUS_RESERVED_PA + VENUS_RESERVED_SIZE) {
        return;
    }
    first = (pa - VENUS_RESERVED_PA) >> 12;
    pages = (size + 0xFFFull) >> 12;
    KeAcquireSpinLock(&g_venus_resvLock, &irql);
    for (i = 0; i < pages; i++) {
        ULONG64 idx = first + i;
        if (idx >= VENUS_RESERVED_PAGES) {
            break;
        }
        g_venus_resv_bits[idx >> 6] &= ~(1ull << (idx & 63ull));
    }
    KeReleaseSpinLock(&g_venus_resvLock, irql);
}

/*
 * f678 (2026-12-21): the original window was low = 0x26000000 (above the CP non-secure
 * floor) .. high = 0xD8FFFFFF (below the SM8250 Venus dma_mask 0xD9000000).  On a 6 GB
 * tablet that window is heavily fragmented and a 32 MiB request fails there even though
 * the machine has plenty of free memory.  We now try the tight window first (it is what
 * the Venus IOMMU is happiest with) and then fall back to the whole 32-bit range.
 */
static BOOLEAN VenusAllocDmaEx(ULONG size, ULONG bufType, BOOLEAN cached, VENUS_DMA_BUF *out)
{
    static const struct { ULONG64 low, high; } windows[] = {
        { 0x26000000ull, 0xD8FFFFFFull },   /* preferred: Venus dma_mask window */
        { 0x26000000ull, 0xFFFFFFFFull },   /* whole 32-bit range */
        { 0x00000000ull, 0xFFFFFFFFull },   /* anything */
    };
    PHYSICAL_ADDRESS low, high, boundary, pa;
    ULONG aligned = ALIGN_UP(size, 4096u);
    ULONG w;
    PVOID va = NULL;

    if (aligned == 0) {
        return FALSE;
    }
    boundary.QuadPart = 0;

    for (w = 0; w < RTL_NUMBER_OF(windows); w++) {
        low.QuadPart  = windows[w].low;
        high.QuadPart = windows[w].high;
        va = MmAllocateContiguousMemorySpecifyCache(aligned, low, high, boundary,
                                                   cached ? MmCached : MmWriteCombined);
        if (va != NULL) {
            break;
        }
        VLog("[dec] VenusAllocDma(%u, type=%u) window %u failed\r\n",
             aligned, bufType, w);
    }

    if (va == NULL) {
        /* f680: last resort - the UEFI-carved Venus Reserved block (48 MiB contiguous,
         * verified to be outside OS RAM).  Only for the big buffers; the small ones
         * would just fragment it. */
        if (aligned >= VENUS_RESV_MIN_ALLOC) {
            ULONG64 resvPa = 0;
            va = VenusReservedAlloc(aligned, &resvPa);
            if (va != NULL) {
                VLog("[dec] VenusAllocDma(%u, type=%u) -> Venus Reserved 0x%llX\r\n",
                     aligned, bufType, resvPa);
                RtlZeroMemory(va, aligned);
                out->va = va;
                out->pa = resvPa;
                out->mdl = NULL;
                out->size = aligned;
                out->bufType = bufType;
                out->cached = cached;
                out->queued = FALSE;
                out->registered = FALSE;
                out->fromReserved = TRUE;
                return TRUE;
            }
        }
        VLog("[dec] VenusAllocDma(%u, type=%u, cached=%u) FAILED\r\n", aligned, bufType, cached ? 1u : 0u);
        return FALSE;
    }
    RtlZeroMemory(va, aligned);
    if (cached) {
        KeInvalidateRangeAllCaches(va, aligned);
    }
    KeMemoryBarrier();
    pa = MmGetPhysicalAddress(va);
    out->va = va;
    out->pa = (ULONG64)pa.QuadPart;
    out->mdl = NULL;
    out->size = aligned;
    out->bufType = bufType;
    out->cached = cached;
    out->queued = FALSE;
    out->registered = FALSE;
    out->fromReserved = FALSE;
    return TRUE;
}

static BOOLEAN VenusAllocDma(ULONG size, ULONG bufType, VENUS_DMA_BUF *out)
{
    return VenusAllocDmaEx(size, bufType, FALSE, out);
}

static VOID VenusFreeDma(VENUS_DMA_BUF *b)
{
    if (b->mdl != NULL) {
        IoFreeMdl(b->mdl);
    }
    if (b->va != NULL) {
        if (b->fromReserved) {
            /* f680: came out of the UEFI-carved Venus Reserved block */
            MmUnmapIoSpace(b->va, b->size);
            VenusReservedFree(b->pa, b->size);
        } else {
            MmFreeContiguousMemorySpecifyCache(b->va, b->size,
                                              b->cached ? MmCached : MmWriteCombined);
        }
    }
    RtlZeroMemory(b, sizeof(*b));
}

static VOID VenusFreeSessionBuffers(VENUS_SESSION *s)
{
    ULONG i;
    for (i = 0; i < s->inBufCount; i++) {
        VenusFreeDma(&s->inBufs[i]);
    }
    s->inBufCount = 0;
    for (i = 0; i < s->dpbBufCount; i++) {
        VenusFreeDma(&s->dpbBufs[i]);
    }
    s->dpbBufCount = 0;
    for (i = 0; i < s->outBufCount; i++) {
        VenusFreeDma(&s->outBufs[i]);
    }
    s->outBufCount = 0;
    for (i = 0; i < s->intBufCount; i++) {
        VenusFreeDma(&s->intBufs[i]);
    }
    s->intBufCount = 0;
}

static VENUS_SESSION *VenusFindSession(ULONG sid)
{
    ULONG i;
    for (i = 0; i < VENUS_MAX_SESSIONS; i++) {
        if (g_sessions[i].active && g_sessions[i].sessionId == sid) {
            return &g_sessions[i];
        }
    }
    return NULL;
}

static BOOLEAN VenusSendSessionSimple(ULONG sid, ULONG pktType)
{
    HFI_SESSION_PKT pkt;
    pkt.shdr.hdr.size = sizeof(pkt);
    pkt.shdr.hdr.pkt_type = pktType;
    pkt.shdr.session_id = sid;
    return HfiWriteCmd(&pkt, sizeof(pkt));
}

static BOOLEAN VenusSetPropU32(ULONG sid, ULONG propId, ULONG v0)
{
    HFI_SESSION_SET_PROPERTY_PKT pkt;
    RtlZeroMemory(&pkt, sizeof(pkt));
    pkt.shdr.hdr.size = sizeof(HFI_SESSION_HDR_PKT) + 12u;
    pkt.shdr.hdr.pkt_type = HFI_CMD_SESSION_SET_PROPERTY;
    pkt.shdr.session_id = sid;
    pkt.num_properties = 1u;
    pkt.data[0] = propId;
    pkt.data[1] = v0;
    return HfiWriteCmd(&pkt, pkt.shdr.hdr.size);
}

static BOOLEAN VenusSetProp2U32(ULONG sid, ULONG propId, ULONG v0, ULONG v1)
{
    HFI_SESSION_SET_PROPERTY_PKT pkt;
    RtlZeroMemory(&pkt, sizeof(pkt));
    pkt.shdr.hdr.size = sizeof(HFI_SESSION_HDR_PKT) + 16u;
    pkt.shdr.hdr.pkt_type = HFI_CMD_SESSION_SET_PROPERTY;
    pkt.shdr.session_id = sid;
    pkt.num_properties = 1u;
    pkt.data[0] = propId;
    pkt.data[1] = v0;
    pkt.data[2] = v1;
    return HfiWriteCmd(&pkt, pkt.shdr.hdr.size);
}

static BOOLEAN VenusSetProp3U32(ULONG sid, ULONG propId, ULONG v0, ULONG v1, ULONG v2)
{
    HFI_SESSION_SET_PROPERTY_PKT pkt;
    RtlZeroMemory(&pkt, sizeof(pkt));
    pkt.shdr.hdr.size = sizeof(HFI_SESSION_HDR_PKT) + 20u;
    pkt.shdr.hdr.pkt_type = HFI_CMD_SESSION_SET_PROPERTY;
    pkt.shdr.session_id = sid;
    pkt.num_properties = 1u;
    pkt.data[0] = propId;
    pkt.data[1] = v0;
    pkt.data[2] = v1;
    pkt.data[3] = v2;
    return HfiWriteCmd(&pkt, pkt.shdr.hdr.size);
}

static BOOLEAN VenusQueueDpbFtb(VENUS_SESSION *s, ULONG idx)
{
    HFI_SESSION_FTB_PKT pkt;
    if (idx >= s->dpbBufCount || s->dpbBufs[idx].va == NULL || s->dpbBufs[idx].queued) {
        return FALSE;
    }
    RtlZeroMemory(&pkt, sizeof(pkt));
    pkt.shdr.hdr.size = sizeof(pkt);
    pkt.shdr.hdr.pkt_type = HFI_CMD_SESSION_FILL_BUFFER;
    pkt.shdr.session_id = s->sessionId;
    pkt.stream_id = 0u; /* HFI_BUFFER_OUTPUT (DPB NV12_UBWC on Venus v6) */
    pkt.offset = 0u;
    pkt.alloc_len = s->dpbBufs[idx].size;
    pkt.filled_len = 0u;
    pkt.output_tag = 0x1000u + idx;
    pkt.packet_buffer = (ULONG)s->dpbBufs[idx].pa;
    pkt.extra_data_buffer = 0u;
    if (!HfiWriteCmd(&pkt, sizeof(pkt))) {
        return FALSE;
    }
    s->dpbBufs[idx].queued = TRUE;
    return TRUE;
}

static VOID VenusQueueAllFreeDpbBufs(VENUS_SESSION *s)
{
    ULONG i;
    for (i = 0; i < s->dpbBufCount; i++) {
        if (!s->dpbBufs[i].queued && s->dpbBufs[i].va != NULL) {
            (VOID)VenusQueueDpbFtb(s, i);
        }
    }
}

static BOOLEAN VenusQueueFtb(VENUS_SESSION *s, ULONG idx)
{
    HFI_SESSION_FTB_PKT pkt;
    if (idx >= s->outBufCount || s->outBufs[idx].va == NULL || s->outBufs[idx].queued) {
        return FALSE;
    }
    RtlZeroMemory(&pkt, sizeof(pkt));
    pkt.shdr.hdr.size = sizeof(pkt);
    pkt.shdr.hdr.pkt_type = HFI_CMD_SESSION_FILL_BUFFER;
    pkt.shdr.session_id = s->sessionId;
    pkt.stream_id = 1u; /* HFI_BUFFER_OUTPUT2 (linear NV12 OPB on Venus v6) */
    pkt.offset = 0u;
    pkt.alloc_len = s->outBufs[idx].size;
    pkt.filled_len = 0u;
    pkt.output_tag = idx + 1u;
    pkt.packet_buffer = (ULONG)s->outBufs[idx].pa;
    pkt.extra_data_buffer = 0u;
    if (!HfiWriteCmd(&pkt, sizeof(pkt))) {
        return FALSE;
    }
    s->outBufs[idx].queued = TRUE;
    return TRUE;
}

static VOID VenusQueueAllFreeOutBufs(VENUS_SESSION *s)
{
    ULONG i;
    for (i = 0; i < s->outBufCount; i++) {
        if (!s->outBufs[i].queued && s->outBufs[i].va != NULL) {
            (VOID)VenusQueueFtb(s, i);
        }
    }
}

static VOID VenusParseBufReqs(VENUS_SESSION *s, const UCHAR *buf, ULONG rxBytes)
{
    ULONG off = 20u; /* hdr(8) + sid(4) + num_props(4) + prop_id(4) */
    ULONG count = 0;

    VLog("[dec] BUFFER_REQUIREMENTS payload=%u bytes\r\n", (rxBytes > 20u) ? (rxBytes - 20u) : 0u);
    while (off + sizeof(HFI_BUFFER_REQUIREMENTS) <= rxBytes) {
        const HFI_BUFFER_REQUIREMENTS *br = (const HFI_BUFFER_REQUIREMENTS *)(buf + off);
        if (br->type >= 1u && br->type < 10u) {
            s->req[br->type].size = br->size;
            s->req[br->type].countMin = br->count_min;
            s->req[br->type].countActual = br->count_actual;
            VLog("  bufreq type=%u size=%u min=%u actual=%u align=%u\r\n",
                 br->type, br->size, br->count_min, br->count_actual, br->alignment);
        }
        off += sizeof(HFI_BUFFER_REQUIREMENTS);
        count++;
        if (count >= 12u) {
            break;
        }
    }
}

static VOID VenusHandleEventNotify(VENUS_SESSION *s, const UCHAR *buf, ULONG rxBytes)
{
    const HFI_MSG_EVENT_NOTIFY_PKT *ev = (const HFI_MSG_EVENT_NOTIFY_PKT *)buf;
    if (rxBytes < 24u) {
        return;
    }
    VLog("[dec] EVENT_NOTIFY sid=0x%08X id=%u data1=0x%08X data2=0x%08X bytes=%u\r\n",
         ev->shdr.session_id, ev->event_id, ev->event_data1, ev->event_data2, rxBytes);

    if (ev->event_id == HFI_EVENT_SYS_ERROR || ev->event_id == HFI_EVENT_SESSION_ERROR) {
        if (ev->event_id == HFI_EVENT_SESSION_ERROR && ev->event_data1 == 0x00001008u) {
            VLog("[dec] non-fatal HFI_ERR_SESSION_UNSUPPORTED_SETTING (0x1008)\r\n");
            return;
        }
        s->sessionError = TRUE;
        s->lastSessionErr = ev->event_data1;
        g_info.last_error = ev->event_data1;
        HfiDumpSfr();
        return;
    }

    if (ev->event_data1 == HFI_EVENT_DATA_SEQUENCE_CHANGED_SUFFICIENT ||
        ev->event_data1 == HFI_EVENT_DATA_SEQUENCE_CHANGED_INSUFFICIENT) {
        ULONG numProps = ev->event_data2;
        const ULONG *p = &ev->ext_event_data[0];
        const ULONG *end = (const ULONG *)(buf + (rxBytes & ~3u));
        ULONG k;

        s->seqChanged = TRUE;
        if (ev->event_data1 == HFI_EVENT_DATA_SEQUENCE_CHANGED_INSUFFICIENT) {
            s->seqInsufficient = TRUE;
        }

        for (k = 0; k < numProps && p < end; k++) {
            ULONG propId = *p++;
            if (propId == HFI_PROPERTY_PARAM_FRAME_SIZE && (p + 3) <= end) {
                ULONG btype = p[0];
                ULONG w = p[1];
                ULONG h = p[2];
                p += 3;
                VLog("  seq_change FRAME_SIZE type=%u %ux%u\r\n", btype, w, h);
                if (w > 0 && h > 0) {
                    s->width = w;
                    s->height = h;
                    VenusCalcNv12Layout(w, h, &s->yStride, &s->yScanlines, &s->outBufSize);
                }
            } else {
                ULONG rem = (ULONG)(end - p);
                ULONG idx;
                VLog("  seq_change prop=0x%08X rem=%u\r\n", propId, rem);
                for (idx = 0; idx < rem; idx += 4u) {
                    VLog("    [%02u] %08X %08X %08X %08X\r\n", idx,
                         p[idx],
                         (idx + 1u < rem) ? p[idx + 1u] : 0u,
                         (idx + 2u < rem) ? p[idx + 2u] : 0u,
                         (idx + 3u < rem) ? p[idx + 3u] : 0u);
                }
                break;
            }
        }
    }
}

/*
 * Drain HFI message queue; if waitPktType != 0, wait up to timeoutMs for that
 * response packet for session `s`.
 */
static BOOLEAN VenusPollMessages(VENUS_SESSION *s, ULONG waitPktType, ULONG timeoutMs, ULONG *outErr)
{
    ULONG elapsed = 0;
    BOOLEAN found = FALSE;
    ULONG rxBytes = 0;

    if (outErr != NULL) {
        *outErr = 0;
    }

    for (;;) {
        VenusAckIrq();

        while (HfiReadQueue(HFI_IFACEQ_MSG_IDX, g_hfiRxBuf, sizeof(g_hfiRxBuf), &rxBytes)) {
            ULONG *dw = (ULONG *)g_hfiRxBuf;
            ULONG pktType = (rxBytes >= 8u) ? dw[1] : 0u;
            ULONG pktSid  = (rxBytes >= 12u) ? dw[2] : 0u;
            VENUS_SESSION *target = VenusFindSession(pktSid);
            if (target == NULL) {
                target = s;
            }

            if (pktType == HFI_MSG_SESSION_PROPERTY_INFO && target != NULL && rxBytes >= 20u) {
                ULONG propId = dw[4];
                if (propId == HFI_PROPERTY_CONFIG_BUFFER_REQUIREMENTS) {
                    VenusParseBufReqs(target, g_hfiRxBuf, rxBytes);
                } else {
                    VLog("[dec] SESSION_PROP_INFO prop=0x%08X bytes=%u\r\n", propId, rxBytes);
                }
            } else if (pktType == HFI_MSG_EVENT_NOTIFY && target != NULL) {
                VenusHandleEventNotify(target, g_hfiRxBuf, rxBytes);
            } else if (pktType == HFI_MSG_SESSION_EMPTY_BUFFER && target != NULL && rxBytes >= 32u) {
                const HFI_MSG_SESSION_EBD_PKT *ebd = (const HFI_MSG_SESSION_EBD_PKT *)g_hfiRxBuf;
                ULONG idx = (ebd->input_tag > 0) ? (ebd->input_tag - 1u) : 0xFFFFFFFFu;
                if (idx < target->inBufCount) {
                    target->inBufs[idx].queued = FALSE;
                }
                target->ebdCount++;
                if (ebd->error_type != 0) {
                    VLog("[dec] EBD err=0x%08X tag=%u\r\n", ebd->error_type, ebd->input_tag);
                }
            } else if (pktType == HFI_MSG_SESSION_FILL_BUFFER && target != NULL && rxBytes >= 96u) {
                const HFI_MSG_SESSION_FBD_UNCOMP_PKT *fbd = (const HFI_MSG_SESSION_FBD_UNCOMP_PKT *)g_hfiRxBuf;
                ULONG fbdTag = fbd->output_tag;
                if (fbd->stream_id == 0u || fbdTag >= 0x1000u) {
                    ULONG didx = (fbdTag >= 0x1000u) ? (fbdTag - 0x1000u) : 0xFFFFFFFFu;
                    if (didx >= target->dpbBufCount) {
                        ULONG k, j;
                        for (j = 18u; j < 25u && j * 4u < rxBytes && didx >= target->dpbBufCount; j++) {
                            for (k = 0; k < target->dpbBufCount; k++) {
                                if (dw[j] == (ULONG)target->dpbBufs[k].pa) {
                                    didx = k;
                                    break;
                                }
                            }
                        }
                    }
                    if (didx < target->dpbBufCount) {
                        target->dpbBufs[didx].queued = FALSE;
                        if (target->started && !target->eosSeen) {
                            (VOID)VenusQueueDpbFtb(target, didx);
                        }
                    }
                } else {
                    ULONG idx = (fbdTag > 0u && fbdTag < 0x1000u) ? (fbdTag - 1u) : 0xFFFFFFFFu;
                    if (idx >= target->outBufCount) {
                        ULONG k, j;
                        for (j = 18u; j < 25u && j * 4u < rxBytes && idx >= target->outBufCount; j++) {
                            for (k = 0; k < target->outBufCount; k++) {
                                if (dw[j] == (ULONG)target->outBufs[k].pa) {
                                    idx = k;
                                    break;
                                }
                            }
                        }
                    }
                    if (idx < target->outBufCount) {
                        target->outBufs[idx].queued = FALSE;
                    }
                    if (target->fbdCount < 4u) {
                        VLog("[dec] FBD#%u strm=%u err=0x%X tag=%u idx=%u filled=%u off=%u flags=0x%X %ux%u\r\n",
                             target->fbdCount, fbd->stream_id, fbd->error_type, fbdTag, idx, fbd->filled_len,
                             fbd->offset, fbd->flags, fbd->frame_width, fbd->frame_height);
                        if (target->fbdCount == 0u && rxBytes >= 100u) {
                            VLog("[dec] FBD#0 dw[17..24]: %08X %08X %08X %08X %08X %08X %08X %08X\r\n",
                                 dw[17], dw[18], dw[19], dw[20], dw[21], dw[22], dw[23], dw[24]);
                        }
                    }
                    target->fbdCount++;
                    if ((fbd->flags & HFI_BUFFERFLAG_EOS) != 0) {
                        target->eosSeen = TRUE;
                    }
                    if (fbd->filled_len > 0 && idx < target->outBufCount && target->readyCount < VENUS_READY_Q_SIZE) {
                        VENUS_FBD_ENTRY *e = &target->readyQ[target->readyTail];
                        e->bufIdx = idx;
                        e->filledLen = fbd->filled_len;
                        e->offset = fbd->offset;
                        e->flags = fbd->flags;
                        e->picType = fbd->picture_type;
                        e->pts = (((ULONG64)fbd->time_stamp_hi) << 32) | (ULONG64)fbd->time_stamp_lo;
                        e->width = (fbd->frame_width > 0) ? fbd->frame_width : target->width;
                        e->height = (fbd->frame_height > 0) ? fbd->frame_height : target->height;
                        target->readyTail = (target->readyTail + 1u) % VENUS_READY_Q_SIZE;
                        target->readyCount++;
                    } else if (idx < target->outBufCount && target->started && !target->eosSeen) {
                        /* Empty FBD (e.g. during flush/reconfig) - re-queue if not EOS */
                        (VOID)VenusQueueFtb(target, idx);
                    }
                }
            } else {
                VLog("[dec] MSG pktType=0x%08X sid=0x%08X size=%u d3=0x%08X\r\n",
                     pktType, pktSid, rxBytes, (rxBytes >= 16u) ? dw[3] : 0u);
            }

            if (waitPktType != 0 && pktType == waitPktType && (s == NULL || pktSid == s->sessionId)) {
                found = TRUE;
                if (outErr != NULL && rxBytes >= 16u && pktType != HFI_MSG_SESSION_PROPERTY_INFO) {
                    *outErr = dw[3];
                }
            }
        }

        while (HfiReadQueue(HFI_IFACEQ_DBG_IDX, g_hfiRxBuf, sizeof(g_hfiRxBuf), &rxBytes)) {
            if (rxBytes > 24u) {
                ULONG off = 24u;
                ULONG msgLen;
                if (g_hfiRxBuf[24] == 0 && rxBytes > 28u) {
                    off = 28u;
                }
                msgLen = rxBytes - off;
                if (msgLen > 240u) msgLen = 240u;
                g_hfiRxBuf[off + msgLen] = '\0';
                VLog("[hfi-dbg] %s\r\n", (CHAR *)(g_hfiRxBuf + off));
            }
        }

        if (waitPktType == 0 || found || (s != NULL && s->sessionError)) {
            return found;
        }
        if (elapsed >= timeoutMs) {
            VLog("[dec] timeout waiting for pktType=0x%08X (%u ms)\r\n", waitPktType, timeoutMs);
            HfiDumpSfr();
            return FALSE;
        }
        {
            LARGE_INTEGER delay;
            delay.QuadPart = -10000ll; /* 1 ms */
            KeDelayExecutionThread(KernelMode, FALSE, &delay);
            elapsed += 1u;
        }
    }
}

static BOOLEAN VenusRegisterOneIntBuf(VENUS_SESSION *s, ULONG btype, ULONG reqSize)
{
    HFI_SESSION_SET_BUFFERS_PKT pkt;
    VENUS_DMA_BUF *b;
    LARGE_INTEGER d;

    if (s->intBufCount >= VENUS_MAX_INT_BUFS) {
        return FALSE;
    }
    RtlZeroMemory(&pkt, sizeof(pkt));
    pkt.shdr.hdr.pkt_type = HFI_CMD_SESSION_SET_BUFFERS;
    pkt.shdr.session_id = s->sessionId;
    pkt.buffer_type = btype;
    pkt.buffer_size = ALIGN_UP(reqSize, 4096u);
    pkt.extradata_size = 0u;
    pkt.min_buffer_size = pkt.buffer_size;
    pkt.num_buffers = 1u;

    b = &s->intBufs[s->intBufCount];
    if (!VenusAllocDma(pkt.buffer_size, btype, b)) {
        return FALSE;
    }
    b->registered = TRUE;
    pkt.buffer_info[0] = (ULONG)b->pa;
    s->intBufCount++;

    pkt.shdr.hdr.size = sizeof(HFI_SESSION_HDR_PKT) + 20u + 4u;
    VLog("[dec] SET_BUFFERS type=0x%X cnt=1 size=%u pa0=0x%08X\r\n",
         btype, pkt.buffer_size, pkt.buffer_info[0]);
    if (!HfiWriteCmd(&pkt, pkt.shdr.hdr.size)) {
        return FALSE;
    }
    d.QuadPart = -100000ll; /* 10 ms */
    KeDelayExecutionThread(KernelMode, FALSE, &d);
    (VOID)VenusPollMessages(s, 0u, 0u, NULL);
    VLog("[dec]   after SET_BUFFERS 0x%X -> err=%u\r\n", btype, s->sessionError ? 1u : 0u);
    return !s->sessionError;
}

/*
 * f678 (2026-12-21): the internal scratch buffers are sized by the firmware, not by us.
 *
 * The firmware reports its real requirements in HFI_PROPERTY_CONFIG_BUFFER_REQUIREMENTS,
 * which VenusParseBufReqs() stores into s->req[type].  A real capture showed the firmware
 * asking for size_internal_s = 47616 bytes and size_internal_buf_s2 = 0, while this code
 * used to hard-code 16 MiB + 32 MiB.  On a 6 GB tablet the 32 MiB contiguous allocation
 * simply fails (MmAllocateContiguousMemorySpecifyCache returns NULL once the 2 GB..3.6 GB
 * window is fragmented), the session then aborts, and every video falls back to software
 * decoding - which pegs the CPU and starves the whole desktop.
 *
 * So: use the firmware's numbers, and fall back to the old heuristics only when the
 * firmware did not report anything for that buffer type.
 */
static BOOLEAN VenusRegisterInternalBuffers(VENUS_SESSION *s)
{
    ULONG pixels = s->width * s->height;
    ULONG scratchSz = s->req[HFI_BUFFER_INTERNAL_SCRATCH].size;
    ULONG scratch1Sz = s->req[HFI_BUFFER_INTERNAL_SCRATCH_1].size;
    ULONG persistSz = s->req[HFI_BUFFER_INTERNAL_PERSIST_1].size;

    /* The firmware is authoritative.  Only when it said nothing do we use the old
     * resolution-based guesses (which are far larger than what the firmware needs). */
    if (scratchSz == 0u) {
        scratchSz = (pixels > 1920u * 1088u) ? 0x3000000u :
                    (pixels > 1280u * 720u)  ? 0x1800000u : 0x1000000u;
    }
    if (scratch1Sz == 0u) {
        scratch1Sz = (pixels > 1920u * 1088u) ? 0x6000000u :
                     (pixels > 1280u * 720u)  ? 0x3000000u : 0x2000000u;
    }
    if (persistSz == 0u) {
        persistSz = 0x200000u;
    }

    VLog("[dec] internal bufs: scratch=%u scratch1=%u persist1=%u (fw-reported)\r\n",
         scratchSz, scratch1Sz, persistSz);

    /* scratch1 is optional: the firmware reported size_internal_buf_s2 = 0 for a normal
     * stream, and registering it is what used to kill the session.  Skip it when the
     * firmware asked for nothing, and treat a failure as non-fatal. */
    if (scratchSz != 0u) {
        if (!VenusRegisterOneIntBuf(s, HFI_BUFFER_INTERNAL_SCRATCH, scratchSz)) {
            VLog("[dec] scratch buffer (%u bytes) registration failed\r\n", scratchSz);
            return FALSE;
        }
    }
    if (scratch1Sz != 0u) {
        if (!VenusRegisterOneIntBuf(s, HFI_BUFFER_INTERNAL_SCRATCH_1, scratch1Sz)) {
            VLog("[dec] scratch1 buffer (%u bytes) registration failed - continuing\r\n", scratch1Sz);
        }
    }
    if (persistSz != 0u) {
        if (!VenusRegisterOneIntBuf(s, HFI_BUFFER_INTERNAL_PERSIST_1, persistSz)) {
            VLog("[dec] persist1 buffer (%u bytes) registration failed - continuing\r\n", persistSz);
        }
    }
    return TRUE;
}

static BOOLEAN VenusAllocDpbBuffers(VENUS_SESSION *s, ULONG dpbCnt, ULONG dpbSize)
{
    ULONG i;

    if (dpbCnt > VENUS_MAX_OUT_BUFS) dpbCnt = VENUS_MAX_OUT_BUFS;
    dpbSize = ALIGN_UP(dpbSize, 4096u);

    /* f678: a partially filled DPB still decodes - keep what we got instead of failing
     * the session outright (a 4K DPB buffer is >12 MB each and the tablet runs out). */
    for (i = 0; i < dpbCnt; i++) {
        if (!VenusAllocDma(dpbSize, HFI_BUFFER_OUTPUT, &s->dpbBufs[i])) {
            VLog("[dec] DPB buffer %u/%u alloc failed - continuing with %u\r\n",
                 i, dpbCnt, s->dpbBufCount);
            break;
        }
        s->dpbBufCount++;
    }
    VLog("[dec] alloc DPB cnt=%u size=%u pa0=0x%08X\r\n",
         s->dpbBufCount, dpbSize, (s->dpbBufCount > 0) ? (ULONG)s->dpbBufs[0].pa : 0u);
    return s->dpbBufCount > 0u;
}

static VOID VenusComputeV6BufReqs(VENUS_SESSION *s)
{
    ULONG pixels = s->width * s->height;
    ULONG inSz = ALIGN_UP((pixels * 3u) / 2u, 4096u);

    if (inSz < 0x100000u) inSz = 0x100000u;

    /*
     * f678 (2026-12-21): do NOT wipe s->req[] here.
     *
     * The firmware reports its real buffer requirements through
     * HFI_PROPERTY_CONFIG_BUFFER_REQUIREMENTS, which VenusParseBufReqs() parses into
     * s->req[type] (that happens while polling for the BUF_PROPS step).  The old code
     * called RtlZeroMemory(s->req, ...) here and then filled in its own guesses, which
     * threw the firmware's numbers away - and the guesses were far too large to allocate
     * on a 6 GB tablet.  Now we only fill in the entries the firmware did not report.
     */
    if (s->req[HFI_BUFFER_INPUT].size == 0u) {
        s->req[HFI_BUFFER_INPUT].size = inSz;
    }
    if (s->req[HFI_BUFFER_INPUT].countMin == 0u) {
        s->req[HFI_BUFFER_INPUT].countMin = 4u;
    }
    if (s->req[HFI_BUFFER_INPUT].countActual == 0u) {
        s->req[HFI_BUFFER_INPUT].countActual = 4u;
    }

    if (s->req[HFI_BUFFER_OUTPUT].size == 0u) {
        s->req[HFI_BUFFER_OUTPUT].size = s->outBufSize;
    }
    if (s->req[HFI_BUFFER_OUTPUT].countMin == 0u) {
        s->req[HFI_BUFFER_OUTPUT].countMin = 20u;
    }
    if (s->req[HFI_BUFFER_OUTPUT].countActual == 0u) {
        s->req[HFI_BUFFER_OUTPUT].countActual = 20u;
    }
}

static BOOLEAN VenusStepPoll(VENUS_SESSION *s, const CHAR *tag)
{
    LARGE_INTEGER d;
    d.QuadPart = -100000ll; /* 10 ms */
    KeDelayExecutionThread(KernelMode, FALSE, &d);
    (VOID)VenusPollMessages(s, 0u, 0u, NULL);
    VLog("[dec] step %-22s -> err=%u\r\n", tag, s->sessionError ? 1u : 0u);
    return !s->sessionError;
}

static BOOLEAN VenusReattachScratchBuffers(VENUS_SESSION *s)
{
    ULONG k;
    for (k = 0; k < s->intBufCount; k++) {
        VENUS_DMA_BUF *b = &s->intBufs[k];
        if (b->bufType == HFI_BUFFER_INTERNAL_SCRATCH ||
            b->bufType == HFI_BUFFER_INTERNAL_SCRATCH_1) {
            HFI_SESSION_SET_BUFFERS_PKT pkt;
            LARGE_INTEGER d;
            RtlZeroMemory(&pkt, sizeof(pkt));
            pkt.shdr.hdr.pkt_type = HFI_CMD_SESSION_SET_BUFFERS;
            pkt.shdr.session_id = s->sessionId;
            pkt.buffer_type = b->bufType;
            pkt.buffer_size = b->size;
            pkt.extradata_size = 0u;
            pkt.min_buffer_size = b->size;
            pkt.num_buffers = 1u;
            pkt.buffer_info[0] = (ULONG)b->pa;
            pkt.shdr.hdr.size = sizeof(HFI_SESSION_HDR_PKT) + 20u + 4u;
            VLog("[dec] RE-SET_BUFFERS type=0x%X size=%u pa0=0x%08X\r\n",
                 b->bufType, b->size, pkt.buffer_info[0]);
            if (!HfiWriteCmd(&pkt, pkt.shdr.hdr.size)) {
                return FALSE;
            }
            d.QuadPart = -100000ll;
            KeDelayExecutionThread(KernelMode, FALSE, &d);
            (VOID)VenusPollMessages(s, 0u, 0u, NULL);
            if (s->sessionError) {
                return FALSE;
            }
        }
    }
    return TRUE;
}

static BOOLEAN VenusReconfigOutput(VENUS_SESSION *s)
{
    VLog("[dec] ReconfigOutput insufficient=%u %ux%u\r\n", s->seqInsufficient ? 1u : 0u, s->width, s->height);
    s->seqChanged = FALSE;
    s->seqInsufficient = FALSE;

    /* Reallocate output/DPB buffers if SPS resolution grew beyond initial allocation */
    if (s->outBufCount == 0 || s->outBufSize > s->outBufs[0].size) {
        ULONG i, cnt = (s->outBufCount > 0) ? s->outBufCount : 20u;
        ULONG allocOut = (s->outBufSize < 131072u) ? 131072u : s->outBufSize;
        ULONG dpbSize = (allocOut < 0x40000u) ? 0x80000u : ALIGN_UP(allocOut + 0x80000u, 4096u);
        for (i = 0; i < s->outBufCount; i++) {
            VenusFreeDma(&s->outBufs[i]);
        }
        s->outBufCount = 0;
        for (i = 0; i < s->dpbBufCount; i++) {
            VenusFreeDma(&s->dpbBufs[i]);
        }
        s->dpbBufCount = 0;
        for (i = 0; i < cnt; i++) {
            if (!VenusAllocDmaEx(allocOut, HFI_BUFFER_OUTPUT2, TRUE, &s->outBufs[i])) {
                return FALSE;
            }
            s->outBufCount++;
        }
        if (!VenusAllocDpbBuffers(s, cnt, dpbSize)) {
            return FALSE;
        }
    }

    /* Match Linux vdec_start_capture(): configure capture properties, register SCRATCH_1,
     * send HFI_CMD_SESSION_CONTINUE FIRST, then queue DPB (stream 0) and OPB (stream 1) FTBs. */
    (VOID)VenusSetProp2U32(s->sessionId, HFI_PROPERTY_PARAM_VDEC_MULTI_STREAM,
                           HFI_BUFFER_OUTPUT, 0u);
    (VOID)VenusSetProp2U32(s->sessionId, HFI_PROPERTY_PARAM_VDEC_MULTI_STREAM,
                           HFI_BUFFER_OUTPUT2, 1u);
    (VOID)VenusSetProp2U32(s->sessionId, HFI_PROPERTY_PARAM_UNCOMPRESSED_FORMAT_SELECT,
                           HFI_BUFFER_OUTPUT, HFI_COLOR_FORMAT_NV12_UBWC);
    (VOID)VenusSetProp2U32(s->sessionId, HFI_PROPERTY_PARAM_UNCOMPRESSED_FORMAT_SELECT,
                           HFI_BUFFER_OUTPUT2, HFI_COLOR_FORMAT_NV12);
    (VOID)VenusSetProp3U32(s->sessionId, HFI_PROPERTY_PARAM_FRAME_SIZE,
                           HFI_BUFFER_OUTPUT2, s->width, s->height);
    (VOID)VenusSetProp3U32(s->sessionId, HFI_PROPERTY_PARAM_BUFFER_COUNT_ACTUAL,
                           HFI_BUFFER_OUTPUT, s->dpbBufCount, s->dpbBufCount);
    (VOID)VenusSetProp3U32(s->sessionId, HFI_PROPERTY_PARAM_BUFFER_COUNT_ACTUAL,
                           HFI_BUFFER_OUTPUT2, s->outBufCount, s->outBufCount);
    if (s->outBufCount > 0) {
        (VOID)VenusSetProp2U32(s->sessionId, HFI_PROPERTY_PARAM_BUFFER_SIZE_ACTUAL,
                               HFI_BUFFER_OUTPUT2, s->outBufs[0].size);
    }
    if (!VenusStepPoll(s, "RECONF_PROPS")) {
        return FALSE;
    }

    if (!VenusReattachScratchBuffers(s)) {
        return FALSE;
    }

    if (!VenusSendSessionSimple(s->sessionId, HFI_CMD_SESSION_CONTINUE)) {
        return FALSE;
    }
    if (!VenusStepPoll(s, "SESSION_CONTINUE")) {
        return FALSE;
    }

    VenusQueueAllFreeDpbBufs(s);
    VenusQueueAllFreeOutBufs(s);
    VLog("[dec] SESSION_CONTINUE OK, queued dpb=%u outBufs=%u x %u\r\n", s->dpbBufCount, s->outBufCount,
         (s->outBufCount > 0) ? s->outBufs[0].size : 0u);
    return TRUE;
}

static NTSTATUS VenusOpenSession(const WIN_IRIS_OPEN_REQ *req, WIN_IRIS_OPEN_RESP *resp)
{
    VENUS_SESSION *s = NULL;
    HFI_SESSION_INIT_PKT initPkt;
    ULONG i, hfiCodec, err = 0;
    ULONG w, h, inCnt, inSize, outCnt, outSize;

    if (g_info.core_state < 2u) {
        return STATUS_DEVICE_NOT_READY;
    }

    switch (req->codec) {
    case WIN_IRIS_CODEC_H264: hfiCodec = HFI_VIDEO_CODEC_H264; break;
    case WIN_IRIS_CODEC_HEVC: hfiCodec = HFI_VIDEO_CODEC_HEVC; break;
    case WIN_IRIS_CODEC_VP9:  hfiCodec = HFI_VIDEO_CODEC_VP9;  break;
    default: return STATUS_INVALID_PARAMETER;
    }

    for (i = 0; i < VENUS_MAX_SESSIONS; i++) {
        if (!g_sessions[i].active) {
            s = &g_sessions[i];
            break;
        }
    }
    if (s == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    w = (req->coded_width >= 64u && req->coded_width <= 4096u) ? req->coded_width : 1280u;
    h = (req->coded_height >= 64u && req->coded_height <= 4096u) ? req->coded_height : 720u;

    RtlZeroMemory(s, sizeof(*s));
    s->active = TRUE;
    s->sessionId = 0x56450000u | (g_nextSeq++ & 0xFFFFu);
    s->codec = req->codec;
    s->hfiCodec = hfiCodec;
    s->width = w;
    s->height = h;
    s->openFlags = req->flags;
    VenusCalcNv12Layout(w, h, &s->yStride, &s->yScanlines, &s->outBufSize);

    VLog("[dec] OPEN_SESSION sid=0x%08X codec=%u(0x%X) %ux%u flags=0x%X\r\n",
         s->sessionId, s->codec, s->hfiCodec, w, h, req->flags);

    /* Enable firmware debug log queue (HFI_PROPERTY_SYS_DEBUG_CONFIG = 1, ERROR|FATAL, QUEUE) */
    {
        ULONG dbgPkt[6];
        dbgPkt[0] = sizeof(dbgPkt);
        dbgPkt[1] = HFI_CMD_SYS_SET_PROPERTY;
        dbgPkt[2] = 1u;     /* num_properties */
        dbgPkt[3] = 1u;     /* HFI_PROPERTY_SYS_DEBUG_CONFIG */
        dbgPkt[4] = 0x18u;  /* ERROR|FATAL */
        dbgPkt[5] = 0x01u;  /* HFI_DEBUG_MODE_QUEUE */
        (VOID)HfiWriteCmd(dbgPkt, sizeof(dbgPkt));
    }

    RtlZeroMemory(&initPkt, sizeof(initPkt));
    initPkt.shdr.hdr.size = sizeof(initPkt);
    initPkt.shdr.hdr.pkt_type = HFI_CMD_SYS_SESSION_INIT;
    initPkt.shdr.session_id = s->sessionId;
    initPkt.session_domain = HFI_SESSION_TYPE_DEC;
    initPkt.session_codec = s->hfiCodec;

    if (!HfiWriteCmd(&initPkt, sizeof(initPkt)) ||
        !VenusPollMessages(s, HFI_MSG_SYS_SESSION_INIT, 1000u, &err) || err != 0) {
        VLog("[dec] SYS_SESSION_INIT failed err=0x%08X\r\n", err);
        s->active = FALSE;
        return STATUS_UNSUCCESSFUL;
    }

    /* Configure HFI v6xx split DPB(OUTPUT=UBWC) + OPB(OUTPUT2=linear NV12) properties */
    (VOID)VenusSetPropU32(s->sessionId, HFI_PROPERTY_PARAM_WORK_MODE, 2u); /* VIDC_WORK_MODE_2 */
    if ((req->flags & WIN_IRIS_OPEN_FLAG_DECODE_ORDER) != 0) {
        (VOID)VenusSetPropU32(s->sessionId, HFI_PROPERTY_PARAM_VDEC_OUTPUT_ORDER,
                              HFI_OUTPUT_ORDER_DECODE);
    }
    (VOID)VenusSetProp2U32(s->sessionId, HFI_PROPERTY_PARAM_VDEC_MULTI_STREAM,
                           HFI_BUFFER_OUTPUT, 0u);
    (VOID)VenusSetProp2U32(s->sessionId, HFI_PROPERTY_PARAM_VDEC_MULTI_STREAM,
                           HFI_BUFFER_OUTPUT2, 1u);
    (VOID)VenusSetProp2U32(s->sessionId, HFI_PROPERTY_PARAM_UNCOMPRESSED_FORMAT_SELECT,
                           HFI_BUFFER_OUTPUT, HFI_COLOR_FORMAT_NV12_UBWC);
    (VOID)VenusSetProp2U32(s->sessionId, HFI_PROPERTY_PARAM_UNCOMPRESSED_FORMAT_SELECT,
                           HFI_BUFFER_OUTPUT2, HFI_COLOR_FORMAT_NV12);
    (VOID)VenusSetProp3U32(s->sessionId, HFI_PROPERTY_PARAM_FRAME_SIZE,
                           HFI_BUFFER_INPUT, w, h);
    (VOID)VenusSetProp3U32(s->sessionId, HFI_PROPERTY_PARAM_FRAME_SIZE,
                           HFI_BUFFER_OUTPUT2, w, h);
    if (!VenusStepPoll(s, "INIT_PROPS")) goto fail_end;

    /* Host-side HFI v6xx buffer requirements (replaces legacy GET_PROPERTY BUFFER_REQUIREMENTS) */
    VenusComputeV6BufReqs(s);

    inCnt = s->req[HFI_BUFFER_INPUT].countMin;
    if (inCnt < 2u) inCnt = 2u;
    if (inCnt > VENUS_MAX_IN_BUFS) inCnt = VENUS_MAX_IN_BUFS;
    inSize = s->req[HFI_BUFFER_INPUT].size;
    if (inSize < 0x100000u) inSize = 0x100000u; /* >= 1 MB bitstream buffer */
    inSize = ALIGN_UP(inSize, 4096u);

    outCnt = s->req[HFI_BUFFER_OUTPUT].countMin;
    if (outCnt < 6u) outCnt = 6u;
    if (outCnt > VENUS_MAX_OUT_BUFS) outCnt = VENUS_MAX_OUT_BUFS;
    outSize = s->req[HFI_BUFFER_OUTPUT].size;
    if (outSize < s->outBufSize) outSize = s->outBufSize;
    outSize = ALIGN_UP(outSize, 4096u);
    s->outBufSize = outSize;

    for (i = 0; i < inCnt; i++) {
        if (!VenusAllocDma(inSize, HFI_BUFFER_INPUT, &s->inBufs[i])) {
            goto fail_end;
        }
        s->inBufCount++;
    }

    /*
     * f678 (2026-12-21): the output (NV12) and DPB buffers are the memory hogs.  At 4K one
     * NV12 frame is ~12.7 MB, so the 20 buffers the code asked for are ~260 MB of
     * *contiguous* allocations - that is what exhausted the tablet's free physical memory
     * and made every session fail.  The firmware tells us the real count in
     * BUFFER_REQUIREMENTS (it reported num_output = 20 for a 640x360 stream, but a much
     * smaller number for short streams), and the DPB only needs a handful of frames.
     *
     * Strategy: use the firmware's count when it reported one, otherwise use a small
     * default (6), and if an allocation fails, keep the ones we did get instead of
     * aborting the whole session.  A decoder that has 4 DPB frames still decodes, it
     * just occasionally starves.
     */
    {
        ULONG fwOutCnt = s->req[HFI_BUFFER_OUTPUT].countMin;
        if (fwOutCnt != 0u && fwOutCnt < outCnt) {
            outCnt = fwOutCnt;
            if (outCnt < 4u) outCnt = 4u;
        }
    }

    for (i = 0; i < outCnt; i++) {
        ULONG allocOut = (outSize < 131072u) ? 131072u : outSize;
        if (!VenusAllocDmaEx(allocOut, HFI_BUFFER_OUTPUT2, TRUE, &s->outBufs[i])) {
            VLog("[dec] output buffer %u/%u alloc failed - continuing with %u\r\n",
                 i, outCnt, s->outBufCount);
            break;
        }
        s->outBufCount++;
    }
    if (s->outBufCount < 4u) {
        VLog("[dec] not enough output buffers (%u) - session cannot continue\r\n", s->outBufCount);
        goto fail_end;
    }

    {
        ULONG dpbSize = (outSize < 0x40000u) ? 0x80000u : ALIGN_UP(outSize + 0x80000u, 4096u);

        (VOID)VenusSetProp3U32(s->sessionId, HFI_PROPERTY_PARAM_BUFFER_COUNT_ACTUAL,
                               HFI_BUFFER_INPUT, s->inBufCount, s->inBufCount);
        (VOID)VenusSetProp3U32(s->sessionId, HFI_PROPERTY_PARAM_BUFFER_COUNT_ACTUAL,
                               HFI_BUFFER_OUTPUT, outCnt, outCnt);
        (VOID)VenusSetProp3U32(s->sessionId, HFI_PROPERTY_PARAM_BUFFER_COUNT_ACTUAL,
                               HFI_BUFFER_OUTPUT2, s->outBufCount, s->outBufCount);
        if (s->outBufCount > 0) {
            (VOID)VenusSetProp2U32(s->sessionId, HFI_PROPERTY_PARAM_BUFFER_SIZE_ACTUAL,
                                   HFI_BUFFER_OUTPUT2, s->outBufs[0].size);
        }
        if (!VenusStepPoll(s, "BUF_PROPS")) goto fail_end;

        if (!VenusRegisterInternalBuffers(s)) {
            VLog("[dec] VenusRegisterInternalBuffers failed\r\n");
            goto fail_end;
        }
        if (!VenusStepPoll(s, "SET_INT_BUFS")) goto fail_end;

        if (!VenusAllocDpbBuffers(s, outCnt, dpbSize)) {
            VLog("[dec] VenusAllocDpbBuffers failed\r\n");
            goto fail_end;
        }
    }

    if (!VenusSendSessionSimple(s->sessionId, HFI_CMD_SESSION_LOAD_RESOURCES) ||
        !VenusPollMessages(s, HFI_MSG_SESSION_LOAD_RESOURCES, 1000u, &err) || err != 0) {
        VLog("[dec] LOAD_RESOURCES failed err=0x%08X\r\n", err);
        goto fail_end;
    }

    if (!VenusSendSessionSimple(s->sessionId, HFI_CMD_SESSION_START) ||
        !VenusPollMessages(s, HFI_MSG_SESSION_START, 1000u, &err) || err != 0) {
        VLog("[dec] SESSION_START failed err=0x%08X\r\n", err);
        (VOID)VenusSendSessionSimple(s->sessionId, HFI_CMD_SESSION_RELEASE_RESOURCES);
        (VOID)VenusPollMessages(s, HFI_MSG_SESSION_RELEASE_RESOURCES, 500u, &err);
        goto fail_end;
    }

    s->started = TRUE;
    /* Do not queue DPB/OPB FTBs until SEQUENCE_CHANGED -> VenusReconfigOutput (matches Linux vdec) */

    resp->status = 0;
    resp->session_handle = s->sessionId;
    resp->output_width = s->yStride;
    resp->output_height = s->yScanlines;
    resp->output_size = s->outBufSize;
    resp->reserved = 0u;

    VLog("[dec] OPEN_SESSION OK sid=0x%08X in=%ux%u out=%ux%u stride=%u scan=%u\r\n",
         s->sessionId, s->inBufCount, inSize, s->outBufCount, outSize, s->yStride, s->yScanlines);
    return STATUS_SUCCESS;

fail_end:
    (VOID)VenusSendSessionSimple(s->sessionId, HFI_CMD_SYS_SESSION_END);
    (VOID)VenusPollMessages(s, HFI_MSG_SYS_SESSION_END, 500u, &err);
    VenusFreeSessionBuffers(s);
    s->active = FALSE;
    return STATUS_UNSUCCESSFUL;
}

static NTSTATUS VenusCloseSession(ULONG sid)
{
    VENUS_SESSION *s = VenusFindSession(sid);
    ULONG err = 0;

    if (s == NULL) {
        return STATUS_INVALID_HANDLE;
    }

    VLog("[dec] CLOSE_SESSION sid=0x%08X ebd=%u fbd=%u\r\n", sid, s->ebdCount, s->fbdCount);
    if (s->started) {
        s->started = FALSE;
        (VOID)VenusSendSessionSimple(sid, HFI_CMD_SESSION_STOP);
        (VOID)VenusPollMessages(s, HFI_MSG_SESSION_STOP, 500u, &err);
        (VOID)VenusSendSessionSimple(sid, HFI_CMD_SESSION_RELEASE_RESOURCES);
        (VOID)VenusPollMessages(s, HFI_MSG_SESSION_RELEASE_RESOURCES, 500u, &err);
    }
    (VOID)VenusSendSessionSimple(sid, HFI_CMD_SYS_SESSION_END);
    (VOID)VenusPollMessages(s, HFI_MSG_SYS_SESSION_END, 500u, &err);
    VenusFreeSessionBuffers(s);
    s->active = FALSE;
    return STATUS_SUCCESS;
}

static NTSTATUS VenusFlushSession(ULONG sid)
{
    VENUS_SESSION *s = VenusFindSession(sid);
    HFI_SESSION_FLUSH_PKT pkt;
    ULONG err = 0;

    if (s == NULL) {
        return STATUS_INVALID_HANDLE;
    }

    pkt.shdr.hdr.size = sizeof(pkt);
    pkt.shdr.hdr.pkt_type = HFI_CMD_SESSION_FLUSH;
    pkt.shdr.session_id = sid;
    pkt.flush_type = HFI_FLUSH_ALL;

    if (!HfiWriteCmd(&pkt, sizeof(pkt)) ||
        !VenusPollMessages(s, HFI_MSG_SESSION_FLUSH, 1000u, &err)) {
        return STATUS_IO_TIMEOUT;
    }

    s->readyHead = 0;
    s->readyTail = 0;
    s->readyCount = 0;
    s->eosSeen = FALSE;
    VenusQueueAllFreeDpbBufs(s);
    VenusQueueAllFreeOutBufs(s);
    return STATUS_SUCCESS;
}

static NTSTATUS VenusDecodeFrame(PVOID sysBuf, ULONG inLen, ULONG outLen, ULONG *infoBytes)
{
    WIN_IRIS_DECODE_REQ req;
    WIN_IRIS_DECODE_RESP *resp;
    VENUS_SESSION *s;
    ULONG maxPixels, waitMs;
    BOOLEAN nonblock;

    if (inLen < sizeof(WIN_IRIS_DECODE_REQ) || outLen < sizeof(WIN_IRIS_DECODE_RESP)) {
        return STATUS_BUFFER_TOO_SMALL;
    }

    /* Copy request header BEFORE touching sysBuf for output */
    RtlCopyMemory(&req, sysBuf, sizeof(req));
    if (req.in_bytes > inLen - sizeof(WIN_IRIS_DECODE_REQ)) {
        return STATUS_INVALID_PARAMETER;
    }

    s = VenusFindSession(req.session_handle);
    if (s == NULL || !s->started) {
        return STATUS_INVALID_HANDLE;
    }

    nonblock = (req.flags & IRIS_DECODE_FLAG_NONBLOCK) != 0;

    /* Submit input compressed buffer if provided or DRAIN/EOS */
    if (req.in_bytes > 0 || (req.flags & IRIS_DECODE_FLAG_DRAIN) != 0) {
        ULONG idx = 0xFFFFFFFFu, i;
        HFI_SESSION_ETB_COMP_PKT etb;

        /* Wait briefly for a free input buffer if all are in-flight */
        for (i = 0; i < 100u; i++) {
            ULONG k;
            for (k = 0; k < s->inBufCount; k++) {
                if (!s->inBufs[k].queued) {
                    idx = k;
                    break;
                }
            }
            if (idx != 0xFFFFFFFFu) break;
            (VOID)VenusPollMessages(s, 0u, 0u, NULL);
            {
                LARGE_INTEGER d;
                d.QuadPart = -10000ll;
                KeDelayExecutionThread(KernelMode, FALSE, &d);
            }
        }
        if (idx == 0xFFFFFFFFu || req.in_bytes > s->inBufs[idx].size) {
            return STATUS_INSUFFICIENT_RESOURCES;
        }

        if (req.in_bytes > 0) {
            RtlCopyMemory(s->inBufs[idx].va, (const UCHAR *)sysBuf + sizeof(WIN_IRIS_DECODE_REQ), req.in_bytes);
        }
        KeMemoryBarrier();

        RtlZeroMemory(&etb, sizeof(etb));
        etb.shdr.hdr.size = sizeof(etb);
        etb.shdr.hdr.pkt_type = HFI_CMD_SESSION_EMPTY_BUFFER;
        etb.shdr.session_id = s->sessionId;
        etb.time_stamp_hi = (ULONG)(req.timestamp_us >> 32);
        etb.time_stamp_lo = (ULONG)(req.timestamp_us & 0xFFFFFFFFu);
        etb.flags = ((req.flags & IRIS_DECODE_FLAG_DRAIN) != 0) ? HFI_BUFFERFLAG_EOS : 0u;
        etb.offset = 0u;
        etb.alloc_len = s->inBufs[idx].size;
        etb.filled_len = req.in_bytes;
        etb.input_tag = idx + 1u;
        etb.packet_buffer = (ULONG)s->inBufs[idx].pa;
        etb.extradata_buffer = 0u;

        s->inBufs[idx].queued = TRUE;
        if (!HfiWriteCmd(&etb, sizeof(etb))) {
            s->inBufs[idx].queued = FALSE;
            return STATUS_DEVICE_BUSY;
        }
    }

    /* Poll for sequence change / decoded frame using real interrupt time */
    waitMs = nonblock ? 0u : 250u;
    {
        ULONG64 start100ns = KeQueryInterruptTime();
        ULONG64 deadline100ns = start100ns + (ULONG64)waitMs * 10000ull;
        ULONG64 spinEnd100ns = start100ns + 40000ull; /* 4 ms fast spin */
        for (;;) {
            ULONG64 now100ns;
            (VOID)VenusPollMessages(s, 0u, 0u, NULL);
            if (s->seqChanged) {
                (VOID)VenusReconfigOutput(s);
            }
            if (s->readyCount > 0 || s->eosSeen || s->sessionError) {
                break;
            }
            now100ns = KeQueryInterruptTime();
            if (waitMs == 0u || now100ns >= deadline100ns) {
                break;
            }
            if (now100ns < spinEnd100ns) {
                KeStallExecutionProcessor(50);
            } else {
                LARGE_INTEGER d;
                d.QuadPart = -10000ll; /* 1 ms */
                KeDelayExecutionThread(KernelMode, FALSE, &d);
            }
        }
    }

    /* Now safe to write response into sysBuf */
    resp = (WIN_IRIS_DECODE_RESP *)sysBuf;
    RtlZeroMemory(resp, sizeof(*resp));
    resp->out_width = s->yStride;
    resp->out_height = s->yScanlines;
    resp->crop_width = s->width;
    resp->crop_height = s->height;
    resp->bit_depth = 8u;
    resp->frames_decoded = s->fbdCount;
    resp->irq_count = g_info.irq_count;

    if (s->sessionError) {
        resp->status = -5; /* -EIO */
        *infoBytes = sizeof(*resp);
        return STATUS_SUCCESS;
    }

    if (s->readyCount > 0) {
        VENUS_FBD_ENTRY e = s->readyQ[s->readyHead];
        ULONG copyBytes;
        s->readyHead = (s->readyHead + 1u) % VENUS_READY_Q_SIZE;
        s->readyCount--;

        maxPixels = outLen - sizeof(WIN_IRIS_DECODE_RESP);
        copyBytes = e.filledLen;
        if (copyBytes > maxPixels) {
            copyBytes = maxPixels;
        }
        if (copyBytes > 0 && e.bufIdx < s->outBufCount &&
            e.offset + copyBytes <= s->outBufs[e.bufIdx].size) {
            if (s->outBufs[e.bufIdx].cached) {
                KeInvalidateRangeAllCaches((UCHAR *)s->outBufs[e.bufIdx].va + e.offset, copyBytes);
            }
            RtlCopyMemory((UCHAR *)sysBuf + sizeof(WIN_IRIS_DECODE_RESP),
                          (const UCHAR *)s->outBufs[e.bufIdx].va + e.offset,
                          copyBytes);
        } else {
            copyBytes = 0;
        }

        resp->status = IRIS_DECODE_STATUS_OK;
        resp->out_width = s->yStride;
        resp->out_height = s->yScanlines;
        resp->crop_width = e.width;
        resp->crop_height = e.height;
        resp->bit_depth = 8u;
        resp->picture_type = e.picType;
        resp->out_bytes = copyBytes;
        resp->timestamp_us = e.pts;
        resp->frames_decoded = s->fbdCount;
        resp->irq_count = g_info.irq_count;

        /* Re-queue output buffer back to Venus */
        (VOID)VenusQueueFtb(s, e.bufIdx);

        *infoBytes = sizeof(*resp) + copyBytes;
        return STATUS_SUCCESS;
    }

    resp->status = IRIS_DECODE_STATUS_NEED_MORE_INPUT;
    *infoBytes = sizeof(*resp);
    return STATUS_SUCCESS;
}

VOID VenusDecInit(VOID)
{
    KeInitializeMutex(&g_decLock, 0);
    g_decLockInit = TRUE;
    /* f680: the "Venus Reserved" block carved out by the UEFI.  The probe below only
     * succeeds once the UEFI really reserves it (i.e. after the new MemoryMapLib is
     * flashed); until then the driver keeps using the normal allocator. */
    KeInitializeSpinLock(&g_venus_resvLock);
    g_venus_resvLockInit = TRUE;
    RtlZeroMemory(g_sessions, sizeof(g_sessions));
}

VOID VenusDecCleanupAll(VOID)
{
    ULONG i;
    if (!g_decLockInit) {
        return;
    }
    KeWaitForSingleObject(&g_decLock, Executive, KernelMode, FALSE, NULL);
    for (i = 0; i < VENUS_MAX_SESSIONS; i++) {
        if (g_sessions[i].active) {
            (VOID)VenusCloseSession(g_sessions[i].sessionId);
        }
    }
    KeReleaseMutex(&g_decLock, FALSE);
}

NTSTATUS VenusDecHandleIoctl(ULONG code, PVOID sysBuf, ULONG inLen, ULONG outLen, ULONG *infoBytes)
{
    NTSTATUS st = STATUS_INVALID_DEVICE_REQUEST;
    *infoBytes = 0;

    if (!g_decLockInit) {
        return STATUS_DEVICE_NOT_READY;
    }

    KeWaitForSingleObject(&g_decLock, Executive, KernelMode, FALSE, NULL);
    switch (code) {
    case IOCTL_IRIS_OPEN_SESSION:
        if (inLen < sizeof(WIN_IRIS_OPEN_REQ) || outLen < sizeof(WIN_IRIS_OPEN_RESP)) {
            st = STATUS_BUFFER_TOO_SMALL;
        } else {
            WIN_IRIS_OPEN_REQ req;
            WIN_IRIS_OPEN_RESP resp;
            RtlCopyMemory(&req, sysBuf, sizeof(req));
            RtlZeroMemory(&resp, sizeof(resp));
            st = VenusOpenSession(&req, &resp);
            if (NT_SUCCESS(st)) {
                RtlCopyMemory(sysBuf, &resp, sizeof(resp));
                *infoBytes = sizeof(resp);
            }
        }
        break;

    case IOCTL_IRIS_DECODE_FRAME:
        st = VenusDecodeFrame(sysBuf, inLen, outLen, infoBytes);
        break;

    case IOCTL_IRIS_FLUSH_DRAIN:
        if (inLen < sizeof(WIN_IRIS_CLOSE_REQ)) {
            st = STATUS_BUFFER_TOO_SMALL;
        } else {
            WIN_IRIS_CLOSE_REQ req;
            RtlCopyMemory(&req, sysBuf, sizeof(req));
            st = VenusFlushSession(req.session_handle);
        }
        break;

    case IOCTL_IRIS_CLOSE_SESSION:
        if (inLen < sizeof(WIN_IRIS_CLOSE_REQ)) {
            st = STATUS_BUFFER_TOO_SMALL;
        } else {
            WIN_IRIS_CLOSE_REQ req;
            RtlCopyMemory(&req, sysBuf, sizeof(req));
            st = VenusCloseSession(req.session_handle);
        }
        break;

    default:
        st = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }
    KeReleaseMutex(&g_decLock, FALSE);
    return st;
}
