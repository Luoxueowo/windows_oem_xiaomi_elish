/*
 * tu_knl_wddm.cc - turnip on Windows: the elishrgpu WDDM 2 render-only KMD (Adreno 650,
 * Xiaomi Pad 5 Pro), reached through D3DKMT (gdi32).  elish W3, 2026-11-16.
 * SPDX-License-Identifier: MIT
 *
 * Model (first version, correctness before speed):
 *  - one D3DKMT device, paging queue, virtual (GpuMmu) context and monitored fence per
 *    VkDevice;
 *  - a BO is one D3DKMT allocation in the KMD's aperture segment: made resident, mapped at
 *    a GPU VA inside 1-4 GB (all the KMD's hardware table covers) and CPU-locked for its
 *    whole life (never_unmap);
 *  - a queue submission is D3DKMTSubmitCommand with the IB list in the private driver
 *    data (elish_abi.h), then a GPU-side signal of the monitored fence.  Since D1b-6z10 the
 *    submission does not wait: sync objects carry the fence value that signals them, and BOs
 *    freed while queued work may use them are destroyed once the fence passes.
 */

#include <windows.h>
#include <winternl.h>   /* NTSTATUS (Mesa builds with WIN32_LEAN_AND_MEAN) */
#include <d3dkmthk.h>

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "util/os_time.h"
#include "util/u_debug.h"
#include "util/u_dynarray.h"
#include "vk_sync.h"
#include "vk_sync_timeline.h"
#include "vk_util.h"

#include "tu_cs.h"
#include "tu_device.h"
#include "tu_knl.h"
#include "tu_queue.h"
#include "tu_rmv.h"
#include "tu_util.h"

#include "elish_abi.h"

#ifndef STATUS_SUCCESS
#define STATUS_SUCCESS ((NTSTATUS)0x00000000L)
#endif
#ifndef STATUS_PENDING
#define STATUS_PENDING ((NTSTATUS)0x00000103L)
#endif
#define WDDM_OK(st) ((st) == STATUS_SUCCESS || (st) == STATUS_PENDING)

/* elish W3b: step trace straight to the process's stderr handle (WriteFile, no CRT
 * buffering, so the last line survives a crash or a hang).  W3a stopped silently inside
 * vkEnumeratePhysicalDevices with no D3DKMT call reaching the KMD. */
static void
el_trace(const char *fmt, ...)
{
   char buf[512];
   va_list ap;
   va_start(ap, fmt);
   int n = vsnprintf(buf, sizeof(buf) - 3, fmt, ap);
   va_end(ap);
   if (n < 0)
      return;
   if (n > (int)sizeof(buf) - 3)
      n = sizeof(buf) - 3;
   buf[n++] = '\r';
   buf[n++] = '\n';
   HANDLE h = GetStdHandle(STD_ERROR_HANDLE);
   DWORD wr;
   if (h != NULL && h != INVALID_HANDLE_VALUE)
      WriteFile(h, "tu_wddm: ", 9, &wr, NULL), WriteFile(h, buf, n, &wr, NULL);
}

/* GPU timeout for one submission: inside dxgkrnl's 2 s TDR plus slack. */
#define WDDM_SUBMIT_TIMEOUT_MS  4000u
#define WDDM_PAGING_TIMEOUT_MS  2000u

struct tu_wddm_physical_device {
   D3DKMT_HANDLE adapter;
   LUID luid;
   struct elish_adapter_info info;
};

struct tu_wddm_device {
   D3DKMT_HANDLE device;
   D3DKMT_HANDLE paging_queue;
   D3DKMT_HANDLE paging_sync;
   volatile UINT64 *paging_fence;
   D3DKMT_HANDLE context;
   D3DKMT_HANDLE fence;
   volatile UINT64 *fence_cpu;
   UINT64 fence_value;
   HANDLE fence_event;
   mtx_t submit_mtx;
   /* elish D1b-6z10: BOs freed while queued GPU work may still use them wait here until the
    * monitored fence passes the value submitted last at free time */
   mtx_t free_mtx;
   struct util_dynarray pending_frees;
};

/* elish D1b-6z10 (2026-11-28): asynchronous submissions.  Until 6z9 every vkQueueSubmit waited for
 * its batch (D1b-6z8: ~3.7 ms per pipe->flush, 3-4 per frame).  Now a submission returns once queued;
 * a sync object remembers the monitored fence value of the submission that signals it and a CPU wait
 * waits for that value.  The single context is in order, so GPU-side waits on our own syncs need
 * nothing.  ELISH_TU_SYNC_SUBMIT=1 = old behaviour (wait after every submit). */
static bool
wddm_sync_submit_mode(void)
{
   static int v = -1;
   if (v < 0) {
      char b[4] = "";
      v = GetEnvironmentVariableA("ELISH_TU_SYNC_SUBMIT", b, sizeof b) && b[0] == '1' ? 1 : 0;
      el_trace("D1b-6z10: submissions %s", v ? "SYNCHRONOUS (ELISH_TU_SYNC_SUBMIT=1)" : "asynchronous");
   }
   return v != 0;
}

/* one auto-reset event per thread for D3DKMTWaitForSynchronizationObjectFromCpu (a shared event could
 * hand one waiter's wake-up to another thread) */
static HANDLE
wddm_thread_event(void)
{
   static thread_local HANDLE e;
   if (e == NULL)
      e = CreateEventW(NULL, FALSE, FALSE, NULL);
   return e;
}

struct wddm_pending_free {
   D3DKMT_HANDLE h, resource;
   uint64_t iova, size;
   bool mapped;
   UINT64 fence;
};

static void wddm_destroy_alloc(struct tu_wddm_device *w, D3DKMT_HANDLE h, D3DKMT_HANDLE resource);

static void
wddm_free_now(struct tu_wddm_device *w, D3DKMT_HANDLE adapter, const struct wddm_pending_free *p)
{
   if (p->mapped) {
      D3DKMT_UNLOCK2 u = {};
      u.hDevice = w->device;
      u.hAllocation = p->h;
      D3DKMTUnlock2(&u);
   }
   if (p->iova) {
      D3DKMT_FREEGPUVIRTUALADDRESS f = {};
      f.hAdapter = adapter;
      f.BaseAddress = p->iova;
      f.Size = p->size;
      D3DKMTFreeGpuVirtualAddress(&f);
   }
   wddm_destroy_alloc(w, p->h, p->resource);
}

/* frees every pending BO whose fence has passed (all of them with force, after an idle wait) */
static void
wddm_drain_frees(struct tu_wddm_device *w, D3DKMT_HANDLE adapter, bool force)
{
   static unsigned long long freed, deferred_logged;
   mtx_lock(&w->free_mtx);
   const UINT64 done = *w->fence_cpu;
   unsigned n = util_dynarray_num_elements(&w->pending_frees, struct wddm_pending_free);
   struct wddm_pending_free *a = util_dynarray_element(&w->pending_frees, struct wddm_pending_free, 0);
   unsigned keep = 0;
   for (unsigned i = 0; i < n; i++) {
      if (force || a[i].fence <= done) {
         wddm_free_now(w, adapter, &a[i]);
         freed++;
      } else {
         a[keep++] = a[i];
      }
   }
   w->pending_frees.size = keep * sizeof(struct wddm_pending_free);
   if (n > 64 && deferred_logged < 8) {
      deferred_logged++;
      el_trace("D1b-6z10: %u BO frees pending (fence done 0x%llx), %llu freed so far", n,
               (unsigned long long)done, freed);
   }
   mtx_unlock(&w->free_mtx);
}

