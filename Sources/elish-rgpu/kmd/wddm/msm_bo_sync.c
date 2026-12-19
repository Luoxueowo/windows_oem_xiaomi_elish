/*
 * msm_bo_sync.c - Elish Adreno 650 WDDM v2 MSM Escape, GEM BO & Syncobj Engine
 *
 * Dual-target C99 implementation:
 *   - ELISH_KERNEL_MODE: linked into elishrgpu.sys (MSVC ARM64 /W4 /WX)
 *   - Host mode: compiled with GCC/Clang in kmd/tests/test_phase1_host.c
 */
#include "msm_bo_sync.h"
#ifndef ELISH_KERNEL_MODE
#include <string.h>
#endif

static void elish_zero(void *p, size_t n) {
    unsigned char *b = (unsigned char *)p;
    size_t i;
    for (i = 0; i < n; i++) b[i] = 0;
}

static void elish_copy(void *dst, const void *src, size_t n) {
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    size_t i;
    for (i = 0; i < n; i++) d[i] = s[i];
}

void ElishMsmStateInit(ELISH_MSM_STATE *st) {
    if (!st) return;
    elish_zero(st, sizeof(*st));
    st->initialized = 1u;
    st->next_bo_handle = 1u;
    st->next_flink_name = 1u;
    st->next_syncobj_handle = 1u;
    st->next_syncobj_fd = 100u;
    st->next_queue_id = 1u;
    st->next_va_cursor = ELISH_A650_VA_START + 0x01000000ull; /* reserve low 16 MiB */
}

static ELISH_BO_ENTRY *find_bo(ELISH_MSM_STATE *st, __u32 handle) {
    __u32 i;
    for (i = 0; i < ELISH_MAX_BOS; i++) {
        if (st->bos[i].in_use && st->bos[i].handle == handle)
            return &st->bos[i];
    }
    return NULL;
}

static ELISH_SYNCOBJ_ENTRY *find_syncobj(ELISH_MSM_STATE *st, __u32 handle) {
    __u32 i;
    for (i = 0; i < ELISH_MAX_SYNCOBJS; i++) {
        if (st->syncobjs[i].in_use && st->syncobjs[i].handle == handle)
            return &st->syncobjs[i];
    }
    return NULL;
}

static int handle_get_param(const ELISH_MSM_STATE *st, struct drm_msm_param *p, __u64 now_ns) {
    (void)st;
    switch (p->param) {
    case MSM_PARAM_GPU_ID:           p->value = ELISH_A650_GPU_ID; return 0;
    case MSM_PARAM_CHIP_ID:          p->value = ELISH_A650_CHIP_ID; return 0;
    case MSM_PARAM_GMEM_SIZE:        p->value = ELISH_A650_GMEM_SIZE; return 0;
    case MSM_PARAM_GMEM_BASE:        p->value = ELISH_A650_GMEM_BASE; return 0;
    case MSM_PARAM_MAX_FREQ:         p->value = ELISH_A650_MAX_FREQ; return 0;
    case MSM_PARAM_TIMESTAMP:        p->value = now_ns; return 0;
    case MSM_PARAM_PRIORITIES:       p->value = 1u; return 0;
    case MSM_PARAM_PP_PGTABLE:       p->value = 1u; return 0;
    case MSM_PARAM_FAULTS:           p->value = 0u; return 0;
    case MSM_PARAM_SUSPENDS:         p->value = 0u; return 0;
    case MSM_PARAM_VA_START:         p->value = ELISH_A650_VA_START; return 0;
    case MSM_PARAM_VA_SIZE:          p->value = ELISH_A650_VA_SIZE; return 0;
    case MSM_PARAM_HIGHEST_BANK_BIT: p->value = ELISH_A650_HIGHEST_BANK_BIT; return 0;
    case MSM_PARAM_RAYTRACING:       p->value = 0u; return 0;
    case MSM_PARAM_UBWC_SWIZZLE:     p->value = ELISH_A650_UBWC_SWIZZLE; return 0;
    case MSM_PARAM_MACROTILE_MODE:   p->value = ELISH_A650_MACROTILE_MODE; return 0;
    case MSM_PARAM_VM_BIND:          p->value = 0u; return 0;
    default: return -22; /* -EINVAL */
    }
}

