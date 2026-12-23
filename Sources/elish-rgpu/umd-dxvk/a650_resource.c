#include "a650_vk_bootstrap.h"
/*
 * Adreno 650 Pure-DXVK WDDM D3D11 UMD 鈥?Zero-Copy Shared/Primary Resource Management
 * SPDX-License-Identifier: AGPL-3.0-or-later
 * Adapted from Droid-VM/virtio-d3d11 resource.c for the Elish elishrgpu.sys KMD + Mesa 26.2.7 Turnip.
 */
#define INITGUID
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdlib.h>
#include <string.h>

#include "a650_d11_common.h"
#include "a650_dxvk.h"

/* =========================================================================
 * WDDM 2.0+ Explicit Residency (MakeResident / Evict via Paging Queue)
 *
 * elishrgpu.sys is the Elish WDDM GpuMmu KMD; dxgmms2 enforces explicit residency
 * on every allocation referenced by a DMA buffer (including legacy BitBlt
 * D3DKMTPresent swapchains such as DXGI_SWAP_EFFECT_DISCARD / SEQUENTIAL).
 * Without MakeResident, dxgmms2 rejects the present DMA buffer with
 * "Allocation is not requested to be resident" -> DeviceState=DMAPAGEFAULT
 * (DXGI_ERROR_DEVICE_HUNG) + STATUS_GRAPHICS_PRESENT_OCCLUDED.
 * ========================================================================= */
static HRESULT a650_ensure_paging_queue_locked(A650D11Device *device) {
    if (device->base.hPagingQueue != 0)
        return S_OK;
    if (!device->base.KTCallbacks.pfnCreatePagingQueueCb ||
        !device->base.KTCallbacks.pfnMakeResidentCb) {
        return S_FALSE;
    }
    if (device->base.PagingQueueTried)
        return E_FAIL;
    device->base.PagingQueueTried = TRUE;

    D3DDDICB_CREATEPAGINGQUEUE cpq = {0};
    cpq.Priority             = D3DDDI_PAGINGQUEUE_PRIORITY_NORMAL;
    cpq.PhysicalAdapterIndex = 0u;
    HRESULT hr = device->base.KTCallbacks.pfnCreatePagingQueueCb(device->base.hRTDevice.handle, &cpq);
    if (FAILED(hr) || cpq.hPagingQueue == 0) {
        A650_WARN("CreatePagingQueueCb failed hr=0x%08lx pq=0x%x",
                  (unsigned long)hr, (unsigned)cpq.hPagingQueue);
        return FAILED(hr) ? hr : E_FAIL;
    }

    device->base.hPagingQueue  = cpq.hPagingQueue;
    device->base.PagingFenceVa = (volatile const UINT64 *)cpq.FenceValueCPUVirtualAddress;
    device->hPagingSyncObj     = cpq.hSyncObject;
    A650_INFO("CreatePagingQueueCb ready: pq=0x%x sync=0x%x va=%p",
              (unsigned)cpq.hPagingQueue, (unsigned)cpq.hSyncObject, cpq.FenceValueCPUVirtualAddress);
    return S_OK;
}

HRESULT a650_make_resident(A650D11Device *device, D3DKMT_HANDLE hAlloc) {
    if (!device || hAlloc == 0)
        return S_OK;
    if (!device->base.KTCallbacks.pfnMakeResidentCb)
        return S_OK;

    if (device->base.presentLockInit)
        EnterCriticalSection(&device->base.kmCtxLock);
    HRESULT pq_hr = a650_ensure_paging_queue_locked(device);
    D3DKMT_HANDLE pq = device->base.hPagingQueue;
    D3DKMT_HANDLE sync_obj = device->hPagingSyncObj;
    volatile const UINT64 *fence_va = device->base.PagingFenceVa;
    if (device->base.presentLockInit)
        LeaveCriticalSection(&device->base.kmCtxLock);

    if (FAILED(pq_hr))
        return pq_hr;
    if (pq == 0)
        return S_OK;

    D3DDDI_MAKERESIDENT mr = {0};
    mr.hPagingQueue          = pq;
    mr.NumAllocations        = 1u;
    mr.AllocationList        = &hAlloc;
    mr.Flags.CantTrimFurther = 1u;
    mr.Flags.MustSucceed     = 1u;

    HRESULT hr = device->base.KTCallbacks.pfnMakeResidentCb(device->base.hRTDevice.handle, &mr);
    if (hr == E_PENDING) {
        if (device->base.KTCallbacks.pfnWaitForSynchronizationObjectFromCpuCb && sync_obj != 0) {
            D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMCPU w = {0};
            w.ObjectCount       = 1u;
            w.ObjectHandleArray = &sync_obj;
            w.FenceValueArray   = &mr.PagingFenceValue;
            hr = device->base.KTCallbacks.pfnWaitForSynchronizationObjectFromCpuCb(
                device->base.hRTDevice.handle, &w);
        } else if (fence_va != NULL) {
            DWORD start = GetTickCount();
            while (*fence_va < mr.PagingFenceValue && (GetTickCount() - start) < 2000u)
                Sleep(0);
            hr = (*fence_va >= mr.PagingFenceValue) ? S_OK : E_FAIL;
        } else {
            hr = E_FAIL;
        }
    }
    if (FAILED(hr)) {
        A650_ERR("MakeResidentCb failed alloc=0x%x hr=0x%08lx",
                 (unsigned)hAlloc, (unsigned long)hr);
    }
    return hr;
}

void a650_evict(A650D11Device *device, D3DKMT_HANDLE hAlloc) {
    if (!device || hAlloc == 0 || !device->base.KTCallbacks.pfnEvictCb)
        return;
    D3DDDICB_EVICT ev = {0};
    ev.NumAllocations = 1u;
    ev.AllocationList = &hAlloc;
    (void)device->base.KTCallbacks.pfnEvictCb(device->base.hRTDevice.handle, &ev);
}

SIZE_T APIENTRY a650_calc_resource_size(
    D3D10DDI_HDEVICE hDevice, const D3D11DDIARG_CREATERESOURCE *pArgs)
{
    (void)hDevice; (void)pArgs;
    return sizeof(A650D11Resource);
}

SIZE_T APIENTRY a650_calc_opened_resource_size(
    D3D10DDI_HDEVICE hDevice, const D3D10DDIARG_OPENRESOURCE *pArgs)
{
    (void)hDevice; (void)pArgs;
    return sizeof(A650D11Resource);
}

static VkFormat a650_dxgi_to_vk_format(DXGI_FORMAT format) {
    switch (format) {
        case DXGI_FORMAT_R32G32B32A32_TYPELESS: return VK_FORMAT_R32G32B32A32_SFLOAT;
        case DXGI_FORMAT_R32G32B32A32_FLOAT:    return VK_FORMAT_R32G32B32A32_SFLOAT;
        case DXGI_FORMAT_R32G32B32A32_UINT:     return VK_FORMAT_R32G32B32A32_UINT;
        case DXGI_FORMAT_R32G32B32A32_SINT:     return VK_FORMAT_R32G32B32A32_SINT;
        case DXGI_FORMAT_R32G32B32_TYPELESS:    return VK_FORMAT_R32G32B32_SFLOAT;
        case DXGI_FORMAT_R32G32B32_FLOAT:       return VK_FORMAT_R32G32B32_SFLOAT;
        case DXGI_FORMAT_R32G32B32_UINT:        return VK_FORMAT_R32G32B32_UINT;
        case DXGI_FORMAT_R32G32B32_SINT:        return VK_FORMAT_R32G32B32_SINT;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: return VK_FORMAT_R16G16B16A16_SFLOAT;
        case DXGI_FORMAT_R16G16B16A16_FLOAT:    return VK_FORMAT_R16G16B16A16_SFLOAT;
        case DXGI_FORMAT_R16G16B16A16_UNORM:    return VK_FORMAT_R16G16B16A16_UNORM;
        case DXGI_FORMAT_R16G16B16A16_UINT:     return VK_FORMAT_R16G16B16A16_UINT;
        case DXGI_FORMAT_R16G16B16A16_SNORM:    return VK_FORMAT_R16G16B16A16_SNORM;
        case DXGI_FORMAT_R16G16B16A16_SINT:     return VK_FORMAT_R16G16B16A16_SINT;
        case DXGI_FORMAT_R32G32_TYPELESS:       return VK_FORMAT_R32G32_SFLOAT;
        case DXGI_FORMAT_R32G32_FLOAT:          return VK_FORMAT_R32G32_SFLOAT;
        case DXGI_FORMAT_R32G32_UINT:           return VK_FORMAT_R32G32_UINT;
        case DXGI_FORMAT_R32G32_SINT:           return VK_FORMAT_R32G32_SINT;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:  return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
        case DXGI_FORMAT_R10G10B10A2_UNORM:     return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
        case DXGI_FORMAT_R10G10B10A2_UINT:      return VK_FORMAT_A2B10G10R10_UINT_PACK32;
        case DXGI_FORMAT_R11G11B10_FLOAT:       return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:     return VK_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_R8G8B8A8_UNORM:        return VK_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:   return VK_FORMAT_R8G8B8A8_SRGB;
        case DXGI_FORMAT_R8G8B8A8_UINT:         return VK_FORMAT_R8G8B8A8_UINT;
        case DXGI_FORMAT_R8G8B8A8_SNORM:        return VK_FORMAT_R8G8B8A8_SNORM;
        case DXGI_FORMAT_R8G8B8A8_SINT:         return VK_FORMAT_R8G8B8A8_SINT;
        case DXGI_FORMAT_R16G16_TYPELESS:       return VK_FORMAT_R16G16_SFLOAT;
        case DXGI_FORMAT_R16G16_FLOAT:          return VK_FORMAT_R16G16_SFLOAT;
        case DXGI_FORMAT_R16G16_UNORM:          return VK_FORMAT_R16G16_UNORM;
        case DXGI_FORMAT_R16G16_UINT:           return VK_FORMAT_R16G16_UINT;
        case DXGI_FORMAT_R16G16_SNORM:          return VK_FORMAT_R16G16_SNORM;
        case DXGI_FORMAT_R16G16_SINT:           return VK_FORMAT_R16G16_SINT;
        case DXGI_FORMAT_R32_TYPELESS:          return VK_FORMAT_R32_UINT;
        case DXGI_FORMAT_D32_FLOAT:             return VK_FORMAT_D32_SFLOAT;
        case DXGI_FORMAT_R32_FLOAT:             return VK_FORMAT_R32_SFLOAT;
        case DXGI_FORMAT_R32_UINT:              return VK_FORMAT_R32_UINT;
        case DXGI_FORMAT_R32_SINT:              return VK_FORMAT_R32_SINT;
        case DXGI_FORMAT_R8G8_TYPELESS:         return VK_FORMAT_R8G8_UNORM;
        case DXGI_FORMAT_R8G8_UNORM:            return VK_FORMAT_R8G8_UNORM;
        case DXGI_FORMAT_R8G8_UINT:             return VK_FORMAT_R8G8_UINT;
        case DXGI_FORMAT_R8G8_SNORM:            return VK_FORMAT_R8G8_SNORM;
        case DXGI_FORMAT_R8G8_SINT:             return VK_FORMAT_R8G8_SINT;
        case DXGI_FORMAT_R16_TYPELESS:          return VK_FORMAT_R16_UINT;
        case DXGI_FORMAT_R16_FLOAT:             return VK_FORMAT_R16_SFLOAT;
        case DXGI_FORMAT_D16_UNORM:             return VK_FORMAT_D16_UNORM;
        case DXGI_FORMAT_R16_UNORM:             return VK_FORMAT_R16_UNORM;
        case DXGI_FORMAT_R16_UINT:              return VK_FORMAT_R16_UINT;
        case DXGI_FORMAT_R16_SNORM:             return VK_FORMAT_R16_SNORM;
        case DXGI_FORMAT_R16_SINT:              return VK_FORMAT_R16_SINT;
        case DXGI_FORMAT_R8_TYPELESS:           return VK_FORMAT_R8_UNORM;
        case DXGI_FORMAT_R8_UNORM:              return VK_FORMAT_R8_UNORM;
        case DXGI_FORMAT_R8_UINT:               return VK_FORMAT_R8_UINT;
        case DXGI_FORMAT_R8_SNORM:              return VK_FORMAT_R8_SNORM;
        case DXGI_FORMAT_R8_SINT:               return VK_FORMAT_R8_SINT;
        case DXGI_FORMAT_A8_UNORM:              return VK_FORMAT_A8_UNORM;
        case DXGI_FORMAT_BC1_TYPELESS:
        case DXGI_FORMAT_BC1_UNORM:             return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
        case DXGI_FORMAT_BC1_UNORM_SRGB:        return VK_FORMAT_BC1_RGBA_SRGB_BLOCK;
        case DXGI_FORMAT_BC2_TYPELESS:
        case DXGI_FORMAT_BC2_UNORM:             return VK_FORMAT_BC2_UNORM_BLOCK;
        case DXGI_FORMAT_BC2_UNORM_SRGB:        return VK_FORMAT_BC2_SRGB_BLOCK;
        case DXGI_FORMAT_BC3_TYPELESS:
        case DXGI_FORMAT_BC3_UNORM:             return VK_FORMAT_BC3_UNORM_BLOCK;
        case DXGI_FORMAT_BC3_UNORM_SRGB:        return VK_FORMAT_BC3_SRGB_BLOCK;
        case DXGI_FORMAT_BC4_TYPELESS:
        case DXGI_FORMAT_BC4_UNORM:             return VK_FORMAT_BC4_UNORM_BLOCK;
        case DXGI_FORMAT_BC4_SNORM:             return VK_FORMAT_BC4_SNORM_BLOCK;
        case DXGI_FORMAT_BC5_TYPELESS:
        case DXGI_FORMAT_BC5_UNORM:             return VK_FORMAT_BC5_UNORM_BLOCK;
        case DXGI_FORMAT_BC5_SNORM:             return VK_FORMAT_BC5_SNORM_BLOCK;
        case DXGI_FORMAT_BC6H_TYPELESS:
        case DXGI_FORMAT_BC6H_UF16:             return VK_FORMAT_BC6H_UFLOAT_BLOCK;
        case DXGI_FORMAT_BC6H_SF16:             return VK_FORMAT_BC6H_SFLOAT_BLOCK;
        case DXGI_FORMAT_BC7_TYPELESS:
        case DXGI_FORMAT_BC7_UNORM:             return VK_FORMAT_BC7_UNORM_BLOCK;
        case DXGI_FORMAT_BC7_UNORM_SRGB:        return VK_FORMAT_BC7_SRGB_BLOCK;
        case DXGI_FORMAT_B5G6R5_UNORM:          return VK_FORMAT_R5G6B5_UNORM_PACK16;
        case DXGI_FORMAT_B5G5R5A1_UNORM:        return VK_FORMAT_A1R5G5B5_UNORM_PACK16;
        case DXGI_FORMAT_B8G8R8A8_UNORM:        return VK_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_B8G8R8X8_UNORM:        return VK_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:     return VK_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:   return VK_FORMAT_B8G8R8A8_SRGB;
        case DXGI_FORMAT_B8G8R8X8_TYPELESS:     return VK_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:   return VK_FORMAT_B8G8R8A8_SRGB;
        case DXGI_FORMAT_AYUV:                  return VK_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_NV12:                  return VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
        case DXGI_FORMAT_P010:                  return VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16;
        case DXGI_FORMAT_P016:                  return VK_FORMAT_G16_B16R16_2PLANE_420_UNORM;
        case DXGI_FORMAT_420_OPAQUE:            return VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
        case DXGI_FORMAT_YUY2:                  return VK_FORMAT_G8B8G8R8_422_UNORM;
        case DXGI_FORMAT_B4G4R4A4_UNORM:        return VK_FORMAT_A4R4G4B4_UNORM_PACK16;
        default:                                return VK_FORMAT_UNDEFINED;
    }
}