static struct tu_wddm_device *
wddm_dev(struct tu_device *dev)
{
   return dev->wddm;
}

static void
wddm_wait_paging(struct tu_wddm_device *w, UINT64 value)
{
   uint64_t start = os_time_get_nano();
   while (w->paging_fence != NULL && *w->paging_fence < value) {
      if (os_time_get_nano() - start > (uint64_t)WDDM_PAGING_TIMEOUT_MS * 1000000ull) {
         mesa_loge("tu_wddm: paging fence 0x%llx not reached (at 0x%llx)",
                   (unsigned long long)value, (unsigned long long)*w->paging_fence);
         return;
      }
      Sleep(1);
   }
}

/* ---- sync objects ------------------------------------------------------------------ */

struct wddm_syncobj {
   struct vk_sync vk;
   volatile bool signaled;        /* signalled on the CPU (initial value / empty submit at idle) */
   volatile UINT64 value;         /* D1b-6z10: monitored fence value that signals it, 0 = none */
};

static VkResult wddm_fence_wait(struct tu_wddm_device *w, UINT64 value, uint64_t timeout_ns);

static struct tu_wddm_device *
wddm_vkdev(struct vk_device *device)
{
   return container_of(device, struct tu_device, vk)->wddm;
}

static bool
wddm_sync_done(struct tu_wddm_device *w, const struct wddm_syncobj *s)
{
   const UINT64 v = s->value;
   return s->signaled || (v != 0 && *w->fence_cpu >= v);
}

static VkResult
wddm_sync_init(struct vk_device *device, struct vk_sync *sync, uint64_t initial_value)
{
   struct wddm_syncobj *s = container_of(sync, struct wddm_syncobj, vk);
   s->signaled = initial_value != 0;
   s->value = 0;
   return VK_SUCCESS;
}

static void
wddm_sync_finish(struct vk_device *device, struct vk_sync *sync)
{
}

static VkResult
wddm_sync_reset(struct vk_device *device, struct vk_sync *sync)
{
   struct wddm_syncobj *s = container_of(sync, struct wddm_syncobj, vk);
   s->signaled = false;
   s->value = 0;
   return VK_SUCCESS;
}

static VkResult
wddm_sync_move(struct vk_device *device, struct vk_sync *dst, struct vk_sync *src)
{
   struct wddm_syncobj *d = container_of(dst, struct wddm_syncobj, vk);
   struct wddm_syncobj *s = container_of(src, struct wddm_syncobj, vk);
   d->signaled = s->signaled;
   d->value = s->value;
   s->signaled = false;
   s->value = 0;
   return VK_SUCCESS;
}

/* D1b-6z10: an object with no submission yet can only get one from another thread: poll for that
 * (1 ms steps); then (unless only a pending signal was asked for) wait for its fence value. */
static VkResult
wddm_sync_wait_one(struct tu_wddm_device *w, struct wddm_syncobj *s, uint64_t abs_timeout_ns,
                   bool pending_only)
{
   for (;;) {
      if (wddm_sync_done(w, s))
         return VK_SUCCESS;
      const UINT64 v = s->value;
      if (v != 0) {
         if (pending_only)
            return VK_SUCCESS;
         uint64_t now = os_time_get_nano();
         uint64_t left = abs_timeout_ns > now ? abs_timeout_ns - now : 0;
         return wddm_fence_wait(w, v, left);
      }
      if (abs_timeout_ns == 0 || os_time_get_nano() >= abs_timeout_ns)
         return VK_TIMEOUT;
      Sleep(1);
   }
}

static VkResult
wddm_sync_wait(struct vk_device *device, struct vk_sync *sync, uint64_t wait_value,
               enum vk_sync_wait_flags wait_flags, uint64_t abs_timeout_ns)
{
   return wddm_sync_wait_one(wddm_vkdev(device), container_of(sync, struct wddm_syncobj, vk),
                             abs_timeout_ns, (wait_flags & VK_SYNC_WAIT_PENDING) != 0);
}

static VkResult
wddm_sync_wait_many(struct vk_device *device, uint32_t wait_count,
                    const struct vk_sync_wait *waits, enum vk_sync_wait_flags wait_flags,
                    uint64_t abs_timeout_ns)
{
   struct tu_wddm_device *w = wddm_vkdev(device);
   const bool pending_only = (wait_flags & VK_SYNC_WAIT_PENDING) != 0;
   if (wait_flags & VK_SYNC_WAIT_ANY) {
      for (unsigned spin = 0;; spin++) {
         for (uint32_t i = 0; i < wait_count; i++) {
            struct wddm_syncobj *s = container_of(waits[i].sync, struct wddm_syncobj, vk);
            if (wddm_sync_done(w, s) || (pending_only && s->value != 0))
               return VK_SUCCESS;
         }
         if (abs_timeout_ns == 0 || os_time_get_nano() >= abs_timeout_ns)
            return VK_TIMEOUT;
         if (spin < 200)
            SwitchToThread();
         else
            Sleep(1);
      }
   }
   for (uint32_t i = 0; i < wait_count; i++) {
      VkResult r = wddm_sync_wait_one(w, container_of(waits[i].sync, struct wddm_syncobj, vk),
                                      abs_timeout_ns, pending_only);
      if (r != VK_SUCCESS)
         return r;
   }
   return VK_SUCCESS;
}

static const struct vk_sync_type wddm_sync_type = {
   .size = sizeof(struct wddm_syncobj),
   .features = (enum vk_sync_features)
               (VK_SYNC_FEATURE_BINARY |
                VK_SYNC_FEATURE_GPU_WAIT |
                VK_SYNC_FEATURE_GPU_MULTI_WAIT |
                VK_SYNC_FEATURE_CPU_WAIT |
                VK_SYNC_FEATURE_CPU_RESET |
                VK_SYNC_FEATURE_WAIT_ANY |
                VK_SYNC_FEATURE_WAIT_PENDING),
   .init = wddm_sync_init,
   .finish = wddm_sync_finish,
   .reset = wddm_sync_reset,
   .move = wddm_sync_move,
   .wait = wddm_sync_wait,
   .wait_many = wddm_sync_wait_many,
};

/* ---- device ------------------------------------------------------------------------ */

static void wddm_device_finish(struct tu_device *dev);

