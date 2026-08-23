/*
 * Copyright (c) 2026 Aurora Silicon
 * vkmini.h -- the subset of the Vulkan ABI these probes need, declared locally.
 *
 * Same rule as gpu/vkprobe/vkprobe.c: no Vulkan SDK headers. Every handle,
 * enum value and structure here is transcribed from vulkan_core.h and is
 * ABI-stable by definition -- these layouts are baked into every shipped ICD
 * and can never change.
 *
 * Because the structures are hand-transcribed, every one that is passed to the
 * driver carries a compile-time size assertion (VKMINI_ASSERT_SIZE) against the
 * value the real header produces on a 64-bit LLP64 target. A transposed or
 * omitted member changes sizeof and fails the build rather than corrupting a
 * driver call at runtime, which is the failure mode that would otherwise be
 * near-impossible to diagnose on a bringup target.
 *
 * Note on handles: dispatchable handles (VkInstance, VkDevice, VkQueue,
 * VkCommandBuffer, VkPhysicalDevice) are pointers. Non-dispatchable handles
 * (VkBuffer, VkPipeline, ...) are a pointer-sized opaque type on 64-bit; they
 * are declared as uint64_t here, which has identical size, alignment and
 * AAPCS64/x64 argument-passing behaviour.
 */
#ifndef VKMINI_H
#define VKMINI_H

#include <stdint.h>
#include <stddef.h>

/* C99-legal static assertion (C11's _Static_assert is not assumed). */
#define VKMINI_CAT2(a, b) a##b
#define VKMINI_CAT(a, b) VKMINI_CAT2(a, b)
#define VKMINI_ASSERT_SIZE(type, want) \
    typedef char VKMINI_CAT(vkmini_sizecheck_, __LINE__)[(sizeof(type) == (want)) ? 1 : -1]

/* ---- handles ---------------------------------------------------------- */
typedef struct VkInstance_T *VkInstance;
typedef struct VkPhysicalDevice_T *VkPhysicalDevice;
typedef struct VkDevice_T *VkDevice;
typedef struct VkQueue_T *VkQueue;
typedef struct VkCommandBuffer_T *VkCommandBuffer;

typedef uint64_t VkBuffer;
typedef uint64_t VkImage;
typedef uint64_t VkImageView;
typedef uint64_t VkDeviceMemory;
typedef uint64_t VkShaderModule;
typedef uint64_t VkPipeline;
typedef uint64_t VkPipelineLayout;
typedef uint64_t VkPipelineCache;
typedef uint64_t VkDescriptorSetLayout;
typedef uint64_t VkDescriptorPool;
typedef uint64_t VkDescriptorSet;
typedef uint64_t VkCommandPool;
typedef uint64_t VkFence;
typedef uint64_t VkSemaphore;
typedef uint64_t VkRenderPass;
typedef uint64_t VkFramebuffer;
typedef uint64_t VkSurfaceKHR;
typedef uint64_t VkSwapchainKHR;
typedef uint64_t VkSampler;

typedef int32_t VkResult;
typedef uint64_t VkDeviceSize;
typedef uint32_t VkFlags;
typedef uint32_t VkBool32;

/* ---- results ---------------------------------------------------------- */
#define VK_SUCCESS                    0
#define VK_NOT_READY                  1
#define VK_TIMEOUT                    2
#define VK_INCOMPLETE                 5
#define VK_SUBOPTIMAL_KHR             1000001003
#define VK_ERROR_OUT_OF_DATE_KHR      (-1000001004)

/* ---- sType ------------------------------------------------------------ */
#define VK_STRUCTURE_TYPE_APPLICATION_INFO                      0
#define VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO                  1
#define VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO              2
#define VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO                    3
#define VK_STRUCTURE_TYPE_SUBMIT_INFO                           4
#define VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO                  5
#define VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE                   6
#define VK_STRUCTURE_TYPE_FENCE_CREATE_INFO                     8
#define VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO                 9
#define VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO                    12
#define VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO                15
#define VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO             16
#define VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO     18
#define VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO   19
#define VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO 20
#define VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO       22
#define VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO  23
#define VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO    24
#define VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO    26
#define VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO        27
#define VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO         28
#define VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO          29
#define VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO           30
#define VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO     32
#define VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO           33
#define VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO          34
#define VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET                  35
#define VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO               37
#define VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO               38
#define VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO              39
#define VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO          40
#define VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO             42
#define VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO                43
#define VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO                     14
#define VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER                 44
#define VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE                    6
#define VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER                  45
#define VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR             1000001000
#define VK_STRUCTURE_TYPE_PRESENT_INFO_KHR                      1000001001
#define VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR         1000009000

/* ---- misc enums / flags ------------------------------------------------ */
#define VK_QUEUE_GRAPHICS_BIT         0x1
#define VK_QUEUE_COMPUTE_BIT          0x2
#define VK_QUEUE_TRANSFER_BIT         0x4

#define VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT   0x1
#define VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT   0x2
#define VK_MEMORY_PROPERTY_HOST_COHERENT_BIT  0x4
#define VK_MEMORY_PROPERTY_HOST_CACHED_BIT    0x8

#define VK_BUFFER_USAGE_TRANSFER_SRC_BIT      0x001
#define VK_BUFFER_USAGE_TRANSFER_DST_BIT      0x002
#define VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT    0x010
#define VK_BUFFER_USAGE_STORAGE_BUFFER_BIT    0x020

#define VK_SHARING_MODE_EXCLUSIVE     0
#define VK_DESCRIPTOR_TYPE_STORAGE_BUFFER 7
#define VK_SHADER_STAGE_VERTEX_BIT    0x01
#define VK_SHADER_STAGE_FRAGMENT_BIT  0x10
#define VK_SHADER_STAGE_COMPUTE_BIT   0x20
#define VK_PIPELINE_BIND_POINT_GRAPHICS 0
#define VK_PIPELINE_BIND_POINT_COMPUTE  1

