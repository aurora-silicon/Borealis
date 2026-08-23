/*
 * Copyright (c) 2026 Aurora Silicon
 * vkprobe -- minimal headless Vulkan enumeration probe.
 *
 * Purpose: bringup diagnostic for Windows-on-Apple-Silicon. `vulkaninfo` is a
 * large C++ program; when it fails we cannot tell whether the fault is in the
 * Vulkan stack or in vulkaninfo itself (observed on windows-build-host: `--help` prints
 * fine but `--summary` dies with 0xC0000005 against BOTH our cross-built
 * loader and the official System32 loader 1.4.309 -- i.e. a vulkaninfo bug).
 *
 * This probe is pure C99, creates NO window and NO surface, links only against
 * kernel32, and resolves every Vulkan entry point dynamically from
 * vulkan-1.dll. It therefore exercises exactly the path that matters for
 * bringup -- loader init, ICD discovery, instance creation, physical-device
 * enumeration, queue-family and memory-heap reporting -- and nothing else.
 *
 * Exit codes are distinct so a caller can tell failures apart:
 *   0 ok, 2 no vulkan-1.dll, 3 no vkGetInstanceProcAddr, 4 vkCreateInstance
 *   failed, 5 enumerate failed, 6 zero physical devices.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <string.h>

/* Vulkan handles/enums we need, declared locally so this file has no
 * dependency on the Vulkan SDK headers being installed. Values are from
 * vulkan_core.h and are ABI-stable by definition (they are baked into every
 * shipped ICD). */
typedef void *VkInstance_T;      typedef VkInstance_T *VkInstance;
typedef void *VkPhysicalDevice_T; typedef VkPhysicalDevice_T *VkPhysicalDevice;
typedef int VkResult;
#define VK_SUCCESS 0
#define VK_STRUCTURE_TYPE_APPLICATION_INFO 0
#define VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO 1
#define VK_MAX_PHYSICAL_DEVICE_NAME_SIZE 256
#define VK_UUID_SIZE 16
#define VK_MAX_MEMORY_TYPES 32
#define VK_MAX_MEMORY_HEAPS 16

typedef struct { unsigned sType; const void *pNext; const char *pApplicationName;
    unsigned applicationVersion; const char *pEngineName; unsigned engineVersion;
    unsigned apiVersion; } VkApplicationInfo;
typedef struct { unsigned sType; const void *pNext; unsigned flags;
    const VkApplicationInfo *pApplicationInfo; unsigned enabledLayerCount;
    const char *const *ppEnabledLayerNames; unsigned enabledExtensionCount;
    const char *const *ppEnabledExtensionNames; } VkInstanceCreateInfo;

typedef struct { unsigned maxImageDimension1D, maxImageDimension2D, maxImageDimension3D,
    maxImageDimensionCube, maxImageArrayLayers; unsigned char _rest[1024]; } VkPhysicalDeviceLimits_pad;
typedef struct { unsigned char _pad[256]; } VkPhysicalDeviceSparseProperties_pad;

/* VkPhysicalDeviceProperties: only the leading fields are read, but the struct
 * must be large enough for the driver to fill safely -- limits/sparse are
 * padded generously rather than transcribed, since we never read them. */
typedef struct {
    unsigned apiVersion, driverVersion, vendorID, deviceID, deviceType;
    char deviceName[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE];
    unsigned char pipelineCacheUUID[VK_UUID_SIZE];
    unsigned char limits_and_sparse[4096];
} VkPhysicalDeviceProperties_local;

typedef struct { unsigned propertyFlags; unsigned heapIndex; } VkMemoryType_local;
typedef struct { unsigned long long size; unsigned flags; unsigned _pad; } VkMemoryHeap_local;
typedef struct {
    unsigned memoryTypeCount; VkMemoryType_local memoryTypes[VK_MAX_MEMORY_TYPES];
    unsigned memoryHeapCount; VkMemoryHeap_local memoryHeaps[VK_MAX_MEMORY_HEAPS];
} VkPhysicalDeviceMemoryProperties_local;

typedef struct { unsigned queueFlags, queueCount, timestampValidBits;
    unsigned w, h, d; } VkQueueFamilyProperties_local;

typedef void (*PFN_vkVoidFunction)(void);
typedef PFN_vkVoidFunction (__stdcall *PFN_vkGetInstanceProcAddr)(VkInstance, const char *);
typedef VkResult (__stdcall *PFN_vkCreateInstance)(const VkInstanceCreateInfo *, const void *, VkInstance *);
typedef void (__stdcall *PFN_vkDestroyInstance)(VkInstance, const void *);
typedef VkResult (__stdcall *PFN_vkEnumeratePhysicalDevices)(VkInstance, unsigned *, VkPhysicalDevice *);
typedef void (__stdcall *PFN_vkGetPhysicalDeviceProperties)(VkPhysicalDevice, VkPhysicalDeviceProperties_local *);
typedef void (__stdcall *PFN_vkGetPhysicalDeviceMemoryProperties)(VkPhysicalDevice, VkPhysicalDeviceMemoryProperties_local *);
typedef void (__stdcall *PFN_vkGetPhysicalDeviceQueueFamilyProperties)(VkPhysicalDevice, unsigned *, VkQueueFamilyProperties_local *);
typedef VkResult (__stdcall *PFN_vkEnumerateInstanceExtensionProperties)(const char *, unsigned *, void *);

static const char *devtype(unsigned t)
{
    switch (t) {
    case 0: return "Other";
    case 1: return "IntegratedGpu";
    case 2: return "DiscreteGpu";
    case 3: return "VirtualGpu";
    case 4: return "Cpu";
    default: return "Unknown";
    }
}