static VkResult
wddm_device_init(struct tu_device *dev)
{
   struct tu_wddm_physical_device *pw = dev->physical_device->wddm;
   struct tu_wddm_device *w = (struct tu_wddm_device *)
      vk_zalloc(&dev->vk.alloc, sizeof(*w), 8, VK_SYSTEM_ALLOCATION_SCOPE_DEVICE);
   NTSTATUS st;
   D3DKMT_CREATEDEVICE cd = {};
   D3DKMT_CREATEPAGINGQUEUE pq = {};
   D3DKMT_CREATECONTEXTVIRTUAL cc = {};
   D3DKMT_CREATESYNCHRONIZATIONOBJECT2 so = {};

   if (w == NULL)
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
   dev->wddm = w;
   dev->fd = -1;
   mtx_init(&w->submit_mtx, mtx_plain);
   mtx_init(&w->free_mtx, mtx_plain);   /* elish D1b-6z10 */
   util_dynarray_init(&w->pending_frees, NULL);

   cd.hAdapter = pw->adapter;
   el_trace("device: CreateDevice ...");
   st = D3DKMTCreateDevice(&cd);
   el_trace("device: CreateDevice = 0x%lx", (unsigned long)st);
   if (!WDDM_OK(st))
      goto fail;
   w->device = cd.hDevice;

   pq.hDevice = w->device;
   pq.Priority = D3DDDI_PAGINGQUEUE_PRIORITY_NORMAL;
   st = D3DKMTCreatePagingQueue(&pq);
   el_trace("device: CreatePagingQueue = 0x%lx", (unsigned long)st);
   if (!WDDM_OK(st))
      goto fail;
   w->paging_queue = pq.hPagingQueue;
   w->paging_sync = pq.hSyncObject;
   w->paging_fence = (volatile UINT64 *)pq.FenceValueCPUVirtualAddress;

   cc.hDevice = w->device;
   cc.NodeOrdinal = 0;
   cc.EngineAffinity = 1;
   cc.ClientHint = D3DKMT_CLIENTHINT_VULKAN;
   st = D3DKMTCreateContextVirtual(&cc);
   el_trace("device: CreateContextVirtual = 0x%lx", (unsigned long)st);
   if (!WDDM_OK(st))
      goto fail;
   w->context = cc.hContext;

   so.hDevice = w->device;
   so.Info.Type = D3DDDI_MONITORED_FENCE;
   so.Info.MonitoredFence.InitialFenceValue = 0;
   st = D3DKMTCreateSynchronizationObject2(&so);
   el_trace("device: CreateSynchronizationObject2 (monitored fence) = 0x%lx, cpu va %p",
            (unsigned long)st, so.Info.MonitoredFence.FenceValueCPUVirtualAddress);
   if (!WDDM_OK(st))
      goto fail;
   w->fence = so.hSyncObject;
   w->fence_cpu = (volatile UINT64 *)so.Info.MonitoredFence.FenceValueCPUVirtualAddress;
   w->fence_event = CreateEventW(NULL, FALSE, FALSE, NULL);
   return VK_SUCCESS;

fail:
   mesa_loge("tu_wddm: device init failed, status 0x%lx", (unsigned long)st);
   wddm_device_finish(dev);
   return vk_errorf(dev, VK_ERROR_INITIALIZATION_FAILED, "D3DKMT device setup failed");
}

static void
wddm_device_finish(struct tu_device *dev)
{
   struct tu_wddm_device *w = wddm_dev(dev);

   if (w == NULL)
      return;
   if (w->fence && w->fence_cpu && w->fence_value)   /* elish D1b-6z10: queued work first */
      wddm_fence_wait(w, w->fence_value, (uint64_t)WDDM_SUBMIT_TIMEOUT_MS * 1000000ull);
   if (w->device && w->pending_frees.data)
      wddm_drain_frees(w, dev->physical_device->wddm->adapter, true);
   util_dynarray_fini(&w->pending_frees);
   if (w->fence) {
      D3DKMT_DESTROYSYNCHRONIZATIONOBJECT d = {};
      d.hSyncObject = w->fence;
      D3DKMTDestroySynchronizationObject(&d);
   }
   if (w->fence_event)
      CloseHandle(w->fence_event);
   if (w->context) {
      D3DKMT_DESTROYCONTEXT d = {};
      d.hContext = w->context;
      D3DKMTDestroyContext(&d);
   }
   if (w->paging_queue) {
      D3DDDI_DESTROYPAGINGQUEUE d = {};
      d.hPagingQueue = w->paging_queue;
      D3DKMTDestroyPagingQueue(&d);
   }
   if (w->device) {
      D3DKMT_DESTROYDEVICE d = {};
      d.hDevice = w->device;
      D3DKMTDestroyDevice(&d);
   }
   mtx_destroy(&w->submit_mtx);
   mtx_destroy(&w->free_mtx);
   vk_free(&dev->vk.alloc, w);
   dev->wddm = NULL;
}

static int
wddm_device_get_gpu_timestamp(struct tu_device *dev, uint64_t *ts)
{
   /* No GPU clock readback yet: report the CPU's, in GPU ticks (19.2 MHz). */
   *ts = os_time_get_nano() * 192ull / 10000ull;
   return 0;
}

static int
wddm_device_get_suspend_count(struct tu_device *dev, uint64_t *suspend_count)
{
   *suspend_count = 0;
   return 0;
}

static VkResult
wddm_device_check_status(struct tu_device *dev)
{
   return VK_SUCCESS;
}

static int
wddm_submitqueue_new(struct tu_device *dev, struct tu_queue *queue)
{
   queue->msm_queue_id = 0;
   return 0;
}

static void
wddm_submitqueue_close(struct tu_device *dev, struct tu_queue *queue)
{
}

/* ---- buffer objects ---------------------------------------------------------------- */

static void wddm_bo_finish(struct tu_device *dev, struct tu_bo *bo);

/* Elish fixed framebuffer window only: DXVK's optional direct-flip path registers
 * the KMD-owned ELISH_FB_GPU_VA mapping after the KMD returns it via EFBQ. This is
 * not a general import API for arbitrary WDDM allocations or GDI/ESTD surfaces. */
#define ELISH_EXT_TOKEN_BASE 0x7E150000u
#define ELISH_EXT_SLOTS 256u
struct elish_ext_slot {
   volatile LONG state;
   uint64_t iova, size;
   void *cpu;
};
static struct elish_ext_slot elish_ext[ELISH_EXT_SLOTS];

extern "C" {
__declspec(dllexport) unsigned elish_ext_register(unsigned long long iova, unsigned long long size, void *cpu);
__declspec(dllexport) void elish_ext_unregister(unsigned token);

__declspec(dllexport) unsigned
elish_ext_register(unsigned long long iova, unsigned long long size, void *cpu)
{
   /* Do not turn this export into a generic IOVA import API.  The only legal ranges are
    * the three framebuffer windows mapped by Elish KMD for its scanout buffers.  GDI/ESTD
    * allocations and per-process MapGpuVirtualAddress ranges must never enter this table. */
   const bool fixed_fb_va = iova == ELISH_FB_GPU_VA ||
                            iova == ELISH_FB1_GPU_VA ||
                            iova == ELISH_FB2_GPU_VA;
   if (!fixed_fb_va || cpu != NULL || size == 0 || size > ELISH_FB_GPU_SPAN ||
       (iova & 4095) || (size & 4095))
      return 0;
   for (unsigned i = 0; i < ELISH_EXT_SLOTS; i++) {
      if (elish_ext[i].state == 0 && InterlockedCompareExchange(&elish_ext[i].state, 4, 0) == 0) {
         elish_ext[i].iova = iova;
         elish_ext[i].size = size;
         elish_ext[i].cpu = cpu;
         MemoryBarrier();
         InterlockedExchange(&elish_ext[i].state, 1);
         return ELISH_EXT_TOKEN_BASE + i;
      }
   }
   return 0;
}

__declspec(dllexport) void
elish_ext_unregister(unsigned token)
{
   if (token < ELISH_EXT_TOKEN_BASE || token >= ELISH_EXT_TOKEN_BASE + ELISH_EXT_SLOTS)
      return;
   InterlockedAnd(&elish_ext[token - ELISH_EXT_TOKEN_BASE].state, ~1);
}
}

static bool
wddm_bo_is_ext(const struct tu_bo *bo)
{
   return bo->gem_handle >= ELISH_EXT_TOKEN_BASE &&
          bo->gem_handle < ELISH_EXT_TOKEN_BASE + ELISH_EXT_SLOTS;
}