#define VK_COMMAND_BUFFER_LEVEL_PRIMARY 0
#define VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT 0x2
#define VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT     0x1

#define VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT             0x00001
#define VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT          0x00800
#define VK_PIPELINE_STAGE_TRANSFER_BIT                0x01000
#define VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT 0x00400
#define VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT          0x02000

#define VK_ACCESS_SHADER_READ_BIT             0x0020
#define VK_ACCESS_SHADER_WRITE_BIT            0x0040
#define VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT  0x0100
#define VK_ACCESS_TRANSFER_READ_BIT           0x0800
#define VK_ACCESS_TRANSFER_WRITE_BIT          0x1000
#define VK_ACCESS_HOST_READ_BIT               0x2000

#define VK_QUEUE_FAMILY_IGNORED       0xFFFFFFFFu
#define VK_SUBPASS_EXTERNAL           0xFFFFFFFFu
#define VK_WHOLE_SIZE                 (~0ULL)

#define VK_FORMAT_R8G8B8A8_UNORM      37
#define VK_FORMAT_R8G8B8A8_SRGB       43
#define VK_FORMAT_B8G8R8A8_UNORM      44
#define VK_FORMAT_B8G8R8A8_SRGB       50

#define VK_COLOR_SPACE_SRGB_NONLINEAR_KHR 0
#define VK_PRESENT_MODE_IMMEDIATE_KHR 0
#define VK_PRESENT_MODE_MAILBOX_KHR   1
#define VK_PRESENT_MODE_FIFO_KHR      2

#define VK_IMAGE_USAGE_TRANSFER_SRC_BIT       0x01
#define VK_IMAGE_USAGE_TRANSFER_DST_BIT       0x02
#define VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT   0x10
#define VK_IMAGE_TYPE_2D                      1
#define VK_IMAGE_TILING_OPTIMAL               0
#define VK_IMAGE_TILING_LINEAR                1
#define VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL  6
#define VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL  7
#define VK_ACCESS_COLOR_ATTACHMENT_READ_BIT   0x0080
#define VK_IMAGE_VIEW_TYPE_2D                 1
#define VK_IMAGE_ASPECT_COLOR_BIT             1
#define VK_COMPONENT_SWIZZLE_IDENTITY         0

#define VK_ATTACHMENT_LOAD_OP_LOAD        0
#define VK_ATTACHMENT_LOAD_OP_CLEAR       1
#define VK_ATTACHMENT_LOAD_OP_DONT_CARE   2
#define VK_ATTACHMENT_STORE_OP_STORE      0
#define VK_ATTACHMENT_STORE_OP_DONT_CARE  1

#define VK_IMAGE_LAYOUT_UNDEFINED                 0
#define VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL  2
#define VK_IMAGE_LAYOUT_PRESENT_SRC_KHR           1000001002

#define VK_SUBPASS_CONTENTS_INLINE            0
#define VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST   3
#define VK_POLYGON_MODE_FILL                  0
#define VK_CULL_MODE_NONE                     0
#define VK_CULL_MODE_FRONT_BIT                1
#define VK_CULL_MODE_BACK_BIT                 2
#define VK_FRONT_FACE_COUNTER_CLOCKWISE       0
#define VK_FRONT_FACE_CLOCKWISE               1
#define VK_SAMPLE_COUNT_1_BIT                 1
#define VK_COLOR_COMPONENT_RGBA_BITS          0xF
#define VK_LOGIC_OP_COPY                      3
#define VK_DYNAMIC_STATE_VIEWPORT             0
#define VK_DYNAMIC_STATE_SCISSOR              1

#define VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR 0x1
#define VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR     0x1

#define VK_MAX_PHYSICAL_DEVICE_NAME_SIZE 256
#define VK_UUID_SIZE                     16
#define VK_MAX_MEMORY_TYPES              32
#define VK_MAX_MEMORY_HEAPS              16
#define VK_MAX_EXTENSION_NAME_SIZE       256

#define VK_API_VERSION_1_0 (1u << 22)
#define VK_API_VERSION_1_1 ((1u << 22) | (1u << 12))

/* ---- structures -------------------------------------------------------- */
typedef struct { uint32_t sType; const void *pNext; const char *pApplicationName;
    uint32_t applicationVersion; const char *pEngineName; uint32_t engineVersion;
    uint32_t apiVersion; } VkApplicationInfo;
VKMINI_ASSERT_SIZE(VkApplicationInfo, 48);

typedef struct { uint32_t sType; const void *pNext; VkFlags flags;
    const VkApplicationInfo *pApplicationInfo; uint32_t enabledLayerCount;
    const char *const *ppEnabledLayerNames; uint32_t enabledExtensionCount;
    const char *const *ppEnabledExtensionNames; } VkInstanceCreateInfo;
VKMINI_ASSERT_SIZE(VkInstanceCreateInfo, 64);

/* Only the leading fields are ever read. limits/sparseProperties are padded
 * generously rather than transcribed -- the driver must be able to write them
 * safely even though this code never looks at them. */
typedef struct {
    uint32_t apiVersion, driverVersion, vendorID, deviceID, deviceType;
    char deviceName[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE];
    uint8_t pipelineCacheUUID[VK_UUID_SIZE];
    uint8_t limits_and_sparse[4096];
} VkPhysicalDeviceProperties_local;