#define A650_FMT_FAMILY(...) do { \
    static const VkFormat fmts[] = { __VA_ARGS__ }; \
    *vk_formats = fmts; \
    *vk_count = (uint32_t)ARRAY_SIZE(fmts); \
    return true; \
} while (0)

static bool a650_dxgi_to_vk_format_family(
    DXGI_FORMAT format, const VkFormat **vk_formats, uint32_t *vk_count)
{
    switch (format) {
        case DXGI_FORMAT_R32G32B32A32_TYPELESS:
            A650_FMT_FAMILY(VK_FORMAT_R32G32B32A32_UINT, VK_FORMAT_R32G32B32A32_SINT, VK_FORMAT_R32G32B32A32_SFLOAT);
        case DXGI_FORMAT_R32G32B32_TYPELESS:
            A650_FMT_FAMILY(VK_FORMAT_R32G32B32_UINT, VK_FORMAT_R32G32B32_SINT, VK_FORMAT_R32G32B32_SFLOAT);
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
            A650_FMT_FAMILY(VK_FORMAT_R16G16B16A16_UNORM, VK_FORMAT_R16G16B16A16_SNORM, VK_FORMAT_R16G16B16A16_UINT, VK_FORMAT_R16G16B16A16_SINT, VK_FORMAT_R16G16B16A16_SFLOAT);
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
            A650_FMT_FAMILY(VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_FORMAT_A2B10G10R10_UINT_PACK32);
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
            A650_FMT_FAMILY(VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SNORM, VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_R8G8B8A8_UINT, VK_FORMAT_R8G8B8A8_SINT);
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
            A650_FMT_FAMILY(VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB);
        case DXGI_FORMAT_R16G16_TYPELESS:
            A650_FMT_FAMILY(VK_FORMAT_R16G16_UNORM, VK_FORMAT_R16G16_SNORM, VK_FORMAT_R16G16_UINT, VK_FORMAT_R16G16_SINT, VK_FORMAT_R16G16_SFLOAT);
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8X8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8X8_TYPELESS:
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
            A650_FMT_FAMILY(VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SRGB);
        case DXGI_FORMAT_R8_TYPELESS:
            A650_FMT_FAMILY(VK_FORMAT_R8_UNORM, VK_FORMAT_R8_UINT, VK_FORMAT_R8_SNORM);
        case DXGI_FORMAT_A8_UNORM:
            A650_FMT_FAMILY(VK_FORMAT_R8_UNORM, VK_FORMAT_A8_UNORM);
        case DXGI_FORMAT_NV12:
        case DXGI_FORMAT_420_OPAQUE:
            A650_FMT_FAMILY(VK_FORMAT_G8_B8R8_2PLANE_420_UNORM, VK_FORMAT_R8_UNORM, VK_FORMAT_R8G8_UNORM, VK_FORMAT_R8_UINT, VK_FORMAT_R8G8_UINT);
        case DXGI_FORMAT_P010:
            A650_FMT_FAMILY(VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16, VK_FORMAT_R16_UNORM, VK_FORMAT_R16G16_UNORM, VK_FORMAT_R16_UINT, VK_FORMAT_R16G16_UINT);
        case DXGI_FORMAT_P016:
            A650_FMT_FAMILY(VK_FORMAT_G16_B16R16_2PLANE_420_UNORM, VK_FORMAT_R16_UNORM, VK_FORMAT_R16G16_UNORM, VK_FORMAT_R16_UINT, VK_FORMAT_R16G16_UINT);
        case DXGI_FORMAT_YUY2:
            A650_FMT_FAMILY(VK_FORMAT_G8B8G8R8_422_UNORM, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_UINT);
        default:
            return false;
    }
}

static VkSampleCountFlagBits a650_dxgi_to_vk_samples(UINT count) {
    switch (count) {
        case 0:
        case 1:  return VK_SAMPLE_COUNT_1_BIT;
        case 2:  return VK_SAMPLE_COUNT_2_BIT;
        case 4:  return VK_SAMPLE_COUNT_4_BIT;
        case 8:  return VK_SAMPLE_COUNT_8_BIT;
        case 16: return VK_SAMPLE_COUNT_16_BIT;
        default: return 0;
    }
}

static int a650_find_mem_type(A650D11Device *device, VkMemoryPropertyFlags flags, uint32_t req_bits) {
    VkPhysicalDeviceMemoryProperties2 props = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2,
    };
    device->vk_GetPhysicalDeviceMemoryProperties2(device->vk_phys, &props);
    for (uint32_t i = 0; i < props.memoryProperties.memoryTypeCount; i++) {
        if ((req_bits & (1u << i)) &&
            (props.memoryProperties.memoryTypes[i].propertyFlags & flags) == flags) {
            return (int)i;
        }
    }
    return -1;
}

static VkImageUsageFlags a650_shared_image_usage(DXGI_FORMAT fmt, UINT bind_flags) {
    if (a650_d11_is_planar_yuv((uint32_t)fmt)) {
        return VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
               VK_IMAGE_USAGE_TRANSFER_DST_BIT |
               VK_IMAGE_USAGE_SAMPLED_BIT;
    }
    if (fmt == DXGI_FORMAT_D32_FLOAT || fmt == DXGI_FORMAT_D16_UNORM) {
        return VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
               VK_IMAGE_USAGE_TRANSFER_DST_BIT |
               VK_IMAGE_USAGE_SAMPLED_BIT |
               VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    }
    if (a650_d11_is_block_compressed((uint32_t)fmt)) {
        return VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
               VK_IMAGE_USAGE_TRANSFER_DST_BIT |
               VK_IMAGE_USAGE_SAMPLED_BIT;
    }
    VkImageUsageFlags usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                              VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                              VK_IMAGE_USAGE_SAMPLED_BIT |
                              VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    /* Only set VK_IMAGE_USAGE_STORAGE_BIT when UAV is explicitly requested,
     * otherwise Turnip disables UBWC 4.0 on MUTABLE_FORMAT optimal shared images! */
    if (bind_flags & D3D11_BIND_UNORDERED_ACCESS)
        usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    return usage;
}

static VkFormat a650_resolve_vk_format(A650D11Device *device, DXGI_FORMAT format) {
    VkFormat vk_fmt = a650_dxgi_to_vk_format(format);
    if (vk_fmt == VK_FORMAT_A8_UNORM && device && device->vk_GetPhysicalDeviceFormatProperties2) {
        VkFormatProperties2 fp = { .sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2 };
        device->vk_GetPhysicalDeviceFormatProperties2(device->vk_phys, VK_FORMAT_A8_UNORM, &fp);
        const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                                          VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT |
                                          VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT;
        if ((fp.formatProperties.optimalTilingFeatures & need) != need)
            vk_fmt = VK_FORMAT_R8_UNORM;
    }
    return vk_fmt;
}

/* Create or import a dedicated external VkImage + VkDeviceMemory backed by Adreno650 GEM BO.
 * If import_bo != 0: imports existing GEM BO via OPAQUE_WIN32_KMT_BIT.
 * If import_bo == 0: allocates new shareable GEM BO and exports its handle to *out_gem_bo. */