/* Imports only an explicitly registered fixed Elish framebuffer VA token. */
static VkResult
wddm_bo_init_ext(struct tu_device *dev, struct tu_bo **out_bo, uint64_t size, void *handle)
{
   const uintptr_t token = (uintptr_t)handle;
   if (token < ELISH_EXT_TOKEN_BASE || token >= ELISH_EXT_TOKEN_BASE + ELISH_EXT_SLOTS)
      return VK_INCOMPLETE;
   struct elish_ext_slot *slot = &elish_ext[token - ELISH_EXT_TOKEN_BASE];
   if (InterlockedCompareExchange(&slot->state, 3, 1) != 1)
      return vk_error(dev, VK_ERROR_INVALID_EXTERNAL_HANDLE);
   if (align64(size, 4096) > slot->size) {
      InterlockedAnd(&slot->state, ~2);
      return vk_error(dev, VK_ERROR_INVALID_EXTERNAL_HANDLE);
   }
   struct tu_bo *bo = tu_device_lookup_bo(dev, (uint32_t)token);
   if (bo == NULL || bo->gem_handle != 0) {
      InterlockedAnd(&slot->state, ~2);
      return vk_error(dev, VK_ERROR_INVALID_EXTERNAL_HANDLE);
   }
   *bo = (struct tu_bo) {
      .gem_handle = (uint32_t)token,
      .size = slot->size,
      .iova = slot->iova,
      .map = slot->cpu,
      .name = tu_debug_bos_add(dev, slot->size, "elish fixed framebuffer"),
      .refcnt = 1,
      .base = NULL,
   };
   bo->never_unmap = true;
   tu_dump_bo_init(dev, bo);
   *out_bo = bo;
   TU_RMV(bo_allocate, dev, bo);
   return VK_SUCCESS;
}

/* Destroys an allocation, or (elish D2k) a shared / opened resource with its allocation. */
static void
wddm_destroy_alloc(struct tu_wddm_device *w, D3DKMT_HANDLE h, D3DKMT_HANDLE resource)
{
   D3DKMT_DESTROYALLOCATION2 da = {};
   da.hDevice = w->device;
   if (resource) {
      da.hResource = resource;
   } else {
      da.phAllocationList = &h;
      da.AllocationCount = 1;
   }
   D3DKMTDestroyAllocation2(&da);
}

/* elish D2k: make an allocation resident, map it at a GPU VA and fill in the BO (shared by
 * plain allocations, shareable ones and allocations opened from another process). */
static VkResult
wddm_bo_setup(struct tu_device *dev, struct vk_object_base *base, struct tu_bo **out_bo,
              D3DKMT_HANDLE h, uint64_t size, D3DKMT_HANDLE resource, D3DKMT_HANDLE global_share,
              const char *name);

static VkResult
wddm_bo_init(struct tu_device *dev, struct vk_object_base *base, struct tu_bo **out_bo,
             uint64_t size, uint64_t client_iova, VkMemoryPropertyFlags mem_property,
             enum tu_bo_alloc_flags flags, struct tu_sparse_vma *lazy_vma, const char *name)
{
   struct tu_wddm_device *w = wddm_dev(dev);
   NTSTATUS st;

   if (lazy_vma != NULL || client_iova != 0)
      return vk_errorf(dev, VK_ERROR_FEATURE_NOT_PRESENT, "tu_wddm: no sparse/fixed-address BOs");

   size = align64(size, 4096);
   UINT64 priv_size = size;

   D3DDDI_ALLOCATIONINFO2 ai = {};
   ai.pPrivateDriverData = &priv_size;
   ai.PrivateDriverDataSize = sizeof(priv_size);
   D3DKMT_CREATEALLOCATION ca = {};
   ca.hDevice = w->device;
   ca.NumAllocations = 1;
   ca.pAllocationInfo2 = &ai;
   /* elish D2k: an exportable allocation is a shared resource (global KMT handle, or an
    * NT handle created later by D3DKMTShareObjects) */
   if (flags & TU_BO_ALLOC_WIN32_SHARED) {
      ca.Flags.CreateResource = 1;
      ca.Flags.CreateShared = 1;
      if (flags & TU_BO_ALLOC_WIN32_NT)
         ca.Flags.NtSecuritySharing = 1;
   }
   st = D3DKMTCreateAllocation2(&ca);
   if (!WDDM_OK(st) || ai.hAllocation == 0) {
      el_trace("bo: CreateAllocation2 = 0x%lx (size 0x%llx, flags 0x%x)", (unsigned long)st,
               (unsigned long long)size, (unsigned)flags);
      return vk_errorf(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                       "tu_wddm: CreateAllocation2 0x%lx (size 0x%llx)",
                       (unsigned long)st, (unsigned long long)size);
   }
   if (flags & TU_BO_ALLOC_WIN32_SHARED)
      el_trace("bo: shared allocation 0x%x resource 0x%x global 0x%x (%s)", ai.hAllocation,
               ca.hResource, ca.hGlobalShare, (flags & TU_BO_ALLOC_WIN32_NT) ? "NT" : "KMT");
   return wddm_bo_setup(dev, base, out_bo, ai.hAllocation, size,
                        (flags & TU_BO_ALLOC_WIN32_SHARED) ? ca.hResource : 0,
                        (flags & TU_BO_ALLOC_WIN32_SHARED) ? ca.hGlobalShare : 0, name);
}

static VkResult
wddm_bo_setup(struct tu_device *dev, struct vk_object_base *base, struct tu_bo **out_bo,
              D3DKMT_HANDLE h, uint64_t size, D3DKMT_HANDLE resource, D3DKMT_HANDLE global_share,
              const char *name)
{
   struct tu_wddm_device *w = wddm_dev(dev);
   NTSTATUS st;
   D3DDDI_MAKERESIDENT mr = {};
   D3DDDI_MAPGPUVIRTUALADDRESS map = {};

   mr.hPagingQueue = w->paging_queue;
   mr.NumAllocations = 1;
   mr.AllocationList = &h;
   st = D3DKMTMakeResident(&mr);
   if (!WDDM_OK(st))
      goto fail_alloc;
   if (st == STATUS_PENDING)
      wddm_wait_paging(w, mr.PagingFenceValue);

   map.hPagingQueue = w->paging_queue;
   map.MinimumAddress = ELISH_GPU_VA_MIN;
   map.MaximumAddress = ELISH_GPU_VA_MAX - 1;
   map.hAllocation = h;
   map.SizeInPages = size >> 12;
   map.Protection.Write = 1;
   st = D3DKMTMapGpuVirtualAddress(&map);
   if (!WDDM_OK(st))
      goto fail_alloc;
   wddm_wait_paging(w, map.PagingFenceValue);
   {
      static unsigned traced;
      if (traced < 48) {
         traced++;
         el_trace("bo %s: size 0x%llx alloc 0x%x va 0x%llx (resident/map ok)", name ? name : "?",
                  (unsigned long long)size, h, (unsigned long long)map.VirtualAddress);
      }
   }

   {
      struct tu_bo *bo = tu_device_lookup_bo(dev, h);
      assert(bo && bo->gem_handle == 0);
      *bo = (struct tu_bo) {
         .gem_handle = h,
         .size = size,
         .iova = map.VirtualAddress,
         .name = tu_debug_bos_add(dev, size, name),
         .refcnt = 1,
         .base = base,
         .wddm_resource = resource,
         .wddm_global_share = global_share,
      };
      tu_dump_bo_init(dev, bo);
      *out_bo = bo;
      TU_RMV(bo_allocate, dev, bo);
   }
   return VK_SUCCESS;

fail_alloc:
   el_trace("bo: residency/map = 0x%lx (size 0x%llx)", (unsigned long)st,
            (unsigned long long)size);
   wddm_destroy_alloc(w, h, resource);
   return vk_errorf(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY, "tu_wddm: residency/map 0x%lx",
                    (unsigned long)st);
}

