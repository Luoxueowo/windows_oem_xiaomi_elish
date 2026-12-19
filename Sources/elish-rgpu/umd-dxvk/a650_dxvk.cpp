/*
 * Adreno 650 Pure-DXVK WDDM D3D11 UMD — DXVK C++ Interop Bridge
 * SPDX-License-Identifier: AGPL-3.0-or-later
 * Adapted from Droid-VM/virtio-d3d11 dxvk.cpp.
 */
#include <algorithm>
#include <cstring>

#include <d3d11_buffer.h>
#include <d3d11_context_imm.h>
#include <d3d11_device.h>
#include <d3d11_fence.h>
#include <d3d11_texture.h>
#include <dxgi_interfaces.h>
#include <dxgi_factory.h>
#include <dxgi_adapter.h>

namespace dxvk {

struct A650DxvkVideoBridge {
  static HRESULT ImportVideoBuffer(
      ID3D11Device1 *device, VkBuffer vkBuf, uint64_t size, void **ppDxvkBuf) {
    if (!device || vkBuf == VK_NULL_HANDLE || size == 0u || !ppDxvkBuf)
      return E_INVALIDARG;
    *ppDxvkBuf = nullptr;
    try {
      auto *d3d11Dev = static_cast<D3D11Device *>(device);
      Rc<DxvkDevice> dxvkDev = d3d11Dev->GetDXVKDevice();
      if (dxvkDev == nullptr)
        return E_FAIL;

      DxvkBufferCreateInfo ci = { };
      ci.size   = size;
      ci.usage  = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
      ci.stages = VK_PIPELINE_STAGE_TRANSFER_BIT;
      ci.access = VK_ACCESS_TRANSFER_READ_BIT;

      DxvkBufferImportInfo imp = { };
      imp.buffer = vkBuf;
      imp.offset = 0u;
      imp.mapPtr = nullptr;

      Rc<DxvkBuffer> buf = dxvkDev->importBuffer(ci, imp, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
      if (buf == nullptr)
        return E_OUTOFMEMORY;
      *ppDxvkBuf = new Rc<DxvkBuffer>(std::move(buf));
      return S_OK;
    } catch (const DxvkError &e) {
      Logger::err(e.message());
      return E_FAIL;
    }
  }

  static void ReleaseVideoBuffer(void *pDxvkBuf) {
    if (!pDxvkBuf)
      return;
    delete static_cast<Rc<DxvkBuffer> *>(pDxvkBuf);
  }

  static HRESULT CopyVideoBufferToTexture2D(
      ID3D11DeviceContext1 *ctx, ID3D11Resource *dstRes,
      UINT mipSlice, UINT arraySlice,
      void *pSrcDxvkBuf, uint32_t srcStride, uint32_t srcHeight,
      uint32_t dstWidth, uint32_t dstHeight,
      uint64_t *outSeqNum) {
    if (!ctx || !dstRes || !pSrcDxvkBuf || srcStride == 0u || srcHeight == 0u)
      return E_INVALIDARG;

    D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    dstRes->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D)
      return E_INVALIDARG;

    auto *tex2d = static_cast<D3D11Texture2D *>(dstRes);
    D3D11CommonTexture *commonTex = tex2d->GetCommonTexture();
    if (!commonTex)
      return E_INVALIDARG;

    const D3D11_COMMON_TEXTURE_DESC *desc = commonTex->Desc();
    Rc<DxvkImage> dstImage = commonTex->GetImage();
    if (!desc || dstImage == nullptr)
      return E_INVALIDARG;
    if (mipSlice >= desc->MipLevels || arraySlice >= desc->ArraySize)
      return E_INVALIDARG;

    const DxvkFormatInfo *fmtInfo = dstImage->formatInfo();
    if (!fmtInfo || !fmtInfo->flags.test(DxvkFormatFlag::MultiPlane))
      return E_INVALIDARG;

    uint32_t copyW = std::min<uint32_t>(dstWidth ? dstWidth : desc->Width, desc->Width) & ~1u;
    uint32_t copyH = std::min<uint32_t>(dstHeight ? dstHeight : desc->Height, desc->Height) & ~1u;
    if (copyW == 0u || copyH == 0u)
      return S_OK;

    Rc<DxvkBuffer> srcBuf = *static_cast<Rc<DxvkBuffer> *>(pSrcDxvkBuf);
    if (srcBuf == nullptr)
      return E_INVALIDARG;
    VkDeviceSize uvOffset = static_cast<VkDeviceSize>(srcStride) * static_cast<VkDeviceSize>(srcHeight);
    VkDeviceSize needEnd  = uvOffset + static_cast<VkDeviceSize>(srcStride) * static_cast<VkDeviceSize>(copyH / 2u);
    if (needEnd > srcBuf->info().size)
      return E_INVALIDARG;

    auto *immCtx = static_cast<D3D11ImmediateContext *>(ctx);
    D3D10DeviceLock lock = immCtx->LockContext();

    VkExtent3D extent = { copyW, copyH, 1u };
    VkImageSubresourceLayers sub0 = { VK_IMAGE_ASPECT_PLANE_0_BIT, mipSlice, arraySlice, 1u };
    VkImageSubresourceLayers sub1 = { VK_IMAGE_ASPECT_PLANE_1_BIT, mipSlice, arraySlice, 1u };

    immCtx->EmitCs([
      cDstImage = std::move(dstImage),
      cSrcBuf   = std::move(srcBuf),
      cSub0     = sub0,
      cSub1     = sub1,
      cExtent   = extent,
      cStride   = static_cast<VkDeviceSize>(srcStride),
      cUvOff    = uvOffset
    ] (DxvkContext *c) {
      c->copyBufferToImage(
        cDstImage, cSub0, VkOffset3D { 0, 0, 0 }, cExtent,
        cSrcBuf, 0u, cStride, 0u, VK_FORMAT_UNDEFINED);
      c->copyBufferToImage(
        cDstImage, cSub1, VkOffset3D { 0, 0, 0 }, cExtent,
        cSrcBuf, cUvOff, cStride, 0u, VK_FORMAT_UNDEFINED);
    });

    UINT subres = D3D11CalcSubresource(mipSlice, arraySlice, desc->MipLevels);
    uint64_t seqNum = immCtx->GetCurrentSequenceNumber();
    immCtx->TrackTextureSequenceNumber(commonTex, subres);
    if (outSeqNum)
      *outSeqNum = seqNum;
    return S_OK;
  }

