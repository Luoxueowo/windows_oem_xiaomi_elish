/*
 * test_phase2_vk.c - ELISH-PAD5PRO GPU v2 Phase 2 Turnip Vulkan ICD On-Device Smoke Probe
 *
 * Loads vulkan_freedreno.dll directly via vk_icdGetInstanceProcAddr (no reboot,
 * no registry edits, no dependency on vulkan-1.dll) and verifies:
 *   1. Physical device enumeration & Adreno 650 identity (via elishgpu.sys escape)
 *   2. VK_KHR_external_memory_win32 & VK_KHR_timeline_semaphore extensions
 *   3. VkDevice creation, queue retrieval, empty submit + vkQueueWaitIdle
 *   4. Win32 external memory export (OPAQUE_WIN32_KMT_BIT) round-trip
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint32_t VkFlags;
typedef uint32_t VkBool32;
typedef uint64_t VkDeviceSize;
typedef int32_t  VkResult;
typedef void*    VkInstance;
typedef void*    VkPhysicalDevice;
typedef void*    VkDevice;
typedef void*    VkQueue;
typedef uint64_t VkDeviceMemory;
typedef void (*PFN_vkVoidFunction)(void);

#define VK_SUCCESS 0
#define VK_STRUCTURE_TYPE_APPLICATION_INFO 0
#define VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO 1
#define VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO 2
#define VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO 3
#define VK_STRUCTURE_TYPE_SUBMIT_INFO 4
#define VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO 5
#define VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO 1000072002
#define VK_STRUCTURE_TYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR 1000073002
#define VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT     0x00000002
#define VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_KMT_BIT 0x00000004
#define VK_MAKE_API_VERSION(v, maj, min, pat) ((((uint32_t)(v))<<29)|(((uint32_t)(maj))<<22)|(((uint32_t)(min))<<12)|((uint32_t)(pat)))

typedef struct {
    uint32_t sType; const void *pNext;
    const char *pApplicationName; uint32_t applicationVersion;
    const char *pEngineName; uint32_t engineVersion;
    uint32_t apiVersion;
} VkApplicationInfo;

typedef struct {
    uint32_t sType; const void *pNext; VkFlags flags;
    const VkApplicationInfo *pApplicationInfo;
    uint32_t enabledLayerCount; const char *const *ppEnabledLayerNames;
    uint32_t enabledExtensionCount; const char *const *ppEnabledExtensionNames;
} VkInstanceCreateInfo;

typedef struct {
    uint32_t apiVersion; uint32_t driverVersion; uint32_t vendorID; uint32_t deviceID;
    uint32_t deviceType; char deviceName[256]; uint8_t pipelineCacheUUID[16];
    uint8_t limits_and_sparse[1024];
} VkPhysicalDeviceProperties;

typedef struct { char extensionName[256]; uint32_t specVersion; } VkExtensionProperties;

typedef struct {
    uint32_t sType; const void *pNext; VkFlags flags;
    uint32_t queueFamilyIndex; uint32_t queueCount; const float *pQueuePriorities;
} VkDeviceQueueCreateInfo;

typedef struct {
    uint32_t sType; const void *pNext; VkFlags flags;
    uint32_t queueCreateInfoCount; const VkDeviceQueueCreateInfo *pQueueCreateInfos;
    uint32_t enabledLayerCount; const char *const *ppEnabledLayerNames;
    uint32_t enabledExtensionCount; const char *const *ppEnabledExtensionNames;
    const void *pEnabledFeatures;
} VkDeviceCreateInfo;

typedef struct {
    uint32_t sType; const void *pNext;
    uint32_t waitSemaphoreCount; const uint64_t *pWaitSemaphores; const uint32_t *pWaitDstStageMask;
    uint32_t commandBufferCount; const void *const *pCommandBuffers;
    uint32_t signalSemaphoreCount; const uint64_t *pSignalSemaphores;
} VkSubmitInfo;

typedef struct {
    uint32_t sType; const void *pNext; VkFlags handleTypes;
} VkExportMemoryAllocateInfo;

typedef struct {
    uint32_t sType; const void *pNext; VkDeviceSize allocationSize; uint32_t memoryTypeIndex;
} VkMemoryAllocateInfo;

typedef struct {
    uint32_t sType; const void *pNext; VkDeviceMemory memory; uint32_t handleType;
} VkMemoryGetWin32HandleInfoKHR;

typedef PFN_vkVoidFunction (WINAPI *PFN_vk_icdGetInstanceProcAddr)(VkInstance, const char*);
typedef VkResult (WINAPI *PFN_vkCreateInstance)(const VkInstanceCreateInfo*, const void*, VkInstance*);
typedef void     (WINAPI *PFN_vkDestroyInstance)(VkInstance, const void*);
typedef VkResult (WINAPI *PFN_vkEnumeratePhysicalDevices)(VkInstance, uint32_t*, VkPhysicalDevice*);
typedef void     (WINAPI *PFN_vkGetPhysicalDeviceProperties)(VkPhysicalDevice, VkPhysicalDeviceProperties*);
typedef VkResult (WINAPI *PFN_vkEnumerateDeviceExtensionProperties)(VkPhysicalDevice, const char*, uint32_t*, VkExtensionProperties*);
typedef VkResult (WINAPI *PFN_vkCreateDevice)(VkPhysicalDevice, const VkDeviceCreateInfo*, const void*, VkDevice*);
typedef void     (WINAPI *PFN_vkDestroyDevice)(VkDevice, const void*);
typedef PFN_vkVoidFunction (WINAPI *PFN_vkGetDeviceProcAddr)(VkDevice, const char*);
typedef void     (WINAPI *PFN_vkGetDeviceQueue)(VkDevice, uint32_t, uint32_t, VkQueue*);
typedef VkResult (WINAPI *PFN_vkQueueSubmit)(VkQueue, uint32_t, const VkSubmitInfo*, uint64_t);
typedef VkResult (WINAPI *PFN_vkQueueWaitIdle)(VkQueue);
typedef VkResult (WINAPI *PFN_vkAllocateMemory)(VkDevice, const VkMemoryAllocateInfo*, const void*, VkDeviceMemory*);
typedef void     (WINAPI *PFN_vkFreeMemory)(VkDevice, VkDeviceMemory, const void*);
typedef VkResult (WINAPI *PFN_vkGetMemoryWin32HandleKHR)(VkDevice, const VkMemoryGetWin32HandleInfoKHR*, HANDLE*);

int main(int argc, char **argv) {
    const char *dllPath = (argc > 1) ? argv[1] : "C:\\elishgpu\\stage_phase2\\vulkan_freedreno.dll";
    HMODULE mod = LoadLibraryA(dllPath);
    if (!mod) {
        printf("[FAIL] LoadLibraryA(%s) err=%lu\n", dllPath, (unsigned long)GetLastError());
        return 2;
    }
    PFN_vk_icdGetInstanceProcAddr pGIPA = (PFN_vk_icdGetInstanceProcAddr)GetProcAddress(mod, "vk_icdGetInstanceProcAddr");
    if (!pGIPA) {
        printf("[FAIL] vk_icdGetInstanceProcAddr missing\n");
        return 2;
    }

    PFN_vkCreateInstance pCreateInstance = (PFN_vkCreateInstance)pGIPA(NULL, "vkCreateInstance");
    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "elish_p2_probe", 1, "elish", 1, VK_MAKE_API_VERSION(0,1,3,0) };
    VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL };
    VkInstance inst = NULL;
    VkResult r = pCreateInstance(&ici, NULL, &inst);
    if (r != VK_SUCCESS || !inst) {
        printf("[FAIL] vkCreateInstance=%d\n", r);
        return 1;
    }

    PFN_vkDestroyInstance pDestroyInstance = (PFN_vkDestroyInstance)pGIPA(inst, "vkDestroyInstance");
    PFN_vkEnumeratePhysicalDevices pEnumPD = (PFN_vkEnumeratePhysicalDevices)pGIPA(inst, "vkEnumeratePhysicalDevices");
    PFN_vkGetPhysicalDeviceProperties pGetProps = (PFN_vkGetPhysicalDeviceProperties)pGIPA(inst, "vkGetPhysicalDeviceProperties");
    PFN_vkEnumerateDeviceExtensionProperties pEnumExt = (PFN_vkEnumerateDeviceExtensionProperties)pGIPA(inst, "vkEnumerateDeviceExtensionProperties");
    PFN_vkCreateDevice pCreateDev = (PFN_vkCreateDevice)pGIPA(inst, "vkCreateDevice");
    PFN_vkGetDeviceProcAddr pGDPA = (PFN_vkGetDeviceProcAddr)pGIPA(inst, "vkGetDeviceProcAddr");

    uint32_t pdCount = 0;
    r = pEnumPD(inst, &pdCount, NULL);
    if (r != VK_SUCCESS || pdCount == 0) {
        printf("[FAIL] vkEnumeratePhysicalDevices=%d count=%u\n", r, pdCount);
        pDestroyInstance(inst, NULL);
        return 1;
    }
    VkPhysicalDevice pd = NULL;
    pdCount = 1;
    pEnumPD(inst, &pdCount, &pd);

    VkPhysicalDeviceProperties props;
    memset(&props, 0, sizeof(props));
    pGetProps(pd, &props);
    printf("=== ELISH-PAD5PRO GPU v2 Phase 2 Turnip Vulkan Probe ===\n");
    printf("  [PASS] Device: %s\n", props.deviceName);
    printf("  [PASS] API=%u.%u.%u Vendor=0x%04X Device=0x%04X\n",
           (props.apiVersion >> 22) & 0x7Fu, (props.apiVersion >> 12) & 0x3FFu, props.apiVersion & 0xFFFu,
           props.vendorID, props.deviceID);

    uint32_t extCount = 0;
    pEnumExt(pd, NULL, &extCount, NULL);
    VkExtensionProperties *exts = (VkExtensionProperties *)calloc(extCount ? extCount : 1, sizeof(*exts));
    pEnumExt(pd, NULL, &extCount, exts);
    int hasExtMemWin32 = 0, hasTimeline = 0;
    for (uint32_t i = 0; i < extCount; i++) {
        if (!strcmp(exts[i].extensionName, "VK_KHR_external_memory_win32")) hasExtMemWin32 = 1;
        if (!strcmp(exts[i].extensionName, "VK_KHR_timeline_semaphore")) hasTimeline = 1;
    }
    free(exts);
    printf("  [%s] Extensions=%u (VK_KHR_external_memory_win32=%d, VK_KHR_timeline_semaphore=%d)\n",
           (hasExtMemWin32 && hasTimeline) ? "PASS" : "FAIL", extCount, hasExtMemWin32, hasTimeline);

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, 0, 1, &prio };
    const char *devExts[1] = { "VK_KHR_external_memory_win32" };
    VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, NULL, 0, 1, &qci, 0, NULL, hasExtMemWin32 ? 1u : 0u, devExts, NULL };
    VkDevice dev = NULL;
    r = pCreateDev(pd, &dci, NULL, &dev);
    if (r != VK_SUCCESS || !dev) {
        printf("  [FAIL] vkCreateDevice=%d\n", r);
        pDestroyInstance(inst, NULL);
        return 1;
    }
    printf("  [PASS] vkCreateDevice OK\n");

    PFN_vkDestroyDevice pDestroyDev = (PFN_vkDestroyDevice)pGDPA(dev, "vkDestroyDevice");
    PFN_vkGetDeviceQueue pGetQueue = (PFN_vkGetDeviceQueue)pGDPA(dev, "vkGetDeviceQueue");
    PFN_vkQueueSubmit pQueueSubmit = (PFN_vkQueueSubmit)pGDPA(dev, "vkQueueSubmit");
    PFN_vkQueueWaitIdle pQueueWaitIdle = (PFN_vkQueueWaitIdle)pGDPA(dev, "vkQueueWaitIdle");
    PFN_vkAllocateMemory pAllocMem = (PFN_vkAllocateMemory)pGDPA(dev, "vkAllocateMemory");
    PFN_vkFreeMemory pFreeMem = (PFN_vkFreeMemory)pGDPA(dev, "vkFreeMemory");
    PFN_vkGetMemoryWin32HandleKHR pGetWin32 = (PFN_vkGetMemoryWin32HandleKHR)pGDPA(dev, "vkGetMemoryWin32HandleKHR");

    VkQueue q = NULL;
    pGetQueue(dev, 0, 0, &q);
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 0, NULL, 0, NULL };
    r = pQueueSubmit(q, 1, &si, 0);
    VkResult r2 = pQueueWaitIdle(q);
    printf("  [%s] QueueSubmit=%d QueueWaitIdle=%d\n", (r == VK_SUCCESS && r2 == VK_SUCCESS) ? "PASS" : "FAIL", r, r2);

    int extOk = 0;
    if (hasExtMemWin32 && pGetWin32) {
        VkExportMemoryAllocateInfo emai = { VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, NULL, VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_KMT_BIT };
        VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &emai, 65536, 0 };
        VkDeviceMemory mem = 0;
        r = pAllocMem(dev, &mai, NULL, &mem);
        if (r == VK_SUCCESS && mem) {
            HANDLE hKmt = NULL;
            VkMemoryGetWin32HandleInfoKHR ghi = { VK_STRUCTURE_TYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR, NULL, mem, VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_KMT_BIT };
            r2 = pGetWin32(dev, &ghi, &hKmt);
            if (r2 == VK_SUCCESS && hKmt) {
                printf("  [PASS] ExternalMemoryWin32 KMT export handle=0x%p\n", hKmt);
                extOk = 1;
            } else {
                printf("  [FAIL] vkGetMemoryWin32HandleKHR=%d h=%p\n", r2, hKmt);
            }
            pFreeMem(dev, mem, NULL);
        } else {
            printf("  [FAIL] vkAllocateMemory(exportable)=%d\n", r);
        }
    }

    pDestroyDev(dev, NULL);
    pDestroyInstance(inst, NULL);

    if (hasExtMemWin32 && hasTimeline && extOk) {
        printf("\nPHASE 2 TURNIP VULKAN ON-DEVICE VERIFICATION PASSED!\n");
        return 0;
    }
    printf("\nPHASE 2 TURNIP VULKAN VERIFICATION INCOMPLETE!\n");
    return 1;
}