static VkResult
wddm_bo_init_dmabuf(struct tu_device *dev, struct tu_bo **out_bo, uint64_t size,
                    enum tu_bo_alloc_flags flags, int prime_fd)
{
   return vk_error(dev, VK_ERROR_INVALID_EXTERNAL_HANDLE);
}

/* elish D2k: open a shared resource made by another process (or this one): global KMT
 * handle (D3DKMTOpenResource2) or NT handle (D3DKMTOpenResourceFromNtHandle).  Our
 * resources have one allocation whose private driver data starts with its size. */
static VkResult
wddm_bo_init_win32(struct tu_device *dev, struct tu_bo **out_bo, uint64_t size, void *handle,
                   bool kmt)
{
   struct tu_wddm_device *w = wddm_dev(dev);
   NTSTATUS st;
   UINT num_allocs, runtime_size, res_size, total_size;

   if (kmt) {   /* Explicit token from the Elish KMD-owned framebuffer window only. */
      VkResult r = wddm_bo_init_ext(dev, out_bo, size, handle);
      if (r != VK_INCOMPLETE)
         return r;
   }

   if (kmt) {
      D3DKMT_QUERYRESOURCEINFO q = {};
      q.hDevice = w->device;
      q.hGlobalShare = (D3DKMT_HANDLE)(uintptr_t)handle;
      st = D3DKMTQueryResourceInfo(&q);
      if (!WDDM_OK(st)) {
         el_trace("import: QueryResourceInfo(0x%x) = 0x%lx", q.hGlobalShare, (unsigned long)st);
         return vk_error(dev, VK_ERROR_INVALID_EXTERNAL_HANDLE);
      }
      num_allocs = q.NumAllocations;
      runtime_size = q.PrivateRuntimeDataSize;
      res_size = q.ResourcePrivateDriverDataSize;
      total_size = q.TotalPrivateDriverDataSize;
   } else {
      D3DKMT_QUERYRESOURCEINFOFROMNTHANDLE q = {};
      q.hDevice = w->device;
      q.hNtHandle = (HANDLE)handle;
      st = D3DKMTQueryResourceInfoFromNtHandle(&q);
      if (!WDDM_OK(st)) {
         el_trace("import: QueryResourceInfoFromNtHandle(%p) = 0x%lx", handle, (unsigned long)st);
         return vk_error(dev, VK_ERROR_INVALID_EXTERNAL_HANDLE);
      }
      num_allocs = q.NumAllocations;
      runtime_size = q.PrivateRuntimeDataSize;
      res_size = q.ResourcePrivateDriverDataSize;
      total_size = q.TotalPrivateDriverDataSize;
   }
   if (num_allocs != 1) {
      el_trace("import: %u allocations (only 1 supported)", num_allocs);
      return vk_error(dev, VK_ERROR_INVALID_EXTERNAL_HANDLE);
   }

   uint8_t *runtime = (uint8_t *)calloc(1, runtime_size + 16);
   uint8_t *resdata = (uint8_t *)calloc(1, res_size + 16);
   uint8_t *total = (uint8_t *)calloc(1, total_size + 16);
   D3DDDI_OPENALLOCATIONINFO2 oai = {};
   D3DKMT_HANDLE resource = 0;
   if (!runtime || !resdata || !total) {
      free(runtime); free(resdata); free(total);
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
   }

   if (kmt) {
      D3DKMT_OPENRESOURCE o = {};
      o.hDevice = w->device;
      o.hGlobalShare = (D3DKMT_HANDLE)(uintptr_t)handle;
      o.NumAllocations = 1;
      o.pOpenAllocationInfo2 = &oai;
      o.pPrivateRuntimeData = runtime;
      o.PrivateRuntimeDataSize = runtime_size;
      o.pResourcePrivateDriverData = resdata;
      o.ResourcePrivateDriverDataSize = res_size;
      o.pTotalPrivateDriverDataBuffer = total;
      o.TotalPrivateDriverDataBufferSize = total_size;
      st = D3DKMTOpenResource2(&o);
      resource = o.hResource;
   } else {
      D3DKMT_OPENRESOURCEFROMNTHANDLE o = {};
      o.hDevice = w->device;
      o.hNtHandle = (HANDLE)handle;
      o.NumAllocations = 1;
      o.pOpenAllocationInfo2 = &oai;
      o.pPrivateRuntimeData = runtime;
      o.PrivateRuntimeDataSize = runtime_size;
      o.pResourcePrivateDriverData = resdata;
      o.ResourcePrivateDriverDataSize = res_size;
      o.pTotalPrivateDriverDataBuffer = total;
      o.TotalPrivateDriverDataBufferSize = total_size;
      st = D3DKMTOpenResourceFromNtHandle(&o);
      resource = o.hResource;
   }
   uint64_t shared_size = 0;
   if (WDDM_OK(st) && oai.pPrivateDriverData && oai.PrivateDriverDataSize >= sizeof(UINT64))
      memcpy(&shared_size, oai.pPrivateDriverData, sizeof(UINT64));
   free(runtime); free(resdata); free(total);
   if (!WDDM_OK(st) || oai.hAllocation == 0) {
      el_trace("import: OpenResource%s = 0x%lx", kmt ? "2" : "FromNtHandle", (unsigned long)st);
      return vk_error(dev, VK_ERROR_INVALID_EXTERNAL_HANDLE);
   }
   el_trace("import: %s %p -> resource 0x%x allocation 0x%x size 0x%llx (asked 0x%llx)",
            kmt ? "KMT" : "NT", handle, resource, oai.hAllocation,
            (unsigned long long)shared_size, (unsigned long long)size);
   if (shared_size == 0)
      shared_size = align64(size, 4096);
   return wddm_bo_setup(dev, NULL, out_bo, oai.hAllocation, shared_size, resource, 0,
                        "imported (win32)");
}

/* elish D2k: export a shareable BO: its global KMT handle, or a new NT handle. */
static VkResult
wddm_bo_export_win32(struct tu_device *dev, struct tu_bo *bo, bool kmt, void **out_handle)
{
   if (!bo->wddm_resource)
      return vk_errorf(dev, VK_ERROR_INVALID_EXTERNAL_HANDLE,
                       "tu_wddm: memory was not allocated exportable");
   if (kmt) {
      if (!bo->wddm_global_share)
         return vk_errorf(dev, VK_ERROR_INVALID_EXTERNAL_HANDLE,
                          "tu_wddm: no global share handle (allocated for NT handles)");
      *out_handle = (void *)(uintptr_t)bo->wddm_global_share;
      return VK_SUCCESS;
   }
   D3DKMT_HANDLE res = bo->wddm_resource;
   HANDLE nt = NULL;
   /* elish D2k-2: NULL object attributes failed on the tablet with STATUS_INVALID_PARAMETER;
    * pass an initialised (unnamed) OBJECT_ATTRIBUTES and try the access masks D3D12
    * (GENERIC_ALL) and DXGI (DXGI_SHARED_RESOURCE_READ | WRITE) use. */
   OBJECT_ATTRIBUTES oa;
   memset(&oa, 0, sizeof oa);
   oa.Length = sizeof oa;
   static const DWORD access[] = { 0x10000000u /* GENERIC_ALL */, 0x80000000u | 0x1u };
   NTSTATUS st = (NTSTATUS)0xC000000DL;
   for (unsigned i = 0; i < ARRAY_SIZE(access) && nt == NULL; i++) {
      st = D3DKMTShareObjects(1, &res, &oa, access[i], &nt);
      el_trace("export: ShareObjects(resource 0x%x, access 0x%lx) = 0x%lx, handle %p", res,
               (unsigned long)access[i], (unsigned long)st, nt);
      if (!WDDM_OK(st))
         nt = NULL;
   }
   if (!WDDM_OK(st) || nt == NULL)
      return vk_error(dev, VK_ERROR_TOO_MANY_OBJECTS);
   *out_handle = nt;
   return VK_SUCCESS;
}