  static BOOL IsVideoBufferInUse(
      ID3D11DeviceContext1 *ctx, void *pDxvkBuf, uint64_t seqNum) {
    if (!ctx || !pDxvkBuf)
      return FALSE;
    auto *immCtx = static_cast<D3D11ImmediateContext *>(ctx);
    const Rc<DxvkBuffer> &buf = *static_cast<Rc<DxvkBuffer> *>(pDxvkBuf);
    if (buf == nullptr)
      return FALSE;
    if (immCtx->m_csThread.lastSequenceNumber() < seqNum)
      return TRUE;
    return buf->isInUse(DxvkAccess::Read) ? TRUE : FALSE;
  }

  static void WaitVideoBuffer(
      ID3D11DeviceContext1 *ctx, void *pDxvkBuf, uint64_t seqNum) {
    if (!ctx || !pDxvkBuf)
      return;
    auto *immCtx = static_cast<D3D11ImmediateContext *>(ctx);
    const Rc<DxvkBuffer> &buf = *static_cast<Rc<DxvkBuffer> *>(pDxvkBuf);
    if (buf == nullptr)
      return;
    D3D10DeviceLock lock = immCtx->LockContext();
    immCtx->WaitForResource(*buf, seqNum, D3D11_MAP_WRITE, 0u);
  }
};

} /* namespace dxvk */

