// Copyright © 2024-2026 Arm Limited.
// Copyright © 2024 Advanced Micro Devices, Inc.
// SPDX-License-Identifier: MIT
//
// test_image_quality.cpp
// Automated Image Quality & Temporal Regression Verification Harness (Phase 1)
//
// Verifies 100 consecutive frames of real Vulkan GPU temporal upscaling (640x360 -> 1280x720)
// against analytical native ground truth and spatial bilinear baselines.
//
// Mathematical Invariants Enforced:
// Enforces absolute PSNR and SSIM gates, improvement over bilinear, bounded
// frame-to-frame change, visible RGB output, and byte-exact replay.

#include <host/backends/vk/ffxm_vk.h>
#include <host/ffxm_fsr3upscaler.h>
#include <host/ffxm_opticalflow.h>
#include <host/ffxm_frameinterpolation.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <memory>
#include <vector>

#if defined(_WIN32)
#   ifndef WIN32_LEAN_AND_MEAN
#       define WIN32_LEAN_AND_MEAN
#   endif
#   ifndef NOMINMAX
#       define NOMINMAX
#   endif
#   include <windows.h>
#   define FFXM_TEST_DYNAMIC_VK 1
using TestVkLib = HMODULE;
static TestVkLib testVkOpen() { return LoadLibraryA("vulkan-1.dll"); }
static void* testVkSym(TestVkLib lib, const char* name) { return reinterpret_cast<void*>(GetProcAddress(lib, name)); }
static void testVkClose(TestVkLib lib) { FreeLibrary(lib); }
static constexpr const char* kTestVkLibName = "vulkan-1.dll";
#elif defined(__linux__) && !defined(__ANDROID__)
#   include <dlfcn.h>
#   define FFXM_TEST_DYNAMIC_VK 1
using TestVkLib = void*;
static TestVkLib testVkOpen() { return dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL); }
static void* testVkSym(TestVkLib lib, const char* name) { return dlsym(lib, name); }
static void testVkClose(TestVkLib lib) { dlclose(lib); }
static constexpr const char* kTestVkLibName = "libvulkan.so.1";
#endif

#if defined(FFXM_TEST_DYNAMIC_VK)
static PFN_vkEnumerateDeviceExtensionProperties s_pfnRealEnumerateDeviceExtensionProperties = nullptr;
static PFN_vkGetDeviceProcAddr s_pfnRealGetDeviceProcAddr = nullptr;
static PFN_vkGetPhysicalDeviceProperties2 s_pfnRealGetPhysicalDeviceProperties2 = nullptr;
static PFN_vkGetPhysicalDeviceFeatures2 s_pfnRealGetPhysicalDeviceFeatures2 = nullptr;
static PFN_vkGetPhysicalDeviceMemoryProperties s_pfnRealGetPhysicalDeviceMemoryProperties = nullptr;
static PFN_vkGetPhysicalDeviceFormatProperties s_pfnRealGetPhysicalDeviceFormatProperties = nullptr;

static PFN_vkCreateInstance s_pfnCreateInstance = nullptr;
static PFN_vkDestroyInstance s_pfnDestroyInstance = nullptr;
static PFN_vkEnumeratePhysicalDevices s_pfnEnumeratePhysicalDevices = nullptr;
static PFN_vkGetPhysicalDeviceProperties s_pfnGetPhysicalDeviceProperties = nullptr;
static PFN_vkGetPhysicalDeviceQueueFamilyProperties s_pfnGetPhysicalDeviceQueueFamilyProperties = nullptr;
static PFN_vkCreateDevice s_pfnCreateDevice = nullptr;
static PFN_vkDestroyDevice s_pfnDestroyDevice = nullptr;

static PFN_vkGetDeviceQueue s_pfnGetDeviceQueue = nullptr;
static PFN_vkCreateCommandPool s_pfnCreateCommandPool = nullptr;
static PFN_vkDestroyCommandPool s_pfnDestroyCommandPool = nullptr;
static PFN_vkAllocateCommandBuffers s_pfnAllocateCommandBuffers = nullptr;
static PFN_vkCreateImage s_pfnCreateImage = nullptr;
static PFN_vkDestroyImage s_pfnDestroyImage = nullptr;
static PFN_vkGetImageMemoryRequirements s_pfnGetImageMemoryRequirements = nullptr;
static PFN_vkAllocateMemory s_pfnAllocateMemory = nullptr;
static PFN_vkFreeMemory s_pfnFreeMemory = nullptr;
static PFN_vkBindImageMemory s_pfnBindImageMemory = nullptr;
static PFN_vkCreateBuffer s_pfnCreateBuffer = nullptr;
static PFN_vkDestroyBuffer s_pfnDestroyBuffer = nullptr;
static PFN_vkGetBufferMemoryRequirements s_pfnGetBufferMemoryRequirements = nullptr;
static PFN_vkBindBufferMemory s_pfnBindBufferMemory = nullptr;
static PFN_vkMapMemory s_pfnMapMemory = nullptr;
static PFN_vkUnmapMemory s_pfnUnmapMemory = nullptr;
static PFN_vkBeginCommandBuffer s_pfnBeginCommandBuffer = nullptr;
static PFN_vkEndCommandBuffer s_pfnEndCommandBuffer = nullptr;
static PFN_vkCmdCopyBufferToImage s_pfnCmdCopyBufferToImage = nullptr;
static PFN_vkCmdPipelineBarrier s_pfnCmdPipelineBarrier = nullptr;
static PFN_vkCmdCopyImageToBuffer s_pfnCmdCopyImageToBuffer = nullptr;
static PFN_vkQueueSubmit s_pfnQueueSubmit = nullptr;
static PFN_vkQueueWaitIdle s_pfnQueueWaitIdle = nullptr;
#endif

#if !defined(ANDROID)
// On host platforms when compiling tests without the full Vulkan SDK loader (using header-only Vulkan-Headers),
// provide stubs for Vulkan loader functions so test_image_quality can link Arm_ASR_backend
// without any external vulkan-1.lib file.
// When running real hardware tests, these stubs forward dynamically to vulkan-1.dll.
extern "C" {
    VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateDeviceExtensionProperties(
        VkPhysicalDevice physicalDevice, const char* pLayerName, uint32_t* pPropertyCount, VkExtensionProperties* pProperties)
    {
#if defined(FFXM_TEST_DYNAMIC_VK)
        if (s_pfnRealEnumerateDeviceExtensionProperties) {
            return s_pfnRealEnumerateDeviceExtensionProperties(physicalDevice, pLayerName, pPropertyCount, pProperties);
        }
#endif
        (void)physicalDevice;
        (void)pLayerName;
        (void)pProperties;
        if (pPropertyCount) {
            *pPropertyCount = 0;
        }
        return VK_SUCCESS;
    }

    VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice device, const char* pName)
    {
#if defined(FFXM_TEST_DYNAMIC_VK)
        if (s_pfnRealGetDeviceProcAddr) {
            return s_pfnRealGetDeviceProcAddr(device, pName);
        }
#endif
        (void)device;
        (void)pName;
        return nullptr;
    }

    VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceProperties2(
        VkPhysicalDevice physicalDevice, VkPhysicalDeviceProperties2* pProperties)
    {
#if defined(FFXM_TEST_DYNAMIC_VK)
        if (s_pfnRealGetPhysicalDeviceProperties2) {
            s_pfnRealGetPhysicalDeviceProperties2(physicalDevice, pProperties);
            return;
        }
#endif
        (void)physicalDevice;
        (void)pProperties;
    }

    VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceFeatures2(
        VkPhysicalDevice physicalDevice, VkPhysicalDeviceFeatures2* pFeatures)
    {
#if defined(FFXM_TEST_DYNAMIC_VK)
        if (s_pfnRealGetPhysicalDeviceFeatures2) {
            s_pfnRealGetPhysicalDeviceFeatures2(physicalDevice, pFeatures);
            return;
        }
#endif
        (void)physicalDevice;
        (void)pFeatures;
    }

    VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceMemoryProperties(
        VkPhysicalDevice physicalDevice, VkPhysicalDeviceMemoryProperties* pMemoryProperties)
    {
#if defined(FFXM_TEST_DYNAMIC_VK)
        if (s_pfnRealGetPhysicalDeviceMemoryProperties) {
            s_pfnRealGetPhysicalDeviceMemoryProperties(physicalDevice, pMemoryProperties);
            return;
        }
#endif
        (void)physicalDevice;
        (void)pMemoryProperties;
    }

    VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceFormatProperties(
        VkPhysicalDevice physicalDevice, VkFormat format, VkFormatProperties* pFormatProperties)
    {
#if defined(FFXM_TEST_DYNAMIC_VK)
        if (s_pfnRealGetPhysicalDeviceFormatProperties) {
            s_pfnRealGetPhysicalDeviceFormatProperties(physicalDevice, format, pFormatProperties);
            return;
        }
#endif
        (void)physicalDevice;
        (void)format;
        if (pFormatProperties) *pFormatProperties = {};
    }

    VKAPI_ATTR void VKAPI_CALL vkCmdSetViewport(
        VkCommandBuffer commandBuffer, uint32_t firstViewport, uint32_t viewportCount, const VkViewport* pViewports)
    {
        (void)commandBuffer;
        (void)firstViewport;
        (void)viewportCount;
        (void)pViewports;
    }

    VKAPI_ATTR void VKAPI_CALL vkCmdSetScissor(
        VkCommandBuffer commandBuffer, uint32_t firstScissor, uint32_t scissorCount, const VkRect2D* pScissors)
    {
        (void)commandBuffer;
        (void)firstScissor;
        (void)scissorCount;
        (void)pScissors;
    }
}
#endif

namespace {

using namespace arm;

int g_ChecksPassed = 0;
int g_ChecksFailed = 0;

#define HARNESS_CHECK(cond) \
    do { \
        if (cond) { \
            g_ChecksPassed++; \
        } else { \
            g_ChecksFailed++; \
            std::cerr << "FAIL: " #cond " at " << __FILE__ << ":" << __LINE__ << std::endl; \
        } \
    } while (0)

struct Vec2 { float x, y; };
struct Vec3 {
    float x, y, z;
    Vec3 operator+(const Vec3& o) const { return {x + o.x, y + o.y, z + o.z}; }
    Vec3 operator-(const Vec3& o) const { return {x - o.x, y - o.y, z - o.z}; }
    Vec3 operator*(float s) const { return {x * s, y * s, z * s}; }
};

inline float dot(const Vec3& a, const Vec3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline Vec3 normalize(const Vec3& v) {
    float len = std::sqrt(dot(v, v));
    return len > 1e-6f ? Vec3{v.x / len, v.y / len, v.z / len} : Vec3{0, 0, 0};
}

// Low-discrepancy Halton sequence generator for sub-pixel jitter
float Halton(int index, int base) {
    float result = 0.0f;
    float invBase = 1.0f / static_cast<float>(base);
    float fraction = invBase;
    while (index > 0) {
        result += static_cast<float>(index % base) * fraction;
        index /= base;
        fraction *= invBase;
    }
    return result;
}

// Float to IEEE 754 half-precision float (FP16)
uint16_t FloatToHalf(float f) {
    uint32_t x;
    std::memcpy(&x, &f, 4);
    uint16_t sign = (x >> 16) & 0x8000;
    int32_t exp = ((x >> 23) & 0xff) - 127 + 15;
    uint32_t mant = x & 0x7fffff;
    if (exp <= 0) return sign;
    if (exp >= 31) return sign | 0x7c00;
    return sign | (static_cast<uint16_t>(exp) << 10) | static_cast<uint16_t>(mant >> 13);
}

// Procedural ground-truth checkerboard generator matching samples/common/shaders/scene.frag
inline Vec3 CheckerPattern(const Vec2& p) {
    float cx = std::floor(p.x);
    float cy = std::floor(p.y);
    float check = std::fmod(cx + cy, 2.0f);
    if (check < 0.0f) check += 2.0f;
    return (check < 1.0f) ? Vec3{0.85f, 0.85f, 0.85f} : Vec3{0.15f, 0.15f, 0.15f};
}

// Quality metric evaluation structures
struct QualityMetrics {
    double psnr = 0.0;
    double ssim = 0.0;
    double pixelMatchRate = 0.0;
};

// Calculates Peak Signal-to-Noise Ratio (PSNR) and Structural Similarity Index (SSIM)
QualityMetrics CalculateMetrics(const uint8_t* actual, const uint8_t* reference, int width, int height, int channels = 4) {
    QualityMetrics q;
    size_t totalPixels = width * height;
    double mse = 0.0;
    size_t matchedPixels = 0;

    for (size_t i = 0; i < totalPixels; ++i) {
        size_t idx = i * channels;
        int diffR = static_cast<int>(actual[idx + 0]) - static_cast<int>(reference[idx + 0]);
        int diffG = static_cast<int>(actual[idx + 1]) - static_cast<int>(reference[idx + 1]);
        int diffB = static_cast<int>(actual[idx + 2]) - static_cast<int>(reference[idx + 2]);

        mse += (diffR * diffR + diffG * diffG + diffB * diffB) / 3.0;

        if (std::abs(diffR) <= 3 && std::abs(diffG) <= 3 && std::abs(diffB) <= 3) {
            matchedPixels++;
        }
    }
    mse /= totalPixels;

    if (mse < 1e-10) {
        q.psnr = 99.0;
    } else {
        q.psnr = 10.0 * std::log10((255.0 * 255.0) / mse);
    }
    q.pixelMatchRate = static_cast<double>(matchedPixels) / static_cast<double>(totalPixels);

    // Standard 8x8 block SSIM
    constexpr int blockSize = 8;
    int blocksX = width / blockSize;
    int blocksY = height / blockSize;
    double totalSsim = 0.0;

    const double C1 = 6.5025;   // (0.01 * 255)^2
    const double C2 = 58.5225;  // (0.03 * 255)^2

    for (int by = 0; by < blocksY; ++by) {
        for (int bx = 0; bx < blocksX; ++bx) {
            double meanA = 0.0, meanR = 0.0;
            for (int y = 0; y < blockSize; ++y) {
                for (int x = 0; x < blockSize; ++x) {
                    int px = bx * blockSize + x;
                    int py = by * blockSize + y;
                    int idx = (py * width + px) * channels;
                    double lumaA = 0.299 * actual[idx] + 0.587 * actual[idx + 1] + 0.114 * actual[idx + 2];
                    double lumaR = 0.299 * reference[idx] + 0.587 * reference[idx + 1] + 0.114 * reference[idx + 2];
                    meanA += lumaA;
                    meanR += lumaR;
                }
            }
            meanA /= (blockSize * blockSize);
            meanR /= (blockSize * blockSize);

            double varA = 0.0, varR = 0.0, covAR = 0.0;
            for (int y = 0; y < blockSize; ++y) {
                for (int x = 0; x < blockSize; ++x) {
                    int px = bx * blockSize + x;
                    int py = by * blockSize + y;
                    int idx = (py * width + px) * channels;
                    double lumaA = 0.299 * actual[idx] + 0.587 * actual[idx + 1] + 0.114 * actual[idx + 2];
                    double lumaR = 0.299 * reference[idx] + 0.587 * reference[idx + 1] + 0.114 * reference[idx + 2];
                    double diffA = lumaA - meanA;
                    double diffR = lumaR - meanR;
                    varA += diffA * diffA;
                    varR += diffR * diffR;
                    covAR += diffA * diffR;
                }
            }
            varA /= (blockSize * blockSize - 1);
            varR /= (blockSize * blockSize - 1);
            covAR /= (blockSize * blockSize - 1);

            double blockSsim = ((2.0 * meanA * meanR + C1) * (2.0 * covAR + C2)) /
                               ((meanA * meanA + meanR * meanR + C1) * (varA + varR + C2));
            totalSsim += blockSsim;
        }
    }

    q.ssim = totalSsim / static_cast<double>(blocksX * blocksY);
    return q;
}

// Generates reference bilinear upsampled image from low-resolution input
void BilinearUpsample(const uint8_t* src, int srcW, int srcH,
                      uint8_t* dst, int dstW, int dstH, int channels = 4)
{
    float scaleX = static_cast<float>(srcW) / static_cast<float>(dstW);
    float scaleY = static_cast<float>(srcH) / static_cast<float>(dstH);

    for (int y = 0; y < dstH; ++y) {
        float srcY = (y + 0.5f) * scaleY - 0.5f;
        int y0 = std::clamp(static_cast<int>(std::floor(srcY)), 0, srcH - 1);
        int y1 = std::clamp(y0 + 1, 0, srcH - 1);
        float fy = srcY - std::floor(srcY);

        for (int x = 0; x < dstW; ++x) {
            float srcX = (x + 0.5f) * scaleX - 0.5f;
            int x0 = std::clamp(static_cast<int>(std::floor(srcX)), 0, srcW - 1);
            int x1 = std::clamp(x0 + 1, 0, srcW - 1);
            float fx = srcX - std::floor(srcX);

            int dstIdx = (y * dstW + x) * channels;
            for (int c = 0; c < channels; ++c) {
                float c00 = src[(y0 * srcW + x0) * channels + c];
                float c10 = src[(y0 * srcW + x1) * channels + c];
                float c01 = src[(y1 * srcW + x0) * channels + c];
                float c11 = src[(y1 * srcW + x1) * channels + c];

                float top = c00 * (1.0f - fx) + c10 * fx;
                float bot = c01 * (1.0f - fx) + c11 * fx;
                float val = top * (1.0f - fy) + bot * fy;

                dst[dstIdx + c] = static_cast<uint8_t>(std::clamp(std::round(val), 0.0f, 255.0f));
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Vulkan Test Resources & Device Helpers
// ---------------------------------------------------------------------------

struct VulkanTestImage {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
};

struct VulkanTestBuffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    void* mapped = nullptr;
    size_t size = 0;
};

uint32_t FindMemoryType(const VkPhysicalDeviceMemoryProperties& memProps, uint32_t typeFilter, VkMemoryPropertyFlags properties) {
    for (uint32_t i = 0; i < memProps.memoryTypeCount; i++) {
        if ((typeFilter & (1 << i)) && (memProps.memoryTypes[i].propertyFlags & properties) == properties) {
            return i;
        }
    }
    return UINT32_MAX;
}

bool CreateImage(VkDevice device, const VkPhysicalDeviceMemoryProperties& memProps,
                 uint32_t width, uint32_t height, VkFormat format, VkImageUsageFlags usage,
                 VulkanTestImage* outImg)
{
    VkImageCreateInfo imgInfo = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    imgInfo.imageType = VK_IMAGE_TYPE_2D;
    imgInfo.format = format;
    imgInfo.extent = { width, height, 1 };
    imgInfo.mipLevels = 1;
    imgInfo.arrayLayers = 1;
    imgInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imgInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imgInfo.usage = usage;
    imgInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    imgInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    if (s_pfnCreateImage(device, &imgInfo, nullptr, &outImg->image) != VK_SUCCESS)
        return false;

    VkMemoryRequirements memReq;
    s_pfnGetImageMemoryRequirements(device, outImg->image, &memReq);

    VkMemoryAllocateInfo allocInfo = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    allocInfo.allocationSize = memReq.size;
    allocInfo.memoryTypeIndex = FindMemoryType(memProps, memReq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);

    if (s_pfnAllocateMemory(device, &allocInfo, nullptr, &outImg->memory) != VK_SUCCESS)
        return false;

    return s_pfnBindImageMemory(device, outImg->image, outImg->memory, 0) == VK_SUCCESS;
}

bool CreateBuffer(VkDevice device, const VkPhysicalDeviceMemoryProperties& memProps,
                  size_t size, VkBufferUsageFlags usage, VkMemoryPropertyFlags properties,
                  VulkanTestBuffer* outBuf)
{
    outBuf->size = size;
    VkBufferCreateInfo bufInfo = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    bufInfo.size = size;
    bufInfo.usage = usage;
    bufInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    if (s_pfnCreateBuffer(device, &bufInfo, nullptr, &outBuf->buffer) != VK_SUCCESS)
        return false;

    VkMemoryRequirements memReq;
    s_pfnGetBufferMemoryRequirements(device, outBuf->buffer, &memReq);

    VkMemoryAllocateInfo allocInfo = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    allocInfo.allocationSize = memReq.size;
    allocInfo.memoryTypeIndex = FindMemoryType(memProps, memReq.memoryTypeBits, properties);

    if (s_pfnAllocateMemory(device, &allocInfo, nullptr, &outBuf->memory) != VK_SUCCESS)
        return false;

    if (s_pfnBindBufferMemory(device, outBuf->buffer, outBuf->memory, 0) != VK_SUCCESS)
        return false;

    if (properties & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) {
        if (s_pfnMapMemory(device, outBuf->memory, 0, size, 0, &outBuf->mapped) != VK_SUCCESS)
            return false;
    }
    return true;
}

void DestroyImage(VkDevice device, VulkanTestImage* img) {
    if (img->image && s_pfnDestroyImage) s_pfnDestroyImage(device, img->image, nullptr);
    if (img->memory && s_pfnFreeMemory) s_pfnFreeMemory(device, img->memory, nullptr);
    *img = {};
}

void DestroyBuffer(VkDevice device, VulkanTestBuffer* buf) {
    if (buf->mapped && s_pfnUnmapMemory) s_pfnUnmapMemory(device, buf->memory);
    if (buf->buffer && s_pfnDestroyBuffer) s_pfnDestroyBuffer(device, buf->buffer, nullptr);
    if (buf->memory && s_pfnFreeMemory) s_pfnFreeMemory(device, buf->memory, nullptr);
    *buf = {};
}


void runUpscalerQualityChecks(VkDeviceContext& devContext, const VkPhysicalDeviceMemoryProperties& memProps,
                              VkQueue queue, VkCommandBuffer cmdBuffer,
                              FfxmFsr3UpscalerQualityMode requestedMode, bool requestQuads);

void runFrameGenerationChecks(VkDeviceContext& devContext, const VkPhysicalDeviceMemoryProperties& memProps,
                              VkQueue queue, VkCommandBuffer cmdBuffer);

void runHdrChecks(VkDeviceContext& devContext, const VkPhysicalDeviceMemoryProperties& memProps,
                  VkQueue queue, VkCommandBuffer cmdBuffer);

void runDynamicResolutionChecks(VkDeviceContext& devContext, const VkPhysicalDeviceMemoryProperties& memProps,
                                VkQueue queue, VkCommandBuffer cmdBuffer);

void runReactiveMaskChecks(VkDeviceContext& devContext, const VkPhysicalDeviceMemoryProperties& memProps,
                           VkQueue queue, VkCommandBuffer cmdBuffer);

void runMultiFrameGenerationChecks(VkDeviceContext& devContext, const VkPhysicalDeviceMemoryProperties& memProps,
                                   VkQueue queue, VkCommandBuffer cmdBuffer);

void runMultiFrameGenStressChecks(VkDeviceContext& devContext, const VkPhysicalDeviceMemoryProperties& memProps,
                                  VkQueue queue, VkCommandBuffer cmdBuffer);

void runFrameInterpolationBenchmark(VkDeviceContext& devContext, const VkPhysicalDeviceMemoryProperties& memProps,
                                    VkQueue queue, VkCommandBuffer cmdBuffer);
void runColorOnlyFgBenchmark(VkDeviceContext& devContext, const VkPhysicalDeviceMemoryProperties& memProps,
                             VkQueue queue, VkCommandBuffer cmdBuffer);

float HalfToFloat(uint16_t h) {
    uint32_t sign = (h & 0x8000u) << 16;
    uint32_t exp  = (h >> 10) & 0x1Fu;
    uint32_t mant = h & 0x03FFu;
    uint32_t f = 0;
    if (exp == 0) {
        if (mant == 0) {
            f = sign;
        } else {
            exp = 1;
            while ((mant & 0x0400u) == 0) { mant <<= 1; --exp; }
            mant &= 0x03FFu;
            f = sign | ((exp + 112u) << 23) | (mant << 13);
        }
    } else if (exp == 31) {
        f = sign | 0x7F800000u | (mant << 13);
    } else {
        f = sign | ((exp + 112u) << 23) | (mant << 13);
    }
    float out = 0.0f;
    std::memcpy(&out, &f, sizeof(out));
    return out;
}

} // namespace

int main(int argc, char** argv)
{
    arm::FfxmFsr3UpscalerQualityMode requestedMode = arm::FFXM_FSR3UPSCALER_QUALITY_MODE_QUALITY;
    bool requestQuads = false;
    bool frameGenOnly = false;
    bool hdrOnly = false;
    bool dynResOnly = false;
    bool reactiveOnly = false;
    bool mfgOnly = false;
    bool mfgStressOnly = false;
    bool fiBenchOnly = false;
    bool colorFgBenchOnly = false;
    const char* modeLabel = "Quality (9-tap)";
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "framegen") == 0) {
            frameGenOnly = true;
        } else if (std::strcmp(argv[i], "mfg") == 0) {
            mfgOnly = true;
        } else if (std::strcmp(argv[i], "mfgstress") == 0) {
            mfgStressOnly = true;
        } else if (std::strcmp(argv[i], "fibench") == 0) {
            fiBenchOnly = true;
        } else if (std::strcmp(argv[i], "colorfgbench") == 0) {
            colorFgBenchOnly = true;
        } else if (std::strcmp(argv[i], "hdr") == 0) {
            hdrOnly = true;
        } else if (std::strcmp(argv[i], "dynres") == 0) {
            dynResOnly = true;
        } else if (std::strcmp(argv[i], "reactive") == 0) {
            reactiveOnly = true;
        } else if (std::strcmp(argv[i], "quads") == 0) {
            requestQuads = true;
        } else if (std::strcmp(argv[i], "performance") == 0) {
            requestedMode = arm::FFXM_FSR3UPSCALER_QUALITY_MODE_PERFORMANCE;
            modeLabel = "Performance (5-tap cross)";
        } else if (std::strcmp(argv[i], "balanced") == 0) {
            requestedMode = arm::FFXM_FSR3UPSCALER_QUALITY_MODE_BALANCED;
            modeLabel = "Balanced (5-tap cross)";
        } else if (std::strcmp(argv[i], "ultra") == 0) {
            requestedMode = arm::FFXM_FSR3UPSCALER_QUALITY_MODE_ULTRA_PERFORMANCE;
            modeLabel = "UltraPerformance (5-tap cross, no LumaInstability)";
        } else if (std::strcmp(argv[i], "native") == 0) {
            requestedMode = arm::FFXM_FSR3UPSCALER_QUALITY_MODE_NATIVEAA;
            modeLabel = "NativeAA (9-tap)";
        }
    }

    std::cout << "======================================================================" << std::endl;
    std::cout << "FSR 3.1.4 Automated Image Quality & Regression Harness (Phase 1)" << std::endl;
    if (frameGenOnly)
        std::cout << "Frame generation correctness checks" << std::endl;
    else
        std::cout << "Shader Quality Preset: " << modeLabel << std::endl;
    std::cout << "======================================================================" << std::endl;

#if defined(FFXM_TEST_DYNAMIC_VK)
    TestVkLib hVk = testVkOpen();
    if (!hVk) {
        std::cout << "INFO: " << kTestVkLibName << " not found on host (headless CI). Skipping GPU dispatch." << std::endl;
        return 77;
    }

    s_pfnRealGetDeviceProcAddr = (PFN_vkGetDeviceProcAddr)testVkSym(hVk, "vkGetDeviceProcAddr");
    s_pfnRealEnumerateDeviceExtensionProperties = (PFN_vkEnumerateDeviceExtensionProperties)testVkSym(hVk, "vkEnumerateDeviceExtensionProperties");
    s_pfnRealGetPhysicalDeviceProperties2 = (PFN_vkGetPhysicalDeviceProperties2)testVkSym(hVk, "vkGetPhysicalDeviceProperties2");
    s_pfnRealGetPhysicalDeviceFeatures2 = (PFN_vkGetPhysicalDeviceFeatures2)testVkSym(hVk, "vkGetPhysicalDeviceFeatures2");
    s_pfnRealGetPhysicalDeviceMemoryProperties = (PFN_vkGetPhysicalDeviceMemoryProperties)testVkSym(hVk, "vkGetPhysicalDeviceMemoryProperties");
    s_pfnRealGetPhysicalDeviceFormatProperties = (PFN_vkGetPhysicalDeviceFormatProperties)testVkSym(hVk, "vkGetPhysicalDeviceFormatProperties");

    s_pfnCreateInstance = (PFN_vkCreateInstance)testVkSym(hVk, "vkCreateInstance");
    s_pfnDestroyInstance = (PFN_vkDestroyInstance)testVkSym(hVk, "vkDestroyInstance");
    s_pfnEnumeratePhysicalDevices = (PFN_vkEnumeratePhysicalDevices)testVkSym(hVk, "vkEnumeratePhysicalDevices");
    s_pfnGetPhysicalDeviceProperties = (PFN_vkGetPhysicalDeviceProperties)testVkSym(hVk, "vkGetPhysicalDeviceProperties");
    s_pfnGetPhysicalDeviceQueueFamilyProperties = (PFN_vkGetPhysicalDeviceQueueFamilyProperties)testVkSym(hVk, "vkGetPhysicalDeviceQueueFamilyProperties");
    s_pfnCreateDevice = (PFN_vkCreateDevice)testVkSym(hVk, "vkCreateDevice");
    s_pfnDestroyDevice = (PFN_vkDestroyDevice)testVkSym(hVk, "vkDestroyDevice");

    if (!s_pfnCreateInstance || !s_pfnEnumeratePhysicalDevices || !s_pfnCreateDevice) {
        std::cout << "INFO: Failed to resolve core Vulkan entrypoints from " << kTestVkLibName << ". Skipping." << std::endl;
        testVkClose(hVk);
        return 77;
    }
#endif

    // 1. Initialize Vulkan Instance
    VkApplicationInfo appInfo = { VK_STRUCTURE_TYPE_APPLICATION_INFO };
    appInfo.pApplicationName = "FSR3 Image Quality Harness";
    appInfo.apiVersion = VK_API_VERSION_1_2;

    VkInstanceCreateInfo instInfo = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    instInfo.pApplicationInfo = &appInfo;

    VkInstance instance = VK_NULL_HANDLE;
    if (s_pfnCreateInstance(&instInfo, nullptr, &instance) != VK_SUCCESS) {
        std::cout << "INFO: vkCreateInstance failed (no compatible Vulkan driver). Skipping." << std::endl;
#if defined(FFXM_TEST_DYNAMIC_VK)
        testVkClose(hVk);
#endif
        return 77;
    }

    uint32_t gpuCount = 0;
    s_pfnEnumeratePhysicalDevices(instance, &gpuCount, nullptr);
    if (gpuCount == 0) {
        std::cout << "INFO: No physical Vulkan devices enumerated. Skipping." << std::endl;
        s_pfnDestroyInstance(instance, nullptr);
#if defined(FFXM_TEST_DYNAMIC_VK)
        testVkClose(hVk);
#endif
        return 77;
    }

    std::vector<VkPhysicalDevice> gpus(gpuCount);
    s_pfnEnumeratePhysicalDevices(instance, &gpuCount, gpus.data());

    VkPhysicalDevice selectedGpu = VK_NULL_HANDLE;
    uint32_t computeFamily = UINT32_MAX;

    // Prefer discrete GPU first (e.g. NVIDIA RTX 4050)
    for (int preferDiscrete = 1; preferDiscrete >= 0; --preferDiscrete) {
        for (uint32_t i = 0; i < gpuCount; ++i) {
            VkPhysicalDeviceProperties p;
            s_pfnGetPhysicalDeviceProperties(gpus[i], &p);
            if (preferDiscrete && p.deviceType != VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU)
                continue;

            VkPhysicalDeviceFloat16Int8FeaturesKHR f16 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FLOAT16_INT8_FEATURES_KHR };
            VkPhysicalDeviceFeatures2 feat2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
            feat2.pNext = &f16;
            if (s_pfnRealGetPhysicalDeviceFeatures2) {
                s_pfnRealGetPhysicalDeviceFeatures2(gpus[i], &feat2);
            }

            if (!f16.shaderFloat16) continue;

            uint32_t qfCount = 0;
            s_pfnGetPhysicalDeviceQueueFamilyProperties(gpus[i], &qfCount, nullptr);
            std::vector<VkQueueFamilyProperties> qfProps(qfCount);
            s_pfnGetPhysicalDeviceQueueFamilyProperties(gpus[i], &qfCount, qfProps.data());

            for (uint32_t q = 0; q < qfCount; ++q) {
                if (qfProps[q].queueFlags & VK_QUEUE_COMPUTE_BIT) {
                    selectedGpu = gpus[i];
                    computeFamily = q;
                    break;
                }
            }
            if (selectedGpu != VK_NULL_HANDLE) break;
        }
        if (selectedGpu != VK_NULL_HANDLE) break;
    }