static int handle_get_cap(struct drm_get_cap *c) {
    switch (c->capability) {
    case DRM_CAP_DUMB_BUFFER:      c->value = 1u; return 0;
    case DRM_CAP_PRIME:            c->value = 3u; return 0;
    case DRM_CAP_SYNCOBJ:          c->value = 1u; return 0;
    case DRM_CAP_SYNCOBJ_TIMELINE: c->value = 1u; return 0;
    default:                       c->value = 0u; return 0;
    }
}

int ElishPresentShouldAccept(__u32 is_redirected_flip, __u32 is_flip, __u32 is_blt,
                           __u32 num_src, __u32 num_dst, __u32 display_ready) {
    if (is_redirected_flip)
        return 1;
    if (is_flip && display_ready)
        return 1;
    /* Phase 1 / V8 fix: DComp CreateSwapChainForComposition submits Blt with NumDst==0 */
    if (is_blt && num_src > 0u && num_dst == 0u)
        return 1;
    return 0;
}

int ElishParseTopazAlloc(const void *priv, __u32 priv_size, __u64 max_bytes,
                       ELISH_TOPAZ_ALLOC_PARSED *out) {
    const struct topazgpu_alloc *d;
    __u64 raw_size;
    __u32 rot;

    if (!priv || priv_size < (__u32)sizeof(struct topazgpu_alloc) || !out)
        return 0;
    d = (const struct topazgpu_alloc *)priv;
    if (d->magic != TOPAZGPU_ALLOC_MAGIC)
        return 0;

    elish_zero(out, sizeof(*out));
    raw_size = (__u64)d->size;
    if (raw_size == 0ull) {
        if (d->pitch != 0u && d->height != 0u) {
            raw_size = (__u64)d->pitch * (__u64)d->height;
        } else {
            raw_size = 4096ull;
        }
    }
    if (raw_size == 0ull || raw_size > 0x20000000ull || (max_bytes != 0ull && raw_size > max_bytes))
        return -22;

    out->size_aligned = (raw_size + 4095ull) & ~4095ull;
    if (max_bytes != 0ull && out->size_aligned > max_bytes)
        return -22;

    out->kind      = d->kind;
    out->width     = d->width;
    out->height    = d->height;
    out->pitch     = d->pitch;
    out->format    = d->format;
    out->bo        = d->bo;
    out->bo_offset = d->bo_offset;
    out->flags     = d->flags;

    /* Map TOPAZGPU_ALLOC_* kind to WDDM D3DKMDT_STANDARDALLOCATION_* (1..4) */
    switch (d->kind) {
    case TOPAZGPU_ALLOC_SHAREDPRIMARY: out->std_type = 1u; break;
    case TOPAZGPU_ALLOC_SHADOW:        out->std_type = 2u; break;
    case TOPAZGPU_ALLOC_STAGING:       out->std_type = 3u; break;
    case TOPAZGPU_ALLOC_GDI:           out->std_type = 4u; break;
    default:                           out->std_type = 0u; break;
    }

    out->is_primary = ((d->flags & TOPAZGPU_ALLOC_F_PRIMARY) != 0u) ? 1u : 0u;
    out->is_sysmem  = (d->kind == TOPAZGPU_ALLOC_SYSMEM) ? 1u : 0u;
    out->no_copy    = (out->is_primary && d->kind == TOPAZGPU_ALLOC_UMD) ? 1u : 0u;
    out->compact_vidmm = (d->kind == TOPAZGPU_ALLOC_UMD && d->bo != 0u &&
                          (d->flags & (TOPAZGPU_ALLOC_F_PRIMARY | TOPAZGPU_ALLOC_F_PRESENT)) == 0u)
                         ? 1u : 0u;

    rot = (d->flags & TOPAZGPU_ALLOC_ROT_MASK) >> TOPAZGPU_ALLOC_ROT_SHIFT;
    out->rotation = (rot >= 1u && rot <= 4u) ? rot : 1u; /* 1 = D3DDDI_ROTATION_IDENTITY */
    return 1;
}