HRESULT a650_create_or_import_vk_image(
    A650D11Device *device,
    const D3D11_TEXTURE2D_DESC1 *desc,
    VkImageTiling tiling,
    const void *image_pnext,
    uint32_t import_bo,
    VkDeviceMemory *out_memory,
    VkImage *out_image,
    uint32_t *out_gem_bo,
    uint64_t *out_alloc_size)
{
    VkFormat vk_fmt = a650_resolve_vk_format(device, desc->Format);
    VkSampleCountFlagBits samples = a650_dxgi_to_vk_samples(desc->SampleDesc.Count);
    if (vk_fmt == VK_FORMAT_UNDEFINED || samples == 0)
        return E_INVALIDARG;

    VkExternalMemoryImageCreateInfo ext_info = {
        .sType       = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
        .pNext       = image_pnext,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_KMT_BIT,
    };

    VkImageFormatListCreateInfo fmt_list = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO,
        .pNext = &ext_info,
    };

    VkImageCreateFlags img_flags = VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
    const void *ci_pnext = &ext_info;
    if (a650_dxgi_to_vk_format_family(desc->Format, &fmt_list.pViewFormats, &fmt_list.viewFormatCount)) {
        img_flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
        ci_pnext = &fmt_list;
    }

    VkImageCreateInfo img_ci = {
        .sType                 = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext                 = ci_pnext,
        .flags                 = img_flags,
        .imageType             = VK_IMAGE_TYPE_2D,
        .format                = vk_fmt,
        .extent                = { desc->Width, desc->Height, 1 },
        .mipLevels             = desc->MipLevels ? desc->MipLevels : 1u,
        .arrayLayers           = desc->ArraySize ? desc->ArraySize : 1u,
        .samples               = samples,
        .tiling                = tiling,
        .usage                 = a650_shared_image_usage(desc->Format, desc->BindFlags),
        .sharingMode           = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices   = NULL,
        .initialLayout         = VK_IMAGE_LAYOUT_UNDEFINED,
    };

    VkImage img = VK_NULL_HANDLE;
    VkResult vkr = device->vk_CreateImage(device->vk_dev, &img_ci, NULL, &img);
    if (vkr != VK_SUCCESS) {
        A650_ERR("vkCreateImage failed: fmt=%u %ux%u tiling=%d res=%s",
                 (unsigned)desc->Format, desc->Width, desc->Height, (int)tiling, a650_vk_result_str(vkr));
        return (vkr == VK_ERROR_OUT_OF_HOST_MEMORY || vkr == VK_ERROR_OUT_OF_DEVICE_MEMORY)
            ? E_OUTOFMEMORY
            : (vkr == VK_ERROR_DEVICE_LOST ? (HRESULT)0x887A0005L /* DXGI_ERROR_DEVICE_REMOVED */ : E_FAIL);
    }

    VkImageMemoryRequirementsInfo2 req_info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2,
        .image = img,
    };
    VkMemoryRequirements2 req = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2,
    };
    device->vk_GetImageMemoryRequirements2(device->vk_dev, &req_info, &req);

    int mem_idx = a650_find_mem_type(device, 0, req.memoryRequirements.memoryTypeBits);
    if (mem_idx < 0) {
        device->vk_DestroyImage(device->vk_dev, img, NULL);
        return E_FAIL;
    }

    VkMemoryDedicatedAllocateInfo dedicated = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
        .image = img,
    };
    VkExportMemoryAllocateInfo export_info = {
        .sType       = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO,
        .pNext       = &dedicated,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_KMT_BIT,
    };
    VkImportMemoryWin32HandleInfoKHR import_info = {
        .sType      = VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR,
        .pNext      = &dedicated,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_KMT_BIT,
        .handle     = (HANDLE)(uintptr_t)import_bo,
    };

    VkMemoryAllocateInfo alloc_ci = {
        .sType           = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext           = (import_bo != 0u) ? (const void *)&import_info : (const void *)&export_info,
        .allocationSize  = req.memoryRequirements.size,
        .memoryTypeIndex = (uint32_t)mem_idx,
    };

    VkDeviceMemory mem = VK_NULL_HANDLE;
    vkr = device->vk_AllocateMemory(device->vk_dev, &alloc_ci, NULL, &mem);
    if (vkr != VK_SUCCESS) {
        A650_ERR("vkAllocateMemory(import=%u size=%llu) failed: %s",
                 import_bo, (unsigned long long)req.memoryRequirements.size, a650_vk_result_str(vkr));
        device->vk_DestroyImage(device->vk_dev, img, NULL);
        /* Never map VK_ERROR_INVALID_EXTERNAL_HANDLE to E_OUTOFMEMORY: dwmcore.dll calls
         * TerminateProcessOnMemoryExhaustion (0xC00001AD) on E_OUTOFMEMORY from OpenResource! */
        if (vkr == VK_ERROR_OUT_OF_HOST_MEMORY || vkr == VK_ERROR_OUT_OF_DEVICE_MEMORY)
            return E_OUTOFMEMORY;
        if (vkr == VK_ERROR_DEVICE_LOST)
            return (HRESULT)0x887A0005L /* DXGI_ERROR_DEVICE_REMOVED */;
        if (vkr == VK_ERROR_INVALID_EXTERNAL_HANDLE)
            return E_INVALIDARG;
        return E_FAIL;
    }

    VkBindImageMemoryInfo bind_info = {
        .sType        = VK_STRUCTURE_TYPE_BIND_IMAGE_MEMORY_INFO,
        .image        = img,
        .memory       = mem,
        .memoryOffset = 0,
    };
    vkr = device->vk_BindImageMemory2(device->vk_dev, 1, &bind_info);
    if (vkr != VK_SUCCESS) {
        A650_ERR("vkBindImageMemory2 failed: %s", a650_vk_result_str(vkr));
        device->vk_FreeMemory(device->vk_dev, mem, NULL);
        device->vk_DestroyImage(device->vk_dev, img, NULL);
        return (vkr == VK_ERROR_OUT_OF_HOST_MEMORY || vkr == VK_ERROR_OUT_OF_DEVICE_MEMORY)
            ? E_OUTOFMEMORY
            : (vkr == VK_ERROR_DEVICE_LOST ? (HRESULT)0x887A0005L /* DXGI_ERROR_DEVICE_REMOVED */ : E_FAIL);
    }

    if (import_bo == 0u && out_gem_bo != NULL) {
        VkMemoryGetWin32HandleInfoKHR get_h = {
            .sType      = VK_STRUCTURE_TYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR,
            .memory     = mem,
            .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_KMT_BIT,
        };
        HANDLE raw_h = NULL;
        vkr = device->vk_GetMemoryWin32HandleKHR(device->vk_dev, &get_h, &raw_h);
        if (vkr != VK_SUCCESS || raw_h == NULL) {
            A650_ERR("vkGetMemoryWin32HandleKHR failed: %s", a650_vk_result_str(vkr));
            device->vk_FreeMemory(device->vk_dev, mem, NULL);
            device->vk_DestroyImage(device->vk_dev, img, NULL);
            if (vkr == VK_ERROR_OUT_OF_HOST_MEMORY || vkr == VK_ERROR_OUT_OF_DEVICE_MEMORY)
                return E_OUTOFMEMORY;
            if (vkr == VK_ERROR_DEVICE_LOST)
                return (HRESULT)0x887A0005L /* DXGI_ERROR_DEVICE_REMOVED */;
            if (vkr == VK_ERROR_INVALID_EXTERNAL_HANDLE)
                return E_INVALIDARG;
            return E_FAIL;
        }
        *out_gem_bo = (uint32_t)(uintptr_t)raw_h;
    }

    *out_image = img;
    *out_memory = mem;
    if (out_alloc_size)
        *out_alloc_size = req.memoryRequirements.size;
    return S_OK;
}

static void a650_upload_initial_subresources(
    A650D11Device *device, ID3D11Resource *res,
    const D3D11_SUBRESOURCE_DATA *init_data, size_t count)
{
    for (size_t i = 0; i < count; i++) {
        ID3D11DeviceContext1_UpdateSubresource(
            device->base.pCtx1, res, (UINT)i, NULL,
            init_data[i].pSysMem, init_data[i].SysMemPitch, init_data[i].SysMemSlicePitch);
    }
    if (FAILED(DXVK_IDXGIVkInteropDevice1_FlushRenderingCommands(device->base.pDev1)))
        ID3D11DeviceContext1_Flush(device->base.pCtx1);
}

static uint32_t a650_ddi_shared_misc_flags(UINT ddi_misc) {
    uint32_t out = 0u;
    if (ddi_misc & D3D10_DDI_RESOURCE_MISC_SHARED)
        out |= A650_D3D11_MISC_SHARED;
#ifdef D3D10_1_DDI_RESOURCE_MISC_SHARED_KEYEDMUTEX
    if (ddi_misc & D3D10_1_DDI_RESOURCE_MISC_SHARED_KEYEDMUTEX)
        out |= A650_D3D11_MISC_SHARED_KEYEDMUTEX;
#endif
#ifdef D3D11_1DDI_RESOURCE_MISC_SHARED_NTHANDLE
    if (ddi_misc & D3D11_1DDI_RESOURCE_MISC_SHARED_NTHANDLE)
        out |= A650_D3D11_MISC_SHARED_NTHANDLE;
#endif
#ifdef D3DWDDM2_0DDI_RESOURCE_MISC_DISPLAYABLE_SURFACE
    if (ddi_misc & D3DWDDM2_0DDI_RESOURCE_MISC_DISPLAYABLE_SURFACE)
        out |= A650_D3D11_MISC_SHARED_DISPLAYABLE;
#else
    if (ddi_misc & 0x00020000u)
        out |= A650_D3D11_MISC_SHARED_DISPLAYABLE;
#endif
    return out;
}

static bool a650_is_shared_ddi_misc(UINT misc_flags) {
    return a650_ddi_shared_misc_flags(misc_flags) != 0u;
}

#ifndef TOPAZGPU_NR_SCANOUT_HINT
#define TOPAZGPU_NR_SCANOUT_HINT 0x1004u
#endif

static void a650_send_scanout_hint(A650D11Device *device, uint32_t enable) {
    if (!device || !device->base.pAdapter || !device->base.pAdapter->hRTAdapter.handle ||
        !device->base.KTCallbacks.pfnEscapeCb)
        return;
    struct topazgpu_escape esc;
    memset(&esc, 0, sizeof(esc));
    esc.magic = TOPAZGPU_ESC_MAGIC;
    esc.nr    = TOPAZGPU_NR_SCANOUT_HINT;
    esc.size  = sizeof(uint32_t);
    memcpy(esc.data, &enable, sizeof(enable));
    D3DDDICB_ESCAPE cb;
    memset(&cb, 0, sizeof(cb));
    cb.hDevice               = device->base.hRTDevice.handle;
    cb.pPrivateDriverData    = &esc;
    cb.PrivateDriverDataSize = sizeof(esc);
    (void)device->base.KTCallbacks.pfnEscapeCb(device->base.pAdapter->hRTAdapter.handle, &cb);
}

