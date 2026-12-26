#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "vk_upscaler.hpp"

#include "generated/composite_frag_spv.hpp"
#include "generated/composite_vert_spv.hpp"
#include "generated/fg_ui_overlay_frag_spv.hpp"
#include "generated/fsr_reactive_comp_spv.hpp"
#include "generated/up_post_comp_spv.hpp"

#include <FidelityFX/host/backends/vk/ffx_vk.h>

// We manage Vulkan swapchain presentation directly (no FfxSwapchain proxy needed),
// so satisfy ffx_vk.cpp's internal reference without pulling in Windows-coupled swapchain proxy code.
extern "C" FfxErrorCode ffxSetFrameGenerationConfigToSwapchainVK(FfxFrameGenerationConfig const*)
{
    return FFX_ERROR_INVALID_ARGUMENT;
}

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <unistd.h>

#ifndef GL_READ_FRAMEBUFFER
#define GL_READ_FRAMEBUFFER                0x8CA8
#define GL_DRAW_FRAMEBUFFER                0x8CA9
#define GL_READ_FRAMEBUFFER_BINDING        0x8CAA
#define GL_DRAW_FRAMEBUFFER_BINDING        0x8CA6
#define GL_COLOR_ATTACHMENT0               0x8CE0
#define GL_FRAMEBUFFER_COMPLETE            0x8CD5
#define GL_RGBA16F                         0x881A
#define GL_RGBA8                           0x8058
#define GL_R32F                            0x822E
#define GL_RG16F                           0x822F
#define GL_RG                              0x8227
#define GL_HALF_FLOAT                      0x140B
#endif
#ifndef GL_NUM_EXTENSIONS
#define GL_NUM_EXTENSIONS                  0x821D
#endif
#ifndef GL_NUM_DEVICE_UUIDS_EXT
#define GL_NUM_DEVICE_UUIDS_EXT            0x9596
#define GL_DEVICE_UUID_EXT                 0x9597
#define GL_DRIVER_UUID_EXT                 0x9598
#define GL_UUID_SIZE_EXT                   16
#endif
#ifndef GL_HANDLE_TYPE_OPAQUE_FD_EXT
#define GL_HANDLE_TYPE_OPAQUE_FD_EXT       0x9586
#define GL_DEDICATED_MEMORY_OBJECT_EXT     0x9581
#define GL_TEXTURE_TILING_EXT              0x9580
#define GL_OPTIMAL_TILING_EXT              0x9584
#define GL_LAYOUT_GENERAL_EXT              0x958D
#endif

namespace omwlinux
{
    struct VkUpscalerEngine::VkProcs
    {
        PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr = nullptr;
        PFN_vkCreateInstance vkCreateInstance = nullptr;
        PFN_vkDestroyInstance vkDestroyInstance = nullptr;
        PFN_vkEnumerateInstanceExtensionProperties vkEnumerateInstanceExtensionProperties = nullptr;
        PFN_vkEnumeratePhysicalDevices vkEnumeratePhysicalDevices = nullptr;
        PFN_vkGetPhysicalDeviceProperties vkGetPhysicalDeviceProperties = nullptr;
        PFN_vkGetPhysicalDeviceProperties2 vkGetPhysicalDeviceProperties2 = nullptr;
        PFN_vkGetPhysicalDeviceFeatures2 vkGetPhysicalDeviceFeatures2 = nullptr;
        PFN_vkGetPhysicalDeviceImageFormatProperties2 vkGetPhysicalDeviceImageFormatProperties2 = nullptr;
        PFN_vkGetPhysicalDeviceMemoryProperties vkGetPhysicalDeviceMemoryProperties = nullptr;
        PFN_vkGetPhysicalDeviceQueueFamilyProperties vkGetPhysicalDeviceQueueFamilyProperties = nullptr;
        PFN_vkEnumerateDeviceExtensionProperties vkEnumerateDeviceExtensionProperties = nullptr;
        PFN_vkCreateDevice vkCreateDevice = nullptr;
        PFN_vkDestroyDevice vkDestroyDevice = nullptr;
        PFN_vkGetDeviceProcAddr vkGetDeviceProcAddr = nullptr;
        PFN_vkGetDeviceQueue vkGetDeviceQueue = nullptr;
        PFN_vkDeviceWaitIdle vkDeviceWaitIdle = nullptr;
        PFN_vkQueueWaitIdle vkQueueWaitIdle = nullptr;

        PFN_vkDestroySurfaceKHR vkDestroySurfaceKHR = nullptr;
        PFN_vkGetPhysicalDeviceSurfaceSupportKHR vkGetPhysicalDeviceSurfaceSupportKHR = nullptr;
        PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR vkGetPhysicalDeviceSurfaceCapabilitiesKHR = nullptr;
        PFN_vkGetPhysicalDeviceSurfaceFormatsKHR vkGetPhysicalDeviceSurfaceFormatsKHR = nullptr;
        PFN_vkGetPhysicalDeviceSurfacePresentModesKHR vkGetPhysicalDeviceSurfacePresentModesKHR = nullptr;

        PFN_vkCreateSwapchainKHR vkCreateSwapchainKHR = nullptr;
        PFN_vkDestroySwapchainKHR vkDestroySwapchainKHR = nullptr;
        PFN_vkGetSwapchainImagesKHR vkGetSwapchainImagesKHR = nullptr;
        PFN_vkAcquireNextImageKHR vkAcquireNextImageKHR = nullptr;
        PFN_vkQueuePresentKHR vkQueuePresentKHR = nullptr;
        PFN_vkGetMemoryFdKHR vkGetMemoryFdKHR = nullptr;
        PFN_vkGetSemaphoreFdKHR vkGetSemaphoreFdKHR = nullptr;
        PFN_vkSetHdrMetadataEXT vkSetHdrMetadataEXT = nullptr;

        PFN_vkCreateImage vkCreateImage = nullptr;
        PFN_vkDestroyImage vkDestroyImage = nullptr;
        PFN_vkGetImageMemoryRequirements vkGetImageMemoryRequirements = nullptr;
        PFN_vkBindImageMemory vkBindImageMemory = nullptr;
        PFN_vkCreateImageView vkCreateImageView = nullptr;
        PFN_vkDestroyImageView vkDestroyImageView = nullptr;
        PFN_vkCreateBuffer vkCreateBuffer = nullptr;
        PFN_vkDestroyBuffer vkDestroyBuffer = nullptr;
        PFN_vkGetBufferMemoryRequirements vkGetBufferMemoryRequirements = nullptr;
        PFN_vkBindBufferMemory vkBindBufferMemory = nullptr;
        PFN_vkAllocateMemory vkAllocateMemory = nullptr;
        PFN_vkFreeMemory vkFreeMemory = nullptr;
        PFN_vkMapMemory vkMapMemory = nullptr;
        PFN_vkUnmapMemory vkUnmapMemory = nullptr;

        PFN_vkCreateSampler vkCreateSampler = nullptr;
        PFN_vkDestroySampler vkDestroySampler = nullptr;
        PFN_vkCreateRenderPass vkCreateRenderPass = nullptr;
        PFN_vkDestroyRenderPass vkDestroyRenderPass = nullptr;
        PFN_vkCreateFramebuffer vkCreateFramebuffer = nullptr;
        PFN_vkDestroyFramebuffer vkDestroyFramebuffer = nullptr;
        PFN_vkCreateShaderModule vkCreateShaderModule = nullptr;
        PFN_vkDestroyShaderModule vkDestroyShaderModule = nullptr;
        PFN_vkCreateDescriptorSetLayout vkCreateDescriptorSetLayout = nullptr;
        PFN_vkDestroyDescriptorSetLayout vkDestroyDescriptorSetLayout = nullptr;
        PFN_vkCreatePipelineLayout vkCreatePipelineLayout = nullptr;
        PFN_vkDestroyPipelineLayout vkDestroyPipelineLayout = nullptr;
        PFN_vkCreateGraphicsPipelines vkCreateGraphicsPipelines = nullptr;
        PFN_vkCreateComputePipelines vkCreateComputePipelines = nullptr;
        PFN_vkDestroyPipeline vkDestroyPipeline = nullptr;
        PFN_vkCreateDescriptorPool vkCreateDescriptorPool = nullptr;
        PFN_vkDestroyDescriptorPool vkDestroyDescriptorPool = nullptr;
        PFN_vkAllocateDescriptorSets vkAllocateDescriptorSets = nullptr;
        PFN_vkUpdateDescriptorSets vkUpdateDescriptorSets = nullptr;

        PFN_vkCreateCommandPool vkCreateCommandPool = nullptr;
        PFN_vkDestroyCommandPool vkDestroyCommandPool = nullptr;
        PFN_vkAllocateCommandBuffers vkAllocateCommandBuffers = nullptr;
        PFN_vkResetCommandBuffer vkResetCommandBuffer = nullptr;
        PFN_vkBeginCommandBuffer vkBeginCommandBuffer = nullptr;
        PFN_vkEndCommandBuffer vkEndCommandBuffer = nullptr;
        PFN_vkCmdPipelineBarrier vkCmdPipelineBarrier = nullptr;
        PFN_vkCmdCopyBufferToImage vkCmdCopyBufferToImage = nullptr;
        PFN_vkCmdCopyImageToBuffer vkCmdCopyImageToBuffer = nullptr;
        PFN_vkCmdCopyImage vkCmdCopyImage = nullptr;
        PFN_vkCmdBeginRenderPass vkCmdBeginRenderPass = nullptr;
        PFN_vkCmdEndRenderPass vkCmdEndRenderPass = nullptr;
        PFN_vkCmdBindPipeline vkCmdBindPipeline = nullptr;
        PFN_vkCmdBindDescriptorSets vkCmdBindDescriptorSets = nullptr;
        PFN_vkCmdPushConstants vkCmdPushConstants = nullptr;
        PFN_vkCmdSetViewport vkCmdSetViewport = nullptr;
        PFN_vkCmdSetScissor vkCmdSetScissor = nullptr;
        PFN_vkCmdDraw vkCmdDraw = nullptr;
        PFN_vkCmdDispatch vkCmdDispatch = nullptr;

        PFN_vkCreateSemaphore vkCreateSemaphore = nullptr;
        PFN_vkDestroySemaphore vkDestroySemaphore = nullptr;
        PFN_vkWaitSemaphores vkWaitSemaphores = nullptr;
        PFN_vkCreateFence vkCreateFence = nullptr;
        PFN_vkDestroyFence vkDestroyFence = nullptr;
        PFN_vkWaitForFences vkWaitForFences = nullptr;
        PFN_vkResetFences vkResetFences = nullptr;
        PFN_vkQueueSubmit vkQueueSubmit = nullptr;

#if defined(VK_NV_low_latency2) && defined(VK_KHR_present_id)
        PFN_vkSetLatencySleepModeNV vkSetLatencySleepModeNV = nullptr;
        PFN_vkLatencySleepNV vkLatencySleepNV = nullptr;
        PFN_vkSetLatencyMarkerNV vkSetLatencyMarkerNV = nullptr;
        PFN_vkQueueNotifyOutOfBandNV vkQueueNotifyOutOfBandNV = nullptr;
#endif
    };

    namespace
    {
        constexpr uint64_t kWaitTimeoutNs = 2000000000ULL;

        struct UpPostPushConsts
        {
            uint32_t displayW;
            uint32_t displayH;
            uint32_t renderW;
            uint32_t renderH;
            uint32_t encodeSrgb;
            uint32_t debugView;
            float scaleU;
            float scaleV;
        };

        struct FsrReactivePushConsts
        {
            uint32_t renderW;
            uint32_t renderH;
            uint32_t prevRenderW;
            uint32_t prevRenderH;
            uint32_t depthInverted;
            uint32_t hasPrev;
            float nearPlane;
            float farPlane;
            float emaAlpha;
        };

        struct CompositePushConsts
        {
            float fallbackUiNits;
            float fallbackSdrNits;
            uint32_t flags;
            uint32_t outMode;
            uint32_t debugView;
            float scenePaperWhiteNits;
            float resX;
            float resY;
        };

        struct UiOverlayPushConsts
        {
            float uiWhiteScRgb;
            uint32_t hasUiOverlay;
            uint32_t outMode;
            uint32_t gamma22;
        };

        float Halton(uint32_t index, uint32_t base)
        {
            float f = 1.0f;
            float r = 0.0f;
            while (index > 0)
            {
                f /= static_cast<float>(base);
                r += f * static_cast<float>(index % base);
                index /= base;
            }
            return r;
        }

        void FfxMessageCallback(FfxMsgType type, const wchar_t* msg)
        {
            if (!msg || !msg[0])
                return;
            if (type == FFX_MESSAGE_TYPE_ERROR)
                omwhdr::LogError("[FFX-VK] %ls", msg);
            else
                omwhdr::LogWarn("[FFX-VK] %ls", msg);
        }

        bool HasGlExtension(const GlInteropProcs& gl, const char* target)
        {
            if (gl.glGetIntegerv && gl.glGetStringi && gl.glGetError)
            {
                GLint count = 0;
                while (gl.glGetError() != GL_NO_ERROR) {}
                gl.glGetIntegerv(GL_NUM_EXTENSIONS, &count);
                if (gl.glGetError() == GL_NO_ERROR && count > 0)
                {
                    for (GLint i = 0; i < count; ++i)
                    {
                        const char* ext = reinterpret_cast<const char*>(gl.glGetStringi(GL_EXTENSIONS, static_cast<GLuint>(i)));
                        if (ext && std::strcmp(ext, target) == 0)
                            return true;
                    }
                    return false;
                }
            }
            if (gl.glGetString)
            {
                const char* all = reinterpret_cast<const char*>(gl.glGetString(GL_EXTENSIONS));
                if (!all)
                    return false;
                const size_t tlen = std::strlen(target);
                const char* p = all;
                while ((p = std::strstr(p, target)) != nullptr)
                {
                    const bool startOk = (p == all || p[-1] == ' ');
                    const bool endOk = (p[tlen] == '\0' || p[tlen] == ' ');
                    if (startOk && endOk)
                        return true;
                    p += tlen;
                }
            }
            return false;
        }

        const char* ColorSpaceName(VkColorSpaceKHR cs)
        {
            switch (cs)
            {
            case VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT: return "EXTENDED_SRGB_LINEAR (scRGB)";
            case VK_COLOR_SPACE_HDR10_ST2084_EXT:         return "HDR10_ST2084 (BT.2020 PQ)";
            case VK_COLOR_SPACE_SRGB_NONLINEAR_KHR:       return "SRGB_NONLINEAR (SDR)";
            default:                                      return "OTHER";
            }
        }

        const char* PresentModeName(VkPresentModeKHR pm)
        {
            switch (pm)
            {
            case VK_PRESENT_MODE_IMMEDIATE_KHR: return "IMMEDIATE";
            case VK_PRESENT_MODE_MAILBOX_KHR:   return "MAILBOX";
            case VK_PRESENT_MODE_FIFO_KHR:      return "FIFO";
            case VK_PRESENT_MODE_FIFO_RELAXED_KHR: return "FIFO_RELAXED";
            default:                            return "OTHER";
            }
        }

        void SetIdentity4x4(float m[16])
        {
            std::memset(m, 0, sizeof(float) * 16);
            m[0] = m[5] = m[10] = m[15] = 1.0f;
        }

        // Row-major 4x4 multiply: out = a * b (matches Streamline/NGX row-vector convention).
        void Mul4x4(float out[16], const float a[16], const float b[16])
        {
            float r[16]{};
            for (int i = 0; i < 4; ++i)
            {
                for (int j = 0; j < 4; ++j)
                {
                    r[i * 4 + j] =
                        a[i * 4 + 0] * b[0 * 4 + j] +
                        a[i * 4 + 1] * b[1 * 4 + j] +
                        a[i * 4 + 2] * b[2 * 4 + j] +
                        a[i * 4 + 3] * b[3 * 4 + j];
                }
            }
            std::memcpy(out, r, sizeof(r));
        }

        // Gauss-Jordan 4x4 inverse in double precision for numerical stability with reverse-Z matrices.
        bool Invert4x4(float out[16], const float src[16])
        {
            double a[4][8]{};
            for (int r = 0; r < 4; ++r)
            {
                for (int c = 0; c < 4; ++c)
                    a[r][c] = static_cast<double>(src[r * 4 + c]);
                a[r][4 + r] = 1.0;
            }
            for (int col = 0; col < 4; ++col)
            {
                int pivot = col;
                double maxVal = std::abs(a[col][col]);
                for (int r = col + 1; r < 4; ++r)
                {
                    const double v = std::abs(a[r][col]);
                    if (v > maxVal) { maxVal = v; pivot = r; }
                }
                if (maxVal < 1e-12)
                {
                    SetIdentity4x4(out);
                    return false;
                }
                if (pivot != col)
                {
                    for (int k = 0; k < 8; ++k)
                        std::swap(a[col][k], a[pivot][k]);
                }
                const double invDiag = 1.0 / a[col][col];
                for (int k = 0; k < 8; ++k)
                    a[col][k] *= invDiag;
                for (int r = 0; r < 4; ++r)
                {
                    if (r == col) continue;
                    const double f = a[r][col];
                    if (f == 0.0) continue;
                    for (int k = 0; k < 8; ++k)
                        a[r][k] -= f * a[col][k];
                }
            }
            for (int r = 0; r < 4; ++r)
                for (int c = 0; c < 4; ++c)
                    out[r * 4 + c] = static_cast<float>(a[r][4 + c]);
            return true;
        }
    }

    VkUpscalerEngine::~VkUpscalerEngine()
    {
        Shutdown(nullptr);
    }

    const char* VkUpscalerEngine::InteropModeName() const
    {
        switch (m_interopMode)
        {
        case VkInteropMode::ExternalFd: return "GL_EXT_memory_object_fd (zero-copy)";
        case VkInteropMode::CpuStaging: return "CPU staging fallback";
        default:                        return "None";
        }
    }

    const char* VkUpscalerEngine::ActiveUpscalerName() const
    {
        switch (m_lastUpBackend)
        {
        case UpscalerBackend::DlssSr: return "DLSS-SR";
        case UpscalerBackend::Fsr31:  return "FSR 3.1";
        default:                      return "Off";
        }
    }

    const char* VkUpscalerEngine::ActiveFgBackendName() const
    {
        if (m_windowed && m_fgActiveLastFrame)
            return m_fgLastUsedDlssG ? "DLSS-G" : "FSR3-VK";
        if (m_windowed)
            return (m_outMode != 2) ? "HDR" : "SDR";
        return "Headless";
    }

    void VkUpscalerEngine::ComputeHaltonJitter(
        uint64_t frameIndex,
        int renderW,
        int displayW,
        float& outJitterX,
        float& outJitterY)
    {
        const float ratio = (renderW > 0) ? (static_cast<float>(displayW) / static_cast<float>(renderW)) : 1.0f;
        const int phaseCount = std::clamp(static_cast<int>(std::ceil(8.0f * ratio * ratio)), 8, 64);
        const uint32_t idx = static_cast<uint32_t>((frameIndex % static_cast<uint64_t>(phaseCount)) + 1u);
        outJitterX = Halton(idx, 2) - 0.5f;
        outJitterY = Halton(idx, 3) - 0.5f;
    }

    UpscalerBackend VkUpscalerEngine::ResolveUpscalerBackend(UpscalerBackend requested) const
    {
        if (requested == UpscalerBackend::Off)
            return UpscalerBackend::Off;
        if (requested == UpscalerBackend::Auto || requested == UpscalerBackend::DlssSr)
        {
            if (m_dlssSrSupported) return UpscalerBackend::DlssSr;
            if (m_fsrSrSupported)  return UpscalerBackend::Fsr31;
            return UpscalerBackend::Off;
        }
        if (requested == UpscalerBackend::Fsr31)
        {
            if (m_fsrSrSupported)  return UpscalerBackend::Fsr31;
            if (m_dlssSrSupported) return UpscalerBackend::DlssSr;
            return UpscalerBackend::Off;
        }
        return UpscalerBackend::Off;
    }

    void VkUpscalerEngine::ComputeRenderResolution(
        const UpscalerSettings& settings,
        int displayW,
        int displayH,
        int& outRenderW,
        int& outRenderH) const
    {
        const UpscalerBackend resolved = ResolveUpscalerBackend(settings.backend);
        if (displayW <= 0 || displayH <= 0 || resolved == UpscalerBackend::Off)
        {
            outRenderW = displayW;
            outRenderH = displayH;
            return;
        }

        float scale = 1.0f;
        switch (settings.quality)
        {
        case QualityMode::NativeAA:         scale = 1.0f; break;
        case QualityMode::Quality:          scale = 1.0f / 1.5f; break;
        case QualityMode::Balanced:         scale = 1.0f / 1.7f; break;
        case QualityMode::Performance:      scale = 0.5f; break;
        case QualityMode::UltraPerformance: scale = 1.0f / 3.0f; break;
        case QualityMode::Custom:           scale = std::clamp(settings.customScale, 0.33f, 1.0f); break;
        default:                            scale = 1.0f / 1.5f; break;
        }

        int rw = static_cast<int>(std::lround(displayW * scale));
        int rh = static_cast<int>(std::lround(displayH * scale));
        rw = (rw + 1) & ~1;
        rh = (rh + 1) & ~1;
        outRenderW = std::clamp(rw, 64, displayW);
        outRenderH = std::clamp(rh, 64, displayH);
    }

    bool VkUpscalerEngine::ProbeVulkanSurfaceSupport(const SdlVulkanTarget& target, bool allowSoftware)
    {
        if (!target.window || !target.getInstanceExtensions || !target.createSurface)
            return false;

        const bool allowCpu = allowSoftware ||
            (std::getenv("OPENMW_DLSS_FSR_ALLOW_SOFTWARE") != nullptr &&
             std::getenv("OPENMW_DLSS_FSR_ALLOW_SOFTWARE")[0] == '1');

        unsigned int extCount = 0;
        if (!target.getInstanceExtensions(target.window, &extCount, nullptr) || extCount == 0)
            return false;
        std::vector<const char*> exts(extCount);
        if (!target.getInstanceExtensions(target.window, &extCount, exts.data()))
            return false;

        void* lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
        if (!lib)
            return false;

        auto getProc = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(lib, "vkGetInstanceProcAddr"));
        auto createInst = getProc ? reinterpret_cast<PFN_vkCreateInstance>(getProc(VK_NULL_HANDLE, "vkCreateInstance")) : nullptr;
        if (!createInst)
        {
            dlclose(lib);
            return false;
        }

        VkApplicationInfo appInfo{};
        appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        appInfo.pApplicationName = "OpenMW DLSS/FSR Probe";
        appInfo.apiVersion = VK_API_VERSION_1_2;

        VkInstanceCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        ci.pApplicationInfo = &appInfo;
        ci.enabledExtensionCount = static_cast<uint32_t>(exts.size());
        ci.ppEnabledExtensionNames = exts.data();

        VkInstance inst = VK_NULL_HANDLE;
        bool ok = false;
        if (createInst(&ci, nullptr, &inst) == VK_SUCCESS && inst != VK_NULL_HANDLE)
        {
            auto destroyInst = reinterpret_cast<PFN_vkDestroyInstance>(getProc(inst, "vkDestroyInstance"));
            auto destroySurf = reinterpret_cast<PFN_vkDestroySurfaceKHR>(getProc(inst, "vkDestroySurfaceKHR"));
            auto enumDevs = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(getProc(inst, "vkEnumeratePhysicalDevices"));
            auto getProps = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(getProc(inst, "vkGetPhysicalDeviceProperties"));
            auto getQProps = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(getProc(inst, "vkGetPhysicalDeviceQueueFamilyProperties"));
            auto getSurfSupp = reinterpret_cast<PFN_vkGetPhysicalDeviceSurfaceSupportKHR>(getProc(inst, "vkGetPhysicalDeviceSurfaceSupportKHR"));
            auto getSurfFmts = reinterpret_cast<PFN_vkGetPhysicalDeviceSurfaceFormatsKHR>(getProc(inst, "vkGetPhysicalDeviceSurfaceFormatsKHR"));

            VkSurfaceKHR surf = VK_NULL_HANDLE;
            if (target.createSurface(target.window, inst, &surf) && surf != VK_NULL_HANDLE &&
                enumDevs && getProps && getQProps && getSurfSupp && getSurfFmts)
            {
                uint32_t devCount = 0;
                if (enumDevs(inst, &devCount, nullptr) == VK_SUCCESS && devCount > 0)
                {
                    std::vector<VkPhysicalDevice> devs(devCount);
                    if (enumDevs(inst, &devCount, devs.data()) == VK_SUCCESS)
                    {
                        for (VkPhysicalDevice pd : devs)
                        {
                            VkPhysicalDeviceProperties props{};
                            getProps(pd, &props);
                            if (!allowCpu && props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU)
                                continue;
                            uint32_t qCount = 0;
                            getQProps(pd, &qCount, nullptr);
                            std::vector<VkQueueFamilyProperties> qProps(qCount);
                            getQProps(pd, &qCount, qProps.data());
                            bool hasQ = false;
                            for (uint32_t q = 0; q < qCount; ++q)
                            {
                                VkBool32 pres = VK_FALSE;
                                if ((qProps[q].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) ==
                                        (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT) &&
                                    getSurfSupp(pd, q, surf, &pres) == VK_SUCCESS && pres)
                                {
                                    hasQ = true;
                                    break;
                                }
                            }
                            uint32_t fmtCount = 0;
                            if (hasQ && getSurfFmts(pd, surf, &fmtCount, nullptr) == VK_SUCCESS && fmtCount > 0)
                            {
                                ok = true;
                                break;
                            }
                        }
                    }
                }
                if (destroySurf)
                    destroySurf(inst, surf, nullptr);
            }
            if (destroyInst)
                destroyInst(inst, nullptr);
        }

