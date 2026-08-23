/*
 * Copyright (c) 2026 Aurora Silicon
 * icdprobe -- minimal headless Vulkan ICD-entry-point probe.
 *
 * Purpose: on this specific SSH-reachable Windows box, the account's SSH
 * session token carries Mandatory Label\High Mandatory Level (confirmed via
 * `whoami /groups`, membership in BUILTIN\Administrators) even though no
 * interactive elevation prompt is ever shown. The Vulkan loader's
 * `is_high_integrity()` check (loader/loader_environment.c) treats that as
 * "elevated" and silences VK_DRIVER_FILES/VK_ICD_FILENAMES/VK_ADD_DRIVER_FILES
 * outright (observed: "Loader is running with elevated permissions.
 * Environment variable VK_DRIVER_FILES will be ignored" in VK_LOADER_DEBUG=all
 * output) -- so the loader-mediated path (vkprobe.c against vulkan-1.dll) can
 * never reach a driver registered only via VK_DRIVER_FILES on this host,
 * regardless of manifest/DLL correctness. Registering the driver instead
 * requires a HKEY_LOCAL_MACHINE registry write (loader_windows.c: driver
 * manifests never consult HKEY_CURRENT_USER, elevated or not) -- explicitly
 * out of scope for this task.
 *
 * icdprobe sidesteps the loader entirely and talks to the ICD's own exported
 * entry points directly -- vk_icdNegotiateLoaderICDInterfaceVersion and
 * vk_icdGetInstanceProcAddr -- exactly as the Vulkan loader itself would,
 * bypassing only the loader's driver-selection/env-var-filtering logic, not
 * the ICD, not Vulkan semantics, and not any privilege boundary (calling a
 * DLL's own exports needs no elevation). This is how a loader talks to any
 * ICD; it is not a way of forging device enumeration.
 *
 * Usage: icdprobe.exe <path-to-icd.dll> [--create-device]
 *
 * Same style as vkprobe.c: pure C99, no Vulkan SDK header dependency, links
 * only kernel32. Exit codes: 0 ok, 2 no LoadLibrary, 3 missing entry point,
 * 4 negotiate failed, 5 vkCreateInstance failed, 6 enumerate failed,
 * 7 zero physical devices.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <string.h>

typedef void *VkInstance_T;      typedef VkInstance_T *VkInstance;
typedef void *VkPhysicalDevice_T; typedef VkPhysicalDevice_T *VkPhysicalDevice;
typedef void *VkDevice_T; typedef VkDevice_T *VkDevice;
typedef int VkResult;
typedef unsigned VkBool32;
#define VK_SUCCESS 0
#define VK_STRUCTURE_TYPE_APPLICATION_INFO 0
#define VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO 1
#define VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO 2
#define VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO 3
#define VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT 1000128004
#define VK_DEBUG_UTILS_MESSAGE_SEVERITY_VERBOSE_BIT_EXT 0x00000001
#define VK_DEBUG_UTILS_MESSAGE_SEVERITY_INFO_BIT_EXT 0x00000010
#define VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT 0x00000100
#define VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT 0x00001000
#define VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT 0x00000001
#define VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT 0x00000002
#define VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT 0x00000004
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

typedef struct {
    unsigned sType;
    const void *pNext;
    unsigned flags;
    const char *pMessageIdName;
    int messageIdNumber;
    const char *pMessage;
} VkDebugUtilsMessengerCallbackDataEXT_local;

typedef VkBool32 (__stdcall *PFN_vkDebugUtilsMessengerCallbackEXT_local)(
    unsigned messageSeverity, unsigned messageTypes,
    const VkDebugUtilsMessengerCallbackDataEXT_local *pCallbackData,
    void *pUserData);

typedef struct {
    unsigned sType;
    const void *pNext;
    unsigned flags;
    unsigned messageSeverity;
    unsigned messageType;
    PFN_vkDebugUtilsMessengerCallbackEXT_local pfnUserCallback;
    void *pUserData;
} VkDebugUtilsMessengerCreateInfoEXT_local;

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
typedef struct { unsigned sType; const void *pNext; unsigned flags;
    unsigned queueFamilyIndex; unsigned queueCount;
    const float *pQueuePriorities; } VkDeviceQueueCreateInfo_local;
typedef struct { unsigned sType; const void *pNext; unsigned flags;
    unsigned queueCreateInfoCount;
    const VkDeviceQueueCreateInfo_local *pQueueCreateInfos;
    unsigned enabledLayerCount; const char *const *ppEnabledLayerNames;
    unsigned enabledExtensionCount; const char *const *ppEnabledExtensionNames;
    const void *pEnabledFeatures; } VkDeviceCreateInfo_local;

typedef void (*PFN_vkVoidFunction)(void);
typedef PFN_vkVoidFunction (__stdcall *PFN_vk_icdGetInstanceProcAddr)(VkInstance, const char *);
typedef VkResult (__stdcall *PFN_vk_icdNegotiateLoaderICDInterfaceVersion)(unsigned *);
typedef VkResult (__stdcall *PFN_vkCreateInstance)(const VkInstanceCreateInfo *, const void *, VkInstance *);
typedef void (__stdcall *PFN_vkDestroyInstance)(VkInstance, const void *);
typedef VkResult (__stdcall *PFN_vkEnumeratePhysicalDevices)(VkInstance, unsigned *, VkPhysicalDevice *);
typedef void (__stdcall *PFN_vkGetPhysicalDeviceProperties)(VkPhysicalDevice, VkPhysicalDeviceProperties_local *);
typedef void (__stdcall *PFN_vkGetPhysicalDeviceMemoryProperties)(VkPhysicalDevice, VkPhysicalDeviceMemoryProperties_local *);
typedef void (__stdcall *PFN_vkGetPhysicalDeviceQueueFamilyProperties)(VkPhysicalDevice, unsigned *, VkQueueFamilyProperties_local *);
typedef VkResult (__stdcall *PFN_vkCreateDevice)(VkPhysicalDevice,
    const VkDeviceCreateInfo_local *, const void *, VkDevice *);
typedef void (__stdcall *PFN_vkDestroyDevice)(VkDevice, const void *);
typedef PFN_vkVoidFunction (__stdcall *PFN_vkGetDeviceProcAddr)(VkDevice,
    const char *);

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

static VkBool32 __stdcall debug_message(
    unsigned severity, unsigned types,
    const VkDebugUtilsMessengerCallbackDataEXT_local *data, void *user)
{
    (void)user;
    printf("ICD[%s%s%s][severity=0x%x]: %s\n",
           (types & VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT) ? "general" : "",
           (types & VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT) ? " validation" : "",
           (types & VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT) ? " performance" : "",
           severity,
           (data && data->pMessage) ? data->pMessage : "(no message)");
    fflush(stdout);
    return 0;
}

int main(int argc, char **argv)
{
    /* Keep every stage visible when the probe is driven over SSH or redirected
     * into a watchdog log.  Fully-buffered stdout otherwise hides the exact
     * call that wedged until process exit, which is precisely the evidence
     * this diagnostic exists to preserve. */
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);

    const char *dllpath = (argc > 1) ? argv[1] : "vulkan_asahi_shim.dll";
    const int create_device = argc > 2 && strcmp(argv[2], "--create-device") == 0;
    if (argc > 3 || (argc > 2 && !create_device)) {
        printf("usage: icdprobe.exe <path-to-icd.dll> [--create-device]\n");
        return 2;
    }

    HMODULE icd = LoadLibraryA(dllpath);
    if (!icd) {
        printf("FAIL: LoadLibraryA(%s) err=%lu\n", dllpath, GetLastError());
        return 2;
    }
    char path[MAX_PATH] = {0};
    GetModuleFileNameA(icd, path, MAX_PATH);
    printf("icd: %s\n", path);

    PFN_vk_icdNegotiateLoaderICDInterfaceVersion negotiate =
        (PFN_vk_icdNegotiateLoaderICDInterfaceVersion)(void *)GetProcAddress(icd, "vk_icdNegotiateLoaderICDInterfaceVersion");
    if (!negotiate) { printf("FAIL: no vk_icdNegotiateLoaderICDInterfaceVersion\n"); return 3; }

    unsigned supported = 5; /* current loader/ICD interface version as of this Vulkan-Loader */
    VkResult r = negotiate(&supported);
    if (r != VK_SUCCESS) { printf("FAIL: vk_icdNegotiateLoaderICDInterfaceVersion -> %d\n", r); return 4; }
    printf("negotiate: VK_SUCCESS, icd interface version=%u\n", supported);

    PFN_vk_icdGetInstanceProcAddr gipa =
        (PFN_vk_icdGetInstanceProcAddr)(void *)GetProcAddress(icd, "vk_icdGetInstanceProcAddr");
    if (!gipa) { printf("FAIL: no vk_icdGetInstanceProcAddr\n"); return 3; }

    PFN_vkCreateInstance createInstance =
        (PFN_vkCreateInstance)(void *)gipa(NULL, "vkCreateInstance");
    if (!createInstance) { printf("FAIL: no vkCreateInstance\n"); return 3; }

    VkApplicationInfo app = {0};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "icdprobe";
    app.apiVersion = (1u << 22); /* VK_API_VERSION_1_0 */

    VkInstanceCreateInfo ici = {0};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &app;

    VkDebugUtilsMessengerCreateInfoEXT_local debug = {0};
    debug.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
    debug.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_VERBOSE_BIT_EXT |
                            VK_DEBUG_UTILS_MESSAGE_SEVERITY_INFO_BIT_EXT |
                            VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
                            VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
    debug.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                        VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                        VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
    debug.pfnUserCallback = debug_message;
    const char *extensions[] = { "VK_EXT_debug_utils" };
    ici.pNext = &debug;
    ici.enabledExtensionCount = 1;
    ici.ppEnabledExtensionNames = extensions;

    VkInstance inst = NULL;
    r = createInstance(&ici, NULL, &inst);
    if (r != VK_SUCCESS) { printf("FAIL: vkCreateInstance -> %d\n", r); return 5; }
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
    if (r != VK_SUCCESS) { printf("FAIL: vkEnumeratePhysicalDevices -> %d\n", r); return 6; }
    printf("physical devices: %u\n", n);
    if (n == 0) { printf("FAIL: zero physical devices\n"); return 7; }
    if (n > 16) n = 16;

    VkPhysicalDevice devs[16];
    r = enumDevs(inst, &n, devs);
    if (r != VK_SUCCESS) { printf("FAIL: vkEnumeratePhysicalDevices(fill) -> %d\n", r); return 6; }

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

    if (create_device) {
        PFN_vkCreateDevice createDevice =
            (PFN_vkCreateDevice)(void *)gipa(inst, "vkCreateDevice");
        PFN_vkGetDeviceProcAddr gdpa =
            (PFN_vkGetDeviceProcAddr)(void *)gipa(inst, "vkGetDeviceProcAddr");
        VkQueueFamilyProperties_local qf[8];
        unsigned q = 8;
        unsigned family = ~0u;
        float priority = 1.0f;
        VkDeviceQueueCreateInfo_local qci = {0};
        VkDeviceCreateInfo_local dci = {0};
        VkDevice device = NULL;

        if (!createDevice || !gdpa || !getQF) {
            printf("FAIL: missing logical-device entry points\n");
            return 8;
        }
        memset(qf, 0, sizeof qf);
        getQF(devs[0], &q, qf);
        for (unsigned i = 0; i < q; ++i) {
            if (qf[i].queueCount != 0) {
                family = i;
                break;
            }
        }
        if (family == ~0u) {
            printf("FAIL: no usable queue family\n");
            return 8;
        }

        qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        qci.queueFamilyIndex = family;
        qci.queueCount = 1;
        qci.pQueuePriorities = &priority;
        dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
        dci.queueCreateInfoCount = 1;
        dci.pQueueCreateInfos = &qci;
        r = createDevice(devs[0], &dci, NULL, &device);
        if (r != VK_SUCCESS) {
            printf("FAIL: vkCreateDevice -> %d\n", r);
            return 8;
        }
        printf("logical device: created\n");

        PFN_vkDestroyDevice destroyDevice =
            (PFN_vkDestroyDevice)(void *)gdpa(device, "vkDestroyDevice");
        if (!destroyDevice) {
            printf("FAIL: no vkDestroyDevice\n");
            return 8;
        }
        destroyDevice(device, NULL);
        printf("logical device: destroyed\n");
    }

    PFN_vkDestroyInstance destroyInstance =
        (PFN_vkDestroyInstance)(void *)gipa(inst, "vkDestroyInstance");
    if (destroyInstance) destroyInstance(inst, NULL);
    printf("\nOK\n");
    return 0;
}