typedef struct { VkFlags propertyFlags; uint32_t heapIndex; } VkMemoryType;
typedef struct { VkDeviceSize size; VkFlags flags; uint32_t _pad; } VkMemoryHeap;
typedef struct {
    uint32_t memoryTypeCount; VkMemoryType memoryTypes[VK_MAX_MEMORY_TYPES];
    uint32_t memoryHeapCount; VkMemoryHeap memoryHeaps[VK_MAX_MEMORY_HEAPS];
} VkPhysicalDeviceMemoryProperties;
VKMINI_ASSERT_SIZE(VkPhysicalDeviceMemoryProperties, 520);

typedef struct { uint32_t width, height, depth; } VkExtent3D;
typedef struct { uint32_t queueFlags, queueCount, timestampValidBits;
    VkExtent3D minImageTransferGranularity; } VkQueueFamilyProperties;
VKMINI_ASSERT_SIZE(VkQueueFamilyProperties, 24);

typedef struct { char extensionName[VK_MAX_EXTENSION_NAME_SIZE];
    uint32_t specVersion; } VkExtensionProperties;
VKMINI_ASSERT_SIZE(VkExtensionProperties, 260);

typedef struct { uint32_t sType; const void *pNext; VkFlags flags;
    uint32_t queueFamilyIndex; uint32_t queueCount;
    const float *pQueuePriorities; } VkDeviceQueueCreateInfo;
VKMINI_ASSERT_SIZE(VkDeviceQueueCreateInfo, 40);

typedef struct { uint32_t sType; const void *pNext; VkFlags flags;
    uint32_t queueCreateInfoCount; const VkDeviceQueueCreateInfo *pQueueCreateInfos;
    uint32_t enabledLayerCount; const char *const *ppEnabledLayerNames;
    uint32_t enabledExtensionCount; const char *const *ppEnabledExtensionNames;
    const void *pEnabledFeatures; } VkDeviceCreateInfo;
VKMINI_ASSERT_SIZE(VkDeviceCreateInfo, 72);

typedef struct { uint32_t sType; const void *pNext; VkFlags flags;
    VkDeviceSize size; VkFlags usage; uint32_t sharingMode;
    uint32_t queueFamilyIndexCount; const uint32_t *pQueueFamilyIndices;
} VkBufferCreateInfo;
VKMINI_ASSERT_SIZE(VkBufferCreateInfo, 56);

typedef struct { VkDeviceSize size; VkDeviceSize alignment;
    uint32_t memoryTypeBits; } VkMemoryRequirements;
VKMINI_ASSERT_SIZE(VkMemoryRequirements, 24);

typedef struct { uint32_t sType; const void *pNext; VkDeviceSize allocationSize;
    uint32_t memoryTypeIndex; } VkMemoryAllocateInfo;
VKMINI_ASSERT_SIZE(VkMemoryAllocateInfo, 32);

typedef struct { uint32_t binding, descriptorType, descriptorCount, stageFlags;
    const VkSampler *pImmutableSamplers; } VkDescriptorSetLayoutBinding;
VKMINI_ASSERT_SIZE(VkDescriptorSetLayoutBinding, 24);

typedef struct { uint32_t sType; const void *pNext; VkFlags flags;
    uint32_t bindingCount; const VkDescriptorSetLayoutBinding *pBindings;
} VkDescriptorSetLayoutCreateInfo;
VKMINI_ASSERT_SIZE(VkDescriptorSetLayoutCreateInfo, 32);

typedef struct { uint32_t stageFlags, offset, size; } VkPushConstantRange;
VKMINI_ASSERT_SIZE(VkPushConstantRange, 12);

typedef struct { uint32_t sType; const void *pNext; VkFlags flags;
    uint32_t setLayoutCount; const VkDescriptorSetLayout *pSetLayouts;
    uint32_t pushConstantRangeCount;
    const VkPushConstantRange *pPushConstantRanges; } VkPipelineLayoutCreateInfo;
VKMINI_ASSERT_SIZE(VkPipelineLayoutCreateInfo, 48);

typedef struct { uint32_t sType; const void *pNext; VkFlags flags;
    size_t codeSize; const uint32_t *pCode; } VkShaderModuleCreateInfo;
VKMINI_ASSERT_SIZE(VkShaderModuleCreateInfo, 40);

typedef struct { uint32_t sType; const void *pNext; VkFlags flags;
    uint32_t stage; VkShaderModule module; const char *pName;
    const void *pSpecializationInfo; } VkPipelineShaderStageCreateInfo;
VKMINI_ASSERT_SIZE(VkPipelineShaderStageCreateInfo, 48);

typedef struct { uint32_t sType; const void *pNext; VkFlags flags;
    VkPipelineShaderStageCreateInfo stage; VkPipelineLayout layout;
    VkPipeline basePipelineHandle; int32_t basePipelineIndex;
} VkComputePipelineCreateInfo;
VKMINI_ASSERT_SIZE(VkComputePipelineCreateInfo, 96);

typedef struct { uint32_t type; uint32_t descriptorCount; } VkDescriptorPoolSize;
typedef struct { uint32_t sType; const void *pNext; VkFlags flags;
    uint32_t maxSets; uint32_t poolSizeCount;
    const VkDescriptorPoolSize *pPoolSizes; } VkDescriptorPoolCreateInfo;
VKMINI_ASSERT_SIZE(VkDescriptorPoolCreateInfo, 40);

typedef struct { uint32_t sType; const void *pNext; VkDescriptorPool descriptorPool;
    uint32_t descriptorSetCount; const VkDescriptorSetLayout *pSetLayouts;
} VkDescriptorSetAllocateInfo;
VKMINI_ASSERT_SIZE(VkDescriptorSetAllocateInfo, 40);

typedef struct { VkBuffer buffer; VkDeviceSize offset; VkDeviceSize range;
} VkDescriptorBufferInfo;
VKMINI_ASSERT_SIZE(VkDescriptorBufferInfo, 24);

