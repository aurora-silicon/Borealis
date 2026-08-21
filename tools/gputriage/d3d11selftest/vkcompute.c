/*
 * Does VULKAN compute work, independent of D3D11/DXVK?
 *
 * D3D11 compute goes app -> Triton -> DXVK -> Vulkan -> honeykrisp ICD -> KMD.
 * A D3D11 Dispatch was measured returning an all-zero UAV with every API call
 * succeeding.  This probe removes D3D11 and DXVK from the chain entirely and
 * drives Vulkan directly, so a failure here indicts the ICD/KMD and a success
 * indicts the D3D11 layers above.
 *
 * Writes tid*3+7 into a host-visible storage buffer from a real SPIR-V compute
 * shader, then verifies every element.  All-zero means the dispatch never ran;
 * wrong-but-nonzero means it ran incorrectly.
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include "vkcomp_spv.h"

#define N 1024u

static PFN_vkGetInstanceProcAddr gGIPA;
#define IPROC(i, n) ((PFN_##n)gGIPA((i), #n))

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    HMODULE lib = LoadLibraryA("vulkan-1.dll");
    if (!lib) { printf("FAIL: vulkan-1.dll not loadable\n"); return 1; }
    gGIPA = (PFN_vkGetInstanceProcAddr)(void *)GetProcAddress(lib, "vkGetInstanceProcAddr");
    if (!gGIPA) { printf("FAIL: no vkGetInstanceProcAddr\n"); return 1; }

    VkApplicationInfo ai = { VK_STRUCTURE_TYPE_APPLICATION_INFO };
    ai.pApplicationName = "vkcompute"; ai.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    ici.pApplicationInfo = &ai;
    PFN_vkCreateInstance pCreateInstance = IPROC(NULL, vkCreateInstance);
    VkInstance inst = VK_NULL_HANDLE;
    VkResult r = pCreateInstance(&ici, NULL, &inst);
    printf("vkCreateInstance r=%d\n", r);
    if (r != VK_SUCCESS) return 2;

    PFN_vkEnumeratePhysicalDevices pEnum = IPROC(inst, vkEnumeratePhysicalDevices);
    PFN_vkGetPhysicalDeviceProperties pProps = IPROC(inst, vkGetPhysicalDeviceProperties);
    PFN_vkGetPhysicalDeviceQueueFamilyProperties pQF = IPROC(inst, vkGetPhysicalDeviceQueueFamilyProperties);
    PFN_vkGetPhysicalDeviceMemoryProperties pMem = IPROC(inst, vkGetPhysicalDeviceMemoryProperties);
    PFN_vkCreateDevice pCreateDevice = IPROC(inst, vkCreateDevice);
    PFN_vkGetDeviceProcAddr pGDPA = IPROC(inst, vkGetDeviceProcAddr);

    uint32_t n = 0; pEnum(inst, &n, NULL);
    printf("physical devices: %u\n", n);
    if (!n) return 3;
    VkPhysicalDevice pds[8]; if (n > 8) n = 8;
    pEnum(inst, &n, pds);
    int pick = -1;
    for (uint32_t i = 0; i < n; i++) {
        VkPhysicalDeviceProperties p; pProps(pds[i], &p);
        printf("  [%u] %s type=%d api=%u.%u.%u\n", i, p.deviceName, p.deviceType,
               VK_VERSION_MAJOR(p.apiVersion), VK_VERSION_MINOR(p.apiVersion),
               VK_VERSION_PATCH(p.apiVersion));
        if (pick < 0 && p.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU) pick = (int)i;
    }
    if (pick < 0) pick = 0;
    VkPhysicalDevice pd = pds[pick];
    { VkPhysicalDeviceProperties p; pProps(pd, &p); printf("using [%d] %s\n", pick, p.deviceName); }

    uint32_t qn = 0; pQF(pd, &qn, NULL);
    VkQueueFamilyProperties qf[8]; if (qn > 8) qn = 8;
    pQF(pd, &qn, qf);
    int qi = -1;
    for (uint32_t i = 0; i < qn; i++) {
        printf("  qfam[%u] flags=0x%x count=%u\n", i, qf[i].queueFlags, qf[i].queueCount);
        if (qi < 0 && (qf[i].queueFlags & VK_QUEUE_COMPUTE_BIT)) qi = (int)i;
    }
    if (qi < 0) { printf("FAIL: no compute queue family\n"); return 4; }
    printf("compute queue family = %d\n", qi);

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
    qci.queueFamilyIndex = (uint32_t)qi; qci.queueCount = 1; qci.pQueuePriorities = &prio;
    VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
    dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qci;
    VkDevice dev = VK_NULL_HANDLE;
    r = pCreateDevice(pd, &dci, NULL, &dev);
    printf("vkCreateDevice r=%d\n", r);
    if (r != VK_SUCCESS) return 5;

#define DPROC(nm) ((PFN_##nm)pGDPA(dev, #nm))
    PFN_vkGetDeviceQueue pGetQ = DPROC(vkGetDeviceQueue);
    PFN_vkCreateBuffer pCreateBuf = DPROC(vkCreateBuffer);
    PFN_vkGetBufferMemoryRequirements pBufReq = DPROC(vkGetBufferMemoryRequirements);
    PFN_vkAllocateMemory pAlloc = DPROC(vkAllocateMemory);
    PFN_vkBindBufferMemory pBind = DPROC(vkBindBufferMemory);
    PFN_vkMapMemory pMap = DPROC(vkMapMemory);
    PFN_vkCreateDescriptorSetLayout pCreateDSL = DPROC(vkCreateDescriptorSetLayout);
    PFN_vkCreateDescriptorPool pCreatePool = DPROC(vkCreateDescriptorPool);
    PFN_vkAllocateDescriptorSets pAllocDS = DPROC(vkAllocateDescriptorSets);
    PFN_vkUpdateDescriptorSets pUpdDS = DPROC(vkUpdateDescriptorSets);
    PFN_vkCreateShaderModule pCreateSM = DPROC(vkCreateShaderModule);
    PFN_vkCreatePipelineLayout pCreatePL = DPROC(vkCreatePipelineLayout);
    PFN_vkCreateComputePipelines pCreateCP = DPROC(vkCreateComputePipelines);
    PFN_vkCreateCommandPool pCreateCmdPool = DPROC(vkCreateCommandPool);
    PFN_vkAllocateCommandBuffers pAllocCB = DPROC(vkAllocateCommandBuffers);
    PFN_vkBeginCommandBuffer pBegin = DPROC(vkBeginCommandBuffer);
    PFN_vkEndCommandBuffer pEnd = DPROC(vkEndCommandBuffer);
    PFN_vkCmdBindPipeline pBindPipe = DPROC(vkCmdBindPipeline);
    PFN_vkCmdBindDescriptorSets pBindDS = DPROC(vkCmdBindDescriptorSets);
    PFN_vkCmdDispatch pDispatch = DPROC(vkCmdDispatch);
    PFN_vkQueueSubmit pSubmit = DPROC(vkQueueSubmit);
    PFN_vkQueueWaitIdle pWaitIdle = DPROC(vkQueueWaitIdle);

    VkQueue q; pGetQ(dev, (uint32_t)qi, 0, &q);

    VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    bci.size = N * 4; bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkBuffer buf; r = pCreateBuf(dev, &bci, NULL, &buf);
    printf("vkCreateBuffer r=%d\n", r); if (r) return 6;

    VkMemoryRequirements mr; pBufReq(dev, buf, &mr);
    VkPhysicalDeviceMemoryProperties mp; pMem(pd, &mp);
    int mt = -1;
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
        if (!(mr.memoryTypeBits & (1u << i))) continue;
        VkMemoryPropertyFlags f = mp.memoryTypes[i].propertyFlags;
        if ((f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) &&
            (f & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) { mt = (int)i; break; }
    }
    printf("memtype=%d (bits=0x%x)\n", mt, mr.memoryTypeBits);
    if (mt < 0) { printf("FAIL: no host-visible coherent memtype\n"); return 7; }
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    mai.allocationSize = mr.size; mai.memoryTypeIndex = (uint32_t)mt;
    VkDeviceMemory mem; r = pAlloc(dev, &mai, NULL, &mem);
    printf("vkAllocateMemory r=%d size=%llu\n", r, (unsigned long long)mr.size);
    if (r) return 7;
    pBind(dev, buf, mem, 0);

    void *host = NULL;
    r = pMap(dev, mem, 0, VK_WHOLE_SIZE, 0, &host);
    printf("vkMapMemory r=%d\n", r); if (r) return 8;
    memset(host, 0, N * 4);

    VkDescriptorSetLayoutBinding b = {0};
    b.binding = 0; b.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    b.descriptorCount = 1; b.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    VkDescriptorSetLayoutCreateInfo dslci = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    dslci.bindingCount = 1; dslci.pBindings = &b;
    VkDescriptorSetLayout dsl; r = pCreateDSL(dev, &dslci, NULL, &dsl);
    if (r) { printf("CreateDSL r=%d\n", r); return 9; }

    VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1 };
    VkDescriptorPoolCreateInfo dpci = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    dpci.maxSets = 1; dpci.poolSizeCount = 1; dpci.pPoolSizes = &ps;
    VkDescriptorPool pool; r = pCreatePool(dev, &dpci, NULL, &pool);
    if (r) { printf("CreatePool r=%d\n", r); return 9; }
    VkDescriptorSetAllocateInfo dsai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    dsai.descriptorPool = pool; dsai.descriptorSetCount = 1; dsai.pSetLayouts = &dsl;
    VkDescriptorSet ds; r = pAllocDS(dev, &dsai, &ds);
    if (r) { printf("AllocDS r=%d\n", r); return 9; }
    VkDescriptorBufferInfo dbi = { buf, 0, VK_WHOLE_SIZE };
    VkWriteDescriptorSet w = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
    w.dstSet = ds; w.dstBinding = 0; w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; w.pBufferInfo = &dbi;
    pUpdDS(dev, 1, &w, 0, NULL);

    VkShaderModuleCreateInfo smci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    smci.codeSize = sizeof(g_vkcomp_spv); smci.pCode = g_vkcomp_spv;
    VkShaderModule sm; r = pCreateSM(dev, &smci, NULL, &sm);
    printf("vkCreateShaderModule r=%d (%u bytes spirv)\n", r, (unsigned)sizeof(g_vkcomp_spv));
    if (r) return 10;
    VkPipelineLayoutCreateInfo plci = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    plci.setLayoutCount = 1; plci.pSetLayouts = &dsl;
    VkPipelineLayout pl; r = pCreatePL(dev, &plci, NULL, &pl);
    if (r) { printf("CreatePL r=%d\n", r); return 10; }
    VkComputePipelineCreateInfo cpci = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
    cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpci.stage.module = sm; cpci.stage.pName = "main";
    cpci.layout = pl;
    VkPipeline pipe; r = pCreateCP(dev, VK_NULL_HANDLE, 1, &cpci, NULL, &pipe);
    printf("vkCreateComputePipelines r=%d\n", r);
    if (r) return 11;

    VkCommandPoolCreateInfo cpi = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    cpi.queueFamilyIndex = (uint32_t)qi;
    VkCommandPool cmdpool; r = pCreateCmdPool(dev, &cpi, NULL, &cmdpool);
    if (r) { printf("CreateCmdPool r=%d\n", r); return 12; }
    VkCommandBufferAllocateInfo cbai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
    cbai.commandPool = cmdpool; cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; cbai.commandBufferCount = 1;
    VkCommandBuffer cb; r = pAllocCB(dev, &cbai, &cb);
    if (r) { printf("AllocCB r=%d\n", r); return 12; }
    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    pBegin(cb, &bi);
    pBindPipe(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    pBindDS(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &ds, 0, NULL);
    pDispatch(cb, N / 64u, 1, 1);
    pEnd(cb);

    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    si.commandBufferCount = 1; si.pCommandBuffers = &cb;
    r = pSubmit(q, 1, &si, VK_NULL_HANDLE);
    printf("vkQueueSubmit r=%d\n", r);
    if (r) return 13;
    r = pWaitIdle(q);
    printf("vkQueueWaitIdle r=%d\n", r);

    const unsigned int *v = (const unsigned int *)host;
    unsigned long good = 0, zero = 0, bad = 0; unsigned bi0 = 0, bv0 = 0;
    for (unsigned i = 0; i < N; i++) {
        unsigned e = i * 3u + 7u;
        if (v[i] == e) good++;
        else if (v[i] == 0u) zero++;
        else { if (!bad) { bi0 = i; bv0 = v[i]; } bad++; }
    }
    printf("elements: good=%lu zero=%lu wrong=%lu (n=%u)\n", good, zero, bad, N);
    if (bad) printf("first wrong: [%u]=%u expected %u\n", bi0, bv0, bi0 * 3u + 7u);
    printf("VERDICT: %s\n",
           good == N ? "VULKAN COMPUTE WORKS"
                     : (zero == N ? "VULKAN COMPUTE NEVER RAN (all zero)"
                                  : "VULKAN COMPUTE WRONG RESULTS"));
    return 0;
}
