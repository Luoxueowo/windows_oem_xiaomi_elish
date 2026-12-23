/*
 * Adreno 650 Pure-DXVK WDDM D3D11 UMD — Common Windows Declarations
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef A650_D11_COMMON_H
#define A650_D11_COMMON_H

#ifndef COBJMACROS
#define COBJMACROS
#endif

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <winddk_compat.h>
#include <triton.h>
#include <triton_log.h>
#include <vulkan/vulkan.h>

#include "a650_d11_abi.h"

#undef ERROR

#ifdef __cplusplus
extern "C" {
#endif

#ifndef ARRAY_SIZE
#define ARRAY_SIZE(x) (sizeof(x) / sizeof((x)[0]))
#endif

/* DRM_FORMAT_MOD_LINEAR = 0 (drm_fourcc.h) */
#ifndef DRM_FORMAT_MOD_LINEAR
#define DRM_FORMAT_MOD_LINEAR 0ULL
#endif

/* Logging: silent by default (zero I/O overhead); enable via ADRENO_D3D11_LOG_FILE or VIRTIO_WDDM_VERBOSE=1 */
void a650_d11_log(const char *level, const char *fmt, ...);
void a650_d11_log_raw(const char *line);

#define A650_ERR(fmt, ...)  a650_d11_log("ERR",  fmt, ##__VA_ARGS__)
#define A650_WARN(fmt, ...) a650_d11_log("WARN", fmt, ##__VA_ARGS__)
#define A650_INFO(fmt, ...) do { if (tritonVerboseLogEnabled()) a650_d11_log("INFO", fmt, ##__VA_ARGS__); } while (0)

const char *a650_vk_result_str(VkResult res);

/* =========================================================================
 * Adapter / Device / Resource State
 * ========================================================================= */
typedef struct A650D11Adapter {
    TRITON_ADAPTER base;
} A650D11Adapter;

#define A650_VK_INSTANCE_FUNCS \
    X(GetPhysicalDeviceMemoryProperties2) \
    X(GetPhysicalDeviceFormatProperties2) \
    X(DestroyInstance)

#define A650_VK_DEVICE_FUNCS \
    X(AllocateMemory) \
    X(FreeMemory) \
    X(CreateBuffer) \
    X(DestroyBuffer) \
    X(BindBufferMemory2) \
    X(GetBufferMemoryRequirements2) \
    X(CreateImage) \
    X(DestroyImage) \
    X(BindImageMemory2) \
    X(GetImageMemoryRequirements2) \
    X(GetImageSubresourceLayout) \
    X(MapMemory) \
    X(UnmapMemory) \
    X(GetMemoryWin32HandleKHR)

typedef struct A650D11RetiredVk {
    struct A650D11RetiredVk *next;
    VkImage                  vk_image;
    VkDeviceMemory           vk_memory;
    UINT64                   fence_value;
} A650D11RetiredVk;

#define A650_BLIT_VIEW_CACHE_SIZE 4u

typedef struct A650BlitSrvCacheEntry {
    ID3D11Resource           *pResource;
    DXGI_FORMAT               format;
    UINT                      mip;
    UINT                      array_slice;
    UINT                      is_array;
    ID3D11ShaderResourceView *srv;
} A650BlitSrvCacheEntry;

typedef struct A650BlitRtvCacheEntry {
    ID3D11Resource         *pResource;
    DXGI_FORMAT             format;
    UINT                    mip;
    UINT                    array_slice;
    UINT                    is_array;
    ID3D11RenderTargetView *rtv;
} A650BlitRtvCacheEntry;

