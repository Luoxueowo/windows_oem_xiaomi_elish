/*
 * test_phase1_device.c - Elish A650 GPU v2 Phase 1 On-Device WDDM Escape Probe
 *
 * Strictly read-only / non-destructive user-mode probe for ARM64 Windows 11.
 * Enumerates WDDM adapters via gdi32!D3DKMTEnumAdapters2, locates the adapter
 * speaking TOPAZGPU_ESC_MAGIC ('TGPU'), and verifies all Phase 1 KMD ABI
 * endpoints (VERSION, GET_PARAM A650 constants, GET_CAP, GEM BO lifecycle,
 * SubmitQueue, drm_syncobj, WAIT_SCANOUT_IDLE_V2) with zero leaked objects.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../wddm/elish_escape.h"
#include "../wddm/msm_drm_k.h"

typedef LONG NTSTATUS;
typedef UINT D3DKMT_HANDLE;

typedef struct _D3DKMT_ADAPTERINFO {
    D3DKMT_HANDLE hAdapter;
    LUID          AdapterLuid;
    ULONG         NumOfSources;
    BOOL          bPrecisePresentRegionsPreferred;
} D3DKMT_ADAPTERINFO;

typedef struct _D3DKMT_ENUMADAPTERS2 {
    ULONG               NumAdapters;
    D3DKMT_ADAPTERINFO *pAdapters;
} D3DKMT_ENUMADAPTERS2;

typedef enum _D3DKMT_ESCAPETYPE {
    D3DKMT_ESCAPE_DRIVERPRIVATE = 0
} D3DKMT_ESCAPETYPE;

typedef struct _D3DDDI_ESCAPEFLAGS {
    union {
        struct {
            UINT HardwareAccess : 1;
            UINT DeviceStatusQuery : 1;
            UINT ChangeFrameLatency : 1;
            UINT NoAdapterSynchronization : 1;
            UINT Reserved : 28;
        };
        UINT Value;
    };
} D3DDDI_ESCAPEFLAGS;

typedef struct _D3DKMT_ESCAPE {
    D3DKMT_HANDLE      hAdapter;
    D3DKMT_HANDLE      hDevice;
    D3DKMT_ESCAPETYPE  Type;
    D3DDDI_ESCAPEFLAGS Flags;
    VOID              *pPrivateDriverData;
    UINT               PrivateDriverDataSize;
    D3DKMT_HANDLE      hContext;
} D3DKMT_ESCAPE;

typedef struct _D3DKMT_CLOSEADAPTER {
    D3DKMT_HANDLE hAdapter;
} D3DKMT_CLOSEADAPTER;

typedef NTSTATUS (APIENTRY *PFN_D3DKMTEnumAdapters2)(D3DKMT_ENUMADAPTERS2 *);
typedef NTSTATUS (APIENTRY *PFN_D3DKMTEscape)(const D3DKMT_ESCAPE *);
typedef NTSTATUS (APIENTRY *PFN_D3DKMTCloseAdapter)(const D3DKMT_CLOSEADAPTER *);

static PFN_D3DKMTEnumAdapters2 pEnumAdapters2 = NULL;
static PFN_D3DKMTEscape        pEscape        = NULL;
static PFN_D3DKMTCloseAdapter  pCloseAdapter  = NULL;

static int send_escape(D3DKMT_HANDLE hAdapter, unsigned nr, void *payload, unsigned sz, NTSTATUS *out_st) {
    struct topazgpu_escape esc;
    D3DKMT_ESCAPE req;
    NTSTATUS st;

    memset(&esc, 0, sizeof(esc));
    esc.magic = TOPAZGPU_ESC_MAGIC;
    esc.nr    = nr;
    esc.size  = sz;
    esc.ret   = -999;
    if (payload && sz > 0 && sz <= TOPAZGPU_ESC_MAX_DATA) {
        memcpy(esc.data, payload, sz);
    }

    memset(&req, 0, sizeof(req));
    req.hAdapter              = hAdapter;
    req.Type                  = D3DKMT_ESCAPE_DRIVERPRIVATE;
    req.pPrivateDriverData    = &esc;
    req.PrivateDriverDataSize = (UINT)sizeof(esc);

    st = pEscape(&req);
    if (out_st) *out_st = st;
    if (st != 0) {
        return -1000;
    }
    if (payload && sz > 0 && sz <= TOPAZGPU_ESC_MAX_DATA) {
        memcpy(payload, esc.data, sz);
    }
    return esc.ret;
}

static int check_param(D3DKMT_HANDLE hAdapter, const char *label, __u32 param, __u64 expected, int exact) {
    struct drm_msm_param p;
    NTSTATUS st = 0;
    int r;
    memset(&p, 0, sizeof(p));
    p.pipe  = MSM_PIPE_3D0;
    p.param = param;
    r = send_escape(hAdapter, DRM_COMMAND_BASE + DRM_MSM_GET_PARAM, &p, (unsigned)sizeof(p), &st);
    if (r != 0) {
        printf("  [FAIL] %-20s -> nt=0x%08lX ret=%d\n", label, (unsigned long)st, r);
        return 1;
    }
    if (exact && p.value != expected) {
        printf("  [FAIL] %-20s -> got 0x%llX (expected 0x%llX)\n",
               label, (unsigned long long)p.value, (unsigned long long)expected);
        return 1;
    }
    if (!exact && p.value == 0) {
        printf("  [FAIL] %-20s -> got 0 (expected >0)\n", label);
        return 1;
    }
    printf("  [PASS] %-20s = 0x%llX (%llu)\n",
           label, (unsigned long long)p.value, (unsigned long long)p.value);
    return 0;
}

int main(void) {
    HMODULE gdi = LoadLibraryA("gdi32.dll");
    D3DKMT_ENUMADAPTERS2 ea;
    D3DKMT_ADAPTERINFO *infos = NULL;
    D3DKMT_HANDLE target = 0;
    NTSTATUS st;
    ULONG i;
    int fails = 0;

    if (!gdi) {
        printf("[ERROR] Failed to load gdi32.dll\n");
        return 2;
    }
    pEnumAdapters2 = (PFN_D3DKMTEnumAdapters2)GetProcAddress(gdi, "D3DKMTEnumAdapters2");
    pEscape        = (PFN_D3DKMTEscape)GetProcAddress(gdi, "D3DKMTEscape");
    pCloseAdapter  = (PFN_D3DKMTCloseAdapter)GetProcAddress(gdi, "D3DKMTCloseAdapter");
    if (!pEnumAdapters2 || !pEscape || !pCloseAdapter) {
        printf("[ERROR] Missing D3DKMT exports in gdi32.dll\n");
        return 2;
    }

    memset(&ea, 0, sizeof(ea));
    st = pEnumAdapters2(&ea);
    if (st != 0 || ea.NumAdapters == 0) {
        printf("[ERROR] D3DKMTEnumAdapters2 count failed: nt=0x%08lX count=%lu\n",
               (unsigned long)st, (unsigned long)ea.NumAdapters);
        return 2;
    }

    infos = (D3DKMT_ADAPTERINFO *)calloc(ea.NumAdapters, sizeof(D3DKMT_ADAPTERINFO));
    ea.pAdapters = infos;
    st = pEnumAdapters2(&ea);
    if (st != 0) {
        printf("[ERROR] D3DKMTEnumAdapters2 list failed: nt=0x%08lX\n", (unsigned long)st);
        free(infos);
        return 2;
    }

    printf("=== Elish A650 GPU v2 Phase 1 On-Device Probe ===\n");
    printf("Found %lu WDDM adapter(s):\n", (unsigned long)ea.NumAdapters);

    for (i = 0; i < ea.NumAdapters; i++) {
        struct topazgpu_version ver;
        NTSTATUS est = 0;
        int r;
        memset(&ver, 0, sizeof(ver));
        r = send_escape(infos[i].hAdapter, TOPAZGPU_NR_VERSION, &ver, (unsigned)sizeof(ver), &est);
        ver.name[sizeof(ver.name) - 1] = '\0';
        printf("  Adapter[%lu] LUID=%08lX:%08lX sources=%lu -> TOPAZGPU_NR_VERSION nt=0x%08lX ret=%d",
               (unsigned long)i,
               (unsigned long)infos[i].AdapterLuid.HighPart,
               (unsigned long)infos[i].AdapterLuid.LowPart,
               (unsigned long)infos[i].NumOfSources,
               (unsigned long)est, r);
        if (r == 0) {
            printf(" ver=%d.%d.%d name=\"%s\" <-- MATCH\n", ver.major, ver.minor, ver.patch, ver.name);
            if (!target) target = infos[i].hAdapter;
        } else {
            printf("\n");
        }
    }

    if (!target) {
        printf("\n[FAIL] No adapter responded to TOPAZGPU_ESC_MAGIC (elishrgpu.sys not active).\n");
        for (i = 0; i < ea.NumAdapters; i++) {
            D3DKMT_CLOSEADAPTER ca = { infos[i].hAdapter };
            pCloseAdapter(&ca);
        }
        free(infos);
        return 1;
    }

    printf("\n[1] Checking A650 Hardware Parameters (DRM_MSM_GET_PARAM):\n");
    fails += check_param(target, "GPU_ID",           MSM_PARAM_GPU_ID,           ELISH_A650_GPU_ID,           1);
    fails += check_param(target, "CHIP_ID",          MSM_PARAM_CHIP_ID,          ELISH_A650_CHIP_ID,          1);
    fails += check_param(target, "GMEM_SIZE",        MSM_PARAM_GMEM_SIZE,        ELISH_A650_GMEM_SIZE,        1);
    fails += check_param(target, "GMEM_BASE",        MSM_PARAM_GMEM_BASE,        ELISH_A650_GMEM_BASE,        1);
    fails += check_param(target, "MAX_FREQ",         MSM_PARAM_MAX_FREQ,         ELISH_A650_MAX_FREQ,         1);
    fails += check_param(target, "HIGHEST_BANK_BIT", MSM_PARAM_HIGHEST_BANK_BIT, ELISH_A650_HIGHEST_BANK_BIT, 1);
    fails += check_param(target, "UBWC_SWIZZLE",     MSM_PARAM_UBWC_SWIZZLE,     ELISH_A650_UBWC_SWIZZLE,     1);
    fails += check_param(target, "MACROTILE_MODE",   MSM_PARAM_MACROTILE_MODE,   ELISH_A650_MACROTILE_MODE,   1);
    fails += check_param(target, "VA_START",         MSM_PARAM_VA_START,         ELISH_A650_VA_START,         1);
    fails += check_param(target, "VA_SIZE",          MSM_PARAM_VA_SIZE,          ELISH_A650_VA_SIZE,          1);
    fails += check_param(target, "TIMESTAMP",        MSM_PARAM_TIMESTAMP,        0,                         0);

    printf("\n[2] Checking DRM Capabilities (TOPAZGPU_NR_GET_CAP):\n");
    {
        struct drm_get_cap caps[3] = {
            { DRM_CAP_PRIME, 0 },
            { DRM_CAP_SYNCOBJ, 0 },
            { DRM_CAP_SYNCOBJ_TIMELINE, 0 }
        };
        const char *names[3] = { "DRM_CAP_PRIME", "DRM_CAP_SYNCOBJ", "DRM_CAP_SYNCOBJ_TIMELINE" };
        __u64 exp[3] = { 3ull, 1ull, 1ull };
        int k;
        for (k = 0; k < 3; k++) {
            int r = send_escape(target, TOPAZGPU_NR_GET_CAP, &caps[k], (unsigned)sizeof(caps[k]), NULL);
            if (r == 0 && caps[k].value == exp[k]) {
                printf("  [PASS] %-24s = %llu\n", names[k], (unsigned long long)caps[k].value);
            } else {
                printf("  [FAIL] %-24s ret=%d val=%llu\n", names[k], r, (unsigned long long)caps[k].value);
                fails++;
            }
        }
    }

    printf("\n[3] Checking GEM BO Lifecycle (NEW/INFO/BY_IOVA/FLINK/OPEN/STATS/CLOSE):\n");
    {
        struct drm_msm_gem_new gn = { 10000ull, MSM_BO_WC, 0 };
        struct drm_msm_gem_info gi;
        struct topazgpu_gem_by_iova gbi;
        struct drm_gem_flink fl;
        struct drm_gem_open go;
        struct drm_gem_close gc;
        struct topazgpu_mem_stats ms0, ms1, ms2;
        int r;

        memset(&ms0, 0, sizeof(ms0));
        send_escape(target, TOPAZGPU_NR_GET_MEM_STATS, &ms0, (unsigned)sizeof(ms0), NULL);

        r = send_escape(target, DRM_COMMAND_BASE + DRM_MSM_GEM_NEW, &gn, (unsigned)sizeof(gn), NULL);
        if (r != 0 || gn.handle == 0) {
            printf("  [FAIL] GEM_NEW ret=%d handle=%u\n", r, gn.handle);
            fails++;
        } else {
            printf("  [PASS] GEM_NEW handle=%u\n", gn.handle);

            memset(&gi, 0, sizeof(gi));
            gi.handle = gn.handle;
            gi.info   = MSM_INFO_GET_IOVA;
            r = send_escape(target, DRM_COMMAND_BASE + DRM_MSM_GEM_INFO, &gi, (unsigned)sizeof(gi), NULL);
            if (r != 0 || gi.value < ELISH_A650_VA_START) {
                printf("  [FAIL] GEM_INFO(GET_IOVA) ret=%d iova=0x%llX\n", r, (unsigned long long)gi.value);
                fails++;
            } else {
                printf("  [PASS] GEM_INFO(GET_IOVA) iova=0x%llX\n", (unsigned long long)gi.value);
            }

            memset(&gbi, 0, sizeof(gbi));
            gbi.iova = gi.value + 512ull;
            r = send_escape(target, TOPAZGPU_NR_GEM_BY_IOVA, &gbi, (unsigned)sizeof(gbi), NULL);
            if (r != 0 || gbi.handle != gn.handle || gbi.offset != 512u) {
                printf("  [FAIL] GEM_BY_IOVA ret=%d h=%u off=%u\n", r, gbi.handle, gbi.offset);
                fails++;
            } else {
                printf("  [PASS] GEM_BY_IOVA handle=%u offset=%u\n", gbi.handle, gbi.offset);
            }

            memset(&fl, 0, sizeof(fl));
            fl.handle = gn.handle;
            r = send_escape(target, TOPAZGPU_NR_GEM_FLINK, &fl, (unsigned)sizeof(fl), NULL);
            memset(&go, 0, sizeof(go));
            go.name = fl.name;
            if (r == 0) r = send_escape(target, TOPAZGPU_NR_GEM_OPEN, &go, (unsigned)sizeof(go), NULL);
            if (r != 0 || go.handle != gn.handle || go.size != 12288ull) {
                printf("  [FAIL] GEM_FLINK/OPEN ret=%d name=%u h=%u size=%llu\n",
                       r, fl.name, go.handle, (unsigned long long)go.size);
                fails++;
            } else {
                printf("  [PASS] GEM_FLINK/OPEN name=%u handle=%u size=%llu\n",
                       fl.name, go.handle, (unsigned long long)go.size);
            }

            memset(&gc, 0, sizeof(gc));
            gc.handle = gn.handle;
            send_escape(target, TOPAZGPU_NR_GEM_CLOSE, &gc, (unsigned)sizeof(gc), NULL);
            memset(&ms1, 0, sizeof(ms1));
            send_escape(target, TOPAZGPU_NR_GET_MEM_STATS, &ms1, (unsigned)sizeof(ms1), NULL);
            send_escape(target, TOPAZGPU_NR_GEM_CLOSE, &gc, (unsigned)sizeof(gc), NULL);
            memset(&ms2, 0, sizeof(ms2));
            send_escape(target, TOPAZGPU_NR_GET_MEM_STATS, &ms2, (unsigned)sizeof(ms2), NULL);

            if (ms1.bo_count == ms0.bo_count + 1 && ms2.bo_count == ms0.bo_count) {
                printf("  [PASS] GEM_CLOSE refcount & MEM_STATS (%u -> %u -> %u)\n",
                       ms0.bo_count, ms1.bo_count, ms2.bo_count);
            } else {
                printf("  [FAIL] GEM_CLOSE refcount (%u -> %u -> %u)\n",
                       ms0.bo_count, ms1.bo_count, ms2.bo_count);
                fails++;
            }
        }
    }

    printf("\n[4] Checking SubmitQueue & Syncobj:\n");
    {
        struct drm_msm_submitqueue sq = { 0, 0, 0 };
        struct drm_syncobj_create s1 = { 0, DRM_SYNCOBJ_CREATE_SIGNALED };
        struct drm_syncobj_create s2 = { 0, 0 };
        struct drm_syncobj_handle sh = { 0, 0, 0, 0 };
        struct drm_syncobj_transfer tr = { 0, 0, 1, 5, 0, 0 };
        struct drm_syncobj_destroy sd = { 0, 0 };
        struct topazgpu_wait_scanout_idle_v2 wsi;
        int r1, r2;

        r1 = send_escape(target, DRM_COMMAND_BASE + DRM_MSM_SUBMITQUEUE_NEW, &sq, (unsigned)sizeof(sq), NULL);
        r2 = (r1 == 0) ? send_escape(target, DRM_COMMAND_BASE + DRM_MSM_SUBMITQUEUE_CLOSE, &sq.id, (unsigned)sizeof(sq.id), NULL) : -1;
        if (r1 == 0 && r2 == 0) {
            printf("  [PASS] SUBMITQUEUE_NEW/CLOSE id=%u\n", sq.id);
        } else {
            printf("  [FAIL] SUBMITQUEUE r1=%d r2=%d id=%u\n", r1, r2, sq.id);
            fails++;
        }

        r1 = send_escape(target, TOPAZGPU_NR_SYNCOBJ_CREATE, &s1, (unsigned)sizeof(s1), NULL);
        r2 = send_escape(target, TOPAZGPU_NR_SYNCOBJ_CREATE, &s2, (unsigned)sizeof(s2), NULL);
        if (r1 == 0 && r2 == 0) {
            sh.handle = s1.handle;
            r1 = send_escape(target, TOPAZGPU_NR_SYNCOBJ_HANDLE_TO_FD, &sh, (unsigned)sizeof(sh), NULL);
            sh.handle = 0;
            if (r1 == 0) r2 = send_escape(target, TOPAZGPU_NR_SYNCOBJ_FD_TO_HANDLE, &sh, (unsigned)sizeof(sh), NULL);
            tr.src_handle = s1.handle;
            tr.dst_handle = s2.handle;
            if (r1 == 0 && r2 == 0) {
                r1 = send_escape(target, TOPAZGPU_NR_SYNCOBJ_TRANSFER, &tr, (unsigned)sizeof(tr), NULL);
            }
            sd.handle = s1.handle;
            send_escape(target, TOPAZGPU_NR_SYNCOBJ_DESTROY, &sd, (unsigned)sizeof(sd), NULL);
            sd.handle = s2.handle;
            send_escape(target, TOPAZGPU_NR_SYNCOBJ_DESTROY, &sd, (unsigned)sizeof(sd), NULL);
            if (r1 == 0 && r2 == 0 && sh.handle == s1.handle) {
                printf("  [PASS] SYNCOBJ CREATE/H2FD/FD2H/TRANSFER/DESTROY (fd=%d)\n", sh.fd);
            } else {
                printf("  [FAIL] SYNCOBJ ops r1=%d r2=%d\n", r1, r2);
                fails++;
            }
        } else {
            printf("  [FAIL] SYNCOBJ_CREATE r1=%d r2=%d\n", r1, r2);
            fails++;
        }

        memset(&wsi, 0, sizeof(wsi));
        wsi.flags = TOPAZGPU_SCANOUT_F_POLL_ONLY;
        r1 = send_escape(target, TOPAZGPU_NR_WAIT_SCANOUT_IDLE_V2, &wsi, (unsigned)sizeof(wsi), NULL);
        if (r1 == 0) {
            printf("  [PASS] WAIT_SCANOUT_IDLE_V2 result=%u serial=%llu\n",
                   wsi.result, (unsigned long long)wsi.present_serial);
        } else {
            printf("  [FAIL] WAIT_SCANOUT_IDLE_V2 ret=%d\n", r1);
            fails++;
        }
    }

    for (i = 0; i < ea.NumAdapters; i++) {
        D3DKMT_CLOSEADAPTER ca = { infos[i].hAdapter };
        pCloseAdapter(&ca);
    }
    free(infos);

    if (fails == 0) {
        printf("\nPHASE 1 ON-DEVICE VERIFICATION PASSED!\n");
        return 0;
    } else {
        printf("\nPHASE 1 ON-DEVICE VERIFICATION FAILED (%d failure(s))!\n", fails);
        return 1;
    }
}
