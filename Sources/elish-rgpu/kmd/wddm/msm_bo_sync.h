/* msm_bo_sync.h - Elish Adreno 650 WDDM v2 MSM Escape / BO / Syncobj Engine */
#ifndef ELISH_MSM_BO_SYNC_H
#define ELISH_MSM_BO_SYNC_H

#include "elish_escape.h"
#include "msm_drm_k.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ELISH_MAX_BOS      1024u
#define ELISH_MAX_SYNCOBJS 512u
#define ELISH_MAX_QUEUES   64u

typedef struct _ELISH_BO_ENTRY {
    __u32 in_use, handle, flink_name, refcount, flags, madv;
    __u64 size, iova, cpu_va, mmap_offset;
    char  name[32];
} ELISH_BO_ENTRY;

typedef struct _ELISH_SYNCOBJ_ENTRY {
    __u32 in_use, handle, signaled;
    __s32 shared_fd;
    __u64 timeline_point, submitted_point;
} ELISH_SYNCOBJ_ENTRY;

typedef struct _ELISH_QUEUE_ENTRY {
    __u32 in_use, id, prio, flags, faults;
} ELISH_QUEUE_ENTRY;

typedef struct _ELISH_MSM_STATE {
    __u32 initialized, next_bo_handle, next_flink_name;
    __u32 next_syncobj_handle, next_syncobj_fd, next_queue_id;
    __u64 next_va_cursor, total_bo_bytes, dontneed_bytes, max_bo_bytes;
    __u32 active_bo_count, stretch_fill;
    __u64 present_serial;
    ELISH_BO_ENTRY      bos[ELISH_MAX_BOS];
    ELISH_SYNCOBJ_ENTRY syncobjs[ELISH_MAX_SYNCOBJS];
    ELISH_QUEUE_ENTRY   queues[ELISH_MAX_QUEUES];
} ELISH_MSM_STATE;

typedef struct _ELISH_TOPAZ_ALLOC_PARSED {
    __u64 size_aligned;
    __u32 std_type;
    __u32 width, height, pitch, format;
    __u32 bo, bo_offset, kind, flags;
    __u32 rotation;
    __u32 no_copy;
    __u32 is_primary;
    __u32 is_sysmem;
    __u32 compact_vidmm;
} ELISH_TOPAZ_ALLOC_PARSED;

void  ElishMsmStateInit(ELISH_MSM_STATE *st);
int   ElishMsmHandleEscape(ELISH_MSM_STATE *st, struct topazgpu_escape *esc, __u64 now_ns);
int   ElishPresentShouldAccept(__u32 is_redirected_flip, __u32 is_flip, __u32 is_blt,
                             __u32 num_src, __u32 num_dst, __u32 display_ready);
int   ElishParseTopazAlloc(const void *priv, __u32 priv_size, __u64 max_bytes,
                         ELISH_TOPAZ_ALLOC_PARSED *out);
__u32 ElishDcvsSelectPerfIndex(__u32 busy_permille, __u32 in_flight, __u32 idle_ms);

#ifdef ELISH_KERNEL_MODE
#include <ntddk.h>
BOOLEAN ElishCheckCrashGuardDisabled(void);
#endif

#ifdef __cplusplus
}
#endif
#endif
