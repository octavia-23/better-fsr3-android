// Copyright  © 2023 Advanced Micro Devices, Inc.
// Copyright  © 2024-2026 Arm Limited.
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in all
// copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.

#include <host/ffxm_interface.h>
#include <host/ffxm_fsr2.h>
#include <host/ffxm_fsr3upscaler.h>
#include <host/ffxm_util.h>
#include <host/ffxm_assert.h>
#include <host/backends/vk/ffxm_vk.h>
#include <ffxm_shader_blobs.h>
#include <string.h>
#include <math.h>
#include <array>
#include <algorithm>
#include <mutex>
#include <unordered_map>
#include <vector>
#include <ffxm_hash.h>
#include <wchar.h>

#if defined(__ANDROID__)
#include <android/log.h>
#define FFXM_VK_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "ArmASR_VK", __VA_ARGS__)
#else
#define FFXM_VK_LOGE(...) do {} while (0)
#endif

namespace arm
{

// Reflection names and pipeline names handled by this backend are always ASCII.
// Widening/narrowing them byte-wise is exact for that input and keeps the
// backend free of <codecvt> (deprecated in C++17, removed in C++26) and of
// the MSVC-only Annex-K string conversions. It also sidesteps the
// wchar_t size difference between Windows (2 bytes) and Android/Linux (4).
template <size_t N>
static void ffxmWidenAscii(wchar_t (&dst)[N], const char* src)
{
    size_t i = 0;
    if (src) {
        for (; i < N - 1 && src[i] != '\0'; ++i)
            dst[i] = static_cast<wchar_t>(static_cast<unsigned char>(src[i]));
    }
    dst[i] = L'\0';
}

template <size_t N>
static void ffxmNarrowAscii(char (&dst)[N], const wchar_t* src)
{
    size_t i = 0;
    if (src) {
        for (; i < N - 1 && src[i] != L'\0'; ++i)
            dst[i] = (src[i] > 0 && src[i] < 128) ? static_cast<char>(src[i]) : '?';
    }
    dst[i] = '\0';
}


// prototypes for functions in the interface
FfxmUInt32              GetSDKVersionVK(FfxmInterface* backendInterface);
FfxmErrorCode           CreateBackendContextVK(FfxmInterface* backendInterface, FfxmUInt32* effectContextId);
FfxmErrorCode           GetDeviceCapabilitiesVK(FfxmInterface* backendInterface, FfxmDeviceCapabilities* deviceCapabilities);
FfxmErrorCode           DestroyBackendContextVK(FfxmInterface* backendInterface, FfxmUInt32 effectContextId);
FfxmErrorCode           CreateResourceVK(FfxmInterface* backendInterface, const FfxmCreateResourceDescription* desc, FfxmUInt32 effectContextId, FfxmResourceInternal* outTexture);
FfxmErrorCode           DestroyResourceVK(FfxmInterface* backendInterface, FfxmResourceInternal resource);
FfxmErrorCode           RegisterResourceVK(FfxmInterface* backendInterface, const FfxmResource* inResource, FfxmUInt32 effectContextId, FfxmResourceInternal* outResourceInternal);
FfxmResource            GetResourceVK(FfxmInterface* backendInterface, FfxmResourceInternal resource);
FfxmErrorCode           UnregisterResourcesVK(FfxmInterface* backendInterface, FfxmCommandList commandList, FfxmUInt32 effectContextId);
FfxmResourceDescription GetResourceDescriptionVK(FfxmInterface* backendInterface, FfxmResourceInternal resource);
FfxmErrorCode		   CreateComputePipelineVK(FfxmInterface* backendInterface, FfxmEffect effect, FfxmPass passId, FfxmShaderQuality qualityPreset, FfxmUInt32 permutationOptions, const FfxmPipelineDescription* desc, FfxmUInt32 effectContextId, FfxmPipelineState* outPass);
FfxmErrorCode		   CreateGraphicsPipelineVK(FfxmInterface* backendInterface, FfxmEffect effect, FfxmPass passId, FfxmShaderQuality qualityPreset, FfxmUInt32 permutationOptions, const FfxmPipelineDescription* desc, FfxmUInt32 effectContextId, FfxmPipelineState* outPass);
FfxmErrorCode           DestroyPipelineVK(FfxmInterface* backendInterface, FfxmPipelineState* pipeline, FfxmUInt32 effectContextId);
FfxmErrorCode           ScheduleGpuJobVK(FfxmInterface* backendInterface, const FfxmGpuJobDescription* job);
FFXM_API FfxmErrorCode  ExecuteGpuJobsVK(FfxmInterface* backendInterface, FfxmCommandList commandList);

// Thread-safe per-device context registry (unordered_map guarantees pointer stability for values).
static std::mutex s_BackendMutex;
static std::unordered_map<VkDevice, VkDeviceContext> s_DeviceContexts;
static VkDeviceContext s_NullDeviceContext = { VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE };

static constexpr VkDeviceSize FFXM_VK_ALIASING_HEAP_MIN_SIZE = 16ull * 1024ull * 1024ull; // 16 MiB

struct DynamicViewKey {
    VkImage            image;
    VkImageViewType    viewType;
    VkFormat           format;
    VkImageAspectFlags aspectMask;
    uint32_t           baseMipLevel;
    uint32_t           levelCount;
    uint32_t           baseArrayLayer;
    uint32_t           layerCount;
    VkImageUsageFlags  usageFlags;

    bool operator==(const DynamicViewKey& o) const noexcept
    {
        return image == o.image &&
               viewType == o.viewType &&
               format == o.format &&
               aspectMask == o.aspectMask &&
               baseMipLevel == o.baseMipLevel &&
               levelCount == o.levelCount &&
               baseArrayLayer == o.baseArrayLayer &&
               layerCount == o.layerCount &&
               usageFlags == o.usageFlags;
    }
};

struct DynamicViewKeyHash {
    size_t operator()(const DynamicViewKey& k) const noexcept
    {
        auto hashCombine = [](size_t& seed, uint64_t v) {
            seed ^= std::hash<uint64_t>{}(v) + 0x9e3779b97f4a7c15ull + (seed << 6) + (seed >> 2);
        };
        size_t h = 0;
        hashCombine(h, (uint64_t)(uintptr_t)k.image);
        hashCombine(h, (uint64_t)k.viewType);
        hashCombine(h, (uint64_t)k.format);
        hashCombine(h, (uint64_t)k.aspectMask);
        hashCombine(h, ((uint64_t)k.baseMipLevel << 32) | k.levelCount);
        hashCombine(h, ((uint64_t)k.baseArrayLayer << 32) | k.layerCount);
        hashCombine(h, (uint64_t)k.usageFlags);
        return h;
    }
};

struct DynamicViewCacheEntry {
    VkImageView imageView = VK_NULL_HANDLE;
    bool        committed = false;
};

struct AliasingFreeRange {
    VkDeviceSize offset;
    VkDeviceSize size;
};

struct AliasingHeap {
    VkDeviceMemory                 memory = VK_NULL_HANDLE;
    VkDeviceSize                   size = 0;
    uint32_t                       memoryTypeIndex = UINT32_MAX;
    VkMemoryPropertyFlags          memoryProperties = 0;
    std::vector<AliasingFreeRange> freeRanges;
};

struct BackendExtras_VK {
    std::mutex mutex;
    std::vector<AliasingHeap> aliasingHeaps;
    std::unordered_map<DynamicViewKey, DynamicViewCacheEntry, DynamicViewKeyHash> imageViewCache;
    std::vector<DynamicViewKey> pendingDynamicViews;
};

#define MAX_DESCRIPTOR_SET_LAYOUTS      (32)
#define MAX_DESCRIPTOR_SETS             (2)
#define MAX_RENDER_PASS_COUNT           (FFXM_MAX_QUEUED_FRAMES)
#define MAX_IMAGE_VIEW_COUNT            (FFXM_MAX_QUEUED_FRAMES*4)
#define MAX_FRAME_BUFFER_COUNT          (FFXM_MAX_QUEUED_FRAMES)
#define MAX_GRAPHICS_PIPELINE_COUNT     (FFXM_MAX_QUEUED_FRAMES)

// Redefine offsets for compilation purposes
#define BINDING_SHIFT(name, shift)                       \
constexpr FfxmUInt32 name##_BINDING_SHIFT     = shift; \
constexpr wchar_t* name##_BINDING_SHIFT_STR = L#shift;

// put it there for now
// BINDING_SHIFT(TEXTURE, 0);
// BINDING_SHIFT(SAMPLER, 1000);
// BINDING_SHIFT(UNORDERED_ACCESS_VIEW, 2000);
// BINDING_SHIFT(CONSTANT_BUFFER, 3000);

// To track parallel effect context usage
static FfxmUInt32 s_BackendRefCount = 0;
static FfxmUInt32 s_MaxEffectContexts = 0;

typedef struct ObjectBase_VK {
    uint64_t hash;
	FfxmUInt32 visitedFlag;
} ObjectBase_VK;

typedef struct GraphicPipeline_VK : ObjectBase_VK {
    VkPipeline handle;
} GraphicPipeline_VK;

typedef struct FrameBuffer_VK : ObjectBase_VK {
    VkFramebuffer handle;
} FrameBuffer_VK;

typedef struct ImageView_VK : ObjectBase_VK {
    VkImageView handle;
} ImageView_VK;

typedef struct RenderPass_VK : ObjectBase_VK {
    VkRenderPass handle;
} RenderPass_VK;

typedef struct BackendContext_VK {

    // store for resources and resourceViews
    typedef struct Resource
    {
#ifdef _DEBUG
        char                    resourceName[64] = {};
#endif
        union {
            VkImage             imageResource;
            VkBuffer            bufferResource;
        };

        FfxmResourceDescription  resourceDescription;
        FfxmResourceStates       initialState;
        FfxmResourceStates       currentState;
        FfxmResourceStates       committedState;
        int32_t                 srvViewIndex;
        int32_t                 uavViewIndex;
        FfxmUInt32                uavViewCount;

        VkDeviceMemory          deviceMemory;
        VkDeviceSize            memoryOffset;
        VkDeviceSize            memorySize;
        int32_t                 aliasingHeapIndex;
        VkMemoryPropertyFlags   memoryProperties;

        bool                    undefined;
        bool                    committedUndefined;
        bool                    dynamic;

    } Resource;

    typedef struct UniformBuffer
    {
        VkBuffer bufferResource;
        uint8_t* pData;
    } UniformBuffer;

    typedef struct PipelineLayout {

        VkSampler               samplers[FFXM_MAX_SAMPLERS];
        VkDescriptorSetLayout   descriptorSetLayout[MAX_DESCRIPTOR_SETS];
        VkDescriptorSet         descriptorSets[FFXM_MAX_QUEUED_FRAMES][MAX_DESCRIPTOR_SETS];
        FfxmUInt32                descriptorSetIndex;
        FfxmUInt32                committedDescriptorSetIndex;
        VkPipelineLayout        pipelineLayout;
        bool                    usesPushDescriptors;

        // Only used by graphics pipeline
        VkShaderModule          fragShaderModule;
        VkShaderModule          vertShaderModule;

        RenderPass_VK           renderPass[MAX_RENDER_PASS_COUNT];
        FfxmUInt32                renderPassIndex;

        ImageView_VK            imageView[MAX_IMAGE_VIEW_COUNT];
        FfxmUInt32                imageViewIndex;

        FrameBuffer_VK          frameBuffer[MAX_FRAME_BUFFER_COUNT];
        FfxmUInt32                frameBufferIndex;

        GraphicPipeline_VK      graphicsPipeline[MAX_GRAPHICS_PIPELINE_COUNT];
        FfxmUInt32                graphicsPipelineIndex;

        wchar_t                 name[64];
        FfxmUInt32               effectContextId;
        FfxmEffect              effect;
        FfxmPass                pass;
    } PipelineLayout;

    typedef struct VKFunctionTable
    {
        PFN_vkGetDeviceProcAddr             vkGetDeviceProcAddr = 0;
        PFN_vkSetDebugUtilsObjectNameEXT    vkSetDebugUtilsObjectNameEXT = 0;
        PFN_vkCreateDescriptorPool          vkCreateDescriptorPool = 0;
        PFN_vkCreateSampler                 vkCreateSampler = 0;
        PFN_vkCreateDescriptorSetLayout     vkCreateDescriptorSetLayout = 0;
        PFN_vkCreateBuffer                  vkCreateBuffer = 0;
        PFN_vkCreateImage                   vkCreateImage = 0;
        PFN_vkCreateImageView               vkCreateImageView = 0;
        PFN_vkCreateShaderModule            vkCreateShaderModule = 0;
        PFN_vkCreatePipelineLayout          vkCreatePipelineLayout = 0;
        PFN_vkCreateComputePipelines        vkCreateComputePipelines = 0;
        PFN_vkCreateGraphicsPipelines       vkCreateGraphicsPipelines = 0;
        PFN_vkCreateRenderPass              vkCreateRenderPass = 0;
        PFN_vkCreateFramebuffer             vkCreateFramebuffer = 0;
        PFN_vkDestroyPipelineLayout         vkDestroyPipelineLayout = 0;
        PFN_vkDestroyPipeline               vkDestroyPipeline = 0;
        PFN_vkDestroyRenderPass             vkDestroyRenderPass = 0;
        PFN_vkDestroyFramebuffer            vkDestroyFramebuffer = 0;
        PFN_vkDestroyImage                  vkDestroyImage = 0;
        PFN_vkDestroyImageView              vkDestroyImageView = 0;
        PFN_vkDestroyBuffer                 vkDestroyBuffer = 0;
        PFN_vkDestroyDescriptorSetLayout    vkDestroyDescriptorSetLayout = 0;
        PFN_vkDestroyDescriptorPool         vkDestroyDescriptorPool = 0;
        PFN_vkDestroySampler                vkDestroySampler = 0;
        PFN_vkDestroyShaderModule           vkDestroyShaderModule = 0;
        PFN_vkGetBufferMemoryRequirements   vkGetBufferMemoryRequirements = 0;
        PFN_vkGetImageMemoryRequirements    vkGetImageMemoryRequirements = 0;
        PFN_vkAllocateDescriptorSets        vkAllocateDescriptorSets = 0;
        PFN_vkAllocateMemory                vkAllocateMemory = 0;
        PFN_vkFreeMemory                    vkFreeMemory = 0;
        PFN_vkMapMemory                     vkMapMemory = 0;
        PFN_vkUnmapMemory                   vkUnmapMemory = 0;
        PFN_vkBindBufferMemory              vkBindBufferMemory = 0;
        PFN_vkBindImageMemory               vkBindImageMemory = 0;
        PFN_vkUpdateDescriptorSets          vkUpdateDescriptorSets = 0;
        PFN_vkFlushMappedMemoryRanges       vkFlushMappedMemoryRanges = 0;
        PFN_vkCmdPipelineBarrier            vkCmdPipelineBarrier = 0;
        PFN_vkCmdBindPipeline               vkCmdBindPipeline = 0;
        PFN_vkCmdBindDescriptorSets         vkCmdBindDescriptorSets = 0;
        PFN_vkCmdDispatch                   vkCmdDispatch = 0;
        PFN_vkCmdDispatchIndirect           vkCmdDispatchIndirect = 0;
        PFN_vkCmdCopyBuffer                 vkCmdCopyBuffer = 0;
        PFN_vkCmdCopyImage                  vkCmdCopyImage = 0;
        PFN_vkCmdCopyBufferToImage          vkCmdCopyBufferToImage = 0;
        PFN_vkCmdClearColorImage            vkCmdClearColorImage = 0;
        PFN_vkCmdFillBuffer                 vkCmdFillBuffer = 0;
        PFN_vkCmdBeginRenderPass            vkCmdBeginRenderPass = 0;
        PFN_vkCmdEndRenderPass              vkCmdEndRenderPass = 0;
        PFN_vkCmdDraw                       vkCmdDraw = 0;
        PFN_vkCmdWriteTimestamp             vkCmdWriteTimestamp = 0;
#if defined(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME)
        PFN_vkCmdPushDescriptorSetKHR       vkCmdPushDescriptorSetKHR = 0;
#endif
    } VkFunctionTable;

    VkDevice                device = nullptr;
    VkPhysicalDevice        physicalDevice = nullptr;
    bool                    computeQuadSupported = false;
    bool                    pushDescriptorSupported = false;
    uint32_t                maxPushDescriptors = 0;
    bool                    qcomImageProcessingSupported = false;
    bool                    qcomImageProcessing2Supported = false;
    VkFunctionTable         vkFunctionTable = {};

    FfxmGpuJobDescription*   pGpuJobs;
    FfxmUInt32                gpuJobCount = 0;

    typedef struct VkResourceView {
        VkImageView imageView;
    } VkResourceView;
    VkResourceView*         pResourceViews;

    VkDeviceMemory          ringBufferMemory = VK_NULL_HANDLE;
    VkMemoryPropertyFlags   ringBufferMemoryProperties = 0;
    UniformBuffer*          pRingBuffer;
    FfxmUInt32                ringBufferBase = 0;

    PipelineLayout*         pPipelineLayouts;

    VkDescriptorPool        descriptorPool;

    VkImageMemoryBarrier    imageMemoryBarriers[FFXM_MAX_BARRIERS] = {};
    VkBufferMemoryBarrier   bufferMemoryBarriers[FFXM_MAX_BARRIERS] = {};
    FfxmUInt32               scheduledImageBarrierCount = 0;
    FfxmUInt32               scheduledBufferBarrierCount = 0;
    VkPipelineStageFlags    srcStageMask = 0;
    VkPipelineStageFlags    dstStageMask = 0;

    typedef struct alignas(32) EffectContext {

        // Resource allocation
        FfxmUInt32              nextStaticResource;
        FfxmUInt32              nextDynamicResource;

        // UAV offsets
        FfxmUInt32              nextStaticResourceView;
        FfxmUInt32              nextDynamicResourceView[FFXM_MAX_QUEUED_FRAMES];
        FfxmUInt32              dispatchStartDynamicResourceView;

        // Pipeline layout
		FfxmUInt32			   nextPipelineLayout;

        // the frame index for the context
        FfxmUInt32              frameIndex;

        // Usage
        bool                  active;

        bool                  isEndOfUpscaler;
        bool                  executionSucceeded;
    } EffectContext;

    Resource*               pResources;
    EffectContext*          pEffectContexts;

    FfxmUInt32               numDeviceExtensions = 0;
    VkExtensionProperties*  extensionProperties = nullptr;

    FfxmVkProfilingDescription profilingDesc = {};

    VkPipelineCache         pipelineCache = VK_NULL_HANDLE;
    VkDeviceSize            nonCoherentAtomSize = 1;
    BackendExtras_VK*       extras = nullptr;

} BackendContext_VK;

static inline bool ffxmCheckAddSize(size_t a, size_t b, size_t* out)
{
    if (SIZE_MAX - a < b) {
        return false;
    }
    *out = a + b;
    return true;
}

static inline bool ffxmCheckMulSize(size_t a, size_t b, size_t* out)
{
    if (a != 0 && b > SIZE_MAX / a) {
        return false;
    }
    *out = a * b;
    return true;
}

static inline bool ffxmCheckAlignUpSize(size_t val, size_t align, size_t* out)
{
    if (align == 0) {
        *out = val;
        return true;
    }
    size_t remainder = val % align;
    if (remainder == 0) {
        *out = val;
        return true;
    }
    size_t addVal = align - remainder;
    if (SIZE_MAX - val < addVal) {
        return false;
    }
    *out = val + addVal;
    return true;
}

FFXM_API size_t ffxmGetScratchMemorySizeVK(VkPhysicalDevice physicalDevice, size_t maxContexts)
{
    // Sane upper bound for simultaneous effect contexts sharing a single backend: 65,536.
    // Also guards against 32-bit and 64-bit integer overflow.
    static const size_t FFXM_VK_MAX_CONTEXTS_LIMIT = 65536;
    if (maxContexts == 0 || maxContexts > FFXM_VK_MAX_CONTEXTS_LIMIT) {
        return 0;
    }

    FfxmUInt32 numExtensions = 0;

    if (physicalDevice)
        vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, &numExtensions, nullptr);

    size_t extensionPropArraySize = 0;
    if (!ffxmCheckMulSize(static_cast<size_t>(sizeof(VkExtensionProperties)), static_cast<size_t>(numExtensions), &extensionPropArraySize)) {
        return 0;
    }

    size_t gpuJobDescArraySize = 0;
    if (!ffxmCheckMulSize(maxContexts, FFXM_MAX_GPU_JOBS * sizeof(FfxmGpuJobDescription), &gpuJobDescArraySize) ||
        !ffxmCheckAlignUpSize(gpuJobDescArraySize, sizeof(FfxmUInt32), &gpuJobDescArraySize)) {
        return 0;
    }

    size_t resourceViewArraySize = 0;
    if (!ffxmCheckMulSize(maxContexts, FFXM_MAX_QUEUED_FRAMES * FFXM_MAX_RESOURCE_COUNT * 2 * sizeof(BackendContext_VK::VkResourceView), &resourceViewArraySize) ||
        !ffxmCheckAlignUpSize(resourceViewArraySize, sizeof(FfxmUInt32), &resourceViewArraySize)) {
        return 0;
    }

    size_t ringBufferArraySize = 0;
    if (!ffxmCheckMulSize(maxContexts, FFXM_RING_BUFFER_SIZE * sizeof(BackendContext_VK::UniformBuffer), &ringBufferArraySize) ||
        !ffxmCheckAlignUpSize(ringBufferArraySize, sizeof(FfxmUInt32), &ringBufferArraySize)) {
        return 0;
    }

    size_t pipelineArraySize = 0;
    if (!ffxmCheckMulSize(maxContexts, FFXM_MAX_PASS_COUNT * sizeof(BackendContext_VK::PipelineLayout), &pipelineArraySize) ||
        !ffxmCheckAlignUpSize(pipelineArraySize, sizeof(FfxmUInt32), &pipelineArraySize)) {
        return 0;
    }

    size_t resourceArraySize = 0;
    if (!ffxmCheckMulSize(maxContexts, FFXM_MAX_RESOURCE_COUNT * sizeof(BackendContext_VK::Resource), &resourceArraySize) ||
        !ffxmCheckAlignUpSize(resourceArraySize, sizeof(FfxmUInt32), &resourceArraySize)) {
        return 0;
    }

    size_t contextArraySize = 0;
    if (!ffxmCheckMulSize(maxContexts, sizeof(BackendContext_VK::EffectContext), &contextArraySize) ||
        !ffxmCheckAlignUpSize(contextArraySize, sizeof(FfxmUInt32), &contextArraySize)) {
        return 0;
    }

    size_t totalSize = sizeof(BackendContext_VK);
    if (!ffxmCheckAddSize(totalSize, extensionPropArraySize, &totalSize) ||
        !ffxmCheckAddSize(totalSize, gpuJobDescArraySize, &totalSize) ||
        !ffxmCheckAddSize(totalSize, resourceViewArraySize, &totalSize) ||
        !ffxmCheckAddSize(totalSize, ringBufferArraySize, &totalSize) ||
        !ffxmCheckAddSize(totalSize, pipelineArraySize, &totalSize) ||
        !ffxmCheckAddSize(totalSize, resourceArraySize, &totalSize) ||
        !ffxmCheckAddSize(totalSize, contextArraySize, &totalSize) ||
        !ffxmCheckAlignUpSize(totalSize, sizeof(uint64_t), &totalSize)) {
        return 0;
    }

    return totalSize;
}

// Create a FfxmDevice from a VkDevice (thread-safe, multi-device safe)
FfxmDevice ffxmGetDeviceVK(VkDeviceContext* vkDeviceContext)
{
    std::lock_guard<std::mutex> lock(s_BackendMutex);
    if (!vkDeviceContext || vkDeviceContext->vkDevice == VK_NULL_HANDLE) {
        if (vkDeviceContext) {
            s_NullDeviceContext = *vkDeviceContext;
        }
        return reinterpret_cast<FfxmDevice>(&s_NullDeviceContext);
    }
    VkDeviceContext& entry = s_DeviceContexts[vkDeviceContext->vkDevice];
    entry = *vkDeviceContext;
    return reinterpret_cast<FfxmDevice>(&entry);
}

FfxmErrorCode ffxmGetInterfaceVK(
    FfxmInterface* backendInterface,
    FfxmDevice device,
    void* scratchBuffer,
    size_t scratchBufferSize,
    size_t maxContexts)
{
    FFXM_RETURN_ON_ERROR(
        !s_BackendRefCount,
        FFXM_ERROR_BACKEND_API_ERROR);
    FFXM_RETURN_ON_ERROR(
        backendInterface,
        FFXM_ERROR_INVALID_POINTER);
    FFXM_RETURN_ON_ERROR(
        scratchBuffer,
        FFXM_ERROR_INVALID_POINTER);

    size_t requiredScratchSize = ffxmGetScratchMemorySizeVK(((VkDeviceContext*)device)->vkPhysicalDevice, maxContexts);
    FFXM_RETURN_ON_ERROR(
        requiredScratchSize > 0,
        FFXM_ERROR_INVALID_ARGUMENT);
    FFXM_RETURN_ON_ERROR(
        scratchBufferSize >= requiredScratchSize,
        FFXM_ERROR_INSUFFICIENT_MEMORY);

    backendInterface->fpGetSDKVersion = GetSDKVersionVK;
    backendInterface->fpCreateBackendContext = CreateBackendContextVK;
    backendInterface->fpGetDeviceCapabilities = GetDeviceCapabilitiesVK;
    backendInterface->fpDestroyBackendContext = DestroyBackendContextVK;
    backendInterface->fpCreateResource = CreateResourceVK;
    backendInterface->fpDestroyResource = DestroyResourceVK;
    backendInterface->fpRegisterResource = RegisterResourceVK;
    backendInterface->fpGetResource = GetResourceVK;
    backendInterface->fpUnregisterResources = UnregisterResourcesVK;
    backendInterface->fpGetResourceDescription = GetResourceDescriptionVK;
    backendInterface->fpCreateComputePipeline = CreateComputePipelineVK;
    backendInterface->fpCreateGraphicsPipeline = CreateGraphicsPipelineVK;
    backendInterface->fpDestroyPipeline = DestroyPipelineVK;
    backendInterface->fpScheduleGpuJob = ScheduleGpuJobVK;
    backendInterface->fpExecuteGpuJobs = ExecuteGpuJobsVK;

    // Memory assignments
    backendInterface->scratchBuffer = scratchBuffer;
    backendInterface->scratchBufferSize = scratchBufferSize;

    // Map the device
    backendInterface->device = device;

    // Assign the max number of contexts we'll be using
    s_MaxEffectContexts = static_cast<FfxmUInt32>(maxContexts);

    return FFXM_OK;
}

FfxmCommandList ffxmGetCommandListVK(VkCommandBuffer cmdBuf)
{
    FFXM_ASSERT(NULL != cmdBuf);
    return reinterpret_cast<FfxmCommandList>(cmdBuf);
}

template <size_t N>
static inline void ffxmCopyWideName(wchar_t (&dst)[N], const wchar_t* src)
{
    size_t i = 0;
    if (src) {
        for (; i + 1 < N && src[i] != L'\0'; ++i) {
            dst[i] = src[i];
        }
    }
    dst[i] = L'\0';
}

FfxmResource ffxmGetResourceVK(void* vkResource,
    FfxmResourceDescription          ffxmResDescription,
    [[maybe_unused]] wchar_t* ffxmResName,
    FfxmResourceStates               state /*=FFXM_RESOURCE_STATE_COMPUTE_READ*/)
{
    FfxmResource resource = {};
    resource.resource = vkResource;
    resource.state = state;
    resource.description = ffxmResDescription;

#ifdef _DEBUG
    if (ffxmResName) {
        ffxmCopyWideName(resource.name, ffxmResName);
    }
#endif

    return resource;
}

