/*
 * Adreno 650 Pure-DXVK WDDM D3D11 UMD — DXVK C++ Interop Bridge
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef A650_DXVK_H
#define A650_DXVK_H

#include <d3d11_4.h>
#include <vulkan/vulkan.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct A650VkInstanceInfo {
    PFN_vkGetInstanceProcAddr loader_proc;
    VkInstance                instance;
    uint32_t                  extension_count;
    const char *const        *extension_names;
} A650VkInstanceInfo;

HRESULT DXVK_CreateDXGIFactory(const A650VkInstanceInfo *instance, REFIID riid, void **ppFactory);
VkSemaphore DXVK_ID3D11Fence_GetVkSemaphore(ID3D11Fence *fence);
HRESULT DXVK_IDXGIVkInteropDevice1_GetVulkanHandles(
    ID3D11Device1 *device, VkInstance *pInstance, VkPhysicalDevice *pPhysDev, VkDevice *pDevice);
HRESULT DXVK_IDXGIVkInteropDevice1_CreateTexture2DFromVkImage(
    ID3D11Device1 *device, const D3D11_TEXTURE2D_DESC1 *pDesc, VkImage vkImage, ID3D11Texture2D **ppTexture2D);
HRESULT DXVK_IDXGIVkInteropDevice1_CreateTexture2DFromVkImageEx(
    ID3D11Device1 *device, const D3D11_TEXTURE2D_DESC1 *pDesc, VkImage vkImage,
    BOOL isLinear, BOOL isOpened, ID3D11Texture2D **ppTexture2D);
HRESULT DXVK_IDXGIVkInteropDevice1_FlushRenderingCommands(ID3D11Device1 *device);
void    DXVK_TrimMemory(ID3D11Device1 *device);

/* Zero-copy readback from DXVK D3D11Buffer (DYNAMIC/STAGING direct mapPtr, or staging copy fallback) */
HRESULT DXVK_ReadBufferBytes(
    ID3D11Device1 *device, ID3D11DeviceContext1 *ctx,
    ID3D11Resource *res, UINT offset, UINT size, void *dst);

/* Zero-copy QcomIris -> Turnip/DXVK GPU hardware buffer-to-image transfer (0 CPU pixel copies!) */
HRESULT DXVK_ImportVideoBuffer(
    ID3D11Device1 *device, VkBuffer vkBuf, uint64_t size, void **ppDxvkBuf);
void DXVK_ReleaseVideoBuffer(void *pDxvkBuf);
HRESULT DXVK_CopyVideoBufferToTexture2D(
    ID3D11DeviceContext1 *ctx, ID3D11Resource *dstRes,
    UINT mipSlice, UINT arraySlice,
    void *pSrcDxvkBuf, uint32_t srcStride, uint32_t srcHeight,
    uint32_t dstWidth, uint32_t dstHeight,
    uint64_t *outSeqNum);
BOOL DXVK_IsVideoBufferInUse(
    ID3D11DeviceContext1 *ctx, void *pDxvkBuf, uint64_t seqNum);
void DXVK_WaitVideoBuffer(
    ID3D11DeviceContext1 *ctx, void *pDxvkBuf, uint64_t seqNum);

#ifdef __cplusplus
}
#endif

#endif /* A650_DXVK_H */