VOID APIENTRY a650_create_resource(
    D3D10DDI_HDEVICE hDevice,
    const D3D11DDIARG_CREATERESOURCE *pArgs,
    D3D10DDI_HRESOURCE hResource,
    D3D10DDI_HRTRESOURCE hRTResource)
{
    A650D11Device *device     = (A650D11Device *)hDevice.pDrvPrivate;
    A650D11Resource *resource = (A650D11Resource *)hResource.pDrvPrivate;
    if (!device || !resource || !pArgs)
        return;

    memset(resource, 0, sizeof(*resource));
    /* f681: fb_slot = -1 means "this resource is not inside the framebuffer" */
    resource->fb_slot = -1;
    resource->base.hRTResource = hRTResource;
    resource->base.Dimension   = pArgs->ResourceDimension;
    resource->base.Format      = pArgs->Format;
    resource->base.MipLevels   = pArgs->MipLevels ? pArgs->MipLevels : 1u;
    resource->base.ArraySize   = pArgs->ArraySize ? pArgs->ArraySize : 1u;
    resource->base.BindFlags   = pArgs->BindFlags;
    resource->base.MiscFlags   = pArgs->MiscFlags;
    resource->base.MapFlags    = pArgs->MapFlags;
    resource->base.Usage       = pArgs->Usage;
    resource->base.SampleDesc  = pArgs->SampleDesc;
    if (resource->base.SampleDesc.Count == 0)
        resource->base.SampleDesc.Count = 1;
    resource->base.ByteStride  = pArgs->ByteStride;

    if (pArgs->pMipInfoList) {
        resource->base.Width  = pArgs->pMipInfoList[0].TexelWidth;
        resource->base.Height = pArgs->pMipInfoList[0].TexelHeight;
        resource->base.Depth  = pArgs->pMipInfoList[0].TexelDepth;
    }

    bool bind_present = (pArgs->BindFlags & D3D10_DDI_BIND_PRESENT) != 0u;
    bool is_primary   = (pArgs->pPrimaryDesc != NULL);
    bool is_shared    = a650_is_shared_ddi_misc(pArgs->MiscFlags);

    resource->base.IsPresentable = is_primary ? TRUE : FALSE;
    resource->base.IsShared      = is_shared ? TRUE : FALSE;

    /* Zero-copy Turnip Vulkan WSI Present-Only Shell: wrap the app's own Turnip
     * scanout BO directly into a WDDM KMD allocation with ZERO DXVK device,
     * ZERO second Turnip BO, and ZERO CopyResource indirection. */
    if (device->wsi_shell_mode) {
        if (pArgs->ResourceDimension != D3D10DDIRESOURCE_TEXTURE2D ||
            !(is_primary || bind_present) || !device->wsi_shell) {
            A650_ERR("CreateResource(WSI shell): unexpected resource dim=%u bind=0x%x prim=%d",
                     (unsigned)pArgs->ResourceDimension, (unsigned)pArgs->BindFlags, is_primary ? 1 : 0);
            tritonSetError(&device->base, E_NOTIMPL);
            return;
        }
        uint32_t slot = 0u, gem_bo = 0u;
        if (!a650_d11_wsi_shell_pop_bo(device->wsi_shell,
                                       resource->base.Width, resource->base.Height,
                                       &slot, &gem_bo)) {
            A650_ERR("CreateResource(WSI shell): BO pop failed (%ux%u cursor=%u count=%u)",
                     resource->base.Width, resource->base.Height,
                     device->wsi_shell->alloc_cursor, device->wsi_shell->bo_count);
            tritonSetError(&device->base, E_OUTOFMEMORY);
            return;
        }

        struct topazgpu_alloc ta;
        if (!a650_d11_pack_alloc(
                &ta, resource->base.Width, resource->base.Height,
                device->wsi_shell->pitch, (uint32_t)resource->base.Format,
                gem_bo, device->wsi_shell->bo_offset, (uint64_t)device->wsi_shell->size,
                0u, 0u, 1u, 1u, 1u,
                is_primary, is_primary ? pArgs->pPrimaryDesc->VidPnSourceId : 0u,
                false)) {
            A650_ERR("CreateResource(WSI shell): topazgpu_alloc pack failed (%ux%u pitch=%u sz=%u bo=%u)",
                     resource->base.Width, resource->base.Height,
                     device->wsi_shell->pitch, device->wsi_shell->size, gem_bo);
            tritonSetError(&device->base, E_OUTOFMEMORY);
            return;
        }
        if (is_primary) {
            ta.reserved[2] = pArgs->pPrimaryDesc->ModeDesc.RefreshRate.Numerator;
            ta.reserved[3] = pArgs->pPrimaryDesc->ModeDesc.RefreshRate.Denominator;
            a650_d11_pack_primary_rotation(
                &ta, (uint32_t)pArgs->pPrimaryDesc->ModeDesc.Rotation,
                (pArgs->pPrimaryDesc->Flags & 0x2u /* DXGI_DDI_PRIMARY_NONPREROTATED */) != 0u);
        }
        if (bind_present && !is_primary)
            ta.flags |= TOPAZGPU_ALLOC_F_PRESENT;

        D3DDDI_ALLOCATIONINFO2 ai = {0};
        ai.pPrivateDriverData    = &ta;
        ai.PrivateDriverDataSize = sizeof(ta);
        ai.Flags.Primary         = is_primary ? 1u : 0u;
        if (is_primary)
            ai.VidPnSourceId     = pArgs->pPrimaryDesc->VidPnSourceId;

        D3DDDICB_ALLOCATE allocate = {0};
        allocate.hResource        = hRTResource.handle;
        allocate.NumAllocations   = 1;
        allocate.pAllocationInfo2 = &ai;

        HRESULT whr = device->base.KTCallbacks.pfnAllocateCb(device->base.hRTDevice.handle, &allocate);
        if (FAILED(whr) || ai.hAllocation == 0) {
            A650_ERR("CreateResource(WSI shell): pfnAllocateCb failed hr=0x%08lx bo=%u slot=%u",
                     (unsigned long)whr, gem_bo, slot);
            tritonSetError(&device->base, FAILED(whr) ? whr : E_OUTOFMEMORY);
            return;
        }

        resource->base.hKMAllocation = ai.hAllocation;
        resource->base.hKMResource   = allocate.hKMResource;
        resource->gem_bo             = gem_bo;
        resource->wsi_slot           = slot;
        resource->owns_km_alloc      = TRUE;
        resource->is_optimal_shared  = FALSE;

        whr = a650_make_resident(device, ai.hAllocation);
        if (FAILED(whr)) {
            a650_destroy_resource(hDevice, hResource);
            tritonSetError(&device->base, whr);
            return;
        }
        resource->is_resident = (device->base.hPagingQueue != 0) ? TRUE : FALSE;
        A650_INFO("CreateResource(WSI zero-copy): slot=%u %ux%u fmt=%u bo=%u alloc=0x%x pitch=%u",
                  slot, resource->base.Width, resource->base.Height,
                  (unsigned)resource->base.Format, gem_bo, (unsigned)ai.hAllocation,
                  device->wsi_shell->pitch);
        return;
    }

    D3D11_USAGE usage = D3D11_USAGE_DEFAULT;
    UINT cpu_access = 0, bind = 0, misc = 0;
    tritonTranslateUsage(pArgs, &usage, &cpu_access, &bind, &misc);

    if (bind_present || is_primary) {
        if (usage != D3D11_USAGE_STAGING)
            bind |= D3D11_BIND_SHADER_RESOURCE;
        misc |= D3D11_RESOURCE_MISC_SHARED;
    }

    D3D11_SUBRESOURCE_DATA *init_data = tritonBuildInitData(pArgs);
    if (pArgs->pInitialDataUP != NULL && init_data == NULL) {
        A650_ERR("CreateResource: failed to build initial subresource data (%ux%u)",
                 resource->base.Width, resource->base.Height);
        tritonSetError(&device->base, E_OUTOFMEMORY);
        return;
    }
    HRESULT hr = E_FAIL;

    /* Zero-copy WDDM KMD shared / primary / presentable 2D textures */
    if (pArgs->ResourceDimension == D3D10DDIRESOURCE_TEXTURE2D &&
        (is_primary || bind_present || is_shared)) {
        uint32_t shared_misc = a650_ddi_shared_misc_flags(pArgs->MiscFlags);
        bool use_linear = a650_d11_should_use_linear_shared_ex(
            resource->base.MipLevels, resource->base.ArraySize,
            resource->base.SampleDesc.Count, (uint32_t)resource->base.Format,
            is_primary || bind_present, shared_misc);

        D3D11_TEXTURE2D_DESC1 desc = {
            .Width          = resource->base.Width,
            .Height         = resource->base.Height,
            .MipLevels      = resource->base.MipLevels,
            .ArraySize      = resource->base.ArraySize,
            .Format         = resource->base.Format,
            .SampleDesc     = resource->base.SampleDesc,
            .Usage          = usage,
            .BindFlags      = bind,
            .CPUAccessFlags = cpu_access,
            .MiscFlags      = a650_d11_normalize_dxvk_misc_flags(misc | shared_misc),
            .TextureLayout  = D3D11_TEXTURE_LAYOUT_UNDEFINED,
        };

        uint32_t gem_bo = 0;
        uint64_t alloc_size = 0;
        bool want_scanout_wc = (is_primary || bind_present ||
                                (shared_misc & A650_D3D11_MISC_SHARED_DISPLAYABLE) != 0u) &&
                               use_linear;
        if (want_scanout_wc)
            a650_send_scanout_hint(device, 1u);
        hr = a650_create_or_import_vk_image(
            device, &desc,
            use_linear ? VK_IMAGE_TILING_LINEAR : VK_IMAGE_TILING_OPTIMAL,
            NULL, 0u,
            &resource->vk_memory, &resource->vk_image, &gem_bo, &alloc_size);
        if (want_scanout_wc)
            a650_send_scanout_hint(device, 0u);
        if (FAILED(hr)) {
            free(init_data);
            tritonSetError(&device->base, hr);
            return;
        }

        /* f681 (2026-12-21): ZERO COPY.  A presentable surface whose geometry matches the
         * panel 1:1 is handed the framebuffer's own image, so the compositor draws
         * straight into the buffer the DPU scans out and Present degenerates into a
         * flip - the per-frame full-screen copy disappears completely.
         *
         * The framebuffer mirror must already be up (the present path brings it up and
         * retries every frame until the KMD has attached).  We must NOT initialise it
         * here: at resource-creation time the device is not fully ready and a failed
         * import would latch elish_fb_state = -1 and permanently push the whole
         * present path back onto the slow CPU GOP copy. */
        if (bind_present && !is_primary) {
            (void)a650_elish_fb_zc_bind(device, resource,
                                        (UINT)desc.Width, (UINT)desc.Height, (UINT)desc.Format);
        }

        uint32_t pitch0 = 0, off0 = 0, pitch1 = 0, off1 = 0;
        if (use_linear) {
            VkImageSubresource sub0 = {
                .aspectMask = a650_d11_is_planar_yuv((uint32_t)desc.Format)
                    ? VK_IMAGE_ASPECT_PLANE_0_BIT : VK_IMAGE_ASPECT_COLOR_BIT,
                .mipLevel   = 0,
                .arrayLayer = 0,
            };
            VkSubresourceLayout lay0 = {0};
            device->vk_GetImageSubresourceLayout(device->vk_dev, resource->vk_image, &sub0, &lay0);
            pitch0 = (uint32_t)lay0.rowPitch;
            off0   = (uint32_t)lay0.offset;
            if (a650_d11_is_planar_yuv((uint32_t)desc.Format)) {
                VkImageSubresource sub1 = {
                    .aspectMask = VK_IMAGE_ASPECT_PLANE_1_BIT,
                    .mipLevel   = 0,
                    .arrayLayer = 0,
                };
                VkSubresourceLayout lay1 = {0};
                device->vk_GetImageSubresourceLayout(device->vk_dev, resource->vk_image, &sub1, &lay1);
                pitch1 = (uint32_t)lay1.rowPitch;
                off1   = (uint32_t)lay1.offset;
            }
        }

        struct topazgpu_alloc ta;
        if (!a650_d11_pack_alloc(
                &ta, desc.Width, desc.Height, pitch0, (uint32_t)desc.Format,
                gem_bo, off0, alloc_size, off1, pitch1,
                desc.MipLevels, desc.ArraySize, desc.SampleDesc.Count,
                is_primary, is_primary ? pArgs->pPrimaryDesc->VidPnSourceId : 0u,
                !use_linear)) {
            A650_ERR("CreateResource: topazgpu_alloc packing failed (%ux%u fmt=%u pitch=%u sz=%llu)",
                     desc.Width, desc.Height, (unsigned)desc.Format, pitch0, (unsigned long long)alloc_size);
            device->vk_DestroyImage(device->vk_dev, resource->vk_image, NULL);
            device->vk_FreeMemory(device->vk_dev, resource->vk_memory, NULL);
            resource->vk_image = VK_NULL_HANDLE;
            resource->vk_memory = VK_NULL_HANDLE;
            free(init_data);
            tritonSetError(&device->base, E_OUTOFMEMORY);
            return;
        }

        if (is_primary && !a650_d11_is_planar_yuv((uint32_t)desc.Format)) {
            /* Keep reserved[1] strictly for DXGI_FORMAT (cross-process OpenResource ABI
             * shared with DWM and D3D12 UMD); store primary refresh rate in reserved[2..3]
             * which are unused for single-plane RGB primaries. */
            ta.reserved[2] = pArgs->pPrimaryDesc->ModeDesc.RefreshRate.Numerator;
            ta.reserved[3] = pArgs->pPrimaryDesc->ModeDesc.RefreshRate.Denominator;
        }
        if (is_primary) {
            a650_d11_pack_primary_rotation(
                &ta, (uint32_t)pArgs->pPrimaryDesc->ModeDesc.Rotation,
                (pArgs->pPrimaryDesc->Flags & 0x2u /* DXGI_DDI_PRIMARY_NONPREROTATED */) != 0u);
        }
        if (bind_present && !is_primary)
            ta.flags |= TOPAZGPU_ALLOC_F_PRESENT;
        if (!use_linear && (bind & D3D11_BIND_UNORDERED_ACCESS))
            ta.reserved[4] |= A650_D11_ALLOC_OPT_STORAGE_BIT;

        D3DDDI_ALLOCATIONINFO2 ai = {0};
        ai.pPrivateDriverData    = &ta;
        ai.PrivateDriverDataSize = sizeof(ta);
        ai.Flags.Primary         = is_primary ? 1u : 0u;
        if (is_primary)
            ai.VidPnSourceId     = pArgs->pPrimaryDesc->VidPnSourceId;

        D3DDDICB_ALLOCATE allocate = {0};
        allocate.hResource        = hRTResource.handle;
        allocate.NumAllocations   = 1;
        allocate.pAllocationInfo2 = &ai;

        hr = device->base.KTCallbacks.pfnAllocateCb(device->base.hRTDevice.handle, &allocate);
        if (FAILED(hr) || ai.hAllocation == 0) {
            A650_ERR("CreateResource: pfnAllocateCb failed hr=0x%08lx alloc=0x%x bo=%u",
                     (unsigned long)hr, (unsigned)ai.hAllocation, gem_bo);
            device->vk_DestroyImage(device->vk_dev, resource->vk_image, NULL);
            device->vk_FreeMemory(device->vk_dev, resource->vk_memory, NULL);
            resource->vk_image = VK_NULL_HANDLE;
            resource->vk_memory = VK_NULL_HANDLE;
            free(init_data);
            tritonSetError(&device->base, FAILED(hr) ? hr : E_OUTOFMEMORY);
            return;
        }

        resource->base.hKMAllocation = ai.hAllocation;
        resource->base.hKMResource   = allocate.hKMResource;
        resource->gem_bo             = gem_bo;
        resource->owns_km_alloc      = TRUE;
        resource->is_optimal_shared  = !use_linear ? TRUE : FALSE;

        hr = a650_make_resident(device, ai.hAllocation);
        if (FAILED(hr)) {
            a650_destroy_resource(hDevice, hResource);
            free(init_data);
            tritonSetError(&device->base, hr);
            return;
        }
        resource->is_resident = (device->base.hPagingQueue != 0) ? TRUE : FALSE;

        ID3D11Texture2D *tex = NULL;
        hr = DXVK_IDXGIVkInteropDevice1_CreateTexture2DFromVkImageEx(
            device->base.pDev1, &desc, resource->vk_image,
            use_linear ? TRUE : FALSE, FALSE, &tex);
        if (FAILED(hr) || !tex) {
            A650_ERR("CreateResource: DXVK CreateTexture2DFromVkImageEx failed hr=0x%08lx", (unsigned long)hr);
            a650_destroy_resource(hDevice, hResource);
            free(init_data);
            tritonSetError(&device->base, FAILED(hr) ? hr : E_FAIL);
            return;
        }

        InterlockedExchange(&device->has_shared_resources, 1);
        resource->base.pResource = (ID3D11Resource *)tex;
        if (is_primary || bind_present) {
            A650_INFO("CreateResource(present): %ux%u fmt=%u bind=0x%x misc=0x%x prim=%d lin=%d bo=%u alloc=0x%x pitch=%u",
                      desc.Width, desc.Height, (unsigned)desc.Format,
                      (unsigned)pArgs->BindFlags, (unsigned)pArgs->MiscFlags,
                      is_primary ? 1 : 0, use_linear ? 1 : 0,
                      gem_bo, (unsigned)ai.hAllocation, pitch0);
        }
        if (init_data) {
            a650_upload_initial_subresources(device, resource->base.pResource, init_data,
                                             (size_t)desc.MipLevels * (size_t)desc.ArraySize);
            free(init_data);
        }
        return;
    }

    /* Non-shared resources: delegate straight to DXVK ID3D11Device1 */
    switch (pArgs->ResourceDimension) {
        case D3D10DDIRESOURCE_TEXTURE2D: {
            D3D11_TEXTURE2D_DESC desc = {
                .Width          = resource->base.Width,
                .Height         = resource->base.Height,
                .MipLevels      = resource->base.MipLevels,
                .ArraySize      = resource->base.ArraySize,
                .Format         = resource->base.Format,
                .SampleDesc     = resource->base.SampleDesc,
                .Usage          = usage,
                .BindFlags      = bind,
                .CPUAccessFlags = cpu_access,
                .MiscFlags      = misc,
            };
            ID3D11Texture2D *tex = NULL;
            hr = ID3D11Device1_CreateTexture2D(device->base.pDev1, &desc, init_data, &tex);
            if (SUCCEEDED(hr))
                resource->base.pResource = (ID3D11Resource *)tex;
            break;
        }
        case D3D10DDIRESOURCE_BUFFER:
        case D3D11DDIRESOURCE_BUFFEREX: {
            D3D11_BUFFER_DESC desc = {
                .ByteWidth           = resource->base.Width,
                .Usage               = usage,
                .BindFlags           = bind,
                .CPUAccessFlags      = cpu_access,
                .MiscFlags           = misc,
                .StructureByteStride = resource->base.ByteStride,
            };
            ID3D11Buffer *buf = NULL;
            hr = ID3D11Device1_CreateBuffer(device->base.pDev1, &desc, init_data, &buf);
            if (SUCCEEDED(hr))
                resource->base.pResource = (ID3D11Resource *)buf;
            break;
        }
        case D3D10DDIRESOURCE_TEXTURE1D: {
            D3D11_TEXTURE1D_DESC desc = {
                .Width          = resource->base.Width,
                .MipLevels      = resource->base.MipLevels,
                .ArraySize      = resource->base.ArraySize,
                .Format         = resource->base.Format,
                .Usage          = usage,
                .BindFlags      = bind,
                .CPUAccessFlags = cpu_access,
                .MiscFlags      = misc,
            };
            ID3D11Texture1D *tex = NULL;
            hr = ID3D11Device1_CreateTexture1D(device->base.pDev1, &desc, init_data, &tex);
            if (SUCCEEDED(hr))
                resource->base.pResource = (ID3D11Resource *)tex;
            break;
        }
        case D3D10DDIRESOURCE_TEXTURE3D: {
            D3D11_TEXTURE3D_DESC desc = {
                .Width          = resource->base.Width,
                .Height         = resource->base.Height,
                .Depth          = resource->base.Depth,
                .MipLevels      = resource->base.MipLevels,
                .Format         = resource->base.Format,
                .Usage          = usage,
                .BindFlags      = bind,
                .CPUAccessFlags = cpu_access,
                .MiscFlags      = misc,
            };
            ID3D11Texture3D *tex = NULL;
            hr = ID3D11Device1_CreateTexture3D(device->base.pDev1, &desc, init_data, &tex);
            if (SUCCEEDED(hr))
                resource->base.pResource = (ID3D11Resource *)tex;
            break;
        }
        case D3D10DDIRESOURCE_TEXTURECUBE: {
            D3D11_TEXTURE2D_DESC desc = {
                .Width          = resource->base.Width,
                .Height         = resource->base.Height,
                .MipLevels      = resource->base.MipLevels,
                .ArraySize      = resource->base.ArraySize >= 6u ? resource->base.ArraySize : 6u,
                .Format         = resource->base.Format,
                .SampleDesc     = resource->base.SampleDesc,
                .Usage          = usage,
                .BindFlags      = bind,
                .CPUAccessFlags = cpu_access,
                .MiscFlags      = misc | D3D11_RESOURCE_MISC_TEXTURECUBE,
            };
            ID3D11Texture2D *tex = NULL;
            hr = ID3D11Device1_CreateTexture2D(device->base.pDev1, &desc, init_data, &tex);
            if (SUCCEEDED(hr))
                resource->base.pResource = (ID3D11Resource *)tex;
            break;
        }
        default:
            hr = E_INVALIDARG;
            break;
    }

    free(init_data);
    if (FAILED(hr) || !resource->base.pResource) {
        A650_ERR("CreateResource: DXVK create dim=%u fmt=%u %ux%u failed hr=0x%08lx",
                 (unsigned)pArgs->ResourceDimension, (unsigned)pArgs->Format,
                 resource->base.Width, resource->base.Height, (unsigned long)hr);
        tritonSetError(&device->base, FAILED(hr) ? hr : E_FAIL);
    }
}

