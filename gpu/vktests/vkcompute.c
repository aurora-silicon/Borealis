/*
 * Copyright (c) 2026 Aurora Silicon
 * vkcompute -- run a real SPIR-V compute shader on the GPU, headlessly, and
 * verify the result numerically.
 *
 * vkprobe proves the Vulkan loader finds the ICD and can enumerate it. That is
 * a long way short of proving the GPU executes anything: enumeration is served
 * almost entirely from properties the driver already knows, and a driver whose
 * command submission is broken enumerates exactly as prettily as one that
 * works. This program closes that gap. It is the Vulkan counterpart of
 * gpu/vkprobe/d3dcompute.c.
 *
 * It creates no window and no surface, links only against kernel32 + the UCRT,
 * and resolves every Vulkan entry point via LoadLibraryA("vulkan-1.dll") +
 * vkGetInstanceProcAddr. The full path exercised is:
 *
 *   instance -> physical device -> logical device with a COMPUTE queue
 *   -> host-visible staging buffer, device-local storage buffers
 *   -> SPIR-V shader module -> descriptor set layout/pool/set
 *   -> pipeline layout with a push constant -> compute pipeline
 *   -> command buffer: copy(host->device), barrier, dispatch, barrier,
 *      copy(device->host), barrier
 *   -> vkQueueSubmit with a fence -> vkWaitForFences -> map and CHECK
 *
 * The check is exhaustive: every element of out[i] == in[i] * 2 + 1 is
 * compared, and the first mismatch is printed with index, expected and actual.
 *
 * Exit codes are distinct so a caller can tell failures apart:
 *    0 pass
 *    2 vulkan-1.dll would not load
 *    3 a required entry point was missing
 *    4 vkCreateInstance failed
 *    5 physical-device enumeration failed, or zero devices
 *    6 no compute-capable queue family
 *    7 vkCreateDevice failed
 *    8 buffer creation / memory allocation / no suitable memory type
 *    9 shader module, descriptor or pipeline creation failed
 *   10 command buffer recording or vkQueueSubmit failed
 *   11 the fence never signalled (GPU hang or lost submission)
 *   12 mapping the readback buffer failed
 *   13 THE COMPUTED VALUES WERE WRONG  <-- the interesting failure
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vkmini.h"
#include "vkfault.h"
#include "vkcompute_comp.h"   /* static const uint32_t vkcompute_spv[] */
#include "vkcompute_const_comp.h" /* vkcompute_const_spv[] -- --mode const */

#define NUM_ELEMS   4096u     /* 64 workgroups of 64 invocations */
#define LOCAL_SIZE  64u
#define FENCE_TIMEOUT_NS  10000000000ULL   /* 10 s */

/* ---- timing ------------------------------------------------------------ */
static LARGE_INTEGER g_freq;
static double now_ms(void)
{
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)g_freq.QuadPart;
}

/* ---- entry points ------------------------------------------------------ */
static PFN_vkGetInstanceProcAddr gipa;
static VkInstance g_inst;