__u32 ElishDcvsSelectPerfIndex(__u32 busy_permille, __u32 in_flight, __u32 idle_ms) {
    /* Safe Kona A650 OPP indices: 1=305MHz, 2=400MHz, 3=441.6MHz, 4=490MHz, 5=525MHz */
    if (in_flight > 0u || busy_permille >= 650u)
        return 5u;
    if (busy_permille >= 400u)
        return 4u;
    if (busy_permille >= 200u)
        return 3u;
    if (idle_ms >= 200u && busy_permille < 50u)
        return 1u;
    return 2u;
}

static int handle_gem_new(ELISH_MSM_STATE *st, struct drm_msm_gem_new *req) {
    __u32 i;
    __u64 aligned = (req->size + 4095ull) & ~4095ull;
    if (aligned == 0ull || aligned > 0x40000000ull) return -22;
    for (i = 0; i < ELISH_MAX_BOS; i++) {
        if (!st->bos[i].in_use) {
            ELISH_BO_ENTRY *b = &st->bos[i];
            elish_zero(b, sizeof(*b));
            b->in_use = 1u;
            b->handle = st->next_bo_handle++;
            b->refcount = 1u;
            b->flags = req->flags;
            b->size = aligned;
            b->iova = st->next_va_cursor;
            b->mmap_offset = ((__u64)b->handle << 32);
            st->next_va_cursor += aligned;
            if (st->next_va_cursor >= ELISH_A650_VA_START + ELISH_A650_VA_SIZE)
                st->next_va_cursor = ELISH_A650_VA_START + 0x01000000ull;
            st->active_bo_count++;
            st->total_bo_bytes += aligned;
            if (st->total_bo_bytes > st->max_bo_bytes)
                st->max_bo_bytes = st->total_bo_bytes;
            req->handle = b->handle;
            return 0;
        }
    }
    return -12; /* -ENOMEM */
}

static int handle_gem_close(ELISH_MSM_STATE *st, struct drm_gem_close *req) {
    ELISH_BO_ENTRY *b = find_bo(st, req->handle);
    if (!b) return -2; /* -ENOENT */
    if (b->refcount > 1u) {
        b->refcount--;
        return 0;
    }
    if (b->madv == MSM_MADV_DONTNEED && st->dontneed_bytes >= b->size)
        st->dontneed_bytes -= b->size;
    if (st->total_bo_bytes >= b->size)
        st->total_bo_bytes -= b->size;
    if (st->active_bo_count > 0u)
        st->active_bo_count--;
    b->in_use = 0u;
    return 0;
}

static int handle_gem_flink(ELISH_MSM_STATE *st, struct drm_gem_flink *req) {
    ELISH_BO_ENTRY *b = find_bo(st, req->handle);
    if (!b) return -2;
    if (!b->flink_name)
        b->flink_name = st->next_flink_name++;
    req->name = b->flink_name;
    return 0;
}

static int handle_gem_open(ELISH_MSM_STATE *st, struct drm_gem_open *req) {
    __u32 i;
    for (i = 0; i < ELISH_MAX_BOS; i++) {
        if (st->bos[i].in_use && st->bos[i].flink_name == req->name && req->name != 0u) {
            st->bos[i].refcount++;
            req->handle = st->bos[i].handle;
            req->size = st->bos[i].size;
            return 0;
        }
    }
    return -2;
}

