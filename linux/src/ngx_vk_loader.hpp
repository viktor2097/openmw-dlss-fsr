#pragma once

#include "linux_log.hpp"

#include <cstdint>
#include <string>
#include <vector>

struct NVSDK_NGX_Handle;
struct NVSDK_NGX_Parameter;

namespace omwlinux
{
    struct DlssVkEvalInputs
    {
        VkImage colorImage = VK_NULL_HANDLE;
        VkImageView colorView = VK_NULL_HANDLE;
        VkFormat colorFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
        uint32_t colorWidth = 0;
        uint32_t colorHeight = 0;

        VkImage depthImage = VK_NULL_HANDLE;
        VkImageView depthView = VK_NULL_HANDLE;
        VkFormat depthFormat = VK_FORMAT_R32_SFLOAT;

        VkImage mvecImage = VK_NULL_HANDLE;
        VkImageView mvecView = VK_NULL_HANDLE;
        VkFormat mvecFormat = VK_FORMAT_R16G16_SFLOAT;

        VkImage outputImage = VK_NULL_HANDLE;
        VkImageView outputView = VK_NULL_HANDLE;
        VkFormat outputFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
        uint32_t outputWidth = 0;
        uint32_t outputHeight = 0;

        uint32_t renderWidth = 0;
        uint32_t renderHeight = 0;
        float jitterPxX = 0.0f;
        float jitterPxY = 0.0f;
        float frameDeltaMs = 16.666f;
        bool reset = false;
        bool depthInverted = true;
        UpscalerSettings settings{};
    };

    struct DlssGVkEvalInputs
    {
        VkImage backbufferImage = VK_NULL_HANDLE;
        VkImageView backbufferView = VK_NULL_HANDLE;
        VkFormat backbufferFormat = VK_FORMAT_R8G8B8A8_UNORM;
        uint32_t displayWidth = 0;
        uint32_t displayHeight = 0;

        VkImage depthImage = VK_NULL_HANDLE;
        VkImageView depthView = VK_NULL_HANDLE;
        VkFormat depthFormat = VK_FORMAT_R32_SFLOAT;
        uint32_t depthWidth = 0;
        uint32_t depthHeight = 0;

        VkImage mvecImage = VK_NULL_HANDLE;
        VkImageView mvecView = VK_NULL_HANDLE;
        VkFormat mvecFormat = VK_FORMAT_R16G16_SFLOAT;
        uint32_t mvecWidth = 0;
        uint32_t mvecHeight = 0;

        VkImage outputInterpImage = VK_NULL_HANDLE;
        VkImageView outputInterpView = VK_NULL_HANDLE;
        VkFormat outputInterpFormat = VK_FORMAT_R8G8B8A8_UNORM;

        uint32_t renderWidth = 0;
        uint32_t renderHeight = 0;

        uint32_t multiFrameCount = 1; // 1 = 2x, 2 = 3x, 3 = 4x, etc.
        uint32_t multiFrameIndex = 1; // 1 .. multiFrameCount
        uint64_t backbufferFrameId = 0;

        // Row-vector 4x4 camera matrices (matching Streamline/NGX convention; no TAA jitter)
        float cameraViewToClip[16]{};
        float clipToCameraView[16]{};
        float clipToPrevClip[16]{};
        float prevClipToClip[16]{};

        float cameraPos[3]{};
        float cameraUp[3]{};
        float cameraRight[3]{};
        float cameraFwd[3]{};

        float cameraNear = 1.0f;
        float cameraFar = 10000.0f;
        float cameraFovRad = 1.0472f;
        float cameraAspectRatio = 16.0f / 9.0f;

        bool colorBuffersHdr = false;
        bool depthInverted = true;
        bool reset = false;
    };

    // Native Linux NVIDIA NGX Vulkan DLSS-SR + DLSS-G loader.
    // Loads libnvidia-ngx.so.1 dynamically via dlopen (zero hard NVIDIA link dependency).
    class NgxVkDlss
    {
    public:
        NgxVkDlss() = default;
        ~NgxVkDlss();

        NgxVkDlss(const NgxVkDlss&) = delete;
        NgxVkDlss& operator=(const NgxVkDlss&) = delete;

        bool ProbeLibrary();
        bool IsLibraryLoaded() const { return m_lib != nullptr; }
        bool IsAvailable() const { return m_initialized && m_dlssAvailable; }
        bool IsFrameGenAvailable() const { return m_initialized && m_dlssGAvailable; }
        uint32_t MaxGeneratedFrames() const { return m_dlssGMaxGeneratedFrames; }

        bool QueryInstanceExtensions(std::vector<std::string>& outExts) const;
        bool QueryDeviceSupportAndExtensions(
            VkInstance instance,
            VkPhysicalDevice physDev,
            std::vector<std::string>& outExts) const;

        bool Initialize(
            VkInstance instance,
            VkPhysicalDevice physDev,
            VkDevice device,
            PFN_vkGetInstanceProcAddr gipa,
            PFN_vkGetDeviceProcAddr gdpa,
            uint32_t pciDeviceId);

        bool Evaluate(VkCommandBuffer cmd, const DlssVkEvalInputs& in);
        bool EvaluateFrameGen(VkCommandBuffer cmd, const DlssGVkEvalInputs& in);
        void ReleaseFeature();
        void ReleaseFrameGenFeature();
        void ShutdownDeviceOnly();
        void Shutdown();

    private:
        struct Procs;

        bool EnsureFeature(VkCommandBuffer cmd, const DlssVkEvalInputs& in);
        bool EnsureFgFeature(VkCommandBuffer cmd, const DlssGVkEvalInputs& in);
        std::wstring BuildDataPathW() const;
        std::vector<std::wstring> BuildSearchPathsW() const;

        void* m_lib = nullptr;
        Procs* m_p = nullptr;
        VkDevice m_device = VK_NULL_HANDLE;
        bool m_initialized = false;
        bool m_dlssAvailable = false;
        bool m_dlssGAvailable = false;
        uint32_t m_dlssGMaxGeneratedFrames = 1;
        bool m_isAdaOrBlackwell = false;

        NVSDK_NGX_Parameter* m_params = nullptr;
        NVSDK_NGX_Handle* m_feature = nullptr;

        uint32_t m_featOutW = 0;
        uint32_t m_featOutH = 0;
        int m_featMode = -1;
        int m_featPreset = -1;
        bool m_featHdr = true;
        bool m_featRevZ = true;

        NVSDK_NGX_Parameter* m_fgParams = nullptr;
        NVSDK_NGX_Handle* m_fgFeature = nullptr;
        uint32_t m_fgDispW = 0;
        uint32_t m_fgDispH = 0;
        uint32_t m_fgRendW = 0;
        uint32_t m_fgRendH = 0;
        VkFormat m_fgFormat = VK_FORMAT_UNDEFINED;
    };
}