#define GET(name) \
    pfn_##name = (PFN_##name)(void *)gipa(g_inst, #name); \
    if (!pfn_##name) { printf("FAIL: entry point missing: %s\n", #name); return 3; }

#define DECL(name) static PFN_##name pfn_##name
DECL(vkCreateInstance); DECL(vkDestroyInstance);
DECL(vkEnumeratePhysicalDevices); DECL(vkGetPhysicalDeviceProperties);
DECL(vkGetPhysicalDeviceMemoryProperties);
DECL(vkGetPhysicalDeviceQueueFamilyProperties);
DECL(vkCreateDevice); DECL(vkDestroyDevice); DECL(vkGetDeviceQueue);
DECL(vkCreateBuffer); DECL(vkDestroyBuffer); DECL(vkGetBufferMemoryRequirements);
DECL(vkAllocateMemory); DECL(vkFreeMemory); DECL(vkBindBufferMemory);
DECL(vkMapMemory); DECL(vkUnmapMemory);
DECL(vkCreateShaderModule); DECL(vkDestroyShaderModule);
DECL(vkCreateDescriptorSetLayout); DECL(vkCreatePipelineLayout);
DECL(vkCreateComputePipelines); DECL(vkDestroyPipeline);
DECL(vkCreateDescriptorPool); DECL(vkAllocateDescriptorSets);
DECL(vkUpdateDescriptorSets);
DECL(vkCreateCommandPool); DECL(vkAllocateCommandBuffers);
DECL(vkBeginCommandBuffer); DECL(vkEndCommandBuffer);
DECL(vkCmdBindPipeline); DECL(vkCmdBindDescriptorSets); DECL(vkCmdPushConstants);
DECL(vkCmdDispatch); DECL(vkCmdCopyBuffer); DECL(vkCmdPipelineBarrier);
DECL(vkCmdFillBuffer); DECL(vkInvalidateMappedMemoryRanges);
DECL(vkResetFences);
DECL(vkCreateFence); DECL(vkWaitForFences); DECL(vkQueueSubmit);
DECL(vkDeviceWaitIdle);
#undef DECL

/* ---- helpers ----------------------------------------------------------- */
static VkPhysicalDeviceMemoryProperties g_memprops;

/* Pick a memory type satisfying memoryTypeBits that has all of `want` set.
 * Returns UINT32_MAX when none exists. */
static uint32_t find_memtype(uint32_t bits, uint32_t want)
{
    for (uint32_t i = 0; i < g_memprops.memoryTypeCount; i++)
        if ((bits & (1u << i)) &&
            (g_memprops.memoryTypes[i].propertyFlags & want) == want)
            return i;
    return 0xFFFFFFFFu;
}

struct buf {
    VkBuffer buffer;
    VkDeviceMemory memory;
    uint32_t memtype;
    /* What vkMapMemory handed back, for the aliasing check. Only meaningful
     * when every buffer's mapping is live AT THE SAME TIME -- see the
     * simultaneous-mapping block in main(). */
    void *cpu_va;
    const char *name;
};

/* -1 = pick by properties (default). >=0 = force this memory type index, so
 * the same workload can be rerun on the uncached type: this device exposes
 * [0] 0xf DEVICE_LOCAL|HOST_VISIBLE|HOST_COHERENT|HOST_CACHED and
 * [1] 0x7 the same without HOST_CACHED. If poison survives on BOTH, memory
 * attributes are cleared and the problem is submission, not coherency. */
static long g_force_memtype = -1;

static int make_buffer(VkDevice dev, VkDeviceSize size, uint32_t usage,
                       uint32_t want_props, uint32_t fallback_props,
                       struct buf *out, const char *what)
{
    VkBufferCreateInfo bci;
    memset(&bci, 0, sizeof bci);
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = size;
    bci.usage = usage;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    VkResult r = pfn_vkCreateBuffer(dev, &bci, NULL, &out->buffer);
    if (r != VK_SUCCESS) {
        printf("FAIL: vkCreateBuffer(%s) -> %s\n", what, vkres(r));
        return 0;
    }

    VkMemoryRequirements mr;
    memset(&mr, 0, sizeof mr);
    pfn_vkGetBufferMemoryRequirements(dev, out->buffer, &mr);

    uint32_t idx;
    if (g_force_memtype >= 0) {
        idx = (uint32_t)g_force_memtype;
        if (!(mr.memoryTypeBits & (1u << idx))) {
            printf("FAIL: %s cannot use forced memtype %ld (bits=0x%08x)\n",
                   what, g_force_memtype, mr.memoryTypeBits);
            return 0;
        }
    } else {
    idx = find_memtype(mr.memoryTypeBits, want_props);
    if (idx == 0xFFFFFFFFu && fallback_props)
        idx = find_memtype(mr.memoryTypeBits, fallback_props);
    }
    if (idx == 0xFFFFFFFFu) {
        printf("FAIL: no memory type for %s (bits=0x%08x want=0x%x)\n",
               what, mr.memoryTypeBits, want_props);
        return 0;
    }
    out->memtype = idx;

    VkMemoryAllocateInfo mai;
    memset(&mai, 0, sizeof mai);
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = idx;
    r = pfn_vkAllocateMemory(dev, &mai, NULL, &out->memory);
    if (r != VK_SUCCESS) {
        printf("FAIL: vkAllocateMemory(%s, %llu B) -> %s\n", what,
               (unsigned long long)mr.size, vkres(r));
        return 0;
    }
    r = pfn_vkBindBufferMemory(dev, out->buffer, out->memory, 0);
    if (r != VK_SUCCESS) {
        printf("FAIL: vkBindBufferMemory(%s) -> %s\n", what, vkres(r));
        return 0;
    }
    /* Deliberately do NOT map here to sample a CPU address.
     *
     * A map/unmap pair per buffer, done one buffer at a time, cannot say
     * anything about aliasing: vkUnmapMemory reaches GEM_MUNMAP, which
     * releases the user VA, and the OS then hands the freed 64 KiB slot
     * straight back to the next mapping. Four buffers sampled that way
     * legitimately report ONE address, and reading that as "four buffers
     * share a page" is exactly the false positive that cost a debugging
     * round. cpu_va is sampled in main() with all four mappings live. */
    out->name = what;
    printf("  %-10s %6llu B  memtype %u (flags 0x%x)  align %llu\n", what,
           (unsigned long long)mr.size, idx,
           g_memprops.memoryTypes[idx].propertyFlags,
           (unsigned long long)mr.alignment);
    return 1;
}

static void barrier_buf(VkCommandBuffer cb, VkBuffer b,
                        uint32_t srcStage, uint32_t dstStage,
                        uint32_t srcAccess, uint32_t dstAccess)
{
    VkBufferMemoryBarrier bmb;
    memset(&bmb, 0, sizeof bmb);
    bmb.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    bmb.srcAccessMask = srcAccess;
    bmb.dstAccessMask = dstAccess;
    bmb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bmb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bmb.buffer = b;
    bmb.offset = 0;
    bmb.size = VK_WHOLE_SIZE;
    pfn_vkCmdPipelineBarrier(cb, srcStage, dstStage, 0, 0, NULL, 1, &bmb, 0, NULL);
}

/* Map a buffer's memory and report what is actually in it. Used on devIn and
 * devOut, which are only readable at all because this device exposes a single
 * host-visible memory type. */
static void dump_buffer_state(VkDevice dev, struct buf *b, const char *what,
                              VkDeviceSize bytes, int verbose)
{
    uint32_t *p = NULL;
    VkResult r = pfn_vkMapMemory(dev, b->memory, 0, VK_WHOLE_SIZE, 0, (void **)&p);
    if (r != VK_SUCCESS) {
        printf("  %-7s : NOT MAPPABLE (%s)\n", what, vkres(r));
        return;
    }

    VkMappedMemoryRange range;
    memset(&range, 0, sizeof range);
    range.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
    range.memory = b->memory;
    range.offset = 0;
    range.size = VK_WHOLE_SIZE;
    pfn_vkInvalidateMappedMemoryRanges(dev, 1, &range);

    const uint32_t n = (uint32_t)(bytes / sizeof(uint32_t));
    uint32_t poison = 0, zero = 0, other = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (p[i] == 0xDEADBEEFu) poison++;
        else if (p[i] == 0) zero++;
        else other++;
    }
    printf("  %-7s : [0]=0x%08x [1]=0x%08x [n-1]=0x%08x   poison=%u zero=%u other=%u\n",
           what, p[0], n > 1 ? p[1] : 0, p[n - 1], poison, zero, other);
    if (verbose) {
        printf("           first 8:");
        for (uint32_t i = 0; i < 8 && i < n; i++) printf(" 0x%08x", p[i]);
        printf("\n");
    }
    pfn_vkUnmapMemory(dev, b->memory);
}