    if (selectedGpu == VK_NULL_HANDLE) {
        std::cout << "INFO: No GPU supporting shaderFloat16 and compute queue. Skipping." << std::endl;
        s_pfnDestroyInstance(instance, nullptr);
#if defined(FFXM_TEST_DYNAMIC_VK)
        testVkClose(hVk);
#endif
        return 77;
    }

    VkPhysicalDeviceProperties props;
    s_pfnGetPhysicalDeviceProperties(selectedGpu, &props);
    VkPhysicalDeviceMemoryProperties memProps;
    if (s_pfnRealGetPhysicalDeviceMemoryProperties) {
        s_pfnRealGetPhysicalDeviceMemoryProperties(selectedGpu, &memProps);
    }
    std::cout << "Hardware Device: " << props.deviceName << " (Vulkan "
              << VK_VERSION_MAJOR(props.apiVersion) << "."
              << VK_VERSION_MINOR(props.apiVersion) << ")" << std::endl;

    // 2. Create Logical Device
    float priority = 1.0f;
    VkDeviceQueueCreateInfo queueInfo = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
    queueInfo.queueFamilyIndex = computeFamily;
    queueInfo.queueCount = 1;
    queueInfo.pQueuePriorities = &priority;

    VkPhysicalDeviceFloat16Int8FeaturesKHR f16Features = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FLOAT16_INT8_FEATURES_KHR };
    f16Features.shaderFloat16 = VK_TRUE;

    VkPhysicalDevice16BitStorageFeatures storage16 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES };
    storage16.pNext = &f16Features;
    storage16.storageBuffer16BitAccess = VK_TRUE;
    storage16.uniformAndStorageBuffer16BitAccess = VK_TRUE;

    VkPhysicalDeviceFeatures2 devFeatures = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
    devFeatures.pNext = &storage16;

    VkDeviceCreateInfo devInfo = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
    devInfo.pNext = &devFeatures;
    devInfo.queueCreateInfoCount = 1;
    devInfo.pQueueCreateInfos = &queueInfo;

    VkDevice device = VK_NULL_HANDLE;
    HARNESS_CHECK(s_pfnCreateDevice(selectedGpu, &devInfo, nullptr, &device) == VK_SUCCESS);
    if (!device) return 1;

#if defined(FFXM_TEST_DYNAMIC_VK)
    auto loadDev = [&](const char* name) -> PFN_vkVoidFunction {
        if (s_pfnRealGetDeviceProcAddr) {
            PFN_vkVoidFunction fn = s_pfnRealGetDeviceProcAddr(device, name);
            if (fn) return fn;
        }
        return (PFN_vkVoidFunction)testVkSym(hVk, name);
    };

    s_pfnGetDeviceQueue = (PFN_vkGetDeviceQueue)loadDev("vkGetDeviceQueue");
    s_pfnCreateCommandPool = (PFN_vkCreateCommandPool)loadDev("vkCreateCommandPool");
    s_pfnDestroyCommandPool = (PFN_vkDestroyCommandPool)loadDev("vkDestroyCommandPool");
    s_pfnAllocateCommandBuffers = (PFN_vkAllocateCommandBuffers)loadDev("vkAllocateCommandBuffers");
    s_pfnCreateImage = (PFN_vkCreateImage)loadDev("vkCreateImage");
    s_pfnDestroyImage = (PFN_vkDestroyImage)loadDev("vkDestroyImage");
    s_pfnGetImageMemoryRequirements = (PFN_vkGetImageMemoryRequirements)loadDev("vkGetImageMemoryRequirements");
    s_pfnAllocateMemory = (PFN_vkAllocateMemory)loadDev("vkAllocateMemory");
    s_pfnFreeMemory = (PFN_vkFreeMemory)loadDev("vkFreeMemory");
    s_pfnBindImageMemory = (PFN_vkBindImageMemory)loadDev("vkBindImageMemory");
    s_pfnCreateBuffer = (PFN_vkCreateBuffer)loadDev("vkCreateBuffer");
    s_pfnDestroyBuffer = (PFN_vkDestroyBuffer)loadDev("vkDestroyBuffer");
    s_pfnGetBufferMemoryRequirements = (PFN_vkGetBufferMemoryRequirements)loadDev("vkGetBufferMemoryRequirements");
    s_pfnBindBufferMemory = (PFN_vkBindBufferMemory)loadDev("vkBindBufferMemory");
    s_pfnMapMemory = (PFN_vkMapMemory)loadDev("vkMapMemory");
    s_pfnUnmapMemory = (PFN_vkUnmapMemory)loadDev("vkUnmapMemory");
    s_pfnBeginCommandBuffer = (PFN_vkBeginCommandBuffer)loadDev("vkBeginCommandBuffer");
    s_pfnEndCommandBuffer = (PFN_vkEndCommandBuffer)loadDev("vkEndCommandBuffer");
    s_pfnCmdCopyBufferToImage = (PFN_vkCmdCopyBufferToImage)loadDev("vkCmdCopyBufferToImage");
    s_pfnCmdPipelineBarrier = (PFN_vkCmdPipelineBarrier)loadDev("vkCmdPipelineBarrier");
    s_pfnCmdCopyImageToBuffer = (PFN_vkCmdCopyImageToBuffer)loadDev("vkCmdCopyImageToBuffer");
    s_pfnQueueSubmit = (PFN_vkQueueSubmit)loadDev("vkQueueSubmit");
    s_pfnQueueWaitIdle = (PFN_vkQueueWaitIdle)loadDev("vkQueueWaitIdle");
#endif

    VkQueue queue = VK_NULL_HANDLE;
    s_pfnGetDeviceQueue(device, computeFamily, 0, &queue);

    VkCommandPool cmdPool = VK_NULL_HANDLE;
    VkCommandPoolCreateInfo poolInfo = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    poolInfo.queueFamilyIndex = computeFamily;
    poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    HARNESS_CHECK(s_pfnCreateCommandPool(device, &poolInfo, nullptr, &cmdPool) == VK_SUCCESS);

    VkCommandBuffer cmdBuffer = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo cmdAlloc = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
    cmdAlloc.commandPool = cmdPool;
    cmdAlloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cmdAlloc.commandBufferCount = 1;
    HARNESS_CHECK(s_pfnAllocateCommandBuffers(device, &cmdAlloc, &cmdBuffer) == VK_SUCCESS);

    arm::VkDeviceContext devContext = {};
    devContext.vkDevice = device;
    devContext.vkPhysicalDevice = selectedGpu;
    devContext.vkDeviceProcAddr = s_pfnRealGetDeviceProcAddr;

    if (frameGenOnly) {
        runFrameGenerationChecks(devContext, memProps, queue, cmdBuffer);
    } else if (mfgOnly) {
        runMultiFrameGenerationChecks(devContext, memProps, queue, cmdBuffer);
    } else if (mfgStressOnly) {
        runMultiFrameGenStressChecks(devContext, memProps, queue, cmdBuffer);
    } else if (fiBenchOnly) {
        runFrameInterpolationBenchmark(devContext, memProps, queue, cmdBuffer);
    } else if (colorFgBenchOnly) {
        runColorOnlyFgBenchmark(devContext, memProps, queue, cmdBuffer);
    } else if (hdrOnly) {
        runHdrChecks(devContext, memProps, queue, cmdBuffer);
    } else if (dynResOnly) {
        runDynamicResolutionChecks(devContext, memProps, queue, cmdBuffer);
    } else if (reactiveOnly) {
        runReactiveMaskChecks(devContext, memProps, queue, cmdBuffer);
    } else {
        runUpscalerQualityChecks(devContext, memProps, queue, cmdBuffer, requestedMode, requestQuads);
        runFrameGenerationChecks(devContext, memProps, queue, cmdBuffer);
    }

    s_pfnDestroyCommandPool(device, cmdPool, nullptr);
    s_pfnDestroyDevice(device, nullptr);
    s_pfnDestroyInstance(instance, nullptr);

#if defined(FFXM_TEST_DYNAMIC_VK)
    s_pfnRealGetDeviceProcAddr = nullptr;
    s_pfnRealEnumerateDeviceExtensionProperties = nullptr;
    s_pfnRealGetPhysicalDeviceProperties2 = nullptr;
    s_pfnRealGetPhysicalDeviceFeatures2 = nullptr;
    s_pfnRealGetPhysicalDeviceMemoryProperties = nullptr;
    testVkClose(hVk);
#endif

    std::cout << "\n======================================================================" << std::endl;
    std::cout << "SUMMARY: " << g_ChecksPassed << " checks PASSED, " << g_ChecksFailed << " FAILED." << std::endl;
    std::cout << "======================================================================" << std::endl;

    if (g_ChecksFailed > 0) {
        std::cerr << (frameGenOnly ? "FRAME GENERATION CHECKS FAILED!" : "IMAGE QUALITY HARNESS FAILED!") << std::endl;
        return 1;
    }

    std::cout << (frameGenOnly ? "FRAME GENERATION CHECKS PASSED!"
                               : "ALL PHASE 1 IMAGE QUALITY INVARIANTS VERIFIED SUCCESSFULLY!") << std::endl;
    return 0;
}

