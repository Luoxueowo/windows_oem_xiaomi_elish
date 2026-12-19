/*
 * Adreno 650 Pure-DXVK WDDM D3D11 UMD 鈥?Direct Turnip Vulkan ICD Bootstrap
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Loads sibling vulkan_freedreno.dll (ARM64X) / vulkan_freedreno_x86.dll (x86)
 * directly with ZERO dependency on vulkan-1.dll or droidvm_vulkan.dll, pins the
 * ICD module for process lifetime (avoiding Mesa TLS teardown crashes in
 * ntdll!LdrUnloadDll), intercepts instance/device layer queries that raw ICDs
 * do not export, and configures persistent DXVK + Turnip shader cache dirs.
 */
#ifndef A650_VK_BOOTSTRAP_H
#define A650_VK_BOOTSTRAP_H

#include <windows.h>
#include <vulkan/vulkan.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Ensure DXVK_SHADER_CACHE_PATH and DXVK_LOG_LEVEL are initialized safely. */
void a650_ensure_shader_cache_env(void);

/* Load and pin sibling Turnip ICD and return our DXVK-safe GetInstanceProcAddr shim. */
PFN_vkGetInstanceProcAddr a650_vk_get_shim_gipa(void);

static inline HMODULE a650_vk_get_icd_module(void) {
#if defined(_M_IX86) || defined(__i386__)
    HMODULE h = GetModuleHandleA("vulkan_freedreno_x86.dll");
    if (h) return h;
#elif defined(_M_AMD64) || defined(__x86_64__)
    HMODULE h = GetModuleHandleA("vulkan_freedreno_x64.dll");
    if (h) return h;
#endif
    return GetModuleHandleA("vulkan_freedreno.dll");
}

#ifdef __cplusplus
}
#endif

#endif /* A650_VK_BOOTSTRAP_H */
