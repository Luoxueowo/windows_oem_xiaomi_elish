/*
 * Adreno 650 Pure-DXVK WDDM D3D11 UMD — Direct Turnip Vulkan ICD Bootstrap
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "a650_d11_common.h"
#include "a650_vk_bootstrap.h"

/* =========================================================================
 * Persistent Shader Cache Setup (DXVK IR Cache + Turnip Vulkan ISA Cache)
 * ========================================================================= */

static bool a650_mkdir_parents(const char *path) {
    if (!path || !path[0])
        return false;
    char tmp[MAX_PATH];
    size_t len = strlen(path);
    if (len >= sizeof(tmp))
        return false;
    memcpy(tmp, path, len + 1u);
    for (size_t i = 0; i < len; i++) {
        if (tmp[i] == '/')
            tmp[i] = '\\';
    }
    for (size_t i = 1; i < len; i++) {
        if (tmp[i] == '\\') {
            if (tmp[i - 1u] == ':')
                continue;
            tmp[i] = '\0';
            CreateDirectoryA(tmp, NULL);
            tmp[i] = '\\';
        }
    }
    CreateDirectoryA(tmp, NULL);
    DWORD attrs = GetFileAttributesA(tmp);
    return (attrs != INVALID_FILE_ATTRIBUTES) && ((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0);
}

static bool a650_dir_is_writable(const char *dir) {
    if (!a650_mkdir_parents(dir))
        return false;
    char probe[MAX_PATH];
    int n = snprintf(probe, sizeof(probe), "%s\\.a650_probe_%lu", dir, (unsigned long)GetCurrentProcessId());
    if (n <= 0 || (size_t)n >= sizeof(probe))
        return false;
    HANDLE h = CreateFileA(probe, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    CloseHandle(h);
    return true;
}

static void a650_set_env_both(const char *name, const char *val) {
    SetEnvironmentVariableA(name, val);
    _putenv_s(name, val);
}

static INIT_ONCE g_shader_cache_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK a650_init_shader_cache_once(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once; (void)param; (void)ctx;
    char existing[MAX_PATH] = {0};

    /* Opt-in diagnostic sentinel file (off by default for zero overhead). */
    if (GetFileAttributesA("C:\\Users\\Public\\elish_d3d11_log.enable") != INVALID_FILE_ATTRIBUTES ||
        GetFileAttributesA("C:\\Users\\Public\\adreno_d3d11_log.enable") != INVALID_FILE_ATTRIBUTES) {
        if (GetEnvironmentVariableA("ADRENO_D3D11_LOG_FILE", existing, sizeof(existing)) == 0)
            a650_set_env_both("ADRENO_D3D11_LOG_FILE", "C:\\Users\\Public\\elish_d3d11_umd.log");
        if (GetEnvironmentVariableA("DXVK_LOG_LEVEL", existing, sizeof(existing)) == 0)
            a650_set_env_both("DXVK_LOG_LEVEL", "warn");
    } else if (GetEnvironmentVariableA("DXVK_LOG_LEVEL", existing, sizeof(existing)) == 0) {
        /* Default DXVK logging to silent so DWM/Explorer/games incur zero log overhead. */
        a650_set_env_both("DXVK_LOG_LEVEL", "none");
    }

    /* ELISH-PAD5PRO (Adreno 650): do NOT override TU_DEBUG with A7xx-only 'nocb'.
     * Phase 2 Turnip (tu_knl_wddm.cc) already configures verified A650 defaults. */

    /* Configure persistent DXVK IR shader cache (%LOCALAPPDATA%\ElishGpu\shader_cache\dxvk).
     * Turnip independently caches compiled SPIR-V -> Adreno A650 ir3 ISA binaries in
     * %LOCALAPPDATA%\ElishGpu\shader_cache\vulkan. */
    DWORD n = GetEnvironmentVariableA("DXVK_SHADER_CACHE_PATH", existing, sizeof(existing));
    if (n > 0 && n < sizeof(existing)) {
        (void)a650_mkdir_parents(existing);
        return TRUE;
    }

    char base[MAX_PATH] = {0};
    char candidate[MAX_PATH] = {0};

    /* 1. Per-user LOCALAPPDATA */
    n = GetEnvironmentVariableA("LOCALAPPDATA", base, sizeof(base));
    if (n > 0 && n < sizeof(base) &&
        a650_d11_format_cache_dir(base, "dxvk", candidate, sizeof(candidate)) &&
        a650_dir_is_writable(candidate)) {
        a650_set_env_both("DXVK_SHADER_CACHE_PATH", candidate);
        return TRUE;
    }

    /* 2. Process TEMP (works for SYSTEM / DWM / services where LOCALAPPDATA may be unset) */
    n = GetTempPathA((DWORD)sizeof(base), base);
    if (n > 0 && n < sizeof(base) &&
        a650_d11_format_cache_dir(base, "dxvk", candidate, sizeof(candidate)) &&
        a650_dir_is_writable(candidate)) {
        a650_set_env_both("DXVK_SHADER_CACHE_PATH", candidate);
        return TRUE;
    }

    /* 3. Machine-wide ProgramData fallback */
    n = GetEnvironmentVariableA("ProgramData", base, sizeof(base));
    if (n == 0 || n >= sizeof(base))
        strcpy(base, "C:\\ProgramData");
    if (a650_d11_format_cache_dir(base, "dxvk", candidate, sizeof(candidate)) &&
        a650_dir_is_writable(candidate)) {
        a650_set_env_both("DXVK_SHADER_CACHE_PATH", candidate);
    }
    return TRUE;
}

void a650_ensure_shader_cache_env(void) {
    InitOnceExecuteOnce(&g_shader_cache_once, a650_init_shader_cache_once, NULL, NULL);
}

/* =========================================================================
 * Pinned Direct Turnip ICD Loader + Layer Query Shim
 * ========================================================================= */

static INIT_ONCE g_vk_icd_once = INIT_ONCE_STATIC_INIT;
static HMODULE g_vk_icd_mod = NULL;
static PFN_vkGetInstanceProcAddr g_vk_icd_gipa = NULL;

static VKAPI_ATTR VkResult VKAPI_CALL a650_vk_EnumerateInstanceLayerProperties(
    uint32_t *pPropertyCount, VkLayerProperties *pProperties)
{
    (void)pProperties;
    if (pPropertyCount)
        *pPropertyCount = 0;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL a650_vk_EnumerateDeviceLayerProperties(
    VkPhysicalDevice physicalDevice, uint32_t *pPropertyCount, VkLayerProperties *pProperties)
{
    (void)physicalDevice;
    (void)pProperties;
    if (pPropertyCount)
        *pPropertyCount = 0;
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL a650_vk_EnumerateInstanceExtensionPropertiesFallback(
    const char *pLayerName, uint32_t *pPropertyCount, VkExtensionProperties *pProperties)
{
    (void)pLayerName;
    (void)pProperties;
    if (pPropertyCount)
        *pPropertyCount = 0;
    return VK_SUCCESS;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL a650_vk_GetInstanceProcAddr(
    VkInstance instance, const char *pName)
{
    if (!pName)
        return NULL;

    /* Raw Vulkan ICDs (vulkan_freedreno.dll) do not implement loader layer queries;
     * DXVK unconditionally invokes vkEnumerateInstanceLayerProperties(). */
    if (strcmp(pName, "vkGetInstanceProcAddr") == 0)
        return (PFN_vkVoidFunction)a650_vk_GetInstanceProcAddr;
    if (strcmp(pName, "vkEnumerateInstanceLayerProperties") == 0)
        return (PFN_vkVoidFunction)a650_vk_EnumerateInstanceLayerProperties;
    if (strcmp(pName, "vkEnumerateDeviceLayerProperties") == 0)
        return (PFN_vkVoidFunction)a650_vk_EnumerateDeviceLayerProperties;

    PFN_vkVoidFunction fn = g_vk_icd_gipa ? g_vk_icd_gipa(instance, pName) : NULL;
    if (!fn && strcmp(pName, "vkEnumerateInstanceExtensionProperties") == 0)
        return (PFN_vkVoidFunction)a650_vk_EnumerateInstanceExtensionPropertiesFallback;
    return fn;
}

static HMODULE a650_load_sibling_dll(const char *dll_name) {
    HMODULE self_mod = NULL;
    char dir[MAX_PATH] = {0};

    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)a650_load_sibling_dll, &self_mod) && self_mod) {
        DWORD len = GetModuleFileNameA(self_mod, dir, (DWORD)sizeof(dir));
        if (len > 0 && len < sizeof(dir)) {
            char *slash = strrchr(dir, '\\');
            if (slash) {
                char full[MAX_PATH];
                *(slash + 1) = '\0';
                if (snprintf(full, sizeof(full), "%s%s", dir, dll_name) < (int)sizeof(full)) {
                    HMODULE m = LoadLibraryExA(full, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
                    if (m)
                        return m;
                }
            }
        }
    }
    HMODULE m = LoadLibraryExA(dll_name, NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!m)
        m = LoadLibraryA(dll_name);
    return m;
}

static BOOL CALLBACK a650_init_vk_icd_once(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once; (void)param; (void)ctx;

#if defined(_M_IX86) || defined(__i386__)
    const char *icd_name = "vulkan_freedreno_x86.dll";
    HMODULE mod = a650_load_sibling_dll(icd_name);
#elif defined(_M_AMD64) || defined(__x86_64__)
    const char *icd_name = "vulkan_freedreno_x64.dll";
    HMODULE mod = a650_load_sibling_dll(icd_name);
    if (!mod) {
        icd_name = "vulkan_freedreno.dll";
        mod = a650_load_sibling_dll(icd_name);
    }
#else
    const char *icd_name = "vulkan_freedreno.dll";
    HMODULE mod = a650_load_sibling_dll(icd_name);
#endif
    if (!mod) {
        A650_ERR("a650_vk_bootstrap: failed to load %s (err=%lu)", icd_name, (unsigned long)GetLastError());
        return TRUE;
    }

    PFN_vkGetInstanceProcAddr gipa =
        (PFN_vkGetInstanceProcAddr)(void *)GetProcAddress(mod, "vk_icdGetInstanceProcAddr");
    if (!gipa) {
        A650_ERR("a650_vk_bootstrap: %s missing vk_icdGetInstanceProcAddr", icd_name);
        FreeLibrary(mod);
        return TRUE;
    }

    /* Pin Turnip ICD for process lifetime (Linux RTLD_NODELETE equivalent):
     * unloading Mesa mid-process tears down util_queue/TLS/winpthreads state and
     * crashes in ntdll!LdrUnloadDll when probe D3D11 devices close. */
    HMODULE pinned = NULL;
    (void)GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                             GET_MODULE_HANDLE_EX_FLAG_PIN,
                             (LPCSTR)gipa, &pinned);
    g_vk_icd_mod = mod;
    g_vk_icd_gipa = gipa;
    return TRUE;
}

PFN_vkGetInstanceProcAddr a650_vk_get_shim_gipa(void) {
    a650_ensure_shader_cache_env();
    InitOnceExecuteOnce(&g_vk_icd_once, a650_init_vk_icd_once, NULL, NULL);
    return g_vk_icd_gipa ? a650_vk_GetInstanceProcAddr : NULL;
}