typedef struct { uint32_t sType; const void *pNext; VkDescriptorSet dstSet;
    uint32_t dstBinding, dstArrayElement, descriptorCount, descriptorType;
    const void *pImageInfo; const VkDescriptorBufferInfo *pBufferInfo;
    const void *pTexelBufferView; } VkWriteDescriptorSet;
VKMINI_ASSERT_SIZE(VkWriteDescriptorSet, 64);

typedef struct { uint32_t sType; const void *pNext; VkFlags flags;
    uint32_t queueFamilyIndex; } VkCommandPoolCreateInfo;
VKMINI_ASSERT_SIZE(VkCommandPoolCreateInfo, 24);

typedef struct { uint32_t sType; const void *pNext; VkCommandPool commandPool;
    uint32_t level; uint32_t commandBufferCount; } VkCommandBufferAllocateInfo;
VKMINI_ASSERT_SIZE(VkCommandBufferAllocateInfo, 32);

typedef struct { uint32_t sType; const void *pNext; VkFlags flags;
    const void *pInheritanceInfo; } VkCommandBufferBeginInfo;
VKMINI_ASSERT_SIZE(VkCommandBufferBeginInfo, 32);

typedef struct { uint32_t sType; const void *pNext;
    VkFlags srcAccessMask, dstAccessMask;
    uint32_t srcQueueFamilyIndex, dstQueueFamilyIndex;
    VkBuffer buffer; VkDeviceSize offset, size; } VkBufferMemoryBarrier;
VKMINI_ASSERT_SIZE(VkBufferMemoryBarrier, 56);

typedef struct { VkDeviceSize srcOffset, dstOffset, size; } VkBufferCopy;
VKMINI_ASSERT_SIZE(VkBufferCopy, 24);

/* Used to invalidate a host mapping before readback. The memory type this
 * driver exposes claims HOST_COHERENT, so this should be a no-op -- which is
 * exactly why it is worth issuing: if it changes what the CPU sees, the
 * coherency bit is wrong. */
typedef struct { uint32_t sType; const void *pNext; VkDeviceMemory memory;
    VkDeviceSize offset; VkDeviceSize size; } VkMappedMemoryRange;
VKMINI_ASSERT_SIZE(VkMappedMemoryRange, 40);

typedef struct { uint32_t sType; const void *pNext; VkFlags flags;
    uint32_t imageType, format; VkExtent3D extent;
    uint32_t mipLevels, arrayLayers, samples, tiling, usage, sharingMode,
    queueFamilyIndexCount; const uint32_t *pQueueFamilyIndices;
    uint32_t initialLayout; } VkImageCreateInfo;
VKMINI_ASSERT_SIZE(VkImageCreateInfo, 88);

typedef struct { VkFlags aspectMask; uint32_t mipLevel, baseArrayLayer,
    layerCount; } VkImageSubresourceLayers;
typedef struct { int32_t x, y, z; } VkOffset3D;

typedef struct { VkDeviceSize bufferOffset; uint32_t bufferRowLength,
    bufferImageHeight; VkImageSubresourceLayers imageSubresource;
    VkOffset3D imageOffset; VkExtent3D imageExtent; } VkBufferImageCopy;
VKMINI_ASSERT_SIZE(VkBufferImageCopy, 56);

typedef struct { uint32_t sType; const void *pNext;
    uint32_t waitSemaphoreCount; const VkSemaphore *pWaitSemaphores;
    const VkFlags *pWaitDstStageMask;
    uint32_t commandBufferCount; const VkCommandBuffer *pCommandBuffers;
    uint32_t signalSemaphoreCount; const VkSemaphore *pSignalSemaphores;
} VkSubmitInfo;
VKMINI_ASSERT_SIZE(VkSubmitInfo, 72);

typedef struct { uint32_t sType; const void *pNext; VkFlags flags;
} VkFenceCreateInfo;
VKMINI_ASSERT_SIZE(VkFenceCreateInfo, 24);

typedef struct { uint32_t sType; const void *pNext; VkFlags flags;
} VkSemaphoreCreateInfo;
VKMINI_ASSERT_SIZE(VkSemaphoreCreateInfo, 24);

/* ---- WSI / graphics ---------------------------------------------------- */
typedef struct { uint32_t width, height; } VkExtent2D;
typedef struct { int32_t x, y; } VkOffset2D;
typedef struct { VkOffset2D offset; VkExtent2D extent; } VkRect2D;
VKMINI_ASSERT_SIZE(VkRect2D, 16);

typedef struct { uint32_t sType; const void *pNext; VkFlags flags;
    void *hinstance; void *hwnd; } VkWin32SurfaceCreateInfoKHR;
VKMINI_ASSERT_SIZE(VkWin32SurfaceCreateInfoKHR, 40);

typedef struct { uint32_t minImageCount, maxImageCount;
    VkExtent2D currentExtent, minImageExtent, maxImageExtent;
    uint32_t maxImageArrayLayers, supportedTransforms, currentTransform,
             supportedCompositeAlpha, supportedUsageFlags;
} VkSurfaceCapabilitiesKHR;
VKMINI_ASSERT_SIZE(VkSurfaceCapabilitiesKHR, 52);

typedef struct { uint32_t format, colorSpace; } VkSurfaceFormatKHR;

typedef struct { uint32_t sType; const void *pNext; VkFlags flags;
    VkSurfaceKHR surface; uint32_t minImageCount, imageFormat, imageColorSpace;
    VkExtent2D imageExtent; uint32_t imageArrayLayers, imageUsage, imageSharingMode,
    queueFamilyIndexCount; const uint32_t *pQueueFamilyIndices;
    uint32_t preTransform, compositeAlpha, presentMode, clipped;
    VkSwapchainKHR oldSwapchain; } VkSwapchainCreateInfoKHR;
VKMINI_ASSERT_SIZE(VkSwapchainCreateInfoKHR, 104);