static int
wddm_bo_export_dmabuf(struct tu_device *dev, struct tu_bo *bo)
{
   return -1;
}

static VkResult
wddm_bo_map(struct tu_device *dev, struct tu_bo *bo, void *placed_addr)
{
   struct tu_wddm_device *w = wddm_dev(dev);

   if (placed_addr != NULL || wddm_bo_is_ext(bo))
      return vk_error(dev, VK_ERROR_MEMORY_MAP_FAILED);   /* KMD-owned framebuffer BO has no per-process CPU map */

   D3DKMT_LOCK2 lock = {};
   lock.hDevice = w->device;
   lock.hAllocation = bo->gem_handle;
   NTSTATUS st = D3DKMTLock2(&lock);
   if (!WDDM_OK(st) || lock.pData == NULL)
      return vk_errorf(dev, VK_ERROR_MEMORY_MAP_FAILED, "tu_wddm: Lock2 0x%lx", (unsigned long)st);

   bo->map = lock.pData;
   bo->never_unmap = true;     /* unlocked in bo_finish (see tu_bo_unmap) */
   TU_RMV(bo_map, dev, bo);
   return VK_SUCCESS;
}

static void
wddm_bo_allow_dump(struct tu_device *dev, struct tu_bo *bo)
{
}

static void
wddm_bo_finish(struct tu_device *dev, struct tu_bo *bo)
{
   struct tu_wddm_device *w = wddm_dev(dev);

   assert(bo->gem_handle);
   if (!p_atomic_dec_zero(&bo->refcnt))
      return;

   tu_debug_bos_del(dev, bo);
   tu_dump_bo_del(dev, bo);

   if (wddm_bo_is_ext(bo)) {       /* The KMD owns the fixed framebuffer VA mapping. */
      const unsigned slot = bo->gem_handle - ELISH_EXT_TOKEN_BASE;
      TU_RMV(bo_destroy, dev, bo);
      memset(bo, 0, sizeof(*bo));
      InterlockedAnd(&elish_ext[slot].state, ~2);
      return;
   }

   D3DKMT_HANDLE h = bo->gem_handle;
   D3DKMT_HANDLE resource = bo->wddm_resource;   /* elish D2k */
   uint64_t iova = bo->iova, size = bo->size;
   bool mapped = bo->map != NULL;

   if (mapped)
      TU_RMV(bo_unmap, dev, bo);
   TU_RMV(bo_destroy, dev, bo);
   memset(bo, 0, sizeof(*bo));   /* tells the sparse array the entry is free */

   /* elish D1b-6z10: queued GPU work may still read it (or its VA): free once the fence passes */
   struct wddm_pending_free p = {};
   p.h = h;
   p.resource = resource;
   p.iova = iova;
   p.size = size;
   p.mapped = mapped;
   const D3DKMT_HANDLE adapter = dev->physical_device->wddm->adapter;
   mtx_lock(&w->submit_mtx);
   p.fence = w->fence_value;
   mtx_unlock(&w->submit_mtx);
   if (p.fence == 0 || *w->fence_cpu >= p.fence) {
      wddm_free_now(w, adapter, &p);
   } else {
      mtx_lock(&w->free_mtx);
      util_dynarray_append(&w->pending_frees, p);
      mtx_unlock(&w->free_mtx);
   }
   wddm_drain_frees(w, adapter, false);
}

static VkResult
wddm_sparse_vma_init(struct tu_device *dev, struct vk_object_base *base,
                     struct tu_sparse_vma *out_vma, uint64_t *out_iova,
                     enum tu_sparse_vma_flags flags, uint64_t size, uint64_t client_iova)
{
   return vk_error(dev, VK_ERROR_FEATURE_NOT_PRESENT);
}

static void
wddm_sparse_vma_finish(struct tu_device *dev, struct tu_sparse_vma *vma)
{
}

/* ---- submission -------------------------------------------------------------------- */

struct tu_wddm_queue_submit {
   struct util_dynarray ibs;   /* struct elish_ib */
};

static void *
wddm_submit_create(struct tu_device *dev)
{
   struct tu_wddm_queue_submit *s = (struct tu_wddm_queue_submit *)
      vk_zalloc(&dev->vk.alloc, sizeof(*s), 8, VK_SYSTEM_ALLOCATION_SCOPE_DEVICE);
   if (s != NULL)
      util_dynarray_init(&s->ibs, NULL);
   return s;
}

static void
wddm_submit_finish(struct tu_device *dev, void *_submit)
{
   struct tu_wddm_queue_submit *s = (struct tu_wddm_queue_submit *)_submit;
   util_dynarray_fini(&s->ibs);
   vk_free(&dev->vk.alloc, s);
}

static void
wddm_submit_add_entries(struct tu_device *dev, void *_submit, struct tu_cs_entry *entries,
                        unsigned num_entries)
{
   struct tu_wddm_queue_submit *s = (struct tu_wddm_queue_submit *)_submit;
   for (unsigned i = 0; i < num_entries; i++) {
      struct elish_ib ib = {};
      ib.iova = entries[i].bo->iova + entries[i].offset;
      ib.dwords = entries[i].size / 4;
      util_dynarray_append(&s->ibs, ib);
   }
}

static void
wddm_submit_add_bind(struct tu_device *dev, void *_submit, struct tu_sparse_vma *vma,
                     uint64_t vma_offset, struct tu_bo *bo, uint64_t bo_offset, uint64_t size)
{
   UNREACHABLE("tu_wddm: sparse binding is not advertised");
}

/* Waits on the CPU until the monitored fence reaches value. */
static VkResult
wddm_fence_wait(struct tu_wddm_device *w, UINT64 value, uint64_t timeout_ns)
{
   if (*w->fence_cpu >= value)
      return VK_SUCCESS;
   if (timeout_ns == 0)   /* elish D1b-6z10: status queries (zink polls batch completion) */
      return VK_TIMEOUT;

   HANDLE ev = wddm_thread_event();
   D3DKMT_WAITFORSYNCHRONIZATIONOBJECTFROMCPU wait = {};
   wait.hDevice = w->device;
   wait.ObjectCount = 1;
   wait.ObjectHandleArray = &w->fence;
   wait.FenceValueArray = &value;
   wait.hAsyncEvent = ev ? ev : w->fence_event;
   NTSTATUS st = D3DKMTWaitForSynchronizationObjectFromCpu(&wait);
   if (WDDM_OK(st)) {
      DWORD ms = timeout_ns >= (uint64_t)INFINITE * 1000000ull ? INFINITE
                                                               : (DWORD)((timeout_ns + 999999ull) / 1000000ull);
      WaitForSingleObject(wait.hAsyncEvent, ms);
   }
   /* Fall back to polling the CPU-visible value (also covers a failed wait call). */
   uint64_t start = os_time_get_nano();
   while (*w->fence_cpu < value) {
      if (os_time_get_nano() - start >= timeout_ns)
         return VK_TIMEOUT;
      Sleep(1);
   }
   return VK_SUCCESS;
}

