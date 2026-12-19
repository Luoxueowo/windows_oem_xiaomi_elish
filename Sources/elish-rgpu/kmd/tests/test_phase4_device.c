/* test_phase4_device.c - Elish A650 GPU v2 Phase 4 On-Device KMD TOPAZGPU_ALLOC_MAGIC Probe */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "../wddm/elish_escape.h"
#include "../wddm/msm_drm_k.h"

typedef LONG NTSTATUS;
typedef UINT D3DKMT_HANDLE;

typedef struct _D3DKMT_ADAPTERINFO {
    D3DKMT_HANDLE hAdapter;
    LUID AdapterLuid;
    ULONG NumOfSources;
    BOOL bPrecisePresentRegionsPreferred;
} D3DKMT_ADAPTERINFO;

typedef struct _D3DKMT_ENUMADAPTERS {
    ULONG NumAdapters;
    D3DKMT_ADAPTERINFO Adapters[16];
} D3DKMT_ENUMADAPTERS;

typedef struct _D3DKMT_ESCAPE {
    D3DKMT_HANDLE hAdapter;
    D3DKMT_HANDLE hDevice;
    UINT Type;
    UINT Flags;
    VOID *pPrivateDriverData;
    UINT PrivateDriverDataSize;
    D3DKMT_HANDLE hContext;
} D3DKMT_ESCAPE;

typedef struct _D3DKMT_CREATEDEVICE {
    union {
        D3DKMT_HANDLE hAdapter;
        VOID *pAdapter;
    };
    UINT Flags;
    D3DKMT_HANDLE hDevice;
    VOID *pCommandBuffer;
    UINT CommandBufferSize;
    VOID *pAllocationList;
    UINT AllocationListSize;
    VOID *pPatchLocationList;
    UINT PatchLocationListSize;
} D3DKMT_CREATEDEVICE;

typedef struct _D3DKMT_DESTROYDEVICE {
    D3DKMT_HANDLE hDevice;
} D3DKMT_DESTROYDEVICE;

typedef struct _D3DDDI_ALLOCATIONINFO {
    D3DKMT_HANDLE hAllocation;
    const VOID *pSystemMem;
    VOID *pPrivateDriverData;
    UINT PrivateDriverDataSize;
    UINT VidPnSourceId;
    UINT Flags;
} D3DDDI_ALLOCATIONINFO;

typedef struct _D3DKMT_CREATEALLOCATION {
    D3DKMT_HANDLE hDevice;
    D3DKMT_HANDLE hResource;
    D3DKMT_HANDLE hGlobalShare;
    const VOID *pPrivateRuntimeData;
    UINT PrivateRuntimeDataSize;
    const VOID *pPrivateDriverData;
    UINT PrivateDriverDataSize;
    UINT NumAllocations;
    D3DDDI_ALLOCATIONINFO *pAllocationInfo;
    UINT Flags;
    HANDLE hPrivateRuntimeResourceHandle;
} D3DKMT_CREATEALLOCATION;

typedef struct _D3DKMT_DESTROYALLOCATION {
    D3DKMT_HANDLE hDevice;
    D3DKMT_HANDLE hResource;
    const D3DKMT_HANDLE *phAllocationList;
    UINT AllocationCount;
} D3DKMT_DESTROYALLOCATION;

typedef NTSTATUS (WINAPI *PFN_EnumAdapters)(D3DKMT_ENUMADAPTERS *);
typedef NTSTATUS (WINAPI *PFN_Escape)(const D3DKMT_ESCAPE *);
typedef NTSTATUS (WINAPI *PFN_CreateDevice)(D3DKMT_CREATEDEVICE *);
typedef NTSTATUS (WINAPI *PFN_DestroyDevice)(const D3DKMT_DESTROYDEVICE *);
typedef NTSTATUS (WINAPI *PFN_CreateAllocation)(D3DKMT_CREATEALLOCATION *);
typedef NTSTATUS (WINAPI *PFN_DestroyAllocation)(const D3DKMT_DESTROYALLOCATION *);

static PFN_Escape pfnEscape;