VOID APIENTRY a650_open_resource(
    D3D10DDI_HDEVICE hDevice,
    const D3D10DDIARG_OPENRESOURCE *pArgs,
    D3D10DDI_HRESOURCE hResource,
    D3D10DDI_HRTRESOURCE hRTResource)
{
    A650D11Device *device     = (A650D11Device *)hDevice.pDrvPrivate;
    A650D11Resource *resource = (A650D11Resource *)hResource.pDrvPrivate;
    if (!device || !resource || !pArgs || pArgs->NumAllocations < 1u) {
        if (device) tritonSetError(&device->base, E_INVALIDARG);
        return;
    }

    memset(resource, 0, sizeof(*resource));
    /* f681: fb_slot = -1 means "this resource is not inside the framebuffer" */
    resource->fb_slot = -1;

    const void *priv_ptr = NULL;
    UINT priv_size = 0u;
    D3DKMT_HANDLE hAlloc = 0;
    if (pArgs->pOpenAllocationInfo2) {
        hAlloc    = pArgs->pOpenAllocationInfo2[0].hAllocation;
        priv_ptr  = pArgs->pOpenAllocationInfo2[0].pPrivateDriverData;
        priv_size = pArgs->pOpenAllocationInfo2[0].PrivateDriverDataSize;
    } else if (pArgs->pOpenAllocationInfo) {
        hAlloc    = pArgs->pOpenAllocationInfo[0].hAllocation;
        priv_ptr  = pArgs->pOpenAllocationInfo[0].pPrivateDriverData;
        priv_size = pArgs->pOpenAllocationInfo[0].PrivateDriverDataSize;
    }

    /* Elish: Handle KMD Standard Allocations ('ESTD', 32 bytes) created by
     * dxgkrnl/win32k (SHAREDPRIMARYSURFACE, SHADOWSURFACE, STAGINGSURFACE, GDISURFACE). */
    struct elish_eg_stdalloc {
        uint64_t size;
        uint32_t magic;
        uint32_t std_type;
        uint32_t width;
        uint32_t height;
        uint32_t pitch;
        uint32_t format;
    };
    if (priv_ptr && priv_size >= sizeof(struct elish_eg_stdalloc) &&
        ((const struct elish_eg_stdalloc *)priv_ptr)->magic == 0x44545345u /* 'ESTD' */) {
        const struct elish_eg_stdalloc *sd = (const struct elish_eg_stdalloc *)priv_ptr;
        UINT w = sd->width ? sd->width : 1u;
        UINT h = sd->height ? sd->height : 1u;
        UINT pitch = sd->pitch ? sd->pitch : (w * 4u);
        DXGI_FORMAT std_fmt = DXGI_FORMAT_B8G8R8A8_UNORM;
        switch (sd->format) {
            case 21u:  std_fmt = DXGI_FORMAT_B8G8R8A8_UNORM; break;     /* D3DDDIFMT_A8R8G8B8 */
            case 22u:  std_fmt = DXGI_FORMAT_B8G8R8X8_UNORM; break;     /* D3DDDIFMT_X8R8G8B8 */
            case 32u:  std_fmt = DXGI_FORMAT_R8G8B8A8_UNORM; break;     /* D3DDDIFMT_A8B8G8R8 */
            case 31u:  std_fmt = DXGI_FORMAT_R10G10B10A2_UNORM; break;  /* D3DDDIFMT_A2B10G10R10 */
            case 113u: std_fmt = DXGI_FORMAT_R16G16B16A16_FLOAT; break; /* D3DDDIFMT_A16B16G16R16F */
            default:   std_fmt = DXGI_FORMAT_B8G8R8A8_UNORM; break;
        }

        resource->base.hRTResource   = hRTResource;
        resource->base.Dimension     = D3D10DDIRESOURCE_TEXTURE2D;
        resource->base.Format        = std_fmt;
        resource->base.Width         = w;
        resource->base.Height        = h;
        resource->base.Depth         = 1;
        resource->base.MipLevels     = 1;
        resource->base.ArraySize     = 1;
        resource->base.SampleDesc.Count   = 1;
        resource->base.SampleDesc.Quality = 0;
        resource->base.BindFlags     = D3D10_DDI_BIND_RENDER_TARGET | D3D10_DDI_BIND_SHADER_RESOURCE;
        resource->base.MiscFlags     = D3D10_DDI_RESOURCE_MISC_SHARED;
        resource->base.IsShared      = TRUE;
        resource->base.IsPresentable = (sd->std_type == 1u) ? TRUE : FALSE;
        resource->base.hKMResource   = pArgs->hKMResource.handle;
        resource->base.hKMAllocation = hAlloc;
        resource->owns_km_alloc      = FALSE;

        if (hAlloc != 0) {
            HRESULT hr_res = a650_make_resident(device, hAlloc);
            if (SUCCEEDED(hr_res) && device->base.hPagingQueue != 0)
                resource->is_resident = TRUE;
        }

        /* Elish deliberately does not import a foreign WDDM allocation into the GPU VA space.
         * The experimental ESTD-ZC/MapGpuVirtualAddress route caused SMMU faults in
         * the reference project. Use the Lock2 + staging-texture copy below. */

        D3D11_TEXTURE2D_DESC td = {
            .Width          = w,
            .Height         = h,
            .MipLevels      = 1,
            .ArraySize      = 1,
            .Format         = std_fmt,
            .SampleDesc     = { 1, 0 },
            .Usage          = D3D11_USAGE_DEFAULT,
            .BindFlags      = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET,
            .CPUAccessFlags = 0,
            .MiscFlags      = 0,
        };
        D3D11_SUBRESOURCE_DATA init_sd = {0};
        const D3D11_SUBRESOURCE_DATA *p_init = NULL;
        BOOL locked = FALSE;
        if (sd->std_type == 4u && hAlloc != 0 &&
            device->base.KTCallbacks.pfnLock2Cb && device->base.KTCallbacks.pfnUnlock2Cb) {
            D3DDDICB_LOCK2 lk = {0};
            lk.hAllocation = hAlloc;
            if (SUCCEEDED(device->base.KTCallbacks.pfnLock2Cb(device->base.hRTDevice.handle, &lk)) &&
                lk.pData != NULL) {
                init_sd.pSysMem          = lk.pData;
                init_sd.SysMemPitch      = pitch;
                init_sd.SysMemSlicePitch = pitch * h;
                p_init = &init_sd;
                locked = TRUE;
            }
        }
        ID3D11Texture2D *tex = NULL;
        HRESULT hr_std = ID3D11Device1_CreateTexture2D(device->base.pDev1, &td, p_init, &tex);
        if (locked) {
            D3DDDICB_UNLOCK2 ulk = {0};
            ulk.hAllocation = hAlloc;
            (void)device->base.KTCallbacks.pfnUnlock2Cb(device->base.hRTDevice.handle, &ulk);
        }
        if (FAILED(hr_std) || !tex) {
            A650_ERR("OpenResource(standard allocation): CreateTexture2D type=%u %ux%u fmt=%u failed hr=0x%08lx",
                     sd->std_type, w, h, (unsigned)std_fmt, (unsigned long)hr_std);
            tritonSetError(&device->base, FAILED(hr_std) ? hr_std : E_FAIL);
            return;
        }
        if (sd->std_type == 4u) {
            resource->is_estd_gdi = TRUE;
            resource->estd_pitch  = pitch;
            InterlockedIncrement(&device->estd_gdi_count);
        }
        A650_INFO("OpenResource(standard allocation): opened std_type=%u %ux%u pitch=%u fmt=%u alloc=0x%x",
                  sd->std_type, w, h, pitch, (unsigned)std_fmt, (unsigned)hAlloc);
        InterlockedExchange(&device->has_shared_resources, 1);
        resource->base.pResource = (ID3D11Resource *)tex;
        return;
    }

    const struct topazgpu_alloc *a = NULL;
    if (priv_ptr && priv_size >= sizeof(*a))
        a = (const struct topazgpu_alloc *)priv_ptr;

    if (!a || a->magic != TOPAZGPU_ALLOC_MAGIC || a->bo == 0u ||
        a->width == 0u || a->height == 0u) {
        const uint32_t *dw = (const uint32_t *)priv_ptr;
        A650_ERR("OpenResource: invalid topazgpu_alloc (ptr=%p priv=%p sz=%u dw0=0x%x dw1=0x%x dw2=0x%x magic=0x%x bo=%u %ux%u)",
                 (const void *)a, priv_ptr, (unsigned)priv_size,
                 (dw && priv_size >= 4u) ? dw[0] : 0u,
                 (dw && priv_size >= 8u) ? dw[1] : 0u,
                 (dw && priv_size >= 12u) ? dw[2] : 0u,
                 a ? a->magic : 0u, a ? a->bo : 0u,
                 a ? a->width : 0u, a ? a->height : 0u);
        tritonSetError(&device->base, E_INVALIDARG);
        return;
    }

    DXGI_FORMAT fmt = (DXGI_FORMAT)a650_d11_dxgi_from_alloc(a);
    bool is_opt = a650_d11_alloc_is_optimal(a);
    uint32_t mips = 1u, arr = 1u, samples = 1u;
    a650_d11_alloc_unpack_dims(a, &mips, &arr, &samples);

    resource->base.hRTResource   = hRTResource;
    resource->base.Dimension     = D3D10DDIRESOURCE_TEXTURE2D;
    resource->base.Format        = fmt;
    resource->base.Width         = a->width;
    resource->base.Height        = a->height;
    resource->base.Depth         = 1;
    resource->base.MipLevels     = mips;
    resource->base.ArraySize     = arr;
    resource->base.SampleDesc.Count   = samples;
    resource->base.SampleDesc.Quality = 0;
    resource->base.BindFlags     = D3D10_DDI_BIND_RENDER_TARGET | D3D10_DDI_BIND_SHADER_RESOURCE;
    resource->base.MiscFlags     = D3D10_DDI_RESOURCE_MISC_SHARED;
    resource->base.IsShared      = TRUE;
    resource->base.IsPresentable = (a->flags & TOPAZGPU_ALLOC_F_PRIMARY) ? TRUE : FALSE;
    resource->base.hKMResource   = pArgs->hKMResource.handle;
    resource->base.hKMAllocation = hAlloc;
    resource->gem_bo             = a->bo;
    resource->owns_km_alloc      = FALSE;
    resource->is_optimal_shared  = is_opt ? TRUE : FALSE;

    UINT dxvk_bind = D3D11_BIND_SHADER_RESOURCE;
    if (!a650_d11_is_planar_yuv((uint32_t)fmt) && !a650_d11_is_block_compressed((uint32_t)fmt))
        dxvk_bind |= D3D11_BIND_RENDER_TARGET;
    if (is_opt && a650_d11_alloc_has_storage(a))
        dxvk_bind |= D3D11_BIND_UNORDERED_ACCESS;

    D3D11_TEXTURE2D_DESC1 desc = {
        .Width          = resource->base.Width,
        .Height         = resource->base.Height,
        .MipLevels      = resource->base.MipLevels,
        .ArraySize      = resource->base.ArraySize,
        .Format         = resource->base.Format,
        .SampleDesc     = resource->base.SampleDesc,
        .Usage          = D3D11_USAGE_DEFAULT,
        .BindFlags      = dxvk_bind,
        .CPUAccessFlags = 0,
        .MiscFlags      = D3D11_RESOURCE_MISC_SHARED,
        .TextureLayout  = D3D11_TEXTURE_LAYOUT_UNDEFINED,
    };

    HRESULT hr = E_FAIL;
    if (!is_opt && a->pitch > 0u && a650_d11_is_planar_yuv((uint32_t)fmt)) {
        VkSubresourceLayout planes[2] = {0};
        uint32_t plane_cnt = 2u;
        planes[0].offset   = a->bo_offset;
        planes[0].rowPitch = a->pitch;
        planes[1].offset   = a->reserved[2] ? a->reserved[2] : (a->bo_offset + (uint64_t)a->pitch * a->height);
        planes[1].rowPitch = a->reserved[3] ? a->reserved[3] : a->pitch;
        VkImageDrmFormatModifierExplicitCreateInfoEXT mod_ci = {
            .sType                       = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT,
            .drmFormatModifier           = DRM_FORMAT_MOD_LINEAR,
            .drmFormatModifierPlaneCount = plane_cnt,
            .pPlaneLayouts               = planes,
        };
        hr = a650_create_or_import_vk_image(
            device, &desc, VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT, &mod_ci,
            a->bo, &resource->vk_memory, &resource->vk_image, NULL, NULL);
        if (FAILED(hr)) {
            /* Fallback: plain VK_IMAGE_TILING_LINEAR if Turnip rejects explicit modifier for this format */
            hr = a650_create_or_import_vk_image(
                device, &desc, VK_IMAGE_TILING_LINEAR, NULL,
                a->bo, &resource->vk_memory, &resource->vk_image, NULL, NULL);
        }
    } else if (!is_opt) {
        hr = a650_create_or_import_vk_image(
            device, &desc, VK_IMAGE_TILING_LINEAR, NULL,
            a->bo, &resource->vk_memory, &resource->vk_image, NULL, NULL);
    } else {
        hr = a650_create_or_import_vk_image(
            device, &desc, VK_IMAGE_TILING_OPTIMAL, NULL,
            a->bo, &resource->vk_memory, &resource->vk_image, NULL, NULL);
    }

    if (FAILED(hr)) {
        if (hr == E_INVALIDARG) {
            /* Stale/closed external KMT BO (e.g. creator resized or exited while DWM still
             * holds the outer WDDM shared handle). Never fail OpenResource with E_INVALIDARG
             * or dwmcore.dll will __fastfail (0xC0000409) in an infinite crash loop.
             * Fall back to a valid local DXVK texture of matching geometry/format. */
            D3D11_TEXTURE2D_DESC td = {0};
            td.Width      = desc.Width;
            td.Height     = desc.Height;
            td.MipLevels  = desc.MipLevels;
            td.ArraySize  = desc.ArraySize;
            td.Format     = desc.Format;
            td.SampleDesc = desc.SampleDesc;
            td.Usage      = D3D11_USAGE_DEFAULT;
            td.BindFlags  = desc.BindFlags;
            ID3D11Texture2D *fb_tex = NULL;
            HRESULT hr_fb = ID3D11Device1_CreateTexture2D(device->base.pDev1, &td, NULL, &fb_tex);
            if (SUCCEEDED(hr_fb) && fb_tex) {
                A650_WARN("OpenResource: stale BO=%u %ux%u fmt=%u -> local fallback tex",
                          a->bo, a->width, a->height, (unsigned)fmt);
                resource->gem_bo            = 0u;
                resource->vk_image          = VK_NULL_HANDLE;
                resource->vk_memory         = VK_NULL_HANDLE;
                resource->is_optimal_shared = FALSE;
                if (hAlloc != 0) {
                    if (SUCCEEDED(a650_make_resident(device, hAlloc)) && device->base.hPagingQueue != 0)
                        resource->is_resident = TRUE;
                }
                InterlockedExchange(&device->has_shared_resources, 1);
                resource->base.pResource = (ID3D11Resource *)fb_tex;
                return;
            }
        }
        A650_ERR("OpenResource: Vulkan import failed bo=%u %ux%u fmt=%u hr=0x%08lx",
                 a->bo, a->width, a->height, (unsigned)fmt, (unsigned long)hr);
        tritonSetError(&device->base, hr);
        return;
    }

    ID3D11Texture2D *tex = NULL;
    hr = DXVK_IDXGIVkInteropDevice1_CreateTexture2DFromVkImageEx(
        device->base.pDev1, &desc, resource->vk_image,
        !is_opt ? TRUE : FALSE, TRUE, &tex);
    if (FAILED(hr) || !tex) {
        A650_ERR("OpenResource: DXVK CreateTexture2DFromVkImageEx failed hr=0x%08lx", (unsigned long)hr);
        device->vk_DestroyImage(device->vk_dev, resource->vk_image, NULL);
        device->vk_FreeMemory(device->vk_dev, resource->vk_memory, NULL);
        resource->vk_image = VK_NULL_HANDLE;
        resource->vk_memory = VK_NULL_HANDLE;
        tritonSetError(&device->base, FAILED(hr) ? hr : E_FAIL);
        return;
    }

    if (hAlloc != 0) {
        hr = a650_make_resident(device, hAlloc);
        if (FAILED(hr)) {
            A650_ERR("OpenResource: MakeResident failed alloc=0x%x bo=%u hr=0x%08lx",
                     (unsigned)hAlloc, a->bo, (unsigned long)hr);
            ID3D11Texture2D_Release(tex);
            device->vk_DestroyImage(device->vk_dev, resource->vk_image, NULL);
            device->vk_FreeMemory(device->vk_dev, resource->vk_memory, NULL);
            resource->vk_image = VK_NULL_HANDLE;
            resource->vk_memory = VK_NULL_HANDLE;
            tritonSetError(&device->base, hr);
            return;
        }
        if (device->base.hPagingQueue != 0)
            resource->is_resident = TRUE;
    }

    InterlockedExchange(&device->has_shared_resources, 1);
    resource->base.pResource = (ID3D11Resource *)tex;
}