typedef struct { uint32_t r, g, b, a; } VkComponentMapping;
typedef struct { VkFlags aspectMask; uint32_t baseMipLevel, levelCount,
    baseArrayLayer, layerCount; } VkImageSubresourceRange;

typedef struct { uint32_t sType; const void *pNext;
    VkFlags srcAccessMask, dstAccessMask;
    uint32_t oldLayout, newLayout, srcQueueFamilyIndex, dstQueueFamilyIndex;
    VkImage image; VkImageSubresourceRange subresourceRange;
} VkImageMemoryBarrier;
VKMINI_ASSERT_SIZE(VkImageMemoryBarrier, 72);

typedef struct { uint32_t sType; const void *pNext; VkFlags flags;
    VkImage image; uint32_t viewType, format; VkComponentMapping components;
    VkImageSubresourceRange subresourceRange; } VkImageViewCreateInfo;
VKMINI_ASSERT_SIZE(VkImageViewCreateInfo, 80);

typedef struct { VkFlags flags; uint32_t format, samples, loadOp, storeOp,
    stencilLoadOp, stencilStoreOp, initialLayout, finalLayout;
} VkAttachmentDescription;
VKMINI_ASSERT_SIZE(VkAttachmentDescription, 36);

typedef struct { uint32_t attachment, layout; } VkAttachmentReference;

typedef struct { VkFlags flags; uint32_t pipelineBindPoint;
    uint32_t inputAttachmentCount; const VkAttachmentReference *pInputAttachments;
    uint32_t colorAttachmentCount; const VkAttachmentReference *pColorAttachments;
    const VkAttachmentReference *pResolveAttachments;
    const VkAttachmentReference *pDepthStencilAttachment;
    uint32_t preserveAttachmentCount; const uint32_t *pPreserveAttachments;
} VkSubpassDescription;
VKMINI_ASSERT_SIZE(VkSubpassDescription, 72);

typedef struct { uint32_t srcSubpass, dstSubpass; VkFlags srcStageMask,
    dstStageMask, srcAccessMask, dstAccessMask, dependencyFlags;
} VkSubpassDependency;
VKMINI_ASSERT_SIZE(VkSubpassDependency, 28);

typedef struct { uint32_t sType; const void *pNext; VkFlags flags;
    uint32_t attachmentCount; const VkAttachmentDescription *pAttachments;
    uint32_t subpassCount; const VkSubpassDescription *pSubpasses;
    uint32_t dependencyCount; const VkSubpassDependency *pDependencies;
} VkRenderPassCreateInfo;
VKMINI_ASSERT_SIZE(VkRenderPassCreateInfo, 64);

typedef struct { uint32_t sType; const void *pNext; VkFlags flags;
    VkRenderPass renderPass; uint32_t attachmentCount;
    const VkImageView *pAttachments; uint32_t width, height, layers;
} VkFramebufferCreateInfo;
VKMINI_ASSERT_SIZE(VkFramebufferCreateInfo, 64);

typedef union { float float32[4]; int32_t int32[4]; uint32_t uint32[4];
} VkClearColorValue;
typedef union { VkClearColorValue color; struct { float d; uint32_t s; } ds;
} VkClearValue;
VKMINI_ASSERT_SIZE(VkClearValue, 16);

typedef struct { uint32_t sType; const void *pNext; VkRenderPass renderPass;
    VkFramebuffer framebuffer; VkRect2D renderArea; uint32_t clearValueCount;
    const VkClearValue *pClearValues; } VkRenderPassBeginInfo;
VKMINI_ASSERT_SIZE(VkRenderPassBeginInfo, 64);

typedef struct { uint32_t sType; const void *pNext; VkFlags flags;
    uint32_t vertexBindingDescriptionCount; const void *pVertexBindingDescriptions;
    uint32_t vertexAttributeDescriptionCount; const void *pVertexAttributeDescriptions;
} VkPipelineVertexInputStateCreateInfo;
VKMINI_ASSERT_SIZE(VkPipelineVertexInputStateCreateInfo, 48);

typedef struct { uint32_t sType; const void *pNext; VkFlags flags;
    uint32_t topology; VkBool32 primitiveRestartEnable;
} VkPipelineInputAssemblyStateCreateInfo;
VKMINI_ASSERT_SIZE(VkPipelineInputAssemblyStateCreateInfo, 32);

typedef struct { float x, y, width, height, minDepth, maxDepth; } VkViewport;
VKMINI_ASSERT_SIZE(VkViewport, 24);

typedef struct { uint32_t sType; const void *pNext; VkFlags flags;
    uint32_t viewportCount; const VkViewport *pViewports;
    uint32_t scissorCount; const VkRect2D *pScissors;
} VkPipelineViewportStateCreateInfo;
VKMINI_ASSERT_SIZE(VkPipelineViewportStateCreateInfo, 48);

typedef struct { uint32_t sType; const void *pNext; VkFlags flags;
    VkBool32 depthClampEnable, rasterizerDiscardEnable;
    uint32_t polygonMode; VkFlags cullMode; uint32_t frontFace;
    VkBool32 depthBiasEnable; float depthBiasConstantFactor, depthBiasClamp,
    depthBiasSlopeFactor, lineWidth; } VkPipelineRasterizationStateCreateInfo;
VKMINI_ASSERT_SIZE(VkPipelineRasterizationStateCreateInfo, 64);

typedef struct { uint32_t sType; const void *pNext; VkFlags flags;
    uint32_t rasterizationSamples; VkBool32 sampleShadingEnable;
    float minSampleShading; const uint32_t *pSampleMask;
    VkBool32 alphaToCoverageEnable, alphaToOneEnable;
} VkPipelineMultisampleStateCreateInfo;
VKMINI_ASSERT_SIZE(VkPipelineMultisampleStateCreateInfo, 48);