static VkResult
wddm_queue_submit(struct tu_queue *queue, void *_submit,
                  struct vk_sync_wait *waits, uint32_t wait_count,
                  struct vk_sync_signal *signals, uint32_t signal_count,
                  struct tu_u_trace_submission_data *u_trace_submission_data)
{
   struct tu_device *dev = queue->device;
   struct tu_wddm_device *w = wddm_dev(dev);
   struct tu_wddm_queue_submit *s = (struct tu_wddm_queue_submit *)_submit;
   VkResult result = VK_SUCCESS;

   /* Waits (D1b-6z10): the one context runs submissions in order, so an object already given a
    * fence value by an earlier submission needs no GPU wait; one with no submission yet can only be
    * about to get one from another thread - wait until it is pending. */
   for (uint32_t i = 0; i < wait_count; i++) {
      /* elish W3f: WSI acquire hands out vk_sync_dummy semaphores (already "signalled"),
       * and the runtime passes them through: only our own type has a flag to wait on. */
      if (waits[i].sync->type != &wddm_sync_type)
         continue;
      result = wddm_sync_wait_one(w, container_of(waits[i].sync, struct wddm_syncobj, vk),
                                  os_time_get_absolute_timeout(10ull * 1000000000ull), true);
      if (result != VK_SUCCESS)
         return vk_device_set_lost(&dev->vk, "tu_wddm: wait semaphore never signalled");
   }

   unsigned n = util_dynarray_num_elements(&s->ibs, struct elish_ib);
   if (n != 0) {
      const struct elish_ib *ibs = util_dynarray_element(&s->ibs, struct elish_ib, 0);
      struct elish_submit *priv = (struct elish_submit *)calloc(1, sizeof(*priv));
      if (priv == NULL)
         return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);

      mtx_lock(&w->submit_mtx);
      for (unsigned first = 0; first < n && result == VK_SUCCESS;
           first += ELISH_SUBMIT_MAX_IBS) {
         unsigned count = MIN2(n - first, ELISH_SUBMIT_MAX_IBS);
         priv->magic = ELISH_SUBMIT_MAGIC;
         priv->count = count;
         memcpy(priv->ibs, &ibs[first], count * sizeof(struct elish_ib));

         D3DKMT_SUBMITCOMMAND sc = {};
         sc.Commands = ibs[first].iova;
         sc.CommandLength = ibs[first].dwords * 4u;
         sc.BroadcastContextCount = 1;
         sc.BroadcastContext[0] = w->context;
         sc.pPrivateDriverData = priv;
         sc.PrivateDriverDataSize = sizeof(*priv);
         NTSTATUS st = D3DKMTSubmitCommand(&sc);
         {
            static unsigned traced;
            if (traced < 64 || !WDDM_OK(st)) {
               traced++;
               el_trace("submit: %u ibs (first 0x%llx, %u dw) = 0x%lx", count,
                        (unsigned long long)ibs[first].iova, ibs[first].dwords, (unsigned long)st);
            }
         }
         if (!WDDM_OK(st))
            result = vk_device_set_lost(&dev->vk, "tu_wddm: SubmitCommand 0x%lx",
                                        (unsigned long)st);
      }

      UINT64 value = 0;
      if (result == VK_SUCCESS) {
         value = ++w->fence_value;
         D3DKMT_SIGNALSYNCHRONIZATIONOBJECTFROMGPU2 sig = {};
         sig.ObjectCount = 1;
         sig.ObjectHandleArray = &w->fence;
         sig.BroadcastContextCount = 1;
         sig.BroadcastContextArray = &w->context;
         sig.MonitoredFenceValueArray = &value;
         NTSTATUS st = D3DKMTSignalSynchronizationObjectFromGpu2(&sig);
         if (!WDDM_OK(st) || value <= 4)
            el_trace("submit: SignalFromGpu2 value %llu = 0x%lx", (unsigned long long)value,
                     (unsigned long)st);
         if (!WDDM_OK(st))
            result = vk_device_set_lost(&dev->vk, "tu_wddm: SignalFromGpu2 0x%lx",
                                        (unsigned long)st);
      }
      mtx_unlock(&w->submit_mtx);
      free(priv);

      if (result == VK_SUCCESS && wddm_sync_submit_mode()) {
         result = wddm_fence_wait(w, value, (uint64_t)WDDM_SUBMIT_TIMEOUT_MS * 1000000ull);
         if (result != VK_SUCCESS || value <= 4)
            el_trace("submit: fence %llu wait = %d (cpu value %llu)", (unsigned long long)value,
                     (int)result, (unsigned long long)*w->fence_cpu);
         if (result != VK_SUCCESS)
            result = vk_device_set_lost(&dev->vk, "tu_wddm: GPU did not finish (fence 0x%llx)",
                                        (unsigned long long)value);
      }
      if (result == VK_SUCCESS) {
         p_atomic_set(&queue->fence, (int)value);
         for (uint32_t i = 0; i < signal_count; i++) {
            if (signals[i].sync->type == &wddm_sync_type)
               container_of(signals[i].sync, struct wddm_syncobj, vk)->value = value;
         }
      }
      wddm_drain_frees(w, dev->physical_device->wddm->adapter, false);
      return result;
   }

   /* no command buffers: the signals complete with everything submitted before (in order) */
   if (result == VK_SUCCESS) {
      mtx_lock(&w->submit_mtx);
      const UINT64 last = w->fence_value;
      mtx_unlock(&w->submit_mtx);
      for (uint32_t i = 0; i < signal_count; i++) {
         if (signals[i].sync->type != &wddm_sync_type)
            continue;
         struct wddm_syncobj *s = container_of(signals[i].sync, struct wddm_syncobj, vk);
         if (last == 0 || *w->fence_cpu >= last)
            s->signaled = true;
         else
            s->value = last;
      }
   }
   return result;
}

static VkResult
wddm_queue_wait_fence(struct tu_queue *queue, uint32_t fence, uint64_t timeout_ns)
{
   return wddm_fence_wait(wddm_dev(queue->device), fence, timeout_ns);
}

static const struct tu_knl wddm_knl_funcs = {
   .name = "wddm",

   .device_init = wddm_device_init,
   .device_finish = wddm_device_finish,
   .device_get_gpu_timestamp = wddm_device_get_gpu_timestamp,
   .device_get_suspend_count = wddm_device_get_suspend_count,
   .device_check_status = wddm_device_check_status,
   .submitqueue_new = wddm_submitqueue_new,
   .submitqueue_close = wddm_submitqueue_close,
   .bo_init = wddm_bo_init,
   .bo_init_dmabuf = wddm_bo_init_dmabuf,
   .bo_export_dmabuf = wddm_bo_export_dmabuf,
   .bo_init_win32 = wddm_bo_init_win32,     /* elish D2k */
   .bo_export_win32 = wddm_bo_export_win32,
   .bo_map = wddm_bo_map,
   .bo_allow_dump = wddm_bo_allow_dump,
   .bo_finish = wddm_bo_finish,
   .submit_create = wddm_submit_create,
   .submit_finish = wddm_submit_finish,
   .submit_add_entries = wddm_submit_add_entries,
   .submit_add_bind = wddm_submit_add_bind,
   .queue_submit = wddm_queue_submit,
   .queue_wait_fence = wddm_queue_wait_fence,
   .sparse_vma_init = wddm_sparse_vma_init,
   .sparse_vma_finish = wddm_sparse_vma_finish,
};