/* ---- main -------------------------------------------------------------- */
int main(int argc, char **argv)
{
    int verbose = 0;
    /* Execution ladder. Each rung removes one thing from the previous one, so
     * the first rung that works names the layer that is broken.
     *   fill  : no shader at all -- vkCmdFillBuffer into devOut, then copy out.
     *           Proves whether the command stream executes and whether the
     *           transfer/copy path moves data.
     *   const : dispatch a shader that writes 0xC0FFEE00+i and never reads
     *           src. Proves whether the dispatch runs and whether stores land.
     *   full  : the real workload, out[i] = in[i]*2+1 (default). */
    enum { MODE_FULL, MODE_CONST, MODE_FILL, MODE_EMPTY } mode = MODE_FULL;
    unsigned repeat = 1, fills = 1;
    long force_memtype = -1;
    const char *mode_name = "full";
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-v") || !strcmp(argv[i], "--verbose")) verbose = 1;
        else if (!strcmp(argv[i], "--mode") && i + 1 < argc) {
            const char *m = argv[++i];
            if (!strcmp(m, "fill"))       { mode = MODE_FILL;  mode_name = "fill"; }
            else if (!strcmp(m, "const")) { mode = MODE_CONST; mode_name = "const"; }
            else if (!strcmp(m, "full"))  { mode = MODE_FULL;  mode_name = "full"; }
            else if (!strcmp(m, "empty")) { mode = MODE_EMPTY; mode_name = "empty"; }
            else { printf("unknown --mode %s (fill|const|full|empty)\n", m); return 2; }
        }
        else if (!strcmp(argv[i], "--repeat") && i + 1 < argc)
            repeat = (unsigned)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--fills") && i + 1 < argc)
            fills = (unsigned)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--memtype") && i + 1 < argc)
            force_memtype = strtol(argv[++i], NULL, 10);
    }
    if (repeat < 1) repeat = 1;
    if (fills < 1) fills = 1;

    g_force_memtype = force_memtype;

    QueryPerformanceFrequency(&g_freq);
    setvbuf(stdout, NULL, _IONBF, 0);
    /* Mesa logs to stderr; keep both unbuffered so a fault cannot eat the
     * last thing printed before it. */
    setvbuf(stderr, NULL, _IONBF, 0);
    vkfault_install();

    printf("vkcompute -- SPIR-V compute execution + numerical verification\n");
    printf("mode: %s -- %s\n", mode_name,
           mode == MODE_FILL  ? "FillBuffer(devOut,0xCAFEBABE) then copy; NO shader"
         : mode == MODE_CONST ? "dispatch writes 0xC0FFEE00+i, never reads src"
         : mode == MODE_EMPTY ? "EMPTY command buffer -- no commands at all"
                              : "out[i] = in[i] * 2 + 1");
    printf("workload: %u elements, local_size_x=%u\n\n", NUM_ELEMS, LOCAL_SIZE);

    double t0 = now_ms();

    HMODULE vk = LoadLibraryA("vulkan-1.dll");
    if (!vk) { printf("FAIL: LoadLibraryA(vulkan-1.dll) err=%lu\n", GetLastError()); return 2; }
    char path[MAX_PATH] = {0};
    GetModuleFileNameA(vk, path, MAX_PATH);
    printf("loader: %s\n", path);

    gipa = (PFN_vkGetInstanceProcAddr)(void *)GetProcAddress(vk, "vkGetInstanceProcAddr");
    if (!gipa) { printf("FAIL: no vkGetInstanceProcAddr\n"); return 3; }

    GET(vkCreateInstance);

    VkApplicationInfo app;
    memset(&app, 0, sizeof app);
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "vkcompute";
    app.apiVersion = VK_API_VERSION_1_0;

    VkInstanceCreateInfo ici;
    memset(&ici, 0, sizeof ici);
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &app;

    VkResult r = pfn_vkCreateInstance(&ici, NULL, &g_inst);
    if (r != VK_SUCCESS) { printf("FAIL: vkCreateInstance -> %s\n", vkres(r)); return 4; }
    double t_inst = now_ms();
    printf("instance: created (%.1f ms)\n", t_inst - t0);

    GET(vkDestroyInstance);
    GET(vkEnumeratePhysicalDevices);
    GET(vkGetPhysicalDeviceProperties);
    GET(vkGetPhysicalDeviceMemoryProperties);
    GET(vkGetPhysicalDeviceQueueFamilyProperties);
    GET(vkCreateDevice);

    uint32_t n = 0;
    r = pfn_vkEnumeratePhysicalDevices(g_inst, &n, NULL);
    if (r != VK_SUCCESS) { printf("FAIL: vkEnumeratePhysicalDevices -> %s\n", vkres(r)); return 5; }
    if (n == 0) { printf("FAIL: zero physical devices\n"); return 5; }
    if (n > 8) n = 8;
    VkPhysicalDevice pds[8];
    r = pfn_vkEnumeratePhysicalDevices(g_inst, &n, pds);
    if (r != VK_SUCCESS) { printf("FAIL: vkEnumeratePhysicalDevices(fill) -> %s\n", vkres(r)); return 5; }

    VkPhysicalDevice pd = pds[0];
    VkPhysicalDeviceProperties_local props;
    memset(&props, 0, sizeof props);
    pfn_vkGetPhysicalDeviceProperties(pd, &props);
    printf("device: %s (apiVersion %u.%u.%u, driverVer 0x%08x)\n", props.deviceName,
           (props.apiVersion >> 22) & 0x7f, (props.apiVersion >> 12) & 0x3ff,
           props.apiVersion & 0xfff, props.driverVersion);

    uint32_t qn = 0;
    pfn_vkGetPhysicalDeviceQueueFamilyProperties(pd, &qn, NULL);
    if (qn > 16) qn = 16;
    VkQueueFamilyProperties qf[16];
    memset(qf, 0, sizeof qf);
    pfn_vkGetPhysicalDeviceQueueFamilyProperties(pd, &qn, qf);

    uint32_t qfi = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < qn; i++)
        if (qf[i].queueFlags & VK_QUEUE_COMPUTE_BIT) { qfi = i; break; }
    if (qfi == 0xFFFFFFFFu) { printf("FAIL: no compute-capable queue family\n"); return 6; }
    printf("queue family: %u (flags 0x%x, count %u)\n", qfi, qf[qfi].queueFlags,
           qf[qfi].queueCount);

    memset(&g_memprops, 0, sizeof g_memprops);
    pfn_vkGetPhysicalDeviceMemoryProperties(pd, &g_memprops);
    if (verbose) {
        printf("memory types: %u\n", g_memprops.memoryTypeCount);
        for (uint32_t i = 0; i < g_memprops.memoryTypeCount; i++)
            printf("  [%u] heap %u flags 0x%x%s%s%s%s\n", i,
                   g_memprops.memoryTypes[i].heapIndex,
                   g_memprops.memoryTypes[i].propertyFlags,
                   (g_memprops.memoryTypes[i].propertyFlags & 1) ? " DEVICE_LOCAL" : "",
                   (g_memprops.memoryTypes[i].propertyFlags & 2) ? " HOST_VISIBLE" : "",
                   (g_memprops.memoryTypes[i].propertyFlags & 4) ? " HOST_COHERENT" : "",
                   (g_memprops.memoryTypes[i].propertyFlags & 8) ? " HOST_CACHED" : "");
    }

    /* --- logical device with one compute queue --- */
    float prio = 1.0f;
    VkDeviceQueueCreateInfo dqci;
    memset(&dqci, 0, sizeof dqci);
    dqci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    dqci.queueFamilyIndex = qfi;
    dqci.queueCount = 1;
    dqci.pQueuePriorities = &prio;

    VkDeviceCreateInfo dci;
    memset(&dci, 0, sizeof dci);
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &dqci;

    VkDevice dev = NULL;
    double t_a = now_ms();
    r = pfn_vkCreateDevice(pd, &dci, NULL, &dev);
    if (r != VK_SUCCESS) { printf("FAIL: vkCreateDevice -> %s\n", vkres(r)); return 7; }
    printf("logical device: created (%.1f ms)\n", now_ms() - t_a);

    GET(vkDestroyDevice); GET(vkGetDeviceQueue); GET(vkDeviceWaitIdle);
    GET(vkCreateBuffer); GET(vkDestroyBuffer); GET(vkGetBufferMemoryRequirements);
    GET(vkAllocateMemory); GET(vkFreeMemory); GET(vkBindBufferMemory);
    GET(vkMapMemory); GET(vkUnmapMemory);
    GET(vkCreateShaderModule); GET(vkDestroyShaderModule);
    GET(vkCreateDescriptorSetLayout); GET(vkCreatePipelineLayout);
    GET(vkCreateComputePipelines); GET(vkDestroyPipeline);
    GET(vkCreateDescriptorPool); GET(vkAllocateDescriptorSets);
    GET(vkUpdateDescriptorSets);
    GET(vkCreateCommandPool); GET(vkAllocateCommandBuffers);
    GET(vkBeginCommandBuffer); GET(vkEndCommandBuffer);
    GET(vkCmdBindPipeline); GET(vkCmdBindDescriptorSets); GET(vkCmdPushConstants);
    GET(vkCmdDispatch); GET(vkCmdCopyBuffer); GET(vkCmdPipelineBarrier);
    GET(vkCmdFillBuffer); GET(vkInvalidateMappedMemoryRanges);
    GET(vkResetFences);
    GET(vkCreateFence); GET(vkWaitForFences); GET(vkQueueSubmit);

    VkQueue queue = NULL;
    pfn_vkGetDeviceQueue(dev, qfi, 0, &queue);
    if (!queue) { printf("FAIL: vkGetDeviceQueue returned NULL\n"); return 7; }

    /* --- buffers ---
     * host staging in/out are HOST_VISIBLE|HOST_COHERENT; the two storage
     * buffers ask for DEVICE_LOCAL first. On a UMA part they may resolve to
     * the same memory type, which is fine -- the vkCmdCopyBuffer calls are
     * still real GPU transfers and still exercise the submit path. */
    const VkDeviceSize bytes = (VkDeviceSize)NUM_ELEMS * sizeof(uint32_t);
    struct buf hostIn, hostOut, devIn, devOut;
    memset(&hostIn, 0, sizeof hostIn); memset(&hostOut, 0, sizeof hostOut);
    memset(&devIn, 0, sizeof devIn);   memset(&devOut, 0, sizeof devOut);

    printf("buffers:\n");
    const uint32_t HOSTVIS = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                             VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    if (!make_buffer(dev, bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                     HOSTVIS, 0, &hostIn, "hostIn") ||
        !make_buffer(dev, bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                     HOSTVIS, 0, &hostOut, "hostOut") ||
        !make_buffer(dev, bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                 VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                     VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, HOSTVIS, &devIn, "devIn") ||
        !make_buffer(dev, bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                 VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                     VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, HOSTVIS, &devOut, "devOut"))
        return 8;

    /*
     * Before trusting any result: are these four allocations actually four
     * pieces of memory?
     *
     * THE MAPPINGS MUST ALL BE LIVE AT ONCE FOR THIS TO MEAN ANYTHING.
     *
     * An earlier version of this check sampled each buffer's address inside
     * make_buffer with a map/unmap pair, then compared the four samples. On
     * J414s that reported all four buffers at one address and was read as a
     * kernel GEM_MMAP aliasing defect. It was not: vkUnmapMemory routes to
     * GEM_MUNMAP, the kernel releases the user VA, and Windows hands the
     * freed 64 KiB slot back to the very next mapping. Four addresses
     * sampled one at a time are SUPPOSED to collide -- and every long-lived
     * Mesa-internal BO, which is never unmapped, got its own distinct
     * address in the same run, which is what the recycling explanation
     * predicts and the aliasing one does not.
     *
     * Holding all four mappings simultaneously removes the ambiguity: no
     * VA can be recycled while its mapping is live, so a repeat here is a
     * genuine aliasing defect and nothing else.
     */
    {
        struct buf *all[4] = { &hostIn, &hostOut, &devIn, &devOut };
        int aliased = 0, mapped = 0;

        for (int i = 0; i < 4; i++) {
            void *p = NULL;
            VkResult mr2 = pfn_vkMapMemory(dev, all[i]->memory, 0,
                                           VK_WHOLE_SIZE, 0, &p);
            if (mr2 != VK_SUCCESS) {
                printf("  %-10s NOT MAPPABLE (%s) -- aliasing check skipped\n",
                       all[i]->name, vkres(mr2));
                continue;
            }
            all[i]->cpu_va = p;
            mapped++;
            /* Correlate against the GPU VA that NTAGX_BO_LOG=1 prints. */
            printf("  %-10s cpu_va=%p\n", all[i]->name, p);
        }

        for (int a = 0; a < 4; a++) {
            for (int b = a + 1; b < 4; b++) {
                if (all[a]->cpu_va && all[a]->cpu_va == all[b]->cpu_va) {
                    printf("FAIL: %s and %s share CPU mapping %p while BOTH "
                           "mappings are live -- distinct buffers, one page\n",
                           all[a]->name, all[b]->name, all[a]->cpu_va);
                    aliased = 1;
                }
            }
        }

        for (int i = 0; i < 4; i++) {
            if (all[i]->cpu_va) {
                pfn_vkUnmapMemory(dev, all[i]->memory);
                all[i]->cpu_va = NULL;
            }
        }

        if (aliased) {
            printf("\n  vkMapMemory is handing out one mapping for several "
                   "simultaneously-mapped allocations. Nothing downstream of "
                   "this can be trusted: CPU writes and GPU results cannot "
                   "reach each other, and a correct GPU looks exactly like a "
                   "dead one.\n");
            printf("  Rerun the ICD with NTAGX_BO_LOG=1 for the handle -> "
                   "user_va pairing before blaming any one layer.\n");
            return 7;
        }
        if (mapped == 4)
            printf("  mappings: 4 distinct CPU addresses, all live at once\n");
    }

    /* Fill the input, and poison the readback buffer. The poison matters: if
     * the GPU never runs, the mismatch report shows 0xDEADBEEF rather than a
     * plausible-looking zero, which distinguishes "did not execute" from
     * "executed wrongly". */
    uint32_t *pin = NULL, *pout = NULL;
    r = pfn_vkMapMemory(dev, hostIn.memory, 0, VK_WHOLE_SIZE, 0, (void **)&pin);
    if (r != VK_SUCCESS) { printf("FAIL: vkMapMemory(hostIn) -> %s\n", vkres(r)); return 8; }
    for (uint32_t i = 0; i < NUM_ELEMS; i++) pin[i] = i;
    pfn_vkUnmapMemory(dev, hostIn.memory);

    r = pfn_vkMapMemory(dev, hostOut.memory, 0, VK_WHOLE_SIZE, 0, (void **)&pout);
    if (r != VK_SUCCESS) { printf("FAIL: vkMapMemory(hostOut) -> %s\n", vkres(r)); return 8; }
    for (uint32_t i = 0; i < NUM_ELEMS; i++) pout[i] = 0xDEADBEEFu;
    pfn_vkUnmapMemory(dev, hostOut.memory);

    /* Poison devIn and devOut as well. Without this, "devIn is not poison"
     * proves nothing -- fresh memory is usually zero, and zero is also what a
     * failed copy leaves behind. Poisoning makes each buffer's state after the
     * run a direct statement about which stage touched it. */
    for (int which = 0; which < 2; which++) {
        struct buf *b = which ? &devOut : &devIn;
        uint32_t *pd = NULL;
        if (pfn_vkMapMemory(dev, b->memory, 0, VK_WHOLE_SIZE, 0,
                            (void **)&pd) == VK_SUCCESS) {
            for (uint32_t i = 0; i < NUM_ELEMS; i++) pd[i] = 0xDEADBEEFu;
            pfn_vkUnmapMemory(dev, b->memory);
        } else {
            printf("note: %s is not host-visible; its state cannot be read back\n",
                   which ? "devOut" : "devIn");
        }
    }

    /* --- shader module + descriptors + pipeline --- */
    VkShaderModuleCreateInfo smci;
    memset(&smci, 0, sizeof smci);
    smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    const uint32_t *shader_code =
        (mode == MODE_CONST) ? vkcompute_const_spv : vkcompute_spv;
    size_t shader_size =
        (mode == MODE_CONST) ? sizeof vkcompute_const_spv : sizeof vkcompute_spv;
    smci.codeSize = shader_size;
    smci.pCode = shader_code;
    VkShaderModule sm = 0;
    t_a = now_ms();
    r = pfn_vkCreateShaderModule(dev, &smci, NULL, &sm);
    if (r != VK_SUCCESS) { printf("FAIL: vkCreateShaderModule -> %s\n", vkres(r)); return 9; }
    printf("shader module: created from %u bytes of SPIR-V (%.1f ms)\n",
           (unsigned)shader_size, now_ms() - t_a);

    VkDescriptorSetLayoutBinding bind[2];
    memset(bind, 0, sizeof bind);
    for (int i = 0; i < 2; i++) {
        bind[i].binding = (uint32_t)i;
        bind[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        bind[i].descriptorCount = 1;
        bind[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo dslci;
    memset(&dslci, 0, sizeof dslci);
    dslci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dslci.bindingCount = 2;
    dslci.pBindings = bind;
    VkDescriptorSetLayout dsl = 0;
    VKSTEP("vkCreateDescriptorSetLayout");
    r = pfn_vkCreateDescriptorSetLayout(dev, &dslci, NULL, &dsl);
    if (r != VK_SUCCESS) { printf("FAIL: vkCreateDescriptorSetLayout -> %s\n", vkres(r)); return 9; }

    VkPushConstantRange pcr;
    pcr.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    pcr.offset = 0;
    pcr.size = sizeof(uint32_t);

    VkPipelineLayoutCreateInfo plci;
    memset(&plci, 0, sizeof plci);
    plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &dsl;
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges = &pcr;
    VkPipelineLayout pl = 0;
    VKSTEP("vkCreatePipelineLayout");
    r = pfn_vkCreatePipelineLayout(dev, &plci, NULL, &pl);
    if (r != VK_SUCCESS) { printf("FAIL: vkCreatePipelineLayout -> %s\n", vkres(r)); return 9; }

    VkComputePipelineCreateInfo cpci;
    memset(&cpci, 0, sizeof cpci);
    cpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpci.stage.module = sm;
    cpci.stage.pName = "main";
    cpci.layout = pl;
    cpci.basePipelineIndex = -1;
    VkPipeline pipe = 0;
    t_a = now_ms();
    VKSTEP("vkCreateComputePipelines  (SPIR-V -> NIR -> AGX compile happens here)");
    r = pfn_vkCreateComputePipelines(dev, 0, 1, &cpci, NULL, &pipe);
    if (r != VK_SUCCESS) { printf("FAIL: vkCreateComputePipelines -> %s\n", vkres(r)); return 9; }
    printf("compute pipeline: created (%.1f ms -- SPIR-V is compiled to native ISA here)\n",
           now_ms() - t_a);

    VkDescriptorPoolSize dps;
    dps.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    dps.descriptorCount = 2;
    VkDescriptorPoolCreateInfo dpci;
    memset(&dpci, 0, sizeof dpci);
    dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpci.maxSets = 1;
    dpci.poolSizeCount = 1;
    dpci.pPoolSizes = &dps;
    VkDescriptorPool dpool = 0;
    VKSTEP("vkCreateDescriptorPool");
    r = pfn_vkCreateDescriptorPool(dev, &dpci, NULL, &dpool);
    if (r != VK_SUCCESS) { printf("FAIL: vkCreateDescriptorPool -> %s\n", vkres(r)); return 9; }

    VkDescriptorSetAllocateInfo dsai;
    memset(&dsai, 0, sizeof dsai);
    dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    dsai.descriptorPool = dpool;
    dsai.descriptorSetCount = 1;
    dsai.pSetLayouts = &dsl;
    VkDescriptorSet dset = 0;
    r = pfn_vkAllocateDescriptorSets(dev, &dsai, &dset);
    if (r != VK_SUCCESS) { printf("FAIL: vkAllocateDescriptorSets -> %s\n", vkres(r)); return 9; }

    VkDescriptorBufferInfo dbi[2];
    dbi[0].buffer = devIn.buffer;  dbi[0].offset = 0; dbi[0].range = VK_WHOLE_SIZE;
    dbi[1].buffer = devOut.buffer; dbi[1].offset = 0; dbi[1].range = VK_WHOLE_SIZE;
    VkWriteDescriptorSet wds[2];
    memset(wds, 0, sizeof wds);
    for (int i = 0; i < 2; i++) {
        wds[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        wds[i].dstSet = dset;
        wds[i].dstBinding = (uint32_t)i;
        wds[i].descriptorCount = 1;
        wds[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        wds[i].pBufferInfo = &dbi[i];
    }
    pfn_vkUpdateDescriptorSets(dev, 2, wds, 0, NULL);
    printf("descriptors: set written (2 storage buffers)\n");

    /* --- command buffer --- */
    VkCommandPoolCreateInfo cpci2;
    memset(&cpci2, 0, sizeof cpci2);
    cpci2.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpci2.queueFamilyIndex = qfi;
    VkCommandPool cpool = 0;
    r = pfn_vkCreateCommandPool(dev, &cpci2, NULL, &cpool);
    if (r != VK_SUCCESS) { printf("FAIL: vkCreateCommandPool -> %s\n", vkres(r)); return 10; }

    VkCommandBufferAllocateInfo cbai;
    memset(&cbai, 0, sizeof cbai);
    cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool = cpool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    VkCommandBuffer cb = NULL;
    r = pfn_vkAllocateCommandBuffers(dev, &cbai, &cb);
    if (r != VK_SUCCESS) { printf("FAIL: vkAllocateCommandBuffers -> %s\n", vkres(r)); return 10; }

    VkCommandBufferBeginInfo cbbi;
    memset(&cbbi, 0, sizeof cbbi);
    cbbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    /* ONE_TIME_SUBMIT forbids resubmitting the buffer, which --repeat does. */
    cbbi.flags = (repeat > 1) ? 0 : VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    r = pfn_vkBeginCommandBuffer(cb, &cbbi);
    if (r != VK_SUCCESS) { printf("FAIL: vkBeginCommandBuffer -> %s\n", vkres(r)); return 10; }

    VkBufferCopy copy;
    copy.srcOffset = 0; copy.dstOffset = 0; copy.size = bytes;

    if (mode == MODE_EMPTY) {
        /* Nothing recorded at all. If this still "completes" in the same ~13 ms
         * as a real dispatch, the fence is not reporting GPU progress. */
    } else if (mode == MODE_FILL) {
        /* No shader, no descriptors, no dispatch: a pure transfer workload.
         * If devOut still reads as poison after this, nothing in the command
         * stream executed and the problem is below the compute layer
         * entirely. */
        /* --fills N repeats the blit N times so the amount of GPU work can be
         * scaled by three orders of magnitude without changing anything else.
         * A completion time that does not move with N is not a completion
         * time. */
        for (unsigned f = 0; f < fills; f++) {
            pfn_vkCmdFillBuffer(cb, devOut.buffer, 0, bytes,
                                0xCAFEBABEu + f);
            barrier_buf(cb, devOut.buffer, VK_PIPELINE_STAGE_TRANSFER_BIT,
                        VK_PIPELINE_STAGE_TRANSFER_BIT,
                        VK_ACCESS_TRANSFER_WRITE_BIT,
                        VK_ACCESS_TRANSFER_WRITE_BIT);
        }
        barrier_buf(cb, devOut.buffer, VK_PIPELINE_STAGE_TRANSFER_BIT,
                    VK_PIPELINE_STAGE_TRANSFER_BIT,
                    VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    } else {
    pfn_vkCmdCopyBuffer(cb, hostIn.buffer, devIn.buffer, 1, &copy);
    barrier_buf(cb, devIn.buffer, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);

    pfn_vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    pfn_vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &dset, 0, NULL);
    uint32_t nelem = NUM_ELEMS;
    pfn_vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof nelem, &nelem);
    pfn_vkCmdDispatch(cb, NUM_ELEMS / LOCAL_SIZE, 1, 1);

    barrier_buf(cb, devOut.buffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    }
    if (mode != MODE_EMPTY)
        pfn_vkCmdCopyBuffer(cb, devOut.buffer, hostOut.buffer, 1, &copy);
    barrier_buf(cb, hostOut.buffer, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT);

    r = pfn_vkEndCommandBuffer(cb);
    if (r != VK_SUCCESS) { printf("FAIL: vkEndCommandBuffer -> %s\n", vkres(r)); return 10; }
    if (mode == MODE_FILL)
        printf("command buffer: recorded (mode=fill: FillBuffer(devOut, 0xCAFEBABE) -> copy)\n");
    else
        printf("command buffer: recorded (mode=%s: copy -> dispatch %u x %u -> copy)\n",
               mode_name, NUM_ELEMS / LOCAL_SIZE, LOCAL_SIZE);

    /* --- submit + fence --- */
    VkFenceCreateInfo fci;
    memset(&fci, 0, sizeof fci);
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    VkFence fence = 0;
    r = pfn_vkCreateFence(dev, &fci, NULL, &fence);
    if (r != VK_SUCCESS) { printf("FAIL: vkCreateFence -> %s\n", vkres(r)); return 10; }

    VkSubmitInfo si;
    memset(&si, 0, sizeof si);
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;

    double t_sub = now_ms();
    r = pfn_vkQueueSubmit(queue, 1, &si, fence);
    if (r != VK_SUCCESS) { printf("FAIL: vkQueueSubmit -> %s\n", vkres(r)); return 10; }
    printf("submit: accepted (%.2f ms)\n", now_ms() - t_sub);

    /* --repeat N resubmits the SAME command buffer N times, timing each fence
     * separately. A completion time that is identical every round, and
     * identical between an empty command buffer and a real dispatch, is a
     * poll interval rather than a report of GPU progress. */
    for (unsigned rep = 1; rep < repeat; rep++) {
        double rt0 = now_ms();
        pfn_vkResetFences(dev, 1, &fence);
        VkResult rr = pfn_vkQueueSubmit(queue, 1, &si, fence);
        if (rr != VK_SUCCESS) { printf("FAIL: resubmit %u -> %s\n", rep, vkres(rr)); return 11; }
        rr = pfn_vkWaitForFences(dev, 1, &fence, 1, FENCE_TIMEOUT_NS);
        printf("  repeat %2u: %s after %.2f ms\n", rep,
               rr == VK_SUCCESS ? "signalled" : vkres(rr), now_ms() - rt0);
    }

    double t_wait = now_ms();
    r = pfn_vkWaitForFences(dev, 1, &fence, 1, FENCE_TIMEOUT_NS);
    double t_done = now_ms();
    if (r == VK_TIMEOUT) {
        printf("FAIL: fence never signalled after %.0f ms -- GPU hang or lost submission\n",
               t_done - t_wait);
        return 11;
    }
    if (r != VK_SUCCESS) { printf("FAIL: vkWaitForFences -> %s\n", vkres(r)); return 11; }
    printf("fence: signalled after %.2f ms -- GPU work complete\n\n", t_done - t_wait);

    /* --- what the GPU actually touched, before judging the result ---------
     *
     * This device reports ONE memory heap and ONE memory type (flags 0xf), so
     * "devIn"/"devOut" are host-visible too and can be read directly. That
     * turns a single "everything is poison" into a three-way split:
     *
     *   devIn  poison  -> the host->device copy never happened; nothing in the
     *                     command stream ran, and the shader is irrelevant.
     *   devIn  ok, devOut poison -> the dispatch did not write.
     *   devOut ok, hostOut poison -> the device->host copy is the problem, or
     *                     the CPU is reading a stale mapping.
     *
     * Also invalidate explicitly first. The type claims HOST_COHERENT so this
     * should be unnecessary, and if it changes the answer then the coherency
     * bit is a lie -- which is itself the finding. */
    dump_buffer_state(dev, &devIn, "devIn", bytes, verbose);
    dump_buffer_state(dev, &devOut, "devOut", bytes, verbose);

    r = pfn_vkMapMemory(dev, hostOut.memory, 0, VK_WHOLE_SIZE, 0, (void **)&pout);
    if (r != VK_SUCCESS) { printf("FAIL: vkMapMemory(hostOut, readback) -> %s\n", vkres(r)); return 12; }
    {
        VkMappedMemoryRange range;
        memset(&range, 0, sizeof range);
        range.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
        range.memory = hostOut.memory;
        range.offset = 0;
        range.size = VK_WHOLE_SIZE;
        VkResult ir = pfn_vkInvalidateMappedMemoryRanges(dev, 1, &range);
        if (ir != VK_SUCCESS)
            printf("note: vkInvalidateMappedMemoryRanges(hostOut) -> %s\n", vkres(ir));
    }

    uint32_t bad = 0;
    uint32_t first_bad = 0, first_got = 0, first_want = 0;
    uint64_t sum = 0;
    for (uint32_t i = 0; i < NUM_ELEMS; i++) {
        uint32_t want = (mode == MODE_FILL)  ? 0xCAFEBABEu
                      : (mode == MODE_CONST) ? (0xC0FFEE00u + i)
                                             : (i * 2u + 1u);
        sum += pout[i];
        if (pout[i] != want) {
            if (bad == 0) { first_bad = i; first_got = pout[i]; first_want = want; }
            bad++;
        }
    }

    printf("first 8 : ");
    for (uint32_t i = 0; i < 8; i++) printf("%u ", pout[i]);
    printf("\nlast  4 : ");
    for (uint32_t i = NUM_ELEMS - 4; i < NUM_ELEMS; i++) printf("%u ", pout[i]);
    if (mode == MODE_FULL) {
        /* sum(2i+1) for i in [0,N) == N*N */
        printf("\nchecksum: %llu (expected %llu)\n\n", (unsigned long long)sum,
               (unsigned long long)((uint64_t)NUM_ELEMS * NUM_ELEMS));
    } else {
        printf("\n\n");
    }

    if (bad) {
        printf("  first mismatch at index %u: got %u (0x%08x), expected %u\n",
               first_bad, first_got, first_got, first_want);
        if (first_got == 0xDEADBEEFu)
            printf("  value is the poison pattern -- the GPU never wrote this buffer\n");
        printf("FAIL: %u/%u elements wrong\n", bad, NUM_ELEMS);
        return 13;
    }

    pfn_vkUnmapMemory(dev, hostOut.memory);
    printf("PASS: all %u elements correct (mode=%s)\n", NUM_ELEMS, mode_name);
    printf("total: %.1f ms\n", now_ms() - t0);

    pfn_vkDeviceWaitIdle(dev);
    pfn_vkDestroyPipeline(dev, pipe, NULL);
    pfn_vkDestroyShaderModule(dev, sm, NULL);
    pfn_vkDestroyBuffer(dev, hostIn.buffer, NULL);
    pfn_vkDestroyBuffer(dev, hostOut.buffer, NULL);
    pfn_vkDestroyBuffer(dev, devIn.buffer, NULL);
    pfn_vkDestroyBuffer(dev, devOut.buffer, NULL);
    pfn_vkFreeMemory(dev, hostIn.memory, NULL);
    pfn_vkFreeMemory(dev, hostOut.memory, NULL);
    pfn_vkFreeMemory(dev, devIn.memory, NULL);
    pfn_vkFreeMemory(dev, devOut.memory, NULL);
    pfn_vkDestroyDevice(dev, NULL);
    pfn_vkDestroyInstance(g_inst, NULL);
    return 0;
}
