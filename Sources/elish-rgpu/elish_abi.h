/*
 * elish_abi.h - what user mode (turnip's tu_knl_wddm) hands the elishrgpu KMD.
 * W3 (2026-11-16).  Shared verbatim by the KMD and Mesa; plain C, fixed-size types only.
 *
 * Submission: D3DKMTSubmitCommand on a virtual (GpuMmu) context.  PrivateDriverData carries an
 * elish_submit with the list of top-level command streams; the KMD writes one
 * CP_INDIRECT_BUFFER per entry into the ring, so each runs as IB1 (turnip's own
 * CP_INDIRECT_BUFFER calls, e.g. secondary command buffers, are then IB2).  Commands /
 * CommandLength must still name a valid GPU range (dxgkrnl checks it); the KMD ignores it
 * when a valid elish_submit is present.  Without private data the KMD runs Commands as a
 * single IB (eltest).
 *
 * GPU virtual addresses: the KMD maps only 1-4 GB of the process VA (level 1 entries 1-3 of
 * the hardware table); every allocation must be mapped inside [0x40000000, 0x100000000).
 */
#ifndef ELISH_ABI_H
#define ELISH_ABI_H

#define ELISH_SUBMIT_MAGIC      0x31425345u     /* "ESB1" */
#define ELISH_SUBMIT_MAX_IBS    255u
#define ELISH_GPU_VA_MIN        0x40000000ull
#define ELISH_GPU_VA_MAX        0x100000000ull  /* exclusive */

struct elish_ib {
    unsigned long long iova;    /* GPU VA of the command stream */
    unsigned int dwords;        /* its size in dwords */
    unsigned int flags;         /* 0 */
};

struct elish_submit {
    unsigned int magic;         /* ELISH_SUBMIT_MAGIC */
    unsigned int count;         /* entries used in ibs[] */
    unsigned long long reserved;
    struct elish_ib ibs[ELISH_SUBMIT_MAX_IBS];
};                              /* 16 + 255 * 16 = 4096 bytes */

/* KMTQAITYPE_UMDRIVERPRIVATE (D3DKMTQueryAdapterInfo) returns this, as eltest already
 * checks: magic 'ELGP' (0x454c4750) + chip id + gmem. */
struct elish_adapter_info {
    unsigned int magic;         /* 0x454c4750 */
    unsigned int version;       /* ELISH_ABI_VERSION */
    unsigned int chip_id;       /* 0x06050002: Elish A650 chip id */
    unsigned int gmem_size;     /* bytes */
    unsigned long long va_min;  /* ELISH_GPU_VA_MIN */
    unsigned long long va_max;  /* ELISH_GPU_VA_MAX */
};

#define ELISH_ABI_VERSION       1u

/* D1b (2026-11-20): D3DKMTEscape (D3DKMT_ESCAPE_DRIVERPRIVATE) with this payload writes one
 * line into the KMD log (elish-gpu-kmd.log): user-mode diagnostics from processes that cannot
 * write files (dwm.exe, LogonUI) - e.g. elishumd's OpenAdapter gate. */
#define ELISH_ESCAPE_LOG_MAGIC  0x474c5345u     /* "ESLG" */
struct elish_escape_log {
    unsigned int magic;         /* ELISH_ESCAPE_LOG_MAGIC */
    unsigned int pid;
    char text[120];             /* NUL terminated (the KMD terminates it anyway) */
};

/* D1b-3e (2026-11-21): present a CPU-visible 32 bpp frame of the calling process into the
 * framebuffer.  The UMD maps DWM's back buffer and passes the user pointer; the KMD (the escape runs
 * in the caller's context at PASSIVE_LEVEL) probes it and copies rows into the write-combined
 * framebuffer mapping.  flags bit 0: source is RGBA (swap R/B into the BGRX framebuffer). */