namespace {

void runUpscalerQualityChecks(VkDeviceContext& devContext, const VkPhysicalDeviceMemoryProperties& memProps,
                              VkQueue queue, VkCommandBuffer cmdBuffer,
                              FfxmFsr3UpscalerQualityMode requestedMode, bool requestQuads)
{
    const VkDevice device = devContext.vkDevice;
    const VkPhysicalDevice selectedGpu = devContext.vkPhysicalDevice;
    // 3. Setup Resolutions & FSR 3.1.4 Context
    constexpr uint32_t renderW = 640;
    constexpr uint32_t renderH = 360;
    constexpr uint32_t displayW = 1280;
    constexpr uint32_t displayH = 720;
    constexpr int totalFrames = 100;
    const float aspect = static_cast<float>(renderW) / static_cast<float>(renderH);
    const float tanHalfFov = std::tan((60.0f * 0.5f) * (3.1415926535f / 180.0f));
    const float nearZ = 0.1f;
    const float farZ = 200.0f;
    const float planeY = -2.0f;

    size_t scratchSize = arm::ffxmGetScratchMemorySizeVK(selectedGpu, 1);
    HARNESS_CHECK(scratchSize > 0);
    std::vector<uint8_t> scratchBuffer(scratchSize);

    arm::FfxmInterface iface = {};
    HARNESS_CHECK(arm::ffxmGetInterfaceVK(&iface, arm::ffxmGetDeviceVK(&devContext), scratchBuffer.data(), scratchSize, 1) == FFXM_OK);

    arm::FfxmFsr3UpscalerContext context = {};
    arm::FfxmFsr3UpscalerContextDescription contextDesc = {};
    // Inputs/outputs use VK_FORMAT_R8G8B8A8_UNORM (LDR), matching Fsr3Upscaler::initializationFlags().
    contextDesc.flags = arm::FFXM_FSR3UPSCALER_ENABLE_AUTO_EXPOSURE;
    if (requestQuads)
        contextDesc.flags |= arm::FFXM_FSR3UPSCALER_ENABLE_SPD_QUADS;
    contextDesc.maxRenderSize = { renderW, renderH };
    contextDesc.maxUpscaleSize = { displayW, displayH };
    contextDesc.backendInterface = iface;
    contextDesc.qualityMode = requestedMode;
    const arm::FfxmErrorCode createErr = arm::ffxmFsr3UpscalerContextCreate(&context, &contextDesc);
    if (createErr != FFXM_OK) {
        std::cerr << "ffxmFsr3UpscalerContextCreate failed with error code: " << static_cast<int>(createErr) << std::endl;
    }
    HARNESS_CHECK(createErr == FFXM_OK);
    if (createErr != FFXM_OK) {
        return;
    }

    if (requestQuads) {
        arm::FfxmDeviceCapabilities caps = {};
        HARNESS_CHECK(iface.fpGetDeviceCapabilities(&iface, &caps) == FFXM_OK);
        std::cout << "SPD path: " << (caps.computeQuadSupported ? "subgroup quads" : "shared-memory fallback") << std::endl;
    }

    // 4. Create GPU Textures & Shared Resources
    VkImageUsageFlags srvUsage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VkImageUsageFlags uavUsage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                 VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;

    VulkanTestImage colorImg, depthImg, mvImg, outputImg;
    HARNESS_CHECK(CreateImage(device, memProps, renderW, renderH, VK_FORMAT_R8G8B8A8_UNORM, srvUsage, &colorImg));
    HARNESS_CHECK(CreateImage(device, memProps, renderW, renderH, VK_FORMAT_R32_SFLOAT, srvUsage, &depthImg));
    HARNESS_CHECK(CreateImage(device, memProps, renderW, renderH, VK_FORMAT_R16G16_SFLOAT, srvUsage, &mvImg));
    HARNESS_CHECK(CreateImage(device, memProps, displayW, displayH, VK_FORMAT_R8G8B8A8_UNORM, uavUsage, &outputImg));

    arm::FfxmFsr3UpscalerSharedResourceDescriptions sharedDescs = {};
    HARNESS_CHECK(arm::ffxmFsr3UpscalerGetSharedResourceDescriptions(&context, &sharedDescs) == FFXM_OK);

    VulkanTestImage dilDepthImg, dilMvImg, reconDepthImg;
    HARNESS_CHECK(CreateImage(device, memProps, renderW, renderH, VK_FORMAT_R32_SFLOAT, uavUsage, &dilDepthImg));
    HARNESS_CHECK(CreateImage(device, memProps, renderW, renderH, VK_FORMAT_R16G16_SFLOAT, uavUsage, &dilMvImg));
    HARNESS_CHECK(CreateImage(device, memProps, renderW, renderH, VK_FORMAT_R32_UINT, uavUsage, &reconDepthImg));

    // Staging buffers for host-GPU pixel transfers
    size_t colorSize = renderW * renderH * 4;
    size_t depthSize = renderW * renderH * sizeof(float);
    size_t mvSize = renderW * renderH * sizeof(uint16_t) * 2;
    size_t outputSize = displayW * displayH * 4;

    VulkanTestBuffer uploadColor, uploadDepth, uploadMv, readbackOutput;
    HARNESS_CHECK(CreateBuffer(device, memProps, colorSize, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &uploadColor));
    HARNESS_CHECK(CreateBuffer(device, memProps, depthSize, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &uploadDepth));
    HARNESS_CHECK(CreateBuffer(device, memProps, mvSize, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &uploadMv));
    HARNESS_CHECK(CreateBuffer(device, memProps, outputSize + sizeof(float), VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &readbackOutput));

    // Host CPU storage
    std::vector<uint8_t> hostColor(colorSize);
    std::vector<float> hostDepth(renderW * renderH);
    std::vector<uint16_t> hostMv(renderW * renderH * 2);
    std::vector<uint8_t> hostOutput(outputSize);
    std::vector<uint8_t> hostPrevOutput(outputSize);
    std::vector<uint8_t> hostGroundTruth(outputSize);
    std::vector<uint8_t> hostBilinear(outputSize);

    std::cout << "\n--- Commencing 100-Frame Automated Image Quality Execution ---" << std::endl;

    double sumPsnrFsr = 0.0, sumPsnrBilinear = 0.0;
    double sumSsimFsr = 0.0, sumSsimBilinear = 0.0;
    double sumPixelMatch = 0.0;
    double sumTemporalDelta = 0.0;
    int validTemporalFrames = 0;

    arm::FfxmResourceDescription rColor = { arm::FFXM_RESOURCE_TYPE_TEXTURE2D, arm::FFXM_SURFACE_FORMAT_R8G8B8A8_UNORM, renderW, renderH, 1, 1, arm::FFXM_RESOURCE_FLAGS_NONE, arm::FFXM_RESOURCE_USAGE_READ_ONLY };
    arm::FfxmResourceDescription rDepth = { arm::FFXM_RESOURCE_TYPE_TEXTURE2D, arm::FFXM_SURFACE_FORMAT_R32_FLOAT, renderW, renderH, 1, 1, arm::FFXM_RESOURCE_FLAGS_NONE, arm::FFXM_RESOURCE_USAGE_READ_ONLY };
    arm::FfxmResourceDescription rMv = { arm::FFXM_RESOURCE_TYPE_TEXTURE2D, arm::FFXM_SURFACE_FORMAT_R16G16_FLOAT, renderW, renderH, 1, 1, arm::FFXM_RESOURCE_FLAGS_NONE, arm::FFXM_RESOURCE_USAGE_READ_ONLY };
    arm::FfxmResourceDescription rOut = { arm::FFXM_RESOURCE_TYPE_TEXTURE2D, arm::FFXM_SURFACE_FORMAT_R8G8B8A8_UNORM, displayW, displayH, 1, 1, arm::FFXM_RESOURCE_FLAGS_NONE, arm::FFXM_RESOURCE_USAGE_UAV };

    arm::FfxmResourceDescription descDilMv = sharedDescs.dilatedMotionVectors.resourceDescription;
    arm::FfxmResourceDescription descDilDepth = sharedDescs.dilatedDepth.resourceDescription;
    arm::FfxmResourceDescription descReconDepth = sharedDescs.reconstructedPrevNearestDepth.resourceDescription;

    float camZ = 0.0f;
    float camZPrev = 0.0f;
    constexpr float dt = 1.0f / 60.0f;

    // Replay through the same input generation and dispatch path with fresh history.
    constexpr int replayFrames = 5;
    std::vector<std::vector<uint8_t>> reference(replayFrames);
    for (int iteration = 0; iteration < totalFrames + replayFrames; ++iteration) {
        const bool replay = iteration >= totalFrames;
        const int frame = replay ? iteration - totalFrames : iteration;
        if (replay && frame == 0) {
            std::cout << "Checking byte-exact replay of frames 0 through 4" << std::endl;
            HARNESS_CHECK(arm::ffxmFsr3UpscalerContextDestroy(&context) == FFXM_OK);
            HARNESS_CHECK(arm::ffxmFsr3UpscalerContextCreate(&context, &contextDesc) == FFXM_OK);
            camZ = 0.0f;
        }
        camZPrev = camZ;
        camZ -= 4.0f * dt; // Forward flight motion matching sample

        // Halton (2, 3) sub-pixel jitter in pixels
        float jitterX = Halton(frame + 1, 2) - 0.5f;
        float jitterY = Halton(frame + 1, 3) - 0.5f;

        // 1. Generate Input Image (640x360) with analytical motion vectors in pixels
        for (uint32_t y = 0; y < renderH; ++y) {
            for (uint32_t x = 0; x < renderW; ++x) {
                float pixelX = static_cast<float>(x) + 0.5f;
                float pixelY = static_cast<float>(y) + 0.5f;

                // Jittered ray for shading
                float jPixX = pixelX + jitterX;
                float jPixY = pixelY + jitterY;
                float ndcShadeX = (jPixX / static_cast<float>(renderW)) * 2.0f - 1.0f;
                float ndcShadeY = (jPixY / static_cast<float>(renderH)) * 2.0f - 1.0f;

                Vec3 dirShade = normalize(Vec3{ ndcShadeX * tanHalfFov * aspect, -ndcShadeY * tanHalfFov, -1.0f });

                Vec3 col = {0.35f, 0.45f, 0.62f}; // Default sky
                float depthVal = 1.0f; // Far plane

                if (dirShade.y < -1e-4f) {
                    float t = planeY / dirShade.y;
                    Vec3 hitVS = dirShade * t;
                    Vec2 planeUV = { hitVS.x * 0.35f, (hitVS.z + camZ) * 0.35f };
                    float dist = -hitVS.z;
                    Vec3 c = CheckerPattern(planeUV);
                    float fog = std::clamp(dist / (farZ * 0.35f), 0.0f, 1.0f);
                    col = {
                        c.x * (1.0f - fog) + 0.35f * fog,
                        c.y * (1.0f - fog) + 0.45f * fog,
                        c.z * (1.0f - fog) + 0.62f * fog
                    };
                    depthVal = std::clamp((farZ / (farZ - nearZ)) * (1.0f - nearZ / std::max(dist, nearZ)), 0.0f, 1.0f);
                }

                int idx = (y * renderW + x);
                hostColor[idx * 4 + 0] = static_cast<uint8_t>(std::clamp(col.x * 255.0f, 0.0f, 255.0f));
                hostColor[idx * 4 + 1] = static_cast<uint8_t>(std::clamp(col.y * 255.0f, 0.0f, 255.0f));
                hostColor[idx * 4 + 2] = static_cast<uint8_t>(std::clamp(col.z * 255.0f, 0.0f, 255.0f));
                hostColor[idx * 4 + 3] = 255;
                hostDepth[idx] = depthVal;

                // Motion vector derived from unjittered ray in render-resolution pixels
                float ndcMvX = (pixelX / static_cast<float>(renderW)) * 2.0f - 1.0f;
                float ndcMvY = (pixelY / static_cast<float>(renderH)) * 2.0f - 1.0f;
                Vec3 dirMv = normalize(Vec3{ ndcMvX * tanHalfFov * aspect, -ndcMvY * tanHalfFov, -1.0f });

                float mvPixelX = 0.0f;
                float mvPixelY = 0.0f;
                if (dirMv.y < -1e-4f) {
                    float t = planeY / dirMv.y;
                    Vec3 hitMvVS = dirMv * t;
                    Vec3 hitMvPrevVS = hitMvVS + Vec3{ 0.0f, 0.0f, camZ - camZPrev };
                    if (hitMvPrevVS.z < -nearZ) {
                        float dPrev = -hitMvPrevVS.z;
                        float prevNdcX = hitMvPrevVS.x / (dPrev * tanHalfFov * aspect);
                        float prevNdcY = hitMvPrevVS.y / (dPrev * tanHalfFov);
                        float prevPixelX = (prevNdcX * 0.5f + 0.5f) * renderW;
                        float prevPixelY = (-prevNdcY * 0.5f + 0.5f) * renderH;
                        mvPixelX = prevPixelX - pixelX;
                        mvPixelY = prevPixelY - pixelY;
                    }
                }
                hostMv[idx * 2 + 0] = FloatToHalf(mvPixelX);
                hostMv[idx * 2 + 1] = FloatToHalf(mvPixelY);
            }
        }

        // 2. Generate Native Ground-Truth Reference (1280x720, unjittered)
        for (uint32_t y = 0; y < displayH; ++y) {
            for (uint32_t x = 0; x < displayW; ++x) {
                float pixelX = static_cast<float>(x) + 0.5f;
                float pixelY = static_cast<float>(y) + 0.5f;
                float ndcX = (pixelX / static_cast<float>(displayW)) * 2.0f - 1.0f;
                float ndcY = (pixelY / static_cast<float>(displayH)) * 2.0f - 1.0f;

                Vec3 dirShade = normalize(Vec3{ ndcX * tanHalfFov * aspect, -ndcY * tanHalfFov, -1.0f });
                Vec3 col = {0.35f, 0.45f, 0.62f};

                if (dirShade.y < -1e-4f) {
                    float t = planeY / dirShade.y;
                    Vec3 hitVS = dirShade * t;
                    Vec2 planeUV = { hitVS.x * 0.35f, (hitVS.z + camZ) * 0.35f };
                    float dist = -hitVS.z;
                    Vec3 c = CheckerPattern(planeUV);
                    float fog = std::clamp(dist / (farZ * 0.35f), 0.0f, 1.0f);
                    col = {
                        c.x * (1.0f - fog) + 0.35f * fog,
                        c.y * (1.0f - fog) + 0.45f * fog,
                        c.z * (1.0f - fog) + 0.62f * fog
                    };
                }

                int idx = (y * displayW + x) * 4;
                hostGroundTruth[idx + 0] = static_cast<uint8_t>(std::clamp(col.x * 255.0f, 0.0f, 255.0f));
                hostGroundTruth[idx + 1] = static_cast<uint8_t>(std::clamp(col.y * 255.0f, 0.0f, 255.0f));
                hostGroundTruth[idx + 2] = static_cast<uint8_t>(std::clamp(col.z * 255.0f, 0.0f, 255.0f));
                hostGroundTruth[idx + 3] = 255;
            }
        }

        // 3. Generate Bilinear Baseline for comparison
        BilinearUpsample(hostColor.data(), renderW, renderH, hostBilinear.data(), displayW, displayH);

        // Copy input data to staging buffers
        std::memcpy(uploadColor.mapped, hostColor.data(), colorSize);
        std::memcpy(uploadDepth.mapped, hostDepth.data(), depthSize);
        std::memcpy(uploadMv.mapped, hostMv.data(), mvSize);

        // Record command buffer: upload -> transition -> FSR dispatch -> readback
        VkCommandBufferBeginInfo beginInfo = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        s_pfnBeginCommandBuffer(cmdBuffer, &beginInfo);

        // Copy buffers to input images
        auto copyBufferToImg = [&](VkBuffer srcBuf, VkImage dstImg, uint32_t w, uint32_t h) {
            VkBufferImageCopy region = {};
            region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            region.imageSubresource.layerCount = 1;
            region.imageExtent = { w, h, 1 };
            s_pfnCmdCopyBufferToImage(cmdBuffer, srcBuf, dstImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        };

        // Transition inputs to TRANSFER_DST
        VkImageMemoryBarrier barriers[3] = {};
        for (int b = 0; b < 3; ++b) {
            barriers[b].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            barriers[b].srcAccessMask = 0;
            barriers[b].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            barriers[b].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            barriers[b].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            barriers[b].subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        }
        barriers[0].image = colorImg.image;
        barriers[1].image = depthImg.image;
        barriers[2].image = mvImg.image;
        s_pfnCmdPipelineBarrier(cmdBuffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 3, barriers);

        copyBufferToImg(uploadColor.buffer, colorImg.image, renderW, renderH);
        copyBufferToImg(uploadDepth.buffer, depthImg.image, renderW, renderH);
        copyBufferToImg(uploadMv.buffer, mvImg.image, renderW, renderH);

        // Transition inputs to SHADER_READ_ONLY_OPTIMAL and output to GENERAL
        for (int b = 0; b < 3; ++b) {
            barriers[b].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            barriers[b].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            barriers[b].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            barriers[b].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        }
        s_pfnCmdPipelineBarrier(cmdBuffer, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 3, barriers);

        VkImageMemoryBarrier outBarrier = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
        outBarrier.srcAccessMask = 0;
        outBarrier.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        outBarrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        outBarrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        outBarrier.image = outputImg.image;
        outBarrier.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        s_pfnCmdPipelineBarrier(cmdBuffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &outBarrier);

        // Setup Dispatch Description
        arm::FfxmFsr3UpscalerDispatchDescription dispDesc = {};
        dispDesc.commandList = arm::ffxmGetCommandListVK(cmdBuffer);
        dispDesc.renderSize = { renderW, renderH };
        dispDesc.upscaleSize = { displayW, displayH };
        // FSR3 defines fSrcUnjitteredPos = (iSrcInputPos + 0.5) - Jitter(); since we shaded at
        // pixel + jitter, pass the negated jitter so reprojection and sample placement align.
        dispDesc.jitterOffset = { -jitterX, -jitterY };
        dispDesc.motionVectorScale = { 1.0f, 1.0f }; // In render-resolution pixel units
        dispDesc.cameraNear = nearZ;
        dispDesc.cameraFar = farZ;
        dispDesc.cameraFovAngleVertical = 60.0f * (3.1415926535f / 180.0f);
        dispDesc.frameTimeDelta = dt * 1000.0f;
        dispDesc.preExposure = 1.0f;
        dispDesc.reset = (frame == 0);

        dispDesc.color = arm::ffxmGetResourceVK(colorImg.image, rColor, nullptr, arm::FFXM_RESOURCE_STATE_COMPUTE_READ);
        dispDesc.depth = arm::ffxmGetResourceVK(depthImg.image, rDepth, nullptr, arm::FFXM_RESOURCE_STATE_COMPUTE_READ);
        dispDesc.motionVectors = arm::ffxmGetResourceVK(mvImg.image, rMv, nullptr, arm::FFXM_RESOURCE_STATE_COMPUTE_READ);
        dispDesc.output = arm::ffxmGetResourceVK(outputImg.image, rOut, nullptr, arm::FFXM_RESOURCE_STATE_UNORDERED_ACCESS);

        if (frame == 0) {
            descDilMv.flags = arm::FFXM_RESOURCE_FLAGS_UNDEFINED;
            descDilDepth.flags = arm::FFXM_RESOURCE_FLAGS_UNDEFINED;
            descReconDepth.flags = arm::FFXM_RESOURCE_FLAGS_UNDEFINED;
        } else {
            descDilMv.flags = arm::FFXM_RESOURCE_FLAGS_NONE;
            descDilDepth.flags = arm::FFXM_RESOURCE_FLAGS_NONE;
            descReconDepth.flags = arm::FFXM_RESOURCE_FLAGS_NONE;
        }
        dispDesc.dilatedMotionVectors = arm::ffxmGetResourceVK(dilMvImg.image, descDilMv, nullptr, arm::FFXM_RESOURCE_STATE_UNORDERED_ACCESS);
        dispDesc.dilatedDepth = arm::ffxmGetResourceVK(dilDepthImg.image, descDilDepth, nullptr, arm::FFXM_RESOURCE_STATE_UNORDERED_ACCESS);
        dispDesc.reconstructedPrevNearestDepth = arm::ffxmGetResourceVK(reconDepthImg.image, descReconDepth, nullptr, arm::FFXM_RESOURCE_STATE_UNORDERED_ACCESS);

        // Execute FSR 3.1.4 compute dispatch
        HARNESS_CHECK(arm::ffxmFsr3UpscalerContextDispatch(&context, &dispDesc) == FFXM_OK);

        // Readback output image to CPU
        VkImageMemoryBarrier readbackBarrier = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
        readbackBarrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        readbackBarrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        readbackBarrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        readbackBarrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        readbackBarrier.image = outputImg.image;
        readbackBarrier.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        s_pfnCmdPipelineBarrier(cmdBuffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &readbackBarrier);

        VkBufferImageCopy copyRegion = {};
        copyRegion.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        copyRegion.imageSubresource.layerCount = 1;
        copyRegion.imageExtent = { displayW, displayH, 1 };
        s_pfnCmdCopyImageToBuffer(cmdBuffer, outputImg.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readbackOutput.buffer, 1, &copyRegion);

        // Standard depth is stored as float bits in R32_UINT. Clearing it to
        // integer 1 would leave atomicMin stuck at the smallest subnormal.
        if (frame == 0) {
            auto barrier = readbackBarrier;
            barrier.image = reconDepthImg.image;
            barrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
            barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            s_pfnCmdPipelineBarrier(cmdBuffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                    0, 0, nullptr, 0, nullptr, 1, &barrier);
            auto probe = copyRegion;
            probe.bufferOffset = outputSize;
            probe.imageOffset = {int32_t(renderW / 2), int32_t(renderH * 3 / 4), 0};
            probe.imageExtent = {1, 1, 1};
            s_pfnCmdCopyImageToBuffer(cmdBuffer, reconDepthImg.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                      readbackOutput.buffer, 1, &probe);
            barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            barrier.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            barrier.dstAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT;
            s_pfnCmdPipelineBarrier(cmdBuffer, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                    0, 0, nullptr, 0, nullptr, 1, &barrier);
        }

        s_pfnEndCommandBuffer(cmdBuffer);

        VkSubmitInfo submitInfo = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
        submitInfo.commandBufferCount = 1;
        submitInfo.pCommandBuffers = &cmdBuffer;
        HARNESS_CHECK(s_pfnQueueSubmit(queue, 1, &submitInfo, VK_NULL_HANDLE) == VK_SUCCESS);
        HARNESS_CHECK(s_pfnQueueWaitIdle(queue) == VK_SUCCESS);

        if (frame == 0) {
            float depth = 0;
            std::memcpy(&depth, static_cast<const uint8_t*>(readbackOutput.mapped) + outputSize, sizeof(depth));
            // This probe is on the floor. It must receive a projected depth,
            // distinct from both the far-plane clear and a subnormal sentinel.
            if (!std::isnormal(depth) || depth <= 0.0f || depth >= 1.0f)
                std::cerr << "Reconstructed floor depth at frame " << frame << ": " << depth << '\n';
            HARNESS_CHECK(std::isnormal(depth) && depth > 0.0f && depth < 1.0f);
        }
        // Read back output pixels
        std::memcpy(hostOutput.data(), readbackOutput.mapped, outputSize);

        if (replay) {
            HARNESS_CHECK(hostOutput == reference[frame]);
            continue;
        }
        if (frame < replayFrames)
            reference[frame] = hostOutput;

        // 4. Verify Mathematical Invariants
        // A. Check RGB for black output. Alpha can remain opaque even when
        // every color channel is zero. UNORM readback cannot expose NaNs/Infs.
        bool hasVisibleColor = false;
        for (size_t p = 0; p < outputSize; p += 4) {
            if (hostOutput[p] || hostOutput[p + 1] || hostOutput[p + 2]) {
                hasVisibleColor = true;
                break;
            }
        }
        HARNESS_CHECK(hasVisibleColor);

        // B. Quality metrics against Native Ground-Truth Reference
        QualityMetrics qFsr = CalculateMetrics(hostOutput.data(), hostGroundTruth.data(), displayW, displayH);
        QualityMetrics qBilinear = CalculateMetrics(hostBilinear.data(), hostGroundTruth.data(), displayW, displayH);

        sumPsnrFsr += qFsr.psnr;
        sumPsnrBilinear += qBilinear.psnr;
        sumSsimFsr += qFsr.ssim;
        sumSsimBilinear += qBilinear.ssim;
        sumPixelMatch += qFsr.pixelMatchRate;

        // C. Temporal stability against previous frame
        if (frame > 0) {
            double frameDiff = 0.0;
            for (size_t p = 0; p < outputSize; ++p) {
                frameDiff += std::abs(static_cast<int>(hostOutput[p]) - static_cast<int>(hostPrevOutput[p])) / 255.0;
            }
            double meanDiff = frameDiff / static_cast<double>(displayW * displayH * 4);
            sumTemporalDelta += meanDiff;
            validTemporalFrames++;

            // Temporal continuity check: no explosive flickering (< 0.20 mean delta)
            HARNESS_CHECK(meanDiff < 0.20);
        }

        std::memcpy(hostPrevOutput.data(), hostOutput.data(), outputSize);

        if (frame == 0 || frame == 9 || frame == 49 || frame == 99) {
            std::cout << "Frame " << std::setw(3) << frame
                      << " | FSR PSNR: " << std::fixed << std::setprecision(2) << qFsr.psnr << " dB"
                      << " | Bilinear PSNR: " << qBilinear.psnr << " dB"
                      << " (Gain: " << (qFsr.psnr >= qBilinear.psnr ? "+" : "") << (qFsr.psnr - qBilinear.psnr) << " dB)"
                      << " | FSR SSIM: " << std::setprecision(4) << qFsr.ssim
                      << " | Match: " << std::setprecision(1) << (qFsr.pixelMatchRate * 100.0) << "%"
                      << std::endl;
        }
    }

    // 5. Aggregate Statistical Evaluation
    double meanPsnrFsr = sumPsnrFsr / totalFrames;
    double meanPsnrBilinear = sumPsnrBilinear / totalFrames;
    double meanSsimFsr = sumSsimFsr / totalFrames;
    double meanSsimBilinear = sumSsimBilinear / totalFrames;
    double meanPixelMatch = sumPixelMatch / totalFrames;
    double meanTemporalDelta = sumTemporalDelta / validTemporalFrames;

    std::cout << "\n======================================================================" << std::endl;
    std::cout << "100-FRAME STATISTICAL IMAGE QUALITY RESULTS" << std::endl;
    std::cout << "======================================================================" << std::endl;
    std::cout << "Mean FSR 3.1.4 PSNR:          " << std::fixed << std::setprecision(2) << meanPsnrFsr << " dB" << std::endl;
    std::cout << "Mean Bilinear PSNR:           " << meanPsnrBilinear << " dB" << std::endl;
    std::cout << "Super-Resolution PSNR Delta:  " << (meanPsnrFsr >= meanPsnrBilinear ? "+" : "") << (meanPsnrFsr - meanPsnrBilinear) << " dB" << std::endl;
    std::cout << "Mean FSR 3.1.4 SSIM:          " << std::setprecision(4) << meanSsimFsr << std::endl;
    std::cout << "Mean Bilinear SSIM:           " << meanSsimBilinear << std::endl;
    std::cout << "Super-Resolution SSIM Delta:  " << (meanSsimFsr >= meanSsimBilinear ? "+" : "") << (meanSsimFsr - meanSsimBilinear) << std::endl;
    std::cout << "Mean Per-Pixel Match:         " << std::setprecision(2) << (meanPixelMatch * 100.0) << "%" << std::endl;
    std::cout << "Mean Temporal Stability:      " << std::setprecision(4) << meanTemporalDelta << " (bounded continuity)" << std::endl;
    std::cout << "======================================================================" << std::endl;

    // Strict Acceptance Invariants Verification:
    HARNESS_CHECK(meanPsnrFsr >= 27.0); // Procedural scene reconstruction threshold
    HARNESS_CHECK(meanPsnrFsr >= meanPsnrBilinear + 1.5); // Super-resolution must clearly beat bilinear
    HARNESS_CHECK(meanSsimFsr >= 0.940); // Structural similarity threshold
    HARNESS_CHECK(meanSsimFsr > meanSsimBilinear); // Structural similarity must beat bilinear
    HARNESS_CHECK(meanTemporalDelta < 0.10); // Bounded temporal stability

    // 6. Cleanup
    HARNESS_CHECK(arm::ffxmFsr3UpscalerContextDestroy(&context) == FFXM_OK);

    DestroyBuffer(device, &uploadColor);
    DestroyBuffer(device, &uploadDepth);
    DestroyBuffer(device, &uploadMv);
    DestroyBuffer(device, &readbackOutput);

    DestroyImage(device, &colorImg);
    DestroyImage(device, &depthImg);
    DestroyImage(device, &mvImg);
    DestroyImage(device, &outputImg);
    DestroyImage(device, &dilDepthImg);
    DestroyImage(device, &dilMvImg);
    DestroyImage(device, &reconDepthImg);
}

void runFrameGenerationChecks(VkDeviceContext& devContext, const VkPhysicalDeviceMemoryProperties& memProps,
                              VkQueue queue, VkCommandBuffer cmdBuffer)
{
    const VkDevice device = devContext.vkDevice;
    const VkPhysicalDevice selectedGpu = devContext.vkPhysicalDevice;
    VkImageUsageFlags uavUsage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                 VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;

    // Flat colors make the midpoint independent of motion search. Equal float
    // and packed-uint depths must preserve history, unequal depths must reject it.
    constexpr uint32_t side = 64;
    constexpr VkDeviceSize scdOffset = static_cast<VkDeviceSize>(side) * side * 8;
    VulkanTestBuffer readbackOutput;
    const bool readbackCreated = CreateBuffer(device, memProps, scdOffset + sizeof(uint32_t),
        VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &readbackOutput);
    HARNESS_CHECK(readbackCreated);
    if (!readbackCreated) {
        DestroyBuffer(device, &readbackOutput);
        return;
    }

    for (unsigned formats = 0; formats < 4; ++formats) {
        using namespace arm;
        const bool compact = (formats & 1) != 0;
        const bool compactOutput = (formats & 2) != 0;
        std::cout << "Checking frame generation on the GPU with " << (compact ? "RGBA8" : "RGBA16F")
                  << " -> " << (compactOutput ? "RGBA8" : "RGBA16F") << std::endl;
        std::vector<uint8_t> memory(ffxmGetScratchMemorySizeVK(selectedGpu, 2));
        FfxmInterface fg = {};
        HARNESS_CHECK(ffxmGetInterfaceVK(&fg, ffxmGetDeviceVK(&devContext), memory.data(), memory.size(), 2) == FFXM_OK);
        auto flow = std::make_unique<FfxmOpticalflowContext>();
        auto interp = std::make_unique<FfxmFrameInterpolationContext>();
        FfxmOpticalflowContextDescription ofDesc = {0, {side, side}, fg};
        FfxmFrameInterpolationContextDescription fiDesc = {0, {side, side}, fg};
        if (compact) fiDesc.flags |= FFXM_FRAMEINTERPOLATION_ENABLE_RGBA8_BACKBUFFER;
        if (compactOutput) fiDesc.flags |= FFXM_FRAMEINTERPOLATION_ENABLE_RGBA8_OUTPUT;
        const FfxmErrorCode ofErr = ffxmOpticalflowContextCreate(flow.get(), &ofDesc);
        const FfxmErrorCode fiErr = ffxmFrameInterpolationContextCreate(interp.get(), &fiDesc);
        if (ofErr != FFXM_OK) {
            std::cerr << "ffxmOpticalflowContextCreate failed with error code: " << static_cast<int>(ofErr) << std::endl;
        }
        if (fiErr != FFXM_OK) {
            std::cerr << "ffxmFrameInterpolationContextCreate failed with error code: " << static_cast<int>(fiErr) << std::endl;
        }
        HARNESS_CHECK(ofErr == FFXM_OK);
        HARNESS_CHECK(fiErr == FFXM_OK);
        if (ofErr != FFXM_OK || fiErr != FFXM_OK) {
            if (ofErr == FFXM_OK) ffxmOpticalflowContextDestroy(flow.get());
            if (fiErr == FFXM_OK) ffxmFrameInterpolationContextDestroy(interp.get());
            continue;
        }
        enum Target { Color, Depth, Motion, PackedDepth, Flow, Result, Scd, Count };
        VulkanTestImage images[Count] = {};
        FfxmResource resources[Count] = {};
        auto create = [&](Target id, uint32_t size, VkFormat format, FfxmSurfaceFormat surface) {
            HARNESS_CHECK(CreateImage(device, memProps, size, size, format, uavUsage, &images[id]));
            FfxmResourceDescription desc = {FFXM_RESOURCE_TYPE_TEXTURE2D, surface, size, size, 1, 1,
                                             FFXM_RESOURCE_FLAGS_NONE, FFXM_RESOURCE_USAGE_UAV};
            resources[id] = ffxmGetResourceVK(images[id].image, desc, nullptr, FFXM_RESOURCE_STATE_UNORDERED_ACCESS);
        };
        if (compact)
            create(Color, side, VK_FORMAT_R8G8B8A8_UNORM, FFXM_SURFACE_FORMAT_R8G8B8A8_UNORM);
        else
            create(Color, side, VK_FORMAT_R16G16B16A16_SFLOAT, FFXM_SURFACE_FORMAT_R16G16B16A16_FLOAT);
        create(Depth, side/2, VK_FORMAT_R32_SFLOAT, FFXM_SURFACE_FORMAT_R32_FLOAT);
        create(Motion, side/2, VK_FORMAT_R16G16_SFLOAT, FFXM_SURFACE_FORMAT_R16G16_FLOAT);
        create(PackedDepth, side/2, VK_FORMAT_R32_UINT, FFXM_SURFACE_FORMAT_R32_UINT);
        create(Flow, side/4, VK_FORMAT_R16G16_SFLOAT, FFXM_SURFACE_FORMAT_R16G16_FLOAT);
        if (compactOutput)
            create(Result, side, VK_FORMAT_R8G8B8A8_UNORM, FFXM_SURFACE_FORMAT_R8G8B8A8_UNORM);
        else
            create(Result, side, VK_FORMAT_R16G16B16A16_SFLOAT, FFXM_SURFACE_FORMAT_R16G16B16A16_FLOAT);
        create(Scd, 1, VK_FORMAT_R32_UINT, FFXM_SURFACE_FORMAT_R32_UINT);
        auto clearImage = reinterpret_cast<PFN_vkCmdClearColorImage>(s_pfnRealGetDeviceProcAddr(device, "vkCmdClearColorImage"));
        HARNESS_CHECK(clearImage != nullptr);
        const VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        for (int frame = 0; frame < 4; ++frame) {
            VkCommandBufferBeginInfo begin = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            HARNESS_CHECK(s_pfnBeginCommandBuffer(cmdBuffer, &begin) == VK_SUCCESS);
            auto transition = [&](Target id, VkImageLayout from, VkImageLayout to,
                                  VkAccessFlags src, VkAccessFlags dst) {
                VkImageMemoryBarrier barrier = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
                barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                barrier.image = images[id].image;
                barrier.subresourceRange = range;
                barrier.oldLayout = from;
                barrier.newLayout = to;
                barrier.srcAccessMask = src;
                barrier.dstAccessMask = dst;
                s_pfnCmdPipelineBarrier(cmdBuffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                        0, 0, nullptr, 0, nullptr, 1, &barrier);
            };
            for (Target id : {Color, Depth, Motion, PackedDepth, Scd}) {
                transition(id, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
                VkClearColorValue value = {};
                if (id == Color) {
                    const float c = frame % 2 ? 1.0f : 0.0f;
                    value.float32[0] = c;
                    value.float32[1] = c; // R+G luma delta = 0.9278 > 0.25 SCD threshold
                }
                if (id == Depth) value.float32[0] = 0.5f;
                if (id == PackedDepth) value.uint32[0] = frame == 2 ? 0u : 0x3f000000u;
                // Pre-fill SCD with a non-zero sentinel to prove per-frame R32_UINT clear runs on GPU.
                if (id == Scd) value.uint32[0] = 99u;
                clearImage(cmdBuffer, images[id].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &value, 1, &range);
                transition(id, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                           VK_ACCESS_TRANSFER_WRITE_BIT, id == Scd ? VK_ACCESS_SHADER_WRITE_BIT : VK_ACCESS_SHADER_READ_BIT);
            }
            if (frame == 0) {
                for (Target id : {Flow, Result})
                    transition(id, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0, VK_ACCESS_SHADER_WRITE_BIT);
            }
            FfxmOpticalflowDispatchDescription of = {};
            of.commandList = ffxmGetCommandListVK(cmdBuffer);
            of.color = resources[Color];
            of.opticalFlowVector = resources[Flow];
            of.opticalFlowSCD = resources[Scd];
            of.reset = frame == 0 || frame == 3;
            HARNESS_CHECK(ffxmOpticalflowContextDispatch(flow.get(), &of) == FFXM_OK);
            FfxmFrameInterpolationDispatchDescription fi = {};
            fi.commandList = of.commandList;
            fi.currentBackBuffer = resources[Color];
            fi.currentInterpolatedOutput = resources[Result];
            fi.opticalFlowVector = resources[Flow];
            fi.dilatedDepth = resources[Depth];
            fi.dilatedMotionVectors = resources[Motion];
            fi.reconstructedPrevNearestDepth = resources[PackedDepth];
            fi.interpolationTime = 0.5f;
            fi.reset = of.reset;
            if (frame == 0) {
                auto mismatch = fi;
                mismatch.currentBackBuffer.description.format = compact
                    ? FFXM_SURFACE_FORMAT_R16G16B16A16_FLOAT : FFXM_SURFACE_FORMAT_R8G8B8A8_UNORM;
                HARNESS_CHECK(ffxmFrameInterpolationContextDispatch(interp.get(), &mismatch) == FFXM_ERROR_INVALID_ARGUMENT);
                auto badSize = fi;
                badSize.currentBackBuffer.description.width = side / 2;
                HARNESS_CHECK(ffxmFrameInterpolationContextDispatch(interp.get(), &badSize) == FFXM_ERROR_INVALID_ARGUMENT);
                badSize = fi;
                badSize.currentInterpolatedOutput.description.height = side / 2;
                HARNESS_CHECK(ffxmFrameInterpolationContextDispatch(interp.get(), &badSize) == FFXM_ERROR_INVALID_ARGUMENT);
                mismatch = fi;
                mismatch.currentInterpolatedOutput.description.format = compactOutput
                    ? FFXM_SURFACE_FORMAT_R16G16B16A16_FLOAT : FFXM_SURFACE_FORMAT_R8G8B8A8_UNORM;
                HARNESS_CHECK(ffxmFrameInterpolationContextDispatch(interp.get(), &mismatch) == FFXM_ERROR_INVALID_ARGUMENT);
                auto badDepth = fi;
                badDepth.reconstructedPrevNearestDepth.description.format = FFXM_SURFACE_FORMAT_R32_FLOAT;
                HARNESS_CHECK(ffxmFrameInterpolationContextDispatch(interp.get(), &badDepth) == FFXM_ERROR_INVALID_ARGUMENT);
            }
            HARNESS_CHECK(ffxmFrameInterpolationContextDispatch(interp.get(), &fi) == FFXM_OK);
            transition(Result, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
            VkBufferImageCopy region = {};
            region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.imageExtent = {side, side, 1};
            s_pfnCmdCopyImageToBuffer(cmdBuffer, images[Result].image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                      readbackOutput.buffer, 1, &region);
            transition(Result, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                       VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
            transition(Scd, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
            VkBufferImageCopy scdRegion = {};
            scdRegion.bufferOffset = scdOffset;
            scdRegion.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            scdRegion.imageExtent = {1, 1, 1};
            s_pfnCmdCopyImageToBuffer(cmdBuffer, images[Scd].image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                      readbackOutput.buffer, 1, &scdRegion);
            transition(Scd, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                       VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
            HARNESS_CHECK(s_pfnEndCommandBuffer(cmdBuffer) == VK_SUCCESS);
            VkSubmitInfo submit = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
            submit.commandBufferCount = 1;
            submit.pCommandBuffers = &cmdBuffer;
            HARNESS_CHECK(s_pfnQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE) == VK_SUCCESS);
            HARNESS_CHECK(s_pfnQueueWaitIdle(queue) == VK_SUCCESS);
            // Red channel on first frame, midpoint, disocclusion and explicit reset.
            constexpr uint16_t expected[] = {0, 0x3800, 0, 0x3c00};
            constexpr uint8_t expected8[] = {0, 128, 0, 255};
            const auto* pixels = static_cast<const uint16_t*>(readbackOutput.mapped);
            const auto* pixels8 = static_cast<const uint8_t*>(readbackOutput.mapped);
            bool matches = true;
            for (uint32_t p = 0; p < side * side; ++p) {
                if (compactOutput)
                    matches &= pixels8[4*p] == expected8[frame] || (frame == 1 && pixels8[4*p] == 127);
                else
                    matches &= pixels[4*p] == expected[frame];
            }
            HARNESS_CHECK(matches);
            // 64x64 -> 16x16 quarter-res -> 2x2 mip3 workgroups (4 total).
            // Pre-filled sentinel 99 must clear to 0 on reset, and count all 4 changed tiles
            // (not accumulate across frames) when R+G toggles 0<->1.
            constexpr uint32_t expectedScd[] = {0u, 4u, 4u, 0u};
            uint32_t scdValue = 0xFFFFFFFFu;
            std::memcpy(&scdValue, static_cast<const uint8_t*>(readbackOutput.mapped) + scdOffset, sizeof(uint32_t));
            HARNESS_CHECK(scdValue == expectedScd[frame]);
        }
        HARNESS_CHECK(ffxmFrameInterpolationContextDestroy(interp.get()) == FFXM_OK);
        HARNESS_CHECK(ffxmOpticalflowContextDestroy(flow.get()) == FFXM_OK);
        for (auto& img : images) DestroyImage(device, &img);
    }

    DestroyBuffer(device, &readbackOutput);
}

void runHdrChecks(VkDeviceContext& devContext, const VkPhysicalDeviceMemoryProperties& memProps,
                  VkQueue queue, VkCommandBuffer cmdBuffer)
{
    std::cout << "Checking HDR (RGBA16F -> RGBA16F) FSR 3.1.4 upscaling" << std::endl;
    const VkDevice device = devContext.vkDevice;
    const VkPhysicalDevice selectedGpu = devContext.vkPhysicalDevice;
    constexpr uint32_t renderW = 320, renderH = 180;
    constexpr uint32_t displayW = 640, displayH = 360;
    constexpr int totalFrames = 12;

    std::vector<uint8_t> scratch(arm::ffxmGetScratchMemorySizeVK(selectedGpu, 1));
    arm::FfxmInterface iface = {};
    HARNESS_CHECK(arm::ffxmGetInterfaceVK(&iface, arm::ffxmGetDeviceVK(&devContext), scratch.data(), scratch.size(), 1) == FFXM_OK);

    arm::FfxmFsr3UpscalerContext context = {};
    arm::FfxmFsr3UpscalerContextDescription desc = {};
    desc.flags = arm::FFXM_FSR3UPSCALER_ENABLE_HIGH_DYNAMIC_RANGE | arm::FFXM_FSR3UPSCALER_ENABLE_AUTO_EXPOSURE;
    desc.maxRenderSize = { renderW, renderH };
    desc.maxUpscaleSize = { displayW, displayH };
    desc.backendInterface = iface;
    desc.qualityMode = arm::FFXM_FSR3UPSCALER_QUALITY_MODE_QUALITY;
    const arm::FfxmErrorCode err = arm::ffxmFsr3UpscalerContextCreate(&context, &desc);
    HARNESS_CHECK(err == FFXM_OK);
    if (err != FFXM_OK) return;

    VkImageUsageFlags srvUsage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VkImageUsageFlags uavUsage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                 VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;

    VulkanTestImage colorImg, depthImg, mvImg, outImg, dilDepth, dilMv, reconDepth;
    HARNESS_CHECK(CreateImage(device, memProps, renderW, renderH, VK_FORMAT_R16G16B16A16_SFLOAT, srvUsage, &colorImg));
    HARNESS_CHECK(CreateImage(device, memProps, renderW, renderH, VK_FORMAT_R32_SFLOAT, srvUsage, &depthImg));
    HARNESS_CHECK(CreateImage(device, memProps, renderW, renderH, VK_FORMAT_R16G16_SFLOAT, srvUsage, &mvImg));
    HARNESS_CHECK(CreateImage(device, memProps, displayW, displayH, VK_FORMAT_R16G16B16A16_SFLOAT, uavUsage, &outImg));

    arm::FfxmFsr3UpscalerSharedResourceDescriptions shared = {};
    HARNESS_CHECK(arm::ffxmFsr3UpscalerGetSharedResourceDescriptions(&context, &shared) == FFXM_OK);
    HARNESS_CHECK(CreateImage(device, memProps, renderW, renderH, VK_FORMAT_R32_SFLOAT, uavUsage, &dilDepth));
    HARNESS_CHECK(CreateImage(device, memProps, renderW, renderH, VK_FORMAT_R16G16_SFLOAT, uavUsage, &dilMv));
    HARNESS_CHECK(CreateImage(device, memProps, renderW, renderH, VK_FORMAT_R32_UINT, uavUsage, &reconDepth));

    const size_t colorBytes = renderW * renderH * 8;
    const size_t depthBytes = renderW * renderH * 4;
    const size_t mvBytes = renderW * renderH * 4;
    const size_t outBytes = displayW * displayH * 8;

    VulkanTestBuffer upColor, upDepth, upMv, rbOut;
    HARNESS_CHECK(CreateBuffer(device, memProps, colorBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &upColor));
    HARNESS_CHECK(CreateBuffer(device, memProps, depthBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &upDepth));
    HARNESS_CHECK(CreateBuffer(device, memProps, mvBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &upMv));
    HARNESS_CHECK(CreateBuffer(device, memProps, outBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &rbOut));

    std::vector<uint16_t> color(renderW * renderH * 4);
    std::vector<float> depth(renderW * renderH, 0.5f);
    std::vector<uint16_t> mv(renderW * renderH * 2, 0);
    for (uint32_t y = 0; y < renderH; ++y) {
        for (uint32_t x = 0; x < renderW; ++x) {
            const bool checker = ((x / 16) + (y / 16)) & 1;
            const bool highlight = (x >= renderW / 3 && x < renderW * 2 / 3 && y >= renderH / 3 && y < renderH * 2 / 3);
            const float r = highlight ? 4.0f : (checker ? 0.6f : 0.1f);
            const float g = highlight ? 3.5f : (checker ? 0.5f : 0.12f);
            const float b = highlight ? 2.5f : (checker ? 0.4f : 0.15f);
            const size_t i = (size_t(y) * renderW + x) * 4;
            color[i + 0] = FloatToHalf(r);
            color[i + 1] = FloatToHalf(g);
            color[i + 2] = FloatToHalf(b);
            color[i + 3] = FloatToHalf(1.0f);
        }
    }
    std::memcpy(upColor.mapped, color.data(), colorBytes);
    std::memcpy(upDepth.mapped, depth.data(), depthBytes);
    std::memcpy(upMv.mapped, mv.data(), mvBytes);

    arm::FfxmResourceDescription rColor = { arm::FFXM_RESOURCE_TYPE_TEXTURE2D, arm::FFXM_SURFACE_FORMAT_R16G16B16A16_FLOAT, renderW, renderH, 1, 1, arm::FFXM_RESOURCE_FLAGS_NONE, arm::FFXM_RESOURCE_USAGE_READ_ONLY };
    arm::FfxmResourceDescription rDepth = { arm::FFXM_RESOURCE_TYPE_TEXTURE2D, arm::FFXM_SURFACE_FORMAT_R32_FLOAT, renderW, renderH, 1, 1, arm::FFXM_RESOURCE_FLAGS_NONE, arm::FFXM_RESOURCE_USAGE_READ_ONLY };
    arm::FfxmResourceDescription rMv    = { arm::FFXM_RESOURCE_TYPE_TEXTURE2D, arm::FFXM_SURFACE_FORMAT_R16G16_FLOAT, renderW, renderH, 1, 1, arm::FFXM_RESOURCE_FLAGS_NONE, arm::FFXM_RESOURCE_USAGE_READ_ONLY };
    arm::FfxmResourceDescription rOut   = { arm::FFXM_RESOURCE_TYPE_TEXTURE2D, arm::FFXM_SURFACE_FORMAT_R16G16B16A16_FLOAT, displayW, displayH, 1, 1, arm::FFXM_RESOURCE_FLAGS_NONE, arm::FFXM_RESOURCE_USAGE_UAV };

    float peakSeen = 0.0f;
    for (int frame = 0; frame < totalFrames; ++frame) {
        VkCommandBufferBeginInfo begin = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        HARNESS_CHECK(s_pfnBeginCommandBuffer(cmdBuffer, &begin) == VK_SUCCESS);

        VkImageMemoryBarrier b[4] = {};
        for (int i = 0; i < 4; ++i) {
            b[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            b[i].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            b[i].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            b[i].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            b[i].subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        }
        b[0].image = colorImg.image; b[1].image = depthImg.image; b[2].image = mvImg.image;
        s_pfnCmdPipelineBarrier(cmdBuffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 3, b);

        auto copy = [&](VkBuffer src, VkImage dst, uint32_t w, uint32_t h) {
            VkBufferImageCopy r = {};
            r.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            r.imageExtent = { w, h, 1 };
            s_pfnCmdCopyBufferToImage(cmdBuffer, src, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
        };
        copy(upColor.buffer, colorImg.image, renderW, renderH);
        copy(upDepth.buffer, depthImg.image, renderW, renderH);
        copy(upMv.buffer, mvImg.image, renderW, renderH);

        for (int i = 0; i < 3; ++i) {
            b[i].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            b[i].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            b[i].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            b[i].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        }
        b[3].image = outImg.image;
        b[3].srcAccessMask = 0;
        b[3].dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        b[3].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b[3].newLayout = VK_IMAGE_LAYOUT_GENERAL;
        s_pfnCmdPipelineBarrier(cmdBuffer, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 4, b);

        arm::FfxmFsr3UpscalerDispatchDescription disp = {};
        disp.commandList = arm::ffxmGetCommandListVK(cmdBuffer);
        disp.renderSize = { renderW, renderH };
        disp.upscaleSize = { displayW, displayH };
        disp.jitterOffset = { -(Halton(frame + 1, 2) - 0.5f), -(Halton(frame + 1, 3) - 0.5f) };
        disp.motionVectorScale = { 1.0f, 1.0f };
        disp.cameraNear = 0.1f;
        disp.cameraFar = 200.0f;
        disp.cameraFovAngleVertical = 1.04719755f;
        disp.frameTimeDelta = 16.666f;
        disp.preExposure = 1.0f;
        disp.reset = (frame == 0);
        disp.color = arm::ffxmGetResourceVK(colorImg.image, rColor, nullptr, arm::FFXM_RESOURCE_STATE_COMPUTE_READ);
        disp.depth = arm::ffxmGetResourceVK(depthImg.image, rDepth, nullptr, arm::FFXM_RESOURCE_STATE_COMPUTE_READ);
        disp.motionVectors = arm::ffxmGetResourceVK(mvImg.image, rMv, nullptr, arm::FFXM_RESOURCE_STATE_COMPUTE_READ);
        disp.output = arm::ffxmGetResourceVK(outImg.image, rOut, nullptr, arm::FFXM_RESOURCE_STATE_UNORDERED_ACCESS);
        auto dMv = shared.dilatedMotionVectors.resourceDescription;
        auto dDp = shared.dilatedDepth.resourceDescription;
        auto dRd = shared.reconstructedPrevNearestDepth.resourceDescription;
        if (frame == 0) {
            dMv.flags = dDp.flags = dRd.flags = arm::FFXM_RESOURCE_FLAGS_UNDEFINED;
        }
        disp.dilatedMotionVectors = arm::ffxmGetResourceVK(dilMv.image, dMv, nullptr, arm::FFXM_RESOURCE_STATE_UNORDERED_ACCESS);
        disp.dilatedDepth = arm::ffxmGetResourceVK(dilDepth.image, dDp, nullptr, arm::FFXM_RESOURCE_STATE_UNORDERED_ACCESS);
        disp.reconstructedPrevNearestDepth = arm::ffxmGetResourceVK(reconDepth.image, dRd, nullptr, arm::FFXM_RESOURCE_STATE_UNORDERED_ACCESS);
        HARNESS_CHECK(arm::ffxmFsr3UpscalerContextDispatch(&context, &disp) == FFXM_OK);

        VkImageMemoryBarrier rb = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
        rb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        rb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        rb.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        rb.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        rb.image = outImg.image;
        rb.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        s_pfnCmdPipelineBarrier(cmdBuffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &rb);
        VkBufferImageCopy r = {};
        r.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        r.imageExtent = { displayW, displayH, 1 };
        s_pfnCmdCopyImageToBuffer(cmdBuffer, outImg.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rbOut.buffer, 1, &r);
        HARNESS_CHECK(s_pfnEndCommandBuffer(cmdBuffer) == VK_SUCCESS);

        VkSubmitInfo submit = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &cmdBuffer;
        HARNESS_CHECK(s_pfnQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE) == VK_SUCCESS);
        HARNESS_CHECK(s_pfnQueueWaitIdle(queue) == VK_SUCCESS);

        const uint16_t* px = static_cast<const uint16_t*>(rbOut.mapped);
        bool allFinite = true;
        float framePeak = 0.0f;
        for (size_t i = 0; i < displayW * displayH; ++i) {
            const float rf = HalfToFloat(px[i * 4 + 0]);
            const float gf = HalfToFloat(px[i * 4 + 1]);
            const float bf = HalfToFloat(px[i * 4 + 2]);
            if (!std::isfinite(rf) || !std::isfinite(gf) || !std::isfinite(bf)) {
                allFinite = false;
                break;
            }
            framePeak = std::max(framePeak, std::max(rf, std::max(gf, bf)));
        }
        HARNESS_CHECK(allFinite);
        HARNESS_CHECK(framePeak > 1.0f);
        peakSeen = std::max(peakSeen, framePeak);
    }
    std::cout << "HDR peak output luminance: " << std::fixed << std::setprecision(2) << peakSeen << " (all finite)" << std::endl;

    HARNESS_CHECK(arm::ffxmFsr3UpscalerContextDestroy(&context) == FFXM_OK);
    DestroyBuffer(device, &upColor); DestroyBuffer(device, &upDepth); DestroyBuffer(device, &upMv); DestroyBuffer(device, &rbOut);
    DestroyImage(device, &colorImg); DestroyImage(device, &depthImg); DestroyImage(device, &mvImg); DestroyImage(device, &outImg);
    DestroyImage(device, &dilDepth); DestroyImage(device, &dilMv); DestroyImage(device, &reconDepth);
}

void runDynamicResolutionChecks(VkDeviceContext& devContext, const VkPhysicalDeviceMemoryProperties& memProps,
                                VkQueue queue, VkCommandBuffer cmdBuffer)
{
    std::cout << "Checking dynamic resolution scaling (480x270 / 560x315 / 640x360 -> 1280x720)" << std::endl;
    const VkDevice device = devContext.vkDevice;
    const VkPhysicalDevice selectedGpu = devContext.vkPhysicalDevice;
    constexpr uint32_t maxRenderW = 640, maxRenderH = 360;
    constexpr uint32_t displayW = 1280, displayH = 720;
    const std::pair<uint32_t, uint32_t> sizes[] = { {480, 270}, {560, 315}, {640, 360}, {560, 315}, {480, 270} };

    std::vector<uint8_t> scratch(arm::ffxmGetScratchMemorySizeVK(selectedGpu, 1));
    arm::FfxmInterface iface = {};
    HARNESS_CHECK(arm::ffxmGetInterfaceVK(&iface, arm::ffxmGetDeviceVK(&devContext), scratch.data(), scratch.size(), 1) == FFXM_OK);

    arm::FfxmFsr3UpscalerContext context = {};
    arm::FfxmFsr3UpscalerContextDescription desc = {};
    desc.flags = arm::FFXM_FSR3UPSCALER_ENABLE_AUTO_EXPOSURE;
    desc.maxRenderSize = { maxRenderW, maxRenderH };
    desc.maxUpscaleSize = { displayW, displayH };
    desc.backendInterface = iface;
    desc.qualityMode = arm::FFXM_FSR3UPSCALER_QUALITY_MODE_BALANCED;
    const arm::FfxmErrorCode err = arm::ffxmFsr3UpscalerContextCreate(&context, &desc);
    HARNESS_CHECK(err == FFXM_OK);
    if (err != FFXM_OK) return;

    VkImageUsageFlags srvUsage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VkImageUsageFlags uavUsage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                 VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VulkanTestImage colorImg, depthImg, mvImg, outImg, dilDepth, dilMv, reconDepth;
    HARNESS_CHECK(CreateImage(device, memProps, maxRenderW, maxRenderH, VK_FORMAT_R8G8B8A8_UNORM, srvUsage, &colorImg));
    HARNESS_CHECK(CreateImage(device, memProps, maxRenderW, maxRenderH, VK_FORMAT_R32_SFLOAT, srvUsage, &depthImg));
    HARNESS_CHECK(CreateImage(device, memProps, maxRenderW, maxRenderH, VK_FORMAT_R16G16_SFLOAT, srvUsage, &mvImg));
    HARNESS_CHECK(CreateImage(device, memProps, displayW, displayH, VK_FORMAT_R8G8B8A8_UNORM, uavUsage, &outImg));

    arm::FfxmFsr3UpscalerSharedResourceDescriptions shared = {};
    HARNESS_CHECK(arm::ffxmFsr3UpscalerGetSharedResourceDescriptions(&context, &shared) == FFXM_OK);
    HARNESS_CHECK(CreateImage(device, memProps, maxRenderW, maxRenderH, VK_FORMAT_R32_SFLOAT, uavUsage, &dilDepth));
    HARNESS_CHECK(CreateImage(device, memProps, maxRenderW, maxRenderH, VK_FORMAT_R16G16_SFLOAT, uavUsage, &dilMv));
    HARNESS_CHECK(CreateImage(device, memProps, maxRenderW, maxRenderH, VK_FORMAT_R32_UINT, uavUsage, &reconDepth));

    const size_t colorBytes = maxRenderW * maxRenderH * 4;
    const size_t outBytes = displayW * displayH * 4;
    VulkanTestBuffer upColor, upDepth, upMv, rbOut;
    HARNESS_CHECK(CreateBuffer(device, memProps, colorBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &upColor));
    HARNESS_CHECK(CreateBuffer(device, memProps, maxRenderW * maxRenderH * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &upDepth));
    HARNESS_CHECK(CreateBuffer(device, memProps, maxRenderW * maxRenderH * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &upMv));
    HARNESS_CHECK(CreateBuffer(device, memProps, outBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &rbOut));

    std::vector<uint8_t> color(colorBytes);
    std::vector<float> depth(maxRenderW * maxRenderH, 0.5f);
    std::vector<uint16_t> mv(maxRenderW * maxRenderH * 2, 0);
    for (uint32_t y = 0; y < maxRenderH; ++y) {
        for (uint32_t x = 0; x < maxRenderW; ++x) {
            const bool c = ((x / 16) + (y / 16)) & 1;
            const size_t i = (size_t(y) * maxRenderW + x) * 4;
            color[i + 0] = c ? 210 : 40;
            color[i + 1] = c ? 180 : 60;
            color[i + 2] = c ? 140 : 95;
            color[i + 3] = 255;
        }
    }
    std::memcpy(upColor.mapped, color.data(), colorBytes);
    std::memcpy(upDepth.mapped, depth.data(), maxRenderW * maxRenderH * 4);
    std::memcpy(upMv.mapped, mv.data(), maxRenderW * maxRenderH * 4);

    arm::FfxmResourceDescription rColor = { arm::FFXM_RESOURCE_TYPE_TEXTURE2D, arm::FFXM_SURFACE_FORMAT_R8G8B8A8_UNORM, maxRenderW, maxRenderH, 1, 1, arm::FFXM_RESOURCE_FLAGS_NONE, arm::FFXM_RESOURCE_USAGE_READ_ONLY };
    arm::FfxmResourceDescription rDepth = { arm::FFXM_RESOURCE_TYPE_TEXTURE2D, arm::FFXM_SURFACE_FORMAT_R32_FLOAT, maxRenderW, maxRenderH, 1, 1, arm::FFXM_RESOURCE_FLAGS_NONE, arm::FFXM_RESOURCE_USAGE_READ_ONLY };
    arm::FfxmResourceDescription rMv    = { arm::FFXM_RESOURCE_TYPE_TEXTURE2D, arm::FFXM_SURFACE_FORMAT_R16G16_FLOAT, maxRenderW, maxRenderH, 1, 1, arm::FFXM_RESOURCE_FLAGS_NONE, arm::FFXM_RESOURCE_USAGE_READ_ONLY };
    arm::FfxmResourceDescription rOut   = { arm::FFXM_RESOURCE_TYPE_TEXTURE2D, arm::FFXM_SURFACE_FORMAT_R8G8B8A8_UNORM, displayW, displayH, 1, 1, arm::FFXM_RESOURCE_FLAGS_NONE, arm::FFXM_RESOURCE_USAGE_UAV };

    std::vector<uint8_t> prevOut(outBytes);
    for (int frame = 0; frame < 15; ++frame) {
        const auto [rw, rh] = sizes[(frame / 3) % 5];
        VkCommandBufferBeginInfo begin = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        HARNESS_CHECK(s_pfnBeginCommandBuffer(cmdBuffer, &begin) == VK_SUCCESS);

        VkImageMemoryBarrier b[4] = {};
        for (int i = 0; i < 4; ++i) {
            b[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            b[i].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            b[i].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            b[i].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            b[i].subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        }
        b[0].image = colorImg.image; b[1].image = depthImg.image; b[2].image = mvImg.image;
        s_pfnCmdPipelineBarrier(cmdBuffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 3, b);

        auto copy = [&](VkBuffer src, VkImage dst) {
            VkBufferImageCopy r = {};
            r.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            r.imageExtent = { maxRenderW, maxRenderH, 1 };
            s_pfnCmdCopyBufferToImage(cmdBuffer, src, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
        };
        copy(upColor.buffer, colorImg.image);
        copy(upDepth.buffer, depthImg.image);
        copy(upMv.buffer, mvImg.image);

        for (int i = 0; i < 3; ++i) {
            b[i].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            b[i].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            b[i].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            b[i].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        }
        b[3].image = outImg.image;
        b[3].srcAccessMask = 0;
        b[3].dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        b[3].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b[3].newLayout = VK_IMAGE_LAYOUT_GENERAL;
        s_pfnCmdPipelineBarrier(cmdBuffer, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 4, b);

        arm::FfxmFsr3UpscalerDispatchDescription disp = {};
        disp.commandList = arm::ffxmGetCommandListVK(cmdBuffer);
        disp.renderSize = { rw, rh };
        disp.upscaleSize = { displayW, displayH };
        disp.jitterOffset = { -(Halton(frame + 1, 2) - 0.5f), -(Halton(frame + 1, 3) - 0.5f) };
        disp.motionVectorScale = { 1.0f, 1.0f };
        disp.cameraNear = 0.1f;
        disp.cameraFar = 200.0f;
        disp.cameraFovAngleVertical = 1.04719755f;
        disp.frameTimeDelta = 16.666f;
        disp.preExposure = 1.0f;
        disp.reset = (frame == 0);
        disp.color = arm::ffxmGetResourceVK(colorImg.image, rColor, nullptr, arm::FFXM_RESOURCE_STATE_COMPUTE_READ);
        disp.depth = arm::ffxmGetResourceVK(depthImg.image, rDepth, nullptr, arm::FFXM_RESOURCE_STATE_COMPUTE_READ);
        disp.motionVectors = arm::ffxmGetResourceVK(mvImg.image, rMv, nullptr, arm::FFXM_RESOURCE_STATE_COMPUTE_READ);
        disp.output = arm::ffxmGetResourceVK(outImg.image, rOut, nullptr, arm::FFXM_RESOURCE_STATE_UNORDERED_ACCESS);
        auto dMv = shared.dilatedMotionVectors.resourceDescription;
        auto dDp = shared.dilatedDepth.resourceDescription;
        auto dRd = shared.reconstructedPrevNearestDepth.resourceDescription;
        if (frame == 0) dMv.flags = dDp.flags = dRd.flags = arm::FFXM_RESOURCE_FLAGS_UNDEFINED;
        disp.dilatedMotionVectors = arm::ffxmGetResourceVK(dilMv.image, dMv, nullptr, arm::FFXM_RESOURCE_STATE_UNORDERED_ACCESS);
        disp.dilatedDepth = arm::ffxmGetResourceVK(dilDepth.image, dDp, nullptr, arm::FFXM_RESOURCE_STATE_UNORDERED_ACCESS);
        disp.reconstructedPrevNearestDepth = arm::ffxmGetResourceVK(reconDepth.image, dRd, nullptr, arm::FFXM_RESOURCE_STATE_UNORDERED_ACCESS);
        HARNESS_CHECK(arm::ffxmFsr3UpscalerContextDispatch(&context, &disp) == FFXM_OK);

        VkImageMemoryBarrier rb = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
        rb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        rb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        rb.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        rb.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        rb.image = outImg.image;
        rb.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        s_pfnCmdPipelineBarrier(cmdBuffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &rb);
        VkBufferImageCopy r = {};
        r.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        r.imageExtent = { displayW, displayH, 1 };
        s_pfnCmdCopyImageToBuffer(cmdBuffer, outImg.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rbOut.buffer, 1, &r);
        HARNESS_CHECK(s_pfnEndCommandBuffer(cmdBuffer) == VK_SUCCESS);

        VkSubmitInfo submit = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &cmdBuffer;
        HARNESS_CHECK(s_pfnQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE) == VK_SUCCESS);
        HARNESS_CHECK(s_pfnQueueWaitIdle(queue) == VK_SUCCESS);

        const uint8_t* px = static_cast<const uint8_t*>(rbOut.mapped);
        bool visible = false;
        for (size_t i = 0; i < outBytes; i += 4) {
            if (px[i] || px[i + 1] || px[i + 2]) { visible = true; break; }
        }
        HARNESS_CHECK(visible);
        if (frame > 0) {
            double diff = 0.0;
            for (size_t i = 0; i < outBytes; ++i) {
                diff += std::abs(int(px[i]) - int(prevOut[i])) / 255.0;
            }
            const double meanDiff = diff / double(outBytes);
            HARNESS_CHECK(meanDiff < 0.20);
        }
        std::memcpy(prevOut.data(), px, outBytes);
    }

    HARNESS_CHECK(arm::ffxmFsr3UpscalerContextDestroy(&context) == FFXM_OK);
    DestroyBuffer(device, &upColor); DestroyBuffer(device, &upDepth); DestroyBuffer(device, &upMv); DestroyBuffer(device, &rbOut);
    DestroyImage(device, &colorImg); DestroyImage(device, &depthImg); DestroyImage(device, &mvImg); DestroyImage(device, &outImg);
    DestroyImage(device, &dilDepth); DestroyImage(device, &dilMv); DestroyImage(device, &reconDepth);
}

void runReactiveMaskChecks(VkDeviceContext& devContext, const VkPhysicalDeviceMemoryProperties& memProps,
                           VkQueue queue, VkCommandBuffer cmdBuffer)
{
    std::cout << "Checking autogen reactive mask generation + upscaler consumption" << std::endl;
    const VkDevice device = devContext.vkDevice;
    const VkPhysicalDevice selectedGpu = devContext.vkPhysicalDevice;
    constexpr uint32_t renderW = 320, renderH = 180;
    constexpr uint32_t displayW = 640, displayH = 360;

    std::vector<uint8_t> scratch(arm::ffxmGetScratchMemorySizeVK(selectedGpu, 1));
    arm::FfxmInterface iface = {};
    HARNESS_CHECK(arm::ffxmGetInterfaceVK(&iface, arm::ffxmGetDeviceVK(&devContext), scratch.data(), scratch.size(), 1) == FFXM_OK);

    arm::FfxmFsr3UpscalerContext context = {};
    arm::FfxmFsr3UpscalerContextDescription desc = {};
    desc.flags = arm::FFXM_FSR3UPSCALER_ENABLE_AUTO_EXPOSURE;
    desc.maxRenderSize = { renderW, renderH };
    desc.maxUpscaleSize = { displayW, displayH };
    desc.backendInterface = iface;
    desc.qualityMode = arm::FFXM_FSR3UPSCALER_QUALITY_MODE_QUALITY;
    const arm::FfxmErrorCode err = arm::ffxmFsr3UpscalerContextCreate(&context, &desc);
    HARNESS_CHECK(err == FFXM_OK);
    if (err != FFXM_OK) return;

    VkImageUsageFlags srvUsage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VkImageUsageFlags uavUsage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                 VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VulkanTestImage opaqueImg, preUpImg, reactiveImg, depthImg, mvImg, outImg, dilDepth, dilMv, reconDepth;
    HARNESS_CHECK(CreateImage(device, memProps, renderW, renderH, VK_FORMAT_R8G8B8A8_UNORM, srvUsage, &opaqueImg));
    HARNESS_CHECK(CreateImage(device, memProps, renderW, renderH, VK_FORMAT_R8G8B8A8_UNORM, srvUsage, &preUpImg));
    HARNESS_CHECK(CreateImage(device, memProps, renderW, renderH, VK_FORMAT_R8_UNORM, uavUsage, &reactiveImg));
    HARNESS_CHECK(CreateImage(device, memProps, renderW, renderH, VK_FORMAT_R32_SFLOAT, srvUsage, &depthImg));
    HARNESS_CHECK(CreateImage(device, memProps, renderW, renderH, VK_FORMAT_R16G16_SFLOAT, srvUsage, &mvImg));
    HARNESS_CHECK(CreateImage(device, memProps, displayW, displayH, VK_FORMAT_R8G8B8A8_UNORM, uavUsage, &outImg));

    arm::FfxmFsr3UpscalerSharedResourceDescriptions shared = {};
    HARNESS_CHECK(arm::ffxmFsr3UpscalerGetSharedResourceDescriptions(&context, &shared) == FFXM_OK);
    HARNESS_CHECK(CreateImage(device, memProps, renderW, renderH, VK_FORMAT_R32_SFLOAT, uavUsage, &dilDepth));
    HARNESS_CHECK(CreateImage(device, memProps, renderW, renderH, VK_FORMAT_R16G16_SFLOAT, uavUsage, &dilMv));
    HARNESS_CHECK(CreateImage(device, memProps, renderW, renderH, VK_FORMAT_R32_UINT, uavUsage, &reconDepth));

    const size_t colorBytes = renderW * renderH * 4;
    const size_t reactiveBytes = renderW * renderH;
    VulkanTestBuffer upOpaque, upPreUp, upDepth, upMv, rbReactive;
    HARNESS_CHECK(CreateBuffer(device, memProps, colorBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &upOpaque));
    HARNESS_CHECK(CreateBuffer(device, memProps, colorBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &upPreUp));
    HARNESS_CHECK(CreateBuffer(device, memProps, renderW * renderH * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &upDepth));
    HARNESS_CHECK(CreateBuffer(device, memProps, renderW * renderH * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &upMv));
    HARNESS_CHECK(CreateBuffer(device, memProps, reactiveBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &rbReactive));

    std::vector<uint8_t> opaque(colorBytes), preUp(colorBytes);
    std::vector<float> depth(renderW * renderH, 0.5f);
    std::vector<uint16_t> mv(renderW * renderH * 2, 0);
    for (uint32_t y = 0; y < renderH; ++y) {
        for (uint32_t x = 0; x < renderW; ++x) {
            const size_t i = (size_t(y) * renderW + x) * 4;
            opaque[i + 0] = 60; opaque[i + 1] = 60; opaque[i + 2] = 60; opaque[i + 3] = 255;
            if (x >= renderW / 2) {
                preUp[i + 0] = 255; preUp[i + 1] = 180; preUp[i + 2] = 40; preUp[i + 3] = 255;
            } else {
                preUp[i + 0] = 60; preUp[i + 1] = 60; preUp[i + 2] = 60; preUp[i + 3] = 255;
            }
        }
    }
    std::memcpy(upOpaque.mapped, opaque.data(), colorBytes);
    std::memcpy(upPreUp.mapped, preUp.data(), colorBytes);
    std::memcpy(upDepth.mapped, depth.data(), renderW * renderH * 4);
    std::memcpy(upMv.mapped, mv.data(), renderW * renderH * 4);

    VkCommandBufferBeginInfo begin = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    HARNESS_CHECK(s_pfnBeginCommandBuffer(cmdBuffer, &begin) == VK_SUCCESS);

    VkImageMemoryBarrier b[6] = {};
    for (int i = 0; i < 6; ++i) {
        b[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b[i].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b[i].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b[i].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b[i].subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    }
    b[0].image = opaqueImg.image; b[1].image = preUpImg.image; b[2].image = depthImg.image; b[3].image = mvImg.image;
    s_pfnCmdPipelineBarrier(cmdBuffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 4, b);

    auto copy = [&](VkBuffer src, VkImage dst) {
        VkBufferImageCopy r = {};
        r.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        r.imageExtent = { renderW, renderH, 1 };
        s_pfnCmdCopyBufferToImage(cmdBuffer, src, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
    };
    copy(upOpaque.buffer, opaqueImg.image);
    copy(upPreUp.buffer, preUpImg.image);
    copy(upDepth.buffer, depthImg.image);
    copy(upMv.buffer, mvImg.image);

    for (int i = 0; i < 4; ++i) {
        b[i].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b[i].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        b[i].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b[i].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
    b[4].image = reactiveImg.image; b[4].srcAccessMask = 0; b[4].dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT; b[4].newLayout = VK_IMAGE_LAYOUT_GENERAL;
    b[5].image = outImg.image;      b[5].srcAccessMask = 0; b[5].dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT; b[5].newLayout = VK_IMAGE_LAYOUT_GENERAL;
    s_pfnCmdPipelineBarrier(cmdBuffer, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 6, b);

    arm::FfxmResourceDescription rColor = { arm::FFXM_RESOURCE_TYPE_TEXTURE2D, arm::FFXM_SURFACE_FORMAT_R8G8B8A8_UNORM, renderW, renderH, 1, 1, arm::FFXM_RESOURCE_FLAGS_NONE, arm::FFXM_RESOURCE_USAGE_READ_ONLY };
    arm::FfxmResourceDescription rReact = { arm::FFXM_RESOURCE_TYPE_TEXTURE2D, arm::FFXM_SURFACE_FORMAT_R8_UNORM, renderW, renderH, 1, 1, arm::FFXM_RESOURCE_FLAGS_NONE, arm::FFXM_RESOURCE_USAGE_UAV };
    arm::FfxmResourceDescription rDepth = { arm::FFXM_RESOURCE_TYPE_TEXTURE2D, arm::FFXM_SURFACE_FORMAT_R32_FLOAT, renderW, renderH, 1, 1, arm::FFXM_RESOURCE_FLAGS_NONE, arm::FFXM_RESOURCE_USAGE_READ_ONLY };
    arm::FfxmResourceDescription rMv    = { arm::FFXM_RESOURCE_TYPE_TEXTURE2D, arm::FFXM_SURFACE_FORMAT_R16G16_FLOAT, renderW, renderH, 1, 1, arm::FFXM_RESOURCE_FLAGS_NONE, arm::FFXM_RESOURCE_USAGE_READ_ONLY };
    arm::FfxmResourceDescription rOut   = { arm::FFXM_RESOURCE_TYPE_TEXTURE2D, arm::FFXM_SURFACE_FORMAT_R8G8B8A8_UNORM, displayW, displayH, 1, 1, arm::FFXM_RESOURCE_FLAGS_NONE, arm::FFXM_RESOURCE_USAGE_UAV };

    arm::FfxmFsr3UpscalerGenerateReactiveDescription gen = {};
    gen.commandList = arm::ffxmGetCommandListVK(cmdBuffer);
    gen.colorOpaqueOnly = arm::ffxmGetResourceVK(opaqueImg.image, rColor, nullptr, arm::FFXM_RESOURCE_STATE_COMPUTE_READ);
    gen.colorPreUpscale = arm::ffxmGetResourceVK(preUpImg.image, rColor, nullptr, arm::FFXM_RESOURCE_STATE_COMPUTE_READ);
    gen.outReactive = arm::ffxmGetResourceVK(reactiveImg.image, rReact, nullptr, arm::FFXM_RESOURCE_STATE_UNORDERED_ACCESS);
    gen.renderSize = { renderW, renderH };
    gen.scale = 1.0f;
    gen.cutoffThreshold = 0.2f;
    gen.binaryValue = 0.9f;
    gen.flags = FFXM_FSR3UPSCALER_AUTOREACTIVEFLAGS_APPLY_TONEMAP | FFXM_FSR3UPSCALER_AUTOREACTIVEFLAGS_USE_COMPONENTS_MAX;
    HARNESS_CHECK(arm::ffxmFsr3UpscalerContextGenerateReactiveMask(&context, &gen) == FFXM_OK);

    // Readback reactive mask before consuming it in the upscaler dispatch
    VkImageMemoryBarrier rb = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    rb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    rb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    rb.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    rb.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    rb.image = reactiveImg.image;
    rb.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    s_pfnCmdPipelineBarrier(cmdBuffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &rb);
    VkBufferImageCopy r = {};
    r.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    r.imageExtent = { renderW, renderH, 1 };
    s_pfnCmdCopyImageToBuffer(cmdBuffer, reactiveImg.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rbReactive.buffer, 1, &r);

    rb.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    rb.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    rb.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    rb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    s_pfnCmdPipelineBarrier(cmdBuffer, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &rb);

    arm::FfxmFsr3UpscalerDispatchDescription disp = {};
    disp.commandList = gen.commandList;
    disp.renderSize = { renderW, renderH };
    disp.upscaleSize = { displayW, displayH };
    disp.motionVectorScale = { 1.0f, 1.0f };
    disp.cameraNear = 0.1f;
    disp.cameraFar = 200.0f;
    disp.cameraFovAngleVertical = 1.04719755f;
    disp.frameTimeDelta = 16.666f;
    disp.preExposure = 1.0f;
    disp.reset = true;
    disp.color = gen.colorPreUpscale;
    disp.reactive = arm::ffxmGetResourceVK(reactiveImg.image, rReact, nullptr, arm::FFXM_RESOURCE_STATE_COMPUTE_READ);
    disp.depth = arm::ffxmGetResourceVK(depthImg.image, rDepth, nullptr, arm::FFXM_RESOURCE_STATE_COMPUTE_READ);
    disp.motionVectors = arm::ffxmGetResourceVK(mvImg.image, rMv, nullptr, arm::FFXM_RESOURCE_STATE_COMPUTE_READ);
    disp.output = arm::ffxmGetResourceVK(outImg.image, rOut, nullptr, arm::FFXM_RESOURCE_STATE_UNORDERED_ACCESS);
    auto dMv = shared.dilatedMotionVectors.resourceDescription; dMv.flags = arm::FFXM_RESOURCE_FLAGS_UNDEFINED;
    auto dDp = shared.dilatedDepth.resourceDescription;         dDp.flags = arm::FFXM_RESOURCE_FLAGS_UNDEFINED;
    auto dRd = shared.reconstructedPrevNearestDepth.resourceDescription; dRd.flags = arm::FFXM_RESOURCE_FLAGS_UNDEFINED;
    disp.dilatedMotionVectors = arm::ffxmGetResourceVK(dilMv.image, dMv, nullptr, arm::FFXM_RESOURCE_STATE_UNORDERED_ACCESS);
    disp.dilatedDepth = arm::ffxmGetResourceVK(dilDepth.image, dDp, nullptr, arm::FFXM_RESOURCE_STATE_UNORDERED_ACCESS);
    disp.reconstructedPrevNearestDepth = arm::ffxmGetResourceVK(reconDepth.image, dRd, nullptr, arm::FFXM_RESOURCE_STATE_UNORDERED_ACCESS);
    HARNESS_CHECK(arm::ffxmFsr3UpscalerContextDispatch(&context, &disp) == FFXM_OK);

    HARNESS_CHECK(s_pfnEndCommandBuffer(cmdBuffer) == VK_SUCCESS);
    VkSubmitInfo submit = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &cmdBuffer;
    HARNESS_CHECK(s_pfnQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE) == VK_SUCCESS);
    HARNESS_CHECK(s_pfnQueueWaitIdle(queue) == VK_SUCCESS);

    const uint8_t* mask = static_cast<const uint8_t*>(rbReactive.mapped);
    double sumLeft = 0.0, sumRight = 0.0;
    size_t nLeft = 0, nRight = 0;
    for (uint32_t y = 0; y < renderH; ++y) {
        for (uint32_t x = 0; x < renderW; ++x) {
            const double v = double(mask[size_t(y) * renderW + x]) / 255.0;
            if (x < renderW / 2 - 4) { sumLeft += v; ++nLeft; }
            else if (x >= renderW / 2 + 4) { sumRight += v; ++nRight; }
        }
    }
    const double meanLeft = sumLeft / double(nLeft);
    const double meanRight = sumRight / double(nRight);
    std::cout << "Reactive mask mean: unchanged=" << std::fixed << std::setprecision(4) << meanLeft
              << ", translucent=" << meanRight << std::endl;
    // Tonemapped max-component delta: |1.0/(1+1.0) - 0.235/(1+0.235)| ~= 0.3098
    HARNESS_CHECK(meanLeft < 0.005);
    HARNESS_CHECK(meanRight > 0.29 && meanRight < 0.33);

    HARNESS_CHECK(arm::ffxmFsr3UpscalerContextDestroy(&context) == FFXM_OK);
    DestroyBuffer(device, &upOpaque); DestroyBuffer(device, &upPreUp); DestroyBuffer(device, &upDepth);
    DestroyBuffer(device, &upMv); DestroyBuffer(device, &rbReactive);
    DestroyImage(device, &opaqueImg); DestroyImage(device, &preUpImg); DestroyImage(device, &reactiveImg);
    DestroyImage(device, &depthImg); DestroyImage(device, &mvImg); DestroyImage(device, &outImg);
    DestroyImage(device, &dilDepth); DestroyImage(device, &dilMv); DestroyImage(device, &reconDepth);
}

void runMultiFrameGenerationChecks(VkDeviceContext& devContext, const VkPhysicalDeviceMemoryProperties& memProps,
                                   VkQueue queue, VkCommandBuffer cmdBuffer)
{
    using namespace arm;
    const VkDevice device = devContext.vkDevice;
    const VkPhysicalDevice selectedGpu = devContext.vkPhysicalDevice;
    const VkImageUsageFlags uavUsage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                       VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    constexpr uint32_t side = 64;
    VulkanTestBuffer readbackOutput;
    const bool ok = CreateBuffer(device, memProps, static_cast<VkDeviceSize>(side) * side * 8,
        VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &readbackOutput);
    HARNESS_CHECK(ok);
    if (!ok) return;

    auto clearImage = reinterpret_cast<PFN_vkCmdClearColorImage>(s_pfnRealGetDeviceProcAddr(device, "vkCmdClearColorImage"));
    HARNESS_CHECK(clearImage != nullptr);
    const VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

    for (unsigned compactOut = 0; compactOut < 2; ++compactOut) {
        const bool isRgba8 = (compactOut != 0);
        for (uint32_t mult : {3u, 4u}) {
            std::cout << "Checking " << mult << "x MFG on GPU (" << (isRgba8 ? "RGBA8" : "RGBA16F") << " output)" << std::endl;
            std::vector<uint8_t> memory(ffxmGetScratchMemorySizeVK(selectedGpu, 2));
            FfxmInterface fg = {};
            HARNESS_CHECK(ffxmGetInterfaceVK(&fg, ffxmGetDeviceVK(&devContext), memory.data(), memory.size(), 2) == FFXM_OK);
            auto flow = std::make_unique<FfxmOpticalflowContext>();
            auto interp = std::make_unique<FfxmFrameInterpolationContext>();
            FfxmOpticalflowContextDescription ofDesc = {0, {side, side}, fg};
            FfxmFrameInterpolationContextDescription fiDesc = {0, {side, side}, fg};
            if (isRgba8) fiDesc.flags |= FFXM_FRAMEINTERPOLATION_ENABLE_RGBA8_OUTPUT;
            HARNESS_CHECK(ffxmOpticalflowContextCreate(flow.get(), &ofDesc) == FFXM_OK);
            HARNESS_CHECK(ffxmFrameInterpolationContextCreate(interp.get(), &fiDesc) == FFXM_OK);

            enum Target { Color, Depth, Motion, PackedDepth, Flow, Result, Count };
            VulkanTestImage images[Count] = {};
            FfxmResource resources[Count] = {};
            auto make = [&](Target id, uint32_t sz, VkFormat fmt, FfxmSurfaceFormat sfmt) {
                HARNESS_CHECK(CreateImage(device, memProps, sz, sz, fmt, uavUsage, &images[id]));
                FfxmResourceDescription d = {FFXM_RESOURCE_TYPE_TEXTURE2D, sfmt, sz, sz, 1, 1,
                                             FFXM_RESOURCE_FLAGS_NONE, FFXM_RESOURCE_USAGE_UAV};
                resources[id] = ffxmGetResourceVK(images[id].image, d, nullptr, FFXM_RESOURCE_STATE_UNORDERED_ACCESS);
            };
            make(Color, side, VK_FORMAT_R16G16B16A16_SFLOAT, FFXM_SURFACE_FORMAT_R16G16B16A16_FLOAT);
            make(Depth, side/2, VK_FORMAT_R32_SFLOAT, FFXM_SURFACE_FORMAT_R32_FLOAT);
            make(Motion, side/2, VK_FORMAT_R16G16_SFLOAT, FFXM_SURFACE_FORMAT_R16G16_FLOAT);
            make(PackedDepth, side/2, VK_FORMAT_R32_UINT, FFXM_SURFACE_FORMAT_R32_UINT);
            make(Flow, side/4, VK_FORMAT_R16G16_SFLOAT, FFXM_SURFACE_FORMAT_R16G16_FLOAT);
            if (isRgba8) make(Result, side, VK_FORMAT_R8G8B8A8_UNORM, FFXM_SURFACE_FORMAT_R8G8B8A8_UNORM);
            else         make(Result, side, VK_FORMAT_R16G16B16A16_SFLOAT, FFXM_SURFACE_FORMAT_R16G16B16A16_FLOAT);

            auto runStep = [&](float colorVal, float t, bool reset, bool skipHistory, bool runOf) -> float {
                VkCommandBufferBeginInfo begin = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
                HARNESS_CHECK(s_pfnBeginCommandBuffer(cmdBuffer, &begin) == VK_SUCCESS);
                auto barrier = [&](Target id, VkImageLayout oldL, VkImageLayout newL, VkAccessFlags src, VkAccessFlags dst) {
                    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
                    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    b.image = images[id].image;
                    b.subresourceRange = range;
                    b.oldLayout = oldL; b.newLayout = newL;
                    b.srcAccessMask = src; b.dstAccessMask = dst;
                    s_pfnCmdPipelineBarrier(cmdBuffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
                };
                const VkImageLayout baseL = (reset) ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL;
                for (Target id : {Color, Depth, Motion, PackedDepth}) {
                    barrier(id, baseL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
                }
                VkClearColorValue c = {};
                c.float32[0] = colorVal; c.float32[1] = colorVal; c.float32[2] = colorVal; c.float32[3] = 1.0f;
                clearImage(cmdBuffer, images[Color].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &c, 1, &range);
                VkClearColorValue dc = {}; dc.float32[0] = 0.5f;
                clearImage(cmdBuffer, images[Depth].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &dc, 1, &range);
                VkClearColorValue zc = {};
                clearImage(cmdBuffer, images[Motion].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zc, 1, &range);
                VkClearColorValue pc = {}; pc.uint32[0] = 0x3F000000u; // 0.5f
                clearImage(cmdBuffer, images[PackedDepth].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &pc, 1, &range);
                for (Target id : {Color, Depth, Motion, PackedDepth}) {
                    barrier(id, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
                }
                if (reset) {
                    barrier(Flow, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0, VK_ACCESS_SHADER_WRITE_BIT);
                    barrier(Result, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0, VK_ACCESS_SHADER_WRITE_BIT);
                }
                if (runOf) {
                    FfxmOpticalflowDispatchDescription of = {};
                    of.commandList = ffxmGetCommandListVK(cmdBuffer);
                    of.color = resources[Color];
                    of.opticalFlowVector = resources[Flow];
                    of.reset = reset;
                    HARNESS_CHECK(ffxmOpticalflowContextDispatch(flow.get(), &of) == FFXM_OK);
                }
                FfxmFrameInterpolationDispatchDescription fi = {};
                fi.commandList = ffxmGetCommandListVK(cmdBuffer);
                fi.currentBackBuffer = resources[Color];
                fi.currentInterpolatedOutput = resources[Result];
                fi.opticalFlowVector = resources[Flow];
                fi.dilatedDepth = resources[Depth];
                fi.dilatedMotionVectors = resources[Motion];
                fi.reconstructedPrevNearestDepth = resources[PackedDepth];
                fi.interpolationTime = t;
                fi.reset = reset;
                fi.skipHistoryUpdate = skipHistory;
                HARNESS_CHECK(ffxmFrameInterpolationContextDispatch(interp.get(), &fi) == FFXM_OK);

                barrier(Result, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
                VkBufferImageCopy r = {};
                r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                r.imageExtent = {side, side, 1};
                s_pfnCmdCopyImageToBuffer(cmdBuffer, images[Result].image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                          readbackOutput.buffer, 1, &r);
                barrier(Result, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                        VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
                HARNESS_CHECK(s_pfnEndCommandBuffer(cmdBuffer) == VK_SUCCESS);
                VkSubmitInfo submit = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
                submit.commandBufferCount = 1;
                submit.pCommandBuffers = &cmdBuffer;
                HARNESS_CHECK(s_pfnQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE) == VK_SUCCESS);
                HARNESS_CHECK(s_pfnQueueWaitIdle(queue) == VK_SUCCESS);

                // Verify every single pixel matches uniformly
                float center = 0.0f;
                if (isRgba8) {
                    const auto* px = static_cast<const uint8_t*>(readbackOutput.mapped);
                    center = float(px[0]) / 255.0f;
                    bool uniform = true;
                    for (uint32_t i = 0; i < side * side; ++i) uniform &= (px[i * 4] == px[0]);
                    HARNESS_CHECK(uniform);
                } else {
                    const auto* px = static_cast<const uint16_t*>(readbackOutput.mapped);
                    center = HalfToFloat(px[0]);
                    bool uniform = true;
                    for (uint32_t i = 0; i < side * side; ++i) uniform &= (px[i * 4] == px[0]);
                    HARNESS_CHECK(uniform);
                }
                return center;
            };

            const float tol = isRgba8 ? 0.01f : 0.002f;
            // Edge case: skipHistoryUpdate on reset still passes through current color cleanly.
            float vResetSkip = runStep(0.0f, 0.5f, true, true, true);
            HARNESS_CHECK(std::fabs(vResetSkip - 0.0f) < tol);
            // Frame 0: commit history = 0.0
            float v0 = runStep(0.0f, 0.5f, true, false, true);
            HARNESS_CHECK(std::fabs(v0 - 0.0f) < tol);

            // Frame 1 (prev=0.0, curr=1.0): run N-1 sub-frames with OpticalFlow dispatched only once!
            for (uint32_t k = 1; k < mult; ++k) {
                const float t = static_cast<float>(k) / static_cast<float>(mult);
                const bool skip = (k < mult - 1u);
                const float val = runStep(1.0f, t, false, skip, k == 1u);
                if (std::fabs(val - t) >= tol) {
                    std::cerr << mult << "x MFG mismatch k=" << k << " t=" << t << " got=" << val << std::endl;
                }
                HARNESS_CHECK(std::fabs(val - t) < tol);
            }

            // Frame 2 (prev must still be 1.0, curr=0.0): prove history committed cleanly on final sub-frame!
            const float vRev = runStep(0.0f, 0.25f, false, true, true);
            HARNESS_CHECK(std::fabs(vRev - 0.75f) < tol);
            const float vRevFinal = runStep(0.0f, 0.75f, false, false, false);
            HARNESS_CHECK(std::fabs(vRevFinal - 0.25f) < tol);

            HARNESS_CHECK(ffxmFrameInterpolationContextDestroy(interp.get()) == FFXM_OK);
            HARNESS_CHECK(ffxmOpticalflowContextDestroy(flow.get()) == FFXM_OK);
            for (auto& img : images) DestroyImage(device, &img);
        }
    }
    DestroyBuffer(device, &readbackOutput);
}

void runMultiFrameGenStressChecks(VkDeviceContext& devContext, const VkPhysicalDeviceMemoryProperties& memProps,
                                  VkQueue queue, VkCommandBuffer cmdBuffer)
{
    using namespace arm;
    const VkDevice device = devContext.vkDevice;
    const VkPhysicalDevice selectedGpu = devContext.vkPhysicalDevice;
    const VkImageUsageFlags uavUsage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                       VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;

    constexpr uint32_t width = 640;
    constexpr uint32_t height = 360;
    constexpr uint32_t mvW = width / 2;
    constexpr uint32_t mvH = height / 2;
    constexpr uint32_t flowW = (width + 3) / 4;
    constexpr uint32_t flowH = (height + 3) / 4;
    constexpr int sourceFrames = 60;
    constexpr int resetFrame = 30;

    const size_t colorBytes = size_t(width) * height * 8; // RGBA16F
    const size_t mvBytes = size_t(mvW) * mvH * 4;         // RG16F
    const size_t depthBytes = size_t(mvW) * mvH * 4;      // R32F / R32U

    VulkanTestBuffer upColor, upMv, upDepth, upPacked, rbOut;
    HARNESS_CHECK(CreateBuffer(device, memProps, colorBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &upColor));
    HARNESS_CHECK(CreateBuffer(device, memProps, mvBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &upMv));
    HARNESS_CHECK(CreateBuffer(device, memProps, depthBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &upDepth));
    HARNESS_CHECK(CreateBuffer(device, memProps, depthBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &upPacked));
    HARNESS_CHECK(CreateBuffer(device, memProps, colorBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &rbOut));

    std::vector<uint16_t> colorBuf(size_t(width) * height * 4);
    std::vector<uint16_t> prevColorBuf(size_t(width) * height * 4);
    std::vector<uint16_t> mvBuf(size_t(mvW) * mvH * 2);
    std::vector<float> depthBuf(size_t(mvW) * mvH);
    std::vector<uint32_t> packedBuf(size_t(mvW) * mvH);

    for (uint32_t mult : {2u, 3u, 4u}) {
        std::cout << "\n--- MFG Stress Test: " << mult << "x (" << width << "x" << height
                  << " RGBA16F, " << sourceFrames << " source frames, cut at frame " << resetFrame << ") ---" << std::endl;

        std::vector<uint8_t> memory(ffxmGetScratchMemorySizeVK(selectedGpu, 2));
        FfxmInterface fg = {};
        HARNESS_CHECK(ffxmGetInterfaceVK(&fg, ffxmGetDeviceVK(&devContext), memory.data(), memory.size(), 2) == FFXM_OK);
        auto flow = std::make_unique<FfxmOpticalflowContext>();
        auto interp = std::make_unique<FfxmFrameInterpolationContext>();
        FfxmOpticalflowContextDescription ofDesc = {0, {width, height}, fg};
        FfxmFrameInterpolationContextDescription fiDesc = {0, {width, height}, fg};
        HARNESS_CHECK(ffxmOpticalflowContextCreate(flow.get(), &ofDesc) == FFXM_OK);
        HARNESS_CHECK(ffxmFrameInterpolationContextCreate(interp.get(), &fiDesc) == FFXM_OK);

        enum Target { Color, Depth, Motion, PackedDepth, Flow, Result, Scd, Count };
        VulkanTestImage images[Count] = {};
        FfxmResource resources[Count] = {};
        auto make = [&](Target id, uint32_t w, uint32_t h, VkFormat fmt, FfxmSurfaceFormat sfmt) {
            HARNESS_CHECK(CreateImage(device, memProps, w, h, fmt, uavUsage, &images[id]));
            FfxmResourceDescription d = {FFXM_RESOURCE_TYPE_TEXTURE2D, sfmt, w, h, 1, 1,
                                         FFXM_RESOURCE_FLAGS_NONE, FFXM_RESOURCE_USAGE_UAV};
            resources[id] = ffxmGetResourceVK(images[id].image, d, nullptr, FFXM_RESOURCE_STATE_UNORDERED_ACCESS);
        };
        make(Color, width, height, VK_FORMAT_R16G16B16A16_SFLOAT, FFXM_SURFACE_FORMAT_R16G16B16A16_FLOAT);
        make(Depth, mvW, mvH, VK_FORMAT_R32_SFLOAT, FFXM_SURFACE_FORMAT_R32_FLOAT);
        make(Motion, mvW, mvH, VK_FORMAT_R16G16_SFLOAT, FFXM_SURFACE_FORMAT_R16G16_FLOAT);
        make(PackedDepth, mvW, mvH, VK_FORMAT_R32_UINT, FFXM_SURFACE_FORMAT_R32_UINT);
        make(Flow, flowW, flowH, VK_FORMAT_R16G16_SFLOAT, FFXM_SURFACE_FORMAT_R16G16_FLOAT);
        make(Result, width, height, VK_FORMAT_R16G16B16A16_SFLOAT, FFXM_SURFACE_FORMAT_R16G16B16A16_FLOAT);
        make(Scd, 1, 1, VK_FORMAT_R32_UINT, FFXM_SURFACE_FORMAT_R32_UINT);

        const VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        uint64_t generatedFrames = 0;
        uint64_t nanCount = 0;
        double maxFrameDelta = 0.0;
        uint64_t monotonicPass = 0, monotonicTotal = 0;

        for (int frame = 0; frame < sourceFrames; ++frame) {
            const bool isCut = (frame == 0 || frame == resetFrame);
            const float scrollX = (frame >= resetFrame ? float(frame - resetFrame) * 6.0f + 180.0f : float(frame) * 6.0f);
            const float mvUvX = isCut ? 0.0f : (-6.0f / float(width));

            // Render textured checkerboard + moving bright foreground box (creates real disocclusions)
            const int boxX = int((frame * 5) % (width - 96));
            const int boxY = int(height / 2 - 48);
            for (uint32_t y = 0; y < height; ++y) {
                for (uint32_t x = 0; x < width; ++x) {
                    const bool inBox = (int(x) >= boxX && int(x) < boxX + 96 && int(y) >= boxY && int(y) < boxY + 96);
                    float r, g, b;
                    if (inBox) {
                        r = 0.95f; g = 0.35f; b = 0.15f;
                    } else {
                        const bool c = (((int(x + scrollX) / 24) + (int(y) / 24)) & 1) != 0;
                        r = c ? 0.72f : 0.16f;
                        g = c ? 0.76f : 0.22f;
                        b = c ? 0.82f : 0.30f;
                    }
                    const size_t i = (size_t(y) * width + x) * 4;
                    colorBuf[i + 0] = FloatToHalf(r);
                    colorBuf[i + 1] = FloatToHalf(g);
                    colorBuf[i + 2] = FloatToHalf(b);
                    colorBuf[i + 3] = FloatToHalf(1.0f);
                }
            }
            for (uint32_t y = 0; y < mvH; ++y) {
                for (uint32_t x = 0; x < mvW; ++x) {
                    const int fx = int(x * 2), fy = int(y * 2);
                    const bool inBox = (fx >= boxX && fx < boxX + 96 && fy >= boxY && fy < boxY + 96);
                    const float d = inBox ? 0.25f : 0.75f;
                    const size_t idx = size_t(y) * mvW + x;
                    depthBuf[idx] = d;
                    std::memcpy(&packedBuf[idx], &d, sizeof(uint32_t));
                    mvBuf[idx * 2 + 0] = FloatToHalf(inBox && !isCut ? (-5.0f / float(width)) : mvUvX);
                    mvBuf[idx * 2 + 1] = FloatToHalf(0.0f);
                }
            }

            std::memcpy(upColor.mapped, colorBuf.data(), colorBytes);
            std::memcpy(upMv.mapped, mvBuf.data(), mvBytes);
            std::memcpy(upDepth.mapped, depthBuf.data(), depthBytes);
            std::memcpy(upPacked.mapped, packedBuf.data(), depthBytes);

            double prevDiffFromPrev = -1.0;
            for (uint32_t k = 1; k < mult; ++k) {
                const float t = static_cast<float>(k) / static_cast<float>(mult);
                const bool skipHistory = (k < mult - 1u);
                const bool runOf = (k == 1u);

                VkCommandBufferBeginInfo begin = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
                HARNESS_CHECK(s_pfnBeginCommandBuffer(cmdBuffer, &begin) == VK_SUCCESS);

                auto barrier = [&](Target id, VkImageLayout oldL, VkImageLayout newL, VkAccessFlags src, VkAccessFlags dst) {
                    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
                    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    b.image = images[id].image;
                    b.subresourceRange = range;
                    b.oldLayout = oldL; b.newLayout = newL;
                    b.srcAccessMask = src; b.dstAccessMask = dst;
                    s_pfnCmdPipelineBarrier(cmdBuffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
                };

                if (k == 1u) {
                    const VkImageLayout oldL = (frame == 0) ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL;
                    for (Target id : {Color, Depth, Motion, PackedDepth}) {
                        barrier(id, oldL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
                    }
                    auto copy = [&](VkBuffer src, Target id, uint32_t w, uint32_t h) {
                        VkBufferImageCopy r = {};
                        r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                        r.imageExtent = {w, h, 1};
                        s_pfnCmdCopyBufferToImage(cmdBuffer, src, images[id].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
                    };
                    copy(upColor.buffer, Color, width, height);
                    copy(upMv.buffer, Motion, mvW, mvH);
                    copy(upDepth.buffer, Depth, mvW, mvH);
                    copy(upPacked.buffer, PackedDepth, mvW, mvH);
                    for (Target id : {Color, Depth, Motion, PackedDepth}) {
                        barrier(id, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
                    }
                    if (frame == 0) {
                        for (Target id : {Flow, Result, Scd}) {
                            barrier(id, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0, VK_ACCESS_SHADER_WRITE_BIT);
                        }
                    }
                }

                if (runOf) {
                    FfxmOpticalflowDispatchDescription of = {};
                    of.commandList = ffxmGetCommandListVK(cmdBuffer);
                    of.color = resources[Color];
                    of.opticalFlowVector = resources[Flow];
                    of.opticalFlowSCD = resources[Scd];
                    of.reset = isCut;
                    HARNESS_CHECK(ffxmOpticalflowContextDispatch(flow.get(), &of) == FFXM_OK);
                }

                FfxmFrameInterpolationDispatchDescription fi = {};
                fi.commandList = ffxmGetCommandListVK(cmdBuffer);
                fi.currentBackBuffer = resources[Color];
                fi.currentInterpolatedOutput = resources[Result];
                fi.opticalFlowVector = resources[Flow];
                fi.dilatedDepth = resources[Depth];
                fi.dilatedMotionVectors = resources[Motion];
                fi.reconstructedPrevNearestDepth = resources[PackedDepth];
                fi.sceneChangeDetection = resources[Scd];
                fi.interpolationTime = t;
                fi.reset = isCut;
                fi.skipHistoryUpdate = skipHistory;
                fi.cameraNear = 0.1f;
                fi.cameraFar = 200.0f;
                HARNESS_CHECK(ffxmFrameInterpolationContextDispatch(interp.get(), &fi) == FFXM_OK);

                barrier(Result, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
                VkBufferImageCopy r = {};
                r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                r.imageExtent = {width, height, 1};
                s_pfnCmdCopyImageToBuffer(cmdBuffer, images[Result].image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                          rbOut.buffer, 1, &r);
                barrier(Result, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                        VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);

                HARNESS_CHECK(s_pfnEndCommandBuffer(cmdBuffer) == VK_SUCCESS);
                VkSubmitInfo submit = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
                submit.commandBufferCount = 1;
                submit.pCommandBuffers = &cmdBuffer;
                HARNESS_CHECK(s_pfnQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE) == VK_SUCCESS);
                HARNESS_CHECK(s_pfnQueueWaitIdle(queue) == VK_SUCCESS);

                const uint16_t* px = static_cast<const uint16_t*>(rbOut.mapped);
                bool visible = false;
                double diffFromPrev = 0.0;
                double diffFromCurr = 0.0;
                for (size_t i = 0; i < size_t(width) * height; ++i) {
                    const float rf = HalfToFloat(px[i * 4 + 0]);
                    const float gf = HalfToFloat(px[i * 4 + 1]);
                    const float bf = HalfToFloat(px[i * 4 + 2]);
                    if (!std::isfinite(rf) || !std::isfinite(gf) || !std::isfinite(bf)) {
                        ++nanCount;
                        continue;
                    }
                    if (rf > 0.01f || gf > 0.01f || bf > 0.01f) visible = true;
                    if (!isCut) {
                        const float pr = HalfToFloat(prevColorBuf[i * 4 + 0]);
                        const float cr = HalfToFloat(colorBuf[i * 4 + 0]);
                        diffFromPrev += std::fabs(rf - pr);
                        diffFromCurr += std::fabs(rf - cr);
                    }
                }
                HARNESS_CHECK(visible);
                ++generatedFrames;

                if (!isCut) {
                    const double meanPrev = diffFromPrev / double(size_t(width) * height);
                    const double meanCurr = diffFromCurr / double(size_t(width) * height);
                    maxFrameDelta = std::max(maxFrameDelta, std::min(meanPrev, meanCurr));
                    if (prevDiffFromPrev >= 0.0) {
                        ++monotonicTotal;
                        if (meanPrev > prevDiffFromPrev - 1e-4) ++monotonicPass;
                    }
                    prevDiffFromPrev = meanPrev;
                }
            }
            prevColorBuf = colorBuf;
        }

        const double monoRate = monotonicTotal ? (double(monotonicPass) / double(monotonicTotal)) * 100.0 : 100.0;
        std::cout << "  " << mult << "x RESULT: " << generatedFrames << " generated frames, "
                  << nanCount << " non-finite pixels, maxMinDelta=" << std::fixed << std::setprecision(4) << maxFrameDelta
                  << ", monotonic=" << std::setprecision(1) << monoRate << "%" << std::endl;
        HARNESS_CHECK(nanCount == 0);
        HARNESS_CHECK(generatedFrames == uint64_t(sourceFrames) * (mult - 1u));
        HARNESS_CHECK(maxFrameDelta < 0.35);
        HARNESS_CHECK(monoRate >= 98.0);

        HARNESS_CHECK(ffxmFrameInterpolationContextDestroy(interp.get()) == FFXM_OK);
        HARNESS_CHECK(ffxmOpticalflowContextDestroy(flow.get()) == FFXM_OK);
        for (auto& img : images) DestroyImage(device, &img);
    }

    DestroyBuffer(device, &upColor); DestroyBuffer(device, &upMv);
    DestroyBuffer(device, &upDepth); DestroyBuffer(device, &upPacked); DestroyBuffer(device, &rbOut);
}

void runFrameInterpolationBenchmark(VkDeviceContext& devContext, const VkPhysicalDeviceMemoryProperties& memProps,
                                    VkQueue queue, VkCommandBuffer cmdBuffer)
{
    using namespace arm;
    const VkDevice device = devContext.vkDevice;
    const VkPhysicalDevice selectedGpu = devContext.vkPhysicalDevice;
    const VkImageUsageFlags uavUsage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                       VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;

    auto pfnCreateQueryPool = reinterpret_cast<PFN_vkCreateQueryPool>(s_pfnRealGetDeviceProcAddr(device, "vkCreateQueryPool"));
    auto pfnDestroyQueryPool = reinterpret_cast<PFN_vkDestroyQueryPool>(s_pfnRealGetDeviceProcAddr(device, "vkDestroyQueryPool"));
    auto pfnCmdResetQueryPool = reinterpret_cast<PFN_vkCmdResetQueryPool>(s_pfnRealGetDeviceProcAddr(device, "vkCmdResetQueryPool"));
    auto pfnCmdWriteTimestamp = reinterpret_cast<PFN_vkCmdWriteTimestamp>(s_pfnRealGetDeviceProcAddr(device, "vkCmdWriteTimestamp"));
    auto pfnGetQueryPoolResults = reinterpret_cast<PFN_vkGetQueryPoolResults>(s_pfnRealGetDeviceProcAddr(device, "vkGetQueryPoolResults"));
    auto pfnResetCommandBuffer = reinterpret_cast<PFN_vkResetCommandBuffer>(s_pfnRealGetDeviceProcAddr(device, "vkResetCommandBuffer"));
    auto clearImage = reinterpret_cast<PFN_vkCmdClearColorImage>(s_pfnRealGetDeviceProcAddr(device, "vkCmdClearColorImage"));
    HARNESS_CHECK(pfnCreateQueryPool && pfnDestroyQueryPool && pfnCmdResetQueryPool &&
                  pfnCmdWriteTimestamp && pfnGetQueryPoolResults && pfnResetCommandBuffer && clearImage);

    VkPhysicalDeviceProperties props = {};
    s_pfnGetPhysicalDeviceProperties(selectedGpu, &props);
    const double nsPerTick = static_cast<double>(props.limits.timestampPeriod);

    constexpr uint32_t width = 1920;
    constexpr uint32_t height = 1080;
    constexpr uint32_t mvW = 1129; // balanced render res (match POCO F6 sweep)
    constexpr uint32_t mvH = 635;
    constexpr uint32_t flowW = (width + 3) / 4;
    constexpr uint32_t flowH = (height + 3) / 4;
    constexpr int warmupFrames = 100;
    constexpr int measureFrames = 400;

    VkQueryPoolCreateInfo qpInfo = {};
    qpInfo.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
    qpInfo.queryType = VK_QUERY_TYPE_TIMESTAMP;
    qpInfo.queryCount = 2;
    VkQueryPool queryPool = VK_NULL_HANDLE;
    HARNESS_CHECK(pfnCreateQueryPool(device, &qpInfo, nullptr, &queryPool) == VK_SUCCESS);

    std::cout << "\n=== FrameInterpolation GPU Timestamp Benchmark (" << width << "x" << height
              << ", mv " << mvW << "x" << mvH << ", " << measureFrames << " frames) ===" << std::endl;
    std::cout << "Timestamp period: " << nsPerTick << " ns/tick" << std::endl;

    for (bool rgba8Out : {false, true}) {
        std::vector<uint8_t> memory(ffxmGetScratchMemorySizeVK(selectedGpu, 2));
        FfxmInterface fg = {};
        HARNESS_CHECK(ffxmGetInterfaceVK(&fg, ffxmGetDeviceVK(&devContext), memory.data(), memory.size(), 2) == FFXM_OK);
        auto interp = std::make_unique<FfxmFrameInterpolationContext>();
        const uint32_t flags = rgba8Out ? FFXM_FRAMEINTERPOLATION_ENABLE_RGBA8_OUTPUT : 0u;
        FfxmFrameInterpolationContextDescription fiDesc = {flags, {width, height}, fg};
        HARNESS_CHECK(ffxmFrameInterpolationContextCreate(interp.get(), &fiDesc) == FFXM_OK);

        enum Target { Color, HudLess, Depth, Motion, PackedDepth, Flow, Result, Scd, Count };
        VulkanTestImage images[Count] = {};
        FfxmResource resources[Count] = {};
        auto make = [&](Target id, uint32_t w, uint32_t h, VkFormat fmt, FfxmSurfaceFormat sfmt) {
            HARNESS_CHECK(CreateImage(device, memProps, w, h, fmt, uavUsage, &images[id]));
            FfxmResourceDescription d = {FFXM_RESOURCE_TYPE_TEXTURE2D, sfmt, w, h, 1, 1,
                                         FFXM_RESOURCE_FLAGS_NONE, FFXM_RESOURCE_USAGE_UAV};
            resources[id] = ffxmGetResourceVK(images[id].image, d, nullptr, FFXM_RESOURCE_STATE_UNORDERED_ACCESS);
        };
        make(Color, width, height, VK_FORMAT_R16G16B16A16_SFLOAT, FFXM_SURFACE_FORMAT_R16G16B16A16_FLOAT);
        make(HudLess, width, height, VK_FORMAT_R16G16B16A16_SFLOAT, FFXM_SURFACE_FORMAT_R16G16B16A16_FLOAT);
        make(Depth, mvW, mvH, VK_FORMAT_R32_SFLOAT, FFXM_SURFACE_FORMAT_R32_FLOAT);
        make(Motion, mvW, mvH, VK_FORMAT_R16G16_SFLOAT, FFXM_SURFACE_FORMAT_R16G16_FLOAT);
        make(PackedDepth, mvW, mvH, VK_FORMAT_R32_UINT, FFXM_SURFACE_FORMAT_R32_UINT);
        make(Flow, flowW, flowH, VK_FORMAT_R16G16_SFLOAT, FFXM_SURFACE_FORMAT_R16G16_FLOAT);
        make(Result, width, height,
             rgba8Out ? VK_FORMAT_R8G8B8A8_UNORM : VK_FORMAT_R16G16B16A16_SFLOAT,
             rgba8Out ? FFXM_SURFACE_FORMAT_R8G8B8A8_UNORM : FFXM_SURFACE_FORMAT_R16G16B16A16_FLOAT);
        make(Scd, 1, 1, VK_FORMAT_R32_UINT, FFXM_SURFACE_FORMAT_R32_UINT);

        const VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        auto barrier = [&](VkImage img, VkImageLayout oldL, VkImageLayout newL, VkAccessFlags src, VkAccessFlags dst) {
            VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = img;
            b.subresourceRange = range;
            b.oldLayout = oldL; b.newLayout = newL;
            b.srcAccessMask = src; b.dstAccessMask = dst;
            s_pfnCmdPipelineBarrier(cmdBuffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        };
        {
            VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            s_pfnBeginCommandBuffer(cmdBuffer, &bi);
            for (int i = 0; i < Count; ++i) {
                barrier(images[i].image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
                VkClearColorValue cv = {};
                if (i == Motion) { cv.float32[0] = 0.01f; cv.float32[1] = -0.005f; }
                else if (i == Flow) { cv.float32[0] = 0.01f; cv.float32[1] = -0.005f; }
                else if (i == Depth) { cv.float32[0] = 0.5f; }
                else if (i == PackedDepth) { float d = 0.5f; std::memcpy(&cv.uint32[0], &d, 4); }
                else if (i == Color || i == HudLess) { cv.float32[0] = 0.4f; cv.float32[1] = 0.5f; cv.float32[2] = 0.6f; cv.float32[3] = 1.0f; }
                clearImage(cmdBuffer, images[i].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cv, 1, &range);
                barrier(images[i].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                        VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
            }
            s_pfnEndCommandBuffer(cmdBuffer);
            VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
            si.commandBufferCount = 1;
            si.pCommandBuffers = &cmdBuffer;
            s_pfnQueueSubmit(queue, 1, &si, VK_NULL_HANDLE);
            s_pfnQueueWaitIdle(queue);
            pfnResetCommandBuffer(cmdBuffer, 0);
        }

        for (bool skipHistory : {false, true}) {
            std::vector<double> samplesMs;
            samplesMs.reserve(measureFrames);

            for (int f = 0; f < warmupFrames + measureFrames; ++f) {
                VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
                s_pfnBeginCommandBuffer(cmdBuffer, &bi);
                pfnCmdResetQueryPool(cmdBuffer, queryPool, 0, 2);
                pfnCmdWriteTimestamp(cmdBuffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, queryPool, 0);

                FfxmFrameInterpolationDispatchDescription fi = {};
                fi.commandList = cmdBuffer;
                fi.currentBackBuffer = resources[Color];
                fi.hudLessColor = resources[HudLess];
                fi.currentInterpolatedOutput = resources[Result];
                fi.opticalFlowVector = resources[Flow];
                fi.sceneChangeDetection = resources[Scd];
                fi.dilatedDepth = resources[Depth];
                fi.dilatedMotionVectors = resources[Motion];
                fi.reconstructedPrevNearestDepth = resources[PackedDepth];
                fi.interpolationTime = skipHistory ? 0.333f : 0.5f;
                fi.reset = (f == 0);
                fi.skipHistoryUpdate = (f > 0) && skipHistory;
                fi.cameraNear = 0.1f;
                fi.cameraFar = 100.0f;
                fi.depthFlags = FFXM_FRAMEINTERPOLATION_DEPTH_INVERTED;
                HARNESS_CHECK(ffxmFrameInterpolationContextDispatch(interp.get(), &fi) == FFXM_OK);

                pfnCmdWriteTimestamp(cmdBuffer, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queryPool, 1);
                s_pfnEndCommandBuffer(cmdBuffer);
                VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
                si.commandBufferCount = 1;
                si.pCommandBuffers = &cmdBuffer;
                s_pfnQueueSubmit(queue, 1, &si, VK_NULL_HANDLE);
                s_pfnQueueWaitIdle(queue);
                pfnResetCommandBuffer(cmdBuffer, 0);

                if (f >= warmupFrames) {
                    uint64_t ts[2] = {};
                    HARNESS_CHECK(pfnGetQueryPoolResults(device, queryPool, 0, 2, sizeof(ts), ts, sizeof(uint64_t),
                                                         VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS);
                    samplesMs.push_back(static_cast<double>(ts[1] - ts[0]) * nsPerTick * 1e-6);
                }
            }

            std::sort(samplesMs.begin(), samplesMs.end());
            const double median = samplesMs[samplesMs.size() / 2];
            const double p95 = samplesMs[static_cast<size_t>(samplesMs.size() * 0.95)];
            double sum = 0.0;
            for (double v : samplesMs) sum += v;
            const double mean = sum / static_cast<double>(samplesMs.size());

            std::cout << (rgba8Out ? "RGBA8   " : "RGBA16F ")
                      << "| skipHistory=" << (skipHistory ? "1" : "0")
                      << " | median: " << (median * 1000.0) << " us (" << median << " ms)"
                      << " | mean: " << (mean * 1000.0) << " us"
                      << " | p95: " << (p95 * 1000.0) << " us"
                      << std::endl;
        }

        for (int i = 0; i < Count; ++i) DestroyImage(device, &images[i]);
        HARNESS_CHECK(ffxmFrameInterpolationContextDestroy(interp.get()) == FFXM_OK);
    }

    pfnDestroyQueryPool(device, queryPool, nullptr);
}

void runColorOnlyFgBenchmark(VkDeviceContext& devContext, const VkPhysicalDeviceMemoryProperties& memProps,
                             VkQueue queue, VkCommandBuffer cmdBuffer)
{
    using namespace arm;
    const VkDevice device = devContext.vkDevice;
    const VkPhysicalDevice selectedGpu = devContext.vkPhysicalDevice;
    const VkImageUsageFlags uavUsage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                       VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;

    auto pfnCreateQueryPool = reinterpret_cast<PFN_vkCreateQueryPool>(s_pfnRealGetDeviceProcAddr(device, "vkCreateQueryPool"));
    auto pfnDestroyQueryPool = reinterpret_cast<PFN_vkDestroyQueryPool>(s_pfnRealGetDeviceProcAddr(device, "vkDestroyQueryPool"));
    auto pfnCmdResetQueryPool = reinterpret_cast<PFN_vkCmdResetQueryPool>(s_pfnRealGetDeviceProcAddr(device, "vkCmdResetQueryPool"));
    auto pfnCmdWriteTimestamp = reinterpret_cast<PFN_vkCmdWriteTimestamp>(s_pfnRealGetDeviceProcAddr(device, "vkCmdWriteTimestamp"));
    auto pfnGetQueryPoolResults = reinterpret_cast<PFN_vkGetQueryPoolResults>(s_pfnRealGetDeviceProcAddr(device, "vkGetQueryPoolResults"));
    auto pfnResetCommandBuffer = reinterpret_cast<PFN_vkResetCommandBuffer>(s_pfnRealGetDeviceProcAddr(device, "vkResetCommandBuffer"));
    auto clearImage = reinterpret_cast<PFN_vkCmdClearColorImage>(s_pfnRealGetDeviceProcAddr(device, "vkCmdClearColorImage"));
    HARNESS_CHECK(pfnCreateQueryPool && pfnDestroyQueryPool && pfnCmdResetQueryPool &&
                  pfnCmdWriteTimestamp && pfnGetQueryPoolResults && pfnResetCommandBuffer && clearImage);

    VkPhysicalDeviceProperties props = {};
    s_pfnGetPhysicalDeviceProperties(selectedGpu, &props);
    const double nsPerTick = static_cast<double>(props.limits.timestampPeriod);

    auto worldColor = [](double x, double y, int variant, uint8_t out[4]) {
        double r, g, b;
        if (variant == 0) {
            // Rich multi-frequency textured world (bricks/grid/foliage-like spectrum)
            const double fx = x * 0.045, fy = y * 0.045;
            const double s1 = 0.5 + 0.5 * std::sin(fx) * std::cos(fy * 1.13);
            const double s2 = 0.5 + 0.5 * std::sin(fx * 2.7 + fy * 1.9);
            const double s3 = 0.5 + 0.5 * std::cos(fx * 0.7 - fy * 3.1);
            const int gx = (static_cast<int>(std::floor(x)) / 32) & 1;
            const int gy = (static_cast<int>(std::floor(y)) / 32) & 1;
            const double checker = (gx ^ gy) ? 0.18 : -0.08;
            r = 0.18 + 0.42 * s1 + 0.25 * s2 + checker;
            g = 0.22 + 0.38 * s2 + 0.22 * s3 + checker * 0.8;
            b = 0.20 + 0.40 * s3 + 0.24 * s1 - checker * 0.4;
        } else {
            // Completely unrelated high-contrast scene B (for hard scene-cut test)
            const double u = x * 0.09, v = y * 0.09;
            const int stripe = (static_cast<int>(std::floor(x + y * 0.5)) / 20) & 1;
            r = stripe ? 0.85 : 0.08 + 0.25 * (0.5 + 0.5 * std::sin(u));
            g = stripe ? 0.18 : 0.55 + 0.35 * (0.5 + 0.5 * std::cos(v));
            b = stripe ? 0.12 : 0.82 - 0.30 * (0.5 + 0.5 * std::sin(u - v));
        }
        out[0] = static_cast<uint8_t>(std::clamp(r, 0.0, 1.0) * 255.0 + 0.5);
        out[1] = static_cast<uint8_t>(std::clamp(g, 0.0, 1.0) * 255.0 + 0.5);
        out[2] = static_cast<uint8_t>(std::clamp(b, 0.0, 1.0) * 255.0 + 0.5);
        out[3] = 255;
    };

    auto isHudPixel = [](uint32_t x, uint32_t y, uint32_t w, uint32_t h) -> bool {
        // Bottom-left health bar box + center crosshair + top-right minimap badge
        if (x >= 40 && x < 280 && y >= h - 90 && y < h - 38) return true;
        if (x >= w - 190 && x < w - 32 && y >= 32 && y < 140) return true;
        const int dx = static_cast<int>(x) - static_cast<int>(w / 2);
        const int dy = static_cast<int>(y) - static_cast<int>(h / 2);
        if ((std::abs(dx) <= 2 && std::abs(dy) <= 18) || (std::abs(dy) <= 2 && std::abs(dx) <= 18)) return true;
        return false;
    };

    auto drawHud = [&](std::vector<uint8_t>& buf, uint32_t w, uint32_t h) {
        for (uint32_t y = 0; y < h; ++y) {
            for (uint32_t x = 0; x < w; ++x) {
                if (!isHudPixel(x, y, w, h)) continue;
                uint8_t* p = &buf[(static_cast<size_t>(y) * w + x) * 4];
                if (y >= h - 90 && y < h - 38) {
                    const bool border = (x < 44 || x >= 276 || y < h - 86 || y >= h - 42);
                    const bool filled = (x < 210);
                    p[0] = border ? 245 : (filled ? 230 : 25);
                    p[1] = border ? 245 : (filled ? 65 : 25);
                    p[2] = border ? 245 : (filled ? 50 : 30);
                } else if (x >= w - 190) {
                    const bool border = (x < w - 186 || x >= w - 36 || y < 36 || y >= 136);
                    const bool grid = ((x % 24) < 2) || ((y % 24) < 2);
                    p[0] = border ? 250 : (grid ? 120 : 20);
                    p[1] = border ? 250 : (grid ? 220 : 40);
                    p[2] = border ? 250 : (grid ? 180 : 35);
                } else {
                    p[0] = 255; p[1] = 255; p[2] = 60;
                }
                p[3] = 255;
            }
        }
    };

    auto drawSprite = [](std::vector<uint8_t>& buf, uint32_t w, uint32_t h, double cx, double cy) {
        const int rx = 56, ry = 88;
        const int x0 = std::max(0, static_cast<int>(cx) - rx);
        const int x1 = std::min(static_cast<int>(w) - 1, static_cast<int>(cx) + rx);
        const int y0 = std::max(0, static_cast<int>(cy) - ry);
        const int y1 = std::min(static_cast<int>(h) - 1, static_cast<int>(cy) + ry);
        for (int y = y0; y <= y1; ++y) {
            for (int x = x0; x <= x1; ++x) {
                uint8_t* p = &buf[(static_cast<size_t>(y) * w + x) * 4];
                const double lx = x - cx, ly = y - cy;
                const bool stripe = ((static_cast<int>(std::floor((lx + 100.0) / 14.0)) +
                                      static_cast<int>(std::floor((ly + 120.0) / 14.0))) & 1) != 0;
                p[0] = stripe ? 240 : 185;
                p[1] = stripe ? 95 : 40;
                p[2] = stripe ? 35 : 170;
                p[3] = 255;
            }
        }
    };

    auto computePsnr = [](const uint8_t* pred, const uint8_t* gt, uint32_t w, uint32_t h,
                           auto&& maskFn) -> double {
        double sse = 0.0;
        size_t count = 0;
        for (uint32_t y = 0; y < h; ++y) {
            for (uint32_t x = 0; x < w; ++x) {
                if (!maskFn(x, y)) continue;
                const size_t i = (static_cast<size_t>(y) * w + x) * 4;
                for (int c = 0; c < 3; ++c) {
                    const double d = static_cast<double>(pred[i + c]) - static_cast<double>(gt[i + c]);
                    sse += d * d;
                }
                count += 3;
            }
        }
        if (count == 0) return 99.0;
        const double mse = sse / static_cast<double>(count);
        if (mse < 1e-6) return 99.0;
        return 10.0 * std::log10((255.0 * 255.0) / mse);
    };

    auto runCase = [&](const char* name, uint32_t width, uint32_t height, int numFrames,
                       auto&& renderFrame, auto&& renderMidGt,
                       auto&& hudMask, auto&& haloMask,
                       bool checkScd, bool expectCutOnLast) {
        const uint32_t flowW = (width + 3) / 4;
        const uint32_t flowH = (height + 3) / 4;
        std::vector<uint8_t> memory(ffxmGetScratchMemorySizeVK(selectedGpu, 2));
        FfxmInterface fg = {};
        HARNESS_CHECK(ffxmGetInterfaceVK(&fg, ffxmGetDeviceVK(&devContext), memory.data(), memory.size(), 2) == FFXM_OK);
        auto flow = std::make_unique<FfxmOpticalflowContext>();
        auto interp = std::make_unique<FfxmFrameInterpolationContext>();
        FfxmOpticalflowContextDescription ofDesc = {0, {width, height}, fg};
        FfxmFrameInterpolationContextDescription fiDesc = {
            FFXM_FRAMEINTERPOLATION_ENABLE_RGBA8_BACKBUFFER | FFXM_FRAMEINTERPOLATION_ENABLE_RGBA8_OUTPUT,
            {width, height}, fg
        };
        HARNESS_CHECK(ffxmOpticalflowContextCreate(flow.get(), &ofDesc) == FFXM_OK);
        HARNESS_CHECK(ffxmFrameInterpolationContextCreate(interp.get(), &fiDesc) == FFXM_OK);

        enum Target { Color, Depth, Motion, PackedDepth, Flow, Result, Scd, Count };
        VulkanTestImage images[Count] = {};
        FfxmResource resources[Count] = {};
        auto make = [&](Target id, uint32_t w, uint32_t h, VkFormat fmt, FfxmSurfaceFormat sfmt) {
            HARNESS_CHECK(CreateImage(device, memProps, w, h, fmt, uavUsage, &images[id]));
            FfxmResourceDescription d = {FFXM_RESOURCE_TYPE_TEXTURE2D, sfmt, w, h, 1, 1,
                                         FFXM_RESOURCE_FLAGS_NONE, FFXM_RESOURCE_USAGE_UAV};
            resources[id] = ffxmGetResourceVK(images[id].image, d, nullptr, FFXM_RESOURCE_STATE_UNORDERED_ACCESS);
        };
        make(Color, width, height, VK_FORMAT_R8G8B8A8_UNORM, FFXM_SURFACE_FORMAT_R8G8B8A8_UNORM);
        make(Depth, width / 2, height / 2, VK_FORMAT_R32_SFLOAT, FFXM_SURFACE_FORMAT_R32_FLOAT);
        make(Motion, width / 2, height / 2, VK_FORMAT_R16G16_SFLOAT, FFXM_SURFACE_FORMAT_R16G16_FLOAT);
        make(PackedDepth, width / 2, height / 2, VK_FORMAT_R32_UINT, FFXM_SURFACE_FORMAT_R32_UINT);
        make(Flow, flowW, flowH, VK_FORMAT_R16G16_SFLOAT, FFXM_SURFACE_FORMAT_R16G16_FLOAT);
        make(Result, width, height, VK_FORMAT_R8G8B8A8_UNORM, FFXM_SURFACE_FORMAT_R8G8B8A8_UNORM);
        make(Scd, 1, 1, VK_FORMAT_R32_UINT, FFXM_SURFACE_FORMAT_R32_UINT);

        const VkDeviceSize imgBytes = static_cast<VkDeviceSize>(width) * height * 4;
        const VkDeviceSize flowBytes = static_cast<VkDeviceSize>(flowW) * flowH * 4;
        VulkanTestBuffer stagingIn, stagingOut;
        HARNESS_CHECK(CreateBuffer(device, memProps, imgBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &stagingIn));
        HARNESS_CHECK(CreateBuffer(device, memProps, imgBytes + 4 + flowBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &stagingOut));

        const VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        auto barrier = [&](VkImage img, VkImageLayout oldL, VkImageLayout newL, VkAccessFlags src, VkAccessFlags dst) {
            VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = img; b.subresourceRange = range;
            b.oldLayout = oldL; b.newLayout = newL;
            b.srcAccessMask = src; b.dstAccessMask = dst;
            s_pfnCmdPipelineBarrier(cmdBuffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        };

        // Initialize flat depth/zero motion/zero packed depth (pure color-only capture!)
        {
            VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            s_pfnBeginCommandBuffer(cmdBuffer, &bi);
            for (Target id : {Depth, Motion, PackedDepth, Flow, Result, Scd}) {
                barrier(images[id].image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
                VkClearColorValue cv = {};
                if (id == Depth) cv.float32[0] = 0.5f;
                if (id == PackedDepth) { float d = 0.5f; std::memcpy(&cv.uint32[0], &d, 4); }
                clearImage(cmdBuffer, images[id].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cv, 1, &range);
                barrier(images[id].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                        VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
            }
            s_pfnEndCommandBuffer(cmdBuffer);
            VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
            si.commandBufferCount = 1; si.pCommandBuffers = &cmdBuffer;
            s_pfnQueueSubmit(queue, 1, &si, VK_NULL_HANDLE);
            s_pfnQueueWaitIdle(queue);
            pfnResetCommandBuffer(cmdBuffer, 0);
        }

        std::vector<uint8_t> frameBuf(static_cast<size_t>(imgBytes));
        std::vector<uint8_t> gtBuf(static_cast<size_t>(imgBytes));
        double psnrAll = 0.0, psnrHud = 0.0, psnrHalo = 0.0;
        uint32_t lastScd = 0;

        for (int f = 0; f < numFrames; ++f) {
            renderFrame(f, frameBuf);
            std::memcpy(stagingIn.mapped, frameBuf.data(), static_cast<size_t>(imgBytes));

            VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            s_pfnBeginCommandBuffer(cmdBuffer, &bi);
            barrier(images[Color].image, f == 0 ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
            VkBufferImageCopy up = {};
            up.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            up.imageExtent = {width, height, 1};
            s_pfnCmdCopyBufferToImage(cmdBuffer, stagingIn.buffer, images[Color].image,
                                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &up);
            barrier(images[Color].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                    VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);

            FfxmOpticalflowDispatchDescription of = {};
            of.commandList = cmdBuffer;
            of.color = resources[Color];
            of.opticalFlowVector = resources[Flow];
            of.opticalFlowSCD = resources[Scd];
            of.reset = (f == 0);
            HARNESS_CHECK(ffxmOpticalflowContextDispatch(flow.get(), &of) == FFXM_OK);

            FfxmFrameInterpolationDispatchDescription fi = {};
            fi.commandList = cmdBuffer;
            fi.currentBackBuffer = resources[Color];
            fi.currentInterpolatedOutput = resources[Result];
            fi.opticalFlowVector = resources[Flow];
            fi.dilatedDepth = resources[Depth];
            fi.dilatedMotionVectors = resources[Motion];
            fi.reconstructedPrevNearestDepth = resources[PackedDepth];
            fi.sceneChangeDetection = resources[Scd];
            fi.interpolationTime = 0.5f;
            fi.reset = (f == 0);
            // Pure color-only: hudLessColor = null, uiColor = null, gameMv = 0, flat depth!
            HARNESS_CHECK(ffxmFrameInterpolationContextDispatch(interp.get(), &fi) == FFXM_OK);

            if (f == numFrames - 1) {
                barrier(images[Result].image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
                s_pfnCmdCopyImageToBuffer(cmdBuffer, images[Result].image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                          stagingOut.buffer, 1, &up);
                barrier(images[Result].image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                        VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
                barrier(images[Scd].image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
                VkBufferImageCopy scdUp = {};
                scdUp.bufferOffset = imgBytes;
                scdUp.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                scdUp.imageExtent = {1, 1, 1};
                s_pfnCmdCopyImageToBuffer(cmdBuffer, images[Scd].image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                          stagingOut.buffer, 1, &scdUp);
                barrier(images[Scd].image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                        VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
                barrier(images[Flow].image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
                VkBufferImageCopy flowUp = {};
                flowUp.bufferOffset = imgBytes + 4;
                flowUp.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                flowUp.imageExtent = {flowW, flowH, 1};
                s_pfnCmdCopyImageToBuffer(cmdBuffer, images[Flow].image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                          stagingOut.buffer, 1, &flowUp);
                barrier(images[Flow].image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                        VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT);
            }

            s_pfnEndCommandBuffer(cmdBuffer);
            VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
            si.commandBufferCount = 1; si.pCommandBuffers = &cmdBuffer;
            s_pfnQueueSubmit(queue, 1, &si, VK_NULL_HANDLE);
            s_pfnQueueWaitIdle(queue);
            pfnResetCommandBuffer(cmdBuffer, 0);
        }

        renderMidGt(numFrames - 1, gtBuf);
        const uint8_t* pred = static_cast<const uint8_t*>(stagingOut.mapped);
        std::memcpy(&lastScd, pred + imgBytes, 4);
        const uint32_t scdTiles = std::max(1u, ((width + 31) / 32) * ((height + 31) / 32));
        const uint32_t scdThresh = std::max(4u, scdTiles * 3u / 100u);
        const bool isCut = lastScd > scdThresh;

        psnrAll = computePsnr(pred, gtBuf.data(), width, height, [](uint32_t, uint32_t) { return true; });
        psnrHud = computePsnr(pred, gtBuf.data(), width, height, hudMask);
        psnrHalo = computePsnr(pred, gtBuf.data(), width, height, haloMask);

        auto fp16ToF32 = [](uint16_t h) -> float {
            const uint32_t s = (h >> 15) & 1u, e = (h >> 10) & 31u, m = h & 1023u;
            uint32_t bits;
            if (e == 0) bits = s << 31;
            else if (e == 31) bits = (s << 31) | 0x7f800000u | (m << 13);
            else bits = (s << 31) | ((e + 112u) << 23) | (m << 13);
            float f; std::memcpy(&f, &bits, 4); return f;
        };
        const auto* flowPx = reinterpret_cast<const uint16_t*>(pred + imgBytes + 4);
        const size_t cIdx = (static_cast<size_t>(flowH / 2) * flowW + (flowW / 2)) * 2;
        const size_t qIdx = (static_cast<size_t>(flowH / 4) * flowW + (flowW / 4)) * 2;
        const float mvxPx = fp16ToF32(flowPx[qIdx]) * width;
        const float mvyPx = fp16ToF32(flowPx[qIdx + 1]) * height;
        const float cmvxPx = fp16ToF32(flowPx[cIdx]) * width;
        const float cmvyPx = fp16ToF32(flowPx[cIdx + 1]) * height;

        std::cout << std::left << std::setw(20) << name
                  << " | all=" << std::fixed << std::setprecision(2) << std::setw(5) << psnrAll << " dB"
                  << " | hud=" << std::setw(5) << psnrHud << " dB"
                  << " | halo=" << std::setw(5) << psnrHalo << " dB"
                  << " | mvQ=(" << std::setprecision(1) << mvxPx << "," << mvyPx << ")"
                  << " mvC=(" << cmvxPx << "," << cmvyPx << ")"
                  << " | scd=" << lastScd << "/" << scdThresh << (isCut ? " [CUT]" : " [INT]");
        if (checkScd) {
            std::cout << (isCut == expectCutOnLast ? " OK" : " WRONG!");
        }
        std::cout << std::endl;

        DestroyBuffer(device, &stagingIn);
        DestroyBuffer(device, &stagingOut);
        for (int i = 0; i < Count; ++i) DestroyImage(device, &images[i]);
        HARNESS_CHECK(ffxmFrameInterpolationContextDestroy(interp.get()) == FFXM_OK);
        HARNESS_CHECK(ffxmOpticalflowContextDestroy(flow.get()) == FFXM_OK);
    };

    constexpr uint32_t W = 1280, H = 720;
    std::cout << "\n=== Color-Only FrameGen Quality Benchmark (" << W << "x" << H << ", NO depth/MV/hudLess) ===" << std::endl;

    auto noMask = [](uint32_t, uint32_t) { return false; };

    // 1. Fast pan 120 px/frame (beyond old +-64 px diamond reach!)
    runCase("fast_pan_120px", W, H, 6,
        [&](int f, std::vector<uint8_t>& buf) {
            for (uint32_t y = 0; y < H; ++y)
                for (uint32_t x = 0; x < W; ++x)
                    worldColor(x + f * 120.0, y, 0, &buf[(static_cast<size_t>(y) * W + x) * 4]);
        },
        [&](int f, std::vector<uint8_t>& buf) {
            const double t = f - 0.5;
            for (uint32_t y = 0; y < H; ++y)
                for (uint32_t x = 0; x < W; ++x)
                    worldColor(x + t * 120.0, y, 0, &buf[(static_cast<size_t>(y) * W + x) * 4]);
        },
        noMask, noMask, true, false);

    // 2. Baked HUD on 80 px/frame fast pan (color-only, no uiColor/hudLess!)
    runCase("baked_hud_80px", W, H, 6,
        [&](int f, std::vector<uint8_t>& buf) {
            for (uint32_t y = 0; y < H; ++y)
                for (uint32_t x = 0; x < W; ++x)
                    worldColor(x + f * 80.0, y + f * 16.0, 0, &buf[(static_cast<size_t>(y) * W + x) * 4]);
            drawHud(buf, W, H);
        },
        [&](int f, std::vector<uint8_t>& buf) {
            const double t = f - 0.5;
            for (uint32_t y = 0; y < H; ++y)
                for (uint32_t x = 0; x < W; ++x)
                    worldColor(x + t * 80.0, y + t * 16.0, 0, &buf[(static_cast<size_t>(y) * W + x) * 4]);
            drawHud(buf, W, H);
        },
        [&](uint32_t x, uint32_t y) { return isHudPixel(x, y, W, H); },
        noMask, true, false);

    // 3. Moving character over scrolling background (halo ring around sprite edge!)
    auto spriteCx = [](double f) { return 520.0 + f * 24.0; };
    runCase("moving_char_halo", W, H, 6,
        [&](int f, std::vector<uint8_t>& buf) {
            for (uint32_t y = 0; y < H; ++y)
                for (uint32_t x = 0; x < W; ++x)
                    worldColor(x - f * 40.0, y, 0, &buf[(static_cast<size_t>(y) * W + x) * 4]);
            drawSprite(buf, W, H, spriteCx(f), H * 0.52);
        },
        [&](int f, std::vector<uint8_t>& buf) {
            const double t = f - 0.5;
            for (uint32_t y = 0; y < H; ++y)
                for (uint32_t x = 0; x < W; ++x)
                    worldColor(x - t * 40.0, y, 0, &buf[(static_cast<size_t>(y) * W + x) * 4]);
            drawSprite(buf, W, H, spriteCx(t), H * 0.52);
        },
        noMask,
        [&](uint32_t x, uint32_t y) {
            const double cx = spriteCx(4.5), cy = H * 0.52;
            const double dx = std::abs(static_cast<double>(x) - cx);
            const double dy = std::abs(static_cast<double>(y) - cy);
            const bool outer = (dx <= 84.0 && dy <= 116.0);
            const bool inner = (dx <= 52.0 && dy <= 84.0);
            return outer && !inner;
        },
        true, false);

    // 4. Flash / exposure swing (+40% brightness jump) - MUST NOT false-trigger scene cut!
    runCase("flash_exposure", W, H, 5,
        [&](int f, std::vector<uint8_t>& buf) {
            const double gain = (f == 4) ? 1.55 : 1.0;
            const double bias = (f == 4) ? 0.20 : 0.0;
            for (uint32_t y = 0; y < H; ++y)
                for (uint32_t x = 0; x < W; ++x) {
                    uint8_t c[4];
                    worldColor(x + f * 24.0, y, 0, c);
                    uint8_t* p = &buf[(static_cast<size_t>(y) * W + x) * 4];
                    for (int k = 0; k < 3; ++k)
                        p[k] = static_cast<uint8_t>(std::clamp(c[k] / 255.0 * gain + bias, 0.0, 1.0) * 255.0 + 0.5);
                    p[3] = 255;
                }
        },
        [&](int f, std::vector<uint8_t>& buf) {
            const double t = f - 0.5;
            const double gain = 1.275;
            const double bias = 0.10;
            for (uint32_t y = 0; y < H; ++y)
                for (uint32_t x = 0; x < W; ++x) {
                    uint8_t c[4];
                    worldColor(x + t * 24.0, y, 0, c);
                    uint8_t* p = &buf[(static_cast<size_t>(y) * W + x) * 4];
                    for (int k = 0; k < 3; ++k)
                        p[k] = static_cast<uint8_t>(std::clamp(c[k] / 255.0 * gain + bias, 0.0, 1.0) * 255.0 + 0.5);
                    p[3] = 255;
                }
        },
        noMask, noMask, true, false);

    // 5. Circle wipe transition (black curtain covering outer ring, textured scene lit inside)
    runCase("wipe_transition", W, H, 5,
        [&](int f, std::vector<uint8_t>& buf) {
            const double rLim = (f == 4) ? 260.0 : 420.0;
            for (uint32_t y = 0; y < H; ++y)
                for (uint32_t x = 0; x < W; ++x) {
                    uint8_t* p = &buf[(static_cast<size_t>(y) * W + x) * 4];
                    const double dx = static_cast<double>(x) - W * 0.5;
                    const double dy = static_cast<double>(y) - H * 0.5;
                    if (dx * dx + dy * dy <= rLim * rLim) {
                        worldColor(x, y, 0, p);
                    } else {
                        p[0] = p[1] = p[2] = 0; p[3] = 255;
                    }
                }
        },
        [&](int, std::vector<uint8_t>& buf) {
            for (uint32_t y = 0; y < H; ++y)
                for (uint32_t x = 0; x < W; ++x) {
                    uint8_t* p = &buf[(static_cast<size_t>(y) * W + x) * 4];
                    const double dx = static_cast<double>(x) - W * 0.5;
                    const double dy = static_cast<double>(y) - H * 0.5;
                    const double d2 = dx * dx + dy * dy;
                    if (d2 <= 260.0 * 260.0) {
                        worldColor(x, y, 0, p);
                    } else if (d2 <= 420.0 * 420.0) {
                        uint8_t c[4];
                        worldColor(x, y, 0, c);
                        p[0] = static_cast<uint8_t>(c[0] * 0.5);
                        p[1] = static_cast<uint8_t>(c[1] * 0.5);
                        p[2] = static_cast<uint8_t>(c[2] * 0.5);
                        p[3] = 255;
                    } else {
                        p[0] = p[1] = p[2] = 0; p[3] = 255;
                    }
                }
        },
        noMask, noMask, true, false);

    // 6. Hard scene cut (completely unrelated Scene A -> Scene B) - MUST trigger cut & show B!
    runCase("hard_scene_cut", W, H, 5,
        [&](int f, std::vector<uint8_t>& buf) {
            const int v = (f == 4) ? 1 : 0;
            for (uint32_t y = 0; y < H; ++y)
                for (uint32_t x = 0; x < W; ++x)
                    worldColor(x + f * 8.0, y, v, &buf[(static_cast<size_t>(y) * W + x) * 4]);
        },
        [&](int f, std::vector<uint8_t>& buf) {
            for (uint32_t y = 0; y < H; ++y)
                for (uint32_t x = 0; x < W; ++x)
                    worldColor(x + f * 8.0, y, 1, &buf[(static_cast<size_t>(y) * W + x) * 4]);
        },
        noMask, noMask, true, true);

    // 7. Full-pipeline GPU timestamps (OFP + OFS + FI) on moving textured content
    VkQueryPoolCreateInfo qpInfo = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    qpInfo.queryType = VK_QUERY_TYPE_TIMESTAMP;
    qpInfo.queryCount = 4;
    VkQueryPool qp = VK_NULL_HANDLE;
    HARNESS_CHECK(pfnCreateQueryPool(device, &qpInfo, nullptr, &qp) == VK_SUCCESS);

    std::cout << "\n=== Full Color-Only FG GPU Timestamps (OFP+OFS+FI, RGBA8, RTX 4050) ===" << std::endl;
    struct Res { uint32_t w, h; };
    for (Res res : {Res{1280, 720}, Res{1920, 1080}}) {
        const uint32_t flowW = (res.w + 3) / 4, flowH = (res.h + 3) / 4;
        std::vector<uint8_t> memory(ffxmGetScratchMemorySizeVK(selectedGpu, 2));
        FfxmInterface fg = {};
        HARNESS_CHECK(ffxmGetInterfaceVK(&fg, ffxmGetDeviceVK(&devContext), memory.data(), memory.size(), 2) == FFXM_OK);
        auto flow = std::make_unique<FfxmOpticalflowContext>();
        auto interp = std::make_unique<FfxmFrameInterpolationContext>();
        FfxmOpticalflowContextDescription ofDesc = {0, {res.w, res.h}, fg};
        FfxmFrameInterpolationContextDescription fiDesc = {
            FFXM_FRAMEINTERPOLATION_ENABLE_RGBA8_BACKBUFFER | FFXM_FRAMEINTERPOLATION_ENABLE_RGBA8_OUTPUT,
            {res.w, res.h}, fg
        };
        HARNESS_CHECK(ffxmOpticalflowContextCreate(flow.get(), &ofDesc) == FFXM_OK);
        HARNESS_CHECK(ffxmFrameInterpolationContextCreate(interp.get(), &fiDesc) == FFXM_OK);

        enum Target { Color0, Color1, Depth, Motion, PackedDepth, Flow, Result, Scd, Count };
        VulkanTestImage images[Count] = {};
        FfxmResource resources[Count] = {};
        auto make = [&](Target id, uint32_t w, uint32_t h, VkFormat fmt, FfxmSurfaceFormat sfmt) {
            HARNESS_CHECK(CreateImage(device, memProps, w, h, fmt, uavUsage, &images[id]));
            FfxmResourceDescription d = {FFXM_RESOURCE_TYPE_TEXTURE2D, sfmt, w, h, 1, 1,
                                         FFXM_RESOURCE_FLAGS_NONE, FFXM_RESOURCE_USAGE_UAV};
            resources[id] = ffxmGetResourceVK(images[id].image, d, nullptr, FFXM_RESOURCE_STATE_UNORDERED_ACCESS);
        };
        make(Color0, res.w, res.h, VK_FORMAT_R8G8B8A8_UNORM, FFXM_SURFACE_FORMAT_R8G8B8A8_UNORM);
        make(Color1, res.w, res.h, VK_FORMAT_R8G8B8A8_UNORM, FFXM_SURFACE_FORMAT_R8G8B8A8_UNORM);
        make(Depth, res.w / 2, res.h / 2, VK_FORMAT_R32_SFLOAT, FFXM_SURFACE_FORMAT_R32_FLOAT);
        make(Motion, res.w / 2, res.h / 2, VK_FORMAT_R16G16_SFLOAT, FFXM_SURFACE_FORMAT_R16G16_FLOAT);
        make(PackedDepth, res.w / 2, res.h / 2, VK_FORMAT_R32_UINT, FFXM_SURFACE_FORMAT_R32_UINT);
        make(Flow, flowW, flowH, VK_FORMAT_R16G16_SFLOAT, FFXM_SURFACE_FORMAT_R16G16_FLOAT);
        make(Result, res.w, res.h, VK_FORMAT_R8G8B8A8_UNORM, FFXM_SURFACE_FORMAT_R8G8B8A8_UNORM);
        make(Scd, 1, 1, VK_FORMAT_R32_UINT, FFXM_SURFACE_FORMAT_R32_UINT);

        const VkDeviceSize imgBytes = static_cast<VkDeviceSize>(res.w) * res.h * 4;
        VulkanTestBuffer staging;
        HARNESS_CHECK(CreateBuffer(device, memProps, imgBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &staging));
        const VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        auto barrier = [&](VkImage img, VkImageLayout oldL, VkImageLayout newL, VkAccessFlags src, VkAccessFlags dst) {
            VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = img; b.subresourceRange = range;
            b.oldLayout = oldL; b.newLayout = newL;
            b.srcAccessMask = src; b.dstAccessMask = dst;
            s_pfnCmdPipelineBarrier(cmdBuffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        };

        // Upload 2 shifted textured frames (96 px pan -> forces active OF + FI work every frame!)
        auto uploadFrame = [&](Target dst, double ox) {
            uint8_t* p = static_cast<uint8_t*>(staging.mapped);
            for (uint32_t y = 0; y < res.h; ++y)
                for (uint32_t x = 0; x < res.w; ++x)
                    worldColor(x + ox, y, 0, &p[(static_cast<size_t>(y) * res.w + x) * 4]);
            VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            s_pfnBeginCommandBuffer(cmdBuffer, &bi);
            barrier(images[dst].image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
            VkBufferImageCopy up = {};
            up.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            up.imageExtent = {res.w, res.h, 1};
            s_pfnCmdCopyBufferToImage(cmdBuffer, staging.buffer, images[dst].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &up);
            barrier(images[dst].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                    VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
            s_pfnEndCommandBuffer(cmdBuffer);
            VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
            si.commandBufferCount = 1; si.pCommandBuffers = &cmdBuffer;
            s_pfnQueueSubmit(queue, 1, &si, VK_NULL_HANDLE);
            s_pfnQueueWaitIdle(queue);
            pfnResetCommandBuffer(cmdBuffer, 0);
        };
        uploadFrame(Color0, 0.0);
        uploadFrame(Color1, 96.0);
        {
            VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            s_pfnBeginCommandBuffer(cmdBuffer, &bi);
            for (Target id : {Depth, Motion, PackedDepth, Flow, Result, Scd}) {
                barrier(images[id].image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
                VkClearColorValue cv = {};
                if (id == Depth) cv.float32[0] = 0.5f;
                if (id == PackedDepth) { float d = 0.5f; std::memcpy(&cv.uint32[0], &d, 4); }
                clearImage(cmdBuffer, images[id].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cv, 1, &range);
                barrier(images[id].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                        VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
            }
            s_pfnEndCommandBuffer(cmdBuffer);
            VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
            si.commandBufferCount = 1; si.pCommandBuffers = &cmdBuffer;
            s_pfnQueueSubmit(queue, 1, &si, VK_NULL_HANDLE);
            s_pfnQueueWaitIdle(queue);
            pfnResetCommandBuffer(cmdBuffer, 0);
        }

        constexpr int warmup = 40, measure = 160;
        std::vector<double> ofMs, fiMs, totMs;
        ofMs.reserve(measure); fiMs.reserve(measure); totMs.reserve(measure);
        for (int f = 0; f < warmup + measure; ++f) {
            const FfxmResource& col = (f & 1) ? resources[Color1] : resources[Color0];
            VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            s_pfnBeginCommandBuffer(cmdBuffer, &bi);
            pfnCmdResetQueryPool(cmdBuffer, qp, 0, 4);
            pfnCmdWriteTimestamp(cmdBuffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, qp, 0);

            FfxmOpticalflowDispatchDescription of = {};
            of.commandList = cmdBuffer;
            of.color = col;
            of.opticalFlowVector = resources[Flow];
            of.opticalFlowSCD = resources[Scd];
            of.reset = (f == 0);
            HARNESS_CHECK(ffxmOpticalflowContextDispatch(flow.get(), &of) == FFXM_OK);

            pfnCmdWriteTimestamp(cmdBuffer, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qp, 1);

            FfxmFrameInterpolationDispatchDescription fi = {};
            fi.commandList = cmdBuffer;
            fi.currentBackBuffer = col;
            fi.currentInterpolatedOutput = resources[Result];
            fi.opticalFlowVector = resources[Flow];
            fi.dilatedDepth = resources[Depth];
            fi.dilatedMotionVectors = resources[Motion];
            fi.reconstructedPrevNearestDepth = resources[PackedDepth];
            fi.sceneChangeDetection = resources[Scd];
            fi.interpolationTime = 0.5f;
            fi.reset = (f == 0);
            HARNESS_CHECK(ffxmFrameInterpolationContextDispatch(interp.get(), &fi) == FFXM_OK);

            pfnCmdWriteTimestamp(cmdBuffer, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qp, 2);
            s_pfnEndCommandBuffer(cmdBuffer);
            VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
            si.commandBufferCount = 1; si.pCommandBuffers = &cmdBuffer;
            s_pfnQueueSubmit(queue, 1, &si, VK_NULL_HANDLE);
            s_pfnQueueWaitIdle(queue);
            pfnResetCommandBuffer(cmdBuffer, 0);

            if (f >= warmup) {
                uint64_t ts[3] = {};
                HARNESS_CHECK(pfnGetQueryPoolResults(device, qp, 0, 3, sizeof(ts), ts, sizeof(uint64_t),
                                                     VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS);
                ofMs.push_back(static_cast<double>(ts[1] - ts[0]) * nsPerTick * 1e-6);
                fiMs.push_back(static_cast<double>(ts[2] - ts[1]) * nsPerTick * 1e-6);
                totMs.push_back(static_cast<double>(ts[2] - ts[0]) * nsPerTick * 1e-6);
            }
        }
        std::sort(ofMs.begin(), ofMs.end());
        std::sort(fiMs.begin(), fiMs.end());
        std::sort(totMs.begin(), totMs.end());
        std::cout << res.w << "x" << res.h
                  << " | OF median: " << std::fixed << std::setprecision(3) << ofMs[measure / 2] << " ms"
                  << " | FI median: " << fiMs[measure / 2] << " ms"
                  << " | TOTAL median: " << totMs[measure / 2] << " ms"
                  << " (p95 " << totMs[static_cast<size_t>(measure * 0.95)] << " ms)"
                  << std::endl;

        DestroyBuffer(device, &staging);
        for (int i = 0; i < Count; ++i) DestroyImage(device, &images[i]);
        HARNESS_CHECK(ffxmFrameInterpolationContextDestroy(interp.get()) == FFXM_OK);
        HARNESS_CHECK(ffxmOpticalflowContextDestroy(flow.get()) == FFXM_OK);
    }

    pfnDestroyQueryPool(device, qp, nullptr);
}

} // namespace