typedef struct { VkBool32 blendEnable; uint32_t srcColorBlendFactor,
    dstColorBlendFactor, colorBlendOp, srcAlphaBlendFactor, dstAlphaBlendFactor,
    alphaBlendOp; VkFlags colorWriteMask; } VkPipelineColorBlendAttachmentState;
VKMINI_ASSERT_SIZE(VkPipelineColorBlendAttachmentState, 32);

typedef struct { uint32_t sType; const void *pNext; VkFlags flags;
    VkBool32 logicOpEnable; uint32_t logicOp; uint32_t attachmentCount;
    const VkPipelineColorBlendAttachmentState *pAttachments;
    float blendConstants[4]; } VkPipelineColorBlendStateCreateInfo;
VKMINI_ASSERT_SIZE(VkPipelineColorBlendStateCreateInfo, 56);

typedef struct { uint32_t sType; const void *pNext; VkFlags flags;
    uint32_t dynamicStateCount; const uint32_t *pDynamicStates;
} VkPipelineDynamicStateCreateInfo;
VKMINI_ASSERT_SIZE(VkPipelineDynamicStateCreateInfo, 32);

typedef struct { uint32_t sType; const void *pNext; VkFlags flags;
    uint32_t stageCount; const VkPipelineShaderStageCreateInfo *pStages;
    const VkPipelineVertexInputStateCreateInfo *pVertexInputState;
    const VkPipelineInputAssemblyStateCreateInfo *pInputAssemblyState;
    const void *pTessellationState;
    const VkPipelineViewportStateCreateInfo *pViewportState;
    const VkPipelineRasterizationStateCreateInfo *pRasterizationState;
    const VkPipelineMultisampleStateCreateInfo *pMultisampleState;
    const void *pDepthStencilState;
    const VkPipelineColorBlendStateCreateInfo *pColorBlendState;
    const VkPipelineDynamicStateCreateInfo *pDynamicState;
    VkPipelineLayout layout; VkRenderPass renderPass; uint32_t subpass;
    VkPipeline basePipelineHandle; int32_t basePipelineIndex;
} VkGraphicsPipelineCreateInfo;
VKMINI_ASSERT_SIZE(VkGraphicsPipelineCreateInfo, 144);

typedef struct { uint32_t sType; const void *pNext;
    uint32_t waitSemaphoreCount; const VkSemaphore *pWaitSemaphores;
    uint32_t swapchainCount; const VkSwapchainKHR *pSwapchains;
    const uint32_t *pImageIndices; VkResult *pResults; } VkPresentInfoKHR;
VKMINI_ASSERT_SIZE(VkPresentInfoKHR, 64);

/* ---- entry points ------------------------------------------------------ */
typedef void (*PFN_vkVoidFunction)(void);
typedef PFN_vkVoidFunction (__stdcall *PFN_vkGetInstanceProcAddr)(VkInstance, const char *);
typedef VkResult (__stdcall *PFN_vkCreateInstance)(const VkInstanceCreateInfo *, const void *, VkInstance *);
typedef void (__stdcall *PFN_vkDestroyInstance)(VkInstance, const void *);
typedef VkResult (__stdcall *PFN_vkEnumerateInstanceExtensionProperties)(const char *, uint32_t *, VkExtensionProperties *);
typedef VkResult (__stdcall *PFN_vkEnumeratePhysicalDevices)(VkInstance, uint32_t *, VkPhysicalDevice *);
typedef void (__stdcall *PFN_vkGetPhysicalDeviceProperties)(VkPhysicalDevice, VkPhysicalDeviceProperties_local *);
typedef void (__stdcall *PFN_vkGetPhysicalDeviceMemoryProperties)(VkPhysicalDevice, VkPhysicalDeviceMemoryProperties *);
typedef void (__stdcall *PFN_vkGetPhysicalDeviceQueueFamilyProperties)(VkPhysicalDevice, uint32_t *, VkQueueFamilyProperties *);
typedef VkResult (__stdcall *PFN_vkEnumerateDeviceExtensionProperties)(VkPhysicalDevice, const char *, uint32_t *, VkExtensionProperties *);
typedef VkResult (__stdcall *PFN_vkCreateDevice)(VkPhysicalDevice, const VkDeviceCreateInfo *, const void *, VkDevice *);
typedef void (__stdcall *PFN_vkDestroyDevice)(VkDevice, const void *);
typedef void (__stdcall *PFN_vkGetDeviceQueue)(VkDevice, uint32_t, uint32_t, VkQueue *);
typedef VkResult (__stdcall *PFN_vkDeviceWaitIdle)(VkDevice);

typedef VkResult (__stdcall *PFN_vkCreateBuffer)(VkDevice, const VkBufferCreateInfo *, const void *, VkBuffer *);
typedef void (__stdcall *PFN_vkDestroyBuffer)(VkDevice, VkBuffer, const void *);
typedef void (__stdcall *PFN_vkGetBufferMemoryRequirements)(VkDevice, VkBuffer, VkMemoryRequirements *);
typedef VkResult (__stdcall *PFN_vkAllocateMemory)(VkDevice, const VkMemoryAllocateInfo *, const void *, VkDeviceMemory *);
typedef void (__stdcall *PFN_vkFreeMemory)(VkDevice, VkDeviceMemory, const void *);
typedef VkResult (__stdcall *PFN_vkBindBufferMemory)(VkDevice, VkBuffer, VkDeviceMemory, VkDeviceSize);
typedef VkResult (__stdcall *PFN_vkMapMemory)(VkDevice, VkDeviceMemory, VkDeviceSize, VkDeviceSize, VkFlags, void **);
typedef void (__stdcall *PFN_vkUnmapMemory)(VkDevice, VkDeviceMemory);