int main(void)
{
    HMODULE vk = LoadLibraryA("vulkan-1.dll");
    if (!vk) {
        printf("FAIL: LoadLibraryA(vulkan-1.dll) err=%lu\n", GetLastError());
        return 2;
    }
    char path[MAX_PATH] = {0};
    GetModuleFileNameA(vk, path, MAX_PATH);
    printf("loader: %s\n", path);

    PFN_vkGetInstanceProcAddr gipa =
        (PFN_vkGetInstanceProcAddr)(void *)GetProcAddress(vk, "vkGetInstanceProcAddr");
    if (!gipa) { printf("FAIL: no vkGetInstanceProcAddr\n"); return 3; }

    PFN_vkCreateInstance createInstance =
        (PFN_vkCreateInstance)(void *)gipa(NULL, "vkCreateInstance");
    if (!createInstance) { printf("FAIL: no vkCreateInstance\n"); return 3; }

    /* apiVersion 1.0 keeps this probe loadable against the oldest possible
     * ICD; a 1.1+ ICD reports its true version via properties.apiVersion. */
    VkApplicationInfo app = {0};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "vkprobe";
    app.apiVersion = (1u << 22); /* VK_API_VERSION_1_0 */

    VkInstanceCreateInfo ici = {0};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &app;

    VkInstance inst = NULL;
    VkResult r = createInstance(&ici, NULL, &inst);
    if (r != VK_SUCCESS) { printf("FAIL: vkCreateInstance -> %d\n", r); return 4; }
    printf("instance: created\n");

    PFN_vkEnumeratePhysicalDevices enumDevs =
        (PFN_vkEnumeratePhysicalDevices)(void *)gipa(inst, "vkEnumeratePhysicalDevices");
    PFN_vkGetPhysicalDeviceProperties getProps =
        (PFN_vkGetPhysicalDeviceProperties)(void *)gipa(inst, "vkGetPhysicalDeviceProperties");
    PFN_vkGetPhysicalDeviceMemoryProperties getMem =
        (PFN_vkGetPhysicalDeviceMemoryProperties)(void *)gipa(inst, "vkGetPhysicalDeviceMemoryProperties");
    PFN_vkGetPhysicalDeviceQueueFamilyProperties getQF =
        (PFN_vkGetPhysicalDeviceQueueFamilyProperties)(void *)gipa(inst, "vkGetPhysicalDeviceQueueFamilyProperties");
    if (!enumDevs || !getProps) { printf("FAIL: missing enumeration entry points\n"); return 3; }

    unsigned n = 0;
    r = enumDevs(inst, &n, NULL);
    if (r != VK_SUCCESS) { printf("FAIL: vkEnumeratePhysicalDevices -> %d\n", r); return 5; }
    printf("physical devices: %u\n", n);
    if (n == 0) { printf("FAIL: zero physical devices\n"); return 6; }
    if (n > 16) n = 16;

    VkPhysicalDevice devs[16];
    r = enumDevs(inst, &n, devs);
    if (r != VK_SUCCESS) { printf("FAIL: vkEnumeratePhysicalDevices(fill) -> %d\n", r); return 5; }

    for (unsigned i = 0; i < n; i++) {
        VkPhysicalDeviceProperties_local p;
        memset(&p, 0, sizeof p);
        getProps(devs[i], &p);
        printf("\ndevice %u: %s\n", i, p.deviceName);
        printf("  type       : %s\n", devtype(p.deviceType));
        printf("  apiVersion : %u.%u.%u\n", (p.apiVersion >> 22) & 0x7f,
               (p.apiVersion >> 12) & 0x3ff, p.apiVersion & 0xfff);
        printf("  driverVer  : 0x%08x\n", p.driverVersion);
        printf("  vendorID   : 0x%04x  deviceID: 0x%04x\n", p.vendorID, p.deviceID);

        if (getQF) {
            unsigned q = 0;
            getQF(devs[i], &q, NULL);
            if (q > 8) q = 8;
            VkQueueFamilyProperties_local qf[8];
            memset(qf, 0, sizeof qf);
            getQF(devs[i], &q, qf);
            printf("  queue families: %u\n", q);
            for (unsigned k = 0; k < q; k++)
                printf("    [%u] count=%u flags=0x%x%s%s%s\n", k, qf[k].queueCount,
                       qf[k].queueFlags,
                       (qf[k].queueFlags & 1) ? " GRAPHICS" : "",
                       (qf[k].queueFlags & 2) ? " COMPUTE" : "",
                       (qf[k].queueFlags & 4) ? " TRANSFER" : "");
        }
        if (getMem) {
            VkPhysicalDeviceMemoryProperties_local m;
            memset(&m, 0, sizeof m);
            getMem(devs[i], &m);
            printf("  memory heaps: %u\n", m.memoryHeapCount);
            for (unsigned k = 0; k < m.memoryHeapCount && k < VK_MAX_MEMORY_HEAPS; k++)
                printf("    [%u] %.2f MiB flags=0x%x%s\n", k,
                       (double)m.memoryHeaps[k].size / (1024.0 * 1024.0),
                       m.memoryHeaps[k].flags,
                       (m.memoryHeaps[k].flags & 1) ? " DEVICE_LOCAL" : "");
        }
    }

    PFN_vkDestroyInstance destroyInstance =
        (PFN_vkDestroyInstance)(void *)gipa(inst, "vkDestroyInstance");
    if (destroyInstance) destroyInstance(inst, NULL);
    printf("\nOK\n");
    return 0;
}