extern "C" {
#include "a650_dxvk.h"

HRESULT DXVK_CreateDXGIFactory(const A650VkInstanceInfo *instance, REFIID riid, void **ppFactory) {
    if (!instance || !ppFactory)
        return E_INVALIDARG;
    try {
        dxvk::DxvkInstanceImportInfo args { };
        args.loaderProc = instance->loader_proc;
        args.instance = instance->instance;
        args.extensionCount = instance->extension_count;
        args.extensionNames = const_cast<const char **>(instance->extension_names);
        dxvk::Com<dxvk::DxgiFactory> factory = new dxvk::DxgiFactory(args, 0);
        return factory->QueryInterface(riid, ppFactory);
    } catch (const dxvk::DxvkError &e) {
        dxvk::Logger::err(e.message());
        return E_FAIL;
    }
}

VkSemaphore DXVK_ID3D11Fence_GetVkSemaphore(ID3D11Fence *fence) {
    dxvk::D3D11Fence *d3d11_fence = static_cast<dxvk::D3D11Fence *>(fence);
    if (!d3d11_fence)
        return VK_NULL_HANDLE;
    return d3d11_fence->GetFence()->handle();
}

HRESULT DXVK_IDXGIVkInteropDevice1_GetVulkanHandles(
    ID3D11Device1 *device, VkInstance *pInstance, VkPhysicalDevice *pPhysDev, VkDevice *pDevice)
{
    if (!device)
        return E_INVALIDARG;
    IDXGIVkInteropDevice1 *interop_device = nullptr;
    HRESULT hr = device->QueryInterface(__uuidof(IDXGIVkInteropDevice1), (void **)&interop_device);
    if (FAILED(hr) || !interop_device)
        return FAILED(hr) ? hr : E_NOINTERFACE;

    interop_device->GetVulkanHandles(pInstance, pPhysDev, pDevice);
    interop_device->Release();
    return S_OK;
}

HRESULT DXVK_IDXGIVkInteropDevice1_CreateTexture2DFromVkImageEx(
    ID3D11Device1 *device, const D3D11_TEXTURE2D_DESC1 *pDesc, VkImage vkImage,
    BOOL isLinear, BOOL isOpened, ID3D11Texture2D **ppTexture2D)
{
    if (!device || !pDesc || !ppTexture2D)
        return E_INVALIDARG;
    *ppTexture2D = nullptr;

    dxvk::D3D11_COMMON_TEXTURE_DESC desc = {};
    desc.Width          = pDesc->Width;
    desc.Height         = pDesc->Height;
    desc.Depth          = 1;
    desc.MipLevels      = pDesc->MipLevels;
    desc.ArraySize      = pDesc->ArraySize;
    desc.Format         = pDesc->Format;
    desc.SampleDesc     = pDesc->SampleDesc;
    desc.Usage          = pDesc->Usage;
    desc.BindFlags      = pDesc->BindFlags;
    desc.CPUAccessFlags = pDesc->CPUAccessFlags;
    desc.MiscFlags      = pDesc->MiscFlags;
    desc.TextureLayout  = pDesc->TextureLayout;

    HRESULT hr = dxvk::D3D11CommonTexture::NormalizeTextureProperties(&desc);
    if (FAILED(hr))
        return hr;

    DXGI_USAGE importFlags = 0u;
    if (isLinear)
        importFlags |= 0x40000000u; /* A650_DXVK_IMPORT_LINEAR -> VK_IMAGE_TILING_LINEAR */
    if (isOpened)
        importFlags |= 0x20000000u; /* A650_DXVK_IMPORT_OPENED -> VK_IMAGE_LAYOUT_GENERAL */

    try {
        auto *d3d11Dev = static_cast<dxvk::D3D11Device *>(device);
        dxvk::Com<dxvk::D3D11Texture2D> texture =
            new dxvk::D3D11Texture2D(d3d11Dev, &desc, importFlags, vkImage);
        *ppTexture2D = texture.ref();
        return S_OK;
    } catch (const dxvk::DxvkError &e) {
        dxvk::Logger::err(e.message());
        return E_INVALIDARG;
    }
}

HRESULT DXVK_IDXGIVkInteropDevice1_CreateTexture2DFromVkImage(
    ID3D11Device1 *device, const D3D11_TEXTURE2D_DESC1 *pDesc, VkImage vkImage, ID3D11Texture2D **ppTexture2D)
{
    return DXVK_IDXGIVkInteropDevice1_CreateTexture2DFromVkImageEx(
        device, pDesc, vkImage, FALSE, FALSE, ppTexture2D);
}

HRESULT DXVK_IDXGIVkInteropDevice1_FlushRenderingCommands(ID3D11Device1 *device)
{
    if (!device)
        return E_INVALIDARG;
    /* Direct call into DXVK's immediate context — identical to
     * D3D11VkInterop::FlushRenderingCommands(), avoiding per-Present COM
     * QueryInterface/Release AND redundant LockSubmissionQueue()/ReleaseSubmissionQueue()
     * while guaranteeing vkQueueSubmit() has entered KMD and stamped Bo->LastFence. */
    try {
        auto *d3d11Dev = static_cast<dxvk::D3D11Device *>(device);
        auto *immCtx = d3d11Dev->GetContext();
        if (!immCtx)
            return E_FAIL;
        auto lock = immCtx->LockContext();
        immCtx->ExecuteFlush(dxvk::GpuFlushType::ExplicitFlush, nullptr, true);
        return S_OK;
    } catch (const dxvk::DxvkError &e) {
        dxvk::Logger::err(e.message());
        return E_FAIL;
    }
}

void DXVK_TrimMemory(ID3D11Device1 *device)
{
    if (!device)
        return;
    try {
        auto *d3d11Dev = static_cast<dxvk::D3D11Device *>(device);
        dxvk::Rc<dxvk::DxvkDevice> dxvkDev = d3d11Dev->GetDXVKDevice();
        if (dxvkDev != nullptr)
            dxvkDev->trimMemory();
    } catch (const dxvk::DxvkError &e) {
        dxvk::Logger::err(e.message());
    }
}

HRESULT DXVK_ReadBufferBytes(
    ID3D11Device1 *device, ID3D11DeviceContext1 *ctx,
    ID3D11Resource *res, UINT offset, UINT size, void *dst)
{
    if (!device || !ctx || !res || !dst)
        return E_INVALIDARG;
    if (size == 0u)
        return S_OK;

    D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    res->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_BUFFER)
        return E_INVALIDARG;

    auto *buf = static_cast<dxvk::D3D11Buffer *>(res);
    const D3D11_BUFFER_DESC *desc = buf->Desc();
    if (!desc || (uint64_t)offset + (uint64_t)size > desc->ByteWidth)
        return E_INVALIDARG;

    /* Fast path: DYNAMIC / STAGING buffers on Adreno 650 UMA are host-coherent mapped. */
    if (buf->GetMapMode() == dxvk::D3D11_COMMON_BUFFER_MAP_MODE_DIRECT) {
        const void *mapPtr = buf->GetMapPtr();
        if (mapPtr) {
            std::memcpy(dst, reinterpret_cast<const uint8_t *>(mapPtr) + offset, size);
            return S_OK;
        }
    }

    /* Fallback: GPU-only DEFAULT buffer -> staging copy + Map(READ). */
    D3D11_BUFFER_DESC stgDesc = {};
    stgDesc.ByteWidth = size;
    stgDesc.Usage = D3D11_USAGE_STAGING;
    stgDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

    ID3D11Buffer *stg = nullptr;
    HRESULT hr = device->CreateBuffer(&stgDesc, nullptr, &stg);
    if (FAILED(hr) || !stg)
        return FAILED(hr) ? hr : E_OUTOFMEMORY;

    D3D11_BOX srcBox = {};
    srcBox.left = offset;
    srcBox.top = 0;
    srcBox.front = 0;
    srcBox.right = offset + size;
    srcBox.bottom = 1;
    srcBox.back = 1;
    ctx->CopySubresourceRegion(stg, 0, 0, 0, 0, res, 0, &srcBox);

    D3D11_MAPPED_SUBRESOURCE mapped = {};
    hr = ctx->Map(stg, 0, D3D11_MAP_READ, 0, &mapped);
    if (SUCCEEDED(hr) && mapped.pData) {
        std::memcpy(dst, mapped.pData, size);
        ctx->Unmap(stg, 0);
    }
    stg->Release();
    return hr;
}