static int handle_gem_info(ELISH_MSM_STATE *st, struct drm_msm_gem_info *req) {
    ELISH_BO_ENTRY *b = find_bo(st, req->handle);
    if (!b) return -2;
    switch (req->info) {
    case MSM_INFO_GET_OFFSET: req->value = b->mmap_offset; return 0;
    case MSM_INFO_GET_IOVA:   req->value = b->iova; return 0;
    case MSM_INFO_SET_IOVA:   b->iova = req->value; return 0;
    case MSM_INFO_GET_FLAGS:  req->value = b->flags; return 0;
    default: return 0;
    }
}

static int handle_gem_by_iova(ELISH_MSM_STATE *st, struct topazgpu_gem_by_iova *req) {
    __u32 i;
    for (i = 0; i < ELISH_MAX_BOS; i++) {
        ELISH_BO_ENTRY *b = &st->bos[i];
        if (b->in_use && req->iova >= b->iova && req->iova < b->iova + b->size) {
            req->handle = b->handle;
            req->offset = (unsigned)(req->iova - b->iova);
            return 0;
        }
    }
    return -2;
}

static int handle_syncobj_create(ELISH_MSM_STATE *st, struct drm_syncobj_create *req) {
    __u32 i;
    for (i = 0; i < ELISH_MAX_SYNCOBJS; i++) {
        if (!st->syncobjs[i].in_use) {
            ELISH_SYNCOBJ_ENTRY *s = &st->syncobjs[i];
            elish_zero(s, sizeof(*s));
            s->in_use = 1u;
            s->handle = st->next_syncobj_handle++;
            s->signaled = (req->flags & DRM_SYNCOBJ_CREATE_SIGNALED) ? 1u : 0u;
            s->timeline_point = s->signaled ? 1ull : 0ull;
            s->submitted_point = s->timeline_point;
            req->handle = s->handle;
            return 0;
        }
    }
    return -12;
}

static int handle_syncobj_transfer(ELISH_MSM_STATE *st, struct drm_syncobj_transfer *req) {
    ELISH_SYNCOBJ_ENTRY *src = find_syncobj(st, req->src_handle);
    ELISH_SYNCOBJ_ENTRY *dst = find_syncobj(st, req->dst_handle);
    if (!src || !dst) return -2;
    if (req->dst_point > dst->timeline_point) dst->timeline_point = req->dst_point;
    dst->signaled = (req->dst_point == 0ull) ? src->signaled
        : ((src->signaled || src->timeline_point >= req->src_point) ? 1u : 0u);
    if (dst->timeline_point > dst->submitted_point) dst->submitted_point = dst->timeline_point;
    return 0;
}

static int handle_queue_new(ELISH_MSM_STATE *st, struct drm_msm_submitqueue *q) {
    __u32 i;
    for (i = 0; i < ELISH_MAX_QUEUES; i++) {
        if (!st->queues[i].in_use) {
            st->queues[i].in_use = 1u;
            st->queues[i].id = st->next_queue_id++;
            st->queues[i].prio = q->prio;
            st->queues[i].flags = q->flags;
            st->queues[i].faults = 0u;
            q->id = st->queues[i].id;
            return 0;
        }
    }
    return -12;
}

static int handle_queue_close(ELISH_MSM_STATE *st, __u32 qid) {
    __u32 i;
    for (i = 0; i < ELISH_MAX_QUEUES; i++) {
        if (st->queues[i].in_use && st->queues[i].id == qid) {
            st->queues[i].in_use = 0u;
            return 0;
        }
    }
    return -2;
}