/* Fast row compare for ESTD GDI surfaces.  These surfaces live in write-combined aperture memory,
 * where CPU reads are the bottleneck (~300-800 MB/s scalar).  Use wide NEON loads (16 B per
 * instruction, 64 B per loop step) on ARM64 and split large surfaces over short-lived worker
 * threads: uncached reads are latency-limited, so the scan scales with cores. */
#if defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#define A650_ESTD_NEON 1
#endif

static int a650_estd_row_differs(const unsigned char *a, const unsigned char *b, size_t n)
{
    size_t i = 0;
#ifdef A650_ESTD_NEON
    uint64x2_t acc = vdupq_n_u64(0);
    for (; i + 64u <= n; i += 64u) {
        uint64x2_t d0 = veorq_u64(vld1q_u64((const uint64_t *)(a + i)),      vld1q_u64((const uint64_t *)(b + i)));
        uint64x2_t d1 = veorq_u64(vld1q_u64((const uint64_t *)(a + i + 16)), vld1q_u64((const uint64_t *)(b + i + 16)));
        uint64x2_t d2 = veorq_u64(vld1q_u64((const uint64_t *)(a + i + 32)), vld1q_u64((const uint64_t *)(b + i + 32)));
        uint64x2_t d3 = veorq_u64(vld1q_u64((const uint64_t *)(a + i + 48)), vld1q_u64((const uint64_t *)(b + i + 48)));
        acc = vorrq_u64(acc, vorrq_u64(vorrq_u64(d0, d1), vorrq_u64(d2, d3)));
    }
    if (i > 0u) {
        uint64_t tmp[2];
        vst1q_u64(tmp, acc);
        if ((tmp[0] | tmp[1]) != 0u)
            return 1;
    }
#else
    for (; i + 64u <= n; i += 64u) {
        UINT64 a0, a1, a2, a3, a4, a5, a6, a7;
        UINT64 b0, b1, b2, b3, b4, b5, b6, b7;
        memcpy(&a0, a + i, 8);      memcpy(&a1, a + i + 8, 8);
        memcpy(&a2, a + i + 16, 8); memcpy(&a3, a + i + 24, 8);
        memcpy(&a4, a + i + 32, 8); memcpy(&a5, a + i + 40, 8);
        memcpy(&a6, a + i + 48, 8); memcpy(&a7, a + i + 56, 8);
        memcpy(&b0, b + i, 8);      memcpy(&b1, b + i + 8, 8);
        memcpy(&b2, b + i + 16, 8); memcpy(&b3, b + i + 24, 8);
        memcpy(&b4, b + i + 32, 8); memcpy(&b5, b + i + 40, 8);
        memcpy(&b6, b + i + 48, 8); memcpy(&b7, b + i + 56, 8);
        if ((a0 ^ b0) | (a1 ^ b1) | (a2 ^ b2) | (a3 ^ b3) |
            (a4 ^ b4) | (a5 ^ b5) | (a6 ^ b6) | (a7 ^ b7))
            return 1;
    }
#endif
    for (; i + 8u <= n; i += 8u) {
        UINT64 a0, b0;
        memcpy(&a0, a + i, 8); memcpy(&b0, b + i, 8);
        if (a0 != b0) return 1;
    }
    for (; i < n; i++) {
        if (a[i] != b[i]) return 1;
    }
    return 0;
}