typedef struct A650D11Device {
    /* MUST be at offset 0 so triton's (PTRITON_DEVICE)hDevice.pDrvPrivate works! */
    TRITON_DEVICE           base;
    DXGI_DDI_BASE_CALLBACKS *dxgi_callbacks;
    IDXGIAdapter            *dxvk_adapter;

    /* Optional DXVK GPU Video Processor COM interfaces (queried from pDev1/pCtx1) */
    ID3D11VideoDevice       *pVideoDev;
    ID3D11VideoContext      *pVideoCtx;
    ID3D11VideoContext1     *pVideoCtx1;
    ID3D11PixelShader       *pBlitPSRot;
    volatile LONG            has_shared_resources;

    /* Per-device deferred retirement queue for external VkImage/VkDeviceMemory
     * keyed by base.pPresentFence timeline values (zero CPU-idle stalls on DestroyResource). */
    CRITICAL_SECTION         retire_lock;
    BOOL                     retire_lock_init;
    A650D11RetiredVk        *retired_head;
    A650D11RetiredVk        *retired_tail;
    UINT                     retired_count;

    /* Track distinct primary allocations presented on this device so multi-buffer
     * flip chains that alternate primary handles directly (e.g. DWM's 3-buffer
     * Present1/PresentMPO chain without RotateResourceIdentities) still enable
     * bounded CPU/GPU run-ahead pacing instead of stalling to idle every frame. */
    D3DKMT_HANDLE            recent_primary_allocs[4];
    UINT                     recent_primary_count;

    /* Dedicated presentation fence ring (protected by presentLock) so asynchronous
     * external-resource retirement signals on base.pPresentFence never collapse
     * bounded CPU/GPU run-ahead pacing during texture churn. */
    UINT64                   paced_present_values[4];
    UINT                     paced_present_count;
    UINT                     paced_present_cursor;

    /* Bounded per-device SRV/RTV cache for DXGI shader Blt1 stretch/convert passes
     * (protected by presentLock, evicted on DestroyResource and DestroyDevice). */
    A650BlitSrvCacheEntry    blit_srv_cache[A650_BLIT_VIEW_CACHE_SIZE];
    UINT                     blit_srv_cursor;
    A650BlitRtvCacheEntry    blit_rtv_cache[A650_BLIT_VIEW_CACHE_SIZE];
    UINT                     blit_rtv_cursor;

    /* WDDM 2.0+ paging queue sync object for MakeResident E_PENDING waits */
    D3DKMT_HANDLE            hPagingSyncObj;

    /* Turnip Vulkan WSI zero-copy Present-Only shell mode (zero DXVK, zero 2nd Turnip ASID) */
    BOOL                     wsi_shell_mode;
    A650WsiShellHook        *wsi_shell;

    /* Active DXVA AV1 decoders on this device (for 1-frame deferred exact refresh_frame_flags flush) */
    void                    *av1_decoders[16];
    UINT                     av1_decoder_count;

    /* ELISH-PAD5PRO Phase 4: Live sync counter for opened KMD GDISURFACE ('ESTD') allocations */
    volatile LONG            estd_gdi_count;
    ULONGLONG                estd_present_seq;

    /* Pinned Turnip Vulkan handles shared with DXVK */
    VkInstance               vk_inst;
    VkPhysicalDevice         vk_phys;
    VkDevice                 vk_dev;
#define X(name) PFN_vk##name vk_##name;
    A650_VK_INSTANCE_FUNCS
    A650_VK_DEVICE_FUNCS
#undef X

    /* ELISH-PAD5PRO GPU-direct MDP double/triple-buffered scanout (zero CPU rotation copy) */
    struct A650D11Resource  *elish_fb_res[3];
    uint32_t                 elish_fb_tok[3];
    int                      elish_fb_state; /* 0=uninit, 1=ready, -1=fallback CPU */
    BOOL                     elish_fb_double;
    UINT                     elish_fb_count; /* 1, 2, or 3 */
    UINT                     elish_fb_front;
    UINT                     elish_fb_w;
    UINT                     elish_fb_h;
    UINT                     elish_fb_rot;
    UINT                     elish_fb_last_src_w;
    UINT                     elish_fb_last_src_h;
    UINT                     elish_fb_frame_cnt;
    UINT                     elish_fb_retry_log; /* first "EFBQ not ready" warning only */
    /* f681 (2026-12-21): zero-copy scanout.  Resources that are created as
     * D3D10_DDI_BIND_PRESENT and match the framebuffer geometry 1:1 are handed the
     * framebuffer's own VkImage, so the compositor renders straight into the buffer
     * the DPU scans out - no full-screen copy per frame.  elish_fb_zc_used counts the
     * resources that currently hold a slot (never more than elish_fb_count). */
    UINT                     elish_fb_zc_used;
    UINT                     elish_fb_zc_next;
    /* Lightweight perf counters (logged every 120 frames) */
    UINT                     elish_perf_frames;
    UINT64                   elish_perf_blit_us;
    UINT64                   elish_perf_sync_us;
    UINT64                   elish_perf_flip_us;
    UINT64                   elish_perf_estd_us;
    UINT                     elish_perf_estd_calls;
    UINT64                   elish_perf_t0_qpc;        /* QPC at PERF window start */
    UINT64                   elish_perf_estd_lock_us;  /* Lock2 + Unlock2 */
    UINT64                   elish_perf_estd_scan_us;  /* memcmp / shadow update */
    UINT64                   elish_perf_estd_up_us;    /* UpdateSubresource */
    UINT64                   elish_perf_estd_bytes;    /* surface bytes scanned in window */
    volatile LONG            elish_estd_zc_count;
    /* Async double-buffered MDP flip thread (eliminates synchronous run_ahead=0 stall in DWM) */
    HANDLE                   elish_flip_thread;
    HANDLE                   elish_flip_kick_ev;
    HANDLE                   elish_flip_done_ev;
    HANDLE                   elish_flip_fence_ev;
    volatile LONG            elish_flip_stop;
    UINT64                   elish_flip_pending_fence;
    UINT                     elish_flip_pending_buf;
} A650D11Device;