FfxmUInt32 findMemoryTypeIndex(VkPhysicalDevice physicalDevice, VkMemoryRequirements memRequirements, VkMemoryPropertyFlags requestedProperties, VkMemoryPropertyFlags& outProperties)
{
    FFXM_ASSERT(NULL != physicalDevice);

    VkPhysicalDeviceMemoryProperties memProperties;
    vkGetPhysicalDeviceMemoryProperties(physicalDevice, &memProperties);

    FfxmUInt32 bestCandidate = UINT32_MAX;
    FfxmUInt32 hostVisibleDeviceLocalFallback = UINT32_MAX;
    VkMemoryPropertyFlags fallbackProperties = 0;

    for (FfxmUInt32 i = 0; i < memProperties.memoryTypeCount; i++) {
        if ((memRequirements.memoryTypeBits & (1u << i)) &&
            (memProperties.memoryTypes[i].propertyFlags & requestedProperties) == requestedProperties) {

#ifndef __ANDROID__
            // On discrete GPUs, prefer a non-host-visible heap for pure device-local allocations
            // to avoid over-subscribing BAR memory, while keeping a fallback for unified-memory
            // GPUs and software ICDs (e.g. Lavapipe) where every heap is host-visible.
            if (requestedProperties == VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT &&
                (memProperties.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) {
                if (hostVisibleDeviceLocalFallback == UINT32_MAX) {
                    hostVisibleDeviceLocalFallback = i;
                    fallbackProperties = memProperties.memoryTypes[i].propertyFlags;
                }
                continue;
            }
#endif

            bestCandidate = i;
            outProperties = memProperties.memoryTypes[i].propertyFlags;

            // if host-visible memory is requested, check for host coherency as well and if available, return immediately
            if ((requestedProperties & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) && (memProperties.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
                return bestCandidate;
        }
    }

    if (bestCandidate == UINT32_MAX && hostVisibleDeviceLocalFallback != UINT32_MAX) {
        bestCandidate = hostVisibleDeviceLocalFallback;
        outProperties = fallbackProperties;
    }

    return bestCandidate;
}

VkBufferUsageFlags ffxmGetVKBufferUsageFlagsFromResourceUsage(FfxmResourceUsage flags)
{
    VkBufferUsageFlags indirectBit = 0;

    if (flags & FFXM_RESOURCE_USAGE_INDIRECT)
        indirectBit = VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;

    if (flags & FFXM_RESOURCE_USAGE_UAV)
        return indirectBit | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    else
        return indirectBit | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
}

VkImageType ffxmGetVKImageTypeFromResourceType(FfxmResourceType type)
{
    switch (type) {
    case(FFXM_RESOURCE_TYPE_TEXTURE1D):
        return VK_IMAGE_TYPE_1D;
    case(FFXM_RESOURCE_TYPE_TEXTURE2D):
        return VK_IMAGE_TYPE_2D;
    case(FFXM_RESOURCE_TYPE_TEXTURE_CUBE):
    case(FFXM_RESOURCE_TYPE_TEXTURE3D):
        return VK_IMAGE_TYPE_3D;
    default:
        return VK_IMAGE_TYPE_MAX_ENUM;
    }
}

bool ffxmIsSurfaceFormatSRGB(FfxmSurfaceFormat fmt)
{
    switch (fmt)
    {
    case (FFXM_SURFACE_FORMAT_R8G8B8A8_SRGB):
        return true;
    case (FFXM_SURFACE_FORMAT_R32G32B32A32_TYPELESS):
    case (FFXM_SURFACE_FORMAT_R32G32B32A32_FLOAT):
    case (FFXM_SURFACE_FORMAT_R16G16B16A16_FLOAT):
    case (FFXM_SURFACE_FORMAT_R32G32_FLOAT):
    case (FFXM_SURFACE_FORMAT_R32_UINT):
    case (FFXM_SURFACE_FORMAT_R8G8B8A8_TYPELESS):
    case (FFXM_SURFACE_FORMAT_R8G8B8A8_UNORM):
    case (FFXM_SURFACE_FORMAT_R8G8B8A8_SNORM):
    case (FFXM_SURFACE_FORMAT_R11G11B10_FLOAT):
    case (FFXM_SURFACE_FORMAT_R16G16_FLOAT):
    case (FFXM_SURFACE_FORMAT_R16G16_UINT):
    case (FFXM_SURFACE_FORMAT_R16_FLOAT):
    case (FFXM_SURFACE_FORMAT_R16_UINT):
    case (FFXM_SURFACE_FORMAT_R16_UNORM):
    case (FFXM_SURFACE_FORMAT_R16_SNORM):
    case (FFXM_SURFACE_FORMAT_R8_UNORM):
	case (FFXM_SURFACE_FORMAT_R8_SNORM):
    case (FFXM_SURFACE_FORMAT_R8_UINT):
    case (FFXM_SURFACE_FORMAT_R8G8_UNORM):
    case (FFXM_SURFACE_FORMAT_R32_FLOAT):
    case (FFXM_SURFACE_FORMAT_UNKNOWN):
        return false;
    default:
        FFXM_ASSERT_MESSAGE(false, "Format not yet supported");
        return false;
    }
}

FfxmSurfaceFormat ffxmGetSurfaceFormatFromGamma(FfxmSurfaceFormat fmt)
{
    switch (fmt)
    {
    case (FFXM_SURFACE_FORMAT_R32G32B32A32_TYPELESS):
        return FFXM_SURFACE_FORMAT_R32G32B32A32_TYPELESS;
    case (FFXM_SURFACE_FORMAT_R32G32B32A32_FLOAT):
        return FFXM_SURFACE_FORMAT_R32G32B32A32_FLOAT;
    case (FFXM_SURFACE_FORMAT_R16G16B16A16_FLOAT):
        return FFXM_SURFACE_FORMAT_R16G16B16A16_FLOAT;
    case (FFXM_SURFACE_FORMAT_R32G32_FLOAT):
        return FFXM_SURFACE_FORMAT_R32G32_FLOAT;
    case (FFXM_SURFACE_FORMAT_R32_UINT):
        return FFXM_SURFACE_FORMAT_R32_UINT;
    case (FFXM_SURFACE_FORMAT_R8G8B8A8_TYPELESS):
        return FFXM_SURFACE_FORMAT_R8G8B8A8_TYPELESS;
    case (FFXM_SURFACE_FORMAT_R8G8B8A8_SNORM):
        return FFXM_SURFACE_FORMAT_R8G8B8A8_SNORM;
    case (FFXM_SURFACE_FORMAT_R8G8B8A8_UNORM):
        return FFXM_SURFACE_FORMAT_R8G8B8A8_UNORM;
    case (FFXM_SURFACE_FORMAT_R8G8B8A8_SRGB):
        return FFXM_SURFACE_FORMAT_R8G8B8A8_UNORM;
    case (FFXM_SURFACE_FORMAT_R11G11B10_FLOAT):
        return FFXM_SURFACE_FORMAT_R11G11B10_FLOAT;
    case (FFXM_SURFACE_FORMAT_R16G16_FLOAT):
        return FFXM_SURFACE_FORMAT_R16G16_FLOAT;
    case (FFXM_SURFACE_FORMAT_R16G16_UINT):
        return FFXM_SURFACE_FORMAT_R16G16_UINT;
    case (FFXM_SURFACE_FORMAT_R16_FLOAT):
        return FFXM_SURFACE_FORMAT_R16_FLOAT;
    case (FFXM_SURFACE_FORMAT_R16_UINT):
        return FFXM_SURFACE_FORMAT_R16_UINT;
    case (FFXM_SURFACE_FORMAT_R16_UNORM):
        return FFXM_SURFACE_FORMAT_R16_UNORM;
    case (FFXM_SURFACE_FORMAT_R16_SNORM):
        return FFXM_SURFACE_FORMAT_R16_SNORM;
    case (FFXM_SURFACE_FORMAT_R8_UNORM):
        return FFXM_SURFACE_FORMAT_R8_UNORM;
	case(FFXM_SURFACE_FORMAT_R8_SNORM):
		return FFXM_SURFACE_FORMAT_R8_SNORM;
    case (FFXM_SURFACE_FORMAT_R8G8_UNORM):
        return FFXM_SURFACE_FORMAT_R8G8_UNORM;
    case (FFXM_SURFACE_FORMAT_R32_FLOAT):
        return FFXM_SURFACE_FORMAT_R32_FLOAT;
    case (FFXM_SURFACE_FORMAT_UNKNOWN):
        return FFXM_SURFACE_FORMAT_UNKNOWN;

    default:
        FFXM_ASSERT_MESSAGE(false, "Format not yet supported");
        return FFXM_SURFACE_FORMAT_UNKNOWN;
    }
}

VkFormat ffxmGetVKSurfaceFormatFromSurfaceFormat(FfxmSurfaceFormat fmt)
{
    switch (fmt) {

    case(FFXM_SURFACE_FORMAT_R32G32B32A32_TYPELESS):
        return VK_FORMAT_R32G32B32A32_SFLOAT;
    case(FFXM_SURFACE_FORMAT_R32G32B32A32_FLOAT):
        return VK_FORMAT_R32G32B32A32_SFLOAT;
    case(FFXM_SURFACE_FORMAT_R16G16B16A16_FLOAT):
        return VK_FORMAT_R16G16B16A16_SFLOAT;
    case(FFXM_SURFACE_FORMAT_R32G32_FLOAT):
        return VK_FORMAT_R32G32_SFLOAT;
    case(FFXM_SURFACE_FORMAT_R32_UINT):
        return VK_FORMAT_R32_UINT;
    case(FFXM_SURFACE_FORMAT_R8G8B8A8_TYPELESS):
        return VK_FORMAT_R8G8B8A8_UNORM;
    case(FFXM_SURFACE_FORMAT_R8G8B8A8_UNORM):
        return VK_FORMAT_R8G8B8A8_UNORM;
    case (FFXM_SURFACE_FORMAT_R8G8B8A8_SNORM):
        return VK_FORMAT_R8G8B8A8_SNORM;
    case(FFXM_SURFACE_FORMAT_R8G8B8A8_SRGB):
        return VK_FORMAT_R8G8B8A8_SRGB;
    case(FFXM_SURFACE_FORMAT_R11G11B10_FLOAT):
        return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    case(FFXM_SURFACE_FORMAT_R16G16_FLOAT):
        return VK_FORMAT_R16G16_SFLOAT;
    case(FFXM_SURFACE_FORMAT_R16G16_UINT):
        return VK_FORMAT_R16G16_UINT;
    case(FFXM_SURFACE_FORMAT_R16_FLOAT):
        return VK_FORMAT_R16_SFLOAT;
    case(FFXM_SURFACE_FORMAT_R16_UINT):
        return VK_FORMAT_R16_UINT;
    case(FFXM_SURFACE_FORMAT_R16_UNORM):
        return VK_FORMAT_R16_UNORM;
    case(FFXM_SURFACE_FORMAT_R16_SNORM):
        return VK_FORMAT_R16_SNORM;
    case(FFXM_SURFACE_FORMAT_R8_UNORM):
        return VK_FORMAT_R8_UNORM;
	case(FFXM_SURFACE_FORMAT_R8_SNORM):
		return VK_FORMAT_R8_SNORM;
    case(FFXM_SURFACE_FORMAT_R8_UINT):
        return VK_FORMAT_R8_UINT;
    case(FFXM_SURFACE_FORMAT_R8G8_UNORM):
        return VK_FORMAT_R8G8_UNORM;
    case(FFXM_SURFACE_FORMAT_R32_FLOAT):
        return VK_FORMAT_R32_SFLOAT;
    case(FFXM_SURFACE_FORMAT_UNKNOWN):
        return VK_FORMAT_UNDEFINED;

    default:
        FFXM_ASSERT_MESSAGE(false, "Format not yet supported");
        return VK_FORMAT_UNDEFINED;
    }
}

VkFormat ffxmGetVKUAVFormatFromSurfaceFormat(FfxmSurfaceFormat fmt)
{
    switch (fmt) {

    case(FFXM_SURFACE_FORMAT_R32G32B32A32_TYPELESS):
        return VK_FORMAT_R32G32B32A32_SFLOAT;
    case(FFXM_SURFACE_FORMAT_R32G32B32A32_FLOAT):
        return VK_FORMAT_R32G32B32A32_SFLOAT;
    case(FFXM_SURFACE_FORMAT_R16G16B16A16_FLOAT):
        return VK_FORMAT_R16G16B16A16_SFLOAT;
    case(FFXM_SURFACE_FORMAT_R32G32_FLOAT):
        return VK_FORMAT_R32G32_SFLOAT;
    case(FFXM_SURFACE_FORMAT_R32_UINT):
        return VK_FORMAT_R32_UINT;
    case(FFXM_SURFACE_FORMAT_R8G8B8A8_TYPELESS):
        return VK_FORMAT_R8G8B8A8_UNORM;
    case(FFXM_SURFACE_FORMAT_R8G8B8A8_UNORM):
        return VK_FORMAT_R8G8B8A8_UNORM;
    case (FFXM_SURFACE_FORMAT_R8G8B8A8_SNORM):
        return VK_FORMAT_R8G8B8A8_SNORM;
    case(FFXM_SURFACE_FORMAT_R8G8B8A8_SRGB):
        return VK_FORMAT_R8G8B8A8_UNORM;
    case(FFXM_SURFACE_FORMAT_R11G11B10_FLOAT):
        return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    case(FFXM_SURFACE_FORMAT_R16G16_FLOAT):
        return VK_FORMAT_R16G16_SFLOAT;
    case(FFXM_SURFACE_FORMAT_R16G16_UINT):
        return VK_FORMAT_R16G16_UINT;
    case(FFXM_SURFACE_FORMAT_R16_FLOAT):
        return VK_FORMAT_R16_SFLOAT;
    case(FFXM_SURFACE_FORMAT_R16_UINT):
        return VK_FORMAT_R16_UINT;
    case(FFXM_SURFACE_FORMAT_R16_UNORM):
        return VK_FORMAT_R16_UNORM;
    case(FFXM_SURFACE_FORMAT_R16_SNORM):
        return VK_FORMAT_R16_SNORM;
    case(FFXM_SURFACE_FORMAT_R8_UNORM):
        return VK_FORMAT_R8_UNORM;
	case(FFXM_SURFACE_FORMAT_R8_SNORM):
		return VK_FORMAT_R8_SNORM;
    case(FFXM_SURFACE_FORMAT_R8_UINT):
        return VK_FORMAT_R8_UINT;
    case(FFXM_SURFACE_FORMAT_R8G8_UNORM):
        return VK_FORMAT_R8G8_UNORM;
    case(FFXM_SURFACE_FORMAT_R32_FLOAT):
        return VK_FORMAT_R32_SFLOAT;
    case(FFXM_SURFACE_FORMAT_UNKNOWN):
        return VK_FORMAT_UNDEFINED;

    default:
        FFXM_ASSERT_MESSAGE(false, "Format not yet supported");
        return VK_FORMAT_UNDEFINED;
    }
}

VkImageUsageFlags getVKImageUsageFlagsFromResourceUsage(FfxmResourceUsage flags)
{
    VkImageUsageFlags ret = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (flags & FFXM_RESOURCE_USAGE_RENDERTARGET) ret |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (flags & FFXM_RESOURCE_USAGE_UAV) ret |= (VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    return ret;
}

static inline VkDeviceSize alignUpVk(VkDeviceSize val, VkDeviceSize align)
{
    if (align <= 1) return val;
    VkDeviceSize rem = val % align;
    return rem == 0 ? val : val + (align - rem);
}

static bool trySuballocateFromHeap(
    AliasingHeap& heap,
    VkDeviceSize size,
    VkDeviceSize alignment,
    VkDeviceSize* outOffset,
    VkDeviceSize* outAllocatedSize)
{
    size_t bestIdx = SIZE_MAX;
    VkDeviceSize bestWaste = UINT64_MAX;
    VkDeviceSize bestAlignedOffset = 0;

    for (size_t i = 0; i < heap.freeRanges.size(); ++i) {
        const AliasingFreeRange& r = heap.freeRanges[i];
        VkDeviceSize alignedOffset = alignUpVk(r.offset, alignment);
        if (alignedOffset < r.offset) continue; // overflow guard
        VkDeviceSize pad = alignedOffset - r.offset;
        if (r.size >= pad && r.size - pad >= size) {
            VkDeviceSize waste = r.size - (pad + size);
            if (waste < bestWaste) {
                bestWaste = waste;
                bestIdx = i;
                bestAlignedOffset = alignedOffset;
            }
        }
    }

    if (bestIdx == SIZE_MAX) return false;

    const AliasingFreeRange r = heap.freeRanges[bestIdx];
    const VkDeviceSize allocEnd = bestAlignedOffset + size;
    const VkDeviceSize rangeEnd = r.offset + r.size;

    heap.freeRanges.erase(heap.freeRanges.begin() + (ptrdiff_t)bestIdx);
    if (bestAlignedOffset > r.offset) {
        heap.freeRanges.push_back({ r.offset, bestAlignedOffset - r.offset });
    }
    if (rangeEnd > allocEnd) {
        heap.freeRanges.push_back({ allocEnd, rangeEnd - allocEnd });
    }

    *outOffset = bestAlignedOffset;
    *outAllocatedSize = size;
    return true;
}

static void returnRangeToHeap(AliasingHeap& heap, VkDeviceSize offset, VkDeviceSize size)
{
    if (size == 0) return;
    heap.freeRanges.push_back({ offset, size });
    std::sort(heap.freeRanges.begin(), heap.freeRanges.end(),
        [](const AliasingFreeRange& a, const AliasingFreeRange& b) {
            return a.offset < b.offset;
        });
    size_t write = 0;
    for (size_t read = 1; read < heap.freeRanges.size(); ++read) {
        if (heap.freeRanges[write].offset + heap.freeRanges[write].size >= heap.freeRanges[read].offset) {
            VkDeviceSize newEnd = std::max(
                heap.freeRanges[write].offset + heap.freeRanges[write].size,
                heap.freeRanges[read].offset + heap.freeRanges[read].size);
            heap.freeRanges[write].size = newEnd - heap.freeRanges[write].offset;
        } else {
            ++write;
            heap.freeRanges[write] = heap.freeRanges[read];
        }
    }
    heap.freeRanges.resize(write + 1);
}

FfxmErrorCode allocateDeviceMemory(BackendContext_VK* backendContext, VkMemoryRequirements memRequirements, VkMemoryPropertyFlags requiredMemoryProperties, BackendContext_VK::Resource* backendResource)
{
    backendResource->memoryOffset = 0;
    backendResource->memorySize = 0;
    backendResource->aliasingHeapIndex = -1;

    uint32_t memoryTypeIndex = findMemoryTypeIndex(backendContext->physicalDevice, memRequirements, requiredMemoryProperties, backendResource->memoryProperties);
    if (memoryTypeIndex == UINT32_MAX) {
        return FFXM_ERROR_BACKEND_API_ERROR;
    }

    const bool canSuballocate =
        backendContext->extras != nullptr &&
        (backendResource->resourceDescription.flags & FFXM_RESOURCE_FLAGS_ALIASABLE) != 0 &&
        (requiredMemoryProperties & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) == 0 &&
        memRequirements.size > 0;

    if (canSuballocate) {
        std::lock_guard<std::mutex> lock(backendContext->extras->mutex);
        VkDeviceSize alignment = memRequirements.alignment > 0 ? memRequirements.alignment : 1;

        for (size_t h = 0; h < backendContext->extras->aliasingHeaps.size(); ++h) {
            AliasingHeap& heap = backendContext->extras->aliasingHeaps[h];
            if (heap.memoryTypeIndex != memoryTypeIndex) continue;
            VkDeviceSize offset = 0;
            VkDeviceSize allocSize = 0;
            if (trySuballocateFromHeap(heap, memRequirements.size, alignment, &offset, &allocSize)) {
                backendResource->deviceMemory = heap.memory;
                backendResource->memoryOffset = offset;
                backendResource->memorySize = allocSize;
                backendResource->memoryProperties = heap.memoryProperties;
                backendResource->aliasingHeapIndex = static_cast<int32_t>(h);
                return FFXM_OK;
            }
        }

        const VkDeviceSize heapSize = std::max(FFXM_VK_ALIASING_HEAP_MIN_SIZE, alignUpVk(memRequirements.size, alignment));
        VkMemoryAllocateInfo heapAllocInfo{};
        heapAllocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        heapAllocInfo.allocationSize = heapSize;
        heapAllocInfo.memoryTypeIndex = memoryTypeIndex;

        VkDeviceMemory newMem = VK_NULL_HANDLE;
        VkResult heapRes = backendContext->vkFunctionTable.vkAllocateMemory(backendContext->device, &heapAllocInfo, nullptr, &newMem);
        if (heapRes == VK_SUCCESS) {
            AliasingHeap heap;
            heap.memory = newMem;
            heap.size = heapSize;
            heap.memoryTypeIndex = memoryTypeIndex;
            heap.memoryProperties = backendResource->memoryProperties;
            heap.freeRanges.push_back({ 0, heapSize });

            VkDeviceSize offset = 0;
            VkDeviceSize allocSize = 0;
            if (trySuballocateFromHeap(heap, memRequirements.size, alignment, &offset, &allocSize)) {
                int32_t heapIdx = static_cast<int32_t>(backendContext->extras->aliasingHeaps.size());
                backendContext->extras->aliasingHeaps.push_back(std::move(heap));
                backendResource->deviceMemory = newMem;
                backendResource->memoryOffset = offset;
                backendResource->memorySize = allocSize;
                backendResource->aliasingHeapIndex = heapIdx;
                return FFXM_OK;
            }
            backendContext->vkFunctionTable.vkFreeMemory(backendContext->device, newMem, nullptr);
        }
    }

    VkMemoryAllocateInfo allocInfo{};
    allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocInfo.allocationSize = memRequirements.size;
    allocInfo.memoryTypeIndex = memoryTypeIndex;

    VkResult result = backendContext->vkFunctionTable.vkAllocateMemory(backendContext->device, &allocInfo, nullptr, &backendResource->deviceMemory);

    if (result != VK_SUCCESS) {
        switch (result) {
        case(VK_ERROR_OUT_OF_HOST_MEMORY):
        case(VK_ERROR_OUT_OF_DEVICE_MEMORY):
            return FFXM_ERROR_OUT_OF_MEMORY;
        default:
            return FFXM_ERROR_BACKEND_API_ERROR;
        }
    }

    backendResource->memoryOffset = 0;
    backendResource->memorySize = memRequirements.size;
    backendResource->aliasingHeapIndex = -1;
    return FFXM_OK;
}

static void freeDeviceMemory(BackendContext_VK* backendContext, BackendContext_VK::Resource* backendResource)
{
    if (!backendResource->deviceMemory) return;

    if (backendResource->aliasingHeapIndex >= 0 && backendContext->extras != nullptr) {
        std::lock_guard<std::mutex> lock(backendContext->extras->mutex);
        size_t idx = static_cast<size_t>(backendResource->aliasingHeapIndex);
        if (idx < backendContext->extras->aliasingHeaps.size()) {
            returnRangeToHeap(backendContext->extras->aliasingHeaps[idx], backendResource->memoryOffset, backendResource->memorySize);
        }
    } else {
        backendContext->vkFunctionTable.vkFreeMemory(backendContext->device, backendResource->deviceMemory, nullptr);
    }

    backendResource->deviceMemory = VK_NULL_HANDLE;
    backendResource->memoryOffset = 0;
    backendResource->memorySize = 0;
    backendResource->aliasingHeapIndex = -1;
}

void setVKObjectName(BackendContext_VK::VKFunctionTable& vkFunctionTable, VkDevice device, VkObjectType objectType, uint64_t object, char* name)
{
    VkDebugUtilsObjectNameInfoEXT s{ VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT, nullptr, objectType, object, name };

    if (vkFunctionTable.vkSetDebugUtilsObjectNameEXT)
        vkFunctionTable.vkSetDebugUtilsObjectNameEXT(device, &s);
}

FfxmUInt32 getDynamicResourcesStartIndex(FfxmUInt32 effectContextId)
{
    // dynamic resources are tracked from the max index
    return (effectContextId * FFXM_MAX_RESOURCE_COUNT) + FFXM_MAX_RESOURCE_COUNT - 1;
}
FfxmUInt32 getDynamicResourceViewsStartIndex(FfxmUInt32 effectContextId, FfxmUInt32 frameIndex)
{
    // dynamic resource views are tracked from the max index
    return (effectContextId * FFXM_MAX_QUEUED_FRAMES * FFXM_MAX_RESOURCE_COUNT * 2) + (frameIndex * FFXM_MAX_RESOURCE_COUNT * 2) + (FFXM_MAX_RESOURCE_COUNT * 2) - 1;
}

static void clearImageViewCache(BackendContext_VK* backendContext, VkImage filterImage)
{
    if (!backendContext->extras) return;
    std::lock_guard<std::mutex> lock(backendContext->extras->mutex);
    auto& cache = backendContext->extras->imageViewCache;
    for (auto it = cache.begin(); it != cache.end(); ) {
        if (filterImage == VK_NULL_HANDLE || it->first.image == filterImage) {
            if (it->second.imageView != VK_NULL_HANDLE && backendContext->vkFunctionTable.vkDestroyImageView) {
                backendContext->vkFunctionTable.vkDestroyImageView(backendContext->device, it->second.imageView, VK_NULL_HANDLE);
            }
            it = cache.erase(it);
        } else {
            ++it;
        }
    }
    if (filterImage == VK_NULL_HANDLE) {
        backendContext->extras->pendingDynamicViews.clear();
    } else {
        auto& pending = backendContext->extras->pendingDynamicViews;
        pending.erase(std::remove_if(pending.begin(), pending.end(),
            [filterImage](const DynamicViewKey& k) { return k.image == filterImage; }), pending.end());
    }
}

void destroyDynamicViews(BackendContext_VK* backendContext, FfxmUInt32 effectContextId, FfxmUInt32 frameIndex)
{
    BackendContext_VK::EffectContext& effectContext = backendContext->pEffectContexts[effectContextId];

    // Release dynamic view slots; cached image views remain owned by extras->imageViewCache
    // and are destroyed on cache invalidation or final backend teardown.
    const FfxmUInt32 dynamicResourceViewIndexStart = getDynamicResourceViewsStartIndex(effectContextId, frameIndex);
    for (FfxmUInt32 dynamicViewIndex = effectContext.nextDynamicResourceView[frameIndex] + 1; dynamicViewIndex <= dynamicResourceViewIndexStart;
         ++dynamicViewIndex)
    {
        if (!backendContext->extras && backendContext->pResourceViews[dynamicViewIndex].imageView != VK_NULL_HANDLE) {
            backendContext->vkFunctionTable.vkDestroyImageView(backendContext->device, backendContext->pResourceViews[dynamicViewIndex].imageView, VK_NULL_HANDLE);
        }
        backendContext->pResourceViews[dynamicViewIndex].imageView = VK_NULL_HANDLE;
    }
    effectContext.nextDynamicResourceView[frameIndex] = dynamicResourceViewIndexStart;
}

void reclaimDynamicViewsForCurrentDispatch(BackendContext_VK* backendContext, FfxmUInt32 effectContextId)
{
    BackendContext_VK::EffectContext& effectContext = backendContext->pEffectContexts[effectContextId];
    const FfxmUInt32 frameIndex = effectContext.frameIndex;
    const FfxmUInt32 startView = effectContext.dispatchStartDynamicResourceView;
    const FfxmUInt32 currentNext = effectContext.nextDynamicResourceView[frameIndex];

    if (backendContext->extras) {
        // Transaction rollback: destroy & evict any cache entries newly created during this failed dispatch.
        std::lock_guard<std::mutex> lock(backendContext->extras->mutex);
        auto& cache = backendContext->extras->imageViewCache;
        for (const DynamicViewKey& key : backendContext->extras->pendingDynamicViews) {
            auto it = cache.find(key);
            if (it != cache.end() && !it->second.committed) {
                if (it->second.imageView != VK_NULL_HANDLE) {
                    backendContext->vkFunctionTable.vkDestroyImageView(backendContext->device, it->second.imageView, VK_NULL_HANDLE);
                }
                cache.erase(it);
            }
        }
        backendContext->extras->pendingDynamicViews.clear();
    }

    if (startView >= currentNext)
    {
        for (FfxmUInt32 dynamicViewIndex = currentNext + 1; dynamicViewIndex <= startView; ++dynamicViewIndex)
        {
            if (!backendContext->extras && backendContext->pResourceViews[dynamicViewIndex].imageView != VK_NULL_HANDLE)
            {
                backendContext->vkFunctionTable.vkDestroyImageView(backendContext->device, backendContext->pResourceViews[dynamicViewIndex].imageView, VK_NULL_HANDLE);
            }
            backendContext->pResourceViews[dynamicViewIndex].imageView = VK_NULL_HANDLE;
        }
    }
    effectContext.nextDynamicResourceView[frameIndex] = startView;
}

static void abortDynamicResourceRegistration(BackendContext_VK* backendContext, FfxmUInt32 effectContextId)
{
    BackendContext_VK::EffectContext& effectContext = backendContext->pEffectContexts[effectContextId];
    reclaimDynamicViewsForCurrentDispatch(backendContext, effectContextId);

    const FfxmUInt32 dynamicResourceIndexStart = getDynamicResourcesStartIndex(effectContextId);
    for (FfxmUInt32 r = effectContext.nextDynamicResource + 1; r <= dynamicResourceIndexStart; ++r)
    {
        BackendContext_VK::Resource* res = &backendContext->pResources[r];
        res->uavViewIndex = -1;
        res->srvViewIndex = -1;
        res->currentState = res->committedState;
        res->undefined = res->committedUndefined;
    }
    effectContext.nextDynamicResource = dynamicResourceIndexStart;
}

VkAccessFlags getVKAccessFlagsFromResourceState(FfxmResourceStates state)
{
    switch (state) {

    case(FFXM_RESOURCE_STATE_GENERIC_READ):
        return VK_ACCESS_SHADER_READ_BIT;
    case(FFXM_RESOURCE_STATE_UNORDERED_ACCESS):
        return VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    case(FFXM_RESOURCE_STATE_COMPUTE_READ):
    case(FFXM_RESOURCE_STATE_PIXEL_READ):
    case(FFXM_RESOURCE_STATE_PIXEL_COMPUTE_READ):
        return VK_ACCESS_SHADER_READ_BIT;
    case(FFXM_RESOURCE_STATE_PIXEL_WRITE):
        return VK_ACCESS_SHADER_WRITE_BIT;
    case FFXM_RESOURCE_STATE_COPY_SRC:
        return VK_ACCESS_TRANSFER_READ_BIT;
    case FFXM_RESOURCE_STATE_COPY_DEST:
        return VK_ACCESS_TRANSFER_WRITE_BIT;
    case FFXM_RESOURCE_STATE_INDIRECT_ARGUMENT:
        return VK_ACCESS_INDIRECT_COMMAND_READ_BIT;
    case FFXM_RESOURCE_STATE_UNMAPPED:
        return 0;
    default:
        FFXM_ASSERT_MESSAGE(false, "State flag not yet supported");
        return VK_ACCESS_SHADER_READ_BIT;
    }
}

VkPipelineStageFlags getVKPipelineStageFlagsFromResourceState(FfxmResourceStates state)
{
    switch (state) {

    case(FFXM_RESOURCE_STATE_GENERIC_READ):
    case(FFXM_RESOURCE_STATE_UNORDERED_ACCESS):
    case(FFXM_RESOURCE_STATE_COMPUTE_READ):
    case(FFXM_RESOURCE_STATE_PIXEL_READ):
    case(FFXM_RESOURCE_STATE_PIXEL_COMPUTE_READ):
        return VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    case(FFXM_RESOURCE_STATE_INDIRECT_ARGUMENT):
        return VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT;
    case FFXM_RESOURCE_STATE_COPY_SRC:
    case FFXM_RESOURCE_STATE_COPY_DEST:
        return VK_PIPELINE_STAGE_TRANSFER_BIT;
    case FFXM_RESOURCE_STATE_PIXEL_WRITE:
        return VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    case FFXM_RESOURCE_STATE_UNMAPPED:
        return VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
    default:
        FFXM_ASSERT_MESSAGE(false, "Pipeline stage flag not yet supported");
        return VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    }
}

VkImageLayout getVKImageLayoutFromResourceState(FfxmResourceStates state, FfxmResourceUsage usage)
{
    switch (state) {

    case(FFXM_RESOURCE_STATE_GENERIC_READ):
        return usage & FFXM_RESOURCE_USAGE_DEPTHTARGET
            ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
    case(FFXM_RESOURCE_STATE_UNORDERED_ACCESS):
        return VK_IMAGE_LAYOUT_GENERAL;
    case(FFXM_RESOURCE_STATE_COMPUTE_READ):
    case(FFXM_RESOURCE_STATE_PIXEL_COMPUTE_READ):
    case(FFXM_RESOURCE_STATE_PIXEL_READ):
        return usage & FFXM_RESOURCE_USAGE_DEPTHTARGET
            ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    case(FFXM_RESOURCE_STATE_PIXEL_WRITE):
        return VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    case FFXM_RESOURCE_STATE_COPY_SRC:
        return VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    case FFXM_RESOURCE_STATE_COPY_DEST:
        return VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    case FFXM_RESOURCE_STATE_UNMAPPED:
        return VK_IMAGE_LAYOUT_UNDEFINED;
    default:
        FFXM_ASSERT_MESSAGE(false, "Image layout flag not yet supported");
        return VK_IMAGE_LAYOUT_GENERAL;
    }
}

void addMutableViewForSRV(VkImageViewCreateInfo& imageViewCreateInfo, VkImageViewUsageCreateInfo& imageViewUsageCreateInfo, FfxmResourceDescription resourceDescription)
{
    if (ffxmIsSurfaceFormatSRGB(resourceDescription.format) && (resourceDescription.usage & FFXM_RESOURCE_USAGE_UAV) != 0)
    {
        // mutable is only for sRGB textures that will need a storage
        imageViewUsageCreateInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO;
        imageViewUsageCreateInfo.pNext = nullptr;
        imageViewUsageCreateInfo.usage = getVKImageUsageFlagsFromResourceUsage(FFXM_RESOURCE_USAGE_READ_ONLY);  // we can assume that SRV is enough
        imageViewCreateInfo.pNext      = &imageViewUsageCreateInfo;
    }
}

void copyResourceState(BackendContext_VK::Resource* backendResource, const FfxmResource* inFfxmResource)
{
    FfxmResourceStates state = inFfxmResource->state;

    // copy the new states
    backendResource->initialState = state;
    backendResource->currentState = state;
    backendResource->committedState = state;
    backendResource->undefined    = false;
    backendResource->committedUndefined = false;
    backendResource->dynamic      = true;

    // If the internal resource state is undefined, that means we are importing a resource that
    // has not yet been initialized, so tag the resource as undefined so we can transition it accordingly.
    if (backendResource->resourceDescription.flags & FFXM_RESOURCE_FLAGS_UNDEFINED)
    {
        backendResource->undefined                 = true;
        backendResource->committedUndefined        = true;
        backendResource->resourceDescription.flags = (FfxmResourceFlags)((int)backendResource->resourceDescription.flags & ~FFXM_RESOURCE_FLAGS_UNDEFINED);
    }
}

static inline void flushNonCoherentRange(
    BackendContext_VK* backendContext,
    VkDeviceMemory memory,
    VkDeviceSize offset,
    VkDeviceSize size,
    VkDeviceSize allocationSize)
{
    const VkDeviceSize atomSize = backendContext->nonCoherentAtomSize > 0 ? backendContext->nonCoherentAtomSize : 1;
    const VkDeviceSize alignedOffset = (offset / atomSize) * atomSize;
    const VkDeviceSize endOffset = offset + size;
    VkDeviceSize alignedEnd = ((endOffset + atomSize - 1) / atomSize) * atomSize;
    if (allocationSize > 0 && alignedEnd > allocationSize) {
        alignedEnd = allocationSize;
    }

    VkMappedMemoryRange memoryRange = {};
    memoryRange.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
    memoryRange.memory = memory;
    memoryRange.offset = alignedOffset;
    memoryRange.size = alignedEnd - alignedOffset;

    backendContext->vkFunctionTable.vkFlushMappedMemoryRanges(backendContext->device, 1, &memoryRange);
}

void addBarrier(BackendContext_VK* backendContext, FfxmResourceInternal* resource, FfxmResourceStates newState)
{
    FFXM_ASSERT(NULL != backendContext);
    FFXM_ASSERT(NULL != resource);

    if (resource->internalIndex < 0)
    {
        return;
    }

    BackendContext_VK::Resource& ffxmResource = backendContext->pResources[resource->internalIndex];

    // Skip the reserved null sentinel slot (index 0 per effect context) so VK_NULL_HANDLE
    // is never passed to vkCmdPipelineBarrier for unbound optional resources.
    if ((static_cast<FfxmUInt32>(resource->internalIndex) % FFXM_MAX_RESOURCE_COUNT) == 0 &&
        ((ffxmResource.resourceDescription.type == FFXM_RESOURCE_TYPE_BUFFER)
             ? (ffxmResource.bufferResource == VK_NULL_HANDLE)
             : (ffxmResource.imageResource == VK_NULL_HANDLE)))
    {
        return;
    }

    // Consecutive transfer writes still need a dependency when the layout
    // stays unchanged, such as an initialization upload followed by a clear.
    if (ffxmResource.currentState == newState && !ffxmResource.undefined &&
        newState != FFXM_RESOURCE_STATE_COPY_DEST)
    {
        return;
    }

    if (ffxmResource.resourceDescription.type == FFXM_RESOURCE_TYPE_BUFFER)
    {
        if (backendContext->scheduledBufferBarrierCount >= FFXM_MAX_BARRIERS)
        {
            FFXM_ASSERT_MESSAGE(false, "ffxmInterface: Vulkan: Buffer barrier array capacity (FFXM_MAX_BARRIERS) exceeded.");
            return;
        }
        VkBuffer vkResource = ffxmResource.bufferResource;
        VkBufferMemoryBarrier* barrier = &backendContext->bufferMemoryBarriers[backendContext->scheduledBufferBarrierCount];

        FfxmResourceStates& curState = backendContext->pResources[resource->internalIndex].currentState;

        barrier->sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        barrier->pNext = nullptr;
        barrier->srcAccessMask = getVKAccessFlagsFromResourceState(curState);
        barrier->dstAccessMask = getVKAccessFlagsFromResourceState(newState);
        barrier->srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier->dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier->buffer = vkResource;
        barrier->offset = 0;
        barrier->size = VK_WHOLE_SIZE;

        backendContext->srcStageMask |= getVKPipelineStageFlagsFromResourceState(curState);
        backendContext->dstStageMask |= getVKPipelineStageFlagsFromResourceState(newState);

        curState = newState;

        ++backendContext->scheduledBufferBarrierCount;
    }
    else
    {
        if (backendContext->scheduledImageBarrierCount >= FFXM_MAX_BARRIERS)
        {
            FFXM_ASSERT_MESSAGE(false, "ffxmInterface: Vulkan: Image barrier array capacity (FFXM_MAX_BARRIERS) exceeded.");
            return;
        }
        VkImage vkResource = ffxmResource.imageResource;
        VkImageMemoryBarrier* barrier = &backendContext->imageMemoryBarriers[backendContext->scheduledImageBarrierCount];

        FfxmResourceStates& curState = backendContext->pResources[resource->internalIndex].currentState;

        VkImageSubresourceRange range;
        range.aspectMask = ffxmResource.resourceDescription.usage & FFXM_RESOURCE_USAGE_DEPTHTARGET ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
        range.baseMipLevel = 0;
        range.levelCount = VK_REMAINING_MIP_LEVELS;
        range.baseArrayLayer = 0;
        range.layerCount = VK_REMAINING_ARRAY_LAYERS;

        barrier->sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barrier->pNext = nullptr;
        barrier->srcAccessMask = getVKAccessFlagsFromResourceState(curState);
        barrier->dstAccessMask = getVKAccessFlagsFromResourceState(newState);
        const FfxmResourceUsage usage = ffxmResource.resourceDescription.usage;
        barrier->oldLayout = ffxmResource.undefined ? VK_IMAGE_LAYOUT_UNDEFINED : getVKImageLayoutFromResourceState(curState, usage);
        barrier->newLayout = getVKImageLayoutFromResourceState(newState, usage);
        barrier->srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier->dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier->image = vkResource;
        barrier->subresourceRange = range;

        backendContext->srcStageMask |= getVKPipelineStageFlagsFromResourceState(curState);
        backendContext->dstStageMask |= getVKPipelineStageFlagsFromResourceState(newState);

        curState = newState;

        ++backendContext->scheduledImageBarrierCount;
    }

    if (ffxmResource.undefined)
        ffxmResource.undefined = false;
}

void flushBarriers(BackendContext_VK* backendContext, VkCommandBuffer vkCommandBuffer)
{
    FFXM_ASSERT(NULL != backendContext);
    FFXM_ASSERT(NULL != vkCommandBuffer);

    if (backendContext->scheduledImageBarrierCount > 0 || backendContext->scheduledBufferBarrierCount > 0)
    {
        backendContext->vkFunctionTable.vkCmdPipelineBarrier(vkCommandBuffer, backendContext->srcStageMask, backendContext->dstStageMask, VK_DEPENDENCY_BY_REGION_BIT, 0, nullptr, backendContext->scheduledBufferBarrierCount, backendContext->bufferMemoryBarriers, backendContext->scheduledImageBarrierCount, backendContext->imageMemoryBarriers);
        backendContext->scheduledImageBarrierCount = 0;
        backendContext->scheduledBufferBarrierCount = 0;
        backendContext->srcStageMask = 0;
        backendContext->dstStageMask = 0;
    }
}

//////////////////////////////////////////////////////////////////////////
// VK back end implementation

FfxmUInt32 GetSDKVersionVK([[maybe_unused]] FfxmInterface* backendInterface)
{
    return FFXM_SDK_MAKE_VERSION(FFXM_SDK_VERSION_MAJOR, FFXM_SDK_VERSION_MINOR, FFXM_SDK_VERSION_PATCH);
}

FfxmErrorCode CreateBackendContextVK(FfxmInterface* backendInterface, FfxmUInt32* effectContextId)
{
    VkDeviceContext* vkDeviceContext = reinterpret_cast<VkDeviceContext*>(backendInterface->device);

    FFXM_ASSERT(NULL != backendInterface);
    FFXM_ASSERT(NULL != vkDeviceContext);
    FFXM_ASSERT(VK_NULL_HANDLE != vkDeviceContext->vkDevice);
    FFXM_ASSERT(VK_NULL_HANDLE != vkDeviceContext->vkPhysicalDevice);

    // set up some internal resources we need (space for resource views and constant buffers)
    BackendContext_VK* backendContext = (BackendContext_VK*)backendInterface->scratchBuffer;

    // Set things up if this is the first invocation
    if (!s_BackendRefCount) {

        // clear out mem prior to initializing
        memset(backendContext, 0, sizeof(BackendContext_VK));
        backendContext->pipelineCache = vkDeviceContext->pipelineCache;
        backendContext->extras = new BackendExtras_VK();

        // Map all of our pointers with checked arithmetic
        size_t gpuJobDescArraySize = 0;
        size_t resourceViewArraySize = 0;
        size_t ringBufferArraySize = 0;
        size_t pipelineArraySize = 0;
        size_t resourceArraySize = 0;
        size_t contextArraySize = 0;

        if (!ffxmCheckMulSize(s_MaxEffectContexts, FFXM_MAX_GPU_JOBS * sizeof(FfxmGpuJobDescription), &gpuJobDescArraySize) ||
            !ffxmCheckAlignUpSize(gpuJobDescArraySize, sizeof(FfxmUInt32), &gpuJobDescArraySize) ||
            !ffxmCheckMulSize(s_MaxEffectContexts, FFXM_MAX_QUEUED_FRAMES * FFXM_MAX_RESOURCE_COUNT * 2 * sizeof(BackendContext_VK::VkResourceView), &resourceViewArraySize) ||
            !ffxmCheckAlignUpSize(resourceViewArraySize, sizeof(FfxmUInt32), &resourceViewArraySize) ||
            !ffxmCheckMulSize(s_MaxEffectContexts, FFXM_RING_BUFFER_SIZE * sizeof(BackendContext_VK::UniformBuffer), &ringBufferArraySize) ||
            !ffxmCheckAlignUpSize(ringBufferArraySize, sizeof(FfxmUInt32), &ringBufferArraySize) ||
            !ffxmCheckMulSize(s_MaxEffectContexts, FFXM_MAX_PASS_COUNT * sizeof(BackendContext_VK::PipelineLayout), &pipelineArraySize) ||
            !ffxmCheckAlignUpSize(pipelineArraySize, sizeof(FfxmUInt32), &pipelineArraySize) ||
            !ffxmCheckMulSize(s_MaxEffectContexts, FFXM_MAX_RESOURCE_COUNT * sizeof(BackendContext_VK::Resource), &resourceArraySize) ||
            !ffxmCheckAlignUpSize(resourceArraySize, sizeof(FfxmUInt32), &resourceArraySize) ||
            !ffxmCheckMulSize(s_MaxEffectContexts, sizeof(BackendContext_VK::EffectContext), &contextArraySize) ||
            !ffxmCheckAlignUpSize(contextArraySize, sizeof(FfxmUInt32), &contextArraySize)) {
            return FFXM_ERROR_INVALID_ARGUMENT;
        }

        uint8_t* pMem = (uint8_t*)((BackendContext_VK*)(backendContext + 1));

        // Map gpu job array
        backendContext->pGpuJobs = (FfxmGpuJobDescription*)pMem;
        memset(backendContext->pGpuJobs, 0, gpuJobDescArraySize);
        pMem += gpuJobDescArraySize;

        // Map the resource view array
        backendContext->pResourceViews = (BackendContext_VK::VkResourceView*)(pMem);
        memset(backendContext->pResourceViews, 0, resourceViewArraySize);
        pMem += resourceViewArraySize;

        // Map the ring buffer array
        backendContext->pRingBuffer = (BackendContext_VK::UniformBuffer*)pMem;
        memset(backendContext->pRingBuffer, 0, ringBufferArraySize);
        pMem += ringBufferArraySize;

        // Map pipeline array
        backendContext->pPipelineLayouts = (BackendContext_VK::PipelineLayout*)pMem;
        memset(backendContext->pPipelineLayouts, 0, pipelineArraySize);
        pMem += pipelineArraySize;

        // Map resource array
        backendContext->pResources = (BackendContext_VK::Resource*)pMem;
        memset(backendContext->pResources, 0, resourceArraySize);
        pMem += resourceArraySize;

        // Clear out all resource mappings
        for (FfxmUInt32 i = 0; i < s_MaxEffectContexts * FFXM_MAX_RESOURCE_COUNT; ++i) {
            backendContext->pResources[i].uavViewIndex = backendContext->pResources[i].srvViewIndex = -1;
        }

        // Map context array
        backendContext->pEffectContexts = (BackendContext_VK::EffectContext*)pMem;
        memset(backendContext->pEffectContexts, 0, contextArraySize);
        pMem += contextArraySize;

        // Map extension array
        backendContext->extensionProperties = (VkExtensionProperties*)pMem;
        FfxmUInt32 numDeviceExtensions = 0;
        if (vkDeviceContext->vkPhysicalDevice) {
            vkEnumerateDeviceExtensionProperties(vkDeviceContext->vkPhysicalDevice, nullptr, &numDeviceExtensions, nullptr);
        }
        size_t extensionPropArraySize = 0;
        if (!ffxmCheckMulSize(static_cast<size_t>(sizeof(VkExtensionProperties)), static_cast<size_t>(numDeviceExtensions), &extensionPropArraySize)) {
            return FFXM_ERROR_INVALID_ARGUMENT;
        }
        pMem += extensionPropArraySize;

        // Bounds check after complete pointer carving
        FFXM_ASSERT(static_cast<size_t>(pMem - (uint8_t*)backendContext) <= backendInterface->scratchBufferSize);
        if (static_cast<size_t>(pMem - (uint8_t*)backendContext) > backendInterface->scratchBufferSize) {
            return FFXM_ERROR_INSUFFICIENT_MEMORY;
        }


        // if vkGetDeviceProcAddr is NULL, use the one from the vulkan header
        if (vkDeviceContext->vkDeviceProcAddr == NULL)
            vkDeviceContext->vkDeviceProcAddr = vkGetDeviceProcAddr;

        if (vkDeviceContext->vkDevice != VK_NULL_HANDLE) {
            backendContext->device = vkDeviceContext->vkDevice;
        }

        if (vkDeviceContext->vkPhysicalDevice != VK_NULL_HANDLE) {
            backendContext->physicalDevice = vkDeviceContext->vkPhysicalDevice;
            // Query once per backend. Subgroup width alone does not imply quad operations.
            VkPhysicalDeviceSubgroupProperties subgroup = {};
            subgroup.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES;
            VkPhysicalDeviceProperties2 properties = {};
            properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
            properties.pNext = &subgroup;
            vkGetPhysicalDeviceProperties2(backendContext->physicalDevice, &properties);
            backendContext->computeQuadSupported =
                subgroup.subgroupSize >= 4 && (subgroup.supportedStages & VK_SHADER_STAGE_COMPUTE_BIT) &&
                (subgroup.supportedOperations & VK_SUBGROUP_FEATURE_QUAD_BIT);
        }

#ifdef FFXM_VKLOADER_VOLK
        backendContext->vkFunctionTable.vkSetDebugUtilsObjectNameEXT = vkSetDebugUtilsObjectNameEXT;
        backendContext->vkFunctionTable.vkFlushMappedMemoryRanges = vkFlushMappedMemoryRanges;
        backendContext->vkFunctionTable.vkCreateDescriptorPool = vkCreateDescriptorPool;
        backendContext->vkFunctionTable.vkCreateSampler = vkCreateSampler;
        backendContext->vkFunctionTable.vkCreateDescriptorSetLayout = vkCreateDescriptorSetLayout;
        backendContext->vkFunctionTable.vkCreateBuffer = vkCreateBuffer;
        backendContext->vkFunctionTable.vkCreateImage = vkCreateImage;
        backendContext->vkFunctionTable.vkCreateImageView = vkCreateImageView;
        backendContext->vkFunctionTable.vkCreateShaderModule = vkCreateShaderModule;
        backendContext->vkFunctionTable.vkCreatePipelineLayout = vkCreatePipelineLayout;
        backendContext->vkFunctionTable.vkCreateComputePipelines = vkCreateComputePipelines;
        backendContext->vkFunctionTable.vkCreateGraphicsPipelines = vkCreateGraphicsPipelines;
        backendContext->vkFunctionTable.vkCreateRenderPass = vkCreateRenderPass;
        backendContext->vkFunctionTable.vkCreateFramebuffer = vkCreateFramebuffer;
        backendContext->vkFunctionTable.vkDestroyPipelineLayout = vkDestroyPipelineLayout;
        backendContext->vkFunctionTable.vkDestroyPipeline = vkDestroyPipeline;
        backendContext->vkFunctionTable.vkDestroyRenderPass = vkDestroyRenderPass;
        backendContext->vkFunctionTable.vkDestroyFramebuffer = vkDestroyFramebuffer;
        backendContext->vkFunctionTable.vkDestroyImage = vkDestroyImage;
        backendContext->vkFunctionTable.vkDestroyImageView = vkDestroyImageView;
        backendContext->vkFunctionTable.vkDestroyBuffer = vkDestroyBuffer;
        backendContext->vkFunctionTable.vkDestroyDescriptorSetLayout = vkDestroyDescriptorSetLayout;
        backendContext->vkFunctionTable.vkDestroyDescriptorPool = vkDestroyDescriptorPool;
        backendContext->vkFunctionTable.vkDestroySampler = vkDestroySampler;
        backendContext->vkFunctionTable.vkDestroyShaderModule = vkDestroyShaderModule;
        backendContext->vkFunctionTable.vkGetBufferMemoryRequirements = vkGetBufferMemoryRequirements;
        backendContext->vkFunctionTable.vkGetImageMemoryRequirements = vkGetImageMemoryRequirements;
        backendContext->vkFunctionTable.vkAllocateDescriptorSets = vkAllocateDescriptorSets;
        backendContext->vkFunctionTable.vkAllocateMemory = vkAllocateMemory;
        backendContext->vkFunctionTable.vkFreeMemory = vkFreeMemory;
        backendContext->vkFunctionTable.vkMapMemory = vkMapMemory;
        backendContext->vkFunctionTable.vkUnmapMemory = vkUnmapMemory;
        backendContext->vkFunctionTable.vkBindBufferMemory = vkBindBufferMemory;
        backendContext->vkFunctionTable.vkBindImageMemory = vkBindImageMemory;
        backendContext->vkFunctionTable.vkUpdateDescriptorSets = vkUpdateDescriptorSets;
        backendContext->vkFunctionTable.vkCmdPipelineBarrier = vkCmdPipelineBarrier;
        backendContext->vkFunctionTable.vkCmdBindPipeline = vkCmdBindPipeline;
        backendContext->vkFunctionTable.vkCmdBindDescriptorSets = vkCmdBindDescriptorSets;
        backendContext->vkFunctionTable.vkCmdDispatch = vkCmdDispatch;
        backendContext->vkFunctionTable.vkCmdDispatchIndirect = vkCmdDispatchIndirect;
        backendContext->vkFunctionTable.vkCmdCopyBuffer = vkCmdCopyBuffer;
        backendContext->vkFunctionTable.vkCmdCopyImage = vkCmdCopyImage;
        backendContext->vkFunctionTable.vkCmdCopyBufferToImage = vkCmdCopyBufferToImage;
        backendContext->vkFunctionTable.vkCmdClearColorImage = vkCmdClearColorImage;
        backendContext->vkFunctionTable.vkCmdFillBuffer = vkCmdFillBuffer;
        backendContext->vkFunctionTable.vkCmdBeginRenderPass = vkCmdBeginRenderPass;
        backendContext->vkFunctionTable.vkCmdEndRenderPass = vkCmdEndRenderPass;
        backendContext->vkFunctionTable.vkCmdDraw = vkCmdDraw;
        backendContext->vkFunctionTable.vkCmdWriteTimestamp = vkCmdWriteTimestamp;
#else
        // load vulkan functions
        backendContext->vkFunctionTable.vkSetDebugUtilsObjectNameEXT = (PFN_vkSetDebugUtilsObjectNameEXT)vkDeviceContext->vkDeviceProcAddr(backendContext->device, "vkSetDebugUtilsObjectNameEXT");
        backendContext->vkFunctionTable.vkFlushMappedMemoryRanges = (PFN_vkFlushMappedMemoryRanges)vkDeviceContext->vkDeviceProcAddr(backendContext->device, "vkFlushMappedMemoryRanges");
        backendContext->vkFunctionTable.vkCreateDescriptorPool = (PFN_vkCreateDescriptorPool)vkDeviceContext->vkDeviceProcAddr(backendContext->device, "vkCreateDescriptorPool");
        backendContext->vkFunctionTable.vkCreateSampler = (PFN_vkCreateSampler)vkDeviceContext->vkDeviceProcAddr(backendContext->device, "vkCreateSampler");
        backendContext->vkFunctionTable.vkCreateDescriptorSetLayout = (PFN_vkCreateDescriptorSetLayout)vkDeviceContext->vkDeviceProcAddr(backendContext->device, "vkCreateDescriptorSetLayout");
        backendContext->vkFunctionTable.vkCreateBuffer = (PFN_vkCreateBuffer)vkDeviceContext->vkDeviceProcAddr(backendContext->device, "vkCreateBuffer");
        backendContext->vkFunctionTable.vkCreateImage = (PFN_vkCreateImage)vkDeviceContext->vkDeviceProcAddr(backendContext->device, "vkCreateImage");
        backendContext->vkFunctionTable.vkCreateImageView = (PFN_vkCreateImageView)vkDeviceContext->vkDeviceProcAddr(backendContext->device, "vkCreateImageView");
        backendContext->vkFunctionTable.vkCreateShaderModule = (PFN_vkCreateShaderModule)vkDeviceContext->vkDeviceProcAddr(backendContext->device, "vkCreateShaderModule");
        backendContext->vkFunctionTable.vkCreatePipelineLayout = (PFN_vkCreatePipelineLayout)vkDeviceContext->vkDeviceProcAddr(backendContext->device, "vkCreatePipelineLayout");
        backendContext->vkFunctionTable.vkCreateComputePipelines = (PFN_vkCreateComputePipelines)vkDeviceContext->vkDeviceProcAddr(backendContext->device, "vkCreateComputePipelines");
        backendContext->vkFunctionTable.vkCreateGraphicsPipelines = (PFN_vkCreateGraphicsPipelines)vkDeviceContext->vkDeviceProcAddr(backendContext->device, "vkCreateGraphicsPipelines");
        backendContext->vkFunctionTable.vkCreateRenderPass = (PFN_vkCreateRenderPass)vkDeviceContext->vkDeviceProcAddr(backendContext->device, "vkCreateRenderPass");
        backendContext->vkFunctionTable.vkCreateFramebuffer = (PFN_vkCreateFramebuffer)vkDeviceContext->vkDeviceProcAddr(backendContext->device, "vkCreateFramebuffer");
        backendContext->vkFunctionTable.vkDestroyPipelineLayout = (PFN_vkDestroyPipelineLayout)vkDeviceContext->vkDeviceProcAddr(backendContext->device, "vkDestroyPipelineLayout");
        backendContext->vkFunctionTable.vkDestroyPipeline = (PFN_vkDestroyPipeline)vkDeviceContext->vkDeviceProcAddr(backendContext->device, "vkDestroyPipeline");
        backendContext->vkFunctionTable.vkDestroyRenderPass = (PFN_vkDestroyRenderPass)vkDeviceContext->vkDeviceProcAddr(backendContext->device, "vkDestroyRenderPass");
        backendContext->vkFunctionTable.vkDestroyFramebuffer = (PFN_vkDestroyFramebuffer)vkDeviceContext->vkDeviceProcAddr(backendContext->device, "vkDestroyFramebuffer");
        backendContext->vkFunctionTable.vkDestroyImage = (PFN_vkDestroyImage)vkDeviceContext->vkDeviceProcAddr(backendContext->device, "vkDestroyImage");
        backendContext->vkFunctionTable.vkDestroyImageView = (PFN_vkDestroyImageView)vkDeviceContext->vkDeviceProcAddr(backendContext->device, "vkDestroyImageView");
        backendContext->vkFunctionTable.vkDestroyBuffer = (PFN_vkDestroyBuffer)vkDeviceContext->vkDeviceProcAddr(backendContext->device, "vkDestroyBuffer");
        backendContext->vkFunctionTable.vkDestroyDescriptorSetLayout = (PFN_vkDestroyDescriptorSetLayout)vkDeviceContext->vkDeviceProcAddr(backendContext->device, "vkDestroyDescriptorSetLayout");
        backendContext->vkFunctionTable.vkDestroyDescriptorPool = (PFN_vkDestroyDescriptorPool)vkDeviceContext->vkDeviceProcAddr(backendContext->device, "vkDestroyDescriptorPool");
        backendContext->vkFunctionTable.vkDestroySampler = (PFN_vkDestroySampler)vkDeviceContext->vkDeviceProcAddr(backendContext->device, "vkDestroySampler");
        backendContext->vkFunctionTable.vkDestroyShaderModule = (PFN_vkDestroyShaderModule)vkDeviceContext->vkDeviceProcAddr(backendContext->device, "vkDestroyShaderModule");
        backendContext->vkFunctionTable.vkGetBufferMemoryRequirements = (PFN_vkGetBufferMemoryRequirements)vkDeviceContext->vkDeviceProcAddr(backendContext->device, "vkGetBufferMemoryRequirements");
        backendContext->vkFunctionTable.vkGetImageMemoryRequirements = (PFN_vkGetImageMemoryRequirements)vkDeviceContext->vkDeviceProcAddr(backendContext->device, "vkGetImageMemoryRequirements");
        backendContext->vkFunctionTable.vkAllocateDescriptorSets = (PFN_vkAllocateDescriptorSets)vkDeviceContext->vkDeviceProcAddr(backendContext->device, "vkAllocateDescriptorSets");
        backendContext->vkFunctionTable.vkAllocateMemory = (PFN_vkAllocateMemory)vkDeviceContext->vkDeviceProcAddr(backendContext->device, "vkAllocateMemory");
        backendContext->vkFunctionTable.vkFreeMemory = (PFN_vkFreeMemory)vkDeviceContext->vkDeviceProcAddr(backendContext->device, "vkFreeMemory");
        backendContext->vkFunctionTable.vkMapMemory = (PFN_vkMapMemory)vkDeviceContext->vkDeviceProcAddr(backendContext->device, "vkMapMemory");
        backendContext->vkFunctionTable.vkUnmapMemory = (PFN_vkUnmapMemory)vkDeviceContext->vkDeviceProcAddr(backendContext->device, "vkUnmapMemory");
        backendContext->vkFunctionTable.vkBindBufferMemory = (PFN_vkBindBufferMemory)vkDeviceContext->vkDeviceProcAddr(backendContext->device, "vkBindBufferMemory");
        backendContext->vkFunctionTable.vkBindImageMemory = (PFN_vkBindImageMemory)vkDeviceContext->vkDeviceProcAddr(backendContext->device, "vkBindImageMemory");
        backendContext->vkFunctionTable.vkUpdateDescriptorSets = (PFN_vkUpdateDescriptorSets)vkDeviceContext->vkDeviceProcAddr(backendContext->device, "vkUpdateDescriptorSets");
        backendContext->vkFunctionTable.vkCmdPipelineBarrier = (PFN_vkCmdPipelineBarrier)vkDeviceContext->vkDeviceProcAddr(backendContext->device, "vkCmdPipelineBarrier");
        backendContext->vkFunctionTable.vkCmdBindPipeline = (PFN_vkCmdBindPipeline)vkDeviceContext->vkDeviceProcAddr(backendContext->device, "vkCmdBindPipeline");
        backendContext->vkFunctionTable.vkCmdBindDescriptorSets = (PFN_vkCmdBindDescriptorSets)vkDeviceContext->vkDeviceProcAddr(backendContext->device, "vkCmdBindDescriptorSets");
        backendContext->vkFunctionTable.vkCmdDispatch = (PFN_vkCmdDispatch)vkDeviceContext->vkDeviceProcAddr(backendContext->device, "vkCmdDispatch");
        backendContext->vkFunctionTable.vkCmdDispatchIndirect = (PFN_vkCmdDispatchIndirect)vkDeviceContext->vkDeviceProcAddr(backendContext->device, "vkCmdDispatchIndirect");
        backendContext->vkFunctionTable.vkCmdCopyBuffer = (PFN_vkCmdCopyBuffer)vkDeviceContext->vkDeviceProcAddr(backendContext->device, "vkCmdCopyBuffer");
        backendContext->vkFunctionTable.vkCmdCopyImage = (PFN_vkCmdCopyImage)vkDeviceContext->vkDeviceProcAddr(backendContext->device, "vkCmdCopyImage");
        backendContext->vkFunctionTable.vkCmdCopyBufferToImage = (PFN_vkCmdCopyBufferToImage)vkDeviceContext->vkDeviceProcAddr(backendContext->device, "vkCmdCopyBufferToImage");
        backendContext->vkFunctionTable.vkCmdClearColorImage = (PFN_vkCmdClearColorImage)vkDeviceContext->vkDeviceProcAddr(backendContext->device, "vkCmdClearColorImage");
        backendContext->vkFunctionTable.vkCmdFillBuffer = (PFN_vkCmdFillBuffer)vkDeviceContext->vkDeviceProcAddr(backendContext->device, "vkCmdFillBuffer");
        backendContext->vkFunctionTable.vkCmdBeginRenderPass = (PFN_vkCmdBeginRenderPass)vkDeviceContext->vkDeviceProcAddr(backendContext->device, "vkCmdBeginRenderPass");
        backendContext->vkFunctionTable.vkCmdEndRenderPass = (PFN_vkCmdEndRenderPass)vkDeviceContext->vkDeviceProcAddr(backendContext->device, "vkCmdEndRenderPass");
        backendContext->vkFunctionTable.vkCmdDraw = (PFN_vkCmdDraw)vkDeviceContext->vkDeviceProcAddr(backendContext->device, "vkCmdDraw");
        backendContext->vkFunctionTable.vkCmdWriteTimestamp = (PFN_vkCmdWriteTimestamp)vkDeviceContext->vkDeviceProcAddr(backendContext->device, "vkCmdWriteTimestamp");
#if defined(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME)
        backendContext->vkFunctionTable.vkCmdPushDescriptorSetKHR = (PFN_vkCmdPushDescriptorSetKHR)vkDeviceContext->vkDeviceProcAddr(backendContext->device, "vkCmdPushDescriptorSetKHR");
#endif
#endif // FFXM_VKLOADER_VOLK

        // enumerate all the device extensions
        backendContext->numDeviceExtensions = 0;
        vkEnumerateDeviceExtensionProperties(backendContext->physicalDevice, nullptr, &backendContext->numDeviceExtensions, nullptr);
        vkEnumerateDeviceExtensionProperties(backendContext->physicalDevice, nullptr, &backendContext->numDeviceExtensions, backendContext->extensionProperties);

        // Probe optional Tier 2 device extensions (push descriptors & QCOM image processing / blockMatch).
        backendContext->pushDescriptorSupported = false;
        backendContext->maxPushDescriptors = 0;
        backendContext->qcomImageProcessingSupported = false;
        backendContext->qcomImageProcessing2Supported = false;
        for (FfxmUInt32 extIdx = 0; extIdx < backendContext->numDeviceExtensions; ++extIdx) {
            const char* extName = backendContext->extensionProperties[extIdx].extensionName;
#if defined(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME)
            if (strcmp(extName, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME) == 0 &&
                backendContext->vkFunctionTable.vkCmdPushDescriptorSetKHR != nullptr) {
                VkPhysicalDevicePushDescriptorPropertiesKHR pushProps = {};
                pushProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PUSH_DESCRIPTOR_PROPERTIES_KHR;
                VkPhysicalDeviceProperties2 props2 = {};
                props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
                props2.pNext = &pushProps;
                vkGetPhysicalDeviceProperties2(backendContext->physicalDevice, &props2);
                if (pushProps.maxPushDescriptors > 0) {
                    backendContext->pushDescriptorSupported = true;
                    backendContext->maxPushDescriptors = pushProps.maxPushDescriptors;
                }
            }
#endif
#if defined(VK_QCOM_IMAGE_PROCESSING_EXTENSION_NAME)
            if (strcmp(extName, VK_QCOM_IMAGE_PROCESSING_EXTENSION_NAME) == 0) {
                backendContext->qcomImageProcessingSupported = true;
            }
#endif
#if defined(VK_QCOM_IMAGE_PROCESSING_2_EXTENSION_NAME)
            if (strcmp(extName, VK_QCOM_IMAGE_PROCESSING_2_EXTENSION_NAME) == 0) {
                backendContext->qcomImageProcessing2Supported = true;
            }
#endif
        }

        VkPhysicalDeviceProperties2 deviceProps2 = {};
        deviceProps2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        vkGetPhysicalDeviceProperties2(backendContext->physicalDevice, &deviceProps2);
        backendContext->nonCoherentAtomSize =
            deviceProps2.properties.limits.nonCoherentAtomSize > 0 ? deviceProps2.properties.limits.nonCoherentAtomSize : 1;

        // create a global descriptor pool to hold all descriptors we'll need
        VkDescriptorPoolCreateInfo descriptorPoolCreateInfo = {};
        VkDescriptorPoolSize poolSizes[] = {
            { VK_DESCRIPTOR_TYPE_SAMPLER, s_MaxEffectContexts * FFXM_MAX_RESOURCE_COUNT * FFXM_MAX_PASS_COUNT * FFXM_MAX_QUEUED_FRAMES },
            { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, s_MaxEffectContexts * FFXM_MAX_RESOURCE_COUNT * FFXM_MAX_PASS_COUNT * FFXM_MAX_QUEUED_FRAMES },
            { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, s_MaxEffectContexts * FFXM_MAX_RESOURCE_COUNT * FFXM_MAX_PASS_COUNT * FFXM_MAX_QUEUED_FRAMES },
            { VK_DESCRIPTOR_TYPE_SAMPLER, s_MaxEffectContexts * FFXM_MAX_RESOURCE_COUNT * FFXM_MAX_PASS_COUNT * FFXM_MAX_QUEUED_FRAMES  },
            { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, s_MaxEffectContexts * FFXM_MAX_RESOURCE_COUNT * FFXM_MAX_PASS_COUNT * FFXM_MAX_QUEUED_FRAMES },
        };

        descriptorPoolCreateInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        descriptorPoolCreateInfo.pNext = nullptr;
        descriptorPoolCreateInfo.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
        descriptorPoolCreateInfo.poolSizeCount = 5;
        descriptorPoolCreateInfo.pPoolSizes = poolSizes;
        descriptorPoolCreateInfo.maxSets = s_MaxEffectContexts * FFXM_MAX_PASS_COUNT * FFXM_MAX_QUEUED_FRAMES;

        if (backendContext->vkFunctionTable.vkCreateDescriptorPool(backendContext->device, &descriptorPoolCreateInfo, nullptr, &backendContext->descriptorPool) != VK_SUCCESS) {
            return FFXM_ERROR_BACKEND_API_ERROR;
        }

        bool ringBufferMapped = false;
        auto cleanupPartialBackendResources = [&]() {
            if (ringBufferMapped && backendContext->ringBufferMemory != VK_NULL_HANDLE) {
                backendContext->vkFunctionTable.vkUnmapMemory(backendContext->device, backendContext->ringBufferMemory);
                ringBufferMapped = false;
            }
            for (FfxmUInt32 j = 0; j < FFXM_RING_BUFFER_SIZE * s_MaxEffectContexts; ++j) {
                BackendContext_VK::UniformBuffer& ub = backendContext->pRingBuffer[j];
                if (ub.bufferResource != VK_NULL_HANDLE) {
                    backendContext->vkFunctionTable.vkDestroyBuffer(backendContext->device, ub.bufferResource, VK_NULL_HANDLE);
                    ub.bufferResource = VK_NULL_HANDLE;
                }
                ub.pData = nullptr;
            }
            if (backendContext->ringBufferMemory != VK_NULL_HANDLE) {
                backendContext->vkFunctionTable.vkFreeMemory(backendContext->device, backendContext->ringBufferMemory, VK_NULL_HANDLE);
                backendContext->ringBufferMemory = VK_NULL_HANDLE;
            }
            if (backendContext->descriptorPool != VK_NULL_HANDLE) {
                backendContext->vkFunctionTable.vkDestroyDescriptorPool(backendContext->device, backendContext->descriptorPool, VK_NULL_HANDLE);
                backendContext->descriptorPool = VK_NULL_HANDLE;
            }
        };

        // allocate ring buffer of uniform buffers
        {
            for (FfxmUInt32 i = 0; i < FFXM_RING_BUFFER_SIZE * s_MaxEffectContexts; i++)
            {
                BackendContext_VK::UniformBuffer& uBuffer = backendContext->pRingBuffer[i];
                VkBufferCreateInfo bufferInfo = {};
                bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
                bufferInfo.size = FFXM_BUFFER_SIZE;
                bufferInfo.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
                bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

                if (backendContext->vkFunctionTable.vkCreateBuffer(backendContext->device, &bufferInfo, NULL, &uBuffer.bufferResource) != VK_SUCCESS) {
                    cleanupPartialBackendResources();
                    return FFXM_ERROR_BACKEND_API_ERROR;
                }
            }

            // allocate memory block for all uniform buffers
            VkMemoryRequirements memRequirements = {};
            backendContext->vkFunctionTable.vkGetBufferMemoryRequirements(backendContext->device, backendContext->pRingBuffer[0].bufferResource, &memRequirements);

            VkMemoryPropertyFlags requiredMemoryProperties = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;

            VkMemoryAllocateInfo allocInfo{};
            allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
            allocInfo.allocationSize = s_MaxEffectContexts * FFXM_RING_BUFFER_MEM_BLOCK_SIZE;
            allocInfo.memoryTypeIndex = findMemoryTypeIndex(backendContext->physicalDevice, memRequirements, requiredMemoryProperties, backendContext->ringBufferMemoryProperties);

            if (allocInfo.memoryTypeIndex == UINT32_MAX) {
                requiredMemoryProperties = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
                allocInfo.memoryTypeIndex = findMemoryTypeIndex(backendContext->physicalDevice, memRequirements, requiredMemoryProperties, backendContext->ringBufferMemoryProperties);

                if (allocInfo.memoryTypeIndex == UINT32_MAX) {
                    cleanupPartialBackendResources();
                    return FFXM_ERROR_BACKEND_API_ERROR;
                }
            }

            VkResult result = backendContext->vkFunctionTable.vkAllocateMemory(backendContext->device, &allocInfo, nullptr, &backendContext->ringBufferMemory);

            if (result != VK_SUCCESS) {
                cleanupPartialBackendResources();
                switch (result) {
                case(VK_ERROR_OUT_OF_HOST_MEMORY):
                case(VK_ERROR_OUT_OF_DEVICE_MEMORY):
                    return FFXM_ERROR_OUT_OF_MEMORY;
                default:
                    return FFXM_ERROR_BACKEND_API_ERROR;
                }
            }

            // map the memory block
            uint8_t* pData = nullptr;

            if (backendContext->vkFunctionTable.vkMapMemory(backendContext->device, backendContext->ringBufferMemory, 0, s_MaxEffectContexts * FFXM_RING_BUFFER_MEM_BLOCK_SIZE, 0, reinterpret_cast<void**>(&pData)) != VK_SUCCESS) {
                cleanupPartialBackendResources();
                return FFXM_ERROR_BACKEND_API_ERROR;
            }
            ringBufferMapped = true;

            // bind each FFXM_BUFFER_SIZE-byte block to the ubos
            for (FfxmUInt32 i = 0; i < s_MaxEffectContexts * FFXM_RING_BUFFER_SIZE; i++)
            {
                BackendContext_VK::UniformBuffer& uBuffer = backendContext->pRingBuffer[i];

                // get the buffer memory requirements for each buffer object to silence validation errors
                VkMemoryRequirements memRequirements = {};
                backendContext->vkFunctionTable.vkGetBufferMemoryRequirements(backendContext->device, uBuffer.bufferResource, &memRequirements);

                uBuffer.pData = pData + FFXM_BUFFER_SIZE * i;

                if (backendContext->vkFunctionTable.vkBindBufferMemory(backendContext->device, uBuffer.bufferResource, backendContext->ringBufferMemory, FFXM_BUFFER_SIZE * i) != VK_SUCCESS) {
                    cleanupPartialBackendResources();
                    return FFXM_ERROR_BACKEND_API_ERROR;
                }
            }
        }
    }

    // Find an available context slot before mutating refcount
    FfxmUInt32 freeSlot = s_MaxEffectContexts;
    for (FfxmUInt32 i = 0; i < s_MaxEffectContexts; ++i)
    {
        if (!backendContext->pEffectContexts[i].active)
        {
            freeSlot = i;
            break;
        }
    }

    if (freeSlot >= s_MaxEffectContexts)
    {
        return FFXM_ERROR_INSUFFICIENT_MEMORY;
    }

    // Increment the ref count
    ++s_BackendRefCount;

    *effectContextId = freeSlot;

    // Reset everything accordingly
    BackendContext_VK::EffectContext& effectContext = backendContext->pEffectContexts[freeSlot];
    effectContext.active = true;
    // Reserve slot (freeSlot * FFXM_MAX_RESOURCE_COUNT) as the null sentinel (index 0 for ctx 0)
    // so RegisterResourceVK(nullptr) never aliases a real static resource.
    const FfxmUInt32 nullSlot = freeSlot * FFXM_MAX_RESOURCE_COUNT;
    backendContext->pResources[nullSlot] = {};
    backendContext->pResources[nullSlot].srvViewIndex = -1;
    backendContext->pResources[nullSlot].uavViewIndex = -1;
    backendContext->pResources[nullSlot].aliasingHeapIndex = -1;
    effectContext.nextStaticResource = nullSlot + 1;
    effectContext.nextDynamicResource = getDynamicResourcesStartIndex(freeSlot);
    effectContext.nextStaticResourceView = (freeSlot * FFXM_MAX_QUEUED_FRAMES * FFXM_MAX_RESOURCE_COUNT * 2);
    for (FfxmUInt32 frameIndex = 0; frameIndex < FFXM_MAX_QUEUED_FRAMES; ++frameIndex)
    {
        effectContext.nextDynamicResourceView[frameIndex] = getDynamicResourceViewsStartIndex(freeSlot, frameIndex);
    }
    effectContext.dispatchStartDynamicResourceView = getDynamicResourceViewsStartIndex(freeSlot, 0);
    effectContext.nextPipelineLayout = (freeSlot * FFXM_MAX_PASS_COUNT);
    effectContext.frameIndex = 0;
    effectContext.isEndOfUpscaler = false;
    effectContext.executionSucceeded = false;

    return FFXM_OK;
}

FfxmErrorCode GetDeviceCapabilitiesVK(FfxmInterface* backendInterface, FfxmDeviceCapabilities* deviceCapabilities)
{
    FFXM_RETURN_ON_ERROR(backendInterface != nullptr, FFXM_ERROR_INVALID_POINTER);
    FFXM_RETURN_ON_ERROR(deviceCapabilities != nullptr, FFXM_ERROR_INVALID_POINTER);
    FFXM_RETURN_ON_ERROR(backendInterface->scratchBuffer != nullptr, FFXM_ERROR_INVALID_POINTER);

    // Backend context must be created before querying device capabilities
    FFXM_RETURN_ON_ERROR(s_BackendRefCount > 0, FFXM_ERROR_BACKEND_API_ERROR);

    BackendContext_VK* backendContext = (BackendContext_VK*)backendInterface->scratchBuffer;
    FFXM_RETURN_ON_ERROR(backendContext->physicalDevice != VK_NULL_HANDLE, FFXM_ERROR_BACKEND_API_ERROR);

    // no shader model in vulkan so assume the minimum
    deviceCapabilities->minimumSupportedShaderModel = FFXM_SHADER_MODEL_5_1;
    deviceCapabilities->waveLaneCountMin = 32;
    deviceCapabilities->waveLaneCountMax = 32;
    deviceCapabilities->fp16Supported = false;
    deviceCapabilities->raytracingSupported = false;
    deviceCapabilities->computeQuadSupported = backendContext->computeQuadSupported;
    deviceCapabilities->pushDescriptorSupported = backendContext->pushDescriptorSupported;
    deviceCapabilities->qcomImageProcessingSupported = backendContext->qcomImageProcessingSupported;
    deviceCapabilities->qcomImageProcessing2Supported = backendContext->qcomImageProcessing2Supported;

    const VkFormatFeatureFlags requiredStorageAndSampled =
        VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
    VkFormatProperties fmtProps = {};
    vkGetPhysicalDeviceFormatProperties(backendContext->physicalDevice, VK_FORMAT_B10G11R11_UFLOAT_PACK32, &fmtProps);
    deviceCapabilities->r11g11b10StorageSupported =
        (fmtProps.optimalTilingFeatures & requiredStorageAndSampled) == requiredStorageAndSampled &&
        (fmtProps.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0;

    fmtProps = {};
    vkGetPhysicalDeviceFormatProperties(backendContext->physicalDevice, VK_FORMAT_R8G8_UNORM, &fmtProps);
    deviceCapabilities->rg8UnormStorageSupported =
        (fmtProps.optimalTilingFeatures & requiredStorageAndSampled) == requiredStorageAndSampled &&
        (fmtProps.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0;

    // check if extensions are enabled

    for (FfxmUInt32 i = 0; i < backendContext->numDeviceExtensions; i++)
    {
        if (strcmp(backendContext->extensionProperties[i].extensionName, VK_EXT_SUBGROUP_SIZE_CONTROL_EXTENSION_NAME) == 0)
        {
            // check if we the max subgroup size allows us to use wave64
            VkPhysicalDeviceSubgroupSizeControlProperties subgroupSizeControlProperties = {};
            subgroupSizeControlProperties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_PROPERTIES;

            VkPhysicalDeviceProperties2 deviceProperties2 = {};
            deviceProperties2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
            deviceProperties2.pNext = &subgroupSizeControlProperties;
            vkGetPhysicalDeviceProperties2(backendContext->physicalDevice, &deviceProperties2);

            deviceCapabilities->waveLaneCountMin = subgroupSizeControlProperties.minSubgroupSize;
            deviceCapabilities->waveLaneCountMax = subgroupSizeControlProperties.maxSubgroupSize;
        }
        if (strcmp(backendContext->extensionProperties[i].extensionName, VK_KHR_SHADER_FLOAT16_INT8_EXTENSION_NAME) == 0)
        {
            // check for fp16 support
            VkPhysicalDeviceShaderFloat16Int8Features shaderFloat18Int8Features = {};
            shaderFloat18Int8Features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES;

            VkPhysicalDeviceFeatures2 physicalDeviceFeatures2 = {};
            physicalDeviceFeatures2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
            physicalDeviceFeatures2.pNext = &shaderFloat18Int8Features;

            vkGetPhysicalDeviceFeatures2(backendContext->physicalDevice, &physicalDeviceFeatures2);

            deviceCapabilities->fp16Supported = (bool)shaderFloat18Int8Features.shaderFloat16;
        }
        if (strcmp(backendContext->extensionProperties[i].extensionName, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME) == 0)
        {
            // check for ray tracing support
            VkPhysicalDeviceAccelerationStructureFeaturesKHR accelerationStructureFeatures = {};
            accelerationStructureFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR;

            VkPhysicalDeviceFeatures2 physicalDeviceFeatures2 = {};
            physicalDeviceFeatures2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
            physicalDeviceFeatures2.pNext = &accelerationStructureFeatures;

            vkGetPhysicalDeviceFeatures2(backendContext->physicalDevice, &physicalDeviceFeatures2);

            deviceCapabilities->raytracingSupported = (bool)accelerationStructureFeatures.accelerationStructure;
        }
    }

    return FFXM_OK;
}

FfxmErrorCode DestroyBackendContextVK(FfxmInterface* backendInterface, FfxmUInt32 effectContextId)
{
    FFXM_ASSERT(NULL != backendInterface);
    BackendContext_VK* backendContext = (BackendContext_VK*)backendInterface->scratchBuffer;

    // Delete any resources allocated by this context
    BackendContext_VK::EffectContext& effectContext = backendContext->pEffectContexts[effectContextId];
	for(FfxmUInt32 currentStaticResourceIndex = effectContextId * FFXM_MAX_RESOURCE_COUNT + 1; currentStaticResourceIndex < effectContext.nextStaticResource; ++currentStaticResourceIndex)
	{

        if (backendContext->pResources[currentStaticResourceIndex].imageResource != VK_NULL_HANDLE) {
            FFXM_ASSERT_MESSAGE(false, "ffxmInterface: Vulkan: SDK Resource was not destroyed prior to destroying the backend context. There is a resource leak.");
            FfxmResourceInternal internalResource = { (FfxmInt32)currentStaticResourceIndex };
            DestroyResourceVK(backendInterface, internalResource);
        }
    }

    for (FfxmUInt32 frameIndex = 0; frameIndex < FFXM_MAX_QUEUED_FRAMES; ++frameIndex)
        destroyDynamicViews(backendContext, effectContextId, frameIndex);

    // Free up for use by another context
    effectContext.nextStaticResource = 0;
    effectContext.active = false;

    effectContext.isEndOfUpscaler = false;

    // Decrement ref count
    --s_BackendRefCount;

    if (!s_BackendRefCount) {

        // clean up descriptor pool
        backendContext->vkFunctionTable.vkDestroyDescriptorPool(backendContext->device, backendContext->descriptorPool, VK_NULL_HANDLE);
        backendContext->descriptorPool = VK_NULL_HANDLE;

        // clean up ring buffer & memory
        for (FfxmUInt32 i = 0; i < s_MaxEffectContexts * FFXM_RING_BUFFER_SIZE; i++) {
            BackendContext_VK::UniformBuffer& uBuffer = backendContext->pRingBuffer[i];
            backendContext->vkFunctionTable.vkDestroyBuffer(backendContext->device, uBuffer.bufferResource, VK_NULL_HANDLE);
            uBuffer.bufferResource = VK_NULL_HANDLE;
            uBuffer.pData = VK_NULL_HANDLE;
        }

        backendContext->vkFunctionTable.vkUnmapMemory(backendContext->device, backendContext->ringBufferMemory);
        backendContext->vkFunctionTable.vkFreeMemory(backendContext->device, backendContext->ringBufferMemory, VK_NULL_HANDLE);
        backendContext->ringBufferMemory = VK_NULL_HANDLE;

        // Clear dynamic image view cache and free aliasing heaps
        if (backendContext->extras) {
            clearImageViewCache(backendContext, VK_NULL_HANDLE);
            for (AliasingHeap& heap : backendContext->extras->aliasingHeaps) {
                if (heap.memory != VK_NULL_HANDLE) {
                    backendContext->vkFunctionTable.vkFreeMemory(backendContext->device, heap.memory, VK_NULL_HANDLE);
                    heap.memory = VK_NULL_HANDLE;
                }
            }
            backendContext->extras->aliasingHeaps.clear();
            delete backendContext->extras;
            backendContext->extras = nullptr;
        }
        backendContext->pipelineCache = VK_NULL_HANDLE;

        if (backendContext->device != VK_NULL_HANDLE)
            backendContext->device = VK_NULL_HANDLE;
    }

    return FFXM_OK;
}

// create a internal resource that will stay alive until effect gets shut down
FfxmErrorCode CreateResourceVK(
    FfxmInterface* backendInterface,
    const FfxmCreateResourceDescription* createResourceDescription,
    FfxmUInt32 effectContextId,
    FfxmResourceInternal* outResource)
{
    FFXM_ASSERT(NULL != backendInterface);
    FFXM_ASSERT(NULL != createResourceDescription);
    FFXM_ASSERT(NULL != outResource);

    BackendContext_VK* backendContext = (BackendContext_VK*)backendInterface->scratchBuffer;
    BackendContext_VK::EffectContext& effectContext = backendContext->pEffectContexts[effectContextId];
    VkDevice vkDevice = backendContext->device;

    FFXM_ASSERT(VK_NULL_HANDLE != vkDevice);

    VkMemoryPropertyFlags requiredMemoryProperties;
    if (createResourceDescription->heapType == FFXM_HEAP_TYPE_UPLOAD)
        requiredMemoryProperties = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    else
        requiredMemoryProperties = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;

    // Setup the resource description
    FfxmResourceDescription resourceDesc = createResourceDescription->resourceDescription;

    if (resourceDesc.mipCount == 0) {
        resourceDesc.mipCount = (FfxmUInt32)(1 + floor(log2(FFXM_MAXIMUM(FFXM_MAXIMUM(createResourceDescription->resourceDescription.width,
            createResourceDescription->resourceDescription.height), createResourceDescription->resourceDescription.depth))));
    }

    FFXM_ASSERT(effectContext.nextStaticResource + 1 < effectContext.nextDynamicResource);
    outResource->internalIndex = effectContext.nextStaticResource++;
    BackendContext_VK::Resource* backendResource = &backendContext->pResources[outResource->internalIndex];
    backendResource->undefined = true;  // A flag to make sure the first barrier for this image resource always uses an src layout of undefined
    backendResource->committedUndefined = true;
    backendResource->dynamic = false;   // Not a dynamic resource (need to track them separately for image views)
    backendResource->resourceDescription = resourceDesc;

    const FfxmResourceStates resourceState = (createResourceDescription->initData && (createResourceDescription->heapType != FFXM_HEAP_TYPE_UPLOAD)) ? FFXM_RESOURCE_STATE_COPY_DEST : createResourceDescription->initalState;
    backendResource->initialState = resourceState;
    backendResource->currentState = resourceState;
    backendResource->committedState = resourceState;

#ifdef _DEBUG
    ffxmNarrowAscii(backendResource->resourceName, createResourceDescription->name);
#endif

    VkMemoryRequirements memRequirements = {};

    switch (createResourceDescription->resourceDescription.type)
    {
    case FFXM_RESOURCE_TYPE_BUFFER:
    {
        VkBufferCreateInfo bufferInfo = {};
        bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bufferInfo.size = createResourceDescription->resourceDescription.width;
        bufferInfo.usage = ffxmGetVKBufferUsageFlagsFromResourceUsage(resourceDesc.usage);
        bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

        if (createResourceDescription->initData)
            bufferInfo.usage |= VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;

        if (backendContext->vkFunctionTable.vkCreateBuffer(backendContext->device, &bufferInfo, NULL, &backendResource->bufferResource) != VK_SUCCESS) {
            --effectContext.nextStaticResource;
            outResource->internalIndex = -1;
            return FFXM_ERROR_BACKEND_API_ERROR;
        }

#ifdef _DEBUG
        setVKObjectName(backendContext->vkFunctionTable, backendContext->device, VK_OBJECT_TYPE_BUFFER, (uint64_t)backendResource->bufferResource, backendResource->resourceName);
#endif

        backendContext->vkFunctionTable.vkGetBufferMemoryRequirements(backendContext->device, backendResource->bufferResource, &memRequirements);

        auto rollbackBuffer = [&]() {
            if (backendResource->bufferResource != VK_NULL_HANDLE) {
                backendContext->vkFunctionTable.vkDestroyBuffer(backendContext->device, backendResource->bufferResource, nullptr);
                backendResource->bufferResource = VK_NULL_HANDLE;
            }
            freeDeviceMemory(backendContext, backendResource);
            --effectContext.nextStaticResource;
            outResource->internalIndex = -1;
        };

        // allocate the memory
        FfxmErrorCode errorCode = allocateDeviceMemory(backendContext, memRequirements, requiredMemoryProperties, backendResource);
        if (FFXM_OK != errorCode) {
            rollbackBuffer();
            return errorCode;
        }

        if (backendContext->vkFunctionTable.vkBindBufferMemory(backendContext->device, backendResource->bufferResource, backendResource->deviceMemory, backendResource->memoryOffset) != VK_SUCCESS) {
            rollbackBuffer();
            return FFXM_ERROR_BACKEND_API_ERROR;
        }

        // if this is an upload buffer (currently only support upload buffers), copy the data and return
        if (createResourceDescription->heapType == FFXM_HEAP_TYPE_UPLOAD)
        {
            // only allow copies directly into mapped memory for buffer resources since all texture resources are in optimal tiling
            void* data = NULL;

            if (backendContext->vkFunctionTable.vkMapMemory(backendContext->device, backendResource->deviceMemory, 0, createResourceDescription->initDataSize, 0, &data) != VK_SUCCESS) {
                rollbackBuffer();
                return FFXM_ERROR_BACKEND_API_ERROR;
            }

            memcpy(data, createResourceDescription->initData, createResourceDescription->initDataSize);

            // flush mapped range if memory type is not coherant
            if ((backendResource->memoryProperties & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) == 0)
            {
                flushNonCoherentRange(
                    backendContext,
                    backendResource->deviceMemory,
                    0,
                    createResourceDescription->initDataSize,
                    backendResource->memorySize);
            }

            backendContext->vkFunctionTable.vkUnmapMemory(backendContext->device, backendResource->deviceMemory);
            return FFXM_OK;
        }

        break;
    }
    case FFXM_RESOURCE_TYPE_TEXTURE1D:
    case FFXM_RESOURCE_TYPE_TEXTURE2D:
    case FFXM_RESOURCE_TYPE_TEXTURE_CUBE:
    case FFXM_RESOURCE_TYPE_TEXTURE3D:
    {
        VkImageCreateInfo imageInfo = {};
        imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        imageInfo.imageType = ffxmGetVKImageTypeFromResourceType(createResourceDescription->resourceDescription.type);
        imageInfo.extent.width = createResourceDescription->resourceDescription.width;
        imageInfo.extent.height = createResourceDescription->resourceDescription.type == FFXM_RESOURCE_TYPE_TEXTURE1D ? 1 : createResourceDescription->resourceDescription.height;
        imageInfo.extent.depth = ( createResourceDescription->resourceDescription.type == FFXM_RESOURCE_TYPE_TEXTURE3D || createResourceDescription->resourceDescription.type == FFXM_RESOURCE_TYPE_TEXTURE_CUBE ) ?
            createResourceDescription->resourceDescription.depth : 1;
        imageInfo.mipLevels = backendResource->resourceDescription.mipCount;
        imageInfo.arrayLayers = (createResourceDescription->resourceDescription.type ==
                                FFXM_RESOURCE_TYPE_TEXTURE1D || createResourceDescription->resourceDescription.type == FFXM_RESOURCE_TYPE_TEXTURE2D)
            ? (createResourceDescription->resourceDescription.depth > 0 ? createResourceDescription->resourceDescription.depth : 1) : 1;
        imageInfo.format = ((resourceDesc.usage & FFXM_RESOURCE_USAGE_DEPTHTARGET) != 0) ? VK_FORMAT_D32_SFLOAT : ffxmGetVKSurfaceFormatFromSurfaceFormat(createResourceDescription->resourceDescription.format);
        imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
        imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        imageInfo.usage = getVKImageUsageFlagsFromResourceUsage(resourceDesc.usage);
        imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
        imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

        if ((resourceDesc.usage & FFXM_RESOURCE_USAGE_UAV) != 0 && ffxmIsSurfaceFormatSRGB(createResourceDescription->resourceDescription.format))
        {
            imageInfo.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
            imageInfo.format = ffxmGetVKSurfaceFormatFromSurfaceFormat(ffxmGetSurfaceFormatFromGamma(createResourceDescription->resourceDescription.format));
        }

        auto rollbackImage = [&]() {
            if (backendResource->imageResource != VK_NULL_HANDLE) {
                backendContext->vkFunctionTable.vkDestroyImage(backendContext->device, backendResource->imageResource, nullptr);
                backendResource->imageResource = VK_NULL_HANDLE;
            }
            freeDeviceMemory(backendContext, backendResource);
            --effectContext.nextStaticResource;
            outResource->internalIndex = -1;
        };

        VkResult imgRes = backendContext->vkFunctionTable.vkCreateImage(backendContext->device, &imageInfo, nullptr, &backendResource->imageResource);
        if (imgRes != VK_SUCCESS) {
            FFXM_VK_LOGE("vkCreateImage failed: %d, format %d, extent %ux%u", (int)imgRes, (int)imageInfo.format, imageInfo.extent.width, imageInfo.extent.height);
            rollbackImage();
            return FFXM_ERROR_BACKEND_API_ERROR;
        }

#ifdef _DEBUG
        setVKObjectName(backendContext->vkFunctionTable, backendContext->device, VK_OBJECT_TYPE_IMAGE, (uint64_t)backendResource->imageResource, backendResource->resourceName);
#endif

        backendContext->vkFunctionTable.vkGetImageMemoryRequirements(backendContext->device, backendResource->imageResource, &memRequirements);

        // allocate the memory
        FfxmErrorCode errorCode = allocateDeviceMemory(backendContext, memRequirements, requiredMemoryProperties, backendResource);
        if (FFXM_OK != errorCode) {
            FFXM_VK_LOGE("allocateDeviceMemory failed: 0x%08X", (unsigned)errorCode);
            rollbackImage();
            return errorCode;
        }

        VkResult bindRes = backendContext->vkFunctionTable.vkBindImageMemory(backendContext->device, backendResource->imageResource, backendResource->deviceMemory, backendResource->memoryOffset);
        if (bindRes != VK_SUCCESS) {
            FFXM_VK_LOGE("vkBindImageMemory failed: %d", (int)bindRes);
            rollbackImage();
            return FFXM_ERROR_BACKEND_API_ERROR;
        }

        break;
    }
    default:
        FFXM_ASSERT_MESSAGE(false, "ffxmInterface: Vulkan: Unsupported resource type creation requested.");
        break;
    }

    // Create SRVs and UAVs
    switch (createResourceDescription->resourceDescription.type)
    {
    case FFXM_RESOURCE_TYPE_BUFFER:
        break;
    case FFXM_RESOURCE_TYPE_TEXTURE1D:
    case FFXM_RESOURCE_TYPE_TEXTURE2D:
    case FFXM_RESOURCE_TYPE_TEXTURE_CUBE:
    case FFXM_RESOURCE_TYPE_TEXTURE3D:
    {
        FFXM_ASSERT_MESSAGE(effectContext.nextStaticResourceView + 1 < effectContext.nextDynamicResourceView[0],
            "ffxmInterface: Vulkan: We've run out of resource views. Please increase the size.");
        backendResource->srvViewIndex = effectContext.nextStaticResourceView++;

        FfxmResourceType type = createResourceDescription->resourceDescription.type;
        VkImageViewCreateInfo imageViewCreateInfo = {};
        imageViewCreateInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        imageViewCreateInfo.pNext = nullptr;

        bool requestArrayView = FFXM_CONTAINS_FLAG(backendResource->resourceDescription.usage, FFXM_RESOURCE_USAGE_ARRAYVIEW);

        switch (type)
        {
        case FFXM_RESOURCE_TYPE_TEXTURE1D:
            imageViewCreateInfo.viewType = (backendResource->resourceDescription.depth > 1 || requestArrayView) ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : VK_IMAGE_VIEW_TYPE_1D;
            break;
        default:
        case FFXM_RESOURCE_TYPE_TEXTURE2D:
            imageViewCreateInfo.viewType = (backendResource->resourceDescription.depth > 1 || requestArrayView) ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
            break;
        case FFXM_RESOURCE_TYPE_TEXTURE_CUBE:
            imageViewCreateInfo.viewType = VK_IMAGE_VIEW_TYPE_CUBE;
            break;
        case FFXM_RESOURCE_TYPE_TEXTURE3D:
            imageViewCreateInfo.viewType = VK_IMAGE_VIEW_TYPE_3D;
            break;
        }

        bool isDepth = ((backendResource->resourceDescription.usage & FFXM_RESOURCE_USAGE_DEPTHTARGET) != 0);
        imageViewCreateInfo.image = backendResource->imageResource;
        imageViewCreateInfo.format = isDepth ? VK_FORMAT_D32_SFLOAT : ffxmGetVKSurfaceFormatFromSurfaceFormat(createResourceDescription->resourceDescription.format);
        imageViewCreateInfo.components.r = VK_COMPONENT_SWIZZLE_IDENTITY;
        imageViewCreateInfo.components.g = VK_COMPONENT_SWIZZLE_IDENTITY;
        imageViewCreateInfo.components.b = VK_COMPONENT_SWIZZLE_IDENTITY;
        imageViewCreateInfo.components.a = VK_COMPONENT_SWIZZLE_IDENTITY;
        imageViewCreateInfo.subresourceRange.aspectMask = isDepth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
        imageViewCreateInfo.subresourceRange.baseMipLevel = 0;
        imageViewCreateInfo.subresourceRange.levelCount = backendResource->resourceDescription.mipCount;
        imageViewCreateInfo.subresourceRange.baseArrayLayer = 0;
        imageViewCreateInfo.subresourceRange.layerCount = VK_REMAINING_ARRAY_LAYERS;

        VkImageViewUsageCreateInfo imageViewUsageCreateInfo = {};
        addMutableViewForSRV(imageViewCreateInfo, imageViewUsageCreateInfo, backendResource->resourceDescription);

        // create an image view containing all mip levels for use as an srv
        VkResult srvRes = backendContext->vkFunctionTable.vkCreateImageView(backendContext->device, &imageViewCreateInfo, NULL, &backendContext->pResourceViews[backendResource->srvViewIndex].imageView);
        if (srvRes != VK_SUCCESS) {
            FFXM_VK_LOGE("vkCreateImageView (SRV) failed: %d, format %d", (int)srvRes, (int)imageViewCreateInfo.format);
            backendContext->pResourceViews[backendResource->srvViewIndex].imageView = VK_NULL_HANDLE;
            backendResource->srvViewIndex = -1;
            --effectContext.nextStaticResourceView;
            if (backendResource->imageResource != VK_NULL_HANDLE) {
                backendContext->vkFunctionTable.vkDestroyImage(backendContext->device, backendResource->imageResource, nullptr);
                backendResource->imageResource = VK_NULL_HANDLE;
            }
            freeDeviceMemory(backendContext, backendResource);
            --effectContext.nextStaticResource;
            outResource->internalIndex = -1;
            return FFXM_ERROR_BACKEND_API_ERROR;
        }
#ifdef _DEBUG
        setVKObjectName(backendContext->vkFunctionTable, backendContext->device, VK_OBJECT_TYPE_IMAGE_VIEW, (uint64_t)backendContext->pResourceViews[backendResource->srvViewIndex].imageView, backendResource->resourceName);
#endif

        // create image views of individual mip levels for use as a uav
        if (backendResource->resourceDescription.usage & FFXM_RESOURCE_USAGE_UAV)
        {
            const int32_t uavResourceViewCount = backendResource->resourceDescription.mipCount;
            FFXM_ASSERT(effectContext.nextStaticResourceView + uavResourceViewCount < effectContext.nextDynamicResourceView[0]);

            backendResource->uavViewIndex = effectContext.nextStaticResourceView;
            backendResource->uavViewCount = uavResourceViewCount;

            imageViewCreateInfo.format = (backendResource->resourceDescription.usage == FFXM_RESOURCE_USAGE_DEPTHTARGET) ? VK_FORMAT_D32_SFLOAT : ffxmGetVKUAVFormatFromSurfaceFormat(createResourceDescription->resourceDescription.format);

            for (FfxmUInt32 mip = 0; mip < backendResource->resourceDescription.mipCount; ++mip)
            {
                imageViewCreateInfo.subresourceRange.levelCount = 1;
                imageViewCreateInfo.subresourceRange.baseMipLevel = mip;

                VkResult uavRes = backendContext->vkFunctionTable.vkCreateImageView(backendContext->device, &imageViewCreateInfo, NULL, &backendContext->pResourceViews[backendResource->uavViewIndex + mip].imageView);
                if (uavRes != VK_SUCCESS) {
                    FFXM_VK_LOGE("vkCreateImageView (UAV mip %u/%u) failed: %d, format %d", mip, backendResource->resourceDescription.mipCount, (int)uavRes, (int)imageViewCreateInfo.format);
                    for (FfxmUInt32 m = 0; m < mip; ++m) {
                        if (backendContext->pResourceViews[backendResource->uavViewIndex + m].imageView != VK_NULL_HANDLE) {
                            backendContext->vkFunctionTable.vkDestroyImageView(backendContext->device, backendContext->pResourceViews[backendResource->uavViewIndex + m].imageView, nullptr);
                            backendContext->pResourceViews[backendResource->uavViewIndex + m].imageView = VK_NULL_HANDLE;
                        }
                    }
                    backendResource->uavViewIndex = -1;
                    backendResource->uavViewCount = 0;
                    if (backendContext->pResourceViews[backendResource->srvViewIndex].imageView != VK_NULL_HANDLE) {
                        backendContext->vkFunctionTable.vkDestroyImageView(backendContext->device, backendContext->pResourceViews[backendResource->srvViewIndex].imageView, nullptr);
                        backendContext->pResourceViews[backendResource->srvViewIndex].imageView = VK_NULL_HANDLE;
                    }
                    backendResource->srvViewIndex = -1;
                    --effectContext.nextStaticResourceView;
                    if (backendResource->imageResource != VK_NULL_HANDLE) {
                        backendContext->vkFunctionTable.vkDestroyImage(backendContext->device, backendResource->imageResource, nullptr);
                        backendResource->imageResource = VK_NULL_HANDLE;
                    }
                    freeDeviceMemory(backendContext, backendResource);
                    --effectContext.nextStaticResource;
                    outResource->internalIndex = -1;
                    return FFXM_ERROR_BACKEND_API_ERROR;
                }
#ifdef _DEBUG
                setVKObjectName(backendContext->vkFunctionTable, backendContext->device, VK_OBJECT_TYPE_IMAGE_VIEW, (uint64_t)backendContext->pResourceViews[backendResource->uavViewIndex + mip].imageView, backendResource->resourceName);
#endif
            }

            effectContext.nextStaticResourceView += uavResourceViewCount;
        }
        break;
    }
    default:
        FFXM_ASSERT_MESSAGE(false, "ffxmInterface: Vulkan: Unsupported resource view type creation requested.");
        break;
    }

    // create upload resource and upload job if needed
    if (createResourceDescription->initData)
    {
        FfxmResourceInternal copySrc;
        FfxmCreateResourceDescription uploadDesc = { *createResourceDescription };
        uploadDesc.heapType = FFXM_HEAP_TYPE_UPLOAD;
        uploadDesc.resourceDescription.type = FFXM_RESOURCE_TYPE_BUFFER;
        uploadDesc.resourceDescription.width = createResourceDescription->initDataSize;
        uploadDesc.resourceDescription.usage = FFXM_RESOURCE_USAGE_READ_ONLY;
        uploadDesc.initalState = FFXM_RESOURCE_STATE_GENERIC_READ;
        uploadDesc.initData = createResourceDescription->initData;
        uploadDesc.initDataSize = createResourceDescription->initDataSize;

        backendInterface->fpCreateResource(backendInterface, &uploadDesc, effectContextId, &copySrc);

        // setup the upload job
        FfxmGpuJobDescription copyJob =
        {
            FFXM_GPU_JOB_COPY
        };
        copyJob.copyJobDescriptor.src = copySrc;
        copyJob.copyJobDescriptor.dst = *outResource;

        backendInterface->fpScheduleGpuJob(backendInterface, &copyJob);
    }

    return FFXM_OK;
}

FfxmErrorCode DestroyResourceVK(FfxmInterface* backendInterface, FfxmResourceInternal resource)
{
    FFXM_ASSERT(backendInterface != nullptr);
    BackendContext_VK* backendContext = (BackendContext_VK*)backendInterface->scratchBuffer;

     if (resource.internalIndex != -1)
     {
         BackendContext_VK::Resource& backgroundResource = backendContext->pResources[resource.internalIndex];

         if (backgroundResource.resourceDescription.type == FFXM_RESOURCE_TYPE_BUFFER)
         {
             // Destroy the resource
             if (backgroundResource.bufferResource != VK_NULL_HANDLE)
             {
                 backendContext->vkFunctionTable.vkDestroyBuffer(backendContext->device, backgroundResource.bufferResource, nullptr);
                 backgroundResource.bufferResource = VK_NULL_HANDLE;
             }
         }
         else
         {
             // Destroy SRV
             backendContext->vkFunctionTable.vkDestroyImageView(backendContext->device, backendContext->pResourceViews[backgroundResource.srvViewIndex].imageView, nullptr);
             backendContext->pResourceViews[backgroundResource.srvViewIndex].imageView = VK_NULL_HANDLE;
             backgroundResource.srvViewIndex = 0;

             // And UAVs
             if (backgroundResource.resourceDescription.usage & FFXM_RESOURCE_USAGE_UAV)
             {
                 for (FfxmUInt32 i = 0; i < backgroundResource.uavViewCount; ++i)
                 {
                     if (backendContext->pResourceViews[backgroundResource.uavViewIndex + i].imageView != VK_NULL_HANDLE)
                     {
                         backendContext->vkFunctionTable.vkDestroyImageView(backendContext->device, backendContext->pResourceViews[backgroundResource.uavViewIndex + i].imageView, nullptr);
                         backendContext->pResourceViews[backgroundResource.uavViewIndex + i].imageView = VK_NULL_HANDLE;
                     }
                 }
             }

             // Reset indices to resource views
             backgroundResource.uavViewIndex = backgroundResource.srvViewIndex = -1;
             backgroundResource.uavViewCount = 0;
             backgroundResource.currentState = static_cast<FfxmResourceStates>(0);
             backgroundResource.committedState = static_cast<FfxmResourceStates>(0);
             backgroundResource.undefined = false;
             backgroundResource.committedUndefined = false;

             // Destroy the resource
             if (backgroundResource.imageResource != VK_NULL_HANDLE)
             {
                 backendContext->vkFunctionTable.vkDestroyImage(backendContext->device, backgroundResource.imageResource, nullptr);
                 backgroundResource.imageResource = VK_NULL_HANDLE;
             }
         }

         freeDeviceMemory(backendContext, &backgroundResource);
     }

    return FFXM_OK;
}

FfxmErrorCode RegisterResourceVK(
    FfxmInterface* backendInterface,
    const FfxmResource* inFfxmResource,
    FfxmUInt32 effectContextId,
    FfxmResourceInternal* outFfxmResourceInternal
)
{
    FFXM_ASSERT(NULL != backendInterface);
    BackendContext_VK* backendContext = (BackendContext_VK*)(backendInterface->scratchBuffer);
    BackendContext_VK::EffectContext& effectContext = backendContext->pEffectContexts[effectContextId];

    if (effectContext.nextDynamicResource == getDynamicResourcesStartIndex(effectContextId)) {
        effectContext.dispatchStartDynamicResourceView = effectContext.nextDynamicResourceView[effectContext.frameIndex];
        effectContext.executionSucceeded = false;
    }

    if (inFfxmResource->resource == nullptr) {

        outFfxmResourceInternal->internalIndex = 0; // Always maps to FFXM_<feature>_RESOURCE_IDENTIFIER_NULL;
        return FFXM_OK;
    }

    // In vulkan we need to treat dynamic resources a little differently due to needing views to live as long as the GPU needs them.
    // We will treat them more like static resources and use the nextDynamicResource as a "hint" for where it should be.
    // Failure to find the pre-existing resource at the expected location will force a search until the resource is found.
    // If it is not found, a new entry will be created
    FFXM_ASSERT(effectContext.nextDynamicResource > effectContext.nextStaticResource);
    if (effectContext.nextDynamicResource <= effectContext.nextStaticResource) {
        return FFXM_ERROR_OUT_OF_RANGE;
    }
    outFfxmResourceInternal->internalIndex = effectContext.nextDynamicResource--;

    //bool setupDynamicResource = false;
    BackendContext_VK::Resource* backendResource = &backendContext->pResources[outFfxmResourceInternal->internalIndex];

    // Start by seeing if this entry is empty, as that triggers an automatic setup of a new dynamic resource
    /*if (backendResource->uavViewIndex < 0 && backendResource->srvViewIndex < 0)
    {
        setupDynamicResource = true;
    }

    // If not a new resource, does it match what's current slotted for this dynamic resource
    if (!setupDynamicResource)
    {
        // If this is us, just return as everything is setup as needed
        if ((backendResource->resourceDescription.type == FFXM_RESOURCE_TYPE_BUFFER && backendResource->bufferResource == (VkBuffer)inFfxmResource->resource) ||
            (backendResource->resourceDescription.type != FFXM_RESOURCE_TYPE_BUFFER && backendResource->imageResource == (VkImage)inFfxmResource->resource))
            return FFXM_OK;

        // If this isn't us, search until we either find our entry or an empty resource
        outFfxmResourceInternal->internalIndex = (effectContextId * FFXM_MAX_RESOURCE_COUNT) + FFXM_MAX_RESOURCE_COUNT - 1;
        while (!setupDynamicResource)
        {
            FFXM_ASSERT(outFfxmResourceInternal->internalIndex > effectContext.nextStaticResource); // Safety check while iterating
            backendResource = &backendContext->pResources[outFfxmResourceInternal->internalIndex];

            // Is this us?
            if ((backendResource->resourceDescription.type == FFXM_RESOURCE_TYPE_BUFFER && backendResource->bufferResource == (VkBuffer)inFfxmResource->resource) ||
                (backendResource->resourceDescription.type != FFXM_RESOURCE_TYPE_BUFFER && backendResource->imageResource == (VkImage)inFfxmResource->resource))
            {
                 copyResourceState(backendResource, inFfxmResource);
                 return FFXM_OK;
            }

            // Empty?
            if (backendResource->uavViewIndex == -1 && backendResource->srvViewIndex == -1)
            {
                setupDynamicResource = true;
                break;
            }

            --outFfxmResourceInternal->internalIndex;
        }
    }*/

    // If we got here, we are setting up a new dynamic entry
    backendResource->resourceDescription = inFfxmResource->description;
    if (inFfxmResource->description.type == FFXM_RESOURCE_TYPE_BUFFER)
        backendResource->bufferResource = reinterpret_cast<VkBuffer>(inFfxmResource->resource);
    else
        backendResource->imageResource = reinterpret_cast<VkImage>(inFfxmResource->resource);

    copyResourceState(backendResource, inFfxmResource);

#ifdef _DEBUG
    ffxmNarrowAscii(backendResource->resourceName, inFfxmResource->name);
#endif

    // the first call of RegisterResource can be identified because


    //////////////////////////////////////////////////////////////////////////
    // Create SRVs and UAVs
    switch (backendResource->resourceDescription.type)
    {
    case FFXM_RESOURCE_TYPE_BUFFER:
        break;
    case FFXM_RESOURCE_TYPE_TEXTURE1D:
    case FFXM_RESOURCE_TYPE_TEXTURE2D:
    case FFXM_RESOURCE_TYPE_TEXTURE_CUBE:
    case FFXM_RESOURCE_TYPE_TEXTURE3D:
    {
        FfxmResourceType type = backendResource->resourceDescription.type;
        VkImageViewCreateInfo imageViewCreateInfo = {};
        imageViewCreateInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        imageViewCreateInfo.pNext = nullptr;

        bool requestArrayView = FFXM_CONTAINS_FLAG(backendResource->resourceDescription.usage, FFXM_RESOURCE_USAGE_ARRAYVIEW);

        switch (type)
        {
        case FFXM_RESOURCE_TYPE_TEXTURE1D:
            imageViewCreateInfo.viewType = (backendResource->resourceDescription.depth > 1 || requestArrayView) ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : VK_IMAGE_VIEW_TYPE_1D;
            break;
        default:
        case FFXM_RESOURCE_TYPE_TEXTURE2D:
            imageViewCreateInfo.viewType = (backendResource->resourceDescription.depth > 1 || requestArrayView) ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
            break;
        case FFXM_RESOURCE_TYPE_TEXTURE_CUBE:
            imageViewCreateInfo.viewType = VK_IMAGE_VIEW_TYPE_CUBE;
            break;
        case FFXM_RESOURCE_TYPE_TEXTURE3D:
            imageViewCreateInfo.viewType = VK_IMAGE_VIEW_TYPE_3D;
            break;
        }

        imageViewCreateInfo.image = backendResource->imageResource;
        imageViewCreateInfo.format = (backendResource->resourceDescription.usage & FFXM_RESOURCE_USAGE_DEPTHTARGET) ? VK_FORMAT_D32_SFLOAT : ffxmGetVKSurfaceFormatFromSurfaceFormat(backendResource->resourceDescription.format);
        imageViewCreateInfo.components.r = VK_COMPONENT_SWIZZLE_IDENTITY;
        imageViewCreateInfo.components.g = VK_COMPONENT_SWIZZLE_IDENTITY;
        imageViewCreateInfo.components.b = VK_COMPONENT_SWIZZLE_IDENTITY;
        imageViewCreateInfo.components.a = VK_COMPONENT_SWIZZLE_IDENTITY;
        imageViewCreateInfo.subresourceRange.aspectMask = (backendResource->resourceDescription.usage & FFXM_RESOURCE_USAGE_DEPTHTARGET) ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
        imageViewCreateInfo.subresourceRange.baseMipLevel = 0;
        imageViewCreateInfo.subresourceRange.levelCount = backendResource->resourceDescription.mipCount;
        imageViewCreateInfo.subresourceRange.baseArrayLayer = 0;
        imageViewCreateInfo.subresourceRange.layerCount = VK_REMAINING_ARRAY_LAYERS;

        const FfxmUInt32 minAllowedDynamicView = (effectContext.frameIndex == 0)
            ? effectContext.nextStaticResourceView
            : getDynamicResourceViewsStartIndex(effectContextId, effectContext.frameIndex - 1);

        // create an image view containing all mip levels for use as an srv
        FFXM_ASSERT(effectContext.nextDynamicResourceView[effectContext.frameIndex] > minAllowedDynamicView);
        if (effectContext.nextDynamicResourceView[effectContext.frameIndex] <= minAllowedDynamicView) {
            abortDynamicResourceRegistration(backendContext, effectContextId);
            backendResource->srvViewIndex = -1;
            backendResource->uavViewIndex = -1;
            return FFXM_ERROR_OUT_OF_RANGE;
        }
        backendResource->srvViewIndex = effectContext.nextDynamicResourceView[effectContext.frameIndex]--;
        backendContext->pResourceViews[backendResource->srvViewIndex].imageView = VK_NULL_HANDLE;

        VkImageViewUsageCreateInfo imageViewUsageCreateInfo = {};
        addMutableViewForSRV(imageViewCreateInfo, imageViewUsageCreateInfo, backendResource->resourceDescription);

        auto acquireCachedDynamicView = [&](const VkImageViewCreateInfo& ci, VkImageView* outView) -> VkResult {
            VkImageUsageFlags usageFlags = 0;
            if (ci.pNext == &imageViewUsageCreateInfo) {
                usageFlags = imageViewUsageCreateInfo.usage;
            }
            if (backendContext->extras) {
                DynamicViewKey key = {
                    ci.image,
                    ci.viewType,
                    ci.format,
                    ci.subresourceRange.aspectMask,
                    ci.subresourceRange.baseMipLevel,
                    ci.subresourceRange.levelCount,
                    ci.subresourceRange.baseArrayLayer,
                    ci.subresourceRange.layerCount,
                    usageFlags
                };
                std::lock_guard<std::mutex> lock(backendContext->extras->mutex);
                auto it = backendContext->extras->imageViewCache.find(key);
                if (it != backendContext->extras->imageViewCache.end()) {
                    *outView = it->second.imageView;
                    return VK_SUCCESS;
                }
                VkResult res = backendContext->vkFunctionTable.vkCreateImageView(backendContext->device, &ci, NULL, outView);
                if (res == VK_SUCCESS) {
                    backendContext->extras->imageViewCache.emplace(key, DynamicViewCacheEntry{ *outView, false });
                    backendContext->extras->pendingDynamicViews.push_back(key);
                }
                return res;
            }
            return backendContext->vkFunctionTable.vkCreateImageView(backendContext->device, &ci, NULL, outView);
        };

        if (acquireCachedDynamicView(imageViewCreateInfo, &backendContext->pResourceViews[backendResource->srvViewIndex].imageView) != VK_SUCCESS) {
            backendContext->pResourceViews[backendResource->srvViewIndex].imageView = VK_NULL_HANDLE;
            abortDynamicResourceRegistration(backendContext, effectContextId);
            backendResource->srvViewIndex = -1;
            backendResource->uavViewIndex = -1;
            return FFXM_ERROR_BACKEND_API_ERROR;
        }
#ifdef _DEBUG
        setVKObjectName(backendContext->vkFunctionTable, backendContext->device, VK_OBJECT_TYPE_IMAGE_VIEW, (uint64_t)backendContext->pResourceViews[backendResource->srvViewIndex].imageView, backendResource->resourceName);
#endif

        // create image views of individual mip levels for use as a uav
        if (backendResource->resourceDescription.usage & FFXM_RESOURCE_USAGE_UAV)
        {
            const int32_t uavResourceViewCount = backendResource->resourceDescription.mipCount;
            FFXM_ASSERT(effectContext.nextDynamicResourceView[effectContext.frameIndex] >= (FfxmUInt32)uavResourceViewCount &&
                        (effectContext.nextDynamicResourceView[effectContext.frameIndex] - uavResourceViewCount + 1) > minAllowedDynamicView);
            if (effectContext.nextDynamicResourceView[effectContext.frameIndex] < (FfxmUInt32)uavResourceViewCount ||
                (effectContext.nextDynamicResourceView[effectContext.frameIndex] - (FfxmUInt32)uavResourceViewCount + 1) <= minAllowedDynamicView)
            {
                abortDynamicResourceRegistration(backendContext, effectContextId);
                backendResource->srvViewIndex = -1;
                backendResource->uavViewIndex = -1;
                return FFXM_ERROR_OUT_OF_RANGE;
            }
            backendResource->uavViewIndex = effectContext.nextDynamicResourceView[effectContext.frameIndex] - uavResourceViewCount + 1;
            backendResource->uavViewCount = uavResourceViewCount;

            imageViewCreateInfo.format = (backendResource->resourceDescription.usage & FFXM_RESOURCE_USAGE_DEPTHTARGET) ? VK_FORMAT_D32_SFLOAT : ffxmGetVKUAVFormatFromSurfaceFormat(backendResource->resourceDescription.format);
            imageViewCreateInfo.pNext  = nullptr;

            for (FfxmUInt32 mip = 0; mip < backendResource->resourceDescription.mipCount; ++mip)
            {
                imageViewCreateInfo.subresourceRange.levelCount = 1;
                imageViewCreateInfo.subresourceRange.baseMipLevel = mip;
                backendContext->pResourceViews[backendResource->uavViewIndex + mip].imageView = VK_NULL_HANDLE;

                if (acquireCachedDynamicView(imageViewCreateInfo, &backendContext->pResourceViews[backendResource->uavViewIndex + mip].imageView) != VK_SUCCESS) {
                    backendContext->pResourceViews[backendResource->uavViewIndex + mip].imageView = VK_NULL_HANDLE;
                    abortDynamicResourceRegistration(backendContext, effectContextId);
                    backendResource->srvViewIndex = -1;
                    backendResource->uavViewIndex = -1;
                    return FFXM_ERROR_BACKEND_API_ERROR;
                }
#ifdef _DEBUG
                setVKObjectName(backendContext->vkFunctionTable, backendContext->device, VK_OBJECT_TYPE_IMAGE_VIEW, (uint64_t)backendContext->pResourceViews[backendResource->uavViewIndex + mip].imageView, backendResource->resourceName);
#endif
            }
            effectContext.nextDynamicResourceView[effectContext.frameIndex] -= uavResourceViewCount;
        }
        break;
    }
    default:
        FFXM_ASSERT_MESSAGE(false, "ffxmInterface: Vulkan: Unsupported resource view type creation requested.");
        break;
    }

    return FFXM_OK;
}

FfxmResource GetResourceVK(FfxmInterface* backendInterface, FfxmResourceInternal inResource)
{
    FFXM_ASSERT(nullptr != backendInterface);
    BackendContext_VK* backendContext = (BackendContext_VK*)backendInterface->scratchBuffer;

    FfxmResourceDescription ffxmResDescription = backendInterface->fpGetResourceDescription(backendInterface, inResource);

    FfxmResource resource = {};
    resource.resource = reinterpret_cast<void*>(backendContext->pResources[inResource.internalIndex].imageResource);
    // If the internal resource state is undefined, that means we are importing a resource that
    // has not yet been initialized, so we will flag it as such to finish initializing it later
    // before it is used.
    if (backendContext->pResources[inResource.internalIndex].undefined) {
        ffxmResDescription.flags = (FfxmResourceFlags)((int)ffxmResDescription.flags | FFXM_RESOURCE_FLAGS_UNDEFINED);
        // Flag it as no longer being undefined as it will no longer be after workload
        // execution
        backendContext->pResources[inResource.internalIndex].undefined = false;
    }
    resource.state = backendContext->pResources[inResource.internalIndex].currentState;
    resource.description = ffxmResDescription;

#ifdef _DEBUG
    if (backendContext->pResources[inResource.internalIndex].resourceName)
    {
        mbstowcs(resource.name, backendContext->pResources[inResource.internalIndex].resourceName, strlen(backendContext->pResources[inResource.internalIndex].resourceName));
    }
#endif

    return resource;
}

// dispose dynamic resources: This should be called at the end of the frame
FfxmErrorCode UnregisterResourcesVK(FfxmInterface* backendInterface, FfxmCommandList commandList, FfxmUInt32 effectContextId)
{
    FFXM_ASSERT(NULL != backendInterface);
    BackendContext_VK* backendContext = (BackendContext_VK*)(backendInterface->scratchBuffer);
    BackendContext_VK::EffectContext& effectContext = backendContext->pEffectContexts[effectContextId];
    const bool executionSucceeded = effectContext.executionSucceeded;

    const FfxmUInt32 dynamicResourceIndexStart = getDynamicResourcesStartIndex(effectContextId);

    if (executionSucceeded)
    {
        // Normal success path: record restoration barriers into the active command buffer
        for (FfxmUInt32 resourceIndex = ++effectContext.nextDynamicResource; resourceIndex <= dynamicResourceIndexStart; ++resourceIndex)
        {
            FfxmResourceInternal internalResource;
            internalResource.internalIndex = resourceIndex;

            BackendContext_VK::Resource* backendResource = &backendContext->pResources[resourceIndex];

            // Also clear out their srv/uav indices so they are regenerated each frame
            backendResource->uavViewIndex = -1;
            backendResource->srvViewIndex = -1;

            // Add the barrier
            addBarrier(backendContext, &internalResource, backendResource->initialState);

            backendResource->committedState = backendResource->initialState;
            backendResource->committedUndefined = backendResource->undefined;
        }

        FFXM_ASSERT(nullptr != commandList);
        VkCommandBuffer pCmdList = reinterpret_cast<VkCommandBuffer>(commandList);

        flushBarriers(backendContext, pCmdList);

        // Commit any newly created dynamic views into the cache for reuse on subsequent frames
        if (backendContext->extras) {
            std::lock_guard<std::mutex> lock(backendContext->extras->mutex);
            for (const DynamicViewKey& key : backendContext->extras->pendingDynamicViews) {
                auto it = backendContext->extras->imageViewCache.find(key);
                if (it != backendContext->extras->imageViewCache.end()) {
                    it->second.committed = true;
                }
            }
            backendContext->extras->pendingDynamicViews.clear();
        }

        // recycle the view slots of the next frame
        if (effectContext.isEndOfUpscaler)
        {
            effectContext.frameIndex = (effectContext.frameIndex + 1) % FFXM_MAX_QUEUED_FRAMES;
            destroyDynamicViews(backendContext, effectContextId, effectContext.frameIndex);
            effectContext.isEndOfUpscaler = false;
        }
    }
    else
    {
        // Failure or aborted dispatch: reclaim dynamic views allocated for this dispatch
        reclaimDynamicViewsForCurrentDispatch(backendContext, effectContextId);

        // Roll back descriptorSetIndex on all pipeline layouts belonging to this effectContext
        const FfxmUInt32 pipelineLayoutStart = effectContextId * FFXM_MAX_PASS_COUNT;
        for (FfxmUInt32 pl = pipelineLayoutStart; pl < effectContext.nextPipelineLayout; ++pl)
        {
            backendContext->pPipelineLayouts[pl].descriptorSetIndex = backendContext->pPipelineLayouts[pl].committedDescriptorSetIndex;
        }

        // Failure or aborted dispatch: do NOT record or commit discarded transitions!
        for (FfxmUInt32 resourceIndex = ++effectContext.nextDynamicResource; resourceIndex <= dynamicResourceIndexStart; ++resourceIndex)
        {
            BackendContext_VK::Resource* backendResource = &backendContext->pResources[resourceIndex];

            // Clear view indices so they are regenerated cleanly on retry
            backendResource->uavViewIndex = -1;
            backendResource->srvViewIndex = -1;

            // Restore current state to last committed state
            backendResource->currentState = backendResource->committedState;
            backendResource->undefined = backendResource->committedUndefined;
        }

        // Discard any barriers queued in backendContext
        backendContext->scheduledImageBarrierCount = 0;
        backendContext->scheduledBufferBarrierCount = 0;
        backendContext->srcStageMask = 0;
        backendContext->dstStageMask = 0;

        // Do not advance descriptor ring
        effectContext.isEndOfUpscaler = false;
    }

    effectContext.executionSucceeded = false;
    effectContext.nextDynamicResource = dynamicResourceIndexStart;
    backendContext->gpuJobCount = 0;

    return FFXM_OK;
}

FfxmResourceDescription GetResourceDescriptionVK(FfxmInterface* backendInterface, FfxmResourceInternal resource)
{
    FFXM_ASSERT(NULL != backendInterface);
    BackendContext_VK* backendContext = (BackendContext_VK*)backendInterface->scratchBuffer;

    FfxmResourceDescription resourceDescription = backendContext->pResources[resource.internalIndex].resourceDescription;
    return resourceDescription;
}

VkSamplerAddressMode FfxmGetAddressModeVK(const FfxmAddressMode& addressMode)
{
    switch (addressMode)
    {
    case FFXM_ADDRESS_MODE_WRAP:
        return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    case FFXM_ADDRESS_MODE_MIRROR:
        return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case FFXM_ADDRESS_MODE_CLAMP:
        return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    case FFXM_ADDRESS_MODE_BORDER:
        return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    case FFXM_ADDRESS_MODE_MIRROR_ONCE:
        return VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE;
    default:
        FFXM_ASSERT_MESSAGE(false, "Unsupported addressing mode requested. Please implement");
        return VK_SAMPLER_ADDRESS_MODE_REPEAT;
        break;
    }
}

FfxmErrorCode CreateComputePipelineVK(FfxmInterface* backendInterface,
    FfxmEffect effect,
    FfxmPass pass,
	[[maybe_unused]] FfxmShaderQuality qualityPreset,
    FfxmUInt32 permutationOptions,
    const FfxmPipelineDescription* pipelineDescription,
    FfxmUInt32 effectContextId,
    FfxmPipelineState* outPipeline)
{
    FFXM_ASSERT(NULL != backendInterface);
    FFXM_ASSERT(NULL != pipelineDescription);

    BackendContext_VK* backendContext = (BackendContext_VK*)backendInterface->scratchBuffer;
    BackendContext_VK::EffectContext& effectContext = backendContext->pEffectContexts[effectContextId];

    // start by fetching the shader blob
    FfxmShaderBlob shaderBlob = { };
    ffxmGetPermutationBlobByIndex(effect, pass, permutationOptions, &shaderBlob);
    FFXM_ASSERT(shaderBlob.data && shaderBlob.size);
    if (!shaderBlob.data || !shaderBlob.size) {
        return FFXM_ERROR_INVALID_ARGUMENT;
    }

    //////////////////////////////////////////////////////////////////////////
    // One root signature (or pipeline layout) per pipeline
    FFXM_ASSERT_MESSAGE(effectContext.nextPipelineLayout < (effectContextId * FFXM_MAX_PASS_COUNT) + FFXM_MAX_PASS_COUNT, "ffxmInterface: Vulkan: Ran out of pipeline layouts. Please increase FFXM_MAX_PASS_COUNT");
    if (effectContext.nextPipelineLayout >= (effectContextId * FFXM_MAX_PASS_COUNT) + FFXM_MAX_PASS_COUNT) {
        return FFXM_ERROR_OUT_OF_RANGE;
    }
    const FfxmUInt32 allocatedPipelineLayoutIndex = effectContext.nextPipelineLayout++;
    BackendContext_VK::PipelineLayout* pPipelineLayout = &backendContext->pPipelineLayouts[allocatedPipelineLayoutIndex];
    memset(pPipelineLayout, 0, sizeof(BackendContext_VK::PipelineLayout));

    auto cleanupPartialComputePipeline = [&](VkShaderModule moduleToClean) {
        if (moduleToClean != VK_NULL_HANDLE) {
            backendContext->vkFunctionTable.vkDestroyShaderModule(backendContext->device, moduleToClean, nullptr);
        }
        if (pPipelineLayout->pipelineLayout != VK_NULL_HANDLE) {
            backendContext->vkFunctionTable.vkDestroyPipelineLayout(backendContext->device, pPipelineLayout->pipelineLayout, VK_NULL_HANDLE);
            pPipelineLayout->pipelineLayout = VK_NULL_HANDLE;
        }
        for (FfxmUInt32 i = 0; i < MAX_DESCRIPTOR_SETS; i++) {
            if (pPipelineLayout->descriptorSetLayout[i] != VK_NULL_HANDLE) {
                backendContext->vkFunctionTable.vkDestroyDescriptorSetLayout(backendContext->device, pPipelineLayout->descriptorSetLayout[i], VK_NULL_HANDLE);
                pPipelineLayout->descriptorSetLayout[i] = VK_NULL_HANDLE;
            }
        }
        for (FfxmUInt32 i = 0; i < FFXM_MAX_SAMPLERS; ++i) {
            if (pPipelineLayout->samplers[i] != VK_NULL_HANDLE) {
                backendContext->vkFunctionTable.vkDestroySampler(backendContext->device, pPipelineLayout->samplers[i], VK_NULL_HANDLE);
                pPipelineLayout->samplers[i] = VK_NULL_HANDLE;
            }
        }
        if (effectContext.nextPipelineLayout > allocatedPipelineLayoutIndex) {
            effectContext.nextPipelineLayout = allocatedPipelineLayoutIndex;
        }
        memset(pPipelineLayout, 0, sizeof(BackendContext_VK::PipelineLayout));
        if (outPipeline) {
            memset(outPipeline, 0, sizeof(FfxmPipelineState));
        }
    };

    // Start by creating samplers
    FFXM_ASSERT(pipelineDescription->samplerCount <= FFXM_MAX_SAMPLERS);
    const size_t samplerCount = pipelineDescription->samplerCount;
    for (FfxmUInt32 currentSamplerIndex = 0; currentSamplerIndex < samplerCount; ++currentSamplerIndex)
    {
        VkSamplerCreateInfo createInfo = {};
        createInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        createInfo.pNext = nullptr;
        createInfo.flags = 0;
        createInfo.minLod = 0.f;
        createInfo.maxLod = VK_LOD_CLAMP_NONE;
        createInfo.anisotropyEnable = false; // TODO: Do a check for anisotropy once it's an available filter option
        createInfo.compareEnable = false;
        createInfo.compareOp = VK_COMPARE_OP_NEVER;
        createInfo.borderColor = VK_BORDER_COLOR_INT_TRANSPARENT_BLACK;
        createInfo.unnormalizedCoordinates = VK_FALSE;
        createInfo.addressModeU = FfxmGetAddressModeVK(pipelineDescription->samplers[currentSamplerIndex].addressModeU);
        createInfo.addressModeV = FfxmGetAddressModeVK(pipelineDescription->samplers[currentSamplerIndex].addressModeV);
        createInfo.addressModeW = FfxmGetAddressModeVK(pipelineDescription->samplers[currentSamplerIndex].addressModeW);

        // Set the right filter
        switch (pipelineDescription->samplers[currentSamplerIndex].filter)
        {
        case FFXM_FILTER_TYPE_MINMAGMIP_POINT:
            createInfo.minFilter = VK_FILTER_NEAREST;
            createInfo.magFilter = VK_FILTER_NEAREST;
            createInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
            break;
        case FFXM_FILTER_TYPE_MINMAGMIP_LINEAR:
            createInfo.minFilter = VK_FILTER_LINEAR;
            createInfo.magFilter = VK_FILTER_LINEAR;
            createInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
            break;
        case FFXM_FILTER_TYPE_MINMAGLINEARMIP_POINT:
            createInfo.minFilter = VK_FILTER_LINEAR;
            createInfo.magFilter = VK_FILTER_LINEAR;
            createInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
            break;

        default:
            FFXM_ASSERT_MESSAGE(false, "ffxmInterface: Vulkan: Unsupported filter type requested. Please implement");
            break;
        }

        // Create the sampler only if it is needed
        const FfxmUInt32 curBinding = pipelineDescription->samplers[currentSamplerIndex].binding;
        for (FfxmUInt32 curBlobSamplerIdx = 0; curBlobSamplerIdx < shaderBlob.samplerCount; ++curBlobSamplerIdx)
        {
            const FfxmUInt32 blobBinding = shaderBlob.boundSamplers[curBlobSamplerIdx];
            if (curBinding == blobBinding || (blobBinding >= 1000 && curBinding == (blobBinding - 1000)))
            {
                if (curBlobSamplerIdx < FFXM_MAX_SAMPLERS)
                {
                    if (backendContext->vkFunctionTable.vkCreateSampler(backendContext->device, &createInfo, nullptr, &pPipelineLayout->samplers[curBlobSamplerIdx]) != VK_SUCCESS) {
                        cleanupPartialComputePipeline(VK_NULL_HANDLE);
                        return FFXM_ERROR_BACKEND_API_ERROR;
                    }
                }
                break;
            }
        }
    }

    // Setup descriptor sets
    VkDescriptorSetLayoutBinding layoutBindings[MAX_DESCRIPTOR_SETS][MAX_DESCRIPTOR_SET_LAYOUTS];
    FfxmUInt32 numLayoutBindings[MAX_DESCRIPTOR_SETS] = { 0 };

    // Support more when needed
    VkShaderStageFlags shaderStageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

    // Samplers - just the static ones for now
    for (FfxmUInt32 currentSamplerIndex = 0; currentSamplerIndex < shaderBlob.samplerCount && currentSamplerIndex < FFXM_MAX_SAMPLERS; ++currentSamplerIndex)
    {
        FfxmUInt32 set = shaderBlob.boundSamplerSets[currentSamplerIndex];
        FfxmUInt32 binding = shaderBlob.boundSamplers[currentSamplerIndex];
        layoutBindings[set][numLayoutBindings[set]++] =
            { binding, VK_DESCRIPTOR_TYPE_SAMPLER, shaderBlob.boundSamplerCounts[currentSamplerIndex], shaderStageFlags, &pPipelineLayout->samplers[currentSamplerIndex] };
    }

    // Texture SRVs
    for (FfxmUInt32 srvIndex = 0; srvIndex < shaderBlob.srvTextureCount; ++srvIndex)
    {
        FfxmUInt32 set = shaderBlob.boundSRVTextureSets[srvIndex];
        layoutBindings[set][numLayoutBindings[set]++] = { shaderBlob.boundSRVTextures[srvIndex], VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
            shaderBlob.boundSRVTextureCounts[srvIndex], shaderStageFlags, nullptr };
    }

    // Buffer SRVs
    for (FfxmUInt32 srvIndex = 0; srvIndex < shaderBlob.srvBufferCount; ++srvIndex)
    {
        FfxmUInt32 set = shaderBlob.boundSRVBufferSets[srvIndex];
        layoutBindings[set][numLayoutBindings[set]++] = { shaderBlob.boundSRVBuffers[srvIndex], VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            shaderBlob.boundSRVBufferCounts[srvIndex], shaderStageFlags, nullptr};
    }

    // Texture UAVs
    for (FfxmUInt32 uavIndex = 0; uavIndex < shaderBlob.uavTextureCount; ++uavIndex)
    {
        FfxmUInt32 set = shaderBlob.boundUAVTextureSets[uavIndex];
        layoutBindings[set][numLayoutBindings[set]++] = { shaderBlob.boundUAVTextures[uavIndex], VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
            shaderBlob.boundUAVTextureCounts[uavIndex], shaderStageFlags, nullptr };
    }

    // Buffer UAVs
    for (FfxmUInt32 uavIndex = 0; uavIndex < shaderBlob.uavBufferCount; ++uavIndex)
    {
        FfxmUInt32 set = shaderBlob.boundUAVBufferSets[uavIndex];
        layoutBindings[set][numLayoutBindings[set]++] = { shaderBlob.boundUAVBuffers[uavIndex], VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            shaderBlob.boundUAVBufferCounts[uavIndex], shaderStageFlags, nullptr };
    }

    // Constant buffers (uniforms)
    for (FfxmUInt32 cbIndex = 0; cbIndex < shaderBlob.cbvCount; ++cbIndex)
    {
        FfxmUInt32 set = shaderBlob.boundConstantBufferSets[cbIndex];
        layoutBindings[set][numLayoutBindings[set]++] = { shaderBlob.boundConstantBuffers[cbIndex], VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
            shaderBlob.boundConstantBufferCounts[cbIndex], shaderStageFlags, nullptr };
    }

    // Create the descriptor layout

    FfxmUInt32 numDescriptorSets = 0;
    FfxmUInt32 nonEmptySets = 0;
    for (FfxmUInt32 setIndex = 0; setIndex < MAX_DESCRIPTOR_SETS; ++setIndex) {
        if (numLayoutBindings[setIndex] != 0) nonEmptySets++;
    }

#if defined(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME)
    const bool usePushDesc = backendContext->pushDescriptorSupported &&
                             backendContext->vkFunctionTable.vkCmdPushDescriptorSetKHR != nullptr &&
                             nonEmptySets == 1 &&
                             numLayoutBindings[0] <= backendContext->maxPushDescriptors;
#else
    const bool usePushDesc = false;
#endif
    pPipelineLayout->usesPushDescriptors = usePushDesc;

    for (FfxmUInt32 setIndex = 0; setIndex < MAX_DESCRIPTOR_SETS; ++setIndex)
    {
        if (numLayoutBindings[setIndex] != 0)
        {
            VkDescriptorSetLayoutCreateInfo layoutInfo = {};
            layoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
#if defined(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME)
            if (usePushDesc && setIndex == 0) {
                layoutInfo.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
            }
#endif
            layoutInfo.bindingCount = numLayoutBindings[setIndex];
            layoutInfo.pBindings = layoutBindings[setIndex];

            if (backendContext->vkFunctionTable.vkCreateDescriptorSetLayout(backendContext->device, &layoutInfo, nullptr, &pPipelineLayout->descriptorSetLayout[setIndex]) != VK_SUCCESS) {
                cleanupPartialComputePipeline(VK_NULL_HANDLE);
                return FFXM_ERROR_BACKEND_API_ERROR;
            }
            numDescriptorSets++;
        }
    }

    // allocate descriptor sets (skipped when push descriptors are active for set 0)
    pPipelineLayout->descriptorSetIndex = 0;
    pPipelineLayout->committedDescriptorSetIndex = 0;
    if (!usePushDesc) {
        for (FfxmUInt32 i = 0; i < FFXM_MAX_QUEUED_FRAMES; i++)
        {
            VkDescriptorSetAllocateInfo allocateInfo = {};
            allocateInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
            allocateInfo.descriptorPool = backendContext->descriptorPool;
            allocateInfo.descriptorSetCount = numDescriptorSets;
            allocateInfo.pSetLayouts = pPipelineLayout->descriptorSetLayout;

            if (backendContext->vkFunctionTable.vkAllocateDescriptorSets(backendContext->device, &allocateInfo, pPipelineLayout->descriptorSets[i]) != VK_SUCCESS) {
                cleanupPartialComputePipeline(VK_NULL_HANDLE);
                return FFXM_ERROR_BACKEND_API_ERROR;
            }
        }
    }

    // create the pipeline layout
    VkPipelineLayoutCreateInfo pipelineLayoutInfo{};
    pipelineLayoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pipelineLayoutInfo.setLayoutCount = numDescriptorSets;
    pipelineLayoutInfo.pSetLayouts = pPipelineLayout->descriptorSetLayout;
    pipelineLayoutInfo.pushConstantRangeCount = 0;
    pipelineLayoutInfo.pPushConstantRanges = nullptr;

    if (backendContext->vkFunctionTable.vkCreatePipelineLayout(backendContext->device, &pipelineLayoutInfo, nullptr, &pPipelineLayout->pipelineLayout) != VK_SUCCESS) {
        cleanupPartialComputePipeline(VK_NULL_HANDLE);
        return FFXM_ERROR_BACKEND_API_ERROR;
    }

    ffxmCopyWideName(pPipelineLayout->name, pipelineDescription->name);
    pPipelineLayout->effectContextId = effectContextId;
    pPipelineLayout->effect = effect;
    pPipelineLayout->pass = pass;

    // set the root signature to pipeline
    outPipeline->rootSignature = reinterpret_cast<FfxmRootSignature>(pPipelineLayout);

    // Only set the command signature if this is setup as an indirect workload
    if (pipelineDescription->indirectWorkload)
    {
        // Only need the stride ahead of time in Vulkan
        outPipeline->cmdSignature = reinterpret_cast<FfxmCommandSignature>(sizeof(VkDispatchIndirectCommand));
    }
    else
    {
        outPipeline->cmdSignature = nullptr;
    }

    // populate the pipeline information for this pass
    outPipeline->srvTextureCount = shaderBlob.srvTextureCount;
    outPipeline->srvBufferCount  = shaderBlob.srvBufferCount;
    outPipeline->uavTextureCount = shaderBlob.uavTextureCount;
    outPipeline->uavBufferCount = shaderBlob.uavBufferCount;

    // Todo when needed
    //outPipeline->samplerCount      = shaderBlob.samplerCount;
    //outPipeline->rtAccelStructCount= shaderBlob.rtAccelStructCount;

    outPipeline->constCount = shaderBlob.cbvCount;

    outPipeline->descriptorSetCount = numDescriptorSets;

    for (FfxmUInt32 srvIndex = 0; srvIndex < outPipeline->srvTextureCount; ++srvIndex)
    {
        outPipeline->srvTextureBindings[srvIndex].slotIndex = shaderBlob.boundSRVTextures[srvIndex];
        outPipeline->srvTextureBindings[srvIndex].bindCount = shaderBlob.boundSRVTextureCounts[srvIndex];
        outPipeline->srvTextureBindings[srvIndex].bindSet = shaderBlob.boundSRVTextureSets[srvIndex];
        ffxmWidenAscii(outPipeline->srvTextureBindings[srvIndex].name, shaderBlob.boundSRVTextureNames[srvIndex]);
    }
    for (FfxmUInt32 srvIndex = 0; srvIndex < outPipeline->srvBufferCount; ++srvIndex)
    {
        outPipeline->srvBufferBindings[srvIndex].slotIndex = shaderBlob.boundSRVBuffers[srvIndex];
        outPipeline->srvBufferBindings[srvIndex].bindCount = shaderBlob.boundSRVBufferCounts[srvIndex];
        outPipeline->srvBufferBindings[srvIndex].bindSet = shaderBlob.boundSRVBufferSets[srvIndex];
        ffxmWidenAscii(outPipeline->srvBufferBindings[srvIndex].name, shaderBlob.boundSRVBufferNames[srvIndex]);
    }
    for (FfxmUInt32 uavIndex = 0; uavIndex < outPipeline->uavTextureCount; ++uavIndex)
    {
        outPipeline->uavTextureBindings[uavIndex].slotIndex = shaderBlob.boundUAVTextures[uavIndex];
        outPipeline->uavTextureBindings[uavIndex].bindCount = shaderBlob.boundUAVTextureCounts[uavIndex];
        outPipeline->uavTextureBindings[uavIndex].bindSet = shaderBlob.boundUAVTextureSets[uavIndex];
        ffxmWidenAscii(outPipeline->uavTextureBindings[uavIndex].name, shaderBlob.boundUAVTextureNames[uavIndex]);
    }
    for (FfxmUInt32 uavIndex = 0; uavIndex < outPipeline->uavBufferCount; ++uavIndex)
    {
        outPipeline->uavBufferBindings[uavIndex].slotIndex = shaderBlob.boundUAVBuffers[uavIndex];
        outPipeline->uavBufferBindings[uavIndex].bindCount = shaderBlob.boundUAVBufferCounts[uavIndex];
        outPipeline->uavBufferBindings[uavIndex].bindSet = shaderBlob.boundUAVBufferSets[uavIndex];
        ffxmWidenAscii(outPipeline->uavBufferBindings[uavIndex].name, shaderBlob.boundUAVBufferNames[uavIndex]);
    }
    for (FfxmUInt32 cbIndex = 0; cbIndex < outPipeline->constCount; ++cbIndex)
    {
        outPipeline->constantBufferBindings[cbIndex].slotIndex = shaderBlob.boundConstantBuffers[cbIndex];
        outPipeline->constantBufferBindings[cbIndex].bindCount = shaderBlob.boundConstantBufferCounts[cbIndex];
        outPipeline->constantBufferBindings[cbIndex].bindSet = shaderBlob.boundConstantBufferSets[cbIndex];
        ffxmWidenAscii(outPipeline->constantBufferBindings[cbIndex].name, shaderBlob.boundConstantBufferNames[cbIndex]);
    }

    //////////////////////////////////////////////////////////////////////////
    // pipeline creation
    FfxmDeviceCapabilities capabilities;
    backendInterface->fpGetDeviceCapabilities(backendInterface, &capabilities);

    // shader module
    VkShaderModule shaderModule = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo shaderModuleCreateInfo = {};
    shaderModuleCreateInfo.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    shaderModuleCreateInfo.pCode = (FfxmUInt32*)shaderBlob.data;
    shaderModuleCreateInfo.codeSize = shaderBlob.size;

    VkResult smRes = backendContext->vkFunctionTable.vkCreateShaderModule(backendContext->device, &shaderModuleCreateInfo, nullptr, &shaderModule);
    if (smRes != VK_SUCCESS) {
        FFXM_VK_LOGE("vkCreateShaderModule failed: %d, pass %d, blob size %zu", (int)smRes, (int)pass, shaderBlob.size);
        cleanupPartialComputePipeline(VK_NULL_HANDLE);
        return FFXM_ERROR_BACKEND_API_ERROR;
    }

    // fill out shader stage create info
    VkPipelineShaderStageCreateInfo shaderStageCreateInfo = {};
    shaderStageCreateInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    shaderStageCreateInfo.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    shaderStageCreateInfo.pName = "main";
    shaderStageCreateInfo.module = shaderModule;

    // check if wave64 is requested
    bool isWave64 = false;
    ffxmIsWave64(effect, permutationOptions, isWave64);
    VkPipelineShaderStageRequiredSubgroupSizeCreateInfoEXT subgroupSizeCreateInfo = {};
    if (isWave64 && (capabilities.waveLaneCountMin == 32 && capabilities.waveLaneCountMax == 64))
    {
        subgroupSizeCreateInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO_EXT;
        subgroupSizeCreateInfo.requiredSubgroupSize = 64;
        shaderStageCreateInfo.pNext = &subgroupSizeCreateInfo;
    }

    // create the compute pipeline
    VkComputePipelineCreateInfo pipelineCreateInfo = {};
    pipelineCreateInfo.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    pipelineCreateInfo.stage = shaderStageCreateInfo;
    pipelineCreateInfo.layout = pPipelineLayout->pipelineLayout;

    VkPipeline computePipeline = VK_NULL_HANDLE;
    VkResult cpRes = backendContext->vkFunctionTable.vkCreateComputePipelines(backendContext->device, backendContext->pipelineCache, 1, &pipelineCreateInfo, nullptr, &computePipeline);
    if (cpRes != VK_SUCCESS) {
        FFXM_VK_LOGE("vkCreateComputePipelines failed: %d, pass %d, isWave64=%d", (int)cpRes, (int)pass, (int)isWave64);
        cleanupPartialComputePipeline(shaderModule);
        return FFXM_ERROR_BACKEND_API_ERROR;
    }

    // done with shader module, so clean up
    backendContext->vkFunctionTable.vkDestroyShaderModule(backendContext->device, shaderModule, nullptr);

    // set the pipeline
    outPipeline->pipeline = reinterpret_cast<FfxmPipeline>(computePipeline);

    return FFXM_OK;
}

FfxmErrorCode CreateGraphicsPipelineVK(FfxmInterface* backendInterface,
    FfxmEffect effect,
    FfxmPass pass,
	[[maybe_unused]] FfxmShaderQuality qualityPreset,
    FfxmUInt32 permutationOptions,
    const FfxmPipelineDescription* pipelineDescription,
    FfxmUInt32 effectContextId,
    FfxmPipelineState* outPipeline)
{
    FFXM_ASSERT(NULL != backendInterface);
    FFXM_ASSERT(NULL != pipelineDescription);

    BackendContext_VK* backendContext = (BackendContext_VK*)backendInterface->scratchBuffer;
    BackendContext_VK::EffectContext& effectContext = backendContext->pEffectContexts[effectContextId];

    // start by fetching the shader blob
    FfxmShaderBlob shaderBlob = { }, vertShaderBlob = { };
    ffxmGetPermutationBlobByIndex(effect, pass, permutationOptions, &shaderBlob, &vertShaderBlob);
    FFXM_ASSERT(shaderBlob.data && shaderBlob.size);
    FFXM_ASSERT(vertShaderBlob.data && vertShaderBlob.size);
    if (!shaderBlob.data || !shaderBlob.size || !vertShaderBlob.data || !vertShaderBlob.size) {
        return FFXM_ERROR_INVALID_ARGUMENT;
    }

    //////////////////////////////////////////////////////////////////////////
    // One root signature (or pipeline layout) per pipeline
    FFXM_ASSERT_MESSAGE(effectContext.nextPipelineLayout < (effectContextId * FFXM_MAX_PASS_COUNT) + FFXM_MAX_PASS_COUNT, "ffxmInterface: Vulkan: Ran out of pipeline layouts. Please increase FFXM_MAX_PASS_COUNT");
    if (effectContext.nextPipelineLayout >= (effectContextId * FFXM_MAX_PASS_COUNT) + FFXM_MAX_PASS_COUNT) {
        return FFXM_ERROR_OUT_OF_RANGE;
    }
    const FfxmUInt32 allocatedPipelineLayoutIndex = effectContext.nextPipelineLayout++;
    BackendContext_VK::PipelineLayout* pPipelineLayout = &backendContext->pPipelineLayouts[allocatedPipelineLayoutIndex];
    memset(pPipelineLayout, 0, sizeof(BackendContext_VK::PipelineLayout));

    auto cleanupPartialGraphicsPipeline = [&]() {
        if (pPipelineLayout->fragShaderModule != VK_NULL_HANDLE) {
            backendContext->vkFunctionTable.vkDestroyShaderModule(backendContext->device, pPipelineLayout->fragShaderModule, nullptr);
            pPipelineLayout->fragShaderModule = VK_NULL_HANDLE;
        }
        if (pPipelineLayout->vertShaderModule != VK_NULL_HANDLE) {
            backendContext->vkFunctionTable.vkDestroyShaderModule(backendContext->device, pPipelineLayout->vertShaderModule, nullptr);
            pPipelineLayout->vertShaderModule = VK_NULL_HANDLE;
        }
        if (pPipelineLayout->pipelineLayout != VK_NULL_HANDLE) {
            backendContext->vkFunctionTable.vkDestroyPipelineLayout(backendContext->device, pPipelineLayout->pipelineLayout, VK_NULL_HANDLE);
            pPipelineLayout->pipelineLayout = VK_NULL_HANDLE;
        }
        for (FfxmUInt32 i = 0; i < MAX_DESCRIPTOR_SETS; i++) {
            if (pPipelineLayout->descriptorSetLayout[i] != VK_NULL_HANDLE) {
                backendContext->vkFunctionTable.vkDestroyDescriptorSetLayout(backendContext->device, pPipelineLayout->descriptorSetLayout[i], VK_NULL_HANDLE);
                pPipelineLayout->descriptorSetLayout[i] = VK_NULL_HANDLE;
            }
        }
        for (FfxmUInt32 i = 0; i < FFXM_MAX_SAMPLERS; ++i) {
            if (pPipelineLayout->samplers[i] != VK_NULL_HANDLE) {
                backendContext->vkFunctionTable.vkDestroySampler(backendContext->device, pPipelineLayout->samplers[i], VK_NULL_HANDLE);
                pPipelineLayout->samplers[i] = VK_NULL_HANDLE;
            }
        }
        if (effectContext.nextPipelineLayout > allocatedPipelineLayoutIndex) {
            effectContext.nextPipelineLayout = allocatedPipelineLayoutIndex;
        }
        memset(pPipelineLayout, 0, sizeof(BackendContext_VK::PipelineLayout));
        if (outPipeline) {
            memset(outPipeline, 0, sizeof(FfxmPipelineState));
        }
    };

    // Start by creating samplers
    FFXM_ASSERT(pipelineDescription->samplerCount <= FFXM_MAX_SAMPLERS);

    for (FfxmUInt32 currentSamplerIndex = 0; currentSamplerIndex < pipelineDescription->samplerCount; ++currentSamplerIndex)
    {
        VkSamplerCreateInfo createInfo = {};
        createInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        createInfo.pNext = nullptr;
        createInfo.flags = 0;
        createInfo.minLod = 0.f;
        createInfo.maxLod = VK_LOD_CLAMP_NONE;
        createInfo.anisotropyEnable = false; // TODO: Do a check for anisotropy once it's an available filter option
        createInfo.compareEnable = false;
        createInfo.compareOp = VK_COMPARE_OP_NEVER;
        createInfo.borderColor = VK_BORDER_COLOR_INT_TRANSPARENT_BLACK;
        createInfo.unnormalizedCoordinates = VK_FALSE;
        createInfo.addressModeU = FfxmGetAddressModeVK(pipelineDescription->samplers[currentSamplerIndex].addressModeU);
        createInfo.addressModeV = FfxmGetAddressModeVK(pipelineDescription->samplers[currentSamplerIndex].addressModeV);
        createInfo.addressModeW = FfxmGetAddressModeVK(pipelineDescription->samplers[currentSamplerIndex].addressModeW);

        // Set the right filter
        switch (pipelineDescription->samplers[currentSamplerIndex].filter)
        {
        case FFXM_FILTER_TYPE_MINMAGMIP_POINT:
            createInfo.minFilter = VK_FILTER_NEAREST;
            createInfo.magFilter = VK_FILTER_NEAREST;
            createInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
            break;
        case FFXM_FILTER_TYPE_MINMAGMIP_LINEAR:
            createInfo.minFilter = VK_FILTER_LINEAR;
            createInfo.magFilter = VK_FILTER_LINEAR;
            createInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
            break;
        case FFXM_FILTER_TYPE_MINMAGLINEARMIP_POINT:
            createInfo.minFilter = VK_FILTER_LINEAR;
            createInfo.magFilter = VK_FILTER_LINEAR;
            createInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
            break;

        default:
            FFXM_ASSERT_MESSAGE(false, "ffxmInterface: Vulkan: Unsupported filter type requested. Please implement");
            break;
        }

        // Create the sampler only if is needed
        const FfxmUInt32 curBinding = pipelineDescription->samplers[currentSamplerIndex].binding;
        for (FfxmUInt32 curBlobSamplerIdx = 0; curBlobSamplerIdx < shaderBlob.samplerCount; ++curBlobSamplerIdx)
        {
            const FfxmUInt32 blobBinding = shaderBlob.boundSamplers[curBlobSamplerIdx];
            if (curBinding == blobBinding || (blobBinding >= 1000 && curBinding == (blobBinding - 1000)))
            {
                if (curBlobSamplerIdx < FFXM_MAX_SAMPLERS)
                {
                    if (backendContext->vkFunctionTable.vkCreateSampler(backendContext->device, &createInfo, nullptr, &pPipelineLayout->samplers[curBlobSamplerIdx]) != VK_SUCCESS) {
                        cleanupPartialGraphicsPipeline();
                        return FFXM_ERROR_BACKEND_API_ERROR;
                    }
                }
                break;
            }
        }

    }

    // Setup descriptor sets
    VkDescriptorSetLayoutBinding layoutBindings[MAX_DESCRIPTOR_SETS][MAX_DESCRIPTOR_SET_LAYOUTS];
    FfxmUInt32 numLayoutBindings[MAX_DESCRIPTOR_SETS] = { 0 };

    // Support more when needed
    VkShaderStageFlags shaderStageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;

    // Samplers - just the static ones for now
    for (FfxmUInt32 currentSamplerIndex = 0; currentSamplerIndex < shaderBlob.samplerCount && currentSamplerIndex < FFXM_MAX_SAMPLERS; ++currentSamplerIndex)
    {
        FfxmUInt32 set = shaderBlob.boundSamplerSets[currentSamplerIndex];
        FfxmUInt32 binding = shaderBlob.boundSamplers[currentSamplerIndex];
        layoutBindings[set][numLayoutBindings[set]++] =
            { binding, VK_DESCRIPTOR_TYPE_SAMPLER, shaderBlob.boundSamplerCounts[currentSamplerIndex], shaderStageFlags, &pPipelineLayout->samplers[currentSamplerIndex] };
    }

    // Texture SRVs
    for (FfxmUInt32 srvIndex = 0; srvIndex < shaderBlob.srvTextureCount; ++srvIndex)
    {
        FfxmUInt32 set = shaderBlob.boundSRVTextureSets[srvIndex];
        layoutBindings[set][numLayoutBindings[set]++] = { shaderBlob.boundSRVTextures[srvIndex], VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
            shaderBlob.boundSRVTextureCounts[srvIndex], shaderStageFlags, nullptr };
    }

    // Buffer SRVs
    for (FfxmUInt32 srvIndex = 0; srvIndex < shaderBlob.srvBufferCount; ++srvIndex)
    {
        FfxmUInt32 set = shaderBlob.boundSRVBufferSets[srvIndex];
        layoutBindings[set][numLayoutBindings[set]++] = { shaderBlob.boundSRVBuffers[srvIndex], VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            shaderBlob.boundSRVBufferCounts[srvIndex], shaderStageFlags, nullptr};
    }

    // Texture UAVs
    for (FfxmUInt32 uavIndex = 0; uavIndex < shaderBlob.uavTextureCount; ++uavIndex)
    {
        FfxmUInt32 set = shaderBlob.boundUAVTextureSets[uavIndex];
        layoutBindings[set][numLayoutBindings[set]++] = { shaderBlob.boundUAVTextures[uavIndex], VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
            shaderBlob.boundUAVTextureCounts[uavIndex], shaderStageFlags, nullptr };
    }

    // Buffer UAVs
    for (FfxmUInt32 uavIndex = 0; uavIndex < shaderBlob.uavBufferCount; ++uavIndex)
    {
        FfxmUInt32 set = shaderBlob.boundUAVBufferSets[uavIndex];
        layoutBindings[set][numLayoutBindings[set]++] = { shaderBlob.boundUAVBuffers[uavIndex], VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            shaderBlob.boundUAVBufferCounts[uavIndex], shaderStageFlags, nullptr };
    }

    // Constant buffers (uniforms)
    for (FfxmUInt32 cbIndex = 0; cbIndex < shaderBlob.cbvCount; ++cbIndex)
    {
        FfxmUInt32 set = shaderBlob.boundConstantBufferSets[cbIndex];
        layoutBindings[set][numLayoutBindings[set]++] = { shaderBlob.boundConstantBuffers[cbIndex], VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
            shaderBlob.boundConstantBufferCounts[cbIndex], shaderStageFlags, nullptr };
    }

    // Create the descriptor layout

    FfxmUInt32 numDescriptorSets = 0;

    for (FfxmUInt32 setIndex = 0; setIndex < MAX_DESCRIPTOR_SETS; ++setIndex)
    {
        if (numLayoutBindings[setIndex] != 0)
        {
            VkDescriptorSetLayoutCreateInfo layoutInfo = {};
            layoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
            layoutInfo.bindingCount = numLayoutBindings[setIndex];
            layoutInfo.pBindings = layoutBindings[setIndex];

            if (backendContext->vkFunctionTable.vkCreateDescriptorSetLayout(backendContext->device, &layoutInfo, nullptr, &pPipelineLayout->descriptorSetLayout[setIndex]) != VK_SUCCESS) {
                cleanupPartialGraphicsPipeline();
                return FFXM_ERROR_BACKEND_API_ERROR;
            }
            numDescriptorSets++;
        }
    }

    // allocate descriptor sets
    pPipelineLayout->descriptorSetIndex = 0;
    pPipelineLayout->committedDescriptorSetIndex = 0;
    for (FfxmUInt32 i = 0; i < FFXM_MAX_QUEUED_FRAMES; i++)
    {
        VkDescriptorSetAllocateInfo allocateInfo = {};
        allocateInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        allocateInfo.descriptorPool = backendContext->descriptorPool;
        allocateInfo.descriptorSetCount = numDescriptorSets;
        allocateInfo.pSetLayouts = pPipelineLayout->descriptorSetLayout;

        if (backendContext->vkFunctionTable.vkAllocateDescriptorSets(backendContext->device, &allocateInfo, pPipelineLayout->descriptorSets[i]) != VK_SUCCESS) {
            cleanupPartialGraphicsPipeline();
            return FFXM_ERROR_BACKEND_API_ERROR;
        }
    }

    // create the pipeline layout
    VkPipelineLayoutCreateInfo pipelineLayoutInfo{};
    pipelineLayoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pipelineLayoutInfo.setLayoutCount = numDescriptorSets;
    pipelineLayoutInfo.pSetLayouts = pPipelineLayout->descriptorSetLayout;
    pipelineLayoutInfo.pushConstantRangeCount = 0;
    pipelineLayoutInfo.pPushConstantRanges = nullptr;

    if (backendContext->vkFunctionTable.vkCreatePipelineLayout(backendContext->device, &pipelineLayoutInfo, nullptr, &pPipelineLayout->pipelineLayout) != VK_SUCCESS) {
        cleanupPartialGraphicsPipeline();
        return FFXM_ERROR_BACKEND_API_ERROR;
    }

    ffxmCopyWideName(pPipelineLayout->name, pipelineDescription->name);
    pPipelineLayout->effectContextId = effectContextId;
    pPipelineLayout->effect = effect;
    pPipelineLayout->pass = pass;

    // set the root signature to pipeline
    outPipeline->rootSignature = reinterpret_cast<FfxmRootSignature>(pPipelineLayout);

    // Only set the command signature if this is setup as an indirect workload
    if (pipelineDescription->indirectWorkload)
    {
        // Only need the stride ahead of time in Vulkan
        outPipeline->cmdSignature = reinterpret_cast<FfxmCommandSignature>(sizeof(VkDispatchIndirectCommand));
    }
    else
    {
        outPipeline->cmdSignature = nullptr;
    }

    // populate the pipeline information for this pass
    outPipeline->srvTextureCount = shaderBlob.srvTextureCount;
    outPipeline->srvBufferCount  = shaderBlob.srvBufferCount;
    outPipeline->uavTextureCount = shaderBlob.uavTextureCount;
    outPipeline->uavBufferCount = shaderBlob.uavBufferCount;

    // Todo when needed
    //outPipeline->samplerCount      = shaderBlob.samplerCount;
    //outPipeline->rtAccelStructCount= shaderBlob.rtAccelStructCount;

    outPipeline->constCount = shaderBlob.cbvCount;
    outPipeline->rtCount = shaderBlob.rtTextureCount;

    outPipeline->descriptorSetCount = numDescriptorSets;

    for (FfxmUInt32 srvIndex = 0; srvIndex < outPipeline->srvTextureCount; ++srvIndex)
    {
        outPipeline->srvTextureBindings[srvIndex].slotIndex = shaderBlob.boundSRVTextures[srvIndex];
        outPipeline->srvTextureBindings[srvIndex].bindCount = shaderBlob.boundSRVTextureCounts[srvIndex];
        outPipeline->srvTextureBindings[srvIndex].bindSet = shaderBlob.boundSRVTextureSets[srvIndex];
        ffxmWidenAscii(outPipeline->srvTextureBindings[srvIndex].name, shaderBlob.boundSRVTextureNames[srvIndex]);
    }
    for (FfxmUInt32 srvIndex = 0; srvIndex < outPipeline->srvBufferCount; ++srvIndex)
    {
        outPipeline->srvBufferBindings[srvIndex].slotIndex = shaderBlob.boundSRVBuffers[srvIndex];
        outPipeline->srvBufferBindings[srvIndex].bindCount = shaderBlob.boundSRVBufferCounts[srvIndex];
        outPipeline->srvBufferBindings[srvIndex].bindSet = shaderBlob.boundSRVBufferSets[srvIndex];
        ffxmWidenAscii(outPipeline->srvBufferBindings[srvIndex].name, shaderBlob.boundSRVBufferNames[srvIndex]);
    }
    for (FfxmUInt32 uavIndex = 0; uavIndex < outPipeline->uavTextureCount; ++uavIndex)
    {
        outPipeline->uavTextureBindings[uavIndex].slotIndex = shaderBlob.boundUAVTextures[uavIndex];
        outPipeline->uavTextureBindings[uavIndex].bindCount = shaderBlob.boundUAVTextureCounts[uavIndex];
        outPipeline->uavTextureBindings[uavIndex].bindSet = shaderBlob.boundUAVTextureSets[uavIndex];
        ffxmWidenAscii(outPipeline->uavTextureBindings[uavIndex].name, shaderBlob.boundUAVTextureNames[uavIndex]);
    }
    for (FfxmUInt32 uavIndex = 0; uavIndex < outPipeline->uavBufferCount; ++uavIndex)
    {
        outPipeline->uavBufferBindings[uavIndex].slotIndex = shaderBlob.boundUAVBuffers[uavIndex];
        outPipeline->uavBufferBindings[uavIndex].bindCount = shaderBlob.boundUAVBufferCounts[uavIndex];
        outPipeline->uavBufferBindings[uavIndex].bindSet = shaderBlob.boundUAVBufferSets[uavIndex];
        ffxmWidenAscii(outPipeline->uavBufferBindings[uavIndex].name, shaderBlob.boundUAVBufferNames[uavIndex]);
    }
	for(FfxmUInt32 rtIndex = 0; rtIndex < outPipeline->rtCount; ++rtIndex)
	{
		outPipeline->rtBindings[rtIndex].slotIndex = shaderBlob.boundRTTextures[rtIndex];
		ffxmWidenAscii(outPipeline->rtBindings[rtIndex].name, shaderBlob.boundRTTextureNames[rtIndex]);
	}
    for (FfxmUInt32 cbIndex = 0; cbIndex < outPipeline->constCount; ++cbIndex)
    {
        outPipeline->constantBufferBindings[cbIndex].slotIndex = shaderBlob.boundConstantBuffers[cbIndex];
        outPipeline->constantBufferBindings[cbIndex].bindCount = shaderBlob.boundConstantBufferCounts[cbIndex];
        outPipeline->constantBufferBindings[cbIndex].bindSet = shaderBlob.boundConstantBufferSets[cbIndex];
        ffxmWidenAscii(outPipeline->constantBufferBindings[cbIndex].name, shaderBlob.boundConstantBufferNames[cbIndex]);
    }

    //////////////////////////////////////////////////////////////////////////
    // pipeline creation
    FfxmDeviceCapabilities capabilities;
    backendInterface->fpGetDeviceCapabilities(backendInterface, &capabilities);

    // shader module
    VkShaderModuleCreateInfo shaderModuleCreateInfo = {};
    shaderModuleCreateInfo.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    shaderModuleCreateInfo.pCode = (FfxmUInt32*)shaderBlob.data;
    shaderModuleCreateInfo.codeSize = shaderBlob.size;

    if (backendContext->vkFunctionTable.vkCreateShaderModule(backendContext->device, &shaderModuleCreateInfo, nullptr, &pPipelineLayout->fragShaderModule) != VK_SUCCESS) {
        cleanupPartialGraphicsPipeline();
        return FFXM_ERROR_BACKEND_API_ERROR;
    }

    shaderModuleCreateInfo = {};
    shaderModuleCreateInfo.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    shaderModuleCreateInfo.pCode = (FfxmUInt32*)vertShaderBlob.data;
    shaderModuleCreateInfo.codeSize = vertShaderBlob.size;

    if (backendContext->vkFunctionTable.vkCreateShaderModule(backendContext->device, &shaderModuleCreateInfo, nullptr, &pPipelineLayout->vertShaderModule) != VK_SUCCESS) {
        cleanupPartialGraphicsPipeline();
        return FFXM_ERROR_BACKEND_API_ERROR;
    }

    // Defer renderpass, framebuffer, graphics pipeline creation to dispatch
    return FFXM_OK;
}

template<size_t SIZE, typename T> int8_t findObject(T (&objs)[SIZE], uint64_t hash)
{
    int8_t idx = -1;

    for (int8_t i = 0; i < SIZE; i++)
    {
        objs[i].visitedFlag++;

        if (objs[i].hash == hash)
        {
            objs[i].visitedFlag = 0;
            idx = i;
        }
    }

    return idx;
}

template<size_t SIZE, typename T> uint8_t getLRUIndex(T (&objs)[SIZE])
{
    FfxmUInt32 max = 0;
    uint8_t idx = 0;

    for (uint8_t i = 0; i < SIZE; i++)
    {
        if (objs[i].visitedFlag > max)
        {
            max = objs[i].visitedFlag;
            idx = i;
        }
    }

    objs[idx].visitedFlag = 0;

    return idx;
}

FfxmErrorCode getOrCreateFrameBuffer(BackendContext_VK* backendContext, FfxmGpuJobDescription* job)
{
    FFXM_ASSERT(NULL != backendContext);
    BackendContext_VK::PipelineLayout* pipelineLayout = reinterpret_cast<BackendContext_VK::PipelineLayout*>(job->fragmentJobDescription.pipeline->rootSignature);
    FfxmPipelineState* pipeline = job->fragmentJobDescription.pipeline;

    std::array<VkImageView, FFXM_MAX_NUM_RTS> attachments;
    for(FfxmUInt32 rtIndex = 0; rtIndex < pipeline->rtCount; ++rtIndex)
    {
        const FfxmUInt32 resourceIndex = job->fragmentJobDescription.rtTextures[rtIndex].internalIndex;
        VkImageViewCreateInfo createInfo = {};
        createInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        createInfo.image = backendContext->pResources[resourceIndex].imageResource;
        createInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        createInfo.format = (backendContext->pResources[resourceIndex].resourceDescription.usage & FFXM_RESOURCE_USAGE_DEPTHTARGET)
                            ? VK_FORMAT_D32_SFLOAT : ffxmGetVKSurfaceFormatFromSurfaceFormat(backendContext->pResources[resourceIndex].resourceDescription.format);
        createInfo.components.r = VK_COMPONENT_SWIZZLE_IDENTITY;
        createInfo.components.g = VK_COMPONENT_SWIZZLE_IDENTITY;
        createInfo.components.b = VK_COMPONENT_SWIZZLE_IDENTITY;
        createInfo.components.a = VK_COMPONENT_SWIZZLE_IDENTITY;
        createInfo.subresourceRange.aspectMask = (backendContext->pResources[resourceIndex].resourceDescription.usage & FFXM_RESOURCE_USAGE_DEPTHTARGET)
                                                 ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
        createInfo.subresourceRange.baseMipLevel = 0;
        createInfo.subresourceRange.levelCount = 1;
        createInfo.subresourceRange.baseArrayLayer = 0;
        createInfo.subresourceRange.layerCount = 1;

        uint64_t hash = computeHash(&createInfo, sizeof(createInfo));

        int8_t idx = findObject(pipelineLayout->imageView, hash);

        // find image view
        if (idx != -1)
        {
            pipelineLayout->imageViewIndex = idx;
        }
        else
        {
            // not find, get lru index in the array
            pipelineLayout->imageViewIndex = getLRUIndex(pipelineLayout->imageView);

            if (pipelineLayout->imageView[pipelineLayout->imageViewIndex].handle != VK_NULL_HANDLE)
            {
                backendContext->vkFunctionTable.vkDestroyImageView(backendContext->device, pipelineLayout->imageView[pipelineLayout->imageViewIndex].handle, VK_NULL_HANDLE);
            }

            if (backendContext->vkFunctionTable.vkCreateImageView(backendContext->device, &createInfo, nullptr, &pipelineLayout->imageView[pipelineLayout->imageViewIndex].handle) != VK_SUCCESS)
            {
                return FFXM_ERROR_BACKEND_API_ERROR;
            }

            pipelineLayout->imageView[pipelineLayout->imageViewIndex].hash = hash;
        }

        attachments[rtIndex] = pipelineLayout->imageView[pipelineLayout->imageViewIndex].handle;
    }

    uint64_t hash = computeHash(attachments.data(), pipeline->rtCount*sizeof(attachments[0]));

    VkFramebufferCreateInfo fbufCreateInfo = { } ;
    fbufCreateInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    fbufCreateInfo.renderPass = pipelineLayout->renderPass[pipelineLayout->renderPassIndex].handle;
    fbufCreateInfo.attachmentCount = pipeline->rtCount;
    fbufCreateInfo.width = job->fragmentJobDescription.viewport[0];
    fbufCreateInfo.height = job->fragmentJobDescription.viewport[1];
    fbufCreateInfo.layers = 1;

    hash = appendHash(&fbufCreateInfo, sizeof(fbufCreateInfo), hash);

    fbufCreateInfo.pAttachments = attachments.data();

    int8_t idx = findObject(pipelineLayout->frameBuffer, hash);

    // find frame buffer
    if (idx != -1)
    {
        pipelineLayout->frameBufferIndex = idx;
    }
    else
    {
        // not find, get lru index in the array
        pipelineLayout->frameBufferIndex = getLRUIndex(pipelineLayout->frameBuffer);

        if (pipelineLayout->frameBuffer[pipelineLayout->frameBufferIndex].handle != VK_NULL_HANDLE)
        {
            backendContext->vkFunctionTable.vkDestroyFramebuffer(backendContext->device, pipelineLayout->frameBuffer[pipelineLayout->frameBufferIndex].handle, VK_NULL_HANDLE);
        }

        if (backendContext->vkFunctionTable.vkCreateFramebuffer(backendContext->device, &fbufCreateInfo, nullptr, &pipelineLayout->frameBuffer[pipelineLayout->frameBufferIndex].handle) != VK_SUCCESS)
        {
            return FFXM_ERROR_BACKEND_API_ERROR;
        }

        pipelineLayout->frameBuffer[pipelineLayout->frameBufferIndex].hash = hash;
    }

    return FFXM_OK;
}

FfxmErrorCode getOrCreateRenderPass(BackendContext_VK* backendContext, FfxmGpuJobDescription* job)
{
    FFXM_ASSERT(NULL != backendContext);
    BackendContext_VK::PipelineLayout* pipelineLayout = reinterpret_cast<BackendContext_VK::PipelineLayout*>(job->fragmentJobDescription.pipeline->rootSignature);
    FfxmPipelineState* pipeline = job->fragmentJobDescription.pipeline;

    std::array<VkAttachmentDescription, FFXM_MAX_NUM_RTS> attachmentDescriptions;
    std::array<VkAttachmentReference, FFXM_MAX_NUM_RTS> colorAttachmentReferences;

    for(FfxmUInt32 rtIndex = 0; rtIndex < pipeline->rtCount; ++rtIndex)
    {
        const FfxmUInt32 resourceIndex = job->fragmentJobDescription.rtTextures[rtIndex].internalIndex;
        VkAttachmentDescription attachmentDescription = { };
        attachmentDescription.format = (backendContext->pResources[resourceIndex].resourceDescription.usage & FFXM_RESOURCE_USAGE_DEPTHTARGET)
                                        ? VK_FORMAT_D32_SFLOAT : ffxmGetVKSurfaceFormatFromSurfaceFormat(backendContext->pResources[resourceIndex].resourceDescription.format);
        attachmentDescription.samples = VK_SAMPLE_COUNT_1_BIT;
        attachmentDescription.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        attachmentDescription.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        attachmentDescription.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        attachmentDescription.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        attachmentDescription.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        attachmentDescription.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

        attachmentDescriptions[rtIndex] = attachmentDescription;

        VkAttachmentReference colorAttachmentReference = { };
        colorAttachmentReference.attachment = rtIndex;
        colorAttachmentReference.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

        colorAttachmentReferences[rtIndex] = colorAttachmentReference;
    }

    uint64_t hash = computeHash(attachmentDescriptions.data(), pipeline->rtCount*sizeof(attachmentDescriptions[0]));
    hash = appendHash(colorAttachmentReferences.data(), pipeline->rtCount*sizeof(colorAttachmentReferences[0]), hash);

    // Note: this is a description of how the attachments of the render pass will be used in this sub pass
    // e.g. if they will be read in shaders and/or drawn to
    VkSubpassDescription subPassDescription = {};
    subPassDescription.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subPassDescription.colorAttachmentCount = pipeline->rtCount;
    subPassDescription.pColorAttachments = colorAttachmentReferences.data();

    // Create the render pass
    VkRenderPassCreateInfo renderPassCreateInfo = {};
    renderPassCreateInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    renderPassCreateInfo.attachmentCount = pipeline->rtCount;
    renderPassCreateInfo.pAttachments = attachmentDescriptions.data();
    renderPassCreateInfo.subpassCount = 1;
    renderPassCreateInfo.pSubpasses = &subPassDescription;

    int8_t idx = findObject(pipelineLayout->renderPass, hash);

    // find render pass
    if (idx != -1)
    {
        pipelineLayout->renderPassIndex = idx;
    }
    else
    {
        // not find, get lru index in the array
        pipelineLayout->renderPassIndex = getLRUIndex(pipelineLayout->renderPass);

        if (pipelineLayout->renderPass[pipelineLayout->renderPassIndex].handle != VK_NULL_HANDLE)
        {
            backendContext->vkFunctionTable.vkDestroyRenderPass(backendContext->device, pipelineLayout->renderPass[pipelineLayout->renderPassIndex].handle, VK_NULL_HANDLE);
        }

        if (backendContext->vkFunctionTable.vkCreateRenderPass(backendContext->device, &renderPassCreateInfo, nullptr, &pipelineLayout->renderPass[pipelineLayout->renderPassIndex].handle) != VK_SUCCESS)
        {
            return FFXM_ERROR_BACKEND_API_ERROR;
        }

        pipelineLayout->renderPass[pipelineLayout->renderPassIndex].hash = hash;
    }

    return FFXM_OK;
}

FfxmErrorCode getOrCreateGraphicsPipeline(BackendContext_VK* backendContext, FfxmGpuJobDescription* job)
{
    FFXM_ASSERT(NULL != backendContext);
    BackendContext_VK::PipelineLayout* pipelineLayout = reinterpret_cast<BackendContext_VK::PipelineLayout*>(job->fragmentJobDescription.pipeline->rootSignature);
    FfxmPipelineState* pipeline = job->fragmentJobDescription.pipeline;

    // pipeline only depends on render pass, so compute hash first
    uint64_t hash = computeHash(&pipelineLayout->renderPass[pipelineLayout->renderPassIndex].handle, sizeof(pipelineLayout->renderPass[pipelineLayout->renderPassIndex].handle));

    int8_t idx = findObject(pipelineLayout->graphicsPipeline, hash);

    // find graphics pipeline
    if (idx != -1)
    {
        pipelineLayout->graphicsPipelineIndex = idx;

        // set the pipeline
        pipeline->pipeline = reinterpret_cast<FfxmPipeline>(pipelineLayout->graphicsPipeline[pipelineLayout->graphicsPipelineIndex].handle);

        return FFXM_OK;
    }

    // fill out shader stage create info
    VkPipelineShaderStageCreateInfo fragShaderStageCreateInfo = {};
    fragShaderStageCreateInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    fragShaderStageCreateInfo.stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    fragShaderStageCreateInfo.pName = "main";
    fragShaderStageCreateInfo.module = pipelineLayout->fragShaderModule;

    VkPipelineShaderStageCreateInfo vertShaderStageCreateInfo = {};
    vertShaderStageCreateInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    vertShaderStageCreateInfo.stage = VK_SHADER_STAGE_VERTEX_BIT;
    vertShaderStageCreateInfo.pName = "main";
    vertShaderStageCreateInfo.module = pipelineLayout->vertShaderModule;

    VkPipelineShaderStageCreateInfo shaderStages[] = { vertShaderStageCreateInfo, fragShaderStageCreateInfo };

    // Describe vertex input
    VkPipelineVertexInputStateCreateInfo vertexInputCreateInfo = {};
    vertexInputCreateInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    vertexInputCreateInfo.vertexBindingDescriptionCount = 0;
    vertexInputCreateInfo.pVertexBindingDescriptions = nullptr;
    vertexInputCreateInfo.vertexAttributeDescriptionCount = 0;
    vertexInputCreateInfo.pVertexAttributeDescriptions = nullptr;

    // Describe input assembly
    VkPipelineInputAssemblyStateCreateInfo inputAssemblyCreateInfo = {};
    inputAssemblyCreateInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    inputAssemblyCreateInfo.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    inputAssemblyCreateInfo.primitiveRestartEnable = VK_FALSE;

    VkPipelineViewportStateCreateInfo viewportCreateInfo = {};
    viewportCreateInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    viewportCreateInfo.viewportCount = 1;
    viewportCreateInfo.scissorCount = 1;

    VkDynamicState dynamicState[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dynamicStateCreateInfo = {};
    dynamicStateCreateInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dynamicStateCreateInfo.dynamicStateCount = 2;
    dynamicStateCreateInfo.pDynamicStates = dynamicState;

    VkPipelineRasterizationStateCreateInfo rasterizationCreateInfo = {};
    rasterizationCreateInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rasterizationCreateInfo.depthClampEnable = VK_FALSE;
    rasterizationCreateInfo.rasterizerDiscardEnable = VK_FALSE;
    rasterizationCreateInfo.polygonMode = VK_POLYGON_MODE_FILL;
    rasterizationCreateInfo.cullMode = VK_CULL_MODE_BACK_BIT;
    rasterizationCreateInfo.frontFace = VK_FRONT_FACE_CLOCKWISE;
    rasterizationCreateInfo.depthBiasEnable = VK_FALSE;
    rasterizationCreateInfo.depthBiasConstantFactor = 0.0f;
    rasterizationCreateInfo.depthBiasClamp = 0.0f;
    rasterizationCreateInfo.depthBiasSlopeFactor = 0.0f;
    rasterizationCreateInfo.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo multisampleCreateInfo = {};
    multisampleCreateInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    multisampleCreateInfo.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    multisampleCreateInfo.sampleShadingEnable = VK_FALSE;
    multisampleCreateInfo.minSampleShading = 1.0f; // 0.f
    multisampleCreateInfo.alphaToCoverageEnable = VK_FALSE;
    multisampleCreateInfo.alphaToOneEnable = VK_FALSE;

    std::array<VkPipelineColorBlendAttachmentState, FFXM_MAX_NUM_RTS> colorBlendAttachmentStates;
    for(FfxmUInt32 rtIndex = 0; rtIndex < pipeline->rtCount; ++rtIndex)
    {
        VkPipelineColorBlendAttachmentState colorBlendAttachmentState = {};
        colorBlendAttachmentState.blendEnable = VK_FALSE;
        colorBlendAttachmentState.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
        colorBlendAttachmentState.dstColorBlendFactor = VK_BLEND_FACTOR_ZERO;
        colorBlendAttachmentState.colorBlendOp = VK_BLEND_OP_ADD;
        colorBlendAttachmentState.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        colorBlendAttachmentState.dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
        colorBlendAttachmentState.alphaBlendOp = VK_BLEND_OP_ADD;
        colorBlendAttachmentState.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;

        colorBlendAttachmentStates[rtIndex] = colorBlendAttachmentState;
    }

    VkPipelineColorBlendStateCreateInfo colorBlendCreateInfo = {};
    colorBlendCreateInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    colorBlendCreateInfo.logicOpEnable = VK_FALSE;
    colorBlendCreateInfo.logicOp = VK_LOGIC_OP_COPY;
    colorBlendCreateInfo.attachmentCount = pipeline->rtCount;
    colorBlendCreateInfo.pAttachments = colorBlendAttachmentStates.data();
    colorBlendCreateInfo.blendConstants[0] = 0.0f;
    colorBlendCreateInfo.blendConstants[1] = 0.0f;
    colorBlendCreateInfo.blendConstants[2] = 0.0f;
    colorBlendCreateInfo.blendConstants[3] = 0.0f;

    // Create the graphics pipeline
    VkGraphicsPipelineCreateInfo pipelineCreateInfo = {};
    pipelineCreateInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    pipelineCreateInfo.stageCount = 2;
    pipelineCreateInfo.pStages = shaderStages;
    pipelineCreateInfo.pVertexInputState = &vertexInputCreateInfo;
    pipelineCreateInfo.pInputAssemblyState = &inputAssemblyCreateInfo;
    pipelineCreateInfo.pViewportState = &viewportCreateInfo;
    pipelineCreateInfo.pRasterizationState = &rasterizationCreateInfo;
    pipelineCreateInfo.pMultisampleState = &multisampleCreateInfo;
    pipelineCreateInfo.pColorBlendState = &colorBlendCreateInfo;
    pipelineCreateInfo.pDynamicState = &dynamicStateCreateInfo;
    pipelineCreateInfo.layout = pipelineLayout->pipelineLayout;
    pipelineCreateInfo.renderPass = pipelineLayout->renderPass[pipelineLayout->renderPassIndex].handle;
    pipelineCreateInfo.subpass = 0;
    pipelineCreateInfo.basePipelineHandle = VK_NULL_HANDLE;
    pipelineCreateInfo.basePipelineIndex = -1;

    // not find, get lru index in the array
    pipelineLayout->graphicsPipelineIndex = getLRUIndex(pipelineLayout->graphicsPipeline);

    if (pipelineLayout->graphicsPipeline[pipelineLayout->graphicsPipelineIndex].handle != VK_NULL_HANDLE)
    {
        backendContext->vkFunctionTable.vkDestroyPipeline(backendContext->device, pipelineLayout->graphicsPipeline[pipelineLayout->graphicsPipelineIndex].handle, VK_NULL_HANDLE);
    }

    if (backendContext->vkFunctionTable.vkCreateGraphicsPipelines(backendContext->device, backendContext->pipelineCache, 1, &pipelineCreateInfo, nullptr, &pipelineLayout->graphicsPipeline[pipelineLayout->graphicsPipelineIndex].handle) != VK_SUCCESS)
    {
        return FFXM_ERROR_BACKEND_API_ERROR;
    }

    pipelineLayout->graphicsPipeline[pipelineLayout->graphicsPipelineIndex].hash = hash;

    // set the pipeline
    pipeline->pipeline = reinterpret_cast<FfxmPipeline>(pipelineLayout->graphicsPipeline[pipelineLayout->graphicsPipelineIndex].handle);

    return FFXM_OK;
}

FfxmErrorCode DestroyPipelineVK(FfxmInterface* backendInterface, FfxmPipelineState* pipeline, [[maybe_unused]] FfxmUInt32 effectContextId)
{
    FFXM_ASSERT(backendInterface != nullptr);
    BackendContext_VK* backendContext = (BackendContext_VK*)backendInterface->scratchBuffer;

    if (!pipeline)
        return FFXM_OK;

    // Destroy the pipeline
    VkPipeline vkPipeline = reinterpret_cast<VkPipeline>(pipeline->pipeline);

    BackendContext_VK::PipelineLayout* pPipelineLayout = reinterpret_cast<BackendContext_VK::PipelineLayout*>(pipeline->rootSignature);

    if (vkPipeline != VK_NULL_HANDLE && vkPipeline != pPipelineLayout->graphicsPipeline[pPipelineLayout->graphicsPipelineIndex].handle) {
        backendContext->vkFunctionTable.vkDestroyPipeline(backendContext->device, vkPipeline, VK_NULL_HANDLE);
        pipeline->pipeline = VK_NULL_HANDLE;
    }

    // Zero out the cmd signature
    pipeline->cmdSignature = nullptr;

    // Destroy the pipeline layout
    if (pPipelineLayout)
    {
        // Descriptor set layout
        if (pPipelineLayout->pipelineLayout != VK_NULL_HANDLE) {
            backendContext->vkFunctionTable.vkDestroyPipelineLayout(backendContext->device, pPipelineLayout->pipelineLayout, VK_NULL_HANDLE);
            pPipelineLayout->pipelineLayout = VK_NULL_HANDLE;
        }

        // Descriptor sets
        for (FfxmUInt32 i = 0; i < FFXM_MAX_QUEUED_FRAMES; i++)
            for (FfxmUInt32 j = 0; j < MAX_DESCRIPTOR_SETS; j++)
                pPipelineLayout->descriptorSets[i][j] = VK_NULL_HANDLE;

        // Descriptor set layout
        for (FfxmUInt32 i = 0; i < MAX_DESCRIPTOR_SETS; i++)
        {
            if (pPipelineLayout->descriptorSetLayout[i] != VK_NULL_HANDLE) {
                backendContext->vkFunctionTable.vkDestroyDescriptorSetLayout(backendContext->device, pPipelineLayout->descriptorSetLayout[i], VK_NULL_HANDLE);
                pPipelineLayout->descriptorSetLayout[i] = VK_NULL_HANDLE;
            }
        }

        // Samplers
        for (FfxmUInt32 currentSamplerIndex = 0; currentSamplerIndex < FFXM_MAX_SAMPLERS; ++currentSamplerIndex)
        {
            if (pPipelineLayout->samplers[currentSamplerIndex] != VK_NULL_HANDLE) {
                backendContext->vkFunctionTable.vkDestroySampler(backendContext->device, pPipelineLayout->samplers[currentSamplerIndex], VK_NULL_HANDLE);
                pPipelineLayout->samplers[currentSamplerIndex] = VK_NULL_HANDLE;
            }
        }

        for (FfxmUInt32 i = 0; i < MAX_IMAGE_VIEW_COUNT; i++)
        {
            if (pPipelineLayout->imageView[i].handle != VK_NULL_HANDLE) {
                backendContext->vkFunctionTable.vkDestroyImageView(backendContext->device, pPipelineLayout->imageView[i].handle, VK_NULL_HANDLE);
            }
        }

        for (FfxmUInt32 i = 0; i < MAX_FRAME_BUFFER_COUNT; i++)
        {
            if (pPipelineLayout->frameBuffer[i].handle != VK_NULL_HANDLE) {
                backendContext->vkFunctionTable.vkDestroyFramebuffer(backendContext->device, pPipelineLayout->frameBuffer[i].handle, VK_NULL_HANDLE);
            }
        }

        for (FfxmUInt32 i = 0; i < MAX_RENDER_PASS_COUNT; i++)
        {
            if (pPipelineLayout->renderPass[i].handle != VK_NULL_HANDLE) {
                backendContext->vkFunctionTable.vkDestroyRenderPass(backendContext->device, pPipelineLayout->renderPass[i].handle, VK_NULL_HANDLE);
            }
        }

        for (FfxmUInt32 i = 0; i < MAX_GRAPHICS_PIPELINE_COUNT; i++)
        {
            if (pPipelineLayout->graphicsPipeline[i].handle != VK_NULL_HANDLE) {
                backendContext->vkFunctionTable.vkDestroyPipeline(backendContext->device, pPipelineLayout->graphicsPipeline[i].handle, VK_NULL_HANDLE);
            }
        }

        if (pPipelineLayout->fragShaderModule != VK_NULL_HANDLE) {
            backendContext->vkFunctionTable.vkDestroyShaderModule(backendContext->device, pPipelineLayout->fragShaderModule, nullptr);
        }

        if (pPipelineLayout->vertShaderModule != VK_NULL_HANDLE) {
            backendContext->vkFunctionTable.vkDestroyShaderModule(backendContext->device, pPipelineLayout->vertShaderModule, nullptr);
        }
    }

    return FFXM_OK;
}

FfxmErrorCode ScheduleGpuJobVK(FfxmInterface* backendInterface, const FfxmGpuJobDescription* job)
{
    FFXM_ASSERT(NULL != backendInterface);
    FFXM_ASSERT(NULL != job);

    BackendContext_VK* backendContext = (BackendContext_VK*)backendInterface->scratchBuffer;

    FFXM_ASSERT(backendContext->gpuJobCount < FFXM_MAX_GPU_JOBS);

    backendContext->pGpuJobs[backendContext->gpuJobCount] = *job;

    if (job->jobType == FFXM_GPU_JOB_COMPUTE) {

        // needs to copy SRVs and UAVs in case they are on the stack only
        FfxmComputeJobDescription* computeJob = &backendContext->pGpuJobs[backendContext->gpuJobCount].computeJobDescriptor;
        const FfxmUInt32 numConstBuffers = job->computeJobDescriptor.pipeline.constCount;
        for (FfxmUInt32 currentRootConstantIndex = 0; currentRootConstantIndex < numConstBuffers; ++currentRootConstantIndex)
        {
            computeJob->cbs[currentRootConstantIndex].num32BitEntries = job->computeJobDescriptor.cbs[currentRootConstantIndex].num32BitEntries;
            memcpy(computeJob->cbs[currentRootConstantIndex].data, job->computeJobDescriptor.cbs[currentRootConstantIndex].data, computeJob->cbs[currentRootConstantIndex].num32BitEntries * sizeof(FfxmUInt32));
        }
    }

	if(job->jobType == FFXM_GPU_JOB_FRAGMENT)
	{

		// needs to copy SRVs and UAVs in case they are on the stack only
		FfxmFragmentJobDescription* fragmentJob = &backendContext->pGpuJobs[backendContext->gpuJobCount].fragmentJobDescription;
		const FfxmUInt32 numConstBuffers = job->fragmentJobDescription.pipeline->constCount;
		for(FfxmUInt32 currentRootConstantIndex = 0; currentRootConstantIndex < numConstBuffers; ++currentRootConstantIndex)
		{
			fragmentJob->cbs[currentRootConstantIndex].num32BitEntries = job->fragmentJobDescription.cbs[currentRootConstantIndex].num32BitEntries;
			memcpy(fragmentJob->cbs[currentRootConstantIndex].data, job->fragmentJobDescription.cbs[currentRootConstantIndex].data,
				   fragmentJob->cbs[currentRootConstantIndex].num32BitEntries * sizeof(FfxmUInt32));
		}
	}

    backendContext->gpuJobCount++;

    return FFXM_OK;
}

static FfxmErrorCode executeGpuJobCompute(BackendContext_VK* backendContext, FfxmGpuJobDescription* job, VkCommandBuffer vkCommandBuffer)
{
    BackendContext_VK::PipelineLayout* pipelineLayout = reinterpret_cast<BackendContext_VK::PipelineLayout*>(job->computeJobDescriptor.pipeline.rootSignature);
    FFXM_RETURN_ON_ERROR(pipelineLayout != nullptr, FFXM_ERROR_INVALID_ARGUMENT);
    FFXM_RETURN_ON_ERROR(job->computeJobDescriptor.pipeline.pipeline != 0, FFXM_ERROR_INVALID_ARGUMENT);

    // bind texture & buffer UAVs (note the binding order here MUST match the root signature mapping order from CreatePipeline!)
    FfxmUInt32               descriptorWriteIndex = 0;
    VkWriteDescriptorSet   writeDescriptorSets[FFXM_MAX_RESOURCE_COUNT];

    // These MUST be initialized
    FfxmUInt32               imageDescriptorIndex = 0;
    VkDescriptorImageInfo  imageDescriptorInfos[FFXM_MAX_RESOURCE_COUNT];
    for (int i = 0; i < FFXM_MAX_RESOURCE_COUNT; ++i)
        imageDescriptorInfos[i] = { VK_NULL_HANDLE, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };

    // These MUST be initialized
    FfxmUInt32               bufferDescriptorIndex = 0;
    VkDescriptorBufferInfo bufferDescriptorInfos[FFXM_MAX_RESOURCE_COUNT];
    for (int i = 0; i < FFXM_MAX_RESOURCE_COUNT; ++i)
        bufferDescriptorInfos[i] = { VK_NULL_HANDLE, 0, VK_WHOLE_SIZE };

    // bind texture UAVs
    for (FfxmUInt32 currentPipelineUavIndex = 0; currentPipelineUavIndex < job->computeJobDescriptor.pipeline.uavTextureCount; ++currentPipelineUavIndex)
    {
        addBarrier(backendContext, &job->computeJobDescriptor.uavTextures[currentPipelineUavIndex], FFXM_RESOURCE_STATE_UNORDERED_ACCESS);

        // where to bind it
        const FfxmUInt32 currentUavResourceIndex = job->computeJobDescriptor.pipeline.uavTextureBindings[currentPipelineUavIndex].slotIndex;

        for (FfxmUInt32 uavEntry = 0; uavEntry < job->computeJobDescriptor.pipeline.uavTextureBindings[currentPipelineUavIndex].bindCount; ++uavEntry, ++imageDescriptorIndex, ++descriptorWriteIndex)
        {
            // source: UAV of resource to bind
            const int32_t resourceIndex = job->computeJobDescriptor.uavTextures[currentPipelineUavIndex].internalIndex;
            FFXM_RETURN_ON_ERROR(resourceIndex >= 0 && (FfxmUInt32)resourceIndex < s_MaxEffectContexts * FFXM_MAX_RESOURCE_COUNT, FFXM_ERROR_OUT_OF_RANGE);
            const FfxmUInt32 uavViewIndex = backendContext->pResources[resourceIndex].uavViewIndex + job->computeJobDescriptor.uavTextureMips[imageDescriptorIndex];

            writeDescriptorSets[descriptorWriteIndex] = {};
            writeDescriptorSets[descriptorWriteIndex].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writeDescriptorSets[descriptorWriteIndex].dstSet = pipelineLayout->descriptorSets[pipelineLayout->descriptorSetIndex][job->computeJobDescriptor.pipeline.uavTextureBindings[currentPipelineUavIndex].bindSet];
            writeDescriptorSets[descriptorWriteIndex].descriptorCount = 1;
            writeDescriptorSets[descriptorWriteIndex].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            writeDescriptorSets[descriptorWriteIndex].pImageInfo = &imageDescriptorInfos[imageDescriptorIndex];
            writeDescriptorSets[descriptorWriteIndex].dstBinding = currentUavResourceIndex;
            writeDescriptorSets[descriptorWriteIndex].dstArrayElement = uavEntry;

            imageDescriptorInfos[imageDescriptorIndex] = {};
            imageDescriptorInfos[imageDescriptorIndex].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
            imageDescriptorInfos[imageDescriptorIndex].imageView = backendContext->pResourceViews[uavViewIndex].imageView;
        }
    }

    // bind buffer UAVs
    for (FfxmUInt32 currentPipelineUavIndex = 0; currentPipelineUavIndex < job->computeJobDescriptor.pipeline.uavBufferCount; ++currentPipelineUavIndex, ++bufferDescriptorIndex, ++descriptorWriteIndex) {

        addBarrier(backendContext, &job->computeJobDescriptor.uavBuffers[currentPipelineUavIndex], FFXM_RESOURCE_STATE_UNORDERED_ACCESS);

        // source: UAV of buffer to bind
        const int32_t resourceIndex = job->computeJobDescriptor.uavBuffers[currentPipelineUavIndex].internalIndex;
        FFXM_RETURN_ON_ERROR(resourceIndex >= 0 && (FfxmUInt32)resourceIndex < s_MaxEffectContexts * FFXM_MAX_RESOURCE_COUNT, FFXM_ERROR_OUT_OF_RANGE);

        // where to bind it
        const FfxmUInt32 currentUavResourceIndex = job->computeJobDescriptor.pipeline.uavBufferBindings[currentPipelineUavIndex].slotIndex;

        writeDescriptorSets[descriptorWriteIndex] = {};
        writeDescriptorSets[descriptorWriteIndex].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writeDescriptorSets[descriptorWriteIndex].dstSet = pipelineLayout->descriptorSets[pipelineLayout->descriptorSetIndex][job->computeJobDescriptor.pipeline.uavBufferBindings[currentPipelineUavIndex].bindSet];
        writeDescriptorSets[descriptorWriteIndex].descriptorCount = 1;
        writeDescriptorSets[descriptorWriteIndex].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writeDescriptorSets[descriptorWriteIndex].pBufferInfo = &bufferDescriptorInfos[bufferDescriptorIndex];
        writeDescriptorSets[descriptorWriteIndex].dstBinding = currentUavResourceIndex;
        writeDescriptorSets[descriptorWriteIndex].dstArrayElement = 0;

        bufferDescriptorInfos[bufferDescriptorIndex] = {};
        bufferDescriptorInfos[bufferDescriptorIndex].buffer = backendContext->pResources[resourceIndex].bufferResource;
        bufferDescriptorInfos[bufferDescriptorIndex].offset = 0;
        bufferDescriptorInfos[bufferDescriptorIndex].range = VK_WHOLE_SIZE;
    }

    // bind texture SRVs
    for (FfxmUInt32 currentPipelineSrvIndex = 0; currentPipelineSrvIndex < job->computeJobDescriptor.pipeline.srvTextureCount;
         ++currentPipelineSrvIndex, ++descriptorWriteIndex)
    {

        // where to bind it
        const FfxmUInt32 currentSrvResourceIndex = job->computeJobDescriptor.pipeline.srvTextureBindings[currentPipelineSrvIndex].slotIndex;

        writeDescriptorSets[descriptorWriteIndex]                 = {};
        writeDescriptorSets[descriptorWriteIndex].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writeDescriptorSets[descriptorWriteIndex].dstSet          = pipelineLayout->descriptorSets[pipelineLayout->descriptorSetIndex][job->computeJobDescriptor.pipeline.srvTextureBindings[currentPipelineSrvIndex].bindSet];
        writeDescriptorSets[descriptorWriteIndex].descriptorCount = job->computeJobDescriptor.pipeline.srvTextureBindings[currentPipelineSrvIndex].bindCount;
        writeDescriptorSets[descriptorWriteIndex].descriptorType  = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        writeDescriptorSets[descriptorWriteIndex].pImageInfo      = &imageDescriptorInfos[imageDescriptorIndex];
        writeDescriptorSets[descriptorWriteIndex].dstBinding      = currentSrvResourceIndex;
        writeDescriptorSets[descriptorWriteIndex].dstArrayElement = 0;

        for(FfxmUInt32 i = 0; i < job->computeJobDescriptor.pipeline.srvTextureBindings[currentPipelineSrvIndex].bindCount; ++i, ++imageDescriptorIndex)
        {
            addBarrier(backendContext, &job->computeJobDescriptor.srvTextures[currentPipelineSrvIndex + i], FFXM_RESOURCE_STATE_COMPUTE_READ);

            const int32_t resourceIndex = job->computeJobDescriptor.srvTextures[currentPipelineSrvIndex + i].internalIndex;
            FFXM_RETURN_ON_ERROR(resourceIndex >= 0 && (FfxmUInt32)resourceIndex < s_MaxEffectContexts * FFXM_MAX_RESOURCE_COUNT, FFXM_ERROR_OUT_OF_RANGE);
            const auto& resource = backendContext->pResources[resourceIndex];
            const FfxmUInt32 srvViewIndex = resource.srvViewIndex;

            imageDescriptorInfos[imageDescriptorIndex]             = {};
            imageDescriptorInfos[imageDescriptorIndex].imageLayout =
                getVKImageLayoutFromResourceState(resource.currentState, resource.resourceDescription.usage);
            imageDescriptorInfos[imageDescriptorIndex].imageView   = backendContext->pResourceViews[srvViewIndex].imageView;
        }
    }

    // bind buffer SRVs
    for (FfxmUInt32 currentPipelineSrvIndex = 0; currentPipelineSrvIndex < job->computeJobDescriptor.pipeline.srvBufferCount;
         ++currentPipelineSrvIndex, ++bufferDescriptorIndex, ++descriptorWriteIndex)
    {
        addBarrier(backendContext, &job->computeJobDescriptor.srvBuffers[currentPipelineSrvIndex], FFXM_RESOURCE_STATE_COMPUTE_READ);

        // source: SRV of buffer to bind
        const int32_t resourceIndex = job->computeJobDescriptor.srvBuffers[currentPipelineSrvIndex].internalIndex;
        FFXM_RETURN_ON_ERROR(resourceIndex >= 0 && (FfxmUInt32)resourceIndex < s_MaxEffectContexts * FFXM_MAX_RESOURCE_COUNT, FFXM_ERROR_OUT_OF_RANGE);

        // where to bind it
        const FfxmUInt32 currentSrvResourceIndex = job->computeJobDescriptor.pipeline.srvBufferBindings[currentPipelineSrvIndex].slotIndex;

        writeDescriptorSets[descriptorWriteIndex]                 = {};
        writeDescriptorSets[descriptorWriteIndex].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writeDescriptorSets[descriptorWriteIndex].dstSet          = pipelineLayout->descriptorSets[pipelineLayout->descriptorSetIndex][job->computeJobDescriptor.pipeline.srvBufferBindings[currentPipelineSrvIndex].bindSet];
        writeDescriptorSets[descriptorWriteIndex].descriptorCount = 1;
        writeDescriptorSets[descriptorWriteIndex].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writeDescriptorSets[descriptorWriteIndex].pBufferInfo     = &bufferDescriptorInfos[bufferDescriptorIndex];
        writeDescriptorSets[descriptorWriteIndex].dstBinding      = currentSrvResourceIndex;
        writeDescriptorSets[descriptorWriteIndex].dstArrayElement = 0;

        bufferDescriptorInfos[bufferDescriptorIndex]        = {};
        bufferDescriptorInfos[bufferDescriptorIndex].buffer = backendContext->pResources[resourceIndex].bufferResource;
        bufferDescriptorInfos[bufferDescriptorIndex].offset = 0;
        bufferDescriptorInfos[bufferDescriptorIndex].range  = VK_WHOLE_SIZE;
    }

    // update uniform buffers
    for (FfxmUInt32 currentRootConstantIndex = 0; currentRootConstantIndex < job->computeJobDescriptor.pipeline.constCount; ++currentRootConstantIndex, ++bufferDescriptorIndex, ++descriptorWriteIndex)
    {
        writeDescriptorSets[descriptorWriteIndex] = {};
        writeDescriptorSets[descriptorWriteIndex].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writeDescriptorSets[descriptorWriteIndex].dstSet = pipelineLayout->descriptorSets[pipelineLayout->descriptorSetIndex][job->computeJobDescriptor.pipeline.constantBufferBindings[currentRootConstantIndex].bindSet];
        writeDescriptorSets[descriptorWriteIndex].descriptorCount = 1;
        writeDescriptorSets[descriptorWriteIndex].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        writeDescriptorSets[descriptorWriteIndex].pBufferInfo = &bufferDescriptorInfos[bufferDescriptorIndex];
        writeDescriptorSets[descriptorWriteIndex].dstBinding = job->computeJobDescriptor.pipeline.constantBufferBindings[currentRootConstantIndex].slotIndex;
        writeDescriptorSets[descriptorWriteIndex].dstArrayElement = 0;

        // the ubo ring buffer is pre-populated with VkBuffer objects of FFXM_BUFFER_SIZE-bytes to prevent creating buffers at runtime
        FfxmUInt32 dataSize = job->computeJobDescriptor.cbs[currentRootConstantIndex].num32BitEntries * sizeof(FfxmUInt32);
        FFXM_ASSERT(dataSize <= FFXM_MAX_CONST_SIZE * sizeof(FfxmUInt32));

        BackendContext_VK::UniformBuffer& uBuffer = backendContext->pRingBuffer[backendContext->ringBufferBase];

        bufferDescriptorInfos[bufferDescriptorIndex].buffer = uBuffer.bufferResource;
        bufferDescriptorInfos[bufferDescriptorIndex].offset = 0;
        bufferDescriptorInfos[bufferDescriptorIndex].range = dataSize;

        if (job->computeJobDescriptor.cbs[currentRootConstantIndex].data != nullptr)
        {
            memcpy(uBuffer.pData, job->computeJobDescriptor.cbs[currentRootConstantIndex].data, dataSize);

            // flush mapped range if memory type is not coherent
            if ((backendContext->ringBufferMemoryProperties & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) == 0)
            {
                flushNonCoherentRange(
                    backendContext,
                    backendContext->ringBufferMemory,
                    static_cast<VkDeviceSize>(FFXM_BUFFER_SIZE) * backendContext->ringBufferBase,
                    dataSize,
                    static_cast<VkDeviceSize>(s_MaxEffectContexts) * FFXM_RING_BUFFER_MEM_BLOCK_SIZE);
            }
        }

        // Increment the base pointer in the ring buffer
        ++backendContext->ringBufferBase;
        if (backendContext->ringBufferBase >= FFXM_RING_BUFFER_SIZE * s_MaxEffectContexts)
            backendContext->ringBufferBase = 0;
    }

    // If we are dispatching indirectly, transition the argument resource to indirect argument
    if (job->computeJobDescriptor.pipeline.cmdSignature)
    {
        addBarrier(backendContext, &job->computeJobDescriptor.cmdArgument, FFXM_RESOURCE_STATE_INDIRECT_ARGUMENT);
    }

    // insert all the barriers
    flushBarriers(backendContext, vkCommandBuffer);

    // bind pipeline
    backendContext->vkFunctionTable.vkCmdBindPipeline(vkCommandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, reinterpret_cast<VkPipeline>(job->computeJobDescriptor.pipeline.pipeline));

#if defined(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME)
    if (pipelineLayout->usesPushDescriptors && backendContext->vkFunctionTable.vkCmdPushDescriptorSetKHR) {
        // Push descriptors directly into the command buffer (zero vkUpdateDescriptorSets / pool churn).
        backendContext->vkFunctionTable.vkCmdPushDescriptorSetKHR(
            vkCommandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout->pipelineLayout,
            0, descriptorWriteIndex, writeDescriptorSets);
    } else
#endif
    {
        // update all uavs and srvs
        backendContext->vkFunctionTable.vkUpdateDescriptorSets(backendContext->device, descriptorWriteIndex, writeDescriptorSets, 0, nullptr);

        // bind descriptor sets
        backendContext->vkFunctionTable.vkCmdBindDescriptorSets(vkCommandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout->pipelineLayout, 0, job->computeJobDescriptor.pipeline.descriptorSetCount, pipelineLayout->descriptorSets[pipelineLayout->descriptorSetIndex], 0, nullptr);
    }

    // Dispatch (or dispatch indirect)
    if (job->computeJobDescriptor.pipeline.cmdSignature)
    {
        const FfxmUInt32 resourceIndex = job->computeJobDescriptor.cmdArgument.internalIndex;
        VkBuffer buffer = backendContext->pResources[resourceIndex].bufferResource;
        backendContext->vkFunctionTable.vkCmdDispatchIndirect(vkCommandBuffer, buffer, job->computeJobDescriptor.cmdArgumentOffset);
    }
    else
    {
        backendContext->vkFunctionTable.vkCmdDispatch(vkCommandBuffer, job->computeJobDescriptor.dimensions[0], job->computeJobDescriptor.dimensions[1], job->computeJobDescriptor.dimensions[2]);
    }

    // move to another descriptor set for the next compute render job so that we don't overwrite descriptors in-use
    ++pipelineLayout->descriptorSetIndex;
    if (pipelineLayout->descriptorSetIndex >= FFXM_MAX_QUEUED_FRAMES)
        pipelineLayout->descriptorSetIndex = 0;

    bool isEndOfUpscaler = false;
    if (pipelineLayout->effect == FFXM_EFFECT_FSR2)
    {
        isEndOfUpscaler = (pipelineLayout->pass != FFXM_FSR2_PASS_GENERATE_REACTIVE);
    }
    else if (pipelineLayout->effect == FFXM_EFFECT_FSR3UPSCALER)
    {
        isEndOfUpscaler = (pipelineLayout->pass != FFXM_FSR3UPSCALER_PASS_GENERATE_REACTIVE);
    }
    else
    {
        isEndOfUpscaler = (wcscmp(pipelineLayout->name, L"FSR2-GEN_REACTIVE") != 0 &&
                           wcscmp(pipelineLayout->name, L"FSR3-GEN_REACTIVE") != 0);
    }
    backendContext->pEffectContexts[pipelineLayout->effectContextId].isEndOfUpscaler = isEndOfUpscaler;

    return FFXM_OK;
}

static FfxmErrorCode executeGpuJobFragment(BackendContext_VK* backendContext, FfxmGpuJobDescription* job, VkCommandBuffer vkCommandBuffer)
{
    FFXM_RETURN_ON_ERROR(job->fragmentJobDescription.pipeline != nullptr, FFXM_ERROR_INVALID_ARGUMENT);
    BackendContext_VK::PipelineLayout* pipelineLayout = reinterpret_cast<BackendContext_VK::PipelineLayout*>(job->fragmentJobDescription.pipeline->rootSignature);
    FFXM_RETURN_ON_ERROR(pipelineLayout != nullptr, FFXM_ERROR_INVALID_ARGUMENT);

    // bind texture & buffer UAVs (note the binding order here MUST match the root signature mapping order from CreatePipeline!)
    FfxmUInt32               descriptorWriteIndex = 0;
    VkWriteDescriptorSet   writeDescriptorSets[FFXM_MAX_RESOURCE_COUNT];

    // These MUST be initialized
    FfxmUInt32               imageDescriptorIndex = 0;
    VkDescriptorImageInfo  imageDescriptorInfos[FFXM_MAX_RESOURCE_COUNT];
    for (int i = 0; i < FFXM_MAX_RESOURCE_COUNT; ++i)
        imageDescriptorInfos[i] = { VK_NULL_HANDLE, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };

    // These MUST be initialized
    FfxmUInt32               bufferDescriptorIndex = 0;
    VkDescriptorBufferInfo bufferDescriptorInfos[FFXM_MAX_RESOURCE_COUNT];
    for (int i = 0; i < FFXM_MAX_RESOURCE_COUNT; ++i)
        bufferDescriptorInfos[i] = { VK_NULL_HANDLE, 0, VK_WHOLE_SIZE };

    // bind texture UAVs
    for (FfxmUInt32 currentPipelineUavIndex = 0; currentPipelineUavIndex < job->fragmentJobDescription.pipeline->uavTextureCount; ++currentPipelineUavIndex)
    {
        addBarrier(backendContext, &job->fragmentJobDescription.uavTextures[currentPipelineUavIndex], FFXM_RESOURCE_STATE_UNORDERED_ACCESS);

        // where to bind it
        const FfxmUInt32 currentUavResourceIndex = job->fragmentJobDescription.pipeline->uavTextureBindings[currentPipelineUavIndex].slotIndex;

        for (FfxmUInt32 uavEntry = 0; uavEntry < job->fragmentJobDescription.pipeline->uavTextureBindings[currentPipelineUavIndex].bindCount; ++uavEntry, ++imageDescriptorIndex, ++descriptorWriteIndex)
        {
            // source: UAV of resource to bind
            const FfxmUInt32 resourceIndex = job->fragmentJobDescription.uavTextures[currentPipelineUavIndex].internalIndex;
            FFXM_RETURN_ON_ERROR(resourceIndex < s_MaxEffectContexts * FFXM_MAX_RESOURCE_COUNT, FFXM_ERROR_OUT_OF_RANGE);
            const FfxmUInt32 uavViewIndex = backendContext->pResources[resourceIndex].uavViewIndex + job->fragmentJobDescription.uavTextureMips[imageDescriptorIndex];

            writeDescriptorSets[descriptorWriteIndex] = {};
            writeDescriptorSets[descriptorWriteIndex].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writeDescriptorSets[descriptorWriteIndex].dstSet = pipelineLayout->descriptorSets[pipelineLayout->descriptorSetIndex][job->fragmentJobDescription.pipeline->uavTextureBindings[currentPipelineUavIndex].bindSet];
            writeDescriptorSets[descriptorWriteIndex].descriptorCount = 1;
            writeDescriptorSets[descriptorWriteIndex].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            writeDescriptorSets[descriptorWriteIndex].pImageInfo = &imageDescriptorInfos[imageDescriptorIndex];
            writeDescriptorSets[descriptorWriteIndex].dstBinding = currentUavResourceIndex;
            writeDescriptorSets[descriptorWriteIndex].dstArrayElement = uavEntry;

            imageDescriptorInfos[imageDescriptorIndex] = {};
            imageDescriptorInfos[imageDescriptorIndex].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
            imageDescriptorInfos[imageDescriptorIndex].imageView = backendContext->pResourceViews[uavViewIndex].imageView;
        }
    }

    // bind texture SRVs
    for (FfxmUInt32 currentPipelineSrvIndex = 0; currentPipelineSrvIndex < job->fragmentJobDescription.pipeline->srvTextureCount;
         ++currentPipelineSrvIndex, ++descriptorWriteIndex)
    {

        // where to bind it
        const FfxmUInt32 currentSrvResourceIndex = job->fragmentJobDescription.pipeline->srvTextureBindings[currentPipelineSrvIndex].slotIndex;

        writeDescriptorSets[descriptorWriteIndex]                 = {};
        writeDescriptorSets[descriptorWriteIndex].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writeDescriptorSets[descriptorWriteIndex].dstSet          = pipelineLayout->descriptorSets[pipelineLayout->descriptorSetIndex][job->fragmentJobDescription.pipeline->srvTextureBindings[currentPipelineSrvIndex].bindSet];
        writeDescriptorSets[descriptorWriteIndex].descriptorCount = job->fragmentJobDescription.pipeline->srvTextureBindings[currentPipelineSrvIndex].bindCount;
        writeDescriptorSets[descriptorWriteIndex].descriptorType  = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        writeDescriptorSets[descriptorWriteIndex].pImageInfo      = &imageDescriptorInfos[imageDescriptorIndex];
        writeDescriptorSets[descriptorWriteIndex].dstBinding      = currentSrvResourceIndex;
        writeDescriptorSets[descriptorWriteIndex].dstArrayElement = 0;

        for(FfxmUInt32 i = 0; i < job->fragmentJobDescription.pipeline->srvTextureBindings[currentPipelineSrvIndex].bindCount; ++i, ++imageDescriptorIndex)
        {
            addBarrier(backendContext, &job->fragmentJobDescription.srvTextures[currentPipelineSrvIndex + i], FFXM_RESOURCE_STATE_PIXEL_READ);

            const FfxmUInt32 resourceIndex = job->fragmentJobDescription.srvTextures[currentPipelineSrvIndex + i].internalIndex;
            FFXM_RETURN_ON_ERROR(resourceIndex < s_MaxEffectContexts * FFXM_MAX_RESOURCE_COUNT, FFXM_ERROR_OUT_OF_RANGE);
            const FfxmUInt32 srvViewIndex  = backendContext->pResources[resourceIndex].srvViewIndex;

            imageDescriptorInfos[imageDescriptorIndex]             = {};
            const auto& resource = backendContext->pResources[resourceIndex];
            imageDescriptorInfos[imageDescriptorIndex].imageLayout =
                getVKImageLayoutFromResourceState(resource.currentState, resource.resourceDescription.usage);
            imageDescriptorInfos[imageDescriptorIndex].imageView   = backendContext->pResourceViews[srvViewIndex].imageView;
        }
    }

    // update uniform buffers
    for (FfxmUInt32 currentRootConstantIndex = 0; currentRootConstantIndex < job->fragmentJobDescription.pipeline->constCount; ++currentRootConstantIndex, ++bufferDescriptorIndex, ++descriptorWriteIndex)
    {
        writeDescriptorSets[descriptorWriteIndex] = {};
        writeDescriptorSets[descriptorWriteIndex].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writeDescriptorSets[descriptorWriteIndex].dstSet = pipelineLayout->descriptorSets[pipelineLayout->descriptorSetIndex][job->fragmentJobDescription.pipeline->constantBufferBindings[currentRootConstantIndex].bindSet];
        writeDescriptorSets[descriptorWriteIndex].descriptorCount = 1;
        writeDescriptorSets[descriptorWriteIndex].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        writeDescriptorSets[descriptorWriteIndex].pBufferInfo = &bufferDescriptorInfos[bufferDescriptorIndex];
        writeDescriptorSets[descriptorWriteIndex].dstBinding = job->fragmentJobDescription.pipeline->constantBufferBindings[currentRootConstantIndex].slotIndex;
        writeDescriptorSets[descriptorWriteIndex].dstArrayElement = 0;

        // the ubo ring buffer is pre-populated with VkBuffer objects of FFXM_BUFFER_SIZE-bytes to prevent creating buffers at runtime
        FfxmUInt32 dataSize = job->fragmentJobDescription.cbs[currentRootConstantIndex].num32BitEntries * sizeof(FfxmUInt32);
        FFXM_ASSERT(dataSize <= FFXM_MAX_CONST_SIZE * sizeof(FfxmUInt32));

        BackendContext_VK::UniformBuffer& uBuffer = backendContext->pRingBuffer[backendContext->ringBufferBase];

        bufferDescriptorInfos[bufferDescriptorIndex].buffer = uBuffer.bufferResource;
        bufferDescriptorInfos[bufferDescriptorIndex].offset = 0;
        bufferDescriptorInfos[bufferDescriptorIndex].range = dataSize;

        if (job->fragmentJobDescription.cbs[currentRootConstantIndex].data)
        {
            memcpy(uBuffer.pData, job->fragmentJobDescription.cbs[currentRootConstantIndex].data, dataSize);

            // flush mapped range if memory type is not coherent
            if ((backendContext->ringBufferMemoryProperties & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) == 0)
            {
                flushNonCoherentRange(
                    backendContext,
                    backendContext->ringBufferMemory,
                    static_cast<VkDeviceSize>(FFXM_BUFFER_SIZE) * backendContext->ringBufferBase,
                    dataSize,
                    static_cast<VkDeviceSize>(s_MaxEffectContexts) * FFXM_RING_BUFFER_MEM_BLOCK_SIZE);
            }
        }

        // Increment the base pointer in the ring buffer
        ++backendContext->ringBufferBase;
        if (backendContext->ringBufferBase >= FFXM_RING_BUFFER_SIZE * s_MaxEffectContexts)
            backendContext->ringBufferBase = 0;
    }

	// Tansit RTs
	for(FfxmUInt32 rt = 0; rt < job->fragmentJobDescription.pipeline->rtCount; ++rt)
	{
		addBarrier(backendContext, &job->fragmentJobDescription.rtTextures[rt], FFXM_RESOURCE_STATE_PIXEL_WRITE);
	}

    // insert all the barriers
    flushBarriers(backendContext, vkCommandBuffer);

    // update all uavs and srvs
    backendContext->vkFunctionTable.vkUpdateDescriptorSets(backendContext->device, descriptorWriteIndex, writeDescriptorSets, 0, nullptr);

    FFXM_RETURN_ON_ERROR(getOrCreateRenderPass(backendContext, job) == FFXM_OK, FFXM_ERROR_BACKEND_API_ERROR);
    FFXM_RETURN_ON_ERROR(getOrCreateFrameBuffer(backendContext, job) == FFXM_OK, FFXM_ERROR_BACKEND_API_ERROR);
    FFXM_RETURN_ON_ERROR(getOrCreateGraphicsPipeline(backendContext, job) == FFXM_OK, FFXM_ERROR_BACKEND_API_ERROR);

    VkClearValue clearColor = { { 0.0f, 0.0f, 0.0f, 1.0f } };
    VkExtent2D extent = { job->fragmentJobDescription.viewport[0], job->fragmentJobDescription.viewport[1] };

    VkRenderPassBeginInfo renderPassBeginInfo = {};
    renderPassBeginInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    renderPassBeginInfo.renderPass = pipelineLayout->renderPass[pipelineLayout->renderPassIndex].handle;
    renderPassBeginInfo.framebuffer = pipelineLayout->frameBuffer[pipelineLayout->frameBufferIndex].handle;
    renderPassBeginInfo.renderArea.offset.x = 0;
    renderPassBeginInfo.renderArea.offset.y = 0;
    renderPassBeginInfo.renderArea.extent = extent;
    renderPassBeginInfo.clearValueCount = 1;
    renderPassBeginInfo.pClearValues = &clearColor;

    backendContext->vkFunctionTable.vkCmdBeginRenderPass(vkCommandBuffer, &renderPassBeginInfo, VK_SUBPASS_CONTENTS_INLINE);
    // bind pipeline
    backendContext->vkFunctionTable.vkCmdBindPipeline(vkCommandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, reinterpret_cast<VkPipeline>(job->fragmentJobDescription.pipeline->pipeline));

    // bind descriptor sets
    backendContext->vkFunctionTable.vkCmdBindDescriptorSets(vkCommandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelineLayout->pipelineLayout, 0, job->fragmentJobDescription.pipeline->descriptorSetCount, pipelineLayout->descriptorSets[pipelineLayout->descriptorSetIndex], 0, nullptr);

    VkViewport viewport = { 0.0f, 0.0f, (float)job->fragmentJobDescription.viewport[0], (float)job->fragmentJobDescription.viewport[1] };
    vkCmdSetViewport(vkCommandBuffer, 0, 1, &viewport);

    VkRect2D scissor = { { 0, 0 }, { job->fragmentJobDescription.viewport[0], job->fragmentJobDescription.viewport[1] } };
    vkCmdSetScissor(vkCommandBuffer, 0, 1, &scissor);

    backendContext->vkFunctionTable.vkCmdDraw(vkCommandBuffer, 3, 1, 0, 0);

    backendContext->vkFunctionTable.vkCmdEndRenderPass(vkCommandBuffer);

    // move to another descriptor set for the next compute render job so that we don't overwrite descriptors in-use
    ++pipelineLayout->descriptorSetIndex;
    if (pipelineLayout->descriptorSetIndex >= FFXM_MAX_QUEUED_FRAMES)
        pipelineLayout->descriptorSetIndex = 0;

    bool isEndOfUpscaler = false;
    if (pipelineLayout->effect == FFXM_EFFECT_FSR2)
    {
        isEndOfUpscaler = (pipelineLayout->pass != FFXM_FSR2_PASS_GENERATE_REACTIVE);
    }
    else if (pipelineLayout->effect == FFXM_EFFECT_FSR3UPSCALER)
    {
        isEndOfUpscaler = (pipelineLayout->pass != FFXM_FSR3UPSCALER_PASS_GENERATE_REACTIVE);
    }
    else
    {
        isEndOfUpscaler = (wcscmp(pipelineLayout->name, L"FSR2-GEN_REACTIVE") != 0 &&
                           wcscmp(pipelineLayout->name, L"FSR3-GEN_REACTIVE") != 0);
    }
    backendContext->pEffectContexts[pipelineLayout->effectContextId].isEndOfUpscaler = isEndOfUpscaler;

    return FFXM_OK;
}

static FfxmErrorCode executeGpuJobCopy(BackendContext_VK* backendContext, FfxmGpuJobDescription* job, VkCommandBuffer vkCommandBuffer)
{
    int32_t srcIdx = job->copyJobDescriptor.src.internalIndex;
    int32_t dstIdx = job->copyJobDescriptor.dst.internalIndex;
    FFXM_RETURN_ON_ERROR(srcIdx >= 0 && (FfxmUInt32)srcIdx < s_MaxEffectContexts * FFXM_MAX_RESOURCE_COUNT, FFXM_ERROR_OUT_OF_RANGE);
    FFXM_RETURN_ON_ERROR(dstIdx >= 0 && (FfxmUInt32)dstIdx < s_MaxEffectContexts * FFXM_MAX_RESOURCE_COUNT, FFXM_ERROR_OUT_OF_RANGE);

    BackendContext_VK::Resource ffxmResourceSrc = backendContext->pResources[job->copyJobDescriptor.src.internalIndex];
    BackendContext_VK::Resource ffxmResourceDst = backendContext->pResources[job->copyJobDescriptor.dst.internalIndex];

    addBarrier(backendContext, &job->copyJobDescriptor.src, FFXM_RESOURCE_STATE_COPY_SRC);
    addBarrier(backendContext, &job->copyJobDescriptor.dst, FFXM_RESOURCE_STATE_COPY_DEST);
    flushBarriers(backendContext, vkCommandBuffer);

    if (ffxmResourceSrc.resourceDescription.type == FFXM_RESOURCE_TYPE_BUFFER && ffxmResourceDst.resourceDescription.type == FFXM_RESOURCE_TYPE_BUFFER)
    {
        VkBuffer vkResourceSrc = ffxmResourceSrc.bufferResource;
        VkBuffer vkResourceDst = ffxmResourceDst.bufferResource;

        VkBufferCopy bufferCopy = {};

        bufferCopy.dstOffset = 0;
        bufferCopy.srcOffset = 0;
        bufferCopy.size = ffxmResourceSrc.resourceDescription.width;

        backendContext->vkFunctionTable.vkCmdCopyBuffer(vkCommandBuffer, vkResourceSrc, vkResourceDst, 1, &bufferCopy);
    }
    else if (ffxmResourceSrc.resourceDescription.type == FFXM_RESOURCE_TYPE_BUFFER && ffxmResourceDst.resourceDescription.type != FFXM_RESOURCE_TYPE_BUFFER)
    {
        VkBuffer vkResourceSrc = ffxmResourceSrc.bufferResource;
        VkImage vkResourceDst = ffxmResourceDst.imageResource;

        VkImageSubresourceLayers subresourceLayers = {};

        subresourceLayers.aspectMask = ((ffxmResourceDst.resourceDescription.usage & FFXM_RESOURCE_USAGE_DEPTHTARGET) != 0) ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
        subresourceLayers.baseArrayLayer = 0;
        subresourceLayers.layerCount = 1;
        subresourceLayers.mipLevel = 0;

        VkOffset3D offset = {};

        offset.x = 0;
        offset.y = 0;
        offset.z = 0;

        VkExtent3D extent = {};

        extent.width = ffxmResourceDst.resourceDescription.width;
        extent.height = ffxmResourceDst.resourceDescription.height;
        extent.depth = ffxmResourceDst.resourceDescription.depth;

        VkBufferImageCopy bufferImageCopy = {};

        bufferImageCopy.bufferOffset = 0;
        bufferImageCopy.bufferRowLength = 0;
        bufferImageCopy.bufferImageHeight = 0;
        bufferImageCopy.imageSubresource = subresourceLayers;
        bufferImageCopy.imageOffset = offset;
        bufferImageCopy.imageExtent = extent;

        backendContext->vkFunctionTable.vkCmdCopyBufferToImage(vkCommandBuffer, vkResourceSrc, vkResourceDst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bufferImageCopy);
    }
    else
    {
        bool isSrcDepth = ((ffxmResourceSrc.resourceDescription.usage & FFXM_RESOURCE_USAGE_DEPTHTARGET) != 0);
        bool isDstDepth = ((ffxmResourceDst.resourceDescription.usage & FFXM_RESOURCE_USAGE_DEPTHTARGET) != 0);
        FFXM_ASSERT_MESSAGE(isSrcDepth == isDstDepth, "Copy operations aren't allowed between depth and color textures in the vulkan backend of the FFX SDK.");

        #define FFXM_MAX_IMAGE_COPY_MIPS 14 // Will handle 4k down to 1x1
        VkImageCopy             imageCopies[FFXM_MAX_IMAGE_COPY_MIPS];
        VkImage vkResourceSrc = ffxmResourceSrc.imageResource;
        VkImage vkResourceDst = ffxmResourceDst.imageResource;

        FfxmUInt32 numMipsToCopy = FFXM_MINIMUM(ffxmResourceSrc.resourceDescription.mipCount, ffxmResourceDst.resourceDescription.mipCount);

        for (FfxmUInt32 mip = 0; mip < numMipsToCopy; mip++)
        {
            VkImageSubresourceLayers srcSubresourceLayers = {};

            srcSubresourceLayers.aspectMask     = isSrcDepth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
            srcSubresourceLayers.baseArrayLayer = 0;
            srcSubresourceLayers.layerCount     = 1;
            srcSubresourceLayers.mipLevel       = mip;

            VkImageSubresourceLayers dstSubresourceLayers = {};

            dstSubresourceLayers.aspectMask     = isDstDepth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
            dstSubresourceLayers.baseArrayLayer = 0;
            dstSubresourceLayers.layerCount     = 1;
            dstSubresourceLayers.mipLevel       = mip;

            VkOffset3D offset = {};

            offset.x = 0;
            offset.y = 0;
            offset.z = 0;

            VkExtent3D extent = {};

            extent.width = ffxmResourceSrc.resourceDescription.width / (mip + 1);
            extent.height = ffxmResourceSrc.resourceDescription.height / (mip + 1);
            extent.depth = ffxmResourceSrc.resourceDescription.depth / (mip + 1);

            VkImageCopy& copyRegion = imageCopies[mip];

            copyRegion.srcSubresource = srcSubresourceLayers;
            copyRegion.srcOffset = offset;
            copyRegion.dstSubresource = dstSubresourceLayers;
            copyRegion.dstOffset = offset;
            copyRegion.extent = extent;
        }

        backendContext->vkFunctionTable.vkCmdCopyImage(vkCommandBuffer, vkResourceSrc, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, vkResourceDst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, numMipsToCopy, imageCopies);
    }

    return FFXM_OK;
}

static FfxmErrorCode executeGpuJobClearFloat(BackendContext_VK* backendContext, FfxmGpuJobDescription* job, VkCommandBuffer vkCommandBuffer)
{
    int32_t idx = job->clearJobDescriptor.target.internalIndex;
    FFXM_RETURN_ON_ERROR(idx >= 0 && (FfxmUInt32)idx < s_MaxEffectContexts * FFXM_MAX_RESOURCE_COUNT, FFXM_ERROR_OUT_OF_RANGE);
    BackendContext_VK::Resource ffxmResource = backendContext->pResources[idx];

    if (ffxmResource.resourceDescription.type == FFXM_RESOURCE_TYPE_BUFFER)
    {
        addBarrier(backendContext, &job->clearJobDescriptor.target, FFXM_RESOURCE_STATE_COPY_DEST);
        flushBarriers(backendContext, vkCommandBuffer);

        VkBuffer vkResource = ffxmResource.bufferResource;

        backendContext->vkFunctionTable.vkCmdFillBuffer(vkCommandBuffer, vkResource, 0, VK_WHOLE_SIZE, (FfxmUInt32)job->clearJobDescriptor.color[0]);
    }
    else
    {
        addBarrier(backendContext, &job->clearJobDescriptor.target, FFXM_RESOURCE_STATE_COPY_DEST);
        flushBarriers(backendContext, vkCommandBuffer);

        VkImage vkResource = ffxmResource.imageResource;

        VkClearColorValue clearColorValue = {};

        switch (ffxmResource.resourceDescription.format)
        {
        case FFXM_SURFACE_FORMAT_R32_UINT:
            // FSR stores reconstructed depth with floatBitsToUint and atomicMin/Max.
            // Preserve 1.0f as 0x3f800000. The SPD and scene counters clear to +0.
            memcpy(clearColorValue.uint32, job->clearJobDescriptor.color, sizeof(clearColorValue.uint32));
            break;
        case FFXM_SURFACE_FORMAT_R32G32B32A32_UINT:
        case FFXM_SURFACE_FORMAT_R8_UINT:
        case FFXM_SURFACE_FORMAT_R16G16_UINT:
        case FFXM_SURFACE_FORMAT_R16_UINT:
            clearColorValue.uint32[0] = (FfxmUInt32)job->clearJobDescriptor.color[0];
            clearColorValue.uint32[1] = (FfxmUInt32)job->clearJobDescriptor.color[1];
            clearColorValue.uint32[2] = (FfxmUInt32)job->clearJobDescriptor.color[2];
            clearColorValue.uint32[3] = (FfxmUInt32)job->clearJobDescriptor.color[3];
            break;
        default:
            clearColorValue.float32[0] = job->clearJobDescriptor.color[0];
            clearColorValue.float32[1] = job->clearJobDescriptor.color[1];
            clearColorValue.float32[2] = job->clearJobDescriptor.color[2];
            clearColorValue.float32[3] = job->clearJobDescriptor.color[3];
            break;
        }

        VkImageSubresourceRange range;
        range.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        range.baseMipLevel = 0;
        range.levelCount = ffxmResource.resourceDescription.mipCount;
        range.baseArrayLayer = 0;
        range.layerCount = ffxmResource.resourceDescription.depth;

        backendContext->vkFunctionTable.vkCmdClearColorImage(vkCommandBuffer, vkResource, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clearColorValue, 1, &range);
    }

    return FFXM_OK;
}

#if defined(FFXM_ENABLE_TEST_HOOKS)
static FfxmTestJobExecutionHook s_TestJobExecutionHook = nullptr;

FFXM_API void ffxmSetTestJobExecutionHookVK(FfxmTestJobExecutionHook hook)
{
    s_TestJobExecutionHook = hook;
}
#endif

FFXM_API FfxmErrorCode ffxmSetProfilingDescriptionVK(
    FfxmInterface* backendInterface,
    const FfxmVkProfilingDescription* profilingDesc)
{
    FFXM_RETURN_ON_ERROR(backendInterface != NULL, FFXM_ERROR_INVALID_POINTER);
    BackendContext_VK* backendContext = (BackendContext_VK*)backendInterface->scratchBuffer;
    FFXM_RETURN_ON_ERROR(backendContext != NULL, FFXM_ERROR_INVALID_POINTER);

    if (profilingDesc != nullptr) {
        backendContext->profilingDesc = *profilingDesc;
    } else {
        memset(&backendContext->profilingDesc, 0, sizeof(FfxmVkProfilingDescription));
    }
    return FFXM_OK;
}

FFXM_API FfxmErrorCode ffxmGetProfilingDescriptionVK(
    const FfxmInterface* backendInterface,
    FfxmVkProfilingDescription* outProfilingDesc)
{
    FFXM_RETURN_ON_ERROR(backendInterface != NULL, FFXM_ERROR_INVALID_POINTER);
    FFXM_RETURN_ON_ERROR(outProfilingDesc != NULL, FFXM_ERROR_INVALID_POINTER);
    BackendContext_VK* backendContext = (BackendContext_VK*)backendInterface->scratchBuffer;
    FFXM_RETURN_ON_ERROR(backendContext != NULL, FFXM_ERROR_INVALID_POINTER);

    *outProfilingDesc = backendContext->profilingDesc;
    return FFXM_OK;
}

FFXM_API FfxmErrorCode ExecuteGpuJobsVK(FfxmInterface* backendInterface, FfxmCommandList commandList)
{
    FFXM_RETURN_ON_ERROR(backendInterface != NULL, FFXM_ERROR_INVALID_POINTER);
    BackendContext_VK* backendContext = (BackendContext_VK*)backendInterface->scratchBuffer;
    FFXM_RETURN_ON_ERROR(backendContext != NULL, FFXM_ERROR_INVALID_POINTER);

    // Scoped cleanup ensures profiling configuration is safely reset upon any exit,
    // including aborted frames, errors, or successful execution.
    struct ScopedProfilingCleanup {
        BackendContext_VK* ctx;
        ~ScopedProfilingCleanup() {
            if (ctx) {
                memset(&ctx->profilingDesc, 0, sizeof(FfxmVkProfilingDescription));
            }
        }
    };
    ScopedProfilingCleanup profilingCleanup{ backendContext };

    const FfxmUInt32 initialRingBufferBase = backendContext->ringBufferBase;

    // Identify which effect contexts have jobs participating in this batch
    std::vector<bool> participatingContexts(s_MaxEffectContexts, false);
    for (FfxmUInt32 i = 0; i < backendContext->gpuJobCount; ++i)
    {
        const FfxmGpuJobDescription& job = backendContext->pGpuJobs[i];
        FfxmUInt32 ctxId = 0xFFFFFFFF;
        switch (job.jobType)
        {
        case FFXM_GPU_JOB_CLEAR_FLOAT:
            ctxId = job.clearJobDescriptor.target.internalIndex / FFXM_MAX_RESOURCE_COUNT;
            break;
        case FFXM_GPU_JOB_COPY:
            ctxId = job.copyJobDescriptor.src.internalIndex / FFXM_MAX_RESOURCE_COUNT;
            break;
        case FFXM_GPU_JOB_COMPUTE: {
            auto* pl = reinterpret_cast<BackendContext_VK::PipelineLayout*>(job.computeJobDescriptor.pipeline.rootSignature);
            if (pl) ctxId = pl->effectContextId;
            break;
        }
        case FFXM_GPU_JOB_FRAGMENT: {
            if (job.fragmentJobDescription.pipeline) {
                auto* pl = reinterpret_cast<BackendContext_VK::PipelineLayout*>(job.fragmentJobDescription.pipeline->rootSignature);
                if (pl) ctxId = pl->effectContextId;
            }
            break;
        }
        default:
            break;
        }
        if (ctxId < s_MaxEffectContexts)
        {
            participatingContexts[ctxId] = true;
        }
    }

    auto rollbackParticipatingContexts = [&]() {
        backendContext->ringBufferBase = initialRingBufferBase;

        for (FfxmUInt32 c = 0; c < s_MaxEffectContexts; ++c)
        {
            if (!participatingContexts[c])
                continue;

            const FfxmUInt32 rStart = c * FFXM_MAX_RESOURCE_COUNT;
            const FfxmUInt32 rEnd = rStart + FFXM_MAX_RESOURCE_COUNT;
            for (FfxmUInt32 r = rStart; r < rEnd; ++r) {
                backendContext->pResources[r].currentState = backendContext->pResources[r].committedState;
                backendContext->pResources[r].undefined = backendContext->pResources[r].committedUndefined;
            }

            const FfxmUInt32 plStart = c * FFXM_MAX_PASS_COUNT;
            const FfxmUInt32 plEnd = backendContext->pEffectContexts[c].nextPipelineLayout;
            for (FfxmUInt32 pl = plStart; pl < plEnd; ++pl) {
                backendContext->pPipelineLayouts[pl].descriptorSetIndex = backendContext->pPipelineLayouts[pl].committedDescriptorSetIndex;
            }

            backendContext->pEffectContexts[c].isEndOfUpscaler = false;
            backendContext->pEffectContexts[c].executionSucceeded = false;
        }

        backendContext->scheduledImageBarrierCount = 0;
        backendContext->scheduledBufferBarrierCount = 0;
        backendContext->srcStageMask = 0;
        backendContext->dstStageMask = 0;
        backendContext->gpuJobCount = 0;
    };

    if (backendContext->gpuJobCount > 0 && commandList == NULL)
    {
        rollbackParticipatingContexts();
        return FFXM_ERROR_INVALID_POINTER;
    }

    const bool isTotalProfiling = (backendContext->profilingDesc.mode == FFXM_GPU_PROFILING_MODE_TOTAL_ONLY ||
                                   backendContext->profilingDesc.mode == FFXM_GPU_PROFILING_MODE_PER_PASS);
    const bool isPerPassProfiling = (backendContext->profilingDesc.mode == FFXM_GPU_PROFILING_MODE_PER_PASS);
    const VkQueryPool qp = backendContext->profilingDesc.queryPool;
    const uint32_t baseQ = backendContext->profilingDesc.startQueryIndex;
    const PFN_vkCmdWriteTimestamp writeTimestamp = backendContext->vkFunctionTable.vkCmdWriteTimestamp;
    VkCommandBuffer vkCmdBuf = reinterpret_cast<VkCommandBuffer>(commandList);

    // Determine whether this batch is OpticalFlow/FrameInterpolation vs Upscaler
    bool isFrameGenBatch = false;
    for (FfxmUInt32 i = 0; i < backendContext->gpuJobCount; ++i)
    {
        const FfxmGpuJobDescription& job = backendContext->pGpuJobs[i];
        if (job.jobType == FFXM_GPU_JOB_COMPUTE)
        {
            auto* pl = reinterpret_cast<BackendContext_VK::PipelineLayout*>(job.computeJobDescriptor.pipeline.rootSignature);
            if (pl && (pl->effect == FFXM_EFFECT_OPTICALFLOW || pl->effect == FFXM_EFFECT_FRAMEINTERPOLATION))
            {
                isFrameGenBatch = true;
                break;
            }
        }
    }

    // Place the start timestamp immediately before the GPU job execution loop.
    // In PER_PASS mode, upscaler owns TOTAL_START/END so FrameGen doesn't overwrite it;
    // in TOTAL_ONLY mode, record TOTAL_START/END for FrameGen batches too.
    const bool writeTotalTimestamps = isTotalProfiling &&
        (!isFrameGenBatch || backendContext->profilingDesc.mode == FFXM_GPU_PROFILING_MODE_TOTAL_ONLY);
    if (writeTotalTimestamps && qp != VK_NULL_HANDLE && writeTimestamp != nullptr && vkCmdBuf != VK_NULL_HANDLE)
    {
        writeTimestamp(vkCmdBuf, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, qp, baseQ + FFXM_PROFILING_QUERY_TOTAL_START);
    }

    FfxmErrorCode firstErrorCode = FFXM_OK;
    uint32_t clearJobIndex = 0;

    // execute all renderjobs
    for (FfxmUInt32 i = 0; i < backendContext->gpuJobCount; ++i)
    {
        FfxmGpuJobDescription* gpuJob = &backendContext->pGpuJobs[i];
        VkCommandBuffer vkCommandBuffer = reinterpret_cast<VkCommandBuffer>(commandList);
        FfxmErrorCode jobError = FFXM_OK;
        uint32_t passStartQ = UINT32_MAX;
        uint32_t passEndQ   = UINT32_MAX;

        if (isPerPassProfiling && qp != VK_NULL_HANDLE && writeTimestamp != nullptr)
        {
            if (gpuJob->jobType == FFXM_GPU_JOB_COMPUTE)
            {
                auto* pl = reinterpret_cast<BackendContext_VK::PipelineLayout*>(gpuJob->computeJobDescriptor.pipeline.rootSignature);
                if (pl && pl->effect == FFXM_EFFECT_FSR3UPSCALER)
                {
                    uint32_t passIdx = UINT32_MAX;
                    if (pl->pass >= FFXM_FSR3UPSCALER_PASS_PREPARE_INPUTS && pl->pass <= FFXM_FSR3UPSCALER_PASS_LUMA_INSTABILITY)
                    {
                        passIdx = static_cast<uint32_t>(pl->pass);
                    }
                    else if (pl->pass == FFXM_FSR3UPSCALER_PASS_ACCUMULATE || pl->pass == FFXM_FSR3UPSCALER_PASS_ACCUMULATE_SHARPEN)
                    {
                        passIdx = 6;
                    }

                    if (passIdx < FFXM_PROFILING_PASS_COUNT)
                    {
                        passStartQ = baseQ + FFXM_PROFILING_QUERY_PASS_START(passIdx);
                        passEndQ   = baseQ + FFXM_PROFILING_QUERY_PASS_END(passIdx);
                    }
                }
                else if (pl && pl->effect == FFXM_EFFECT_OPTICALFLOW)
                {
                    uint32_t fgIdx = UINT32_MAX;
                    if (pl->pass == 0) fgIdx = 0;      // OpticalFlowPrepare
                    else if (pl->pass == 1) fgIdx = 1; // OpticalFlowSearch
                    else if (pl->pass == 2) fgIdx = 3; // OpticalFlowGlobal
                    if (fgIdx < FFXM_PROFILING_FRAMEGEN_PASS_COUNT &&
                        FFXM_PROFILING_QUERY_FRAMEGEN_END(fgIdx) < backendContext->profilingDesc.maxQueryCount)
                    {
                        passStartQ = baseQ + FFXM_PROFILING_QUERY_FRAMEGEN_START(fgIdx);
                        passEndQ   = baseQ + FFXM_PROFILING_QUERY_FRAMEGEN_END(fgIdx);
                    }
                }
                else if (pl && pl->effect == FFXM_EFFECT_FRAMEINTERPOLATION)
                {
                    const uint32_t fgIdx = 2; // FrameInterpolation
                    if (FFXM_PROFILING_QUERY_FRAMEGEN_END(fgIdx) < backendContext->profilingDesc.maxQueryCount)
                    {
                        passStartQ = baseQ + FFXM_PROFILING_QUERY_FRAMEGEN_START(fgIdx);
                        passEndQ   = baseQ + FFXM_PROFILING_QUERY_FRAMEGEN_END(fgIdx);
                    }
                }
            }
            else if (gpuJob->jobType == FFXM_GPU_JOB_CLEAR_FLOAT && !isFrameGenBatch)
            {
                if (clearJobIndex < FFXM_PROFILING_CLEAR_JOB_COUNT)
                {
                    passStartQ = baseQ + FFXM_PROFILING_QUERY_CLEAR_START(clearJobIndex);
                    passEndQ   = baseQ + FFXM_PROFILING_QUERY_CLEAR_END(clearJobIndex);
                }
                clearJobIndex++;
            }

            if (passStartQ != UINT32_MAX)
            {
                writeTimestamp(vkCommandBuffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, qp, passStartQ);
            }
        }

#if defined(FFXM_ENABLE_TEST_HOOKS)
        if (s_TestJobExecutionHook != nullptr)
        {
            FfxmErrorCode hookErr = s_TestJobExecutionHook(i, gpuJob);
            if (hookErr != FFXM_OK)
            {
                jobError = hookErr;
            }
        }
#endif

        if (jobError == FFXM_OK)
        {
            switch (gpuJob->jobType)
            {
            case FFXM_GPU_JOB_CLEAR_FLOAT:
            {
                jobError = executeGpuJobClearFloat(backendContext, gpuJob, vkCommandBuffer);
                break;
            }
            case FFXM_GPU_JOB_COPY:
            {
                jobError = executeGpuJobCopy(backendContext, gpuJob, vkCommandBuffer);
                break;
            }
            case FFXM_GPU_JOB_COMPUTE:
            {
                jobError = executeGpuJobCompute(backendContext, gpuJob, vkCommandBuffer);
                break;
            }
            case FFXM_GPU_JOB_FRAGMENT:
            {
                jobError = executeGpuJobFragment(backendContext, gpuJob, vkCommandBuffer);
                break;
            }
            default:
                jobError = FFXM_ERROR_INVALID_ENUM;
                break;
            }
        }

        if (jobError == FFXM_OK && passEndQ != UINT32_MAX && isPerPassProfiling)
        {
            writeTimestamp(vkCommandBuffer, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qp, passEndQ);
        }

        if (jobError != FFXM_OK)
        {
            firstErrorCode = jobError;
            break;
        }
    }

    if (firstErrorCode != FFXM_OK)
    {
        rollbackParticipatingContexts();
    }
    else
    {
        // Place the end timestamp after successful execution of all jobs
        if (writeTotalTimestamps && qp != VK_NULL_HANDLE && writeTimestamp != nullptr && vkCmdBuf != VK_NULL_HANDLE)
        {
            writeTimestamp(vkCmdBuf, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qp, baseQ + FFXM_PROFILING_QUERY_TOTAL_END);
        }

        // Transactional Commit for participating contexts:
        for (FfxmUInt32 c = 0; c < s_MaxEffectContexts; ++c)
        {
            if (!participatingContexts[c])
                continue;

            const FfxmUInt32 rStart = c * FFXM_MAX_RESOURCE_COUNT;
            const FfxmUInt32 rEnd = rStart + FFXM_MAX_RESOURCE_COUNT;
            for (FfxmUInt32 r = rStart; r < rEnd; ++r) {
                backendContext->pResources[r].committedState = backendContext->pResources[r].currentState;
                backendContext->pResources[r].committedUndefined = backendContext->pResources[r].undefined;
            }

            const FfxmUInt32 plStart = c * FFXM_MAX_PASS_COUNT;
            const FfxmUInt32 plEnd = backendContext->pEffectContexts[c].nextPipelineLayout;
            for (FfxmUInt32 pl = plStart; pl < plEnd; ++pl) {
                backendContext->pPipelineLayouts[pl].committedDescriptorSetIndex = backendContext->pPipelineLayouts[pl].descriptorSetIndex;
            }

            backendContext->pEffectContexts[c].executionSucceeded = true;
        }
        backendContext->gpuJobCount = 0;
    }

    return firstErrorCode;
}

#if defined(FFXM_ENABLE_TEST_HOOKS)
static FfxmTestCreateImageViewHook s_TestCreateImageViewHook = nullptr;
static FfxmTestDestroyImageViewHook s_TestDestroyImageViewHook = nullptr;
static FfxmTestWriteTimestampHook s_TestWriteTimestampHook = nullptr;

static void VKAPI_PTR testStubVkCmdPipelineBarrier(VkCommandBuffer, VkPipelineStageFlags, VkPipelineStageFlags, VkDependencyFlags, uint32_t, const VkMemoryBarrier*, uint32_t, const VkBufferMemoryBarrier*, uint32_t, const VkImageMemoryBarrier*) {}
static void VKAPI_PTR testStubVkCmdClearColorImage(VkCommandBuffer, VkImage, VkImageLayout, const VkClearColorValue*, uint32_t, const VkImageSubresourceRange*) {}
static void VKAPI_PTR testStubVkCmdFillBuffer(VkCommandBuffer, VkBuffer, VkDeviceSize, VkDeviceSize, uint32_t) {}
static void VKAPI_PTR testStubVkCmdBindPipeline(VkCommandBuffer, VkPipelineBindPoint, VkPipeline) {}
static void VKAPI_PTR testStubVkCmdBindDescriptorSets(VkCommandBuffer, VkPipelineBindPoint, VkPipelineLayout, uint32_t, uint32_t, const VkDescriptorSet*, uint32_t, const uint32_t*) {}
static void VKAPI_PTR testStubVkCmdDispatch(VkCommandBuffer, uint32_t, uint32_t, uint32_t) {}
static void VKAPI_PTR testStubVkCmdWriteTimestamp(VkCommandBuffer cmd, VkPipelineStageFlagBits stage, VkQueryPool pool, uint32_t query) {
    if (s_TestWriteTimestampHook) {
        s_TestWriteTimestampHook(cmd, stage, pool, query);
    }
}
static void VKAPI_PTR testStubVkUpdateDescriptorSets(VkDevice, uint32_t, const VkWriteDescriptorSet*, uint32_t, const VkCopyDescriptorSet*) {}
static VkResult VKAPI_PTR testStubVkCreateImageView(VkDevice device, const VkImageViewCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator, VkImageView* pView) {
    if (s_TestCreateImageViewHook) {
        return s_TestCreateImageViewHook(device, pCreateInfo, pAllocator, pView);
    }
    if (pView) *pView = (VkImageView)(uintptr_t)0x1234;
    return VK_SUCCESS;
}
static void VKAPI_PTR testStubVkDestroyImageView(VkDevice device, VkImageView imageView, const VkAllocationCallbacks* pAllocator) {
    if (s_TestDestroyImageViewHook) {
        s_TestDestroyImageViewHook(device, imageView, pAllocator);
    }
}

FFXM_API void ffxmTestSetImageViewHooksVK(FfxmTestCreateImageViewHook createHook, FfxmTestDestroyImageViewHook destroyHook)
{
    s_TestCreateImageViewHook = createHook;
    s_TestDestroyImageViewHook = destroyHook;
}

FFXM_API void ffxmSetTestWriteTimestampHookVK(FfxmTestWriteTimestampHook hook)
{
    s_TestWriteTimestampHook = hook;
}

FFXM_API FfxmUInt32 ffxmTestGetNextDynamicResourceViewVK(FfxmInterface* backendInterface, FfxmUInt32 effectContextId, FfxmUInt32 frameIndex)
{
    BackendContext_VK* backendContext = (BackendContext_VK*)backendInterface->scratchBuffer;
    return backendContext->pEffectContexts[effectContextId].nextDynamicResourceView[frameIndex];
}

FFXM_API FfxmResourceStates ffxmTestGetResourceCurrentStateVK(FfxmInterface* backendInterface, FfxmUInt32 resourceIndex)
{
    BackendContext_VK* backendContext = (BackendContext_VK*)backendInterface->scratchBuffer;
    return backendContext->pResources[resourceIndex].currentState;
}

FFXM_API FfxmResourceStates ffxmTestGetResourceCommittedStateVK(FfxmInterface* backendInterface, FfxmUInt32 resourceIndex)
{
    BackendContext_VK* backendContext = (BackendContext_VK*)backendInterface->scratchBuffer;
    return backendContext->pResources[resourceIndex].committedState;
}

FFXM_API bool ffxmTestGetResourceUndefinedVK(FfxmInterface* backendInterface, FfxmUInt32 resourceIndex)
{
    BackendContext_VK* backendContext = (BackendContext_VK*)backendInterface->scratchBuffer;
    return backendContext->pResources[resourceIndex].undefined;
}

FFXM_API bool ffxmTestGetResourceCommittedUndefinedVK(FfxmInterface* backendInterface, FfxmUInt32 resourceIndex)
{
    BackendContext_VK* backendContext = (BackendContext_VK*)backendInterface->scratchBuffer;
    return backendContext->pResources[resourceIndex].committedUndefined;
}

FFXM_API FfxmUInt32 ffxmTestGetEffectContextFrameIndexVK(FfxmInterface* backendInterface, FfxmUInt32 effectContextId)
{
    BackendContext_VK* backendContext = (BackendContext_VK*)backendInterface->scratchBuffer;
    return backendContext->pEffectContexts[effectContextId].frameIndex;
}

FFXM_API FfxmErrorCode ffxmTestSetupBackendContextVK(
    FfxmInterface* backendInterface,
    void* scratchBuffer,
    size_t scratchBufferSize,
    FfxmUInt32 maxContexts,
    FfxmUInt32* outEffectContextId)
{
    FFXM_RETURN_ON_ERROR(backendInterface != nullptr, FFXM_ERROR_INVALID_POINTER);
    FFXM_RETURN_ON_ERROR(scratchBuffer != nullptr, FFXM_ERROR_INVALID_POINTER);
    FFXM_RETURN_ON_ERROR(maxContexts > 0, FFXM_ERROR_INVALID_ARGUMENT);

    backendInterface->fpGetSDKVersion = GetSDKVersionVK;
    backendInterface->fpCreateBackendContext = CreateBackendContextVK;
    backendInterface->fpGetDeviceCapabilities = GetDeviceCapabilitiesVK;
    backendInterface->fpDestroyBackendContext = DestroyBackendContextVK;
    backendInterface->fpCreateResource = CreateResourceVK;
    backendInterface->fpDestroyResource = DestroyResourceVK;
    backendInterface->fpRegisterResource = RegisterResourceVK;
    backendInterface->fpGetResource = GetResourceVK;
    backendInterface->fpUnregisterResources = UnregisterResourcesVK;
    backendInterface->fpGetResourceDescription = GetResourceDescriptionVK;
    backendInterface->fpCreateComputePipeline = CreateComputePipelineVK;
    backendInterface->fpCreateGraphicsPipeline = CreateGraphicsPipelineVK;
    backendInterface->fpDestroyPipeline = DestroyPipelineVK;
    backendInterface->fpScheduleGpuJob = ScheduleGpuJobVK;
    backendInterface->fpExecuteGpuJobs = ExecuteGpuJobsVK;

    backendInterface->scratchBuffer = scratchBuffer;
    backendInterface->scratchBufferSize = scratchBufferSize;
    s_MaxEffectContexts = maxContexts;

    BackendContext_VK* backendContext = reinterpret_cast<BackendContext_VK*>(scratchBuffer);
    if (!s_BackendRefCount) {
        memset(backendContext, 0, sizeof(BackendContext_VK));
        backendContext->extras = new BackendExtras_VK();

        size_t gpuJobDescArraySize = 0;
        size_t resourceViewArraySize = 0;
        size_t ringBufferArraySize = 0;
        size_t pipelineArraySize = 0;
        size_t resourceArraySize = 0;
        size_t contextArraySize = 0;

        if (!ffxmCheckMulSize(s_MaxEffectContexts, FFXM_MAX_GPU_JOBS * sizeof(FfxmGpuJobDescription), &gpuJobDescArraySize) ||
            !ffxmCheckAlignUpSize(gpuJobDescArraySize, sizeof(FfxmUInt32), &gpuJobDescArraySize) ||
            !ffxmCheckMulSize(s_MaxEffectContexts, FFXM_MAX_QUEUED_FRAMES * FFXM_MAX_RESOURCE_COUNT * 2 * sizeof(BackendContext_VK::VkResourceView), &resourceViewArraySize) ||
            !ffxmCheckAlignUpSize(resourceViewArraySize, sizeof(FfxmUInt32), &resourceViewArraySize) ||
            !ffxmCheckMulSize(s_MaxEffectContexts, FFXM_RING_BUFFER_SIZE * sizeof(BackendContext_VK::UniformBuffer), &ringBufferArraySize) ||
            !ffxmCheckAlignUpSize(ringBufferArraySize, sizeof(FfxmUInt32), &ringBufferArraySize) ||
            !ffxmCheckMulSize(s_MaxEffectContexts, FFXM_MAX_PASS_COUNT * sizeof(BackendContext_VK::PipelineLayout), &pipelineArraySize) ||
            !ffxmCheckAlignUpSize(pipelineArraySize, sizeof(FfxmUInt32), &pipelineArraySize) ||
            !ffxmCheckMulSize(s_MaxEffectContexts, FFXM_MAX_RESOURCE_COUNT * sizeof(BackendContext_VK::Resource), &resourceArraySize) ||
            !ffxmCheckAlignUpSize(resourceArraySize, sizeof(FfxmUInt32), &resourceArraySize) ||
            !ffxmCheckMulSize(s_MaxEffectContexts, sizeof(BackendContext_VK::EffectContext), &contextArraySize) ||
            !ffxmCheckAlignUpSize(contextArraySize, sizeof(FfxmUInt32), &contextArraySize)) {
            return FFXM_ERROR_INVALID_ARGUMENT;
        }

        uint8_t* pMem = reinterpret_cast<uint8_t*>(backendContext + 1);

        backendContext->pGpuJobs = reinterpret_cast<FfxmGpuJobDescription*>(pMem);
        memset(backendContext->pGpuJobs, 0, gpuJobDescArraySize);
        pMem += gpuJobDescArraySize;

        backendContext->pResourceViews = reinterpret_cast<BackendContext_VK::VkResourceView*>(pMem);
        memset(backendContext->pResourceViews, 0, resourceViewArraySize);
        pMem += resourceViewArraySize;

        backendContext->pRingBuffer = reinterpret_cast<BackendContext_VK::UniformBuffer*>(pMem);
        memset(backendContext->pRingBuffer, 0, ringBufferArraySize);
        pMem += ringBufferArraySize;

        backendContext->pPipelineLayouts = reinterpret_cast<BackendContext_VK::PipelineLayout*>(pMem);
        memset(backendContext->pPipelineLayouts, 0, pipelineArraySize);
        pMem += pipelineArraySize;

        backendContext->pResources = reinterpret_cast<BackendContext_VK::Resource*>(pMem);
        memset(backendContext->pResources, 0, resourceArraySize);
        pMem += resourceArraySize;

        for (FfxmUInt32 i = 0; i < s_MaxEffectContexts * FFXM_MAX_RESOURCE_COUNT; ++i) {
            backendContext->pResources[i].uavViewIndex = backendContext->pResources[i].srvViewIndex = -1;
            backendContext->pResources[i].undefined = true;
            backendContext->pResources[i].committedUndefined = true;
            backendContext->pResources[i].currentState = FFXM_RESOURCE_STATE_UNMAPPED;
            backendContext->pResources[i].committedState = FFXM_RESOURCE_STATE_UNMAPPED;
        }

        backendContext->pEffectContexts = reinterpret_cast<BackendContext_VK::EffectContext*>(pMem);
        memset(backendContext->pEffectContexts, 0, contextArraySize);
        pMem += contextArraySize;

        backendContext->vkFunctionTable.vkCmdPipelineBarrier = testStubVkCmdPipelineBarrier;
        backendContext->vkFunctionTable.vkCmdClearColorImage = testStubVkCmdClearColorImage;
        backendContext->vkFunctionTable.vkCmdFillBuffer = testStubVkCmdFillBuffer;
        backendContext->vkFunctionTable.vkCmdBindPipeline = testStubVkCmdBindPipeline;
        backendContext->vkFunctionTable.vkCmdBindDescriptorSets = testStubVkCmdBindDescriptorSets;
        backendContext->vkFunctionTable.vkCmdDispatch = testStubVkCmdDispatch;
        backendContext->vkFunctionTable.vkCmdWriteTimestamp = testStubVkCmdWriteTimestamp;
        backendContext->vkFunctionTable.vkUpdateDescriptorSets = testStubVkUpdateDescriptorSets;
        backendContext->vkFunctionTable.vkCreateImageView = testStubVkCreateImageView;
        backendContext->vkFunctionTable.vkDestroyImageView = testStubVkDestroyImageView;
    }

    ++s_BackendRefCount;

    for (FfxmUInt32 i = 0; i < s_MaxEffectContexts; ++i) {
        if (!backendContext->pEffectContexts[i].active) {
            if (outEffectContextId) *outEffectContextId = i;
            BackendContext_VK::EffectContext& effectContext = backendContext->pEffectContexts[i];
            effectContext.active = true;
            const FfxmUInt32 nullSlot = i * FFXM_MAX_RESOURCE_COUNT;
            backendContext->pResources[nullSlot] = {};
            backendContext->pResources[nullSlot].srvViewIndex = -1;
            backendContext->pResources[nullSlot].uavViewIndex = -1;
            backendContext->pResources[nullSlot].aliasingHeapIndex = -1;
            effectContext.nextStaticResource = nullSlot + 1;
            effectContext.nextDynamicResource = getDynamicResourcesStartIndex(i);
            effectContext.nextStaticResourceView = i * FFXM_MAX_QUEUED_FRAMES * FFXM_MAX_RESOURCE_COUNT * 2;
            for (FfxmUInt32 frameIndex = 0; frameIndex < FFXM_MAX_QUEUED_FRAMES; ++frameIndex) {
                effectContext.nextDynamicResourceView[frameIndex] = getDynamicResourceViewsStartIndex(i, frameIndex);
            }
            effectContext.dispatchStartDynamicResourceView = getDynamicResourceViewsStartIndex(i, 0);
            effectContext.nextPipelineLayout = i * FFXM_MAX_PASS_COUNT;
            effectContext.frameIndex = 0;
            effectContext.isEndOfUpscaler = false;
            effectContext.executionSucceeded = false;
            return FFXM_OK;
        }
    }

    return FFXM_ERROR_OUT_OF_MEMORY;
}

FFXM_API void ffxmTestSetResourceStateVK(
    FfxmInterface* backendInterface,
    FfxmUInt32 resourceIndex,
    FfxmResourceStates state,
    bool undefined)
{
    BackendContext_VK* backendContext = reinterpret_cast<BackendContext_VK*>(backendInterface->scratchBuffer);
    backendContext->pResources[resourceIndex].currentState = state;
    backendContext->pResources[resourceIndex].committedState = state;
    backendContext->pResources[resourceIndex].undefined = undefined;
    backendContext->pResources[resourceIndex].committedUndefined = undefined;
}

FFXM_API FfxmErrorCode ffxmSetPipelineCacheVK(
    FfxmInterface* backendInterface,
    VkPipelineCache pipelineCache)
{
    FFXM_RETURN_ON_ERROR(backendInterface != nullptr && backendInterface->scratchBuffer != nullptr, FFXM_ERROR_INVALID_POINTER);
    BackendContext_VK* backendContext = reinterpret_cast<BackendContext_VK*>(backendInterface->scratchBuffer);
    backendContext->pipelineCache = pipelineCache;
    return FFXM_OK;
}

FFXM_API VkPipelineCache ffxmGetPipelineCacheVK(
    const FfxmInterface* backendInterface)
{
    if (!backendInterface || !backendInterface->scratchBuffer) {
        return VK_NULL_HANDLE;
    }
    const BackendContext_VK* backendContext = reinterpret_cast<const BackendContext_VK*>(backendInterface->scratchBuffer);
    return backendContext->pipelineCache;
}

FFXM_API void ffxmInvalidateImageViewCacheVK(
    FfxmInterface* backendInterface,
    VkImage image)
{
    if (!backendInterface || !backendInterface->scratchBuffer) {
        return;
    }
    BackendContext_VK* backendContext = reinterpret_cast<BackendContext_VK*>(backendInterface->scratchBuffer);
    clearImageViewCache(backendContext, image);
}

FFXM_API void ffxmTestResetBackendRefCountVK()
{
    std::lock_guard<std::mutex> lock(s_BackendMutex);
    s_BackendRefCount = 0;
    s_MaxEffectContexts = 0;
    s_TestJobExecutionHook = nullptr;
    s_TestCreateImageViewHook = nullptr;
    s_TestDestroyImageViewHook = nullptr;
    s_TestWriteTimestampHook = nullptr;
}

FFXM_API void ffxmTestGetAliasingStatsVK(
    FfxmInterface* backendInterface,
    FfxmUInt32* outHeapCount,
    FfxmUInt32* outFreeRangeCount,
    FfxmUInt64* outTotalHeapBytes,
    FfxmUInt64* outTotalFreeBytes)
{
    if (outHeapCount) *outHeapCount = 0;
    if (outFreeRangeCount) *outFreeRangeCount = 0;
    if (outTotalHeapBytes) *outTotalHeapBytes = 0;
    if (outTotalFreeBytes) *outTotalFreeBytes = 0;
    if (!backendInterface || !backendInterface->scratchBuffer) return;
    BackendContext_VK* backendContext = reinterpret_cast<BackendContext_VK*>(backendInterface->scratchBuffer);
    if (!backendContext->extras) return;
    std::lock_guard<std::mutex> lock(backendContext->extras->mutex);
    if (outHeapCount) *outHeapCount = static_cast<FfxmUInt32>(backendContext->extras->aliasingHeaps.size());
    FfxmUInt32 ranges = 0;
    FfxmUInt64 totalBytes = 0;
    FfxmUInt64 freeBytes = 0;
    for (const AliasingHeap& h : backendContext->extras->aliasingHeaps) {
        ranges += static_cast<FfxmUInt32>(h.freeRanges.size());
        totalBytes += h.size;
        for (const AliasingFreeRange& r : h.freeRanges) {
            freeBytes += r.size;
        }
    }
    if (outFreeRangeCount) *outFreeRangeCount = ranges;
    if (outTotalHeapBytes) *outTotalHeapBytes = totalBytes;
    if (outTotalFreeBytes) *outTotalFreeBytes = freeBytes;
}

FFXM_API FfxmUInt32 ffxmTestGetImageViewCacheSizeVK(FfxmInterface* backendInterface)
{
    if (!backendInterface || !backendInterface->scratchBuffer) return 0;
    BackendContext_VK* backendContext = reinterpret_cast<BackendContext_VK*>(backendInterface->scratchBuffer);
    if (!backendContext->extras) return 0;
    std::lock_guard<std::mutex> lock(backendContext->extras->mutex);
    return static_cast<FfxmUInt32>(backendContext->extras->imageViewCache.size());
}

FFXM_API void* ffxmTestGetPipelineLayoutVK(FfxmInterface* backendInterface, FfxmUInt32 pipelineIndex)
{
    BackendContext_VK* backendContext = reinterpret_cast<BackendContext_VK*>(backendInterface->scratchBuffer);
    return &backendContext->pPipelineLayouts[pipelineIndex];
}

FFXM_API void ffxmTestConfigurePipelineLayoutVK(
    FfxmInterface* backendInterface,
    FfxmUInt32 pipelineIndex,
    FfxmUInt32 effectContextId,
    FfxmEffect effect,
    FfxmPass pass,
    const wchar_t* name)
{
    BackendContext_VK* backendContext = reinterpret_cast<BackendContext_VK*>(backendInterface->scratchBuffer);
    BackendContext_VK::PipelineLayout& pl = backendContext->pPipelineLayouts[pipelineIndex];
    pl.effectContextId = effectContextId;
    pl.effect = effect;
    pl.pass = pass;
    if (name) {
        ffxmCopyWideName(pl.name, name);
    }
}
#endif // FFXM_ENABLE_TEST_HOOKS

} // namespace arm