#define ELISH_ESCAPE_PRESENT_MAGIC 0x53525045u  /* "EPRS" */
struct elish_escape_present {
    unsigned int magic;         /* ELISH_ESCAPE_PRESENT_MAGIC */
    unsigned int width;         /* pixels */
    unsigned int height;        /* rows */
    unsigned int pitch;         /* bytes per source row */
    unsigned int flags;
    unsigned int reserved;
    unsigned long long pixels;  /* user-mode address of row 0 */
};
/* D1b-4k: flags bit 1 - copy only rows [reserved, height); rows below `reserved` are not read */
#define ELISH_ESCAPE_PRESENT_ROWS 2u

/* D1b-5 (2026-11-22): the boot framebuffer is mapped into EVERY GPU address space at
 * ELISH_FB_GPU_VA (2 MB blocks in the level 2 table under level 1 entry 0, outside the 1-4 GB
 * that dxgkrnl manages), so the UMD can let the GPU copy DWM's frame straight into the scanout
 * memory.  The escape below (in/out) asks whether that mapping is live; any failure = use the
 * CPU escape present.  The UMD's turnip wraps the range as a BO with no allocation. */
#define ELISH_FB_GPU_VA            0x30000000ull
#define ELISH_FB_GPU_SPAN          0x01000000ull  /* 16 MiB mapped */
#define ELISH_ESCAPE_FBINFO_MAGIC  0x51424645u    /* "EFBQ" */
struct elish_escape_fbinfo {
    unsigned int magic;         /* in: ELISH_ESCAPE_FBINFO_MAGIC */
    unsigned int version;       /* out: 1 */
    unsigned int width, height; /* out: pixels */
    unsigned int pitch;         /* out: bytes per row */
    unsigned int format;        /* out: D3DDDIFMT_A8R8G8B8 (21) = B,G,R,X bytes */
    unsigned long long gpu_va;  /* out: ELISH_FB_GPU_VA */
    unsigned long long size;    /* out: pitch * height */
};

/* R2 (2026-12-06, landscape): the committed VidPN path rotation (D3DKMDT_VPPR_*: 1 identity, 2 = 90,
 * 3 = 180, 4 = 270 degrees clockwise).  With 90 / 270 the desktop is EG_FB_H x EG_FB_W; elishumd draws
 * it rotated into the framebuffer, the KMD rotates every CPU write itself. */
#define ELISH_ESCAPE_ROT_MAGIC 0x544F5245u      /* "EROT" */
struct elish_escape_rot {
    unsigned int magic;         /* in */
    unsigned int version;       /* out: 1 */
    unsigned int rotation;      /* out */
    unsigned int reserved;
};

/* D1b-5b (2026-11-24): diagnostics - compare up to 32 framebuffer rows with the caller's mapped copy of
 * the frame (rows[] = row numbers; flags bit 0: source is RGBA).  Colour bits only (alpha/X ignored).
 * Out: mismatching pixels and the first one. */
#define ELISH_ESCAPE_FBCHECK_MAGIC 0x43424645u  /* "EFBC" */
struct elish_escape_fbcheck {
    unsigned int magic;         /* in */
    unsigned int nrows;         /* in: <= 32 */
    unsigned int pitch;         /* in: bytes per source row */
    unsigned int flags;         /* in */
    unsigned long long pixels;  /* in: user address of source row 0 */
    unsigned int rows[32];      /* in */
    unsigned int mismatches;    /* out: pixels that differ */
    unsigned int bad_rows;      /* out: rows with at least one difference */
    unsigned int first_y, first_x;
    unsigned int fb_value, src_value;   /* out: first difference (fb as BGRX, source as given) */
};

/* D1b-6a (2026-11-24): where is the panel scan?  The KMD reads the DPU's INTF_1 (DSI 0, MDSS 0x0AE00000
 * + DPU 0x1000 + 0x6A800, Linux dpu_6_0_sm8250.h) line counter and timing, so elishumd can start its
 * framebuffer blit while the scan is in the lower part of the screen / blanking (blit ~4 ms, scan
 * 16.7 ms: the blit then stays ahead of the scan = no tearing).  Any failure = STATUS_NOT_SUPPORTED. */