typedef struct A650D11Resource {
    /* MUST be at offset 0 so triton's (PTRITON_RESOURCE)hResource.pDrvPrivate works! */
    TRITON_RESOURCE base;
    VkDeviceMemory  vk_memory;
    VkImage         vk_image;
    uint32_t        gem_bo;
    uint32_t        wsi_slot;
    BOOL            needs_scanout_wait;
    BOOL            owns_km_alloc;
    BOOL            is_optimal_shared;
    BOOL            is_resident;
    BOOL            is_estd_gdi;
    UINT            estd_pitch;
    ULONGLONG       estd_last_sync_frame;
    void           *estd_shadow;
    size_t          estd_shadow_size;
    UINT            estd_quiet;       /* consecutive full scans with no change (0..32) */
    UINT            estd_probe_row;   /* next row block to probe while the surface is stable */
    void           *gop_mapped;
    UINT            gop_pitch;
    VkDeviceSize    gop_offset;
    /* f681 (2026-12-21): zero-copy scanout.  fb_slot >= 0 means this resource IS the
     * framebuffer buffer with that index (vk_image / vk_memory are borrowed from
     * device->elish_fb_res[fb_slot] and must not be destroyed with the resource). */
    INT             fb_slot;
    BOOL            fb_borrowed;
    /* f681: the normal image/memory that was created for this resource.  When the
     * resource is bound to the framebuffer those are replaced by the framebuffer's own
     * handles, so the originals are kept here and released with the resource. */
    VkImage         zc_spare_image;
    VkDeviceMemory  zc_spare_memory;
} A650D11Resource;

/* Turnip Vulkan WSI Present-Only shell TLS registration (exported undecorated __cdecl) */
void __cdecl A650D11SetWsiShell(A650WsiShellHook *hook);
A650WsiShellHook *a650_get_tls_wsi_shell(void);