/* ---- adapter ----------------------------------------------------------------------- */

static bool
wddm_find_adapter(struct tu_wddm_physical_device *pw)
{
   D3DKMT_ADAPTERINFO adapters[16];
   D3DKMT_ENUMADAPTERS2 en = {};
   en.NumAdapters = ARRAY_SIZE(adapters);
   en.pAdapters = adapters;
   el_trace("EnumAdapters2 ...");
   NTSTATUS est = D3DKMTEnumAdapters2(&en);
   el_trace("EnumAdapters2 = 0x%lx, adapters %lu", (unsigned long)est, (unsigned long)en.NumAdapters);
   if (!WDDM_OK(est))
      return false;

   bool found = false;
   for (ULONG i = 0; i < en.NumAdapters; i++) {
      struct elish_adapter_info info = {};
      D3DKMT_QUERYADAPTERINFO q = {};
      q.hAdapter = adapters[i].hAdapter;
      q.Type = KMTQAITYPE_UMDRIVERPRIVATE;
      q.pPrivateDriverData = &info;
      q.PrivateDriverDataSize = sizeof(info);
      el_trace("adapter %lu: handle 0x%x luid %08lx, query private ...", (unsigned long)i,
               adapters[i].hAdapter, (unsigned long)adapters[i].AdapterLuid.LowPart);
      NTSTATUS st = D3DKMTQueryAdapterInfo(&q);
      el_trace("adapter %lu: query = 0x%lx, magic 0x%x chip 0x%x", (unsigned long)i,
               (unsigned long)st, info.magic, info.chip_id);
      if (!found && WDDM_OK(st) && info.magic == 0x454c4750u) {
         pw->adapter = adapters[i].hAdapter;
         pw->luid = adapters[i].AdapterLuid;
         pw->info = info;
         found = true;
      } else {
         D3DKMT_CLOSEADAPTER c = {};
         c.hAdapter = adapters[i].hAdapter;
         D3DKMTCloseAdapter(&c);
      }
   }
   return found;
}

VkResult
tu_knl_wddm_load(struct tu_instance *instance)
{
   el_trace("load: start");
   if (instance->vk.enabled_extensions.KHR_display)
      return vk_errorf(instance, VK_ERROR_INITIALIZATION_FAILED, "tu_wddm: no KHR_display");

   struct tu_wddm_physical_device *pw = (struct tu_wddm_physical_device *)
      vk_zalloc(&instance->vk.alloc, sizeof(*pw), 8, VK_SYSTEM_ALLOCATION_SCOPE_INSTANCE);
   if (pw == NULL)
      return vk_error(instance, VK_ERROR_OUT_OF_HOST_MEMORY);
   if (!wddm_find_adapter(pw)) {
      el_trace("load: no elish adapter");
      vk_free(&instance->vk.alloc, pw);
      return VK_ERROR_INCOMPATIBLE_DRIVER;
   }

   struct tu_physical_device *device = (struct tu_physical_device *)
      vk_zalloc(&instance->vk.alloc, sizeof(*device), 8, VK_SYSTEM_ALLOCATION_SCOPE_INSTANCE);
   if (device == NULL) {
      vk_free(&instance->vk.alloc, pw);
      return vk_error(instance, VK_ERROR_OUT_OF_HOST_MEMORY);
   }

   /* First version: no GMEM (the KMD/PEP does not program UCHE_GMEM_RANGE) and no UBWC
    * (the NC_MODE bank registers are not set); ELISH_TU_FULL=1 lifts both. */
   if (!debug_get_bool_option("ELISH_TU_FULL", false)) {
      tu_env.start_debug |= TU_DEBUG_SYSMEM | TU_DEBUG_NOUBWC;
      tu_env.debug.fetch_or(TU_DEBUG_SYSMEM | TU_DEBUG_NOUBWC, std::memory_order_acq_rel);
   }

   device->instance = instance;
   device->wddm = pw;
   device->master_fd = -1;
   device->local_fd = -1;
   device->kgsl_dma_fd = -1;
   snprintf(device->fd_path, ARRAY_SIZE(device->fd_path), "wddm");

   device->dev_id.gpu_id = 650;
   device->dev_id.chip_id = pw->info.chip_id ? pw->info.chip_id : 0x06050002u;
   device->gmem_size = debug_get_num_option("TU_GMEM", pw->info.gmem_size ? pw->info.gmem_size
                                                                           : 0x100000);
   device->gmem_base = 0x100000;
   device->uche_trap_base = 0x1fffffffff000ull;   /* = the PEP's UCHE_TRAP_BASE */
   device->has_raytracing = false;
   device->submitqueue_priority_count = 1;

   device->timeline_type = vk_sync_timeline_get_type(&wddm_sync_type);
   device->sync_types[0] = &wddm_sync_type;
   device->sync_types[1] = &device->timeline_type.sync;
   device->sync_types[2] = NULL;

   /* The KMD's aperture segment is 512 MB; leave room for dxgkrnl's own needs. */
   /* elish V3: turnip's own budget was the limit, not the KMD: Wallpaper Engine (4K video:
    * 33 MB RGBA + 12 MB NV12 textures, shared ones counted once per import) got "out of heap"
    * from turnip with no CreateAllocation2 failure.  The KMD's CreateAllocation2 is the real
    * arbiter (and logs), so turnip only keeps a loose 1 GB guard.  ELISH_TU_HEAP_MB overrides. */
   device->heap.size = (uint64_t)debug_get_num_option("ELISH_TU_HEAP_MB", 1024) * 1024 * 1024;
   device->heap.used = 0u;
   device->heap.flags = VK_MEMORY_HEAP_DEVICE_LOCAL_BIT;

   device->has_set_iova = false;
   /* elish W5b: advertise a second, HOST_CACHED | HOST_COHERENT memory type.  It is the same
    * aperture memory (bo_init ignores the property; the CPU mapping is not actually cached, so
    * reads are slow but correct: COHERENT is the correctness property, CACHED only a hint).
    * D3D12 READBACK heaps (vkd3d-proton) and many apps ask for HOST_CACHED; W5a's readback
    * buffer failed with E_OUTOFMEMORY when only the uncached type existed. */
   device->has_cached_coherent_memory = true;
   device->has_cached_non_coherent_memory = false;
   device->has_sparse = false;
   device->has_sparse_prr = false;
   device->has_lazy_bos = false;
   device->va_start = ELISH_GPU_VA_MIN;
   device->va_size = ELISH_GPU_VA_MAX - ELISH_GPU_VA_MIN;
   device->has_preemption = false;
   device->is_perf_cntr_selectable = false;

   /* a650 on Linux msm: UBWC 3.0, highest bank bit 16 (the PEP's UCHE_MODE_CNTL matches). */
   device->ubwc_config.highest_bank_bit = 16;
   device->ubwc_config.bank_swizzle_levels = 0x6;
   device->ubwc_config.macrotile_mode = FDL_MACROTILE_4_CHANNEL;

   instance->knl = &wddm_knl_funcs;

   el_trace("load: adapter found, tu_physical_device_init ...");
   VkResult result = tu_physical_device_init(device, instance);
   el_trace("load: tu_physical_device_init = %d", (int)result);
   if (result != VK_SUCCESS) {
      vk_free(&instance->vk.alloc, device);
      vk_free(&instance->vk.alloc, pw);
      return result;
   }

   list_addtail(&device->vk.link, &instance->vk.physical_devices.list);
   return VK_SUCCESS;
}