static int elish_esc(D3DKMT_HANDLE hAdapter, unsigned nr, void *payload, unsigned sz) {
    struct topazgpu_escape e;
    D3DKMT_ESCAPE req;
    memset(&e, 0, sizeof(e));
    e.magic = TOPAZGPU_ESC_MAGIC;
    e.nr = nr;
    e.size = sz;
    e.ret = -999;
    if (payload && sz) memcpy(e.data, payload, sz);
    memset(&req, 0, sizeof(req));
    req.hAdapter = hAdapter;
    req.Type = 0; /* D3DKMT_ESCAPE_DRIVERPRIVATE */
    req.pPrivateDriverData = &e;
    req.PrivateDriverDataSize = sizeof(e);
    NTSTATUS st = pfnEscape(&req);
    if (st != 0) return -1000;
    if (payload && sz) memcpy(payload, e.data, sz);
    return e.ret;
}

int main(void) {
    HMODULE gdi = LoadLibraryA("gdi32.dll");
    if (!gdi) { printf("[FAIL] LoadLibrary gdi32\n"); return 1; }
    PFN_EnumAdapters pfnEnum = (PFN_EnumAdapters)GetProcAddress(gdi, "D3DKMTEnumAdapters");
    pfnEscape = (PFN_Escape)GetProcAddress(gdi, "D3DKMTEscape");
    PFN_CreateDevice pfnCreateDev = (PFN_CreateDevice)GetProcAddress(gdi, "D3DKMTCreateDevice");
    PFN_DestroyDevice pfnDestroyDev = (PFN_DestroyDevice)GetProcAddress(gdi, "D3DKMTDestroyDevice");
    PFN_CreateAllocation pfnCreateAlloc = (PFN_CreateAllocation)GetProcAddress(gdi, "D3DKMTCreateAllocation");
    PFN_DestroyAllocation pfnDestroyAlloc = (PFN_DestroyAllocation)GetProcAddress(gdi, "D3DKMTDestroyAllocation");

    D3DKMT_ENUMADAPTERS ea;
    memset(&ea, 0, sizeof(ea));
    if (pfnEnum(&ea) != 0) { printf("[FAIL] D3DKMTEnumAdapters\n"); return 1; }

    D3DKMT_HANDLE hAd = 0;
    struct topazgpu_version ver;
    for (ULONG i = 0; i < ea.NumAdapters; i++) {
        memset(&ver, 0, sizeof(ver));
        if (elish_esc(ea.Adapters[i].hAdapter, TOPAZGPU_NR_VERSION, &ver, sizeof(ver)) == 0 &&
            strcmp(ver.name, "elish-a650") == 0) {
            hAd = ea.Adapters[i].hAdapter;
            break;
        }
    }
    if (!hAd) { printf("[FAIL] elish-a650 adapter not found\n"); return 1; }
    printf("=== Elish A650 GPU v2 Phase 4 On-Device Probe ===\n");
    printf("[PASS] KMD version = %d.%d.%d (%s)\n", ver.major, ver.minor, ver.patch, ver.name);
    if (ver.major != 2 || ver.minor != 0 || ver.patch < 2) {
        printf("[FAIL] Expected version >= 2.0.2 (build 0x0502)\n");
        return 1;
    }

    uint32_t hint = 1u;
    if (elish_esc(hAd, TOPAZGPU_NR_SCANOUT_HINT, &hint, sizeof(hint)) != 0) {
        printf("[FAIL] TOPAZGPU_NR_SCANOUT_HINT\n"); return 1;
    }
    struct topazgpu_wait_scanout_idle wsi = { 1u, 16u };
    if (elish_esc(hAd, TOPAZGPU_NR_WAIT_SCANOUT_IDLE, &wsi, sizeof(wsi)) != 0) {
        printf("[FAIL] TOPAZGPU_NR_WAIT_SCANOUT_IDLE\n"); return 1;
    }
    printf("[PASS] TOPAZGPU_NR_SCANOUT_HINT & WAIT_SCANOUT_IDLE\n");

    D3DKMT_CREATEDEVICE cd;
    memset(&cd, 0, sizeof(cd));
    cd.hAdapter = hAd;
    NTSTATUS st = pfnCreateDev(&cd);
    if (st != 0 || !cd.hDevice) {
        printf("[FAIL] D3DKMTCreateDevice st=0x%08lx\n", (unsigned long)st);
        return 1;
    }
    printf("[PASS] D3DKMTCreateDevice hDevice=0x%x\n", cd.hDevice);

    /* Test A: TOPAZGPU_ALLOC_MAGIC UMD shared texture (compact VidMm shell) */
    struct topazgpu_alloc ta;
    memset(&ta, 0, sizeof(ta));
    ta.magic = TOPAZGPU_ALLOC_MAGIC;
    ta.kind = TOPAZGPU_ALLOC_UMD;
    ta.width = 1280; ta.height = 720; ta.pitch = 5120; ta.format = 21;
    ta.bo = 1; ta.size = 1280u * 720u * 4u;
    D3DDDI_ALLOCATIONINFO ai;
    memset(&ai, 0, sizeof(ai));
    ai.pPrivateDriverData = &ta;
    ai.PrivateDriverDataSize = sizeof(ta);
    D3DKMT_CREATEALLOCATION ca;
    memset(&ca, 0, sizeof(ca));
    ca.hDevice = cd.hDevice;
    ca.NumAllocations = 1;
    ca.pAllocationInfo = &ai;
    st = pfnCreateAlloc(&ca);
    if (st != 0 || !ai.hAllocation) {
        printf("[FAIL] Test A TOPAZGPU_ALLOC_UMD st=0x%08lx\n", (unsigned long)st);
        return 1;
    }
    printf("[PASS] Test A TOPAZGPU_ALLOC_UMD shared texture hAlloc=0x%x\n", ai.hAllocation);
    D3DKMT_DESTROYALLOCATION da = { cd.hDevice, 0, &ai.hAllocation, 1 };
    pfnDestroyAlloc(&da);

    /* Test B: TOPAZGPU_ALLOC_MAGIC PRIMARY + rotation=2 */
    ta.width = 2560; ta.height = 1600; ta.pitch = 10240; ta.size = 2560u * 1600u * 4u;
    ta.flags = TOPAZGPU_ALLOC_F_PRIMARY | (2u << TOPAZGPU_ALLOC_ROT_SHIFT);
    memset(&ai, 0, sizeof(ai));
    ai.pPrivateDriverData = &ta;
    ai.PrivateDriverDataSize = sizeof(ta);
    memset(&ca, 0, sizeof(ca));
    ca.hDevice = cd.hDevice;
    ca.NumAllocations = 1;
    ca.pAllocationInfo = &ai;
    st = pfnCreateAlloc(&ca);
    if (st != 0 || !ai.hAllocation) {
        printf("[FAIL] Test B TOPAZGPU_ALLOC_F_PRIMARY st=0x%08lx\n", (unsigned long)st);
        return 1;
    }
    printf("[PASS] Test B TOPAZGPU_ALLOC_F_PRIMARY (2560x1600 rot=2) hAlloc=0x%x\n", ai.hAllocation);
    da.phAllocationList = &ai.hAllocation;
    pfnDestroyAlloc(&da);

    /* Test C: Overflow rejected */
    ta.size = 0x30000000u;
    memset(&ai, 0, sizeof(ai));
    ai.pPrivateDriverData = &ta;
    ai.PrivateDriverDataSize = sizeof(ta);
    memset(&ca, 0, sizeof(ca));
    ca.hDevice = cd.hDevice;
    ca.NumAllocations = 1;
    ca.pAllocationInfo = &ai;
    st = pfnCreateAlloc(&ca);
    if (st == 0) {
        printf("[FAIL] Test C overflow should have been rejected!\n");
        return 1;
    }
    printf("[PASS] Test C overflow rejected st=0x%08lx\n", (unsigned long)st);

    /* Test D: Legacy v1 raw ULONG64 size allocation still works */
    uint64_t v1_sz = 65536ull;
    memset(&ai, 0, sizeof(ai));
    ai.pPrivateDriverData = &v1_sz;
    ai.PrivateDriverDataSize = sizeof(v1_sz);
    memset(&ca, 0, sizeof(ca));
    ca.hDevice = cd.hDevice;
    ca.NumAllocations = 1;
    ca.pAllocationInfo = &ai;
    st = pfnCreateAlloc(&ca);
    if (st != 0 || !ai.hAllocation) {
        printf("[FAIL] Test D legacy v1 allocation st=0x%08lx\n", (unsigned long)st);
        return 1;
    }
    printf("[PASS] Test D legacy v1 ULONG64 allocation hAlloc=0x%x\n", ai.hAllocation);
    da.phAllocationList = &ai.hAllocation;
    pfnDestroyAlloc(&da);

    D3DKMT_DESTROYDEVICE dd = { cd.hDevice };
    pfnDestroyDev(&dd);
    printf("\nPHASE 4 KMD TOPAZGPU_ALLOC_MAGIC ON-DEVICE VERIFICATION PASSED!\n");
    return 0;
}