typedef VkResult (__stdcall *PFN_vkCreateShaderModule)(VkDevice, const VkShaderModuleCreateInfo *, const void *, VkShaderModule *);
typedef void (__stdcall *PFN_vkDestroyShaderModule)(VkDevice, VkShaderModule, const void *);
typedef VkResult (__stdcall *PFN_vkCreateDescriptorSetLayout)(VkDevice, const VkDescriptorSetLayoutCreateInfo *, const void *, VkDescriptorSetLayout *);
typedef VkResult (__stdcall *PFN_vkCreatePipelineLayout)(VkDevice, const VkPipelineLayoutCreateInfo *, const void *, VkPipelineLayout *);
typedef VkResult (__stdcall *PFN_vkCreateComputePipelines)(VkDevice, VkPipelineCache, uint32_t, const VkComputePipelineCreateInfo *, const void *, VkPipeline *);
typedef VkResult (__stdcall *PFN_vkCreateGraphicsPipelines)(VkDevice, VkPipelineCache, uint32_t, const VkGraphicsPipelineCreateInfo *, const void *, VkPipeline *);
typedef void (__stdcall *PFN_vkDestroyPipeline)(VkDevice, VkPipeline, const void *);
typedef VkResult (__stdcall *PFN_vkCreateDescriptorPool)(VkDevice, const VkDescriptorPoolCreateInfo *, const void *, VkDescriptorPool *);
typedef VkResult (__stdcall *PFN_vkAllocateDescriptorSets)(VkDevice, const VkDescriptorSetAllocateInfo *, VkDescriptorSet *);
typedef void (__stdcall *PFN_vkUpdateDescriptorSets)(VkDevice, uint32_t, const VkWriteDescriptorSet *, uint32_t, const void *);

typedef VkResult (__stdcall *PFN_vkCreateCommandPool)(VkDevice, const VkCommandPoolCreateInfo *, const void *, VkCommandPool *);
typedef void (__stdcall *PFN_vkDestroyCommandPool)(VkDevice, VkCommandPool, const void *);
typedef VkResult (__stdcall *PFN_vkAllocateCommandBuffers)(VkDevice, const VkCommandBufferAllocateInfo *, VkCommandBuffer *);
typedef VkResult (__stdcall *PFN_vkBeginCommandBuffer)(VkCommandBuffer, const VkCommandBufferBeginInfo *);
typedef VkResult (__stdcall *PFN_vkEndCommandBuffer)(VkCommandBuffer);
typedef VkResult (__stdcall *PFN_vkResetCommandBuffer)(VkCommandBuffer, VkFlags);
typedef void (__stdcall *PFN_vkCmdBindPipeline)(VkCommandBuffer, uint32_t, VkPipeline);
typedef void (__stdcall *PFN_vkCmdBindDescriptorSets)(VkCommandBuffer, uint32_t, VkPipelineLayout, uint32_t, uint32_t, const VkDescriptorSet *, uint32_t, const uint32_t *);
typedef void (__stdcall *PFN_vkCmdPushConstants)(VkCommandBuffer, VkPipelineLayout, VkFlags, uint32_t, uint32_t, const void *);
typedef void (__stdcall *PFN_vkCmdDispatch)(VkCommandBuffer, uint32_t, uint32_t, uint32_t);
typedef void (__stdcall *PFN_vkCmdCopyBuffer)(VkCommandBuffer, VkBuffer, VkBuffer, uint32_t, const VkBufferCopy *);
typedef void (__stdcall *PFN_vkCmdFillBuffer)(VkCommandBuffer, VkBuffer, VkDeviceSize, VkDeviceSize, uint32_t);
typedef VkResult (__stdcall *PFN_vkInvalidateMappedMemoryRanges)(VkDevice, uint32_t, const VkMappedMemoryRange *);
typedef void (__stdcall *PFN_vkCmdPipelineBarrier)(VkCommandBuffer, VkFlags, VkFlags, VkFlags, uint32_t, const void *, uint32_t, const VkBufferMemoryBarrier *, uint32_t, const void *);
typedef void (__stdcall *PFN_vkCmdBeginRenderPass)(VkCommandBuffer, const VkRenderPassBeginInfo *, uint32_t);
typedef void (__stdcall *PFN_vkCmdEndRenderPass)(VkCommandBuffer);
typedef void (__stdcall *PFN_vkCmdSetViewport)(VkCommandBuffer, uint32_t, uint32_t, const VkViewport *);
typedef void (__stdcall *PFN_vkCmdSetScissor)(VkCommandBuffer, uint32_t, uint32_t, const VkRect2D *);
typedef void (__stdcall *PFN_vkCmdDraw)(VkCommandBuffer, uint32_t, uint32_t, uint32_t, uint32_t);

typedef VkResult (__stdcall *PFN_vkCreateFence)(VkDevice, const VkFenceCreateInfo *, const void *, VkFence *);
typedef void (__stdcall *PFN_vkDestroyFence)(VkDevice, VkFence, const void *);
typedef VkResult (__stdcall *PFN_vkWaitForFences)(VkDevice, uint32_t, const VkFence *, VkBool32, uint64_t);
typedef VkResult (__stdcall *PFN_vkResetFences)(VkDevice, uint32_t, const VkFence *);
typedef VkResult (__stdcall *PFN_vkCreateSemaphore)(VkDevice, const VkSemaphoreCreateInfo *, const void *, VkSemaphore *);
typedef void (__stdcall *PFN_vkDestroySemaphore)(VkDevice, VkSemaphore, const void *);
typedef VkResult (__stdcall *PFN_vkQueueSubmit)(VkQueue, uint32_t, const VkSubmitInfo *, VkFence);
typedef VkResult (__stdcall *PFN_vkQueueWaitIdle)(VkQueue);

