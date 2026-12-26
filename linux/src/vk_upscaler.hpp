#pragma once

#include "linux_log.hpp"
#include "ngx_vk_loader.hpp"

#include <FidelityFX/host/ffx_interface.h>
#include <FidelityFX/host/ffx_fsr3upscaler.h>
#include <FidelityFX/host/ffx_opticalflow.h>
#include <FidelityFX/host/ffx_frameinterpolation.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace omwlinux
{
    enum class VkInteropMode
    {
        None,
        ExternalFd,
        CpuStaging
    };

    class VkUpscalerEngine
    {
    public:
        VkUpscalerEngine() = default;
        ~VkUpscalerEngine();

        VkUpscalerEngine(const VkUpscalerEngine&) = delete;
        VkUpscalerEngine& operator=(const VkUpscalerEngine&) = delete;

        // Probe whether SDL2 Vulkan WSI + a suitable Vulkan physical device are available.
        static bool ProbeVulkanSurfaceSupport(const SdlVulkanTarget& target, bool allowSoftware);

        // Full windowed initialization (Wayland/X11/Gamescope via SDL2 Vulkan surface).
        bool InitializeWindowed(
            const SdlVulkanTarget& target,
            int width,
            int height,
            int swapInterval,
            const GlInteropProcs& gl);

        // Headless initialization (for raw GLX/EGL or offscreen tests without an SDL2 Vulkan surface).
        bool InitializeHeadless(
            int width,
            int height,
            const GlInteropProcs& gl);

        bool Resize(int width, int height, int swapInterval, const GlInteropProcs& gl);
        void Shutdown(const GlInteropProcs* gl);

        UpscalerBackend ResolveUpscalerBackend(UpscalerBackend requested) const;

        void ComputeRenderResolution(
            const UpscalerSettings& settings,
            int displayW,
            int displayH,
            int& outRenderW,
            int& outRenderH) const;

        static void ComputeHaltonJitter(
            uint64_t frameIndex,
            int renderW,
            int displayW,
            float& outJitterX,
            float& outJitterY);

        void ResetUpscalerHistory() { m_upHasPrevCam = false; m_fgHasPrevCam = false; }

        bool ExecuteUpscale(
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
            bool directToPresent = false);

        bool PresentFrame(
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
            const FgSettings& fg);

        bool IsInitialized() const { return m_initialized; }
        bool IsWindowed() const { return m_windowed && m_swapchain != VK_NULL_HANDLE; }
        bool IsHdrSwapchain() const { return m_windowed && m_outMode != 2; }
        bool IsDlssSrSupported() const { return m_dlssSrSupported; }
        bool IsDlssFgSupported() const { return m_windowed && m_dlssFgSupported; }
        uint32_t DlssFgMaxGeneratedFrames() const { return m_dlssFgMaxGenerated; }
        bool IsFsrSrSupported() const { return m_fsrSrSupported; }
        bool IsFsrFgSupported() const { return m_windowed && m_fsrFgSupported; }
        bool IsLowLatency2Active() const { return m_swapchainLowLatency; }
        VkInteropMode InteropMode() const { return m_interopMode; }
        const char* InteropModeName() const;
        const char* ActiveUpscalerName() const;
        const char* ActiveFgBackendName() const;
        uint32_t LastPresentedCount() const { return m_lastPresentedCount; }
        SDL_Window* TargetWindow() const { return m_target.window; }
        int Width() const { return m_width; }
        int Height() const { return m_height; }
        int SwapInterval() const { return m_swapInterval; }

    private:
        struct VkProcs;

        struct SharedImage
        {
            VkImage image = VK_NULL_HANDLE;
            VkDeviceMemory memory = VK_NULL_HANDLE;
            VkImageView view = VK_NULL_HANDLE;
            VkImageCreateInfo createInfo{};
            VkDeviceSize memSize = 0;
            VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;

            // External FD GL interop handles (when m_interopMode == ExternalFd)
            GLuint glMemObj = 0;
            GLuint glTex = 0;
            GLuint glFbo = 0;

            // CPU staging buffer (when m_interopMode == CpuStaging)
            VkBuffer stageBuf = VK_NULL_HANDLE;
            VkDeviceMemory stageMem = VK_NULL_HANDLE;
            void* stageMapped = nullptr;
            VkDeviceSize stageSize = 0;
        };

        bool LoadVulkanLibrary();
        bool CreateInstance(const SdlVulkanTarget* target);
        bool SelectDeviceAndCreate(const GlInteropProcs& gl, bool windowed);
        bool InitFfxBackend();
        void DestroyFfxBackend();

        bool CreateSwapchainAndRenderPasses(int width, int height, int swapInterval);
        void DestroySwapchain();
        bool CreatePipelines();
        void DestroyPipelines();

        bool CreateResolutionResources(int width, int height, const GlInteropProcs& gl);
        void DestroyResolutionResources(const GlInteropProcs* gl);

        bool CreateSharedImage(
            int w,
            int h,
            VkFormat vkFmt,
            GLenum glInternalFmt,
            VkImageUsageFlags extraUsage,
            bool externalFd,
            bool needCpuStaging,
            uint32_t bytesPerPixel,
            SharedImage& out,
            const GlInteropProcs& gl);
        void DestroySharedImage(SharedImage& img, const GlInteropProcs* gl);

        bool EnsureFsrUpscalerContext(bool linearHdr, bool depthInverted);
        void DestroyFsrUpscalerContext();

        static constexpr uint32_t kMaxFgGenFrames = 5; // Up to 6x MFG (5 generated + 1 real)
        static constexpr uint32_t kPacerSlots = 2;

        struct PacerSlot
        {
            SharedImage realFinal{};
            VkFramebuffer compFb = VK_NULL_HANDLE;
            SharedImage interpFinal[kMaxFgGenFrames]{};
            VkFramebuffer uiOverlayFb[kMaxFgGenFrames]{};
            uint32_t allocatedGenCount = 0;

            VkCommandBuffer cmdBuf = VK_NULL_HANDLE;
            VkFence workDoneFence = VK_NULL_HANDLE;

            bool inUseByPacer = false;
            uint32_t presentGenCount = 0;
            uint64_t realPresentId = 0;
            double intervalNs = 16666667.0;
            std::chrono::steady_clock::time_point submitTime{};
        };

        bool EnsurePacerResources(uint32_t neededGenCount, const GlInteropProcs& gl);
        void DestroyPacerResources();
        void StartPacerThread();
        void DrainPacer();
        void StopPacerThread();
        void PacerThreadMain();
        void UpdateReflexMode(int desiredMode);
        void RunReflexSleep();
        void SetLatencyMarker(uint64_t presentId, uint32_t marker);

        bool EnsureFsrFgContexts(bool depthInverted, bool hdrColor);
        void DestroyFsrFgContexts();

        uint32_t FindMemoryType(uint32_t typeBits, VkMemoryPropertyFlags props) const;
        void TransitionImage(
            VkCommandBuffer cmd,
            VkImage img,
            VkImageLayout& curLayout,
            VkImageLayout newLayout,
            VkAccessFlags srcAccess,
            VkAccessFlags dstAccess,
            VkPipelineStageFlags srcStage,
            VkPipelineStageFlags dstStage);

        bool UploadGlTexToShared(
            const GlInteropProcs& gl,
            GLuint srcTex,
            SharedImage& dst,
            int copyW,
            int copyH,
            GLenum glFormat,
            GLenum glType,
            uint32_t bpp,
            VkCommandBuffer cmd);

        bool DownloadSharedToGlFbo(
            const GlInteropProcs& gl,
            SharedImage& src,
            GLuint dstDrawFbo,
            int w,
            int h);

        void* m_vkLib = nullptr;
        VkProcs* m_vk = nullptr;
        NgxVkDlss m_ngx;

        SdlVulkanTarget m_target{};
        bool m_initialized = false;
        bool m_windowed = false;
        bool m_glUuidMatched = false;
        bool m_allowSoftware = false;
        bool m_dlssSrSupported = false;
        bool m_dlssFgSupported = false;
        uint32_t m_dlssFgMaxGenerated = 1;
        bool m_dlssFgRuntimeFailed = false;
        bool m_fsrSrSupported = false;
        bool m_fsrFgSupported = false;
        bool m_loggedNoDlssG = false;
        bool m_loggedSrFallback = false;
        bool m_loggedFgStateValid = false;
        bool m_loggedFgEnabled = false;
        int m_loggedFgBackend = -1;
        uint32_t m_loggedFgMult = 0;
        bool m_lowLatency2Supported = false;
        bool m_swapchainLowLatency = false;
        int m_appliedReflexMode = -1;
        uint64_t m_nextPresentId = 1;
        uint64_t m_reflexSleepVal = 0;
        VkSemaphore m_reflexSleepSem = VK_NULL_HANDLE;

        int m_width = 0;
        int m_height = 0;
        int m_swapInterval = 1;
        uint32_t m_outMode = 2; // 0=scRGB, 1=HDR10 PQ, 2=SDR
        VkInteropMode m_interopMode = VkInteropMode::None;

        VkInstance m_instance = VK_NULL_HANDLE;
        VkSurfaceKHR m_surface = VK_NULL_HANDLE;
        VkPhysicalDevice m_physDev = VK_NULL_HANDLE;
        VkDevice m_device = VK_NULL_HANDLE;
        uint32_t m_queueFamily = 0;
        VkQueue m_queue = VK_NULL_HANDLE;
        VkQueue m_presentQueue = VK_NULL_HANDLE;
        std::mutex m_queueMutex;
        VkPhysicalDeviceMemoryProperties m_memProps{};
        uint32_t m_pciVendorId = 0;
        uint32_t m_pciDeviceId = 0;

        VkCommandPool m_cmdPool = VK_NULL_HANDLE;
        VkCommandBuffer m_upCmdBuf = VK_NULL_HANDLE;
        VkCommandBuffer m_presCmdBuf = VK_NULL_HANDLE;
        VkFence m_upFence = VK_NULL_HANDLE;
        VkFence m_presFence = VK_NULL_HANDLE;

        // Swapchain & presentation (windowed mode only)
        VkSwapchainKHR m_swapchain = VK_NULL_HANDLE;
        VkFormat m_swapFormat = VK_FORMAT_UNDEFINED;
        VkColorSpaceKHR m_swapColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
        VkExtent2D m_swapExtent{};
        std::vector<VkImage> m_swapImages;
        std::vector<VkImageView> m_swapViews;
        std::vector<VkFramebuffer> m_compFramebuffers;
        std::vector<VkSemaphore> m_renderDoneSems;
        VkSemaphore m_imgAvailSem = VK_NULL_HANDLE;

        // Render passes & pipelines
        VkSampler m_linearSampler = VK_NULL_HANDLE;
        VkSampler m_nearestSampler = VK_NULL_HANDLE;

        // Upscaler post-compute & FSR reactive-mask compute pipelines
        VkDescriptorSetLayout m_upPostDescLayout = VK_NULL_HANDLE;
        VkPipelineLayout m_upPostPipeLayout = VK_NULL_HANDLE;
        VkPipeline m_upPostPipeline = VK_NULL_HANDLE;
        VkDescriptorSetLayout m_fsrReactiveDescLayout = VK_NULL_HANDLE;
        VkPipelineLayout m_fsrReactivePipeLayout = VK_NULL_HANDLE;
        VkPipeline m_fsrReactivePipeline = VK_NULL_HANDLE;
        VkDescriptorPool m_descPool = VK_NULL_HANDLE;
        VkDescriptorSet m_upPostDescSet = VK_NULL_HANDLE;
        VkDescriptorSet m_fsrReactiveDescSets[2]{};

        // Composite pass (writes swapchain + hudless) & FG UI overlay pass
        VkRenderPass m_compRenderPass = VK_NULL_HANDLE;
        VkDescriptorSetLayout m_compDescLayout = VK_NULL_HANDLE;
        VkPipelineLayout m_compPipeLayout = VK_NULL_HANDLE;
        VkPipeline m_compPipeline = VK_NULL_HANDLE;
        VkDescriptorSet m_compDescSet = VK_NULL_HANDLE;
        VkDescriptorSet m_compDescSetDirect = VK_NULL_HANDLE;

        VkRenderPass m_uiOverlayRenderPass = VK_NULL_HANDLE;
        VkDescriptorSetLayout m_uiOverlayDescLayout = VK_NULL_HANDLE;
        VkPipelineLayout m_uiOverlayPipeLayout = VK_NULL_HANDLE;
        VkPipeline m_uiOverlayPipeline = VK_NULL_HANDLE;
        VkDescriptorSet m_uiOverlayDescSet = VK_NULL_HANDLE;

        // Upscaler images
        SharedImage m_upColorIn{};
        SharedImage m_upDepthIn{};
        SharedImage m_upMvecIn{};
        SharedImage m_upDisplayOut{};
        SharedImage m_upscaledLinear{}; // Internal VK storage image written by DLSS/FSR

        // Lazy FSR 3.1.4 SR dynamic-object reactive mask resources (zero VRAM cost on DLSS-SR)
        SharedImage m_fsrHistory[2]{};
        SharedImage m_fsrReactiveMask{};
        uint32_t m_fsrHistIdx = 0;
        bool m_fsrReactiveReady = false;
        bool m_fsrHasPrevFrame = false;
        uint32_t m_fsrPrevRenderW = 0;
        uint32_t m_fsrPrevRenderH = 0;

        // Present / FG images (windowed mode)
        SharedImage m_presScene{};
        SharedImage m_presUi{};
        SharedImage m_presDepth{};
        SharedImage m_presMvec{};
        SharedImage m_hudlessImg{};
        SharedImage m_fgInterpImg{};

        // Optional external GL<->VK binary semaphores (for ExternalFd mode)
        bool m_useExtSem = false;
        VkSemaphore m_glToVkSem = VK_NULL_HANDLE;
        VkSemaphore m_vkToGlSem = VK_NULL_HANDLE;
        GLuint m_glSignalSem = 0;
        GLuint m_glWaitSem = 0;
        VkSemaphore m_presGlToVkSem = VK_NULL_HANDLE;
        VkSemaphore m_presVkToGlSem = VK_NULL_HANDLE;
        GLuint m_glPresSignalSem = 0;
        GLuint m_glPresWaitSem = 0;

        // Reusable GL scratch FBO/texture for blitting/readback
        GLuint m_glReadFbo = 0;
        GLuint m_glCpuOutTex = 0;
        std::vector<uint8_t> m_cpuScratch;

        // FidelityFX SDK v1.1.4 Vulkan backend & effect contexts
        FfxInterface m_ffxInterface{};
        std::vector<uint8_t> m_ffxScratch;
        bool m_ffxBackendReady = false;
        uint32_t m_ffxSharedCtxId = 0;
        bool m_ffxSharedCtxCreated = false;

        FfxFsr3UpscalerContext m_ffxUpscalerCtx{};
        bool m_ffxUpscalerCreated = false;
        bool m_ffxUpscalerHdr = true;
        bool m_ffxUpscalerRevZ = true;
        FfxResourceInternal m_upSharedDilatedDepth{};
        FfxResourceInternal m_upSharedDilatedMvec{};
        FfxResourceInternal m_upSharedReconstructedDepth{};
        bool m_upSharedResCreated = false;

        FfxOpticalflowContext m_ffxOfCtx{};
        FfxFrameInterpolationContext m_ffxFiCtx{};
        bool m_ffxFgCreated = false;
        bool m_ffxFgDepthInv = true;
        bool m_ffxFgHdr = false;
        FfxResourceInternal m_fgOfVec{};
        FfxResourceInternal m_fgOfScd{};
        FfxResourceInternal m_fgDilatedDepth{};
        FfxResourceInternal m_fgDilatedMvec{};
        FfxResourceInternal m_fgReconstructedDepth{};
        bool m_fgSharedResCreated = false;
        uint64_t m_fgFrameId = 0;

        // Temporal history & handoff state
        bool m_upHasPrevCam = false;
        float m_upPrevCamPos[3]{};
        bool m_upPrevIsInterior = false;
        UpscalerBackend m_lastUpBackend = UpscalerBackend::Off;
        bool m_upRanThisFrame = false;
        bool m_upDirectToPresent = false;
        int m_lastUpRenderW = 0;
        int m_lastUpRenderH = 0;
        float m_lastUpJitterX = 0.0f;
        float m_lastUpJitterY = 0.0f;

        bool m_fgHasPrevCam = false;
        float m_fgPrevCamPos[3]{};
        float m_fgPrevViewToWorld[16]{};
        float m_fgPrevViewToClip[16]{};
        bool m_fgPrevIsInterior = false;
        bool m_fgActiveLastFrame = false;
        bool m_fgLastUsedDlssG = false;
        uint32_t m_lastPresentedCount = 1;
        uint64_t m_dlssgFrameId = 0;
        double m_smoothedFrameIntervalNs = 16666667.0;
        std::chrono::steady_clock::time_point m_lastFgSubmitTime{};
        bool m_hasLastFgSubmitTime = false;
        int m_dynMfgMult = 1;
        bool m_dynMfgInitialized = false;
        std::chrono::steady_clock::time_point m_dynMfgLastChangeTime{};

        // Async FG pacing presenter (supports 2x-6x DLSS-G MFG and smooth 2x FSR 3.1 FG)
        PacerSlot m_pacerSlots[kPacerSlots]{};
        uint32_t m_nextPacerSlot = 0;
        bool m_pacerResourcesReady = false;
        VkCommandPool m_pacerSlotCmdPool = VK_NULL_HANDLE;
        VkCommandPool m_pacerCmdPool = VK_NULL_HANDLE;
        VkCommandBuffer m_pacerCmdBuf = VK_NULL_HANDLE;
        VkFence m_pacerFence = VK_NULL_HANDLE;
        VkSemaphore m_pacerAcqSem = VK_NULL_HANDLE;

        std::thread m_pacerThread;
        std::mutex m_pacerMutex;
        std::condition_variable m_pacerCv;
        std::deque<uint32_t> m_pacerQueue;
        bool m_pacerRunning = false;
        bool m_pacerStop = false;
        std::atomic<bool> m_pacerSwapchainOutOfDate{ false };

        // Optional pacer timing diagnostics (OPENMW_DLSS_FSR_PACER_STATS=1)
        bool m_pacerStatsEnabled = false;
        std::chrono::steady_clock::time_point m_pacerStatsLastPres{};
        std::chrono::steady_clock::time_point m_pacerStatsWindowStart{};
        bool m_pacerStatsHasLast = false;
        std::vector<double> m_pacerStatsIntervalsMs;
    };
}