        dlclose(lib);
        return ok;
    }

    bool VkUpscalerEngine::LoadVulkanLibrary()
    {
        if (m_vkLib && m_vk)
            return true;
        m_vkLib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
        if (!m_vkLib)
        {
            omwhdr::LogError("[VK] Failed to dlopen libvulkan.so.1: %s", dlerror());
            return false;
        }
        m_vk = new VkProcs();
        m_vk->vkGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(m_vkLib, "vkGetInstanceProcAddr"));
        if (!m_vk->vkGetInstanceProcAddr)
            return false;

        auto loadG = [&](auto& dst, const char* name) {
            dst = reinterpret_cast<std::remove_reference_t<decltype(dst)>>(
                m_vk->vkGetInstanceProcAddr(VK_NULL_HANDLE, name));
        };
        loadG(m_vk->vkCreateInstance, "vkCreateInstance");
        loadG(m_vk->vkEnumerateInstanceExtensionProperties, "vkEnumerateInstanceExtensionProperties");
        return m_vk->vkCreateInstance != nullptr;
    }

    bool VkUpscalerEngine::CreateInstance(const SdlVulkanTarget* target)
    {
        // Probe NGX before vkCreateInstance so required instance extensions can be enabled.
        m_ngx.ProbeLibrary();

        uint32_t availCount = 0;
        m_vk->vkEnumerateInstanceExtensionProperties(nullptr, &availCount, nullptr);
        std::vector<VkExtensionProperties> avail(availCount);
        if (availCount > 0)
            m_vk->vkEnumerateInstanceExtensionProperties(nullptr, &availCount, avail.data());

        auto hasAvail = [&](const char* name) {
            for (const auto& e : avail)
                if (std::strcmp(e.extensionName, name) == 0)
                    return true;
            return false;
        };

        std::vector<std::string> extStorage;
        auto addIfAvail = [&](const char* name) {
            if (!name || !hasAvail(name))
                return;
            for (const auto& e : extStorage)
                if (e == name)
                    return;
            extStorage.emplace_back(name);
        };

        if (target && target->window && target->getInstanceExtensions && target->createSurface)
        {
            unsigned int sdlCount = 0;
            if (!target->getInstanceExtensions(target->window, &sdlCount, nullptr) || sdlCount == 0)
            {
                omwhdr::LogError("[VK] SDL_Vulkan_GetInstanceExtensions failed.");
                return false;
            }
            std::vector<const char*> sdlExts(sdlCount);
            if (!target->getInstanceExtensions(target->window, &sdlCount, sdlExts.data()))
                return false;
            for (const char* e : sdlExts)
                addIfAvail(e);
            addIfAvail(VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME);
        }

        addIfAvail(VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME);
        addIfAvail(VK_KHR_EXTERNAL_MEMORY_CAPABILITIES_EXTENSION_NAME);
        addIfAvail(VK_KHR_EXTERNAL_SEMAPHORE_CAPABILITIES_EXTENSION_NAME);

        std::vector<std::string> ngxInstExts;
        if (m_ngx.IsLibraryLoaded() && m_ngx.QueryInstanceExtensions(ngxInstExts))
        {
            for (const auto& e : ngxInstExts)
                addIfAvail(e.c_str());
        }

        std::vector<const char*> extPtrs;
        extPtrs.reserve(extStorage.size());
        for (const auto& e : extStorage)
            extPtrs.push_back(e.c_str());

        VkApplicationInfo appInfo{};
        appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        appInfo.pApplicationName = "OpenMW DLSS & FSR";
        appInfo.applicationVersion = VK_MAKE_VERSION(1, 0, 0);
        appInfo.pEngineName = "OpenMW";
        appInfo.engineVersion = VK_MAKE_VERSION(0, 51, 0);
        appInfo.apiVersion = VK_API_VERSION_1_3;

        VkInstanceCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        ci.pApplicationInfo = &appInfo;
        ci.enabledExtensionCount = static_cast<uint32_t>(extPtrs.size());
        ci.ppEnabledExtensionNames = extPtrs.data();

        VkResult r = m_vk->vkCreateInstance(&ci, nullptr, &m_instance);
        if (r != VK_SUCCESS)
        {
            // Retry with Vulkan 1.2 if driver loader doesn't expose 1.3
            appInfo.apiVersion = VK_API_VERSION_1_2;
            r = m_vk->vkCreateInstance(&ci, nullptr, &m_instance);
        }
        if (r != VK_SUCCESS)
        {
            omwhdr::LogError("[VK] vkCreateInstance failed (%d)", static_cast<int>(r));
            return false;
        }

        auto loadI = [&](auto& dst, const char* name) {
            dst = reinterpret_cast<std::remove_reference_t<decltype(dst)>>(
                m_vk->vkGetInstanceProcAddr(m_instance, name));
        };
        loadI(m_vk->vkDestroyInstance, "vkDestroyInstance");
        loadI(m_vk->vkEnumeratePhysicalDevices, "vkEnumeratePhysicalDevices");
        loadI(m_vk->vkGetPhysicalDeviceProperties, "vkGetPhysicalDeviceProperties");
        loadI(m_vk->vkGetPhysicalDeviceProperties2, "vkGetPhysicalDeviceProperties2");
        loadI(m_vk->vkGetPhysicalDeviceFeatures2, "vkGetPhysicalDeviceFeatures2");
        loadI(m_vk->vkGetPhysicalDeviceImageFormatProperties2, "vkGetPhysicalDeviceImageFormatProperties2");
        loadI(m_vk->vkGetPhysicalDeviceMemoryProperties, "vkGetPhysicalDeviceMemoryProperties");
        loadI(m_vk->vkGetPhysicalDeviceQueueFamilyProperties, "vkGetPhysicalDeviceQueueFamilyProperties");
        loadI(m_vk->vkEnumerateDeviceExtensionProperties, "vkEnumerateDeviceExtensionProperties");
        loadI(m_vk->vkCreateDevice, "vkCreateDevice");
        loadI(m_vk->vkGetDeviceProcAddr, "vkGetDeviceProcAddr");
        loadI(m_vk->vkDestroySurfaceKHR, "vkDestroySurfaceKHR");
        loadI(m_vk->vkGetPhysicalDeviceSurfaceSupportKHR, "vkGetPhysicalDeviceSurfaceSupportKHR");
        loadI(m_vk->vkGetPhysicalDeviceSurfaceCapabilitiesKHR, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
        loadI(m_vk->vkGetPhysicalDeviceSurfaceFormatsKHR, "vkGetPhysicalDeviceSurfaceFormatsKHR");
        loadI(m_vk->vkGetPhysicalDeviceSurfacePresentModesKHR, "vkGetPhysicalDeviceSurfacePresentModesKHR");

        if (target && target->window && target->createSurface)
        {
            if (!target->createSurface(target->window, m_instance, &m_surface) || m_surface == VK_NULL_HANDLE)
            {
                omwhdr::LogError("[VK] SDL_Vulkan_CreateSurface failed.");
                return false;
            }
        }
        return true;
    }

    bool VkUpscalerEngine::SelectDeviceAndCreate(const GlInteropProcs& gl, bool windowed)
    {
        uint32_t devCount = 0;
        m_vk->vkEnumeratePhysicalDevices(m_instance, &devCount, nullptr);
        if (devCount == 0)
        {
            omwhdr::LogError("[VK] No Vulkan physical devices found.");
            return false;
        }
        std::vector<VkPhysicalDevice> devs(devCount);
        m_vk->vkEnumeratePhysicalDevices(m_instance, &devCount, devs.data());

        // Query OpenGL device + driver UUIDs (required for GL_EXT_memory_object_fd interop)
        std::vector<std::array<uint8_t, GL_UUID_SIZE_EXT>> glDeviceUuids;
        std::array<uint8_t, GL_UUID_SIZE_EXT> glDriverUuid{};
        bool hasGlUuids = false;

        if (HasGlExtension(gl, "GL_EXT_memory_object") &&
            gl.glGetUnsignedBytei_vEXT && gl.glGetUnsignedBytevEXT && gl.glGetIntegerv && gl.glGetError)
        {
            GLint numUuids = 0;
            while (gl.glGetError() != GL_NO_ERROR) {}
            gl.glGetIntegerv(GL_NUM_DEVICE_UUIDS_EXT, &numUuids);
            if (gl.glGetError() == GL_NO_ERROR && numUuids > 0 && numUuids <= 16)
            {
                gl.glGetUnsignedBytevEXT(GL_DRIVER_UUID_EXT, glDriverUuid.data());
                if (gl.glGetError() == GL_NO_ERROR)
                {
                    bool driverNonZero = false;
                    for (uint8_t b : glDriverUuid)
                        if (b != 0) { driverNonZero = true; break; }
                    if (driverNonZero)
                    {
                        for (GLint i = 0; i < numUuids; ++i)
                        {
                            std::array<uint8_t, GL_UUID_SIZE_EXT> u{};
                            gl.glGetUnsignedBytei_vEXT(GL_DEVICE_UUID_EXT, static_cast<GLuint>(i), u.data());
                            if (gl.glGetError() == GL_NO_ERROR)
                            {
                                bool nz = false;
                                for (uint8_t b : u)
                                    if (b != 0) { nz = true; break; }
                                if (nz)
                                    glDeviceUuids.push_back(u);
                            }
                        }
                        hasGlUuids = !glDeviceUuids.empty();
                    }
                }
            }
        }

        const bool allowCpu = m_allowSoftware || !windowed ||
            (std::getenv("OPENMW_DLSS_FSR_ALLOW_SOFTWARE") != nullptr &&
             std::getenv("OPENMW_DLSS_FSR_ALLOW_SOFTWARE")[0] == '1');

        m_glUuidMatched = false;
        VkPhysicalDevice chosen = VK_NULL_HANDLE;
        uint32_t chosenQueue = 0;
        int bestScore = -1;

        for (VkPhysicalDevice pd : devs)
        {
            VkPhysicalDeviceProperties props{};
            m_vk->vkGetPhysicalDeviceProperties(pd, &props);
            if (!allowCpu && props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU)
                continue;

            uint32_t qCount = 0;
            m_vk->vkGetPhysicalDeviceQueueFamilyProperties(pd, &qCount, nullptr);
            std::vector<VkQueueFamilyProperties> qProps(qCount);
            m_vk->vkGetPhysicalDeviceQueueFamilyProperties(pd, &qCount, qProps.data());

            uint32_t qIdx = UINT32_MAX;
            for (uint32_t i = 0; i < qCount; ++i)
            {
                const bool hasGC = (qProps[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) ==
                                   (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT);
                if (!hasGC)
                    continue;
                if (windowed)
                {
                    VkBool32 pres = VK_FALSE;
                    if (m_vk->vkGetPhysicalDeviceSurfaceSupportKHR(pd, i, m_surface, &pres) != VK_SUCCESS || !pres)
                        continue;
                }
                qIdx = i;
                break;
            }
            if (qIdx == UINT32_MAX)
                continue;

            int score = 0;
            if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) score = 300;
            else if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) score = 200;
            else if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU) score = 100;
            else score = 50;

            bool uuidMatched = false;
            if (hasGlUuids && m_vk->vkGetPhysicalDeviceProperties2)
            {
                VkPhysicalDeviceIDProperties idProps{};
                idProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
                VkPhysicalDeviceProperties2 props2{};
                props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
                props2.pNext = &idProps;
                m_vk->vkGetPhysicalDeviceProperties2(pd, &props2);

                const bool drvMatch = (std::memcmp(idProps.driverUUID, glDriverUuid.data(), GL_UUID_SIZE_EXT) == 0);
                bool devMatch = false;
                for (const auto& u : glDeviceUuids)
                {
                    if (std::memcmp(idProps.deviceUUID, u.data(), GL_UUID_SIZE_EXT) == 0)
                    {
                        devMatch = true;
                        break;
                    }
                }
                if (drvMatch && devMatch)
                {
                    uuidMatched = true;
                    score += 1000;
                }
            }

            if (score > bestScore)
            {
                bestScore = score;
                chosen = pd;
                chosenQueue = qIdx;
                m_glUuidMatched = uuidMatched;
            }
        }

        if (chosen == VK_NULL_HANDLE)
        {
            omwhdr::LogError("[VK] No suitable Vulkan GPU with graphics+compute%s found.",
                windowed ? "+present" : "");
            return false;
        }

        m_physDev = chosen;
        m_queueFamily = chosenQueue;
        m_vk->vkGetPhysicalDeviceMemoryProperties(m_physDev, &m_memProps);

        VkPhysicalDeviceProperties props{};
        m_vk->vkGetPhysicalDeviceProperties(m_physDev, &props);
        m_pciVendorId = props.vendorID;
        m_pciDeviceId = props.deviceID;
        omwhdr::LogInfo("[VK] Selected GPU: '%s' (vendor=0x%04X, device=0x%04X, api=%u.%u.%u, uuidMatch=%d, mode=%s)",
            props.deviceName, props.vendorID, props.deviceID,
            VK_API_VERSION_MAJOR(props.apiVersion),
            VK_API_VERSION_MINOR(props.apiVersion),
            VK_API_VERSION_PATCH(props.apiVersion),
            m_glUuidMatched ? 1 : 0,
            windowed ? "Windowed" : "Headless");

        uint32_t extCount = 0;
        m_vk->vkEnumerateDeviceExtensionProperties(m_physDev, nullptr, &extCount, nullptr);
        std::vector<VkExtensionProperties> devExts(extCount);
        if (extCount > 0)
            m_vk->vkEnumerateDeviceExtensionProperties(m_physDev, nullptr, &extCount, devExts.data());

        auto hasDevExt = [&](const char* name) {
            for (const auto& e : devExts)
                if (std::strcmp(e.extensionName, name) == 0)
                    return true;
            return false;
        };

        std::vector<std::string> enabledStorage;
        auto addDevExt = [&](const char* name) {
            if (!name || !hasDevExt(name))
                return;
            for (const auto& e : enabledStorage)
                if (e == name)
                    return;
            enabledStorage.emplace_back(name);
        };

        if (windowed)
        {
            addDevExt(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
            addDevExt(VK_EXT_HDR_METADATA_EXTENSION_NAME);
        }
        addDevExt(VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME);
        addDevExt(VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME);
        addDevExt(VK_KHR_EXTERNAL_SEMAPHORE_EXTENSION_NAME);
        addDevExt(VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME);
        addDevExt(VK_KHR_GET_MEMORY_REQUIREMENTS_2_EXTENSION_NAME);
        addDevExt(VK_KHR_DEDICATED_ALLOCATION_EXTENSION_NAME);
        addDevExt(VK_EXT_SUBGROUP_SIZE_CONTROL_EXTENSION_NAME);
        addDevExt(VK_KHR_SHADER_FLOAT16_INT8_EXTENSION_NAME);
        addDevExt(VK_KHR_16BIT_STORAGE_EXTENSION_NAME);
        addDevExt(VK_KHR_STORAGE_BUFFER_STORAGE_CLASS_EXTENSION_NAME);

        // Query NGX DLSS-SR + DLSS-G device extension requirements on NVIDIA GPUs
        bool ngxDeviceSupported = false;
        std::vector<std::string> ngxDevExts;
        if (m_ngx.IsLibraryLoaded() && props.vendorID == 0x10DEu)
        {
            ngxDeviceSupported = m_ngx.QueryDeviceSupportAndExtensions(m_instance, m_physDev, ngxDevExts);
            if (ngxDeviceSupported)
            {
                for (const auto& e : ngxDevExts)
                    addDevExt(e.c_str());
#ifdef VK_NV_optical_flow
                addDevExt(VK_NV_OPTICAL_FLOW_EXTENSION_NAME);
#endif
            }
        }

        // Check VK_KHR_present_id + VK_NV_low_latency2 for native Reflex on windowed swapchain
#if defined(VK_NV_low_latency2) && defined(VK_KHR_present_id)
        bool wantLowLatency2 = false;
        if (windowed && hasDevExt(VK_KHR_PRESENT_ID_EXTENSION_NAME) && hasDevExt(VK_NV_LOW_LATENCY_2_EXTENSION_NAME))
            wantLowLatency2 = true;
#endif

        // Query supported device features and enable only what the GPU actually supports
        VkPhysicalDeviceVulkan11Features sup11{};
        sup11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
        VkPhysicalDeviceVulkan12Features sup12{};
        sup12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
        VkPhysicalDeviceVulkan13Features sup13{};
        sup13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
#if defined(VK_NV_low_latency2) && defined(VK_KHR_present_id)
        VkPhysicalDevicePresentIdFeaturesKHR supPresId{};
        supPresId.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR;
#endif
        VkPhysicalDeviceFeatures2 sup2{};
        sup2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;

        const bool api12 = (props.apiVersion >= VK_API_VERSION_1_2);
        const bool api13 = (props.apiVersion >= VK_API_VERSION_1_3);
        void** supTail = &sup2.pNext;
        if (api12)
        {
            *supTail = &sup11; supTail = &sup11.pNext;
            *supTail = &sup12; supTail = &sup12.pNext;
            if (api13)
            {
                *supTail = &sup13; supTail = &sup13.pNext;
            }
        }
#if defined(VK_NV_low_latency2) && defined(VK_KHR_present_id)
        if (wantLowLatency2)
        {
            *supTail = &supPresId; supTail = &supPresId.pNext;
        }
#endif
        if (m_vk->vkGetPhysicalDeviceFeatures2)
            m_vk->vkGetPhysicalDeviceFeatures2(m_physDev, &sup2);

        m_lowLatency2Supported = false;
#if defined(VK_NV_low_latency2) && defined(VK_KHR_present_id)
        if (wantLowLatency2 && api12 && sup12.timelineSemaphore && supPresId.presentId)
        {
            addDevExt(VK_KHR_PRESENT_ID_EXTENSION_NAME);
            addDevExt(VK_NV_LOW_LATENCY_2_EXTENSION_NAME);
            m_lowLatency2Supported = true;
        }
#endif

        std::vector<const char*> enabledPtrs;
        enabledPtrs.reserve(enabledStorage.size());
        for (const auto& e : enabledStorage)
            enabledPtrs.push_back(e.c_str());

        VkPhysicalDeviceFeatures2 en2{};
        en2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        en2.features.shaderStorageImageReadWithoutFormat = sup2.features.shaderStorageImageReadWithoutFormat;
        en2.features.shaderStorageImageWriteWithoutFormat = sup2.features.shaderStorageImageWriteWithoutFormat;
        en2.features.shaderInt16 = sup2.features.shaderInt16;
        en2.features.shaderImageGatherExtended = sup2.features.shaderImageGatherExtended;

        VkPhysicalDeviceVulkan11Features en11{};
        en11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
        en11.storageBuffer16BitAccess = sup11.storageBuffer16BitAccess;
        en11.uniformAndStorageBuffer16BitAccess = sup11.uniformAndStorageBuffer16BitAccess;

        VkPhysicalDeviceVulkan12Features en12{};
        en12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
        en12.shaderFloat16 = sup12.shaderFloat16;
        en12.bufferDeviceAddress = sup12.bufferDeviceAddress;
        en12.timelineSemaphore = sup12.timelineSemaphore;

        VkPhysicalDeviceVulkan13Features en13{};
        en13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
        en13.subgroupSizeControl = sup13.subgroupSizeControl;
        en13.computeFullSubgroups = sup13.computeFullSubgroups;

#if defined(VK_NV_low_latency2) && defined(VK_KHR_present_id)
        VkPhysicalDevicePresentIdFeaturesKHR enPresId{};
        enPresId.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR;
        enPresId.presentId = VK_TRUE;
#endif

        void** enTail = &en2.pNext;
        if (api12)
        {
            *enTail = &en11; enTail = &en11.pNext;
            *enTail = &en12; enTail = &en12.pNext;
            if (api13)
            {
                *enTail = &en13; enTail = &en13.pNext;
            }
        }
#if defined(VK_NV_low_latency2) && defined(VK_KHR_present_id)
        if (m_lowLatency2Supported)
        {
            *enTail = &enPresId; enTail = &enPresId.pNext;
        }
#endif

        uint32_t qfCount = 0;
        m_vk->vkGetPhysicalDeviceQueueFamilyProperties(m_physDev, &qfCount, nullptr);
        std::vector<VkQueueFamilyProperties> qfProps(qfCount);
        if (qfCount > 0)
            m_vk->vkGetPhysicalDeviceQueueFamilyProperties(m_physDev, &qfCount, qfProps.data());
        const uint32_t maxQueues = (m_queueFamily < qfCount) ? qfProps[m_queueFamily].queueCount : 1u;
        const uint32_t reqQueueCount = (windowed && maxQueues >= 2u) ? 2u : 1u;

        const float prios[2] = { 1.0f, 1.0f };
        VkDeviceQueueCreateInfo qci{};
        qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        qci.queueFamilyIndex = m_queueFamily;
        qci.queueCount = reqQueueCount;
        qci.pQueuePriorities = prios;

        VkDeviceCreateInfo dci{};
        dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
        dci.pNext = &en2;
        dci.queueCreateInfoCount = 1;
        dci.pQueueCreateInfos = &qci;
        dci.enabledExtensionCount = static_cast<uint32_t>(enabledPtrs.size());
        dci.ppEnabledExtensionNames = enabledPtrs.data();

        VkResult r = m_vk->vkCreateDevice(m_physDev, &dci, nullptr, &m_device);
        if (r != VK_SUCCESS)
        {
            omwhdr::LogError("[VK] vkCreateDevice failed (%d)", static_cast<int>(r));
            return false;
        }

        auto loadD = [&](auto& dst, const char* name) {
            dst = reinterpret_cast<std::remove_reference_t<decltype(dst)>>(
                m_vk->vkGetDeviceProcAddr(m_device, name));
        };
        loadD(m_vk->vkDestroyDevice, "vkDestroyDevice");
        loadD(m_vk->vkGetDeviceQueue, "vkGetDeviceQueue");
        loadD(m_vk->vkDeviceWaitIdle, "vkDeviceWaitIdle");
        loadD(m_vk->vkQueueWaitIdle, "vkQueueWaitIdle");
        loadD(m_vk->vkCreateSwapchainKHR, "vkCreateSwapchainKHR");
        loadD(m_vk->vkDestroySwapchainKHR, "vkDestroySwapchainKHR");
        loadD(m_vk->vkGetSwapchainImagesKHR, "vkGetSwapchainImagesKHR");
        loadD(m_vk->vkAcquireNextImageKHR, "vkAcquireNextImageKHR");
        loadD(m_vk->vkQueuePresentKHR, "vkQueuePresentKHR");
        loadD(m_vk->vkGetMemoryFdKHR, "vkGetMemoryFdKHR");
        loadD(m_vk->vkGetSemaphoreFdKHR, "vkGetSemaphoreFdKHR");
        loadD(m_vk->vkSetHdrMetadataEXT, "vkSetHdrMetadataEXT");

        loadD(m_vk->vkCreateImage, "vkCreateImage");
        loadD(m_vk->vkDestroyImage, "vkDestroyImage");
        loadD(m_vk->vkGetImageMemoryRequirements, "vkGetImageMemoryRequirements");
        loadD(m_vk->vkBindImageMemory, "vkBindImageMemory");
        loadD(m_vk->vkCreateImageView, "vkCreateImageView");
        loadD(m_vk->vkDestroyImageView, "vkDestroyImageView");
        loadD(m_vk->vkCreateBuffer, "vkCreateBuffer");
        loadD(m_vk->vkDestroyBuffer, "vkDestroyBuffer");
        loadD(m_vk->vkGetBufferMemoryRequirements, "vkGetBufferMemoryRequirements");
        loadD(m_vk->vkBindBufferMemory, "vkBindBufferMemory");
        loadD(m_vk->vkAllocateMemory, "vkAllocateMemory");
        loadD(m_vk->vkFreeMemory, "vkFreeMemory");
        loadD(m_vk->vkMapMemory, "vkMapMemory");
        loadD(m_vk->vkUnmapMemory, "vkUnmapMemory");

        loadD(m_vk->vkCreateSampler, "vkCreateSampler");
        loadD(m_vk->vkDestroySampler, "vkDestroySampler");
        loadD(m_vk->vkCreateRenderPass, "vkCreateRenderPass");
        loadD(m_vk->vkDestroyRenderPass, "vkDestroyRenderPass");
        loadD(m_vk->vkCreateFramebuffer, "vkCreateFramebuffer");
        loadD(m_vk->vkDestroyFramebuffer, "vkDestroyFramebuffer");
        loadD(m_vk->vkCreateShaderModule, "vkCreateShaderModule");
        loadD(m_vk->vkDestroyShaderModule, "vkDestroyShaderModule");
        loadD(m_vk->vkCreateDescriptorSetLayout, "vkCreateDescriptorSetLayout");
        loadD(m_vk->vkDestroyDescriptorSetLayout, "vkDestroyDescriptorSetLayout");
        loadD(m_vk->vkCreatePipelineLayout, "vkCreatePipelineLayout");
        loadD(m_vk->vkDestroyPipelineLayout, "vkDestroyPipelineLayout");
        loadD(m_vk->vkCreateGraphicsPipelines, "vkCreateGraphicsPipelines");
        loadD(m_vk->vkCreateComputePipelines, "vkCreateComputePipelines");
        loadD(m_vk->vkDestroyPipeline, "vkDestroyPipeline");
        loadD(m_vk->vkCreateDescriptorPool, "vkCreateDescriptorPool");
        loadD(m_vk->vkDestroyDescriptorPool, "vkDestroyDescriptorPool");
        loadD(m_vk->vkAllocateDescriptorSets, "vkAllocateDescriptorSets");
        loadD(m_vk->vkUpdateDescriptorSets, "vkUpdateDescriptorSets");

        loadD(m_vk->vkCreateCommandPool, "vkCreateCommandPool");
        loadD(m_vk->vkDestroyCommandPool, "vkDestroyCommandPool");
        loadD(m_vk->vkAllocateCommandBuffers, "vkAllocateCommandBuffers");
        loadD(m_vk->vkResetCommandBuffer, "vkResetCommandBuffer");
        loadD(m_vk->vkBeginCommandBuffer, "vkBeginCommandBuffer");
        loadD(m_vk->vkEndCommandBuffer, "vkEndCommandBuffer");
        loadD(m_vk->vkCmdPipelineBarrier, "vkCmdPipelineBarrier");
        loadD(m_vk->vkCmdCopyBufferToImage, "vkCmdCopyBufferToImage");
        loadD(m_vk->vkCmdCopyImageToBuffer, "vkCmdCopyImageToBuffer");
        loadD(m_vk->vkCmdCopyImage, "vkCmdCopyImage");
        loadD(m_vk->vkCmdBeginRenderPass, "vkCmdBeginRenderPass");
        loadD(m_vk->vkCmdEndRenderPass, "vkCmdEndRenderPass");
        loadD(m_vk->vkCmdBindPipeline, "vkCmdBindPipeline");
        loadD(m_vk->vkCmdBindDescriptorSets, "vkCmdBindDescriptorSets");
        loadD(m_vk->vkCmdPushConstants, "vkCmdPushConstants");
        loadD(m_vk->vkCmdSetViewport, "vkCmdSetViewport");
        loadD(m_vk->vkCmdSetScissor, "vkCmdSetScissor");
        loadD(m_vk->vkCmdDraw, "vkCmdDraw");
        loadD(m_vk->vkCmdDispatch, "vkCmdDispatch");

        loadD(m_vk->vkCreateSemaphore, "vkCreateSemaphore");
        loadD(m_vk->vkDestroySemaphore, "vkDestroySemaphore");
        loadD(m_vk->vkWaitSemaphores, "vkWaitSemaphores");
        loadD(m_vk->vkCreateFence, "vkCreateFence");
        loadD(m_vk->vkDestroyFence, "vkDestroyFence");
        loadD(m_vk->vkWaitForFences, "vkWaitForFences");
        loadD(m_vk->vkResetFences, "vkResetFences");
        loadD(m_vk->vkQueueSubmit, "vkQueueSubmit");

#if defined(VK_NV_low_latency2) && defined(VK_KHR_present_id)
        if (m_lowLatency2Supported)
        {
            loadD(m_vk->vkSetLatencySleepModeNV, "vkSetLatencySleepModeNV");
            loadD(m_vk->vkLatencySleepNV, "vkLatencySleepNV");
            loadD(m_vk->vkSetLatencyMarkerNV, "vkSetLatencyMarkerNV");
            loadD(m_vk->vkQueueNotifyOutOfBandNV, "vkQueueNotifyOutOfBandNV");
            if (!m_vk->vkSetLatencySleepModeNV || !m_vk->vkLatencySleepNV || !m_vk->vkWaitSemaphores)
                m_lowLatency2Supported = false;
        }
#endif

        m_vk->vkGetDeviceQueue(m_device, m_queueFamily, 0, &m_queue);
        if (reqQueueCount >= 2u)
        {
            m_vk->vkGetDeviceQueue(m_device, m_queueFamily, 1, &m_presentQueue);
#if defined(VK_NV_low_latency2) && defined(VK_KHR_present_id)
            if (m_lowLatency2Supported && m_vk->vkQueueNotifyOutOfBandNV)
            {
                VkOutOfBandQueueTypeInfoNV oob{ VK_STRUCTURE_TYPE_OUT_OF_BAND_QUEUE_TYPE_INFO_NV, nullptr, VK_OUT_OF_BAND_QUEUE_TYPE_PRESENT_NV };
                m_vk->vkQueueNotifyOutOfBandNV(m_presentQueue, &oob);
            }
#endif
        }
        else
        {
            m_presentQueue = m_queue;
        }

        VkCommandPoolCreateInfo cpci{};
        cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        cpci.queueFamilyIndex = m_queueFamily;
        if (m_vk->vkCreateCommandPool(m_device, &cpci, nullptr, &m_cmdPool) != VK_SUCCESS)
            return false;

        VkCommandBuffer bufs[2]{};
        VkCommandBufferAllocateInfo cbai{};
        cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cbai.commandPool = m_cmdPool;
        cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cbai.commandBufferCount = 2;
        if (m_vk->vkAllocateCommandBuffers(m_device, &cbai, bufs) != VK_SUCCESS)
            return false;
        m_upCmdBuf = bufs[0];
        m_presCmdBuf = bufs[1];

        VkFenceCreateInfo fci{};
        fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        if (m_vk->vkCreateFence(m_device, &fci, nullptr, &m_upFence) != VK_SUCCESS ||
            m_vk->vkCreateFence(m_device, &fci, nullptr, &m_presFence) != VK_SUCCESS)
            return false;

        VkSemaphoreCreateInfo sci{};
        sci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        if (m_vk->vkCreateSemaphore(m_device, &sci, nullptr, &m_imgAvailSem) != VK_SUCCESS)
            return false;

        // Initialize NVIDIA NGX Vulkan DLSS-SR + DLSS-G if supported on this GPU
        if (ngxDeviceSupported)
        {
            m_ngx.Initialize(
                m_instance, m_physDev, m_device,
                m_vk->vkGetInstanceProcAddr, m_vk->vkGetDeviceProcAddr,
                m_pciDeviceId);
            m_dlssSrSupported = m_ngx.IsAvailable();
            m_dlssFgSupported = m_ngx.IsFrameGenAvailable();
            m_dlssFgMaxGenerated = m_ngx.MaxGeneratedFrames();
        }
        else
        {
            m_dlssSrSupported = false;
            m_dlssFgSupported = false;
            m_dlssFgMaxGenerated = 1;
        }

        return InitFfxBackend();
    }

    bool VkUpscalerEngine::InitFfxBackend()
    {
        DestroyFfxBackend();
        constexpr size_t kMaxContexts = 4; // Upscaler + OpticalFlow + FrameInterpolation + SharedResources
        const size_t scratchSize = ffxGetScratchMemorySizeVK(m_physDev, kMaxContexts);
        if (scratchSize == 0)
        {
            omwhdr::LogError("[FFX-VK] ffxGetScratchMemorySizeVK returned 0");
            return false;
        }
        m_ffxScratch.assign(scratchSize, 0);

        VkDeviceContext devCtx{};
        devCtx.vkDevice = m_device;
        devCtx.vkPhysicalDevice = m_physDev;
        devCtx.vkDeviceProcAddr = m_vk->vkGetDeviceProcAddr;

        FfxDevice ffxDev = ffxGetDeviceVK(&devCtx);
        FfxErrorCode rc = ffxGetInterfaceVK(&m_ffxInterface, ffxDev, m_ffxScratch.data(), m_ffxScratch.size(), kMaxContexts);
        if (rc != FFX_OK)
        {
            omwhdr::LogError("[FFX-VK] ffxGetInterfaceVK failed (rc=%d)", static_cast<int>(rc));
            return false;
        }

        rc = m_ffxInterface.fpCreateBackendContext(&m_ffxInterface, FFX_EFFECT_SHAREDRESOURCES, nullptr, &m_ffxSharedCtxId);
        if (rc != FFX_OK)
        {
            omwhdr::LogError("[FFX-VK] fpCreateBackendContext(SHAREDRESOURCES) failed (rc=%d)", static_cast<int>(rc));
            return false;
        }

        m_ffxSharedCtxCreated = true;
        m_ffxBackendReady = true;
        m_fsrSrSupported = true;
        m_fsrFgSupported = true;
        omwhdr::LogInfo("[FFX-VK] AMD FidelityFX SDK v1.1.4 Vulkan backend initialized (FSR 3.1.4 SR + OpticalFlow + FrameInterpolation ready)");
        return true;
    }

    void VkUpscalerEngine::DestroyFfxBackend()
    {
        DestroyFsrFgContexts();
        DestroyFsrUpscalerContext();
        if (m_ffxSharedCtxCreated && m_ffxInterface.fpDestroyBackendContext)
        {
            m_ffxInterface.fpDestroyBackendContext(&m_ffxInterface, m_ffxSharedCtxId);
            m_ffxSharedCtxCreated = false;
        }
        m_ffxBackendReady = false;
        m_fsrSrSupported = false;
        m_fsrFgSupported = false;
        m_ffxInterface = {};
        m_ffxScratch.clear();
    }

    uint32_t VkUpscalerEngine::FindMemoryType(uint32_t typeBits, VkMemoryPropertyFlags props) const
    {
        for (uint32_t i = 0; i < m_memProps.memoryTypeCount; ++i)
        {
            if ((typeBits & (1u << i)) && (m_memProps.memoryTypes[i].propertyFlags & props) == props)
                return i;
        }
        return UINT32_MAX;
    }

    void VkUpscalerEngine::TransitionImage(
        VkCommandBuffer cmd,
        VkImage img,
        VkImageLayout& curLayout,
        VkImageLayout newLayout,
        VkAccessFlags srcAccess,
        VkAccessFlags dstAccess,
        VkPipelineStageFlags srcStage,
        VkPipelineStageFlags dstStage)
    {
        if (!img || curLayout == newLayout)
            return;
        VkImageMemoryBarrier b{};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.srcAccessMask = srcAccess;
        b.dstAccessMask = dstAccess;
        b.oldLayout = curLayout;
        b.newLayout = newLayout;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = img;
        b.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        m_vk->vkCmdPipelineBarrier(cmd, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &b);
        curLayout = newLayout;
    }

    void VkUpscalerEngine::DestroySwapchain()
    {
        StopPacerThread();
        if (!m_device || !m_vk)
            return;
        m_vk->vkDeviceWaitIdle(m_device);
        if (m_reflexSleepSem)
        {
            m_vk->vkDestroySemaphore(m_device, m_reflexSleepSem, nullptr);
            m_reflexSleepSem = VK_NULL_HANDLE;
        }
        m_swapchainLowLatency = false;
        m_appliedReflexMode = -1;
        m_reflexSleepVal = 0;
        for (auto sem : m_renderDoneSems)
            m_vk->vkDestroySemaphore(m_device, sem, nullptr);
        m_renderDoneSems.clear();
        for (auto fb : m_compFramebuffers)
            m_vk->vkDestroyFramebuffer(m_device, fb, nullptr);
        m_compFramebuffers.clear();
        for (auto iv : m_swapViews)
            m_vk->vkDestroyImageView(m_device, iv, nullptr);
        m_swapViews.clear();
        m_swapImages.clear();
        if (m_compPipeline) { m_vk->vkDestroyPipeline(m_device, m_compPipeline, nullptr); m_compPipeline = VK_NULL_HANDLE; }
        if (m_uiOverlayPipeline) { m_vk->vkDestroyPipeline(m_device, m_uiOverlayPipeline, nullptr); m_uiOverlayPipeline = VK_NULL_HANDLE; }
        if (m_compRenderPass) { m_vk->vkDestroyRenderPass(m_device, m_compRenderPass, nullptr); m_compRenderPass = VK_NULL_HANDLE; }
        if (m_uiOverlayRenderPass) { m_vk->vkDestroyRenderPass(m_device, m_uiOverlayRenderPass, nullptr); m_uiOverlayRenderPass = VK_NULL_HANDLE; }
        if (m_swapchain) { m_vk->vkDestroySwapchainKHR(m_device, m_swapchain, nullptr); m_swapchain = VK_NULL_HANDLE; }
    }

    bool VkUpscalerEngine::CreateSwapchainAndRenderPasses(int width, int height, int swapInterval)
    {
        DestroySwapchain();
        if (!m_windowed || !m_surface)
            return true;

        VkSurfaceCapabilitiesKHR caps{};
        if (m_vk->vkGetPhysicalDeviceSurfaceCapabilitiesKHR(m_physDev, m_surface, &caps) != VK_SUCCESS)
            return false;

        m_swapExtent.width = (caps.currentExtent.width != UINT32_MAX)
            ? caps.currentExtent.width
            : std::clamp(static_cast<uint32_t>(std::max(width, 1)), caps.minImageExtent.width, caps.maxImageExtent.width);
        m_swapExtent.height = (caps.currentExtent.height != UINT32_MAX)
            ? caps.currentExtent.height
            : std::clamp(static_cast<uint32_t>(std::max(height, 1)), caps.minImageExtent.height, caps.maxImageExtent.height);
        if (m_swapExtent.width == 0 || m_swapExtent.height == 0)
            return false;

        uint32_t fmtCount = 0;
        m_vk->vkGetPhysicalDeviceSurfaceFormatsKHR(m_physDev, m_surface, &fmtCount, nullptr);
        if (fmtCount == 0)
            return false;
        std::vector<VkSurfaceFormatKHR> fmts(fmtCount);
        m_vk->vkGetPhysicalDeviceSurfaceFormatsKHR(m_physDev, m_surface, &fmtCount, fmts.data());

        auto findFmt = [&](VkFormat f, VkColorSpaceKHR cs) -> bool {
            for (const auto& sf : fmts)
                if (sf.format == f && sf.colorSpace == cs)
                    return true;
            return false;
        };

        const bool disableHdr = (std::getenv("OPENMW_DLSS_FSR_DISABLE_HDR") != nullptr &&
                                 std::getenv("OPENMW_DLSS_FSR_DISABLE_HDR")[0] == '1');

        VkSurfaceFormatKHR chosen = fmts[0];
        m_outMode = 2; // SDR default
        if (!disableHdr && findFmt(VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_COLOR_SPACE_HDR10_ST2084_EXT))
        {
            chosen = { VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_COLOR_SPACE_HDR10_ST2084_EXT };
            m_outMode = 1;
        }
        else if (!disableHdr && findFmt(VK_FORMAT_R16G16B16A16_SFLOAT, VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT))
        {
            chosen = { VK_FORMAT_R16G16B16A16_SFLOAT, VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT };
            m_outMode = 0;
        }
        else
        {
            for (const auto& sf : fmts)
            {
                if (sf.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR &&
                    (sf.format == VK_FORMAT_B8G8R8A8_UNORM || sf.format == VK_FORMAT_R8G8B8A8_UNORM))
                {
                    chosen = sf;
                    break;
                }
            }
        }

        m_swapFormat = chosen.format;
        m_swapColorSpace = chosen.colorSpace;

        // 4 swapchain images give smooth 2x FSR 3.1 FG double-present pacing without stalling acquire.
        uint32_t imgCount = std::max(caps.minImageCount + 1, 4u);
        if (caps.maxImageCount > 0 && imgCount > caps.maxImageCount)
            imgCount = caps.maxImageCount;

        uint32_t pmCount = 0;
        m_vk->vkGetPhysicalDeviceSurfacePresentModesKHR(m_physDev, m_surface, &pmCount, nullptr);
        std::vector<VkPresentModeKHR> pms(pmCount);
        m_vk->vkGetPhysicalDeviceSurfacePresentModesKHR(m_physDev, m_surface, &pmCount, pms.data());
        auto hasPm = [&](VkPresentModeKHR target) {
            for (auto pm : pms)
                if (pm == target)
                    return true;
            return false;
        };

        VkPresentModeKHR pm = VK_PRESENT_MODE_FIFO_KHR;
        if (const char* pmEnv = std::getenv("OPENMW_DLSS_FSR_PRESENT_MODE"); pmEnv && pmEnv[0] != '\0')
        {
            if (std::strcmp(pmEnv, "immediate") == 0 && hasPm(VK_PRESENT_MODE_IMMEDIATE_KHR))
                pm = VK_PRESENT_MODE_IMMEDIATE_KHR;
            else if (std::strcmp(pmEnv, "mailbox") == 0 && hasPm(VK_PRESENT_MODE_MAILBOX_KHR))
                pm = VK_PRESENT_MODE_MAILBOX_KHR;
            else if (std::strcmp(pmEnv, "fifo") == 0)
                pm = VK_PRESENT_MODE_FIFO_KHR;
        }
        else if (swapInterval == 0)
        {
            if (hasPm(VK_PRESENT_MODE_IMMEDIATE_KHR))
                pm = VK_PRESENT_MODE_IMMEDIATE_KHR;
            else if (hasPm(VK_PRESENT_MODE_MAILBOX_KHR))
                pm = VK_PRESENT_MODE_MAILBOX_KHR;
        }

        VkSwapchainCreateInfoKHR sci{};
        sci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
        sci.surface = m_surface;
        sci.minImageCount = imgCount;
        sci.imageFormat = m_swapFormat;
        sci.imageColorSpace = m_swapColorSpace;
        sci.imageExtent = m_swapExtent;
        sci.imageArrayLayers = 1;
        sci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        sci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
        sci.preTransform = caps.currentTransform;
        sci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        sci.presentMode = pm;
        sci.clipped = VK_TRUE;

#if defined(VK_NV_low_latency2) && defined(VK_KHR_present_id)
        VkSwapchainLatencyCreateInfoNV latInfo{};
        latInfo.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_LATENCY_CREATE_INFO_NV;
        latInfo.latencyModeEnable = VK_TRUE;
        if (m_lowLatency2Supported)
            sci.pNext = &latInfo;
#endif

        VkResult scRes = m_vk->vkCreateSwapchainKHR(m_device, &sci, nullptr, &m_swapchain);
        if (scRes != VK_SUCCESS && sci.pNext != nullptr)
        {
            sci.pNext = nullptr;
            scRes = m_vk->vkCreateSwapchainKHR(m_device, &sci, nullptr, &m_swapchain);
        }
        if (scRes != VK_SUCCESS)
        {
            omwhdr::LogError("[VK] vkCreateSwapchainKHR failed.");
            return false;
        }

        m_dlssFgRuntimeFailed = false;
        m_pacerSwapchainOutOfDate.store(false, std::memory_order_relaxed);
#if defined(VK_NV_low_latency2) && defined(VK_KHR_present_id)
        if (m_lowLatency2Supported && sci.pNext != nullptr)
        {
            VkSemaphoreTypeCreateInfo tci{};
            tci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
            tci.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
            tci.initialValue = 0;
            VkSemaphoreCreateInfo tsci{ VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &tci, 0 };
            if (m_vk->vkCreateSemaphore(m_device, &tsci, nullptr, &m_reflexSleepSem) == VK_SUCCESS)
            {
                m_swapchainLowLatency = true;
                m_reflexSleepVal = 0;
                omwhdr::LogInfo("[VK] VK_NV_low_latency2 (NVIDIA Reflex) active on swapchain");
            }
        }
#endif

        if (m_outMode == 1 && m_vk->vkSetHdrMetadataEXT)
        {
            VkHdrMetadataEXT md{};
            md.sType = VK_STRUCTURE_TYPE_HDR_METADATA_EXT;
            md.displayPrimaryRed   = { 0.708f, 0.292f };
            md.displayPrimaryGreen = { 0.170f, 0.797f };
            md.displayPrimaryBlue  = { 0.131f, 0.046f };
            md.whitePoint          = { 0.3127f, 0.3290f };
            md.maxLuminance = 1000.0f;
            md.minLuminance = 0.0001f;
            md.maxContentLightLevel = 1000.0f;
            md.maxFrameAverageLightLevel = 0.0f;
            m_vk->vkSetHdrMetadataEXT(m_device, 1, &m_swapchain, &md);
        }

        uint32_t scImgCount = 0;
        m_vk->vkGetSwapchainImagesKHR(m_device, m_swapchain, &scImgCount, nullptr);
        m_swapImages.resize(scImgCount);
        m_vk->vkGetSwapchainImagesKHR(m_device, m_swapchain, &scImgCount, m_swapImages.data());

        // Composite render pass: 2 color attachments (0 = swapchain backbuffer, 1 = HUD-less target)
        VkAttachmentDescription atts[2]{};
        atts[0].format = m_swapFormat;
        atts[0].samples = VK_SAMPLE_COUNT_1_BIT;
        atts[0].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        atts[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        atts[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        atts[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        atts[0].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        atts[0].finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

        atts[1] = atts[0];
        atts[1].format = (m_outMode == 0) ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM;
        if (m_outMode == 1)
            atts[1].format = VK_FORMAT_A2B10G10R10_UNORM_PACK32;
        atts[1].finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

        VkAttachmentReference refs[2] = {
            { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL },
            { 1, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL }
        };
        VkSubpassDescription sub{};
        sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        sub.colorAttachmentCount = 2;
        sub.pColorAttachments = refs;

        VkSubpassDependency dep{};
        dep.srcSubpass = VK_SUBPASS_EXTERNAL;
        dep.dstSubpass = 0;
        dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        dep.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        dep.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

        VkRenderPassCreateInfo rpci{};
        rpci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
        rpci.attachmentCount = 2;
        rpci.pAttachments = atts;
        rpci.subpassCount = 1;
        rpci.pSubpasses = &sub;
        rpci.dependencyCount = 1;
        rpci.pDependencies = &dep;
        if (m_vk->vkCreateRenderPass(m_device, &rpci, nullptr, &m_compRenderPass) != VK_SUCCESS)
            return false;

        // UI overlay render pass (for FSR 3.1 interpolated frame -> swapchain)
        VkAttachmentDescription uiAtt = atts[0];
        VkAttachmentReference uiRef{ 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
        VkSubpassDescription uiSub{};
        uiSub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        uiSub.colorAttachmentCount = 1;
        uiSub.pColorAttachments = &uiRef;
        VkRenderPassCreateInfo uirp{};
        uirp.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
        uirp.attachmentCount = 1;
        uirp.pAttachments = &uiAtt;
        uirp.subpassCount = 1;
        uirp.pSubpasses = &uiSub;
        uirp.dependencyCount = 1;
        uirp.pDependencies = &dep;
        if (m_vk->vkCreateRenderPass(m_device, &uirp, nullptr, &m_uiOverlayRenderPass) != VK_SUCCESS)
            return false;

        m_swapViews.resize(scImgCount);
        m_renderDoneSems.resize(scImgCount);
        VkSemaphoreCreateInfo semCi{};
        semCi.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;

        for (uint32_t i = 0; i < scImgCount; ++i)
        {
            VkImageViewCreateInfo ivci{};
            ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
            ivci.image = m_swapImages[i];
            ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
            ivci.format = m_swapFormat;
            ivci.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            if (m_vk->vkCreateImageView(m_device, &ivci, nullptr, &m_swapViews[i]) != VK_SUCCESS)
                return false;

            if (m_vk->vkCreateSemaphore(m_device, &semCi, nullptr, &m_renderDoneSems[i]) != VK_SUCCESS)
                return false;
        }

        m_swapInterval = swapInterval;
        omwhdr::LogInfo("[VK] Swapchain ready (%ux%u, fmt=%d, colorSpace=%s, pm=%s, imgs=%u)",
            m_swapExtent.width, m_swapExtent.height, static_cast<int>(m_swapFormat),
            ColorSpaceName(m_swapColorSpace), PresentModeName(pm), scImgCount);
        return true;
    }

    void VkUpscalerEngine::DestroyPipelines()
    {
        if (!m_device || !m_vk)
            return;
        if (m_upPostPipeline) { m_vk->vkDestroyPipeline(m_device, m_upPostPipeline, nullptr); m_upPostPipeline = VK_NULL_HANDLE; }
        if (m_upPostPipeLayout) { m_vk->vkDestroyPipelineLayout(m_device, m_upPostPipeLayout, nullptr); m_upPostPipeLayout = VK_NULL_HANDLE; }
        if (m_upPostDescLayout) { m_vk->vkDestroyDescriptorSetLayout(m_device, m_upPostDescLayout, nullptr); m_upPostDescLayout = VK_NULL_HANDLE; }
        if (m_fsrReactivePipeline) { m_vk->vkDestroyPipeline(m_device, m_fsrReactivePipeline, nullptr); m_fsrReactivePipeline = VK_NULL_HANDLE; }
        if (m_fsrReactivePipeLayout) { m_vk->vkDestroyPipelineLayout(m_device, m_fsrReactivePipeLayout, nullptr); m_fsrReactivePipeLayout = VK_NULL_HANDLE; }
        if (m_fsrReactiveDescLayout) { m_vk->vkDestroyDescriptorSetLayout(m_device, m_fsrReactiveDescLayout, nullptr); m_fsrReactiveDescLayout = VK_NULL_HANDLE; }
        if (m_compPipeline) { m_vk->vkDestroyPipeline(m_device, m_compPipeline, nullptr); m_compPipeline = VK_NULL_HANDLE; }
        if (m_compPipeLayout) { m_vk->vkDestroyPipelineLayout(m_device, m_compPipeLayout, nullptr); m_compPipeLayout = VK_NULL_HANDLE; }
        if (m_compDescLayout) { m_vk->vkDestroyDescriptorSetLayout(m_device, m_compDescLayout, nullptr); m_compDescLayout = VK_NULL_HANDLE; }
        if (m_uiOverlayPipeline) { m_vk->vkDestroyPipeline(m_device, m_uiOverlayPipeline, nullptr); m_uiOverlayPipeline = VK_NULL_HANDLE; }
        if (m_uiOverlayPipeLayout) { m_vk->vkDestroyPipelineLayout(m_device, m_uiOverlayPipeLayout, nullptr); m_uiOverlayPipeLayout = VK_NULL_HANDLE; }
        if (m_uiOverlayDescLayout) { m_vk->vkDestroyDescriptorSetLayout(m_device, m_uiOverlayDescLayout, nullptr); m_uiOverlayDescLayout = VK_NULL_HANDLE; }
        if (m_descPool) { m_vk->vkDestroyDescriptorPool(m_device, m_descPool, nullptr); m_descPool = VK_NULL_HANDLE; }
        if (m_linearSampler) { m_vk->vkDestroySampler(m_device, m_linearSampler, nullptr); m_linearSampler = VK_NULL_HANDLE; }
        if (m_nearestSampler) { m_vk->vkDestroySampler(m_device, m_nearestSampler, nullptr); m_nearestSampler = VK_NULL_HANDLE; }
        m_upPostDescSet = VK_NULL_HANDLE;
        m_fsrReactiveDescSets[0] = VK_NULL_HANDLE;
        m_fsrReactiveDescSets[1] = VK_NULL_HANDLE;
        m_compDescSet = VK_NULL_HANDLE;
        m_compDescSetDirect = VK_NULL_HANDLE;
        m_uiOverlayDescSet = VK_NULL_HANDLE;
    }

    bool VkUpscalerEngine::CreatePipelines()
    {
        if (!m_linearSampler)
        {
            VkSamplerCreateInfo sci{};
            sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
            sci.magFilter = VK_FILTER_LINEAR;
            sci.minFilter = VK_FILTER_LINEAR;
            sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            if (m_vk->vkCreateSampler(m_device, &sci, nullptr, &m_linearSampler) != VK_SUCCESS)
                return false;
        }
        if (!m_nearestSampler)
        {
            VkSamplerCreateInfo sci{};
            sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
            sci.magFilter = VK_FILTER_NEAREST;
            sci.minFilter = VK_FILTER_NEAREST;
            sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            if (m_vk->vkCreateSampler(m_device, &sci, nullptr, &m_nearestSampler) != VK_SUCCESS)
                return false;
        }

        // 1. Upscaler post-compute descriptor layout & pipeline
        if (!m_upPostDescLayout)
        {
            VkDescriptorSetLayoutBinding b[5]{};
            for (uint32_t i = 0; i < 4; ++i)
                b[i] = { i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr };
            b[4] = { 4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr };
            VkDescriptorSetLayoutCreateInfo ci{};
            ci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
            ci.bindingCount = 5;
            ci.pBindings = b;
            if (m_vk->vkCreateDescriptorSetLayout(m_device, &ci, nullptr, &m_upPostDescLayout) != VK_SUCCESS)
                return false;
        }
        if (!m_upPostPipeLayout)
        {
            VkPushConstantRange pcr{ VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(UpPostPushConsts) };
            VkPipelineLayoutCreateInfo ci{};
            ci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
            ci.setLayoutCount = 1;
            ci.pSetLayouts = &m_upPostDescLayout;
            ci.pushConstantRangeCount = 1;
            ci.pPushConstantRanges = &pcr;
            if (m_vk->vkCreatePipelineLayout(m_device, &ci, nullptr, &m_upPostPipeLayout) != VK_SUCCESS)
                return false;
        }
        if (!m_upPostPipeline)
        {
            VkShaderModule cs = VK_NULL_HANDLE;
            VkShaderModuleCreateInfo smci{};
            smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
            smci.codeSize = sizeof(kUpPostCompSpv);
            smci.pCode = kUpPostCompSpv;
            if (m_vk->vkCreateShaderModule(m_device, &smci, nullptr, &cs) != VK_SUCCESS)
                return false;

            VkComputePipelineCreateInfo cpci{};
            cpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
            cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
            cpci.stage.module = cs;
            cpci.stage.pName = "main";
            cpci.layout = m_upPostPipeLayout;
            VkResult r = m_vk->vkCreateComputePipelines(m_device, VK_NULL_HANDLE, 1, &cpci, nullptr, &m_upPostPipeline);
            m_vk->vkDestroyShaderModule(m_device, cs, nullptr);
            if (r != VK_SUCCESS)
                return false;
        }

        // 1B. FSR 3.1.4 SR dynamic-object reactive mask compute pipeline
        if (!m_fsrReactiveDescLayout)
        {
            VkDescriptorSetLayoutBinding b[6]{};
            for (uint32_t i = 0; i < 4; ++i)
                b[i] = { i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr };
            b[4] = { 4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr };
            b[5] = { 5, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr };
            VkDescriptorSetLayoutCreateInfo ci{};
            ci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
            ci.bindingCount = 6;
            ci.pBindings = b;
            if (m_vk->vkCreateDescriptorSetLayout(m_device, &ci, nullptr, &m_fsrReactiveDescLayout) != VK_SUCCESS)
                return false;
        }
        if (!m_fsrReactivePipeLayout)
        {
            VkPushConstantRange pcr{ VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(FsrReactivePushConsts) };
            VkPipelineLayoutCreateInfo ci{};
            ci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
            ci.setLayoutCount = 1;
            ci.pSetLayouts = &m_fsrReactiveDescLayout;
            ci.pushConstantRangeCount = 1;
            ci.pPushConstantRanges = &pcr;
            if (m_vk->vkCreatePipelineLayout(m_device, &ci, nullptr, &m_fsrReactivePipeLayout) != VK_SUCCESS)
                return false;
        }
        if (!m_fsrReactivePipeline)
        {
            VkShaderModule cs = VK_NULL_HANDLE;
            VkShaderModuleCreateInfo smci{};
            smci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
            smci.codeSize = sizeof(kFsrReactiveCompSpv);
            smci.pCode = kFsrReactiveCompSpv;
            if (m_vk->vkCreateShaderModule(m_device, &smci, nullptr, &cs) != VK_SUCCESS)
                return false;

            VkComputePipelineCreateInfo cpci{};
            cpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
            cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
            cpci.stage.module = cs;
            cpci.stage.pName = "main";
            cpci.layout = m_fsrReactivePipeLayout;
            VkResult r = m_vk->vkCreateComputePipelines(m_device, VK_NULL_HANDLE, 1, &cpci, nullptr, &m_fsrReactivePipeline);
            m_vk->vkDestroyShaderModule(m_device, cs, nullptr);
            if (r != VK_SUCCESS)
                return false;
        }

        // 2. Windowed composite & UI overlay layouts
        if (!m_compDescLayout)
        {
            VkDescriptorSetLayoutBinding b[4]{};
            for (uint32_t i = 0; i < 4; ++i)
                b[i] = { i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr };
            VkDescriptorSetLayoutCreateInfo ci{};
            ci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
            ci.bindingCount = 4;
            ci.pBindings = b;
            if (m_vk->vkCreateDescriptorSetLayout(m_device, &ci, nullptr, &m_compDescLayout) != VK_SUCCESS)
                return false;
        }
        if (!m_compPipeLayout)
        {
            VkPushConstantRange pcr{ VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(CompositePushConsts) };
            VkPipelineLayoutCreateInfo ci{};
            ci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
            ci.setLayoutCount = 1;
            ci.pSetLayouts = &m_compDescLayout;
            ci.pushConstantRangeCount = 1;
            ci.pPushConstantRanges = &pcr;
            if (m_vk->vkCreatePipelineLayout(m_device, &ci, nullptr, &m_compPipeLayout) != VK_SUCCESS)
                return false;
        }
        if (!m_uiOverlayDescLayout)
        {
            VkDescriptorSetLayoutBinding b[2]{};
            b[0] = { 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr };
            b[1] = { 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr };
            VkDescriptorSetLayoutCreateInfo ci{};
            ci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
            ci.bindingCount = 2;
            ci.pBindings = b;
            if (m_vk->vkCreateDescriptorSetLayout(m_device, &ci, nullptr, &m_uiOverlayDescLayout) != VK_SUCCESS)
                return false;
        }
        if (!m_uiOverlayPipeLayout)
        {
            VkPushConstantRange pcr{ VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(UiOverlayPushConsts) };
            VkPipelineLayoutCreateInfo ci{};
            ci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
            ci.setLayoutCount = 1;
            ci.pSetLayouts = &m_uiOverlayDescLayout;
            ci.pushConstantRangeCount = 1;
            ci.pPushConstantRanges = &pcr;
            if (m_vk->vkCreatePipelineLayout(m_device, &ci, nullptr, &m_uiOverlayPipeLayout) != VK_SUCCESS)
                return false;
        }

        if (!m_descPool)
        {
            VkDescriptorPoolSize ps[2] = {
                { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 32 },
                { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 8 }
            };
            VkDescriptorPoolCreateInfo dpci{};
            dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
            dpci.maxSets = 8;
            dpci.poolSizeCount = 2;
            dpci.pPoolSizes = ps;
            if (m_vk->vkCreateDescriptorPool(m_device, &dpci, nullptr, &m_descPool) != VK_SUCCESS)
                return false;

            VkDescriptorSetLayout layouts[6] = {
                m_upPostDescLayout, m_fsrReactiveDescLayout, m_fsrReactiveDescLayout,
                m_compDescLayout, m_compDescLayout, m_uiOverlayDescLayout
            };
            VkDescriptorSet sets[6]{};
            VkDescriptorSetAllocateInfo dsai{};
            dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
            dsai.descriptorPool = m_descPool;
            dsai.descriptorSetCount = 6;
            dsai.pSetLayouts = layouts;
            if (m_vk->vkAllocateDescriptorSets(m_device, &dsai, sets) != VK_SUCCESS)
                return false;
            m_upPostDescSet = sets[0];
            m_fsrReactiveDescSets[0] = sets[1];
            m_fsrReactiveDescSets[1] = sets[2];
            m_compDescSet = sets[3];
            m_compDescSetDirect = sets[4];
            m_uiOverlayDescSet = sets[5];
        }

        // Graphics pipelines (only when windowed render passes exist)
        if (m_windowed && m_compRenderPass && !m_compPipeline)
        {
            auto createGfx = [&](const uint32_t* fragCode, size_t fragBytes, VkPipelineLayout pl,
                                 VkRenderPass rp, uint32_t colorAttCount, VkPipeline& outPipe) -> bool {
                VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
                VkShaderModuleCreateInfo vci{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, sizeof(kCompositeVertSpv), kCompositeVertSpv };
                VkShaderModuleCreateInfo fci{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, fragBytes, fragCode };
                if (m_vk->vkCreateShaderModule(m_device, &vci, nullptr, &vs) != VK_SUCCESS ||
                    m_vk->vkCreateShaderModule(m_device, &fci, nullptr, &fs) != VK_SUCCESS)
                {
                    if (vs) m_vk->vkDestroyShaderModule(m_device, vs, nullptr);
                    if (fs) m_vk->vkDestroyShaderModule(m_device, fs, nullptr);
                    return false;
                }
                VkPipelineShaderStageCreateInfo stages[2]{};
                stages[0] = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vs, "main", nullptr };
                stages[1] = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs, "main", nullptr };

                VkPipelineVertexInputStateCreateInfo vi{ VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, nullptr, 0, 0, nullptr, 0, nullptr };
                VkPipelineInputAssemblyStateCreateInfo ia{ VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, nullptr, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_FALSE };
                VkPipelineViewportStateCreateInfo vp{ VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, nullptr, 0, 1, nullptr, 1, nullptr };
                VkPipelineRasterizationStateCreateInfo rs{};
                rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
                rs.polygonMode = VK_POLYGON_MODE_FILL;
                rs.cullMode = VK_CULL_MODE_NONE;
                rs.lineWidth = 1.0f;
                VkPipelineMultisampleStateCreateInfo ms{};
                ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
                ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

                VkPipelineColorBlendAttachmentState cba[2]{};
                for (uint32_t i = 0; i < colorAttCount; ++i)
                    cba[i].colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
                VkPipelineColorBlendStateCreateInfo cb{};
                cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
                cb.attachmentCount = colorAttCount;
                cb.pAttachments = cba;

                VkDynamicState dynStates[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
                VkPipelineDynamicStateCreateInfo dyn{ VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, nullptr, 0, 2, dynStates };

                VkGraphicsPipelineCreateInfo gpci{};
                gpci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
                gpci.stageCount = 2;
                gpci.pStages = stages;
                gpci.pVertexInputState = &vi;
                gpci.pInputAssemblyState = &ia;
                gpci.pViewportState = &vp;
                gpci.pRasterizationState = &rs;
                gpci.pMultisampleState = &ms;
                gpci.pColorBlendState = &cb;
                gpci.pDynamicState = &dyn;
                gpci.layout = pl;
                gpci.renderPass = rp;

                VkResult r = m_vk->vkCreateGraphicsPipelines(m_device, VK_NULL_HANDLE, 1, &gpci, nullptr, &outPipe);
                m_vk->vkDestroyShaderModule(m_device, vs, nullptr);
                m_vk->vkDestroyShaderModule(m_device, fs, nullptr);
                return r == VK_SUCCESS;
            };

            if (!createGfx(kCompositeFragSpv, sizeof(kCompositeFragSpv), m_compPipeLayout, m_compRenderPass, 2, m_compPipeline))
                return false;
            if (!createGfx(kFgUiOverlayFragSpv, sizeof(kFgUiOverlayFragSpv), m_uiOverlayPipeLayout, m_uiOverlayRenderPass, 1, m_uiOverlayPipeline))
                return false;
        }
        return true;
    }

    bool VkUpscalerEngine::CreateSharedImage(
        int w,
        int h,
        VkFormat vkFmt,
        GLenum glInternalFmt,
        VkImageUsageFlags extraUsage,
        bool externalFd,
        bool needCpuStaging,
        uint32_t bytesPerPixel,
        SharedImage& out,
        const GlInteropProcs& gl)
    {
        VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                  VK_IMAGE_USAGE_TRANSFER_SRC_BIT | extraUsage;

        if (externalFd && m_vk->vkGetPhysicalDeviceImageFormatProperties2)
        {
            VkPhysicalDeviceExternalImageFormatInfo extFmt{};
            extFmt.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO;
            extFmt.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
            VkPhysicalDeviceImageFormatInfo2 fi{};
            fi.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2;
            fi.pNext = &extFmt;
            fi.format = vkFmt;
            fi.type = VK_IMAGE_TYPE_2D;
            fi.tiling = VK_IMAGE_TILING_OPTIMAL;
            fi.usage = usage;
            VkExternalImageFormatProperties ep{};
            ep.sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES;
            VkImageFormatProperties2 p2{};
            p2.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2;
            p2.pNext = &ep;
            if (m_vk->vkGetPhysicalDeviceImageFormatProperties2(m_physDev, &fi, &p2) != VK_SUCCESS ||
                !(ep.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT))
            {
                return false;
            }
        }

        VkExternalMemoryImageCreateInfo extInfo{};
        extInfo.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
        extInfo.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;

        VkImageCreateInfo ici{};
        ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ici.pNext = externalFd ? &extInfo : nullptr;
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = vkFmt;
        ici.extent = { static_cast<uint32_t>(w), static_cast<uint32_t>(h), 1 };
        ici.mipLevels = 1;
        ici.arrayLayers = 1;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = usage;
        ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

        if (m_vk->vkCreateImage(m_device, &ici, nullptr, &out.image) != VK_SUCCESS)
            return false;
        out.createInfo = ici;
        out.createInfo.pNext = nullptr;
        out.layout = VK_IMAGE_LAYOUT_UNDEFINED;

        VkMemoryRequirements mr{};
        m_vk->vkGetImageMemoryRequirements(m_device, out.image, &mr);
        out.memSize = mr.size;
        uint32_t memType = FindMemoryType(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (memType == UINT32_MAX)
            return false;

        VkMemoryDedicatedAllocateInfo ded{};
        ded.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
        ded.image = out.image;

        VkExportMemoryAllocateInfo exp{};
        exp.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO;
        exp.pNext = &ded;
        exp.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;

        VkMemoryAllocateInfo mai{};
        mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mai.pNext = externalFd ? static_cast<void*>(&exp) : static_cast<void*>(&ded);
        mai.allocationSize = mr.size;
        mai.memoryTypeIndex = memType;
        if (m_vk->vkAllocateMemory(m_device, &mai, nullptr, &out.memory) != VK_SUCCESS)
            return false;
        if (m_vk->vkBindImageMemory(m_device, out.image, out.memory, 0) != VK_SUCCESS)
            return false;

        VkImageViewCreateInfo ivci{};
        ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        ivci.image = out.image;
        ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ivci.format = vkFmt;
        ivci.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        if (m_vk->vkCreateImageView(m_device, &ivci, nullptr, &out.view) != VK_SUCCESS)
            return false;

        if (needCpuStaging && bytesPerPixel > 0)
        {
            const VkDeviceSize bytes = static_cast<VkDeviceSize>(w) * static_cast<VkDeviceSize>(h) * bytesPerPixel;
            VkBufferCreateInfo bci{};
            bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
            bci.size = bytes;
            bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
            bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            if (m_vk->vkCreateBuffer(m_device, &bci, nullptr, &out.stageBuf) != VK_SUCCESS)
                return false;
            VkMemoryRequirements bmr{};
            m_vk->vkGetBufferMemoryRequirements(m_device, out.stageBuf, &bmr);
            uint32_t bmt = FindMemoryType(bmr.memoryTypeBits,
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
            if (bmt == UINT32_MAX)
                return false;
            VkMemoryAllocateInfo bmai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, bmr.size, bmt };
            if (m_vk->vkAllocateMemory(m_device, &bmai, nullptr, &out.stageMem) != VK_SUCCESS)
                return false;
            if (m_vk->vkBindBufferMemory(m_device, out.stageBuf, out.stageMem, 0) != VK_SUCCESS)
                return false;
            if (m_vk->vkMapMemory(m_device, out.stageMem, 0, bytes, 0, &out.stageMapped) != VK_SUCCESS)
                return false;
            out.stageSize = bytes;
            std::memset(out.stageMapped, 0, static_cast<size_t>(bytes));
        }

        if (!externalFd)
            return true;

        VkMemoryGetFdInfoKHR fdInfo{};
        fdInfo.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR;
        fdInfo.memory = out.memory;
        fdInfo.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
        int fd = -1;
        if (!m_vk->vkGetMemoryFdKHR || m_vk->vkGetMemoryFdKHR(m_device, &fdInfo, &fd) != VK_SUCCESS || fd < 0)
            return false;

        GLint prevTex = 0, prevDraw = 0;
        if (gl.glGetIntegerv)
        {
            gl.glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);
            gl.glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &prevDraw);
        }

        if (gl.glGetError) while (gl.glGetError() != GL_NO_ERROR) {}
        gl.glCreateMemoryObjectsEXT(1, &out.glMemObj);
        if (out.glMemObj == 0 || (gl.glGetError && gl.glGetError() != GL_NO_ERROR))
        {
            close(fd);
            return false;
        }
        const GLint dedicated = GL_TRUE;
        if (gl.glMemoryObjectParameterivEXT)
            gl.glMemoryObjectParameterivEXT(out.glMemObj, GL_DEDICATED_MEMORY_OBJECT_EXT, &dedicated);
        gl.glImportMemoryFdEXT(out.glMemObj, static_cast<uint64_t>(out.memSize), GL_HANDLE_TYPE_OPAQUE_FD_EXT, fd);
        if (gl.glGetError && gl.glGetError() != GL_NO_ERROR)
        {
            close(fd);
            return false;
        }
        // OpenGL owns fd after successful import.
        gl.glGenTextures(1, &out.glTex);
        gl.glBindTexture(GL_TEXTURE_2D, out.glTex);
        gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_TILING_EXT, GL_OPTIMAL_TILING_EXT);
        gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        gl.glTexStorageMem2DEXT(GL_TEXTURE_2D, 1, glInternalFmt, w, h, out.glMemObj, 0);
        const GLenum texErr = gl.glGetError ? gl.glGetError() : GL_NO_ERROR;
        gl.glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex));
        if (texErr != GL_NO_ERROR || out.glTex == 0)
            return false;

        gl.glGenFramebuffers(1, &out.glFbo);
        gl.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, out.glFbo);
        gl.glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, out.glTex, 0);
        const bool complete = (!gl.glCheckFramebufferStatus ||
            gl.glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
        gl.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(prevDraw));
        return complete && (!gl.glGetError || gl.glGetError() == GL_NO_ERROR);
    }

    void VkUpscalerEngine::DestroySharedImage(SharedImage& img, const GlInteropProcs* gl)
    {
        if (gl)
        {
            if (img.glFbo && gl->glDeleteFramebuffers) gl->glDeleteFramebuffers(1, &img.glFbo);
            if (img.glTex && gl->glDeleteTextures) gl->glDeleteTextures(1, &img.glTex);
            if (img.glMemObj && gl->glDeleteMemoryObjectsEXT) gl->glDeleteMemoryObjectsEXT(1, &img.glMemObj);
        }
        if (m_device && m_vk)
        {
            if (img.stageMapped && img.stageMem) m_vk->vkUnmapMemory(m_device, img.stageMem);
            if (img.stageBuf) m_vk->vkDestroyBuffer(m_device, img.stageBuf, nullptr);
            if (img.stageMem) m_vk->vkFreeMemory(m_device, img.stageMem, nullptr);
            if (img.view) m_vk->vkDestroyImageView(m_device, img.view, nullptr);
            if (img.image) m_vk->vkDestroyImage(m_device, img.image, nullptr);
            if (img.memory) m_vk->vkFreeMemory(m_device, img.memory, nullptr);
        }
        img = {};
    }

    void VkUpscalerEngine::DestroyResolutionResources(const GlInteropProcs* gl)
    {
        StopPacerThread();
        if (m_device && m_vk)
            m_vk->vkDeviceWaitIdle(m_device);

        DestroyPacerResources();
        DestroyFsrFgContexts();
        DestroyFsrUpscalerContext();
        m_ngx.ReleaseFrameGenFeature();
        m_ngx.ReleaseFeature();

        for (auto fb : m_compFramebuffers)
            m_vk->vkDestroyFramebuffer(m_device, fb, nullptr);
        m_compFramebuffers.clear();

        DestroySharedImage(m_upColorIn, gl);
        DestroySharedImage(m_upDepthIn, gl);
        DestroySharedImage(m_upMvecIn, gl);
        DestroySharedImage(m_upDisplayOut, gl);
        DestroySharedImage(m_upscaledLinear, nullptr);

        DestroySharedImage(m_presScene, gl);
        DestroySharedImage(m_presUi, gl);
        DestroySharedImage(m_presDepth, gl);
        DestroySharedImage(m_presMvec, gl);
        DestroySharedImage(m_hudlessImg, nullptr);
        DestroySharedImage(m_fgInterpImg, nullptr);

        if (gl)
        {
            if (m_glSignalSem && gl->glDeleteSemaphoresEXT) gl->glDeleteSemaphoresEXT(1, &m_glSignalSem);
            if (m_glWaitSem && gl->glDeleteSemaphoresEXT) gl->glDeleteSemaphoresEXT(1, &m_glWaitSem);
            if (m_glPresSignalSem && gl->glDeleteSemaphoresEXT) gl->glDeleteSemaphoresEXT(1, &m_glPresSignalSem);
            if (m_glPresWaitSem && gl->glDeleteSemaphoresEXT) gl->glDeleteSemaphoresEXT(1, &m_glPresWaitSem);
            if (m_glReadFbo && gl->glDeleteFramebuffers) gl->glDeleteFramebuffers(1, &m_glReadFbo);
            if (m_glCpuOutTex && gl->glDeleteTextures) gl->glDeleteTextures(1, &m_glCpuOutTex);
        }
        m_glSignalSem = 0;
        m_glWaitSem = 0;
        m_glPresSignalSem = 0;
        m_glPresWaitSem = 0;
        m_glReadFbo = 0;
        m_glCpuOutTex = 0;

        if (m_device && m_vk)
        {
            if (m_glToVkSem) { m_vk->vkDestroySemaphore(m_device, m_glToVkSem, nullptr); m_glToVkSem = VK_NULL_HANDLE; }
            if (m_vkToGlSem) { m_vk->vkDestroySemaphore(m_device, m_vkToGlSem, nullptr); m_vkToGlSem = VK_NULL_HANDLE; }
            if (m_presGlToVkSem) { m_vk->vkDestroySemaphore(m_device, m_presGlToVkSem, nullptr); m_presGlToVkSem = VK_NULL_HANDLE; }
            if (m_presVkToGlSem) { m_vk->vkDestroySemaphore(m_device, m_presVkToGlSem, nullptr); m_presVkToGlSem = VK_NULL_HANDLE; }
        }
        m_useExtSem = false;
        m_upDirectToPresent = false;
        m_interopMode = VkInteropMode::None;
    }

    bool VkUpscalerEngine::CreateResolutionResources(int width, int height, const GlInteropProcs& gl)
    {
        DestroyResolutionResources(&gl);

        if (gl.glGenFramebuffers)
            gl.glGenFramebuffers(1, &m_glReadFbo);

        const bool forceCpu = (std::getenv("OPENMW_DLSS_FSR_FORCE_CPU_STAGING") != nullptr &&
                               std::getenv("OPENMW_DLSS_FSR_FORCE_CPU_STAGING")[0] == '1');
        const bool glHasMemExt = HasGlExtension(gl, "GL_EXT_memory_object") && HasGlExtension(gl, "GL_EXT_memory_object_fd");
        const bool glHasSemExt = HasGlExtension(gl, "GL_EXT_semaphore") && HasGlExtension(gl, "GL_EXT_semaphore_fd");

        const bool tryFd = !forceCpu && m_glUuidMatched && glHasMemExt &&
                           m_vk->vkGetMemoryFdKHR && gl.glCreateMemoryObjectsEXT &&
                           gl.glImportMemoryFdEXT && gl.glTexStorageMem2DEXT;

        bool okShared = false;
        if (tryFd)
        {
            const VkImageUsageFlags storageColor = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
            okShared =
                CreateSharedImage(width, height, VK_FORMAT_R16G16B16A16_SFLOAT, GL_RGBA16F, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, true, false, 8, m_upColorIn, gl) &&
                CreateSharedImage(width, height, VK_FORMAT_R32_SFLOAT,          GL_R32F,    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, true, false, 4, m_upDepthIn, gl) &&
                CreateSharedImage(width, height, VK_FORMAT_R16G16_SFLOAT,       GL_RG16F,   VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, true, false, 4, m_upMvecIn, gl) &&
                CreateSharedImage(width, height, VK_FORMAT_R16G16B16A16_SFLOAT, GL_RGBA16F, storageColor,                        true, false, 8, m_upDisplayOut, gl);

            if (okShared && m_windowed)
            {
                okShared =
                    CreateSharedImage(width, height, VK_FORMAT_R16G16B16A16_SFLOAT, GL_RGBA16F, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, true, false, 8, m_presScene, gl) &&
                    CreateSharedImage(width, height, VK_FORMAT_R8G8B8A8_UNORM,      GL_RGBA8,   VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, true, false, 4, m_presUi, gl) &&
                    CreateSharedImage(width, height, VK_FORMAT_R32_SFLOAT,          GL_R32F,    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, true, false, 4, m_presDepth, gl) &&
                    CreateSharedImage(width, height, VK_FORMAT_R16G16_SFLOAT,       GL_RG16F,   VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, true, false, 4, m_presMvec, gl);
            }

            if (okShared)
            {
                m_interopMode = VkInteropMode::ExternalFd;
                if (glHasSemExt && m_vk->vkGetSemaphoreFdKHR &&
                    gl.glGenSemaphoresEXT && gl.glImportSemaphoreFdEXT &&
                    gl.glSignalSemaphoreEXT && gl.glWaitSemaphoreEXT)
                {
                    auto makeExtSem = [&](VkSemaphore& vkSem, GLuint& glSem) -> bool {
                        VkExportSemaphoreCreateInfo esci{ VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO, nullptr, VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT };
                        VkSemaphoreCreateInfo sci{ VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &esci, 0 };
                        if (m_vk->vkCreateSemaphore(m_device, &sci, nullptr, &vkSem) != VK_SUCCESS)
                            return false;
                        VkSemaphoreGetFdInfoKHR sfi{ VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR, nullptr, vkSem, VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT };
                        int fd = -1;
                        if (m_vk->vkGetSemaphoreFdKHR(m_device, &sfi, &fd) != VK_SUCCESS || fd < 0)
                            return false;
                        if (gl.glGetError) while (gl.glGetError() != GL_NO_ERROR) {}
                        gl.glGenSemaphoresEXT(1, &glSem);
                        if (glSem == 0) { close(fd); return false; }
                        gl.glImportSemaphoreFdEXT(glSem, GL_HANDLE_TYPE_OPAQUE_FD_EXT, fd);
                        if (gl.glGetError && gl.glGetError() != GL_NO_ERROR)
                        {
                            close(fd);
                            return false;
                        }
                        return true;
                    };
                    m_useExtSem = makeExtSem(m_glToVkSem, m_glSignalSem) && makeExtSem(m_vkToGlSem, m_glWaitSem);
                    if (m_useExtSem && m_windowed)
                        m_useExtSem = makeExtSem(m_presGlToVkSem, m_glPresSignalSem) && makeExtSem(m_presVkToGlSem, m_glPresWaitSem);
                }
            }
            else
            {
                omwhdr::LogWarn("[VK] GL_EXT_memory_object_fd setup failed; falling back to CPU staging.");
                DestroyResolutionResources(&gl);
                if (gl.glGenFramebuffers)
                    gl.glGenFramebuffers(1, &m_glReadFbo);
            }
        }

        if (!okShared)
        {
            okShared =
                CreateSharedImage(width, height, VK_FORMAT_R16G16B16A16_SFLOAT, GL_RGBA16F, 0,                          false, true, 8, m_upColorIn, gl) &&
                CreateSharedImage(width, height, VK_FORMAT_R32_SFLOAT,          GL_R32F,    0,                          false, true, 4, m_upDepthIn, gl) &&
                CreateSharedImage(width, height, VK_FORMAT_R16G16_SFLOAT,       GL_RG16F,   0,                          false, true, 4, m_upMvecIn, gl) &&
                CreateSharedImage(width, height, VK_FORMAT_R16G16B16A16_SFLOAT, GL_RGBA16F, VK_IMAGE_USAGE_STORAGE_BIT, false, true, 8, m_upDisplayOut, gl);

            if (okShared && m_windowed)
            {
                okShared =
                    CreateSharedImage(width, height, VK_FORMAT_R16G16B16A16_SFLOAT, GL_RGBA16F, 0, false, true, 8, m_presScene, gl) &&
                    CreateSharedImage(width, height, VK_FORMAT_R8G8B8A8_UNORM,      GL_RGBA8,   0, false, true, 4, m_presUi, gl) &&
                    CreateSharedImage(width, height, VK_FORMAT_R32_SFLOAT,          GL_R32F,    0, false, true, 4, m_presDepth, gl) &&
                    CreateSharedImage(width, height, VK_FORMAT_R16G16_SFLOAT,       GL_RG16F,   0, false, true, 4, m_presMvec, gl);
            }
            if (!okShared)
                return false;
            m_interopMode = VkInteropMode::CpuStaging;
        }

        // Internal upscaled linear storage image (written by DLSS-SR / FSR 3.1 SR, read by up_post.comp)
        if (!CreateSharedImage(width, height, VK_FORMAT_R16G16B16A16_SFLOAT, GL_RGBA16F,
                               VK_IMAGE_USAGE_STORAGE_BIT, false, false, 0, m_upscaledLinear, gl))
            return false;

        // Windowed HUDless & FG interpolation output images
        if (m_windowed)
        {
            VkFormat hudFmt = (m_outMode == 0) ? VK_FORMAT_R16G16B16A16_SFLOAT
                            : (m_outMode == 1) ? VK_FORMAT_A2B10G10R10_UNORM_PACK32
                                               : VK_FORMAT_R8G8B8A8_UNORM;
            const VkImageUsageFlags fgUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
            if (!CreateSharedImage(width, height, hudFmt, GL_RGBA8, fgUsage, false, false, 0, m_hudlessImg, gl) ||
                !CreateSharedImage(width, height, hudFmt, GL_RGBA8, fgUsage, false, false, 0, m_fgInterpImg, gl))
                return false;

            m_compFramebuffers.resize(m_swapViews.size());
            for (size_t i = 0; i < m_swapViews.size(); ++i)
            {
                VkImageView atts[2] = { m_swapViews[i], m_hudlessImg.view };
                VkFramebufferCreateInfo fbci{};
                fbci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
                fbci.renderPass = m_compRenderPass;
                fbci.attachmentCount = 2;
                fbci.pAttachments = atts;
                fbci.width = m_swapExtent.width;
                fbci.height = m_swapExtent.height;
                fbci.layers = 1;
                if (m_vk->vkCreateFramebuffer(m_device, &fbci, nullptr, &m_compFramebuffers[i]) != VK_SUCCESS)
                    return false;
            }
        }

        // Initial layout transitions for all images
        m_vk->vkResetCommandBuffer(m_upCmdBuf, 0);
        VkCommandBufferBeginInfo bi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr };
        m_vk->vkBeginCommandBuffer(m_upCmdBuf, &bi);

        auto initGeneral = [&](SharedImage& img) {
            if (!img.image) return;
            TransitionImage(m_upCmdBuf, img.image, img.layout, VK_IMAGE_LAYOUT_GENERAL,
                            0, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
        };
        initGeneral(m_upColorIn);
        initGeneral(m_upDepthIn);
        initGeneral(m_upMvecIn);
        initGeneral(m_upDisplayOut);
        initGeneral(m_upscaledLinear);
        if (m_windowed)
        {
            initGeneral(m_presScene);
            initGeneral(m_presUi);
            initGeneral(m_presDepth);
            initGeneral(m_presMvec);
            initGeneral(m_hudlessImg);
            initGeneral(m_fgInterpImg);
        }
        m_vk->vkEndCommandBuffer(m_upCmdBuf);
        VkSubmitInfo si{ VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &m_upCmdBuf, 0, nullptr };
        m_vk->vkQueueSubmit(m_queue, 1, &si, VK_NULL_HANDLE);
        m_vk->vkQueueWaitIdle(m_queue);

        // Update up_post descriptor set
        VkDescriptorImageInfo upInfos[5] = {
            { m_nearestSampler, m_upscaledLinear.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
            { m_linearSampler,  m_upColorIn.view,      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
            { m_nearestSampler, m_upDepthIn.view,      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
            { m_nearestSampler, m_upMvecIn.view,       VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
            { VK_NULL_HANDLE,   m_upDisplayOut.view,   VK_IMAGE_LAYOUT_GENERAL },
        };
        VkWriteDescriptorSet upWds[5]{};
        for (uint32_t i = 0; i < 5; ++i)
        {
            upWds[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            upWds[i].dstSet = m_upPostDescSet;
            upWds[i].dstBinding = i;
            upWds[i].descriptorCount = 1;
            upWds[i].descriptorType = (i < 4) ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            upWds[i].pImageInfo = &upInfos[i];
        }
        m_vk->vkUpdateDescriptorSets(m_device, 5, upWds, 0, nullptr);

        if (m_windowed)
        {
            const VkImageLayout sampleLayout = VK_IMAGE_LAYOUT_GENERAL;
            VkDescriptorImageInfo cInfos[4] = {
                { m_linearSampler,  m_presScene.view, sampleLayout },
                { m_nearestSampler, m_presUi.view,    sampleLayout },
                { m_nearestSampler, m_presDepth.view, sampleLayout },
                { m_nearestSampler, m_presMvec.view,  sampleLayout },
            };
            VkWriteDescriptorSet cWds[4]{};
            for (uint32_t i = 0; i < 4; ++i)
            {
                cWds[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                cWds[i].dstSet = m_compDescSet;
                cWds[i].dstBinding = i;
                cWds[i].descriptorCount = 1;
                cWds[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                cWds[i].pImageInfo = &cInfos[i];
            }
            m_vk->vkUpdateDescriptorSets(m_device, 4, cWds, 0, nullptr);

            // Direct-present descriptor set: samples m_upDisplayOut directly (zero VK->GL->VK round-trip)
            VkDescriptorImageInfo cDirectInfos[4] = {
                { m_linearSampler,  m_upDisplayOut.view, sampleLayout },
                { m_nearestSampler, m_presUi.view,       sampleLayout },
                { m_nearestSampler, m_presDepth.view,    sampleLayout },
                { m_nearestSampler, m_presMvec.view,     sampleLayout },
            };
            VkWriteDescriptorSet cDirectWds[4]{};
            for (uint32_t i = 0; i < 4; ++i)
            {
                cDirectWds[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                cDirectWds[i].dstSet = m_compDescSetDirect;
                cDirectWds[i].dstBinding = i;
                cDirectWds[i].descriptorCount = 1;
                cDirectWds[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                cDirectWds[i].pImageInfo = &cDirectInfos[i];
            }
            m_vk->vkUpdateDescriptorSets(m_device, 4, cDirectWds, 0, nullptr);

            VkDescriptorImageInfo uInfos[2] = {
                { m_nearestSampler, m_fgInterpImg.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
                { m_nearestSampler, m_presUi.view,      sampleLayout },
            };
            VkWriteDescriptorSet uWds[2]{};
            for (uint32_t i = 0; i < 2; ++i)
            {
                uWds[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                uWds[i].dstSet = m_uiOverlayDescSet;
                uWds[i].dstBinding = i;
                uWds[i].descriptorCount = 1;
                uWds[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                uWds[i].pImageInfo = &uInfos[i];
            }
            m_vk->vkUpdateDescriptorSets(m_device, 2, uWds, 0, nullptr);
        }

        omwhdr::LogInfo("[VK] Resolution resources ready (%dx%d, interop=%s, extSem=%d)",
            width, height, InteropModeName(), m_useExtSem ? 1 : 0);
        return true;
    }

    void VkUpscalerEngine::DestroyFsrUpscalerContext()
    {
        if (m_device && m_vk)
            m_vk->vkDeviceWaitIdle(m_device);
        DestroySharedImage(m_fsrHistory[0], nullptr);
        DestroySharedImage(m_fsrHistory[1], nullptr);
        DestroySharedImage(m_fsrReactiveMask, nullptr);
        m_fsrHistIdx = 0;
        m_fsrReactiveReady = false;
        m_fsrHasPrevFrame = false;
        m_fsrPrevRenderW = 0;
        m_fsrPrevRenderH = 0;
        if (m_upSharedResCreated && m_ffxInterface.fpDestroyResource)
        {
            m_ffxInterface.fpDestroyResource(&m_ffxInterface, m_upSharedDilatedDepth, m_ffxSharedCtxId);
            m_ffxInterface.fpDestroyResource(&m_ffxInterface, m_upSharedDilatedMvec, m_ffxSharedCtxId);
            m_ffxInterface.fpDestroyResource(&m_ffxInterface, m_upSharedReconstructedDepth, m_ffxSharedCtxId);
            m_upSharedResCreated = false;
        }
        if (m_ffxUpscalerCreated)
        {
            ffxFsr3UpscalerContextDestroy(&m_ffxUpscalerCtx);
            m_ffxUpscalerCreated = false;
        }
    }

    bool VkUpscalerEngine::EnsureFsrUpscalerContext(bool linearHdr, bool depthInverted)
    {
        if (!m_ffxBackendReady || m_width <= 0 || m_height <= 0)
            return false;
        if (m_ffxUpscalerCreated && m_ffxUpscalerHdr == linearHdr && m_ffxUpscalerRevZ == depthInverted)
            return true;

        DestroyFsrUpscalerContext();

        FfxFsr3UpscalerContextDescription desc{};
        desc.flags = FFX_FSR3UPSCALER_ENABLE_DYNAMIC_RESOLUTION;
        if (linearHdr)
            desc.flags |= FFX_FSR3UPSCALER_ENABLE_HIGH_DYNAMIC_RANGE;
        if (depthInverted)
            desc.flags |= FFX_FSR3UPSCALER_ENABLE_DEPTH_INVERTED;
        desc.maxRenderSize = { static_cast<uint32_t>(m_width), static_cast<uint32_t>(m_height) };
        desc.maxUpscaleSize = { static_cast<uint32_t>(m_width), static_cast<uint32_t>(m_height) };
        desc.fpMessage = FfxMessageCallback;
        desc.backendInterface = m_ffxInterface;

        FfxErrorCode rc = ffxFsr3UpscalerContextCreate(&m_ffxUpscalerCtx, &desc);
        if (rc != FFX_OK)
        {
            omwhdr::LogError("[FSR3-VK] ffxFsr3UpscalerContextCreate failed (rc=%d)", static_cast<int>(rc));
            return false;
        }
        m_ffxUpscalerCreated = true;
        m_ffxUpscalerHdr = linearHdr;
        m_ffxUpscalerRevZ = depthInverted;

        FfxFsr3UpscalerSharedResourceDescriptions shDesc{};
        if (ffxFsr3UpscalerGetSharedResourceDescriptions(&m_ffxUpscalerCtx, &shDesc) == FFX_OK)
        {
            FfxErrorCode r1 = m_ffxInterface.fpCreateResource(&m_ffxInterface, &shDesc.dilatedDepth, m_ffxSharedCtxId, &m_upSharedDilatedDepth);
            FfxErrorCode r2 = m_ffxInterface.fpCreateResource(&m_ffxInterface, &shDesc.dilatedMotionVectors, m_ffxSharedCtxId, &m_upSharedDilatedMvec);
            FfxErrorCode r3 = m_ffxInterface.fpCreateResource(&m_ffxInterface, &shDesc.reconstructedPrevNearestDepth, m_ffxSharedCtxId, &m_upSharedReconstructedDepth);
            if (r1 != FFX_OK || r2 != FFX_OK || r3 != FFX_OK)
            {
                omwhdr::LogError("[FSR3-VK] Failed to create FSR3 shared dilation resources");
                DestroyFsrUpscalerContext();
                return false;
            }
            m_upSharedResCreated = true;
        }

        // Lazy-allocate FSR 3.1.4 dynamic-object reactive mask ping-pong EMA history (zero VRAM cost on DLSS-SR)
        const GlInteropProcs dummyGl{};
        if (m_fsrReactivePipeline && m_fsrReactiveDescSets[0] && m_fsrReactiveDescSets[1] &&
            m_upColorIn.view && m_upDepthIn.view && m_upMvecIn.view &&
            CreateSharedImage(m_width, m_height, VK_FORMAT_R16G16B16A16_SFLOAT, GL_RGBA16F, VK_IMAGE_USAGE_STORAGE_BIT, false, false, 0, m_fsrHistory[0], dummyGl) &&
            CreateSharedImage(m_width, m_height, VK_FORMAT_R16G16B16A16_SFLOAT, GL_RGBA16F, VK_IMAGE_USAGE_STORAGE_BIT, false, false, 0, m_fsrHistory[1], dummyGl) &&
            CreateSharedImage(m_width, m_height, VK_FORMAT_R8_UNORM, GL_R8, VK_IMAGE_USAGE_STORAGE_BIT, false, false, 0, m_fsrReactiveMask, dummyGl))
        {
            for (uint32_t p = 0; p < 2; ++p)
            {
                const uint32_t prevIdx = p;
                const uint32_t curIdx = 1u - p;
                VkDescriptorImageInfo rInfos[6] = {
                    { m_nearestSampler, m_upColorIn.view,           VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
                    { m_nearestSampler, m_upDepthIn.view,           VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
                    { m_nearestSampler, m_upMvecIn.view,            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
                    { m_linearSampler,  m_fsrHistory[prevIdx].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
                    { VK_NULL_HANDLE,   m_fsrHistory[curIdx].view,  VK_IMAGE_LAYOUT_GENERAL },
                    { VK_NULL_HANDLE,   m_fsrReactiveMask.view,     VK_IMAGE_LAYOUT_GENERAL },
                };
                VkWriteDescriptorSet rWds[6]{};
                for (uint32_t i = 0; i < 6; ++i)
                {
                    rWds[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                    rWds[i].dstSet = m_fsrReactiveDescSets[p];
                    rWds[i].dstBinding = i;
                    rWds[i].descriptorCount = 1;
                    rWds[i].descriptorType = (i < 4) ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                    rWds[i].pImageInfo = &rInfos[i];
                }
                m_vk->vkUpdateDescriptorSets(m_device, 6, rWds, 0, nullptr);
            }
            m_fsrHistIdx = 0;
            m_fsrReactiveReady = true;
            m_fsrHasPrevFrame = false;
        }

        omwhdr::LogInfo("[FSR3-VK] Created AMD FSR 3.1.4 Vulkan Super Resolution context (%dx%d, hdr=%d, revZ=%d, reactive=%d)",
            m_width, m_height, linearHdr ? 1 : 0, depthInverted ? 1 : 0, m_fsrReactiveReady ? 1 : 0);
        return true;
    }

    void VkUpscalerEngine::DestroyFsrFgContexts()
    {
        if (m_device && m_vk)
            m_vk->vkDeviceWaitIdle(m_device);
        if (m_fgSharedResCreated && m_ffxInterface.fpDestroyResource)
        {
            m_ffxInterface.fpDestroyResource(&m_ffxInterface, m_fgOfVec, m_ffxSharedCtxId);
            m_ffxInterface.fpDestroyResource(&m_ffxInterface, m_fgOfScd, m_ffxSharedCtxId);
            m_ffxInterface.fpDestroyResource(&m_ffxInterface, m_fgDilatedDepth, m_ffxSharedCtxId);
            m_ffxInterface.fpDestroyResource(&m_ffxInterface, m_fgDilatedMvec, m_ffxSharedCtxId);
            m_ffxInterface.fpDestroyResource(&m_ffxInterface, m_fgReconstructedDepth, m_ffxSharedCtxId);
            m_fgSharedResCreated = false;
        }
        if (m_ffxFgCreated)
        {
            ffxFrameInterpolationContextDestroy(&m_ffxFiCtx);
            ffxOpticalflowContextDestroy(&m_ffxOfCtx);
            m_ffxFgCreated = false;
        }
    }

    bool VkUpscalerEngine::EnsureFsrFgContexts(bool depthInverted, bool hdrColor)
    {
        if (!m_windowed || !m_ffxBackendReady || m_width <= 0 || m_height <= 0)
            return false;
        if (m_ffxFgCreated && m_ffxFgDepthInv == depthInverted && m_ffxFgHdr == hdrColor)
            return true;

        DestroyFsrFgContexts();

        FfxOpticalflowContextDescription ofDesc{};
        ofDesc.backendInterface = m_ffxInterface;
        ofDesc.resolution = { static_cast<uint32_t>(m_width), static_cast<uint32_t>(m_height) };
        FfxErrorCode rc = ffxOpticalflowContextCreate(&m_ffxOfCtx, &ofDesc);
        if (rc != FFX_OK)
        {
            omwhdr::LogError("[FSR3-FG-VK] ffxOpticalflowContextCreate failed (rc=%d)", static_cast<int>(rc));
            return false;
        }

        const FfxSurfaceFormat hudFfxFmt = ffxGetSurfaceFormatVK(m_hudlessImg.createInfo.format);
        FfxFrameInterpolationContextDescription fiDesc{};
        fiDesc.backendInterface = m_ffxInterface;
        fiDesc.flags = 0;
        if (depthInverted)
            fiDesc.flags |= FFX_FRAMEINTERPOLATION_ENABLE_DEPTH_INVERTED;
        if (hdrColor)
            fiDesc.flags |= FFX_FRAMEINTERPOLATION_ENABLE_HDR_COLOR_INPUT;
        fiDesc.maxRenderSize = { static_cast<uint32_t>(m_width), static_cast<uint32_t>(m_height) };
        fiDesc.displaySize = { static_cast<uint32_t>(m_width), static_cast<uint32_t>(m_height) };
        fiDesc.backBufferFormat = hudFfxFmt;
        fiDesc.previousInterpolationSourceFormat = hudFfxFmt;

        rc = ffxFrameInterpolationContextCreate(&m_ffxFiCtx, &fiDesc);
        if (rc != FFX_OK)
        {
            omwhdr::LogError("[FSR3-FG-VK] ffxFrameInterpolationContextCreate failed (rc=%d)", static_cast<int>(rc));
            ffxOpticalflowContextDestroy(&m_ffxOfCtx);
            return false;
        }

        FfxOpticalflowSharedResourceDescriptions ofRes{};
        FfxFrameInterpolationSharedResourceDescriptions fiRes{};
        if (ffxOpticalflowGetSharedResourceDescriptions(&m_ffxOfCtx, &ofRes) != FFX_OK ||
            ffxFrameInterpolationGetSharedResourceDescriptions(&m_ffxFiCtx, &fiRes) != FFX_OK)
        {
            ffxFrameInterpolationContextDestroy(&m_ffxFiCtx);
            ffxOpticalflowContextDestroy(&m_ffxOfCtx);
            return false;
        }

        if (m_ffxInterface.fpCreateResource(&m_ffxInterface, &ofRes.opticalFlowVector, m_ffxSharedCtxId, &m_fgOfVec) != FFX_OK ||
            m_ffxInterface.fpCreateResource(&m_ffxInterface, &ofRes.opticalFlowSCD, m_ffxSharedCtxId, &m_fgOfScd) != FFX_OK ||
            m_ffxInterface.fpCreateResource(&m_ffxInterface, &fiRes.dilatedDepth, m_ffxSharedCtxId, &m_fgDilatedDepth) != FFX_OK ||
            m_ffxInterface.fpCreateResource(&m_ffxInterface, &fiRes.dilatedMotionVectors, m_ffxSharedCtxId, &m_fgDilatedMvec) != FFX_OK ||
            m_ffxInterface.fpCreateResource(&m_ffxInterface, &fiRes.reconstructedPrevNearestDepth, m_ffxSharedCtxId, &m_fgReconstructedDepth) != FFX_OK)
        {
            m_ffxFgCreated = true;
            m_fgSharedResCreated = true;
            DestroyFsrFgContexts();
            return false;
        }

        m_ffxFgCreated = true;
        m_fgSharedResCreated = true;
        m_ffxFgDepthInv = depthInverted;
        m_ffxFgHdr = hdrColor;
        omwhdr::LogInfo("[FSR3-FG-VK] AMD FSR 3.1 Vulkan Frame Generation ready (%dx%d, 2x, hdr=%d, revZ=%d)",
            m_width, m_height, hdrColor ? 1 : 0, depthInverted ? 1 : 0);
        return true;
    }

    bool VkUpscalerEngine::InitializeWindowed(
        const SdlVulkanTarget& target,
        int width,
        int height,
        int swapInterval,
        const GlInteropProcs& gl)
    {
        Shutdown(&gl);
        m_target = target;
        m_windowed = true;
        m_width = width;
        m_height = height;
        m_swapInterval = swapInterval;

        if (!LoadVulkanLibrary() ||
            !CreateInstance(&target) ||
            !SelectDeviceAndCreate(gl, true) ||
            !CreateSwapchainAndRenderPasses(width, height, swapInterval) ||
            !CreatePipelines() ||
            !CreateResolutionResources(static_cast<int>(m_swapExtent.width), static_cast<int>(m_swapExtent.height), gl))
        {
            Shutdown(&gl);
            return false;
        }

        m_width = static_cast<int>(m_swapExtent.width);
        m_height = static_cast<int>(m_swapExtent.height);
        m_initialized = true;
        return true;
    }

    bool VkUpscalerEngine::InitializeHeadless(int width, int height, const GlInteropProcs& gl)
    {
        Shutdown(&gl);
        m_windowed = false;
        m_allowSoftware = true;
        m_width = width;
        m_height = height;

        if (!LoadVulkanLibrary() ||
            !CreateInstance(nullptr) ||
            !SelectDeviceAndCreate(gl, false) ||
            !CreatePipelines() ||
            !CreateResolutionResources(width, height, gl))
        {
            Shutdown(&gl);
            return false;
        }

        m_initialized = true;
        return true;
    }

    bool VkUpscalerEngine::Resize(int width, int height, int swapInterval, const GlInteropProcs& gl)
    {
        if (!m_initialized || width < 64 || height < 64)
            return false;
        m_vk->vkDeviceWaitIdle(m_device);
        m_width = width;
        m_height = height;
        m_upHasPrevCam = false;
        m_fgHasPrevCam = false;

        if (m_windowed)
        {
            if (!CreateSwapchainAndRenderPasses(width, height, swapInterval) || !CreatePipelines())
                return false;
            m_width = static_cast<int>(m_swapExtent.width);
            m_height = static_cast<int>(m_swapExtent.height);
        }
        return CreateResolutionResources(m_width, m_height, gl);
    }

    void VkUpscalerEngine::Shutdown(const GlInteropProcs* gl)
    {
        if (m_device && m_vk)
            m_vk->vkDeviceWaitIdle(m_device);

        DestroyResolutionResources(gl);
        DestroyFfxBackend();
        m_ngx.Shutdown();
        DestroySwapchain();
        DestroyPipelines();

        if (m_device && m_vk)
        {
            if (m_imgAvailSem) { m_vk->vkDestroySemaphore(m_device, m_imgAvailSem, nullptr); m_imgAvailSem = VK_NULL_HANDLE; }
            if (m_upFence) { m_vk->vkDestroyFence(m_device, m_upFence, nullptr); m_upFence = VK_NULL_HANDLE; }
            if (m_presFence) { m_vk->vkDestroyFence(m_device, m_presFence, nullptr); m_presFence = VK_NULL_HANDLE; }
            if (m_cmdPool) { m_vk->vkDestroyCommandPool(m_device, m_cmdPool, nullptr); m_cmdPool = VK_NULL_HANDLE; }
            m_upCmdBuf = VK_NULL_HANDLE;
            m_presCmdBuf = VK_NULL_HANDLE;
            m_vk->vkDestroyDevice(m_device, nullptr);
            m_device = VK_NULL_HANDLE;
        }
        if (m_surface && m_instance && m_vk && m_vk->vkDestroySurfaceKHR)
        {
            m_vk->vkDestroySurfaceKHR(m_instance, m_surface, nullptr);
            m_surface = VK_NULL_HANDLE;
        }
        if (m_instance && m_vk && m_vk->vkDestroyInstance)
        {
            m_vk->vkDestroyInstance(m_instance, nullptr);
            m_instance = VK_NULL_HANDLE;
        }
        if (m_vk)
        {
            delete m_vk;
            m_vk = nullptr;
        }
        if (m_vkLib)
        {
            dlclose(m_vkLib);
            m_vkLib = nullptr;
        }

        m_physDev = VK_NULL_HANDLE;
        m_queue = VK_NULL_HANDLE;
        m_initialized = false;
        m_windowed = false;
        m_dlssSrSupported = false;
        m_fsrSrSupported = false;
        m_fsrFgSupported = false;
        m_upHasPrevCam = false;
        m_fgHasPrevCam = false;
        m_upRanThisFrame = false;
        m_width = 0;
        m_height = 0;
    }

    bool VkUpscalerEngine::UploadGlTexToShared(
        const GlInteropProcs& gl,
        GLuint srcTex,
        SharedImage& dst,
        int copyW,
        int copyH,
        GLenum glFormat,
        GLenum glType,
        uint32_t bpp,
        VkCommandBuffer cmd)
    {
        if (!srcTex || !dst.image || copyW <= 0 || copyH <= 0)
            return false;

        if (m_interopMode == VkInteropMode::ExternalFd)
        {
            if (!dst.glFbo || !m_glReadFbo || !gl.glBlitFramebuffer)
                return false;
            gl.glBindFramebuffer(GL_READ_FRAMEBUFFER, m_glReadFbo);
            gl.glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, srcTex, 0);
            gl.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, dst.glFbo);
            // Y-flip from GL bottom-up [0..copyH] into Vulkan top-down [0..copyH]
            gl.glBlitFramebuffer(0, 0, copyW, copyH, 0, copyH, copyW, 0, GL_COLOR_BUFFER_BIT, GL_NEAREST);
            return true;
        }

        // CPU staging fallback: read [0..copyW, 0..copyH] from GL FBO, flip rows vertically into host-visible VkBuffer,
        // then vkCmdCopyBufferToImage into top-left [0..copyW, 0..copyH] of dst.image.
        if (!dst.stageMapped || !dst.stageBuf || !m_glReadFbo || !gl.glReadPixels)
            return false;

        const size_t rowBytes = static_cast<size_t>(copyW) * bpp;
        const size_t totalBytes = rowBytes * static_cast<size_t>(copyH);
        if (m_cpuScratch.size() < totalBytes)
            m_cpuScratch.resize(totalBytes);

        GLint prevAlign = 4;
        if (gl.glGetIntegerv) gl.glGetIntegerv(GL_PACK_ALIGNMENT, &prevAlign);
        if (gl.glPixelStorei) gl.glPixelStorei(GL_PACK_ALIGNMENT, 1);

        gl.glBindFramebuffer(GL_READ_FRAMEBUFFER, m_glReadFbo);
        gl.glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, srcTex, 0);
        gl.glReadPixels(0, 0, copyW, copyH, glFormat, glType, m_cpuScratch.data());

        if (gl.glPixelStorei) gl.glPixelStorei(GL_PACK_ALIGNMENT, prevAlign);

        auto* dstBytes = static_cast<uint8_t*>(dst.stageMapped);
        for (int y = 0; y < copyH; ++y)
        {
            const uint8_t* srcRow = m_cpuScratch.data() + static_cast<size_t>(copyH - 1 - y) * rowBytes;
            std::memcpy(dstBytes + static_cast<size_t>(y) * rowBytes, srcRow, rowBytes);
        }

        TransitionImage(cmd, dst.image, dst.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                        VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);

        VkBufferImageCopy reg{};
        reg.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        reg.imageExtent = { static_cast<uint32_t>(copyW), static_cast<uint32_t>(copyH), 1 };
        m_vk->vkCmdCopyBufferToImage(cmd, dst.stageBuf, dst.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);
        return true;
    }

    bool VkUpscalerEngine::DownloadSharedToGlFbo(
        const GlInteropProcs& gl,
        SharedImage& src,
        GLuint dstDrawFbo,
        int w,
        int h)
    {
        GLint prevRead = 0, prevDraw = 0;
        GLboolean prevScissor = gl.glIsEnabled ? gl.glIsEnabled(GL_SCISSOR_TEST) : GL_FALSE;
        if (gl.glGetIntegerv)
        {
            gl.glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &prevRead);
            gl.glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &prevDraw);
        }
        if (prevScissor && gl.glDisable) gl.glDisable(GL_SCISSOR_TEST);

        if (m_interopMode == VkInteropMode::ExternalFd)
        {
            gl.glBindFramebuffer(GL_READ_FRAMEBUFFER, src.glFbo);
            gl.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, dstDrawFbo);
            gl.glBlitFramebuffer(0, 0, w, h, 0, h, w, 0, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        }
        else if (src.stageMapped && gl.glGenTextures && gl.glTexImage2D && gl.glTexSubImage2D && gl.glBlitFramebuffer)
        {
            const size_t rowBytes = static_cast<size_t>(w) * 8;
            const size_t totalBytes = rowBytes * static_cast<size_t>(h);
            if (m_cpuScratch.size() < totalBytes)
                m_cpuScratch.resize(totalBytes);

            const auto* srcBytes = static_cast<const uint8_t*>(src.stageMapped);
            for (int y = 0; y < h; ++y)
            {
                std::memcpy(m_cpuScratch.data() + static_cast<size_t>(h - 1 - y) * rowBytes,
                            srcBytes + static_cast<size_t>(y) * rowBytes,
                            rowBytes);
            }

            GLint prevTex = 0, prevUnpack = 4;
            if (gl.glGetIntegerv)
            {
                gl.glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);
                gl.glGetIntegerv(GL_UNPACK_ALIGNMENT, &prevUnpack);
            }
            if (gl.glPixelStorei) gl.glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

            if (m_glCpuOutTex == 0)
            {
                gl.glGenTextures(1, &m_glCpuOutTex);
                gl.glBindTexture(GL_TEXTURE_2D, m_glCpuOutTex);
                gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                gl.glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, w, h, 0, GL_RGBA, GL_HALF_FLOAT, m_cpuScratch.data());
            }
            else
            {
                gl.glBindTexture(GL_TEXTURE_2D, m_glCpuOutTex);
                gl.glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_HALF_FLOAT, m_cpuScratch.data());
            }
            gl.glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex));
            if (gl.glPixelStorei) gl.glPixelStorei(GL_UNPACK_ALIGNMENT, prevUnpack);

            gl.glBindFramebuffer(GL_READ_FRAMEBUFFER, m_glReadFbo);
            gl.glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m_glCpuOutTex, 0);
            gl.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, dstDrawFbo);
            gl.glBlitFramebuffer(0, 0, w, h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        }

        gl.glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(prevRead));
        gl.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(prevDraw));
        if (prevScissor && gl.glEnable) gl.glEnable(GL_SCISSOR_TEST);
        return true;
    }

    bool VkUpscalerEngine::ExecuteUpscale(
        const GlInteropProcs& gl,
        GLuint glColorInTex,
        GLuint glDepthInTex,
        GLuint glMvecInTex,
        GLuint dstDrawFbo,
        int renderW,
        int renderH,
        float jitterPxX,
        float jitterPxY,
        float frameDeltaMs,
        const CameraMeta& cam,
        const UpscalerSettings& settings,
        bool directToPresent)
    {
        if (!m_initialized || !glColorInTex || !glDepthInTex || !glMvecInTex)
            return false;

        const bool useDirect = directToPresent && m_windowed && m_swapchain != VK_NULL_HANDLE &&
                               m_compDescSetDirect != VK_NULL_HANDLE;
        m_upDirectToPresent = false;

        const UpscalerBackend activeBackend = ResolveUpscalerBackend(settings.backend);
        if (activeBackend == UpscalerBackend::Off)
            return false;
        if (!m_loggedSrFallback && settings.backend != UpscalerBackend::Auto && activeBackend != settings.backend)
        {
            m_loggedSrFallback = true;
            omwhdr::LogWarn("[SR-VK] Requested backend unavailable on this GPU; automatically falling back to %s",
                activeBackend == UpscalerBackend::DlssSr ? "NVIDIA DLSS-SR" : "AMD FSR 3.1");
        }

        renderW = std::clamp(renderW, 64, m_width);
        renderH = std::clamp(renderH, 64, m_height);

        m_vk->vkWaitForFences(m_device, 1, &m_upFence, VK_TRUE, kWaitTimeoutNs);
        m_vk->vkResetFences(m_device, 1, &m_upFence);
        m_vk->vkResetCommandBuffer(m_upCmdBuf, 0);

        VkCommandBufferBeginInfo bi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr };
        m_vk->vkBeginCommandBuffer(m_upCmdBuf, &bi);

        // 1. Copy render-res GL inputs into Vulkan images (Y-flipped)
        {
            GLint prevRead = 0, prevDraw = 0;
            GLboolean prevScissor = gl.glIsEnabled ? gl.glIsEnabled(GL_SCISSOR_TEST) : GL_FALSE;
            if (gl.glGetIntegerv)
            {
                gl.glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &prevRead);
                gl.glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &prevDraw);
            }
            if (prevScissor && gl.glDisable) gl.glDisable(GL_SCISSOR_TEST);

            UploadGlTexToShared(gl, glColorInTex, m_upColorIn, renderW, renderH, GL_RGBA, GL_HALF_FLOAT, 8, m_upCmdBuf);
            UploadGlTexToShared(gl, glDepthInTex, m_upDepthIn, renderW, renderH, GL_RED,  GL_FLOAT,      4, m_upCmdBuf);
            UploadGlTexToShared(gl, glMvecInTex,  m_upMvecIn,  renderW, renderH, GL_RG,   GL_HALF_FLOAT, 4, m_upCmdBuf);

            gl.glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(prevRead));
            gl.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(prevDraw));
            if (prevScissor && gl.glEnable) gl.glEnable(GL_SCISSOR_TEST);

            if (m_interopMode == VkInteropMode::ExternalFd)
            {
                if (m_useExtSem)
                {
                    if (useDirect)
                    {
                        const GLuint texs[3] = { m_upColorIn.glTex, m_upDepthIn.glTex, m_upMvecIn.glTex };
                        const GLenum lays[3] = { GL_LAYOUT_GENERAL_EXT, GL_LAYOUT_GENERAL_EXT, GL_LAYOUT_GENERAL_EXT };
                        gl.glSignalSemaphoreEXT(m_glSignalSem, 0, nullptr, 3, texs, lays);
                    }
                    else
                    {
                        const GLuint texs[4] = { m_upColorIn.glTex, m_upDepthIn.glTex, m_upMvecIn.glTex, m_upDisplayOut.glTex };
                        const GLenum lays[4] = { GL_LAYOUT_GENERAL_EXT, GL_LAYOUT_GENERAL_EXT, GL_LAYOUT_GENERAL_EXT, GL_LAYOUT_GENERAL_EXT };
                        gl.glSignalSemaphoreEXT(m_glSignalSem, 0, nullptr, 4, texs, lays);
                    }
                    gl.glFlush();
                }
                else
                {
                    gl.glFinish();
                }
            }
        }

        // 2. Discontinuity / resolution-change / shader-recompile-hitch temporal reset check
        bool reset = !m_upHasPrevCam ||
                     (activeBackend != m_lastUpBackend) ||
                     (renderW != m_lastUpRenderW) ||
                     (renderH != m_lastUpRenderH) ||
                     (cam.isInterior != m_upPrevIsInterior) ||
                     (frameDeltaMs > 100.0f);
        if (m_upHasPrevCam && cam.valid)
        {
            const float dx = cam.eyePos[0] - m_upPrevCamPos[0];
            const float dy = cam.eyePos[1] - m_upPrevCamPos[1];
            const float dz = cam.eyePos[2] - m_upPrevCamPos[2];
            if (dx * dx + dy * dy + dz * dz > 500.0f * 500.0f)
                reset = true;
        }

        // Transition inputs to SHADER_READ_ONLY_OPTIMAL and upscaledLinear to GENERAL
        TransitionImage(m_upCmdBuf, m_upColorIn.image, m_upColorIn.layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                        VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        TransitionImage(m_upCmdBuf, m_upDepthIn.image, m_upDepthIn.layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                        VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        TransitionImage(m_upCmdBuf, m_upMvecIn.image, m_upMvecIn.layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                        VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        TransitionImage(m_upCmdBuf, m_upscaledLinear.image, m_upscaledLinear.layout, VK_IMAGE_LAYOUT_GENERAL,
                        VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                        VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

        bool upscaleOk = false;

        // 3A. NVIDIA DLSS-SR (Native Linux NGX Vulkan)
        if (activeBackend == UpscalerBackend::DlssSr && m_dlssSrSupported)
        {
            DlssVkEvalInputs in{};
            in.colorImage = m_upColorIn.image;
            in.colorView = m_upColorIn.view;
            in.colorFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
            in.colorWidth = static_cast<uint32_t>(m_width);
            in.colorHeight = static_cast<uint32_t>(m_height);
            in.depthImage = m_upDepthIn.image;
            in.depthView = m_upDepthIn.view;
            in.depthFormat = VK_FORMAT_R32_SFLOAT;
            in.mvecImage = m_upMvecIn.image;
            in.mvecView = m_upMvecIn.view;
            in.mvecFormat = VK_FORMAT_R16G16_SFLOAT;
            in.outputImage = m_upscaledLinear.image;
            in.outputView = m_upscaledLinear.view;
            in.outputFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
            in.outputWidth = static_cast<uint32_t>(m_width);
            in.outputHeight = static_cast<uint32_t>(m_height);
            in.renderWidth = static_cast<uint32_t>(renderW);
            in.renderHeight = static_cast<uint32_t>(renderH);
            in.jitterPxX = jitterPxX;
            in.jitterPxY = jitterPxY;
            in.frameDeltaMs = frameDeltaMs;
            in.reset = reset;
            in.depthInverted = cam.depthInverted;
            in.settings = settings;

            upscaleOk = m_ngx.Evaluate(m_upCmdBuf, in);
            if (!upscaleOk && m_fsrSrSupported)
            {
                omwhdr::LogWarn("[NGX-VK] DLSS-SR evaluate failed; falling back to AMD FSR 3.1");
                m_dlssSrSupported = false;
            }
        }

        // 3B. AMD FidelityFX SDK v1.1.4 FSR 3.1.4 Vulkan Super Resolution
        if (!upscaleOk && m_fsrSrSupported)
        {
            if (EnsureFsrUpscalerContext(settings.linearHdr, cam.depthInverted))
            {
                const float nearP = std::max(cam.nearPlane, 0.1f);
                const float farP = std::max(cam.farPlane, nearP + 1.0f);

                // Generate frame-rate-independent (~100 ms EMA) dynamic-object reactive mask
                // (catches zero-MV walking/sprinting NPCs at any FPS from 30 to 500+).
                if (m_fsrReactiveReady)
                {
                    const uint32_t prevIdx = m_fsrHistIdx;
                    const uint32_t curIdx = 1u - prevIdx;
                    SharedImage& prevHist = m_fsrHistory[prevIdx];
                    SharedImage& curHist  = m_fsrHistory[curIdx];

                    TransitionImage(m_upCmdBuf, prevHist.image, prevHist.layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                    VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
                    TransitionImage(m_upCmdBuf, curHist.image, curHist.layout, VK_IMAGE_LAYOUT_GENERAL,
                                    VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
                    TransitionImage(m_upCmdBuf, m_fsrReactiveMask.image, m_fsrReactiveMask.layout, VK_IMAGE_LAYOUT_GENERAL,
                                    VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

                    m_vk->vkCmdBindPipeline(m_upCmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, m_fsrReactivePipeline);
                    m_vk->vkCmdBindDescriptorSets(m_upCmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, m_fsrReactivePipeLayout, 0, 1, &m_fsrReactiveDescSets[prevIdx], 0, nullptr);

                    const float dtClamped = std::clamp(frameDeltaMs, 0.5f, 100.0f);
                    FsrReactivePushConsts rpc{};
                    rpc.renderW = static_cast<uint32_t>(renderW);
                    rpc.renderH = static_cast<uint32_t>(renderH);
                    rpc.prevRenderW = m_fsrPrevRenderW;
                    rpc.prevRenderH = m_fsrPrevRenderH;
                    rpc.depthInverted = cam.depthInverted ? 1u : 0u;
                    rpc.hasPrev = (!reset && m_fsrHasPrevFrame) ? 1u : 0u;
                    rpc.nearPlane = nearP;
                    rpc.farPlane = farP;
                    rpc.emaAlpha = std::clamp(1.0f - std::exp(-dtClamped / 100.0f), 0.015f, 0.45f);
                    m_vk->vkCmdPushConstants(m_upCmdBuf, m_fsrReactivePipeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(rpc), &rpc);
                    m_vk->vkCmdDispatch(m_upCmdBuf, (rpc.renderW + 7u) / 8u, (rpc.renderH + 7u) / 8u, 1u);

                    TransitionImage(m_upCmdBuf, m_fsrReactiveMask.image, m_fsrReactiveMask.layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                    VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

                    m_fsrHistIdx = curIdx;
                    m_fsrHasPrevFrame = true;
                    m_fsrPrevRenderW = static_cast<uint32_t>(renderW);
                    m_fsrPrevRenderH = static_cast<uint32_t>(renderH);
                }

                FfxFsr3UpscalerDispatchDescription dd{};
                dd.commandList = ffxGetCommandListVK(m_upCmdBuf);
                dd.color = ffxGetResourceVK(m_upColorIn.image,
                    ffxGetImageResourceDescriptionVK(m_upColorIn.image, m_upColorIn.createInfo),
                    L"OMW_Color", FFX_RESOURCE_STATE_COMPUTE_READ);
                dd.depth = ffxGetResourceVK(m_upDepthIn.image,
                    ffxGetImageResourceDescriptionVK(m_upDepthIn.image, m_upDepthIn.createInfo),
                    L"OMW_Depth", FFX_RESOURCE_STATE_COMPUTE_READ);
                dd.motionVectors = ffxGetResourceVK(m_upMvecIn.image,
                    ffxGetImageResourceDescriptionVK(m_upMvecIn.image, m_upMvecIn.createInfo),
                    L"OMW_Mvec", FFX_RESOURCE_STATE_COMPUTE_READ);
                if (m_fsrReactiveReady)
                {
                    FfxResource reactiveRes = ffxGetResourceVK(m_fsrReactiveMask.image,
                        ffxGetImageResourceDescriptionVK(m_fsrReactiveMask.image, m_fsrReactiveMask.createInfo),
                        L"OMW_Reactive", FFX_RESOURCE_STATE_COMPUTE_READ);
                    // Feed BOTH reactive (resets fAccumulation via fShadingChange) AND transparencyAndComposition
                    // Suppresses fNewLockIntensity & LumaInstability via fReactiveMask in FSR 3.1.4 accumulate.
                    dd.reactive = reactiveRes;
                    dd.transparencyAndComposition = reactiveRes;
                }
                dd.output = ffxGetResourceVK(m_upscaledLinear.image,
                    ffxGetImageResourceDescriptionVK(m_upscaledLinear.image, m_upscaledLinear.createInfo, FFX_RESOURCE_USAGE_UAV),
                    L"OMW_Output", FFX_RESOURCE_STATE_UNORDERED_ACCESS);

                if (m_upSharedResCreated)
                {
                    dd.dilatedDepth = m_ffxInterface.fpGetResource(&m_ffxInterface, m_upSharedDilatedDepth);
                    dd.dilatedMotionVectors = m_ffxInterface.fpGetResource(&m_ffxInterface, m_upSharedDilatedMvec);
                    dd.reconstructedPrevNearestDepth = m_ffxInterface.fpGetResource(&m_ffxInterface, m_upSharedReconstructedDepth);
                }

                dd.jitterOffset = { jitterPxX, jitterPxY };
                dd.motionVectorScale = { static_cast<float>(renderW), static_cast<float>(renderH) };
                dd.renderSize = { static_cast<uint32_t>(renderW), static_cast<uint32_t>(renderH) };
                dd.upscaleSize = { static_cast<uint32_t>(m_width), static_cast<uint32_t>(m_height) };
                dd.enableSharpening = (settings.sharpness > 0.001f);
                dd.sharpness = std::clamp(settings.sharpness, 0.0f, 1.0f);
                dd.frameTimeDelta = std::clamp(frameDeltaMs, 1.0f, 1000.0f);
                dd.preExposure = 1.0f;
                dd.reset = reset;
                dd.cameraNear = cam.depthInverted ? farP : nearP;
                dd.cameraFar = cam.depthInverted ? nearP : farP;
                dd.cameraFovAngleVertical = std::clamp(cam.fovRad, 0.1f, 3.0f);
                dd.viewSpaceToMetersFactor = 0.0142875f;
                dd.flags = 0;

                FfxErrorCode rc = ffxFsr3UpscalerContextDispatch(&m_ffxUpscalerCtx, &dd);
                if (rc == FFX_OK)
                    upscaleOk = true;
                else
                    omwhdr::LogWarn("[FSR3-VK] ffxFsr3UpscalerContextDispatch failed (rc=%d)", static_cast<int>(rc));
            }
        }

        if (cam.valid)
        {
            m_upPrevCamPos[0] = cam.eyePos[0];
            m_upPrevCamPos[1] = cam.eyePos[1];
            m_upPrevCamPos[2] = cam.eyePos[2];
            m_upPrevIsInterior = cam.isInterior;
            m_upHasPrevCam = true;
        }
        m_lastUpBackend = upscaleOk ? (m_dlssSrSupported && activeBackend == UpscalerBackend::DlssSr ? UpscalerBackend::DlssSr : UpscalerBackend::Fsr31) : UpscalerBackend::Off;
        m_lastUpRenderW = renderW;
        m_lastUpRenderH = renderH;
        m_lastUpJitterX = jitterPxX;
        m_lastUpJitterY = jitterPxY;

        if (!upscaleOk)
        {
            m_vk->vkEndCommandBuffer(m_upCmdBuf);
            m_upHasPrevCam = false;
            return false;
        }

        // 4. Post-compute pass: linear HDR -> OpenMW extended sRGB + optional debug views
        TransitionImage(m_upCmdBuf, m_upscaledLinear.image, m_upscaledLinear.layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        TransitionImage(m_upCmdBuf, m_upDisplayOut.image, m_upDisplayOut.layout, VK_IMAGE_LAYOUT_GENERAL,
                        VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                        VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

        m_vk->vkCmdBindPipeline(m_upCmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, m_upPostPipeline);
        m_vk->vkCmdBindDescriptorSets(m_upCmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, m_upPostPipeLayout, 0, 1, &m_upPostDescSet, 0, nullptr);

        UpPostPushConsts pc{};
        pc.displayW = static_cast<uint32_t>(m_width);
        pc.displayH = static_cast<uint32_t>(m_height);
        pc.renderW = static_cast<uint32_t>(renderW);
        pc.renderH = static_cast<uint32_t>(renderH);
        pc.encodeSrgb = settings.linearHdr ? 1u : 0u;
        pc.debugView = static_cast<uint32_t>(std::clamp(settings.debugView, 0, 4));
        pc.scaleU = static_cast<float>(renderW) / static_cast<float>(m_width);
        pc.scaleV = static_cast<float>(renderH) / static_cast<float>(m_height);
        m_vk->vkCmdPushConstants(m_upCmdBuf, m_upPostPipeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
        m_vk->vkCmdDispatch(m_upCmdBuf, (pc.displayW + 7u) / 8u, (pc.displayH + 7u) / 8u, 1u);

        if (m_interopMode == VkInteropMode::CpuStaging && !useDirect)
        {
            TransitionImage(m_upCmdBuf, m_upDisplayOut.image, m_upDisplayOut.layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                            VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
            VkBufferImageCopy reg{};
            reg.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            reg.imageExtent = { static_cast<uint32_t>(m_width), static_cast<uint32_t>(m_height), 1 };
            m_vk->vkCmdCopyImageToBuffer(m_upCmdBuf, m_upDisplayOut.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, m_upDisplayOut.stageBuf, 1, &reg);
        }
        else
        {
            TransitionImage(m_upCmdBuf, m_upDisplayOut.image, m_upDisplayOut.layout, VK_IMAGE_LAYOUT_GENERAL,
                            VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT,
                            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
            TransitionImage(m_upCmdBuf, m_upColorIn.image, m_upColorIn.layout, VK_IMAGE_LAYOUT_GENERAL,
                            VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_MEMORY_WRITE_BIT,
                            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
            TransitionImage(m_upCmdBuf, m_upDepthIn.image, m_upDepthIn.layout, VK_IMAGE_LAYOUT_GENERAL,
                            VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_MEMORY_WRITE_BIT,
                            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
            TransitionImage(m_upCmdBuf, m_upMvecIn.image, m_upMvecIn.layout, VK_IMAGE_LAYOUT_GENERAL,
                            VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_MEMORY_WRITE_BIT,
                            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
        }

        m_vk->vkEndCommandBuffer(m_upCmdBuf);

        VkSubmitInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &m_upCmdBuf;
        VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        if (m_interopMode == VkInteropMode::ExternalFd && m_useExtSem)
        {
            si.waitSemaphoreCount = 1;
            si.pWaitSemaphores = &m_glToVkSem;
            si.pWaitDstStageMask = &waitStage;
            si.signalSemaphoreCount = 1;
            si.pSignalSemaphores = &m_vkToGlSem;
        }

        {
            std::unique_lock<std::mutex> qLock;
            if (m_presentQueue == m_queue)
                qLock = std::unique_lock<std::mutex>(m_queueMutex);
            if (m_vk->vkQueueSubmit(m_queue, 1, &si, m_upFence) != VK_SUCCESS)
                return false;
        }

        if (m_interopMode == VkInteropMode::ExternalFd && m_useExtSem)
        {
            if (useDirect)
            {
                const GLuint texs[3] = { m_upColorIn.glTex, m_upDepthIn.glTex, m_upMvecIn.glTex };
                const GLenum lays[3] = { GL_LAYOUT_GENERAL_EXT, GL_LAYOUT_GENERAL_EXT, GL_LAYOUT_GENERAL_EXT };
                gl.glWaitSemaphoreEXT(m_glWaitSem, 0, nullptr, 3, texs, lays);
            }
            else
            {
                const GLuint texs[4] = { m_upColorIn.glTex, m_upDepthIn.glTex, m_upMvecIn.glTex, m_upDisplayOut.glTex };
                const GLenum lays[4] = { GL_LAYOUT_GENERAL_EXT, GL_LAYOUT_GENERAL_EXT, GL_LAYOUT_GENERAL_EXT, GL_LAYOUT_GENERAL_EXT };
                gl.glWaitSemaphoreEXT(m_glWaitSem, 0, nullptr, 4, texs, lays);
            }
        }
        else if (!useDirect)
        {
            m_vk->vkWaitForFences(m_device, 1, &m_upFence, VK_TRUE, kWaitTimeoutNs);
        }

        // 5. Write upscaled result back into OpenMW's draw FBO (skipped when presenting directly from Vulkan).
        if (!useDirect)
            DownloadSharedToGlFbo(gl, m_upDisplayOut, dstDrawFbo, m_width, m_height);
        m_upDirectToPresent = useDirect;
        m_upRanThisFrame = true;
        return true;
    }

    void VkUpscalerEngine::UpdateReflexMode(int desiredMode)
    {
#if defined(VK_NV_low_latency2) && defined(VK_KHR_present_id)
        if (!m_swapchainLowLatency || !m_swapchain || !m_vk || !m_vk->vkSetLatencySleepModeNV)
            return;
        desiredMode = std::clamp(desiredMode, 0, 2);
        if (desiredMode == m_appliedReflexMode)
            return;

        VkLatencySleepModeInfoNV info{};
        info.sType = VK_STRUCTURE_TYPE_LATENCY_SLEEP_MODE_INFO_NV;
        info.lowLatencyMode = (desiredMode > 0) ? VK_TRUE : VK_FALSE;
        info.lowLatencyBoost = (desiredMode == 2) ? VK_TRUE : VK_FALSE;
        info.minimumIntervalUs = 0;

        VkResult r = m_vk->vkSetLatencySleepModeNV(m_device, m_swapchain, &info);
        if (r == VK_SUCCESS)
        {
            m_appliedReflexMode = desiredMode;
            omwhdr::LogInfo("[VK] NVIDIA Reflex (VK_NV_low_latency2) -> %s",
                desiredMode == 0 ? "OFF" : (desiredMode == 1 ? "ON" : "ON + Boost"));
        }
        else
        {
            omwhdr::LogWarn("[VK] vkSetLatencySleepModeNV failed (%d); disabling Reflex on this swapchain.", static_cast<int>(r));
            m_swapchainLowLatency = false;
        }
#else
        (void)desiredMode;
#endif
    }

    void VkUpscalerEngine::RunReflexSleep()
    {
#if defined(VK_NV_low_latency2) && defined(VK_KHR_present_id)
        if (!m_swapchainLowLatency || m_appliedReflexMode <= 0 || !m_swapchain ||
            !m_reflexSleepSem || !m_vk || !m_vk->vkLatencySleepNV || !m_vk->vkWaitSemaphores)
            return;

        const uint64_t nextVal = ++m_reflexSleepVal;
        VkLatencySleepInfoNV sleepInfo{};
        sleepInfo.sType = VK_STRUCTURE_TYPE_LATENCY_SLEEP_INFO_NV;
        sleepInfo.signalSemaphore = m_reflexSleepSem;
        sleepInfo.value = nextVal;

        if (m_vk->vkLatencySleepNV(m_device, m_swapchain, &sleepInfo) == VK_SUCCESS)
        {
            VkSemaphoreWaitInfo wi{};
            wi.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO;
            wi.semaphoreCount = 1;
            wi.pSemaphores = &m_reflexSleepSem;
            wi.pValues = &nextVal;
            // Bounded 100 ms wait so a hidden Wayland surface can never hang OpenMW.
            m_vk->vkWaitSemaphores(m_device, &wi, 100000000ULL);
        }
#endif
    }

    void VkUpscalerEngine::SetLatencyMarker(uint64_t presentId, uint32_t marker)
    {
#if defined(VK_NV_low_latency2) && defined(VK_KHR_present_id)
        if (!m_swapchainLowLatency || !m_swapchain || !m_vk || !m_vk->vkSetLatencyMarkerNV || presentId == 0)
            return;
        VkSetLatencyMarkerInfoNV mi{};
        mi.sType = VK_STRUCTURE_TYPE_SET_LATENCY_MARKER_INFO_NV;
        mi.presentID = presentId;
        mi.marker = static_cast<VkLatencyMarkerNV>(marker);
        m_vk->vkSetLatencyMarkerNV(m_device, m_swapchain, &mi);
#else
        (void)presentId;
        (void)marker;
#endif
    }

    void VkUpscalerEngine::DestroyPacerResources()
    {
        StopPacerThread();
        if (!m_device || !m_vk)
            return;

        for (uint32_t s = 0; s < kPacerSlots; ++s)
        {
            PacerSlot& slot = m_pacerSlots[s];
            if (slot.compFb) { m_vk->vkDestroyFramebuffer(m_device, slot.compFb, nullptr); slot.compFb = VK_NULL_HANDLE; }
            DestroySharedImage(slot.realFinal, nullptr);
            for (uint32_t k = 0; k < kMaxFgGenFrames; ++k)
            {
                if (slot.uiOverlayFb[k]) { m_vk->vkDestroyFramebuffer(m_device, slot.uiOverlayFb[k], nullptr); slot.uiOverlayFb[k] = VK_NULL_HANDLE; }
                DestroySharedImage(slot.interpFinal[k], nullptr);
            }
            if (slot.workDoneFence) { m_vk->vkDestroyFence(m_device, slot.workDoneFence, nullptr); slot.workDoneFence = VK_NULL_HANDLE; }
            slot.cmdBuf = VK_NULL_HANDLE;
            slot.allocatedGenCount = 0;
            slot.inUseByPacer = false;
            slot.presentGenCount = 0;
        }
        if (m_pacerAcqSem) { m_vk->vkDestroySemaphore(m_device, m_pacerAcqSem, nullptr); m_pacerAcqSem = VK_NULL_HANDLE; }
        if (m_pacerFence) { m_vk->vkDestroyFence(m_device, m_pacerFence, nullptr); m_pacerFence = VK_NULL_HANDLE; }
        if (m_pacerCmdPool) { m_vk->vkDestroyCommandPool(m_device, m_pacerCmdPool, nullptr); m_pacerCmdPool = VK_NULL_HANDLE; }
        if (m_pacerSlotCmdPool) { m_vk->vkDestroyCommandPool(m_device, m_pacerSlotCmdPool, nullptr); m_pacerSlotCmdPool = VK_NULL_HANDLE; }
        m_pacerCmdBuf = VK_NULL_HANDLE;
        m_pacerResourcesReady = false;
        m_nextPacerSlot = 0;
    }

    bool VkUpscalerEngine::EnsurePacerResources(uint32_t neededGenCount, const GlInteropProcs& gl)
    {
        if (!m_windowed || !m_device || !m_compRenderPass || !m_uiOverlayRenderPass || !m_hudlessImg.view)
            return false;

        neededGenCount = std::clamp<uint32_t>(neededGenCount, 1u, kMaxFgGenFrames);

        if (!m_pacerResourcesReady)
        {
            VkCommandPoolCreateInfo cpci{};
            cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
            cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
            cpci.queueFamilyIndex = m_queueFamily;
            if (m_vk->vkCreateCommandPool(m_device, &cpci, nullptr, &m_pacerCmdPool) != VK_SUCCESS)
                return false;

            VkCommandBufferAllocateInfo pcbai{};
            pcbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
            pcbai.commandPool = m_pacerCmdPool;
            pcbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            pcbai.commandBufferCount = 1;
            if (m_vk->vkAllocateCommandBuffers(m_device, &pcbai, &m_pacerCmdBuf) != VK_SUCCESS)
                return false;

            VkFenceCreateInfo fci{ VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, VK_FENCE_CREATE_SIGNALED_BIT };
            if (m_vk->vkCreateFence(m_device, &fci, nullptr, &m_pacerFence) != VK_SUCCESS)
                return false;

            VkSemaphoreCreateInfo sci{ VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, nullptr, 0 };
            if (m_vk->vkCreateSemaphore(m_device, &sci, nullptr, &m_pacerAcqSem) != VK_SUCCESS)
                return false;

            if (m_vk->vkCreateCommandPool(m_device, &cpci, nullptr, &m_pacerSlotCmdPool) != VK_SUCCESS)
                return false;

            VkCommandBuffer slotCmds[kPacerSlots]{};
            VkCommandBufferAllocateInfo scbai{};
            scbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
            scbai.commandPool = m_pacerSlotCmdPool;
            scbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            scbai.commandBufferCount = kPacerSlots;
            if (m_vk->vkAllocateCommandBuffers(m_device, &scbai, slotCmds) != VK_SUCCESS)
                return false;

            const VkImageUsageFlags slotUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
            for (uint32_t s = 0; s < kPacerSlots; ++s)
            {
                PacerSlot& slot = m_pacerSlots[s];
                slot.cmdBuf = slotCmds[s];
                if (m_vk->vkCreateFence(m_device, &fci, nullptr, &slot.workDoneFence) != VK_SUCCESS)
                    return false;
                if (!CreateSharedImage(static_cast<int>(m_swapExtent.width), static_cast<int>(m_swapExtent.height),
                                       m_swapFormat, GL_RGBA8, slotUsage, false, false, 0, slot.realFinal, gl))
                    return false;

                VkImageView atts[2] = { slot.realFinal.view, m_hudlessImg.view };
                VkFramebufferCreateInfo fbci{};
                fbci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
                fbci.renderPass = m_compRenderPass;
                fbci.attachmentCount = 2;
                fbci.pAttachments = atts;
                fbci.width = m_swapExtent.width;
                fbci.height = m_swapExtent.height;
                fbci.layers = 1;
                if (m_vk->vkCreateFramebuffer(m_device, &fbci, nullptr, &slot.compFb) != VK_SUCCESS)
                    return false;
            }
            m_pacerResourcesReady = true;
        }

        // Grow per-slot interpolated target images on demand (1 for 2x, up to 5 for 6x MFG).
        const VkImageUsageFlags slotUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        for (uint32_t s = 0; s < kPacerSlots; ++s)
        {
            PacerSlot& slot = m_pacerSlots[s];
            while (slot.allocatedGenCount < neededGenCount)
            {
                const uint32_t k = slot.allocatedGenCount;
                if (!CreateSharedImage(static_cast<int>(m_swapExtent.width), static_cast<int>(m_swapExtent.height),
                                       m_swapFormat, GL_RGBA8, slotUsage, false, false, 0, slot.interpFinal[k], gl))
                    return false;
                VkFramebufferCreateInfo fbci{};
                fbci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
                fbci.renderPass = m_uiOverlayRenderPass;
                fbci.attachmentCount = 1;
                fbci.pAttachments = &slot.interpFinal[k].view;
                fbci.width = m_swapExtent.width;
                fbci.height = m_swapExtent.height;
                fbci.layers = 1;
                if (m_vk->vkCreateFramebuffer(m_device, &fbci, nullptr, &slot.uiOverlayFb[k]) != VK_SUCCESS)
                    return false;
                slot.allocatedGenCount = k + 1;
            }
        }
        return true;
    }

    void VkUpscalerEngine::StartPacerThread()
    {
        if (m_pacerRunning)
            return;
        m_pacerStop = false;
        m_pacerSwapchainOutOfDate.store(false, std::memory_order_relaxed);
        const char* psEnv = std::getenv("OPENMW_DLSS_FSR_PACER_STATS");
        m_pacerStatsEnabled = (psEnv && psEnv[0] == '1');
        m_pacerStatsHasLast = false;
        m_pacerStatsIntervalsMs.clear();
        m_pacerStatsIntervalsMs.reserve(2048);
        m_pacerRunning = true;
        m_pacerThread = std::thread(&VkUpscalerEngine::PacerThreadMain, this);
    }

    void VkUpscalerEngine::DrainPacer()
    {
        if (!m_pacerRunning)
            return;
        std::unique_lock<std::mutex> lk(m_pacerMutex);
        m_pacerCv.wait(lk, [&]() {
            if (!m_pacerQueue.empty())
                return false;
            for (uint32_t s = 0; s < kPacerSlots; ++s)
                if (m_pacerSlots[s].inUseByPacer)
                    return false;
            return true;
        });
    }

    void VkUpscalerEngine::StopPacerThread()
    {
        if (!m_pacerRunning)
            return;
        {
            std::lock_guard<std::mutex> lk(m_pacerMutex);
            m_pacerStop = true;
        }
        m_pacerCv.notify_all();
        if (m_pacerThread.joinable())
            m_pacerThread.join();
        m_pacerRunning = false;
        m_pacerStop = false;
        m_pacerQueue.clear();
        for (uint32_t s = 0; s < kPacerSlots; ++s)
            m_pacerSlots[s].inUseByPacer = false;
    }

    void VkUpscalerEngine::PacerThreadMain()
    {
        while (true)
        {
            uint32_t slotIdx = 0;
            {
                std::unique_lock<std::mutex> lk(m_pacerMutex);
                m_pacerCv.wait(lk, [&]() { return m_pacerStop || !m_pacerQueue.empty(); });
                if (m_pacerStop && m_pacerQueue.empty())
                    break;
                slotIdx = m_pacerQueue.front();
                m_pacerQueue.pop_front();
            }

            PacerSlot& slot = m_pacerSlots[slotIdx];
            // Wait until the render queue finished writing realFinal + interpFinal[0..presentGenCount-1].
            m_vk->vkWaitForFences(m_device, 1, &slot.workDoneFence, VK_TRUE, kWaitTimeoutNs);

            const uint32_t genCount = slot.presentGenCount;
            const uint32_t totalFrames = genCount + 1u;
            // Only sleep on intra-slot gaps (p = 1..totalFrames-1), anchored to p=0's present time.
            // Total intra-slot span is (N-1)/N of the base interval, leaving the final 1/N gap to the
            // natural arrival of the next slot (avoids a self-throttling feedback loop).
            // When the next double-buffered slot is already queued, apply a slight 0.94 headroom factor
            // so stale slow intervals converge immediately to full uncapped / VSync / MangoHud speed
            // without dumping sub-frames in an unpaced burst.
            const double rawStepNs = std::clamp(slot.intervalNs / static_cast<double>(totalFrames), 200000.0, 33000000.0);
            std::chrono::steady_clock::time_point slotAnchorTime{};

            for (uint32_t p = 0; p < totalFrames; ++p)
            {
                if (m_pacerSwapchainOutOfDate.load(std::memory_order_relaxed))
                    break;

                if (p > 0)
                {
                    bool nextQueued = false;
                    {
                        std::lock_guard<std::mutex> lk(m_pacerMutex);
                        nextQueued = !m_pacerQueue.empty();
                    }
                    const double effStepNs = nextQueued ? (rawStepNs * 0.94) : rawStepNs;
                    const auto targetTime = slotAnchorTime + std::chrono::nanoseconds(static_cast<int64_t>(effStepNs * static_cast<double>(p)));
                    if (std::chrono::steady_clock::now() < targetTime)
                    {
                        std::unique_lock<std::mutex> lk(m_pacerMutex);
                        m_pacerCv.wait_until(lk, targetTime, [&]() { return m_pacerStop; });
                        if (m_pacerStop)
                            break;
                    }
                }

                uint32_t swapIdx = 0;
                VkResult acqRes = m_vk->vkAcquireNextImageKHR(m_device, m_swapchain, 250000000ULL, m_pacerAcqSem, VK_NULL_HANDLE, &swapIdx);
                if (acqRes == VK_ERROR_OUT_OF_DATE_KHR)
                {
                    m_pacerSwapchainOutOfDate.store(true, std::memory_order_relaxed);
                    break;
                }
                if (acqRes != VK_SUCCESS && acqRes != VK_SUBOPTIMAL_KHR)
                    continue;

                m_vk->vkWaitForFences(m_device, 1, &m_pacerFence, VK_TRUE, kWaitTimeoutNs);
                m_vk->vkResetFences(m_device, 1, &m_pacerFence);
                m_vk->vkResetCommandBuffer(m_pacerCmdBuf, 0);

                VkCommandBufferBeginInfo bi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr };
                m_vk->vkBeginCommandBuffer(m_pacerCmdBuf, &bi);

                VkImage srcImg = (p < genCount) ? slot.interpFinal[p].image : slot.realFinal.image;
                VkImage dstImg = m_swapImages[swapIdx];

                VkImageMemoryBarrier toDst{};
                toDst.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
                toDst.srcAccessMask = 0;
                toDst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                toDst.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
                toDst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                toDst.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                toDst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                toDst.image = dstImg;
                toDst.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
                m_vk->vkCmdPipelineBarrier(m_pacerCmdBuf,
                    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                    0, 0, nullptr, 0, nullptr, 1, &toDst);

                VkImageCopy copyReg{};
                copyReg.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
                copyReg.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
                copyReg.extent = { m_swapExtent.width, m_swapExtent.height, 1 };
                m_vk->vkCmdCopyImage(m_pacerCmdBuf,
                    srcImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    dstImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    1, &copyReg);

                VkImageMemoryBarrier toPres{};
                toPres.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
                toPres.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                toPres.dstAccessMask = 0;
                toPres.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                toPres.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
                toPres.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                toPres.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                toPres.image = dstImg;
                toPres.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
                m_vk->vkCmdPipelineBarrier(m_pacerCmdBuf,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                    0, 0, nullptr, 0, nullptr, 1, &toPres);

                m_vk->vkEndCommandBuffer(m_pacerCmdBuf);

                VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_TRANSFER_BIT;
                VkSubmitInfo si{};
                si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
                si.waitSemaphoreCount = 1;
                si.pWaitSemaphores = &m_pacerAcqSem;
                si.pWaitDstStageMask = &waitStage;
                si.commandBufferCount = 1;
                si.pCommandBuffers = &m_pacerCmdBuf;
                si.signalSemaphoreCount = 1;
                si.pSignalSemaphores = &m_renderDoneSems[swapIdx];

                const bool isRealFrame = (p == genCount);
                const uint64_t presId = slot.realPresentId;

                VkResult subRes = VK_SUCCESS;
                VkResult presRes = VK_SUCCESS;
                {
                    std::unique_lock<std::mutex> qLock;
                    if (m_presentQueue == m_queue)
                        qLock = std::unique_lock<std::mutex>(m_queueMutex);

                    subRes = m_vk->vkQueueSubmit(m_presentQueue, 1, &si, m_pacerFence);
                    if (subRes == VK_SUCCESS)
                    {
#if defined(VK_NV_low_latency2) && defined(VK_KHR_present_id)
                        if (m_swapchainLowLatency && presId > 0)
                        {
                            SetLatencyMarker(presId, isRealFrame
                                ? VK_LATENCY_MARKER_PRESENT_START_NV
                                : VK_LATENCY_MARKER_OUT_OF_BAND_PRESENT_START_NV);
                        }
                        VkPresentIdKHR pidInfo{};
                        pidInfo.sType = VK_STRUCTURE_TYPE_PRESENT_ID_KHR;
                        pidInfo.swapchainCount = 1;
                        pidInfo.pPresentIds = &presId;
#endif
                        VkPresentInfoKHR pi{};
                        pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
#if defined(VK_NV_low_latency2) && defined(VK_KHR_present_id)
                        if (m_swapchainLowLatency && isRealFrame && presId > 0)
                            pi.pNext = &pidInfo;
#endif
                        pi.waitSemaphoreCount = 1;
                        pi.pWaitSemaphores = &m_renderDoneSems[swapIdx];
                        pi.swapchainCount = 1;
                        pi.pSwapchains = &m_swapchain;
                        pi.pImageIndices = &swapIdx;
                        presRes = m_vk->vkQueuePresentKHR(m_presentQueue, &pi);
#if defined(VK_NV_low_latency2) && defined(VK_KHR_present_id)
                        if (m_swapchainLowLatency && presId > 0)
                        {
                            SetLatencyMarker(presId, isRealFrame
                                ? VK_LATENCY_MARKER_PRESENT_END_NV
                                : VK_LATENCY_MARKER_OUT_OF_BAND_PRESENT_END_NV);
                        }
#endif
                    }
                }

                // Anchor intra-slot timing to the exact moment p=0 finishes vkQueuePresentKHR
                // (so VSync FIFO or MangoHud backpressure on p=0 naturally shifts the slot anchor).
                if (p == 0)
                    slotAnchorTime = std::chrono::steady_clock::now();

                // Wait for the <0.1 ms DMA copy fence before reusing m_pacerCmdBuf/m_pacerAcqSem.
                if (subRes == VK_SUCCESS)
                    m_vk->vkWaitForFences(m_device, 1, &m_pacerFence, VK_TRUE, kWaitTimeoutNs);

                if (m_pacerStatsEnabled && presRes == VK_SUCCESS)
                {
                    const auto presTp = std::chrono::steady_clock::now();
                    if (m_pacerStatsHasLast)
                    {
                        const double dtMs = std::chrono::duration<double, std::milli>(presTp - m_pacerStatsLastPres).count();
                        m_pacerStatsIntervalsMs.push_back(dtMs);
                        const double winSec = std::chrono::duration<double>(presTp - m_pacerStatsWindowStart).count();
                        if (winSec >= 2.0 && m_pacerStatsIntervalsMs.size() >= 10)
                        {
                            auto sorted = m_pacerStatsIntervalsMs;
                            std::sort(sorted.begin(), sorted.end());
                            double sum = 0.0;
                            for (double v : sorted) sum += v;
                            const double mean = sum / static_cast<double>(sorted.size());
                            double var = 0.0;
                            for (double v : sorted) { const double d = v - mean; var += d * d; }
                            const double sd = std::sqrt(var / static_cast<double>(sorted.size()));
                            const size_t n = sorted.size();
                            const double p05 = sorted[(n * 5) / 100];
                            const double p50 = sorted[n / 2];
                            const double p95 = sorted[(n * 95) / 100];
                            const double p99 = sorted[(n * 99) / 100];
                            omwhdr::LogInfo("[Pacer-Stats] presented=%.1f FPS (n=%zu) | dt(ms): mean=%.2f med=%.2f std=%.2f p05=%.2f p95=%.2f p99=%.2f",
                                1000.0 / std::max(mean, 0.001), n, mean, p50, sd, p05, p95, p99);
                            m_pacerStatsIntervalsMs.clear();
                            m_pacerStatsWindowStart = presTp;
                        }
                    }
                    else
                    {
                        m_pacerStatsHasLast = true;
                        m_pacerStatsWindowStart = presTp;
                    }
                    m_pacerStatsLastPres = presTp;
                }

                if (presRes == VK_ERROR_OUT_OF_DATE_KHR)
                {
                    m_pacerSwapchainOutOfDate.store(true, std::memory_order_relaxed);
                    break;
                }
            }

            {
                std::lock_guard<std::mutex> lk(m_pacerMutex);
                slot.inUseByPacer = false;
            }
            m_pacerCv.notify_all();
        }
    }

    bool VkUpscalerEngine::PresentFrame(
        const GlInteropProcs& gl,
        GLuint glSceneTex,
        GLuint glUiTex,
        GLuint glDepthTex,
        GLuint glMvecTex,
        bool hasUiOverlay,
        bool sceneIsHdrLinear,
        float uiPaperWhiteNits,
        float fallbackSdrNits,
        float scenePaperWhiteNits,
        float frameDeltaMs,
        const CameraMeta& cam,
        const FgSettings& fg)
    {
        if (!m_initialized || !m_windowed || !m_swapchain || !glSceneTex)
        {
            m_upRanThisFrame = false;
            return false;
        }

        if (m_pacerSwapchainOutOfDate.load(std::memory_order_relaxed))
        {
            m_upRanThisFrame = false;
            m_upDirectToPresent = false;
            return false;
        }

        const bool upActiveThisFrame = m_upRanThisFrame;
        const bool directScene = m_upDirectToPresent && !sceneIsHdrLinear;
        m_upRanThisFrame = false;
        m_upDirectToPresent = false;

        const int fgDepthW = upActiveThisFrame ? m_lastUpRenderW : m_width;
        const int fgDepthH = upActiveThisFrame ? m_lastUpRenderH : m_height;
        const float fgJitterX = upActiveThisFrame ? m_lastUpJitterX : 0.0f;
        const float fgJitterY = upActiveThisFrame ? m_lastUpJitterY : 0.0f;
        SharedImage& fgDepthImg = upActiveThisFrame ? m_upDepthIn : m_presDepth;
        SharedImage& fgMvecImg = upActiveThisFrame ? m_upMvecIn : m_presMvec;
        const bool haveDepthMvec = upActiveThisFrame || (glDepthTex != 0 && glMvecTex != 0);

        const bool wantDlssG = (fg.backend == 0 || fg.backend == 1);
        const bool useDlssG = wantDlssG && m_dlssFgSupported && !m_dlssFgRuntimeFailed;
        const bool anyFgAvailable = useDlssG || m_fsrFgSupported;
        const bool canRunFg = (fg.mode != 0) && (fg.debugView == 0) && cam.valid && haveDepthMvec && anyFgAvailable;

        if (fg.mode != 0 && wantDlssG && !m_dlssFgSupported && !m_loggedNoDlssG)
        {
            m_loggedNoDlssG = true;
            omwhdr::LogInfo("[FG-VK] Native Linux DLSS-G unavailable (place NVIDIA's libnvidia-ngx-dlssg.so.* next to libopenmw_dlss_fsr.so on RTX 40/50); automatically routing Frame Generation to AMD FSR 3.1 Vulkan FG (2x).");
        }

        // Measure smoothed base frame interval for even pacer spacing & Dynamic MFG.
        const auto nowTp = std::chrono::steady_clock::now();
        if (m_hasLastFgSubmitTime)
        {
            const double dtNs = std::chrono::duration<double, std::nano>(nowTp - m_lastFgSubmitTime).count();
            if (dtNs > 500000.0 && dtNs < 200000000.0)
                m_smoothedFrameIntervalNs = m_smoothedFrameIntervalNs * 0.85 + dtNs * 0.15;
        }
        m_lastFgSubmitTime = nowTp;
        m_hasLastFgSubmitTime = true;

        // Determine desired generated frame count (1 = 2x, 2 = 3x, 3 = 4x, 5 = 6x).
        uint32_t desiredGenCount = 0;
        if (canRunFg)
        {
            if (useDlssG)
            {
                const uint32_t maxAllowedGen = std::clamp<uint32_t>(
                    static_cast<uint32_t>(std::clamp(fg.multiplier, 2, 6) - 1),
                    1u, std::min<uint32_t>(m_dlssFgMaxGenerated, kMaxFgGenFrames));
                if (fg.mode == 2)
                {
                    const double autoHz = (m_target.refreshHz >= 30 && m_target.refreshHz <= 1000)
                        ? static_cast<double>(m_target.refreshHz)
                        : 240.0;
                    const double targetFps = (fg.dynamicTargetFps > 10.0f) ? static_cast<double>(fg.dynamicTargetFps) : autoHz;
                    const double baseFps = 1e9 / std::max(m_smoothedFrameIntervalNs, 500000.0);
                    const int maxMult = static_cast<int>(maxAllowedGen) + 1;

                    if (!m_dynMfgInitialized)
                    {
                        // Small 2% tolerance avoids overshooting exact integer ratios (e.g. 60 -> 240 picks 4x, not 5x).
                        m_dynMfgMult = std::clamp(static_cast<int>(std::ceil(targetFps / std::max(baseFps * 1.02, 1.0))), 1, maxMult);
                        m_dynMfgLastChangeTime = nowTp;
                        m_dynMfgInitialized = true;
                    }
                    else
                    {
                        m_dynMfgMult = std::clamp(m_dynMfgMult, 1, maxMult);
                        const double elapsedMs = std::chrono::duration<double, std::milli>(nowTp - m_dynMfgLastChangeTime).count();
                        if (m_dynMfgMult < maxMult && baseFps * static_cast<double>(m_dynMfgMult) < targetFps * 0.93 && elapsedMs >= 250.0)
                        {
                            ++m_dynMfgMult;
                            m_dynMfgLastChangeTime = nowTp;
                        }
                        else if (m_dynMfgMult > 1 && baseFps * static_cast<double>(m_dynMfgMult - 1) >= targetFps * 0.985 && elapsedMs >= 500.0)
                        {
                            --m_dynMfgMult;
                            m_dynMfgLastChangeTime = nowTp;
                        }
                    }
                    desiredGenCount = static_cast<uint32_t>(std::clamp(m_dynMfgMult - 1, 0, static_cast<int>(maxAllowedGen)));
                }
                else
                {
                    m_dynMfgInitialized = false;
                    desiredGenCount = maxAllowedGen;
                }
            }
            else
            {
                m_dynMfgInitialized = false;
                desiredGenCount = 1u; // FSR 3.1 FG is 2x
            }
        }
        else
        {
            m_dynMfgInitialized = false;
        }

        // Update NVIDIA Reflex (VK_NV_low_latency2) mode; auto-enable >= On while DLSS-G is active.
        int desiredReflex = std::clamp(fg.reflexMode, 0, 2);
        if (canRunFg && useDlssG && desiredReflex == 0)
            desiredReflex = 1;
        UpdateReflexMode(desiredReflex);

        // Path A: Frame Generation ON -> async double-buffered pacer (DLSS-G 2x-6x or FSR 3.1 2x)
        if (canRunFg && desiredGenCount > 0 && EnsurePacerResources(desiredGenCount, gl))
        {
            StartPacerThread();

            const uint32_t slotIdx = m_nextPacerSlot;
            m_nextPacerSlot = (m_nextPacerSlot + 1u) % kPacerSlots;
            PacerSlot& slot = m_pacerSlots[slotIdx];

            // Wait until the pacer thread has finished reading this slot.
            {
                std::unique_lock<std::mutex> lk(m_pacerMutex);
                m_pacerCv.wait(lk, [&]() { return !slot.inUseByPacer || m_pacerStop; });
            }
            if (m_pacerSwapchainOutOfDate.load(std::memory_order_relaxed))
                return false;

            m_vk->vkWaitForFences(m_device, 1, &slot.workDoneFence, VK_TRUE, kWaitTimeoutNs);
            m_vk->vkResetFences(m_device, 1, &slot.workDoneFence);
            m_vk->vkResetCommandBuffer(slot.cmdBuf, 0);

            VkCommandBufferBeginInfo bi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr };
            m_vk->vkBeginCommandBuffer(slot.cmdBuf, &bi);

            // 1. Copy GL textures into Vulkan present images
            const bool usePresExtSem = (m_interopMode == VkInteropMode::ExternalFd && m_useExtSem &&
                                        m_presGlToVkSem != VK_NULL_HANDLE && m_presVkToGlSem != VK_NULL_HANDLE);
            const GLuint presGlTexs[4] = { m_presScene.glTex, m_presUi.glTex, m_presDepth.glTex, m_presMvec.glTex };
            const GLenum presGlLays[4] = { GL_LAYOUT_GENERAL_EXT, GL_LAYOUT_GENERAL_EXT, GL_LAYOUT_GENERAL_EXT, GL_LAYOUT_GENERAL_EXT };
            {
                GLint prevRead = 0, prevDraw = 0;
                GLboolean prevScissor = gl.glIsEnabled ? gl.glIsEnabled(GL_SCISSOR_TEST) : GL_FALSE;
                if (gl.glGetIntegerv)
                {
                    gl.glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &prevRead);
                    gl.glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &prevDraw);
                }
                if (prevScissor && gl.glDisable) gl.glDisable(GL_SCISSOR_TEST);

                if (!directScene)
                    UploadGlTexToShared(gl, glSceneTex, m_presScene, m_width, m_height, GL_RGBA, GL_HALF_FLOAT, 8, slot.cmdBuf);
                if (hasUiOverlay && glUiTex)
                    UploadGlTexToShared(gl, glUiTex, m_presUi, m_width, m_height, GL_RGBA, GL_UNSIGNED_BYTE, 4, slot.cmdBuf);
                if (!upActiveThisFrame)
                {
                    if (glDepthTex)
                        UploadGlTexToShared(gl, glDepthTex, m_presDepth, m_width, m_height, GL_RED, GL_FLOAT, 4, slot.cmdBuf);
                    if (glMvecTex)
                        UploadGlTexToShared(gl, glMvecTex, m_presMvec, m_width, m_height, GL_RG, GL_HALF_FLOAT, 4, slot.cmdBuf);
                }

                gl.glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(prevRead));
                gl.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(prevDraw));
                if (prevScissor && gl.glEnable) gl.glEnable(GL_SCISSOR_TEST);
                if (m_interopMode == VkInteropMode::ExternalFd)
                {
                    if (usePresExtSem)
                    {
                        gl.glSignalSemaphoreEXT(m_glPresSignalSem, 0, nullptr, 4, presGlTexs, presGlLays);
                        gl.glFlush();
                    }
                    else
                    {
                        gl.glFinish();
                    }
                }
            }

            if (directScene)
            {
                VkImageMemoryBarrier b{};
                b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
                b.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
                b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
                b.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
                b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
                b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                b.image = m_upDisplayOut.image;
                b.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
                m_vk->vkCmdPipelineBarrier(slot.cmdBuf,
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                    0, 0, nullptr, 0, nullptr, 1, &b);
            }
            else
            {
                TransitionImage(slot.cmdBuf, m_presScene.image, m_presScene.layout, VK_IMAGE_LAYOUT_GENERAL,
                                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
            }
            TransitionImage(slot.cmdBuf, m_presUi.image, m_presUi.layout, VK_IMAGE_LAYOUT_GENERAL,
                            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
            TransitionImage(slot.cmdBuf, m_presDepth.image, m_presDepth.layout, VK_IMAGE_LAYOUT_GENERAL,
                            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
            TransitionImage(slot.cmdBuf, m_presMvec.image, m_presMvec.layout, VK_IMAGE_LAYOUT_GENERAL,
                            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);

            // Ensure previous slot's FG compute reads of m_hudlessImg finish before m_compRenderPass overwrites it.
            {
                VkImageMemoryBarrier hb{};
                hb.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
                hb.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
                hb.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
                hb.oldLayout = m_hudlessImg.layout;
                hb.newLayout = m_hudlessImg.layout;
                hb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                hb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                hb.image = m_hudlessImg.image;
                hb.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
                m_vk->vkCmdPipelineBarrier(slot.cmdBuf,
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                    0, 0, nullptr, 0, nullptr, 1, &hb);
            }

            // 2. Render composite pass -> slot.realFinal + m_hudlessImg
            VkRenderPassBeginInfo rpbi{};
            rpbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
            rpbi.renderPass = m_compRenderPass;
            rpbi.framebuffer = slot.compFb;
            rpbi.renderArea = { { 0, 0 }, m_swapExtent };
            m_vk->vkCmdBeginRenderPass(slot.cmdBuf, &rpbi, VK_SUBPASS_CONTENTS_INLINE);

            VkViewport vp{ 0.0f, 0.0f, static_cast<float>(m_swapExtent.width), static_cast<float>(m_swapExtent.height), 0.0f, 1.0f };
            VkRect2D sc{ { 0, 0 }, m_swapExtent };
            m_vk->vkCmdSetViewport(slot.cmdBuf, 0, 1, &vp);
            m_vk->vkCmdSetScissor(slot.cmdBuf, 0, 1, &sc);
            m_vk->vkCmdBindPipeline(slot.cmdBuf, VK_PIPELINE_BIND_POINT_GRAPHICS, m_compPipeline);
            VkDescriptorSet activeCompSet = directScene ? m_compDescSetDirect : m_compDescSet;
            m_vk->vkCmdBindDescriptorSets(slot.cmdBuf, VK_PIPELINE_BIND_POINT_GRAPHICS, m_compPipeLayout, 0, 1, &activeCompSet, 0, nullptr);

            CompositePushConsts cpc{};
            cpc.fallbackUiNits = uiPaperWhiteNits;
            cpc.fallbackSdrNits = fallbackSdrNits;
            cpc.flags = (sceneIsHdrLinear ? 1u : 0u) | (hasUiOverlay ? 2u : 0u);
            cpc.outMode = m_outMode;
            cpc.debugView = 0u;
            cpc.scenePaperWhiteNits = scenePaperWhiteNits;
            cpc.resX = static_cast<float>(m_width);
            cpc.resY = static_cast<float>(m_height);
            m_vk->vkCmdPushConstants(slot.cmdBuf, m_compPipeLayout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(cpc), &cpc);
            m_vk->vkCmdDraw(slot.cmdBuf, 3, 1, 0, 0);
            m_vk->vkCmdEndRenderPass(slot.cmdBuf);
            slot.realFinal.layout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
            m_hudlessImg.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

            // Transition slot.realFinal ready for pacer DMA copy
            TransitionImage(slot.cmdBuf, slot.realFinal.image, slot.realFinal.layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                            VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);

            // 3. Discontinuity / camera matrix update
            bool fgReset = !m_fgHasPrevCam ||
                           (cam.isInterior != m_fgPrevIsInterior) ||
                           (useDlssG != m_fgLastUsedDlssG) ||
                           (frameDeltaMs > 100.0f);
            if (m_fgHasPrevCam)
            {
                const float dx = cam.eyePos[0] - m_fgPrevCamPos[0];
                const float dy = cam.eyePos[1] - m_fgPrevCamPos[1];
                const float dz = cam.eyePos[2] - m_fgPrevCamPos[2];
                if (dx * dx + dy * dy + dz * dz > 500.0f * 500.0f)
                    fgReset = true;
            }

            float camViewToClip[16];
            float clipToCamView[16];
            float clipToPrevClip[16];
            float prevClipToClip[16];
            std::memcpy(camViewToClip, cam.proj, sizeof(camViewToClip));
            Invert4x4(clipToCamView, camViewToClip);

            if (m_fgHasPrevCam && !fgReset)
            {
                float prevWorldToView[16];
                Invert4x4(prevWorldToView, m_fgPrevViewToWorld);
                float camToPrevCam[16];
                Mul4x4(camToPrevCam, cam.invView, prevWorldToView);
                float clipToPrevCam[16];
                Mul4x4(clipToPrevCam, clipToCamView, camToPrevCam);
                Mul4x4(clipToPrevClip, clipToPrevCam, m_fgPrevViewToClip);
                Invert4x4(prevClipToClip, clipToPrevClip);
            }
            else
            {
                SetIdentity4x4(clipToPrevClip);
                SetIdentity4x4(prevClipToClip);
            }

            m_fgPrevCamPos[0] = cam.eyePos[0];
            m_fgPrevCamPos[1] = cam.eyePos[1];
            m_fgPrevCamPos[2] = cam.eyePos[2];
            std::memcpy(m_fgPrevViewToWorld, cam.invView, sizeof(m_fgPrevViewToWorld));
            std::memcpy(m_fgPrevViewToClip, cam.proj, sizeof(m_fgPrevViewToClip));
            m_fgPrevIsInterior = cam.isInterior;
            m_fgHasPrevCam = true;

            TransitionImage(slot.cmdBuf, fgDepthImg.image, fgDepthImg.layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
            TransitionImage(slot.cmdBuf, fgMvecImg.image, fgMvecImg.layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

            uint32_t producedGen = 0;
            bool ranDlssG = false;

            // 3A. Native Linux NVIDIA NGX DLSS-G (2x-6x MFG)
            if (useDlssG)
            {
                const uint64_t fid = ++m_dlssgFrameId;
                DlssGVkEvalInputs gin{};
                gin.backbufferImage = m_hudlessImg.image;
                gin.backbufferView = m_hudlessImg.view;
                gin.backbufferFormat = m_hudlessImg.createInfo.format;
                gin.displayWidth = static_cast<uint32_t>(m_width);
                gin.displayHeight = static_cast<uint32_t>(m_height);
                gin.depthImage = fgDepthImg.image;
                gin.depthView = fgDepthImg.view;
                gin.depthFormat = VK_FORMAT_R32_SFLOAT;
                gin.depthWidth = static_cast<uint32_t>(m_width);
                gin.depthHeight = static_cast<uint32_t>(m_height);
                gin.mvecImage = fgMvecImg.image;
                gin.mvecView = fgMvecImg.view;
                gin.mvecFormat = VK_FORMAT_R16G16_SFLOAT;
                gin.mvecWidth = static_cast<uint32_t>(m_width);
                gin.mvecHeight = static_cast<uint32_t>(m_height);
                gin.outputInterpImage = m_fgInterpImg.image;
                gin.outputInterpView = m_fgInterpImg.view;
                gin.outputInterpFormat = m_fgInterpImg.createInfo.format;
                gin.renderWidth = static_cast<uint32_t>(fgDepthW);
                gin.renderHeight = static_cast<uint32_t>(fgDepthH);
                gin.multiFrameCount = desiredGenCount;
                gin.backbufferFrameId = fid;
                std::memcpy(gin.cameraViewToClip, camViewToClip, sizeof(camViewToClip));
                std::memcpy(gin.clipToCameraView, clipToCamView, sizeof(clipToCamView));
                std::memcpy(gin.clipToPrevClip, clipToPrevClip, sizeof(clipToPrevClip));
                std::memcpy(gin.prevClipToClip, prevClipToClip, sizeof(prevClipToClip));
                gin.cameraPos[0] = cam.eyePos[0]; gin.cameraPos[1] = cam.eyePos[1]; gin.cameraPos[2] = cam.eyePos[2];
                gin.cameraRight[0] = cam.invView[0]; gin.cameraRight[1] = cam.invView[1]; gin.cameraRight[2] = cam.invView[2];
                gin.cameraUp[0]    = cam.invView[4]; gin.cameraUp[1]    = cam.invView[5]; gin.cameraUp[2]    = cam.invView[6];
                gin.cameraFwd[0]   = -cam.invView[8]; gin.cameraFwd[1]  = -cam.invView[9]; gin.cameraFwd[2]  = -cam.invView[10];
                gin.cameraNear = std::max(cam.nearPlane, 0.1f);
                gin.cameraFar = std::max(cam.farPlane, gin.cameraNear + 1.0f);
                gin.cameraFovRad = std::clamp(cam.fovRad, 0.1f, 3.0f);
                gin.cameraAspectRatio = static_cast<float>(m_width) / static_cast<float>(std::max(m_height, 1));
                gin.colorBuffersHdr = (m_outMode != 2);
                gin.depthInverted = cam.depthInverted;
                gin.reset = fgReset;

                const uint32_t evalLoops = fgReset ? 1u : desiredGenCount;
                bool allOk = true;
                for (uint32_t k = 0; k < evalLoops; ++k)
                {
                    gin.multiFrameIndex = k + 1u;
                    if (m_fgInterpImg.layout == VK_IMAGE_LAYOUT_GENERAL)
                    {
                        VkImageMemoryBarrier ib{};
                        ib.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
                        ib.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
                        ib.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
                        ib.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
                        ib.newLayout = VK_IMAGE_LAYOUT_GENERAL;
                        ib.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                        ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                        ib.image = m_fgInterpImg.image;
                        ib.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
                        m_vk->vkCmdPipelineBarrier(slot.cmdBuf,
                            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                            0, 0, nullptr, 0, nullptr, 1, &ib);
                    }
                    else
                    {
                        TransitionImage(slot.cmdBuf, m_fgInterpImg.image, m_fgInterpImg.layout, VK_IMAGE_LAYOUT_GENERAL,
                                        VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                                        VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
                    }

                    if (!m_ngx.EvaluateFrameGen(slot.cmdBuf, gin))
                    {
                        allOk = false;
                        break;
                    }

                    if (!fgReset)
                    {
                        TransitionImage(slot.cmdBuf, m_fgInterpImg.image, m_fgInterpImg.layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                        VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                                        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);

                        VkRenderPassBeginInfo uirp{};
                        uirp.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
                        uirp.renderPass = m_uiOverlayRenderPass;
                        uirp.framebuffer = slot.uiOverlayFb[k];
                        uirp.renderArea = { { 0, 0 }, m_swapExtent };
                        m_vk->vkCmdBeginRenderPass(slot.cmdBuf, &uirp, VK_SUBPASS_CONTENTS_INLINE);
                        m_vk->vkCmdSetViewport(slot.cmdBuf, 0, 1, &vp);
                        m_vk->vkCmdSetScissor(slot.cmdBuf, 0, 1, &sc);
                        m_vk->vkCmdBindPipeline(slot.cmdBuf, VK_PIPELINE_BIND_POINT_GRAPHICS, m_uiOverlayPipeline);
                        m_vk->vkCmdBindDescriptorSets(slot.cmdBuf, VK_PIPELINE_BIND_POINT_GRAPHICS, m_uiOverlayPipeLayout, 0, 1, &m_uiOverlayDescSet, 0, nullptr);

                        UiOverlayPushConsts upc{};
                        upc.uiWhiteScRgb = uiPaperWhiteNits / 80.0f;
                        upc.hasUiOverlay = (hasUiOverlay && fg.uiRecomposition) ? 1u : 0u;
                        upc.outMode = m_outMode;
                        upc.gamma22 = 1u;
                        m_vk->vkCmdPushConstants(slot.cmdBuf, m_uiOverlayPipeLayout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(upc), &upc);
                        m_vk->vkCmdDraw(slot.cmdBuf, 3, 1, 0, 0);
                        m_vk->vkCmdEndRenderPass(slot.cmdBuf);
                        slot.interpFinal[k].layout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

                        TransitionImage(slot.cmdBuf, slot.interpFinal[k].image, slot.interpFinal[k].layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                        VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                                        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
                    }
                }

                if (allOk)
                {
                    ranDlssG = true;
                    producedGen = fgReset ? 0u : desiredGenCount;
                }
                else
                {
                    omwhdr::LogWarn("[NGX-VK] DLSS-G failed on swapchain format=%u (hdr=%d); falling back to AMD FSR 3.1 Vulkan FG.",
                        static_cast<unsigned int>(m_hudlessImg.createInfo.format), m_outMode != 2 ? 1 : 0);
                    m_dlssFgRuntimeFailed = true;
                }
            }

            // 3B. AMD FSR 3.1 Vulkan Frame Generation (2x, cross-vendor or DLSS-G fallback)
            if (!ranDlssG && m_fsrFgSupported && EnsureFsrFgContexts(cam.depthInverted, m_outMode != 2))
            {
                TransitionImage(slot.cmdBuf, m_fgInterpImg.image, m_fgInterpImg.layout, VK_IMAGE_LAYOUT_GENERAL,
                                VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                                VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

                const uint64_t fid = ++m_fgFrameId;

                FfxFrameInterpolationPrepareDescription prep{};
                prep.commandList = ffxGetCommandListVK(slot.cmdBuf);
                prep.renderSize = { static_cast<uint32_t>(fgDepthW), static_cast<uint32_t>(fgDepthH) };
                prep.jitterOffset = { fgJitterX, fgJitterY };
                prep.motionVectorScale = { static_cast<float>(fgDepthW), static_cast<float>(fgDepthH) };
                prep.frameTimeDelta = std::clamp(frameDeltaMs, 1.0f, 1000.0f);
                const float fgNear = std::max(cam.nearPlane, 0.1f);
                const float fgFar = std::max(cam.farPlane, fgNear + 1.0f);
                prep.cameraNear = cam.depthInverted ? fgFar : fgNear;
                prep.cameraFar = cam.depthInverted ? fgNear : fgFar;
                prep.viewSpaceToMetersFactor = 0.0142875f;
                prep.cameraFovAngleVertical = std::clamp(cam.fovRad, 0.1f, 3.0f);
                prep.depth = ffxGetResourceVK(fgDepthImg.image,
                    ffxGetImageResourceDescriptionVK(fgDepthImg.image, fgDepthImg.createInfo),
                    L"FG_Depth", FFX_RESOURCE_STATE_COMPUTE_READ);
                prep.motionVectors = ffxGetResourceVK(fgMvecImg.image,
                    ffxGetImageResourceDescriptionVK(fgMvecImg.image, fgMvecImg.createInfo),
                    L"FG_Mvec", FFX_RESOURCE_STATE_COMPUTE_READ);
                prep.frameID = fid;
                prep.dilatedDepth = m_ffxInterface.fpGetResource(&m_ffxInterface, m_fgDilatedDepth);
                prep.dilatedMotionVectors = m_ffxInterface.fpGetResource(&m_ffxInterface, m_fgDilatedMvec);
                prep.reconstructedPrevDepth = m_ffxInterface.fpGetResource(&m_ffxInterface, m_fgReconstructedDepth);
                prep.cameraPosition[0] = cam.eyePos[0]; prep.cameraPosition[1] = cam.eyePos[1]; prep.cameraPosition[2] = cam.eyePos[2];
                prep.cameraRight[0] = cam.invView[0];   prep.cameraRight[1] = cam.invView[1];   prep.cameraRight[2] = cam.invView[2];
                prep.cameraUp[0]    = cam.invView[4];   prep.cameraUp[1]    = cam.invView[5];   prep.cameraUp[2]    = cam.invView[6];
                prep.cameraForward[0] = -cam.invView[8]; prep.cameraForward[1] = -cam.invView[9]; prep.cameraForward[2] = -cam.invView[10];

                FfxErrorCode rcPrep = ffxFrameInterpolationPrepare(&m_ffxFiCtx, &prep);

                FfxResource ofColor = ffxGetResourceVK(m_hudlessImg.image,
                    ffxGetImageResourceDescriptionVK(m_hudlessImg.image, m_hudlessImg.createInfo),
                    L"FG_Hudless", FFX_RESOURCE_STATE_COMPUTE_READ);
                FfxResource ofVecRes = m_ffxInterface.fpGetResource(&m_ffxInterface, m_fgOfVec);
                FfxResource ofScdRes = m_ffxInterface.fpGetResource(&m_ffxInterface, m_fgOfScd);

                const FfxBackbufferTransferFunction tf = (m_outMode == 1) ? FFX_BACKBUFFER_TRANSFER_FUNCTION_PQ
                                                       : (m_outMode == 0) ? FFX_BACKBUFFER_TRANSFER_FUNCTION_SCRGB
                                                                          : FFX_BACKBUFFER_TRANSFER_FUNCTION_SRGB;

                FfxOpticalflowDispatchDescription ofDisp{};
                ofDisp.commandList = ffxGetCommandListVK(slot.cmdBuf);
                ofDisp.color = ofColor;
                ofDisp.opticalFlowVector = ofVecRes;
                ofDisp.opticalFlowSCD = ofScdRes;
                ofDisp.reset = fgReset;
                ofDisp.backbufferTransferFunction = static_cast<int>(tf);
                ofDisp.minMaxLuminance = { 0.0f, 1000.0f };
                FfxErrorCode rcOf = (rcPrep == FFX_OK) ? ffxOpticalflowContextDispatch(&m_ffxOfCtx, &ofDisp) : rcPrep;

                FfxFrameInterpolationDispatchDescription fiDisp{};
                fiDisp.commandList = ffxGetCommandListVK(slot.cmdBuf);
                fiDisp.displaySize = { static_cast<uint32_t>(m_width), static_cast<uint32_t>(m_height) };
                fiDisp.renderSize = { static_cast<uint32_t>(fgDepthW), static_cast<uint32_t>(fgDepthH) };
                fiDisp.currentBackBuffer = ofColor;
                fiDisp.currentBackBuffer_HUDLess = ofColor;
                fiDisp.output = ffxGetResourceVK(m_fgInterpImg.image,
                    ffxGetImageResourceDescriptionVK(m_fgInterpImg.image, m_fgInterpImg.createInfo, FFX_RESOURCE_USAGE_UAV),
                    L"FG_InterpOut", FFX_RESOURCE_STATE_UNORDERED_ACCESS);
                fiDisp.interpolationRect = { 0, 0, m_width, m_height };
                fiDisp.opticalFlowVector = ofVecRes;
                fiDisp.opticalFlowSceneChangeDetection = ofScdRes;
                fiDisp.opticalFlowBufferSize = { ofVecRes.description.width, ofVecRes.description.height };
                fiDisp.opticalFlowScale = { 1.0f / static_cast<float>(m_width), 1.0f / static_cast<float>(m_height) };
                fiDisp.opticalFlowBlockSize = 8;
                fiDisp.cameraNear = prep.cameraNear;
                fiDisp.cameraFar = prep.cameraFar;
                fiDisp.cameraFovAngleVertical = prep.cameraFovAngleVertical;
                fiDisp.viewSpaceToMetersFactor = prep.viewSpaceToMetersFactor;
                fiDisp.frameTimeDelta = std::clamp(frameDeltaMs, 1.0f, 1000.0f);
                fiDisp.reset = fgReset;
                fiDisp.backBufferTransferFunction = tf;
                fiDisp.minMaxLuminance[0] = 0.0f;
                fiDisp.minMaxLuminance[1] = 1000.0f;
                fiDisp.frameID = fid;
                fiDisp.dilatedDepth = prep.dilatedDepth;
                fiDisp.dilatedMotionVectors = prep.dilatedMotionVectors;
                fiDisp.reconstructedPrevDepth = prep.reconstructedPrevDepth;

                FfxErrorCode rcFi = (rcOf == FFX_OK) ? ffxFrameInterpolationDispatch(&m_ffxFiCtx, &fiDisp) : rcOf;
                if (rcFi == FFX_OK && !fgReset)
                {
                    TransitionImage(slot.cmdBuf, m_fgInterpImg.image, m_fgInterpImg.layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                    VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);

                    VkRenderPassBeginInfo uirp{};
                    uirp.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
                    uirp.renderPass = m_uiOverlayRenderPass;
                    uirp.framebuffer = slot.uiOverlayFb[0];
                    uirp.renderArea = { { 0, 0 }, m_swapExtent };
                    m_vk->vkCmdBeginRenderPass(slot.cmdBuf, &uirp, VK_SUBPASS_CONTENTS_INLINE);
                    m_vk->vkCmdSetViewport(slot.cmdBuf, 0, 1, &vp);
                    m_vk->vkCmdSetScissor(slot.cmdBuf, 0, 1, &sc);
                    m_vk->vkCmdBindPipeline(slot.cmdBuf, VK_PIPELINE_BIND_POINT_GRAPHICS, m_uiOverlayPipeline);
                    m_vk->vkCmdBindDescriptorSets(slot.cmdBuf, VK_PIPELINE_BIND_POINT_GRAPHICS, m_uiOverlayPipeLayout, 0, 1, &m_uiOverlayDescSet, 0, nullptr);

                    UiOverlayPushConsts upc{};
                    upc.uiWhiteScRgb = uiPaperWhiteNits / 80.0f;
                    upc.hasUiOverlay = (hasUiOverlay && fg.uiRecomposition) ? 1u : 0u;
                    upc.outMode = m_outMode;
                    upc.gamma22 = 1u;
                    m_vk->vkCmdPushConstants(slot.cmdBuf, m_uiOverlayPipeLayout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(upc), &upc);
                    m_vk->vkCmdDraw(slot.cmdBuf, 3, 1, 0, 0);
                    m_vk->vkCmdEndRenderPass(slot.cmdBuf);
                    slot.interpFinal[0].layout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

                    TransitionImage(slot.cmdBuf, slot.interpFinal[0].image, slot.interpFinal[0].layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                    VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                                    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
                    producedGen = 1u;
                }
            }

            // Restore shared depth & motion-vector images back to GENERAL for next-frame OpenGL interop
            TransitionImage(slot.cmdBuf, fgDepthImg.image, fgDepthImg.layout, VK_IMAGE_LAYOUT_GENERAL,
                            VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_MEMORY_WRITE_BIT,
                            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
            TransitionImage(slot.cmdBuf, fgMvecImg.image, fgMvecImg.layout, VK_IMAGE_LAYOUT_GENERAL,
                            VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_MEMORY_WRITE_BIT,
                            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);

            m_vk->vkEndCommandBuffer(slot.cmdBuf);

            // Reserve monotonic present ID for this real frame (matches previous SIMULATION_START_NV).
            const uint64_t realPresentId = m_nextPresentId++;

            VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
            VkSubmitInfo si{};
            si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
#if defined(VK_NV_low_latency2) && defined(VK_KHR_present_id)
            VkLatencySubmissionPresentIdNV latSub{};
            latSub.sType = VK_STRUCTURE_TYPE_LATENCY_SUBMISSION_PRESENT_ID_NV;
            latSub.presentID = realPresentId;
            if (m_swapchainLowLatency)
            {
                SetLatencyMarker(realPresentId, VK_LATENCY_MARKER_SIMULATION_END_NV);
                SetLatencyMarker(realPresentId, VK_LATENCY_MARKER_RENDERSUBMIT_START_NV);
                si.pNext = &latSub;
            }
#endif
            if (usePresExtSem)
            {
                si.waitSemaphoreCount = 1u;
                si.pWaitSemaphores = &m_presGlToVkSem;
                si.pWaitDstStageMask = &waitStage;
                si.signalSemaphoreCount = 1u;
                si.pSignalSemaphores = &m_presVkToGlSem;
            }
            si.commandBufferCount = 1;
            si.pCommandBuffers = &slot.cmdBuf;

            VkResult subRes = VK_SUCCESS;
            {
                std::unique_lock<std::mutex> qLock;
                if (m_presentQueue == m_queue)
                    qLock = std::unique_lock<std::mutex>(m_queueMutex);
                subRes = m_vk->vkQueueSubmit(m_queue, 1, &si, slot.workDoneFence);
            }
#if defined(VK_NV_low_latency2) && defined(VK_KHR_present_id)
            if (m_swapchainLowLatency)
                SetLatencyMarker(realPresentId, VK_LATENCY_MARKER_RENDERSUBMIT_END_NV);
#endif
            if (subRes != VK_SUCCESS)
                return false;

            if (usePresExtSem)
                gl.glWaitSemaphoreEXT(m_glPresWaitSem, 0, nullptr, 4, presGlTexs, presGlLays);

            slot.presentGenCount = producedGen;
            slot.realPresentId = realPresentId;
            slot.intervalNs = m_smoothedFrameIntervalNs;
            slot.submitTime = nowTp;
            {
                std::lock_guard<std::mutex> lk(m_pacerMutex);
                slot.inUseByPacer = true;
                m_pacerQueue.push_back(slotIdx);
            }
            m_pacerCv.notify_all();

            const uint32_t mult = producedGen + 1u;
            const int activeBackendId = ranDlssG ? 1 : 2;
            if (!m_loggedFgStateValid || !m_loggedFgEnabled ||
                m_loggedFgBackend != activeBackendId || m_loggedFgMult != mult)
            {
                m_loggedFgStateValid = true;
                m_loggedFgEnabled = true;
                m_loggedFgBackend = activeBackendId;
                m_loggedFgMult = mult;
                omwhdr::LogInfo("[%s] Frame Generation -> ON (%ux, mode=%d, render=%dx%d, hdr=%d, uiRecomp=%d, reflex=%d)",
                    ranDlssG ? "DLSS-G-VK" : "FSR3-FG-VK",
                    mult, fg.mode, fgDepthW, fgDepthH, m_outMode != 2 ? 1 : 0,
                    (fg.uiRecomposition && hasUiOverlay) ? 1 : 0,
                    m_swapchainLowLatency ? m_appliedReflexMode : -1);
            }

            m_fgActiveLastFrame = (producedGen > 0);
            m_fgLastUsedDlssG = ranDlssG;
            m_lastPresentedCount = mult;

            // Reflex low-latency sleep before returning to OpenMW for frame N+1 simulation.
            RunReflexSleep();
#if defined(VK_NV_low_latency2) && defined(VK_KHR_present_id)
            if (m_swapchainLowLatency)
                SetLatencyMarker(m_nextPresentId, VK_LATENCY_MARKER_SIMULATION_START_NV);
#endif
            return !m_pacerSwapchainOutOfDate.load(std::memory_order_relaxed);
        }

        // Path B: Frame Generation OFF (or Debug View / Dynamic 1x) -> direct swapchain present
        if (m_pacerRunning)
            DrainPacer();
        if (!canRunFg)
            m_fgHasPrevCam = false;

        if (!m_loggedFgStateValid || m_loggedFgEnabled)
        {
            m_loggedFgStateValid = true;
            m_loggedFgEnabled = false;
            m_loggedFgBackend = 0;
            m_loggedFgMult = 1;
            omwhdr::LogInfo("[FG-VK] Frame Generation -> OFF (direct swapchain present)");
        }

        m_vk->vkWaitForFences(m_device, 1, &m_presFence, VK_TRUE, kWaitTimeoutNs);

        uint32_t realImgIdx = 0;
        VkResult acqRes = m_vk->vkAcquireNextImageKHR(m_device, m_swapchain, kWaitTimeoutNs, m_imgAvailSem, VK_NULL_HANDLE, &realImgIdx);
        if (acqRes == VK_ERROR_OUT_OF_DATE_KHR)
            return false;
        if (acqRes != VK_SUCCESS && acqRes != VK_SUBOPTIMAL_KHR)
            return false;

        m_vk->vkResetFences(m_device, 1, &m_presFence);
        m_vk->vkResetCommandBuffer(m_presCmdBuf, 0);
        VkCommandBufferBeginInfo bi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr };
        m_vk->vkBeginCommandBuffer(m_presCmdBuf, &bi);

        const bool usePresExtSem = (m_interopMode == VkInteropMode::ExternalFd && m_useExtSem &&
                                    m_presGlToVkSem != VK_NULL_HANDLE && m_presVkToGlSem != VK_NULL_HANDLE);
        const GLuint presGlTexs[4] = { m_presScene.glTex, m_presUi.glTex, m_presDepth.glTex, m_presMvec.glTex };
        const GLenum presGlLays[4] = { GL_LAYOUT_GENERAL_EXT, GL_LAYOUT_GENERAL_EXT, GL_LAYOUT_GENERAL_EXT, GL_LAYOUT_GENERAL_EXT };
        {
            GLint prevRead = 0, prevDraw = 0;
            GLboolean prevScissor = gl.glIsEnabled ? gl.glIsEnabled(GL_SCISSOR_TEST) : GL_FALSE;
            if (gl.glGetIntegerv)
            {
                gl.glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &prevRead);
                gl.glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &prevDraw);
            }
            if (prevScissor && gl.glDisable) gl.glDisable(GL_SCISSOR_TEST);

            if (!directScene)
                UploadGlTexToShared(gl, glSceneTex, m_presScene, m_width, m_height, GL_RGBA, GL_HALF_FLOAT, 8, m_presCmdBuf);
            if (hasUiOverlay && glUiTex)
                UploadGlTexToShared(gl, glUiTex, m_presUi, m_width, m_height, GL_RGBA, GL_UNSIGNED_BYTE, 4, m_presCmdBuf);
            if (fg.debugView >= 1 && fg.debugView <= 3)
            {
                const int sw = upActiveThisFrame ? fgDepthW : m_width;
                const int sh = upActiveThisFrame ? fgDepthH : m_height;
                if (glDepthTex)
                    UploadGlTexToShared(gl, glDepthTex, m_presDepth, sw, sh, GL_RED, GL_FLOAT, 4, m_presCmdBuf);
                if (glMvecTex)
                    UploadGlTexToShared(gl, glMvecTex, m_presMvec, sw, sh, GL_RG, GL_HALF_FLOAT, 4, m_presCmdBuf);
            }

            gl.glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(prevRead));
            gl.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(prevDraw));
            if (prevScissor && gl.glEnable) gl.glEnable(GL_SCISSOR_TEST);
            if (m_interopMode == VkInteropMode::ExternalFd)
            {
                if (usePresExtSem)
                {
                    gl.glSignalSemaphoreEXT(m_glPresSignalSem, 0, nullptr, 4, presGlTexs, presGlLays);
                    gl.glFlush();
                }
                else
                {
                    gl.glFinish();
                }
            }
        }

        if (directScene)
        {
            VkImageMemoryBarrier b{};
            b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            b.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            b.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
            b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = m_upDisplayOut.image;
            b.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            m_vk->vkCmdPipelineBarrier(m_presCmdBuf,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                0, 0, nullptr, 0, nullptr, 1, &b);
        }
        else
        {
            TransitionImage(m_presCmdBuf, m_presScene.image, m_presScene.layout, VK_IMAGE_LAYOUT_GENERAL,
                            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
        }
        TransitionImage(m_presCmdBuf, m_presUi.image, m_presUi.layout, VK_IMAGE_LAYOUT_GENERAL,
                        VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
        TransitionImage(m_presCmdBuf, m_presDepth.image, m_presDepth.layout, VK_IMAGE_LAYOUT_GENERAL,
                        VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
        TransitionImage(m_presCmdBuf, m_presMvec.image, m_presMvec.layout, VK_IMAGE_LAYOUT_GENERAL,
                        VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);

        VkRenderPassBeginInfo rpbi{};
        rpbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        rpbi.renderPass = m_compRenderPass;
        rpbi.framebuffer = m_compFramebuffers[realImgIdx];
        rpbi.renderArea = { { 0, 0 }, m_swapExtent };
        m_vk->vkCmdBeginRenderPass(m_presCmdBuf, &rpbi, VK_SUBPASS_CONTENTS_INLINE);

        VkViewport vp{ 0.0f, 0.0f, static_cast<float>(m_swapExtent.width), static_cast<float>(m_swapExtent.height), 0.0f, 1.0f };
        VkRect2D sc{ { 0, 0 }, m_swapExtent };
        m_vk->vkCmdSetViewport(m_presCmdBuf, 0, 1, &vp);
        m_vk->vkCmdSetScissor(m_presCmdBuf, 0, 1, &sc);
        m_vk->vkCmdBindPipeline(m_presCmdBuf, VK_PIPELINE_BIND_POINT_GRAPHICS, m_compPipeline);
        VkDescriptorSet activeCompSet = directScene ? m_compDescSetDirect : m_compDescSet;
        m_vk->vkCmdBindDescriptorSets(m_presCmdBuf, VK_PIPELINE_BIND_POINT_GRAPHICS, m_compPipeLayout, 0, 1, &activeCompSet, 0, nullptr);

        CompositePushConsts cpc{};
        cpc.fallbackUiNits = uiPaperWhiteNits;
        cpc.fallbackSdrNits = fallbackSdrNits;
        cpc.flags = (sceneIsHdrLinear ? 1u : 0u) | (hasUiOverlay ? 2u : 0u);
        cpc.outMode = m_outMode;
        cpc.debugView = static_cast<uint32_t>(std::clamp(fg.debugView, 0, 5));
        cpc.scenePaperWhiteNits = scenePaperWhiteNits;
        cpc.resX = static_cast<float>(m_width);
        cpc.resY = static_cast<float>(m_height);
        m_vk->vkCmdPushConstants(m_presCmdBuf, m_compPipeLayout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(cpc), &cpc);
        m_vk->vkCmdDraw(m_presCmdBuf, 3, 1, 0, 0);
        m_vk->vkCmdEndRenderPass(m_presCmdBuf);
        m_hudlessImg.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

        m_vk->vkEndCommandBuffer(m_presCmdBuf);

        const uint64_t presId = m_nextPresentId++;
        VkSemaphore waits[2] = { m_imgAvailSem, m_presGlToVkSem };
        VkPipelineStageFlags stages[2] = {
            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT
        };
        VkSemaphore sigs[2] = { m_renderDoneSems[realImgIdx], m_presVkToGlSem };

        VkSubmitInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
#if defined(VK_NV_low_latency2) && defined(VK_KHR_present_id)
        VkLatencySubmissionPresentIdNV latSub{};
        latSub.sType = VK_STRUCTURE_TYPE_LATENCY_SUBMISSION_PRESENT_ID_NV;
        latSub.presentID = presId;
        if (m_swapchainLowLatency)
        {
            SetLatencyMarker(presId, VK_LATENCY_MARKER_SIMULATION_END_NV);
            SetLatencyMarker(presId, VK_LATENCY_MARKER_RENDERSUBMIT_START_NV);
            si.pNext = &latSub;
        }
#endif
        si.waitSemaphoreCount = usePresExtSem ? 2u : 1u;
        si.pWaitSemaphores = waits;
        si.pWaitDstStageMask = stages;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &m_presCmdBuf;
        si.signalSemaphoreCount = usePresExtSem ? 2u : 1u;
        si.pSignalSemaphores = sigs;

        if (m_vk->vkQueueSubmit(m_queue, 1, &si, m_presFence) != VK_SUCCESS)
            return false;
#if defined(VK_NV_low_latency2) && defined(VK_KHR_present_id)
        if (m_swapchainLowLatency)
            SetLatencyMarker(presId, VK_LATENCY_MARKER_RENDERSUBMIT_END_NV);
#endif

        if (usePresExtSem)
            gl.glWaitSemaphoreEXT(m_glPresWaitSem, 0, nullptr, 4, presGlTexs, presGlLays);

#if defined(VK_NV_low_latency2) && defined(VK_KHR_present_id)
        VkPresentIdKHR pidInfo{};
        pidInfo.sType = VK_STRUCTURE_TYPE_PRESENT_ID_KHR;
        pidInfo.swapchainCount = 1;
        pidInfo.pPresentIds = &presId;
        if (m_swapchainLowLatency)
            SetLatencyMarker(presId, VK_LATENCY_MARKER_PRESENT_START_NV);
#endif
        VkPresentInfoKHR pi{};
        pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
#if defined(VK_NV_low_latency2) && defined(VK_KHR_present_id)
        if (m_swapchainLowLatency)
            pi.pNext = &pidInfo;
#endif
        pi.waitSemaphoreCount = 1;
        pi.pWaitSemaphores = &m_renderDoneSems[realImgIdx];
        pi.swapchainCount = 1;
        pi.pSwapchains = &m_swapchain;
        pi.pImageIndices = &realImgIdx;

        VkResult pr = m_vk->vkQueuePresentKHR(m_queue, &pi);
#if defined(VK_NV_low_latency2) && defined(VK_KHR_present_id)
        if (m_swapchainLowLatency)
            SetLatencyMarker(presId, VK_LATENCY_MARKER_PRESENT_END_NV);
#endif
        m_fgActiveLastFrame = false;
        m_fgLastUsedDlssG = false;
        m_lastPresentedCount = 1;
        RunReflexSleep();
#if defined(VK_NV_low_latency2) && defined(VK_KHR_present_id)
        if (m_swapchainLowLatency)
            SetLatencyMarker(m_nextPresentId, VK_LATENCY_MARKER_SIMULATION_START_NV);
#endif
        return (pr != VK_ERROR_OUT_OF_DATE_KHR);
    }
}