typedef VkResult (__stdcall *PFN_vkCreateWin32SurfaceKHR)(VkInstance, const VkWin32SurfaceCreateInfoKHR *, const void *, VkSurfaceKHR *);
typedef void (__stdcall *PFN_vkDestroySurfaceKHR)(VkInstance, VkSurfaceKHR, const void *);
typedef VkResult (__stdcall *PFN_vkGetPhysicalDeviceSurfaceSupportKHR)(VkPhysicalDevice, uint32_t, VkSurfaceKHR, VkBool32 *);
typedef VkResult (__stdcall *PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR)(VkPhysicalDevice, VkSurfaceKHR, VkSurfaceCapabilitiesKHR *);
typedef VkResult (__stdcall *PFN_vkGetPhysicalDeviceSurfaceFormatsKHR)(VkPhysicalDevice, VkSurfaceKHR, uint32_t *, VkSurfaceFormatKHR *);
typedef VkResult (__stdcall *PFN_vkGetPhysicalDeviceSurfacePresentModesKHR)(VkPhysicalDevice, VkSurfaceKHR, uint32_t *, uint32_t *);
typedef VkResult (__stdcall *PFN_vkCreateSwapchainKHR)(VkDevice, const VkSwapchainCreateInfoKHR *, const void *, VkSwapchainKHR *);
typedef void (__stdcall *PFN_vkDestroySwapchainKHR)(VkDevice, VkSwapchainKHR, const void *);
typedef VkResult (__stdcall *PFN_vkGetSwapchainImagesKHR)(VkDevice, VkSwapchainKHR, uint32_t *, VkImage *);
typedef VkResult (__stdcall *PFN_vkAcquireNextImageKHR)(VkDevice, VkSwapchainKHR, uint64_t, VkSemaphore, VkFence, uint32_t *);
typedef VkResult (__stdcall *PFN_vkQueuePresentKHR)(VkQueue, const VkPresentInfoKHR *);
typedef VkResult (__stdcall *PFN_vkCreateImage)(VkDevice, const VkImageCreateInfo *, const void *, VkImage *);
typedef void (__stdcall *PFN_vkDestroyImage)(VkDevice, VkImage, const void *);
typedef void (__stdcall *PFN_vkGetImageMemoryRequirements)(VkDevice, VkImage, VkMemoryRequirements *);
typedef VkResult (__stdcall *PFN_vkBindImageMemory)(VkDevice, VkImage, VkDeviceMemory, VkDeviceSize);
typedef void (__stdcall *PFN_vkCmdCopyImageToBuffer)(VkCommandBuffer, VkImage, uint32_t, VkBuffer, uint32_t, const VkBufferImageCopy *);
typedef void (__stdcall *PFN_vkCmdClearColorImage)(VkCommandBuffer, VkImage, uint32_t, const VkClearColorValue *, uint32_t, const VkImageSubresourceRange *);
typedef VkResult (__stdcall *PFN_vkCreateImageView)(VkDevice, const VkImageViewCreateInfo *, const void *, VkImageView *);
typedef void (__stdcall *PFN_vkDestroyImageView)(VkDevice, VkImageView, const void *);
typedef VkResult (__stdcall *PFN_vkCreateRenderPass)(VkDevice, const VkRenderPassCreateInfo *, const void *, VkRenderPass *);
typedef void (__stdcall *PFN_vkDestroyRenderPass)(VkDevice, VkRenderPass, const void *);
typedef VkResult (__stdcall *PFN_vkCreateFramebuffer)(VkDevice, const VkFramebufferCreateInfo *, const void *, VkFramebuffer *);
typedef void (__stdcall *PFN_vkDestroyFramebuffer)(VkDevice, VkFramebuffer, const void *);

/* Human-readable VkResult for the values a bringup probe actually meets. */
static const char *vkres(VkResult r)
{
    switch (r) {
    case 0: return "VK_SUCCESS";
    case 1: return "VK_NOT_READY";
    case 2: return "VK_TIMEOUT";
    case 3: return "VK_EVENT_SET";
    case 4: return "VK_EVENT_RESET";
    case 5: return "VK_INCOMPLETE";
    case -1: return "VK_ERROR_OUT_OF_HOST_MEMORY";
    case -2: return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
    case -3: return "VK_ERROR_INITIALIZATION_FAILED";
    case -4: return "VK_ERROR_DEVICE_LOST";
    case -5: return "VK_ERROR_MEMORY_MAP_FAILED";
    case -6: return "VK_ERROR_LAYER_NOT_PRESENT";
    case -7: return "VK_ERROR_EXTENSION_NOT_PRESENT";
    case -8: return "VK_ERROR_FEATURE_NOT_PRESENT";
    case -9: return "VK_ERROR_INCOMPATIBLE_DRIVER";
    case -10: return "VK_ERROR_TOO_MANY_OBJECTS";
    case -11: return "VK_ERROR_FORMAT_NOT_SUPPORTED";
    case -12: return "VK_ERROR_FRAGMENTED_POOL";
    case -13: return "VK_ERROR_UNKNOWN";
    case -1000069000: return "VK_ERROR_OUT_OF_POOL_MEMORY";
    case -1000000000: return "VK_ERROR_SURFACE_LOST_KHR";
    case -1000000001: return "VK_ERROR_NATIVE_WINDOW_IN_USE_KHR";
    case 1000001003: return "VK_SUBOPTIMAL_KHR";
    case -1000001004: return "VK_ERROR_OUT_OF_DATE_KHR";
    case -1000003001: return "VK_ERROR_INCOMPATIBLE_DISPLAY_KHR";
    case -1000011001: return "VK_ERROR_VALIDATION_FAILED_EXT";
    default: return "VK_ERROR_<unmapped>";
    }
}

#endif /* VKMINI_H */
