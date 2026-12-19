#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../wddm/msm_bo_sync.h"
static int esc(ELISH_MSM_STATE *s, unsigned nr, void *p, unsigned sz) {
    struct topazgpu_escape e; memset(&e, 0, sizeof(e));
    e.magic = TOPAZGPU_ESC_MAGIC; e.nr = nr; e.size = sz;
    if (p && sz) memcpy(e.data, p, sz);
    int r = ElishMsmHandleEscape(s, &e, 123456789ull);
    if (p && sz) memcpy(p, e.data, sz);
    return r;
}
int main(void) {
    ELISH_MSM_STATE s; ElishMsmStateInit(&s);
    struct topazgpu_version v;
    assert(esc(&s, TOPAZGPU_NR_VERSION, &v, sizeof(v)) == 0 && v.major == 2 && v.patch == 2 && !strcmp(v.name, "elish-a650"));
    struct drm_msm_param p = { .pipe = MSM_PIPE_3D0, .param = MSM_PARAM_CHIP_ID };
    assert(esc(&s, DRM_COMMAND_BASE+DRM_MSM_GET_PARAM, &p, sizeof(p)) == 0 && p.value == 0x06050002ull);
    p.param = MSM_PARAM_HIGHEST_BANK_BIT;
    assert(esc(&s, DRM_COMMAND_BASE+DRM_MSM_GET_PARAM, &p, sizeof(p)) == 0 && p.value == 16ull);
    p.param = MSM_PARAM_UBWC_SWIZZLE;
    assert(esc(&s, DRM_COMMAND_BASE+DRM_MSM_GET_PARAM, &p, sizeof(p)) == 0 && p.value == ELISH_A650_UBWC_SWIZZLE);
    struct drm_get_cap c = { .capability = DRM_CAP_SYNCOBJ_TIMELINE };
    assert(esc(&s, TOPAZGPU_NR_GET_CAP, &c, sizeof(c)) == 0 && c.value == 1ull);
    struct drm_msm_gem_new gn = { .size = 10000ull, .flags = MSM_BO_WC };
    assert(esc(&s, DRM_COMMAND_BASE+DRM_MSM_GEM_NEW, &gn, sizeof(gn)) == 0);
    struct drm_msm_gem_info gi = { .handle = gn.handle, .info = MSM_INFO_GET_IOVA };
    assert(esc(&s, DRM_COMMAND_BASE+DRM_MSM_GEM_INFO, &gi, sizeof(gi)) == 0);
    struct topazgpu_gem_by_iova gbi = { .iova = gi.value + 512ull };
    assert(esc(&s, TOPAZGPU_NR_GEM_BY_IOVA, &gbi, sizeof(gbi)) == 0 && gbi.handle == gn.handle && gbi.offset == 512u);
    struct drm_gem_flink fl = { .handle = gn.handle };
    assert(esc(&s, TOPAZGPU_NR_GEM_FLINK, &fl, sizeof(fl)) == 0);
    struct drm_gem_open go = { .name = fl.name };
    assert(esc(&s, TOPAZGPU_NR_GEM_OPEN, &go, sizeof(go)) == 0 && go.handle == gn.handle && go.size == 12288ull);
    struct drm_gem_close gc = { .handle = gn.handle };
    struct topazgpu_mem_stats ms;
    assert(esc(&s, TOPAZGPU_NR_GEM_CLOSE, &gc, sizeof(gc)) == 0);
    assert(esc(&s, TOPAZGPU_NR_GET_MEM_STATS, &ms, sizeof(ms)) == 0 && ms.bo_count == 1u);
    assert(esc(&s, TOPAZGPU_NR_GEM_CLOSE, &gc, sizeof(gc)) == 0);
    assert(esc(&s, TOPAZGPU_NR_GET_MEM_STATS, &ms, sizeof(ms)) == 0 && ms.bo_count == 0u);
    struct drm_syncobj_create s1 = { .flags = DRM_SYNCOBJ_CREATE_SIGNALED }, s2 = { .flags = 0 };
    assert(esc(&s, TOPAZGPU_NR_SYNCOBJ_CREATE, &s1, sizeof(s1)) == 0 && esc(&s, TOPAZGPU_NR_SYNCOBJ_CREATE, &s2, sizeof(s2)) == 0);
    struct drm_syncobj_handle sh = { .handle = s1.handle };
    assert(esc(&s, TOPAZGPU_NR_SYNCOBJ_HANDLE_TO_FD, &sh, sizeof(sh)) == 0);
    sh.handle = 0; assert(esc(&s, TOPAZGPU_NR_SYNCOBJ_FD_TO_HANDLE, &sh, sizeof(sh)) == 0 && sh.handle == s1.handle);
    struct drm_syncobj_transfer tr = { .src_handle = s1.handle, .dst_handle = s2.handle, .src_point = 1, .dst_point = 5 };
    assert(esc(&s, TOPAZGPU_NR_SYNCOBJ_TRANSFER, &tr, sizeof(tr)) == 0);
    assert(ElishPresentShouldAccept(1,0,0,1,0,1)==1 && ElishPresentShouldAccept(0,1,0,1,0,1)==1);
    assert(ElishPresentShouldAccept(0,0,1,1,0,1)==1 && ElishPresentShouldAccept(0,0,1,0,0,1)==0);

    /* Phase 4: TOPAZGPU_NR_SCANOUT_HINT + TOPAZGPU_NR_WAIT_SCANOUT_IDLE */
    __u32 hint = 1u;
    assert(esc(&s, TOPAZGPU_NR_SCANOUT_HINT, &hint, sizeof(hint)) == 0);
    struct topazgpu_wait_scanout_idle wsi = { .handle = 1u, .timeout_ms = 16u };
    assert(esc(&s, TOPAZGPU_NR_WAIT_SCANOUT_IDLE, &wsi, sizeof(wsi)) == 0);

    /* Phase 4: ElishParseTopazAlloc (UMD, PRIMARY+rot, SYSMEM, GDI, overflow, legacy v1 passthrough) */
    ELISH_TOPAZ_ALLOC_PARSED tp;
    struct topazgpu_alloc ta;
    memset(&ta, 0, sizeof(ta));
    ta.magic = TOPAZGPU_ALLOC_MAGIC; ta.kind = TOPAZGPU_ALLOC_UMD;
    ta.width = 2560; ta.height = 1600; ta.pitch = 10240; ta.format = 21;
    ta.bo = 42; ta.size = 2560u * 1600u * 4u;
    ta.flags = TOPAZGPU_ALLOC_F_PRIMARY | (2u << TOPAZGPU_ALLOC_ROT_SHIFT);
    assert(ElishParseTopazAlloc(&ta, sizeof(ta), 0x20000000ull, &tp) == 1);
    assert(tp.is_primary == 1u && tp.no_copy == 1u && tp.rotation == 2u && tp.compact_vidmm == 0u);
    assert(tp.size_aligned == 16384000ull);

    /* Non-primary UMD shared texture uses compact_vidmm (PAGE_SIZE shell) */
    ta.flags = 0u;
    assert(ElishParseTopazAlloc(&ta, sizeof(ta), 0x20000000ull, &tp) == 1);
    assert(tp.is_primary == 0u && tp.no_copy == 0u && tp.compact_vidmm == 1u && tp.rotation == 1u);

    /* SYSMEM allocation */
    ta.kind = TOPAZGPU_ALLOC_SYSMEM; ta.bo = 0; ta.size = 5000;
    assert(ElishParseTopazAlloc(&ta, sizeof(ta), 0x20000000ull, &tp) == 1);
    assert(tp.is_sysmem == 1u && tp.size_aligned == 8192ull);

    /* Overflow rejected */
    ta.size = 0x30000000u;
    assert(ElishParseTopazAlloc(&ta, sizeof(ta), 0x20000000ull, &tp) == -22);

    /* Legacy v1 raw ULONG64 size returns 0 (passthrough) */
    __u64 v1_sz = 65536ull;
    assert(ElishParseTopazAlloc(&v1_sz, sizeof(v1_sz), 0x20000000ull, &tp) == 0);

    /* Phase 4: Kona GMU DCVS perf index selection */
    assert(ElishDcvsSelectPerfIndex(0, 1, 500) == 5u);
    assert(ElishDcvsSelectPerfIndex(700, 0, 0) == 5u);
    assert(ElishDcvsSelectPerfIndex(450, 0, 0) == 4u);
    assert(ElishDcvsSelectPerfIndex(250, 0, 0) == 3u);
    assert(ElishDcvsSelectPerfIndex(100, 0, 0) == 2u);
    assert(ElishDcvsSelectPerfIndex(10, 0, 300) == 1u);

    printf("ALL PHASE 1 + PHASE 4 HOST UNIT TESTS PASSED!\n"); return 0;
}