/* Adapter / Device entrypoints */
void    APIENTRY tritonCheckFormatSupport(D3D10DDI_HDEVICE hDevice, DXGI_FORMAT Format, UINT *pOut);
void    APIENTRY tritonCheckMultisampleQualityLevels(D3D10DDI_HDEVICE hDevice, DXGI_FORMAT Format, UINT SampleCount, UINT *pNumQualityLevels);
void    APIENTRY tritonCheckMultisampleQualityLevels_1_3(D3D10DDI_HDEVICE hDevice, DXGI_FORMAT Format, UINT SampleCount, UINT Flags, UINT *pNumQualityLevels);
SIZE_T  APIENTRY a650_calc_device_size(D3D10DDI_HADAPTER hAdapter, const D3D10DDIARG_CALCPRIVATEDEVICESIZE *pArgs);
HRESULT APIENTRY a650_create_device(D3D10DDI_HADAPTER hAdapter, D3D10DDIARG_CREATEDEVICE *pArgs);
VOID    APIENTRY a650_destroy_device(D3D10DDI_HDEVICE hDevice);
VOID    APIENTRY a650_check_format_support(D3D10DDI_HDEVICE hDevice, DXGI_FORMAT Format, UINT *pOut);
VOID    APIENTRY a650_check_direct_flip_support(D3D10DDI_HDEVICE hDev, D3D10DDI_HRESOURCE hRes, D3D10DDI_HRESOURCE hRes2, UINT flags, BOOL *pSupported);

/* Video SubObject + AV1 deferred flush helpers */
void a650_video_flush_av1_for_resource(
    A650D11Device *dev, const A650D11Resource *res, UINT first_slice, UINT slice_count);

/* WDDM 2.0+ explicit residency helpers */
HRESULT a650_make_resident(A650D11Device *device, D3DKMT_HANDLE hAlloc);
void    a650_evict(A650D11Device *device, D3DKMT_HANDLE hAlloc);

/* f681 (2026-12-21): framebuffer mirror + zero-copy helpers (a650_dxgi.c) */
BOOL elish_fb_gpu_init(A650D11Device *device);
/* Hand `res` one of the framebuffer's own VkImages when it is a presentable surface
 * whose geometry matches the panel 1:1.  Returns TRUE when the resource now lives
 * inside the framebuffer (no per-frame copy). */
BOOL a650_elish_fb_zc_bind(A650D11Device *device, A650D11Resource *res,
                           UINT width, UINT height, UINT format);

/* Resource entrypoints */
HRESULT a650_create_or_import_vk_image(
    A650D11Device *device,
    const D3D11_TEXTURE2D_DESC1 *desc,
    VkImageTiling tiling,
    const void *image_pnext,
    uint32_t import_bo,
    VkDeviceMemory *out_memory,
    VkImage *out_image,
    uint32_t *out_gem_bo,
    uint64_t *out_alloc_size);
void    a650_elish_fb_cleanup(A650D11Device *device);
void    a650_sync_estd_gdi_resource(A650D11Device *dev, A650D11Resource *res);
void    a650_reap_retired_vk(A650D11Device *device, BOOL force_drain);
SIZE_T  APIENTRY a650_calc_resource_size(D3D10DDI_HDEVICE hDevice, const D3D11DDIARG_CREATERESOURCE *pArgs);
SIZE_T  APIENTRY a650_calc_opened_resource_size(D3D10DDI_HDEVICE hDevice, const D3D10DDIARG_OPENRESOURCE *pArgs);
VOID    APIENTRY a650_create_resource(D3D10DDI_HDEVICE hDevice, const D3D11DDIARG_CREATERESOURCE *pArgs, D3D10DDI_HRESOURCE hResource, D3D10DDI_HRTRESOURCE hRTResource);
VOID    APIENTRY a650_open_resource(D3D10DDI_HDEVICE hDevice, const D3D10DDIARG_OPENRESOURCE *pArgs, D3D10DDI_HRESOURCE hResource, D3D10DDI_HRTRESOURCE hRTResource);
VOID    APIENTRY a650_destroy_resource(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hResource);