typedef struct A650EstdSlice {
    const unsigned char *sh;
    const unsigned char *src;
    size_t pitch;
    UINT y0, y1;
    UINT ymin, ymax;   /* ymin > ymax when the slice is unchanged */
} A650EstdSlice;

static DWORD WINAPI a650_estd_scan_slice(LPVOID param)
{
    A650EstdSlice *s = (A650EstdSlice *)param;
    UINT ymin = s->y1, ymax = 0u;

    for (UINT y = s->y0; y < s->y1; y++) {
        size_t off = (size_t)y * s->pitch;
        if (a650_estd_row_differs(s->sh + off, s->src + off, s->pitch)) {
            if (y < ymin) ymin = y;
            ymax = y;
        }
    }
    s->ymin = ymin;
    s->ymax = ymax;
    return 0;
}

/* Returns the changed row range [*out_min, *out_max]; *out_min > *out_max when nothing changed. */
static void a650_estd_scan_rows(const unsigned char *sh, const unsigned char *src,
                                size_t pitch, UINT h, UINT *out_min, UINT *out_max)
{
    enum { SLICES = 4u };
    A650EstdSlice s[SLICES];
    HANDLE th[SLICES];
    UINT ymin = h, ymax = 0u;

    if (h < 64u || (size_t)h * pitch < 1024u * 1024u) {
        ymin = h; ymax = 0u;
        for (UINT y = 0; y < h; y++) {
            size_t off = (size_t)y * pitch;
            if (a650_estd_row_differs(sh + off, src + off, pitch)) {
                if (y < ymin) ymin = y;
                ymax = y;
            }
        }
        *out_min = ymin;
        *out_max = ymax;
        return;
    }
    for (UINT k = 0; k < SLICES; k++) {
        s[k].sh = sh; s[k].src = src; s[k].pitch = pitch;
        s[k].y0 = (h * k) / SLICES;
        s[k].y1 = (h * (k + 1u)) / SLICES;
        s[k].ymin = s[k].y1; s[k].ymax = 0u;
        th[k] = NULL;
    }
    for (UINT k = 1u; k < SLICES; k++)
        th[k] = CreateThread(NULL, 0, a650_estd_scan_slice, &s[k], 0, NULL);
    a650_estd_scan_slice(&s[0]);
    for (UINT k = 1u; k < SLICES; k++) {
        if (th[k] != NULL) {
            WaitForSingleObject(th[k], 5000u);
            CloseHandle(th[k]);
        } else {
            /* thread creation failed: scan this slice on the calling thread */
            a650_estd_scan_slice(&s[k]);
        }
    }
    for (UINT k = 0; k < SLICES; k++) {
        if (s[k].ymin <= s[k].ymax) {
            if (s[k].ymin < ymin) ymin = s[k].ymin;
            if (s[k].ymax > ymax) ymax = s[k].ymax;
        }
    }
    *out_min = ymin;
    *out_max = ymax;
}

void a650_sync_estd_gdi_resource(A650D11Device *dev, A650D11Resource *res) {
    if (!dev || !res || !res->is_estd_gdi || !res->base.pResource ||
        res->base.hKMAllocation == 0 || !dev->base.pCtx1 ||
        !dev->base.KTCallbacks.pfnLock2Cb || !dev->base.KTCallbacks.pfnUnlock2Cb)
        return;
    ULONGLONG cur_frame = dev->estd_present_seq + 1ULL;
    if (res->estd_last_sync_frame == cur_frame)
        return;
    LARGE_INTEGER q0, q1, q2, q3, q4, qf;
    QueryPerformanceCounter(&q0);
    QueryPerformanceFrequency(&qf);
    D3DDDICB_LOCK2 lk = {0};
    lk.hAllocation = res->base.hKMAllocation;
    if (SUCCEEDED(dev->base.KTCallbacks.pfnLock2Cb(dev->base.hRTDevice.handle, &lk)) &&
        lk.pData != NULL) {
        UINT w = res->base.Width;
        UINT h = res->base.Height;
        UINT pitch = res->estd_pitch ? res->estd_pitch : (w * 4u);
        size_t total = (size_t)pitch * (size_t)h;
        const unsigned char *src = (const unsigned char *)lk.pData;

        QueryPerformanceCounter(&q1);
        if (!res->estd_shadow && total > 0 && total <= 64u * 1024u * 1024u) {
            res->estd_shadow = malloc(total);
            if (res->estd_shadow) {
                unsigned char *sh = (unsigned char *)res->estd_shadow;
                res->estd_shadow_size = total;
                memcpy(sh, src, total);
                QueryPerformanceCounter(&q2);
                ID3D11DeviceContext1_UpdateSubresource(
                    dev->base.pCtx1, res->base.pResource, 0, NULL,
                    sh, pitch, (UINT)total);
            } else {
                QueryPerformanceCounter(&q2);
            }
        } else if (res->estd_shadow && res->estd_shadow_size == total) {
            unsigned char *sh = (unsigned char *)res->estd_shadow;
            UINT y_min = h, y_max = 0;
            BOOLEAN need_scan = TRUE;
            BOOLEAN dirty = FALSE;

            if (res->estd_quiet >= 2u && h >= 128u) {
                /* Stable surface: instead of reading the whole surface every frame (6-30 ms for
                 * a 9.6 MB window in write-combined aperture memory), probe one contiguous 1/8
                 * slice per frame.  A clean probe keeps the uploaded texture as is; a probe that
                 * sees a change drops back to full scanning, so GDI updates reach the screen
                 * within at most a few frames and every frame while the surface keeps changing. */
                UINT block = (h + 7u) / 8u;
                UINT y0, y1;

                if (block < 16u) block = 16u;
                y0 = res->estd_probe_row;
                if (y0 >= h) y0 = 0u;
                y1 = y0 + block;
                if (y1 > h) y1 = h;
                res->estd_probe_row = (y1 >= h) ? 0u : y1;
                need_scan = FALSE;
                for (UINT y = y0; y < y1; y++) {
                    size_t off = (size_t)y * (size_t)pitch;
                    if (a650_estd_row_differs(sh + off, src + off, pitch)) {
                        need_scan = TRUE;
                        res->estd_quiet = 0u;
                        res->estd_probe_row = 0u;
                        break;
                    }
                }
            }
            if (need_scan) {
                a650_estd_scan_rows(sh, src, pitch, h, &y_min, &y_max);
                dirty = (y_min <= y_max) ? TRUE : FALSE;
                if (dirty)
                    res->estd_quiet = 0u;
                else if (res->estd_quiet < 32u)
                    res->estd_quiet++;
            }
            QueryPerformanceCounter(&q2);
            if (dirty) {
                size_t off = (size_t)y_min * (size_t)pitch;
                UINT band_h = (y_max - y_min) + 1u;
                size_t band_bytes = (size_t)band_h * (size_t)pitch;
                /* One read of the changed band from the aperture into the cached shadow; the
                 * upload then reads cached memory instead of write-combined aperture memory. */
                memcpy(sh + off, src + off, band_bytes);
                D3D11_BOX box = { 0u, y_min, 0u, w, y_max + 1u, 1u };
                ID3D11DeviceContext1_UpdateSubresource(
                    dev->base.pCtx1, res->base.pResource, 0, &box,
                    sh + off, pitch, (UINT)band_bytes);
            }
        } else {
            QueryPerformanceCounter(&q2);
            ID3D11DeviceContext1_UpdateSubresource(
                dev->base.pCtx1, res->base.pResource, 0, NULL,
                src, pitch, (UINT)total);
        }
        QueryPerformanceCounter(&q3);

        D3DDDICB_UNLOCK2 ulk = {0};
        ulk.hAllocation = res->base.hKMAllocation;
        (void)dev->base.KTCallbacks.pfnUnlock2Cb(dev->base.hRTDevice.handle, &ulk);
        res->estd_last_sync_frame = cur_frame;
        QueryPerformanceCounter(&q4);
        if (qf.QuadPart > 0) {
            UINT64 tot_us  = (UINT64)((q4.QuadPart - q0.QuadPart) * 1000000LL / qf.QuadPart);
            UINT64 lock_us = (UINT64)(((q1.QuadPart - q0.QuadPart) + (q4.QuadPart - q3.QuadPart)) * 1000000LL / qf.QuadPart);
            UINT64 scan_us = (UINT64)((q2.QuadPart - q1.QuadPart) * 1000000LL / qf.QuadPart);
            UINT64 up_us   = (UINT64)((q3.QuadPart - q2.QuadPart) * 1000000LL / qf.QuadPart);
            dev->elish_perf_estd_us += tot_us;
            dev->elish_perf_estd_calls++;
            dev->elish_perf_estd_lock_us += lock_us;
            dev->elish_perf_estd_scan_us += scan_us;
            dev->elish_perf_estd_up_us += up_us;
            dev->elish_perf_estd_bytes += (UINT64)total;
            {
                static volatile LONG geolog;
                LONG idx = InterlockedIncrement(&geolog);
                if (idx <= 4 || (idx % 120) == 0)
                    A650_WARN("ELISH-ESTD: sync #%ld %ux%u bytes=%llu took=%llu us (lock=%llu scan=%llu upload=%llu quiet=%u)",
                              idx, w, h, (unsigned long long)total, (unsigned long long)tot_us,
                              (unsigned long long)lock_us, (unsigned long long)scan_us,
                              (unsigned long long)up_us, res->estd_quiet);
            }
        }
    }
}