HRESULT DXVK_ImportVideoBuffer(
    ID3D11Device1 *device, VkBuffer vkBuf, uint64_t size, void **ppDxvkBuf)
{
    return dxvk::A650DxvkVideoBridge::ImportVideoBuffer(device, vkBuf, size, ppDxvkBuf);
}

void DXVK_ReleaseVideoBuffer(void *pDxvkBuf)
{
    dxvk::A650DxvkVideoBridge::ReleaseVideoBuffer(pDxvkBuf);
}

HRESULT DXVK_CopyVideoBufferToTexture2D(
    ID3D11DeviceContext1 *ctx, ID3D11Resource *dstRes,
    UINT mipSlice, UINT arraySlice,
    void *pSrcDxvkBuf, uint32_t srcStride, uint32_t srcHeight,
    uint32_t dstWidth, uint32_t dstHeight,
    uint64_t *outSeqNum)
{
    return dxvk::A650DxvkVideoBridge::CopyVideoBufferToTexture2D(
        ctx, dstRes, mipSlice, arraySlice, pSrcDxvkBuf, srcStride, srcHeight,
        dstWidth, dstHeight, outSeqNum);
}

BOOL DXVK_IsVideoBufferInUse(
    ID3D11DeviceContext1 *ctx, void *pDxvkBuf, uint64_t seqNum)
{
    return dxvk::A650DxvkVideoBridge::IsVideoBufferInUse(ctx, pDxvkBuf, seqNum);
}

void DXVK_WaitVideoBuffer(
    ID3D11DeviceContext1 *ctx, void *pDxvkBuf, uint64_t seqNum)
{
    dxvk::A650DxvkVideoBridge::WaitVideoBuffer(ctx, pDxvkBuf, seqNum);
}

} /* extern "C" */