/* DXGI entrypoints */
void    a650_dxgi_evict_resource_cache(A650D11Device *device, ID3D11Resource *pResource, D3DKMT_HANDLE hKMAllocation);
void    a650_dxgi_clear_blit_view_cache_locked(A650D11Device *device);
void    a650_wait_scanout_idle(A650D11Device *device, uint32_t gem_bo, uint32_t timeout_ms);
HRESULT a650_sync_gpu_paced(A650D11Device *device, UINT run_ahead);
HRESULT a650_sync_gpu_done(A650D11Device *device);
HRESULT APIENTRY a650_dxgi_present(DXGI_DDI_ARG_PRESENT *pArgs);
HRESULT APIENTRY a650_dxgi_present1(DXGI_DDI_ARG_PRESENT1 *pArgs);
HRESULT APIENTRY a650_dxgi_get_gamma_caps(DXGI_DDI_ARG_GET_GAMMA_CONTROL_CAPS *pArgs);
HRESULT APIENTRY a650_dxgi_set_display_mode(DXGI_DDI_ARG_SETDISPLAYMODE *pArgs);
HRESULT APIENTRY a650_dxgi_set_resource_priority(DXGI_DDI_ARG_SETRESOURCEPRIORITY *pArgs);
HRESULT APIENTRY a650_dxgi_query_resource_residency(DXGI_DDI_ARG_QUERYRESOURCERESIDENCY *pArgs);
HRESULT APIENTRY a650_dxgi_rotate_resource_identities(DXGI_DDI_ARG_ROTATE_RESOURCE_IDENTITIES *pArgs);
HRESULT APIENTRY a650_dxgi_blt(DXGI_DDI_ARG_BLT *pArgs);
HRESULT APIENTRY a650_dxgi_resolve_shared_resource(DXGI_DDI_ARG_RESOLVESHAREDRESOURCE *pArgs);
HRESULT APIENTRY a650_dxgi_blt1(DXGI_DDI_ARG_BLT1 *pArgs);
HRESULT APIENTRY a650_dxgi_offer_resources(DXGI_DDI_ARG_OFFERRESOURCES *pArgs);
HRESULT APIENTRY a650_dxgi_offer_resources1(DXGI_DDI_ARG_OFFERRESOURCES1 *pArgs);
HRESULT APIENTRY a650_dxgi_reclaim_resources(DXGI_DDI_ARG_RECLAIMRESOURCES *pArgs);
HRESULT APIENTRY a650_dxgi_reclaim_resources1(DXGI_DDI_ARG_RECLAIMRESOURCES1 *pArgs);
HRESULT APIENTRY a650_dxgi_check_present_duration_support(DXGI_DDI_ARG_CHECKPRESENTDURATIONSUPPORT *pArgs);
HRESULT APIENTRY a650_dxgi_trim_residency_set(DXGI_DDI_ARG_TRIMRESIDENCYSET *pArgs);
HRESULT APIENTRY a650_dxgi_check_mpo_colorspace_support(DXGI_DDI_ARG_CHECKMULTIPLANEOVERLAYCOLORSPACESUPPORT *pArgs);
HRESULT APIENTRY a650_dxgi_get_mpo_caps(DXGI_DDI_ARG_GETMULTIPLANEOVERLAYCAPS *pArgs);
HRESULT APIENTRY a650_dxgi_get_mpo_group_caps(DXGI_DDI_ARG_GETMULTIPLANEOVERLAYGROUPCAPS *pArgs);
HRESULT APIENTRY a650_dxgi_get_mpo_filter_range(void *pArgs);
HRESULT APIENTRY a650_dxgi_check_mpo_support(DXGI_DDI_ARG_CHECKMULTIPLANEOVERLAYSUPPORT *pArgs);
HRESULT APIENTRY a650_dxgi_present_mpo(DXGI_DDI_ARG_PRESENTMULTIPLANEOVERLAY *pArgs);
HRESULT APIENTRY a650_dxgi_present_mpo1(DXGI_DDI_ARG_PRESENTMULTIPLANEOVERLAY1 *pArgs);

/* D3D11.1 Video SubObject hook */
HRESULT APIENTRY a650_d11_retrieve_sub_object(
    D3D10DDI_HDEVICE hDevice,
    UINT32 SubDeviceID,
    SIZE_T ParamSize,
    void *pParams,
    SIZE_T OutputParamSize,
    void *pOutputParamsBuffer);

#ifdef __cplusplus
}
#endif

#endif /* A650_D11_COMMON_H */