void a650_reap_retired_vk(A650D11Device *device, BOOL force_drain) {
    if (!device || !device->retire_lock_init)
        return;

    UINT64 completed = ~0ULL;
    if (!force_drain) {
        if (!device->base.pPresentFence)
            return;
        completed = ID3D11Fence_GetCompletedValue(device->base.pPresentFence);
    }

    A650D11RetiredVk *ready_head = NULL;
    A650D11RetiredVk *ready_tail = NULL;

    EnterCriticalSection(&device->retire_lock);
    A650D11RetiredVk *prev = NULL;
    A650D11RetiredVk *cur  = device->retired_head;
    while (cur) {
        A650D11RetiredVk *next = cur->next;
        if (force_drain || (cur->fence_value != 0ULL && cur->fence_value <= completed)) {
            if (prev)
                prev->next = next;
            else
                device->retired_head = next;
            if (cur == device->retired_tail)
                device->retired_tail = prev;
            if (device->retired_count > 0u)
                device->retired_count--;

            cur->next = NULL;
            if (ready_tail)
                ready_tail->next = cur;
            else
                ready_head = cur;
            ready_tail = cur;
        } else {
            prev = cur;
        }
        cur = next;
    }
    LeaveCriticalSection(&device->retire_lock);

    while (ready_head) {
        A650D11RetiredVk *next = ready_head->next;
        if (ready_head->vk_image != VK_NULL_HANDLE && device->vk_DestroyImage)
            device->vk_DestroyImage(device->vk_dev, ready_head->vk_image, NULL);
        if (ready_head->vk_memory != VK_NULL_HANDLE && device->vk_FreeMemory)
            device->vk_FreeMemory(device->vk_dev, ready_head->vk_memory, NULL);
        free(ready_head);
        ready_head = next;
    }
}

VOID APIENTRY a650_destroy_resource(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRESOURCE hResource) {
    A650D11Device *device     = (A650D11Device *)hDevice.pDrvPrivate;
    A650D11Resource *resource = (A650D11Resource *)hResource.pDrvPrivate;
    if (!device || !resource)
        return;

    if (device->av1_decoder_count > 0u)
        a650_video_flush_av1_for_resource(device, resource, 0u, 0xFFFFFFFFu);

    /* Evict any cached DXGI blit views referencing this physical DXVK resource and
     * retire stale primary allocation tracking BEFORE releasing pResource. */
    a650_dxgi_evict_resource_cache(device, resource->base.pResource, resource->base.hKMAllocation);

    if (resource->is_estd_gdi) {
        InterlockedDecrement(&device->estd_gdi_count);
        resource->is_estd_gdi = FALSE;
    }
    if (resource->estd_shadow) {
        free(resource->estd_shadow);
        resource->estd_shadow = NULL;
        resource->estd_shadow_size = 0;
    }
    if (resource->gop_mapped) {
        if (resource->vk_memory != VK_NULL_HANDLE && device->vk_dev && device->vk_UnmapMemory)
            device->vk_UnmapMemory(device->vk_dev, resource->vk_memory);
        resource->gop_mapped = NULL;
    }

    bool has_external_vk = (resource->vk_image != VK_NULL_HANDLE || resource->vk_memory != VK_NULL_HANDLE);

    if (resource->base.pResource) {
        ID3D11Resource_Release(resource->base.pResource);
        resource->base.pResource = NULL;
    }
    if (has_external_vk) {
        /* External VkImage/VkDeviceMemory are NOT owned by DXVK; retire them
         * asynchronously behind a timeline fence signal on device->base.pPresentFence
         * so window dragging, resizing, Task View, and Electron UI suffer ZERO
         * synchronous GPU-idle CPU stalls. */
        bool deferred = false;
        if (device->retire_lock_init && device->base.presentLockInit &&
            device->base.presentFenceReady && !device->base.presentFenceDisabled &&
            device->base.pPresentFence && device->base.pCtx4 && device->base.pDev1 &&
            SUCCEEDED(ID3D11Device1_GetDeviceRemovedReason(device->base.pDev1))) {
            a650_reap_retired_vk(device, FALSE);

            A650D11RetiredVk *item = (A650D11RetiredVk *)malloc(sizeof(*item));
            if (item) {
                EnterCriticalSection(&device->base.presentLock);
                UINT64 sig_val = ++device->base.presentFenceValue;
                HRESULT hr_sig = ID3D11DeviceContext4_Signal(
                    device->base.pCtx4, device->base.pPresentFence, sig_val);
                LeaveCriticalSection(&device->base.presentLock);

                if (SUCCEEDED(hr_sig)) {
                    item->next        = NULL;
                    item->vk_image    = resource->vk_image;
                    item->vk_memory   = resource->vk_memory;
                    item->fence_value = sig_val;
                    resource->vk_image         = VK_NULL_HANDLE;
                    resource->vk_memory        = VK_NULL_HANDLE;

                    EnterCriticalSection(&device->retire_lock);
                    if (device->retired_tail)
                        device->retired_tail->next = item;
                    else
                        device->retired_head = item;
                    device->retired_tail = item;
                    UINT pending = ++device->retired_count;
                    LeaveCriticalSection(&device->retire_lock);

                    /* Bounded VRAM backpressure if an app destroys >=16 shared textures
                     * without presenting or flushing: kick the submission queue and reap. */
                    if (pending >= 16u) {
                        (void)DXVK_IDXGIVkInteropDevice1_FlushRenderingCommands(device->base.pDev1);
                        a650_reap_retired_vk(device, FALSE);
                    }
                    deferred = true;
                } else {
                    free(item);
                }
            }
        }
        if (!deferred && device->base.pDev1 &&
            SUCCEEDED(ID3D11Device1_GetDeviceRemovedReason(device->base.pDev1))) {
            (void)DXVK_IDXGIVkInteropDevice1_FlushRenderingCommands(device->base.pDev1);
            (void)a650_sync_gpu_done(device);
        } else if (!deferred && device->retire_lock_init &&
                   device->base.pDev1 &&
                   FAILED(ID3D11Device1_GetDeviceRemovedReason(device->base.pDev1))) {
            /* Device is already lost: defer external VkImage/VkDeviceMemory release
             * to DestroyDevice (after ClearState/Flush) so an unwinding DXVK CS thread
             * never touches freed Vulkan objects. */
            A650D11RetiredVk *item = (A650D11RetiredVk *)malloc(sizeof(*item));
            if (item) {
                item->next        = NULL;
                item->vk_image    = resource->vk_image;
                item->vk_memory   = resource->vk_memory;
                item->fence_value = 0ULL;
                resource->vk_image         = VK_NULL_HANDLE;
                resource->vk_memory        = VK_NULL_HANDLE;
                EnterCriticalSection(&device->retire_lock);
                if (device->retired_tail)
                    device->retired_tail->next = item;
                else
                    device->retired_head = item;
                device->retired_tail = item;
                device->retired_count++;
                LeaveCriticalSection(&device->retire_lock);
            }
        }
    }
    /* f681: a zero-copy resource BORROWSED the framebuffer's image/memory - those must
     * not be destroyed here (the framebuffer owns them).  Only the normal image the
     * resource had created is released. */
    if (resource->fb_borrowed) {
        resource->vk_image  = VK_NULL_HANDLE;
        resource->vk_memory = VK_NULL_HANDLE;
    } else {
        if (resource->vk_image != VK_NULL_HANDLE && device->vk_DestroyImage) {
            device->vk_DestroyImage(device->vk_dev, resource->vk_image, NULL);
            resource->vk_image = VK_NULL_HANDLE;
        }
        if (resource->vk_memory != VK_NULL_HANDLE && device->vk_FreeMemory) {
            device->vk_FreeMemory(device->vk_dev, resource->vk_memory, NULL);
            resource->vk_memory = VK_NULL_HANDLE;
        }
    }
    if (resource->zc_spare_image != VK_NULL_HANDLE && device->vk_DestroyImage) {
        device->vk_DestroyImage(device->vk_dev, resource->zc_spare_image, NULL);
        resource->zc_spare_image = VK_NULL_HANDLE;
    }
    if (resource->zc_spare_memory != VK_NULL_HANDLE && device->vk_FreeMemory) {
        device->vk_FreeMemory(device->vk_dev, resource->zc_spare_memory, NULL);
        resource->zc_spare_memory = VK_NULL_HANDLE;
    }
    if (resource->fb_borrowed) {
        resource->fb_borrowed = FALSE;
        if (device->elish_fb_zc_used > 0u)
            device->elish_fb_zc_used--;
        resource->fb_slot = -1;
    }
    if (resource->is_resident && resource->base.hKMAllocation != 0) {
        a650_evict(device, resource->base.hKMAllocation);
        resource->is_resident = FALSE;
    }
    /* Per WDDM D3D10/D3D11 UMD spec, DestroyResource MUST call pfnDeallocateCb for BOTH
     * CreateResource and OpenResource so dxgkrnl closes this device's KMT handle and calls
     * KMD CloseAllocation/DestroyAllocation (otherwise DWM leaks every resized swapchain BO!). */
    if ((resource->base.hKMAllocation != 0 || resource->base.hKMResource != 0) &&
        device->base.KTCallbacks.pfnDeallocateCb) {
        HRESULT hr_dealloc = E_FAIL;
        if (resource->base.hRTResource.handle != NULL) {
            D3DDDICB_DEALLOCATE dealloc = {
                .hResource      = resource->base.hRTResource.handle,
                .NumAllocations = 0,
                .HandleList     = NULL,
            };
            hr_dealloc = device->base.KTCallbacks.pfnDeallocateCb(device->base.hRTDevice.handle, &dealloc);
        }
        if (FAILED(hr_dealloc) && resource->base.hKMAllocation != 0) {
            D3DDDICB_DEALLOCATE dealloc = {
                .hResource      = NULL,
                .NumAllocations = 1,
                .HandleList     = &resource->base.hKMAllocation,
            };
            (void)device->base.KTCallbacks.pfnDeallocateCb(device->base.hRTDevice.handle, &dealloc);
        }
    }
    memset(resource, 0, sizeof(*resource));
}