int ElishMsmHandleEscape(ELISH_MSM_STATE *st, struct topazgpu_escape *esc, __u64 now_ns) {
    if (!st || !st->initialized || !esc || esc->magic != TOPAZGPU_ESC_MAGIC || esc->size > TOPAZGPU_ESC_MAX_DATA)
        return -22;
    switch (esc->nr) {
    case TOPAZGPU_NR_VERSION: {
        struct topazgpu_version *v = (struct topazgpu_version *)esc->data;
        if (esc->size < sizeof(*v)) { esc->ret = -22; return -22; }
        v->major = 2; v->minor = 0; v->patch = 2;
        elish_zero(v->name, sizeof(v->name));
        elish_copy(v->name, "elish-a650", 10);
        esc->ret = 0; return 0;
    }
    case TOPAZGPU_NR_GET_CAP:
        if (esc->size < sizeof(struct drm_get_cap)) { esc->ret = -22; return -22; }
        esc->ret = handle_get_cap((struct drm_get_cap *)esc->data); return esc->ret;
    case TOPAZGPU_NR_GET_MEM_STATS: {
        struct topazgpu_mem_stats *m = (struct topazgpu_mem_stats *)esc->data;
        if (esc->size < sizeof(*m)) { esc->ret = -22; return -22; }
        m->bo_bytes = st->total_bo_bytes; m->dontneed_bytes = st->dontneed_bytes;
        m->max_bo_bytes = st->max_bo_bytes; m->bo_count = st->active_bo_count; m->reserved = 0u;
        esc->ret = 0; return 0;
    }
    case TOPAZGPU_NR_GEM_CLOSE:
        if (esc->size < sizeof(struct drm_gem_close)) { esc->ret = -22; return -22; }
        esc->ret = handle_gem_close(st, (struct drm_gem_close *)esc->data); return esc->ret;
    case TOPAZGPU_NR_GEM_FLINK:
        if (esc->size < sizeof(struct drm_gem_flink)) { esc->ret = -22; return -22; }
        esc->ret = handle_gem_flink(st, (struct drm_gem_flink *)esc->data); return esc->ret;
    case TOPAZGPU_NR_GEM_OPEN:
        if (esc->size < sizeof(struct drm_gem_open)) { esc->ret = -22; return -22; }
        esc->ret = handle_gem_open(st, (struct drm_gem_open *)esc->data); return esc->ret;
    case TOPAZGPU_NR_GEM_BY_IOVA:
        if (esc->size < sizeof(struct topazgpu_gem_by_iova)) { esc->ret = -22; return -22; }
        esc->ret = handle_gem_by_iova(st, (struct topazgpu_gem_by_iova *)esc->data); return esc->ret;
    case TOPAZGPU_NR_SYNCOBJ_CREATE:
        if (esc->size < sizeof(struct drm_syncobj_create)) { esc->ret = -22; return -22; }
        esc->ret = handle_syncobj_create(st, (struct drm_syncobj_create *)esc->data); return esc->ret;
    case TOPAZGPU_NR_SYNCOBJ_DESTROY: {
        struct drm_syncobj_destroy *d = (struct drm_syncobj_destroy *)esc->data;
        ELISH_SYNCOBJ_ENTRY *s;
        if (esc->size < sizeof(*d)) { esc->ret = -22; return -22; }
        s = find_syncobj(st, d->handle);
        if (!s) { esc->ret = -2; return -2; }
        s->in_use = 0u; esc->ret = 0; return 0;
    }
    case TOPAZGPU_NR_SYNCOBJ_HANDLE_TO_FD: {
        struct drm_syncobj_handle *h = (struct drm_syncobj_handle *)esc->data;
        ELISH_SYNCOBJ_ENTRY *s;
        if (esc->size < sizeof(*h)) { esc->ret = -22; return -22; }
        s = find_syncobj(st, h->handle);
        if (!s) { esc->ret = -2; return -2; }
        if (s->shared_fd <= 0) s->shared_fd = (__s32)(st->next_syncobj_fd++);
        h->fd = s->shared_fd; esc->ret = 0; return 0;
    }
    case TOPAZGPU_NR_SYNCOBJ_FD_TO_HANDLE: {
        struct drm_syncobj_handle *h = (struct drm_syncobj_handle *)esc->data;
        __u32 i;
        if (esc->size < sizeof(*h)) { esc->ret = -22; return -22; }
        for (i = 0; i < ELISH_MAX_SYNCOBJS; i++) {
            if (st->syncobjs[i].in_use && st->syncobjs[i].shared_fd == h->fd && h->fd > 0) {
                h->handle = st->syncobjs[i].handle; esc->ret = 0; return 0;
            }
        }
        esc->ret = -2; return -2;
    }
    case TOPAZGPU_NR_SYNCOBJ_TRANSFER:
        if (esc->size < sizeof(struct drm_syncobj_transfer)) { esc->ret = -22; return -22; }
        esc->ret = handle_syncobj_transfer(st, (struct drm_syncobj_transfer *)esc->data); return esc->ret;
    case TOPAZGPU_NR_SCANOUT_HINT:
        if (esc->size < sizeof(__u32)) { esc->ret = -22; return -22; }
        esc->ret = 0; return 0;
    case TOPAZGPU_NR_WAIT_SCANOUT_IDLE:
        if (esc->size < sizeof(struct topazgpu_wait_scanout_idle)) { esc->ret = -22; return -22; }
        esc->ret = 0; return 0;
    case TOPAZGPU_NR_WAIT_SCANOUT_IDLE_V2: {
        struct topazgpu_wait_scanout_idle_v2 *w = (struct topazgpu_wait_scanout_idle_v2 *)esc->data;
        if (esc->size < sizeof(*w)) { esc->ret = -22; return -22; }
        w->result = TOPAZGPU_SCANOUT_RETIRED; w->reason = 0u; w->present_serial = st->present_serial;
        esc->ret = 0; return 0;
    }
    case (DRM_COMMAND_BASE + DRM_MSM_GET_PARAM):
        if (esc->size < sizeof(struct drm_msm_param)) { esc->ret = -22; return -22; }
        esc->ret = handle_get_param(st, (struct drm_msm_param *)esc->data, now_ns); return esc->ret;
    case (DRM_COMMAND_BASE + DRM_MSM_GEM_NEW):
        if (esc->size < sizeof(struct drm_msm_gem_new)) { esc->ret = -22; return -22; }
        esc->ret = handle_gem_new(st, (struct drm_msm_gem_new *)esc->data); return esc->ret;
    case (DRM_COMMAND_BASE + DRM_MSM_GEM_INFO):
        if (esc->size < sizeof(struct drm_msm_gem_info)) { esc->ret = -22; return -22; }
        esc->ret = handle_gem_info(st, (struct drm_msm_gem_info *)esc->data); return esc->ret;
    case (DRM_COMMAND_BASE + DRM_MSM_SUBMITQUEUE_NEW):
        if (esc->size < sizeof(struct drm_msm_submitqueue)) { esc->ret = -22; return -22; }
        esc->ret = handle_queue_new(st, (struct drm_msm_submitqueue *)esc->data); return esc->ret;
    case (DRM_COMMAND_BASE + DRM_MSM_SUBMITQUEUE_CLOSE):
        if (esc->size < sizeof(__u32)) { esc->ret = -22; return -22; }
        esc->ret = handle_queue_close(st, *(__u32 *)esc->data); return esc->ret;
    default:
        esc->ret = -38; return -38;
    }
}

#ifdef ELISH_KERNEL_MODE
BOOLEAN ElishCheckCrashGuardDisabled(void) {
    UNICODE_STRING path; OBJECT_ATTRIBUTES oa; IO_STATUS_BLOCK iosb; HANDLE h = NULL;
    RtlInitUnicodeString(&path, L"\\??\\C:\\elishgpu\\gpu.disable");
    InitializeObjectAttributes(&oa, &path, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    if (NT_SUCCESS(ZwCreateFile(&h, FILE_READ_ATTRIBUTES, &oa, &iosb, NULL, FILE_ATTRIBUTE_NORMAL,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_OPEN, FILE_NON_DIRECTORY_FILE, NULL, 0)) && h) {
        ZwClose(h); return TRUE;
    }
    return FALSE;
}
#endif