#define ELISH_ESCAPE_SCANPOS_MAGIC 0x4E435345u  /* "ESCN" */
struct elish_escape_scanpos {
    unsigned int magic;         /* in */
    unsigned int version;       /* out: 1 */
    unsigned int line;          /* out: INTF line counter, 0 = start of the vsync pulse, < vtotal */
    unsigned int frame;         /* out: INTF frame counter */
    unsigned int vtotal;        /* out: lines per frame */
    unsigned int htotal;        /* out: pixel clocks per line */
    unsigned int v_active_start, v_active_end;  /* out: active lines [start, end) in counter units */
    unsigned long long qpc;     /* out: KeQueryPerformanceCounter right after the read */
    unsigned long long qpc_freq;
};

/* D1b-6b (2026-11-24): double buffering.  The KMD maps 32 MiB at ELISH_FB_GPU_VA: buffer 0 (the boot
 * framebuffer, PA 0x9C000000) and buffer 1 (PA 0x9D000000) at ELISH_FB1_GPU_VA.  The UMD blits a frame
 * into the buffer that is not shown and then flips: the KMD points the DPU's source pipes (VIG0/VIG1)
 * at it and triggers CTL_FLUSH; the switch happens at the next frame start (pending until then).
 * buffer: 0 / 1 = flip to it (waits for a previous pending flip first), ELISH_FLIP_WAIT = wait up to
 * max_wait_us for the pending flip, ELISH_FLIP_QUERY = only report.  Not supported = single buffer. */
#define ELISH_FB1_GPU_VA           0x31000000ull
#define ELISH_FB2_GPU_VA           0x32000000ull
#define ELISH_ESCAPE_FLIP_MAGIC    0x504C4645u    /* "EFLP" */
#define ELISH_FLIP_QUERY           0xFFFFFFFEu
#define ELISH_FLIP_WAIT            0xFFFFFFFFu
struct elish_escape_flip {
    unsigned int magic;         /* in */
    unsigned int buffer;        /* in */
    unsigned int max_wait_us;   /* in (ELISH_FLIP_WAIT) */
    unsigned int version;       /* out: 1 (double) or 2 (triple) */
    unsigned int front;         /* out: buffer programmed last */
    unsigned int pending;       /* out: 1 = not latched yet */
    unsigned int waited_us;     /* out: ~0u = the wait timed out */
    unsigned int timeouts;      /* out: flip waits that timed out so far */
    unsigned long long gpu_va1; /* out: ELISH_FB1_GPU_VA */
    unsigned long long gpu_va2; /* out: ELISH_FB2_GPU_VA if triple-buffering active, else 0 */
};

/* D1b-4a (2026-11-21): runtime primary allocations for DWM's flip chain.  elishumd makes one
 * pfnAllocateCb allocation per primary (Flags.Primary) and hands it to DXGI's pfnPresentCb, so
 * dxgkrnl flips through DxgkDdiSetVidPnSourceAddress and DWM gets real flip completions (vsync
 * with the flipped address).  The pixels still reach the framebuffer through
 * elish_escape_present for now (step 1), so the KMD must NOT copy a placeholder primary.
 * kmd_size comes first: EgCreateAllocation reads every allocation's size there. */
#define ELISH_PRIMARY_MAGIC 0x52504C45u         /* "ELPR" */
struct elish_primary_info {
    unsigned long long kmd_size;    /* bytes (pitch * height) */
    unsigned int magic;             /* ELISH_PRIMARY_MAGIC */
    unsigned int version;           /* 1 */
    unsigned int width, height, pitch, format;  /* format: D3DDDIFORMAT */
    unsigned int vidpn_source;
    unsigned int flags;             /* bit 0: pixels arrive by escape (do not copy this allocation) */
    unsigned int rotation;          /* R9, version 2: DXGI_DDI_MODE_ROTATION of the mode (1-4 = D3DDDI_ROTATION) */
};


#endif
