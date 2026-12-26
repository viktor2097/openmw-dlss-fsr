#pragma once

#include "gl_defs.hpp"
#include "dlss_nr_pass.hpp"
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <atomic>
#include <cstdint>
#include <string>
#include <thread>

namespace omwfg
{
    struct GlProcs
    {
        void(APIENTRY* glGenTextures)(GLsizei, GLuint*) = nullptr;
        void(APIENTRY* glDeleteTextures)(GLsizei, const GLuint*) = nullptr;
        void(APIENTRY* glBindTexture)(GLenum, GLuint) = nullptr;
        void(APIENTRY* glTexImage2D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void*) = nullptr;
        void(APIENTRY* glTexParameteri)(GLenum, GLenum, GLint) = nullptr;
        void(APIENTRY* glGetTexImage)(GLenum, GLint, GLenum, GLenum, void*) = nullptr;
        void(APIENTRY* glGetTexLevelParameteriv)(GLenum, GLint, GLenum, GLint*) = nullptr;
        void(APIENTRY* glGetIntegerv)(GLenum, GLint*) = nullptr;
        void(APIENTRY* glGetBooleanv)(GLenum, GLboolean*) = nullptr;
        void(APIENTRY* glGetFloatv)(GLenum, GLfloat*) = nullptr;
        void(APIENTRY* glDrawBuffer)(GLenum) = nullptr;
        void(APIENTRY* glViewport)(GLint, GLint, GLsizei, GLsizei) = nullptr;
        void(APIENTRY* glScissor)(GLint, GLint, GLsizei, GLsizei) = nullptr;
        void(APIENTRY* glClearColor)(GLfloat, GLfloat, GLfloat, GLfloat) = nullptr;
        void(APIENTRY* glClear)(GLbitfield) = nullptr;
        void(APIENTRY* glFinish)(void) = nullptr;
        void(APIENTRY* glFlush)(void) = nullptr;
        void(APIENTRY* glEnable)(GLenum) = nullptr;
        void(APIENTRY* glDisable)(GLenum) = nullptr;
        GLboolean(APIENTRY* glIsEnabled)(GLenum) = nullptr;
        void(APIENTRY* glColorMask)(GLboolean, GLboolean, GLboolean, GLboolean) = nullptr;
        void(APIENTRY* glDrawArrays)(GLenum, GLint, GLsizei) = nullptr;
        GLenum(APIENTRY* glGetError)(void) = nullptr;
        const GLubyte* (APIENTRY* glGetString)(GLenum) = nullptr;
        PROC(WINAPI* wglGetProcAddress)(LPCSTR) = nullptr;

        PFNGLACTIVETEXTUREPROC glActiveTexture = nullptr;
        PFNGLGENFRAMEBUFFERSPROC glGenFramebuffers = nullptr;
        PFNGLDELETEFRAMEBUFFERSPROC glDeleteFramebuffers = nullptr;
        PFNGLBINDFRAMEBUFFERPROC glBindFramebuffer = nullptr;
        PFNGLFRAMEBUFFERTEXTURE2DPROC glFramebufferTexture2D = nullptr;
        PFNGLFRAMEBUFFERRENDERBUFFERPROC glFramebufferRenderbuffer = nullptr;
        PFNGLCHECKFRAMEBUFFERSTATUSPROC glCheckFramebufferStatus = nullptr;
        PFNGLGETFRAMEBUFFERATTACHMENTPARAMETERIVPROC glGetFramebufferAttachmentParameteriv = nullptr;
        PFNGLDRAWBUFFERSPROC glDrawBuffers = nullptr;
        PFNGLBLITFRAMEBUFFERPROC glBlitFramebuffer = nullptr;
        PFNGLGENRENDERBUFFERSPROC glGenRenderbuffers = nullptr;
        PFNGLDELETERENDERBUFFERSPROC glDeleteRenderbuffers = nullptr;
        PFNGLBINDRENDERBUFFERPROC glBindRenderbuffer = nullptr;
        PFNGLRENDERBUFFERSTORAGEPROC glRenderbufferStorage = nullptr;
        PFNGLGETRENDERBUFFERPARAMETERIVPROC glGetRenderbufferParameteriv = nullptr;
        PFNGLBLENDFUNCSEPARATEPROC glBlendFuncSeparate = nullptr;
        PFNGLGETUNIFORMLOCATIONPROC glGetUniformLocation = nullptr;
        PFNGLGETUNIFORMIVPROC glGetUniformiv = nullptr;
        PFNGLUNIFORM1FPROC glUniform1f = nullptr;
        PFNGLUNIFORM2FPROC glUniform2f = nullptr;

        PFNGLGENBUFFERSPROC glGenBuffers = nullptr;
        PFNGLDELETEBUFFERSPROC glDeleteBuffers = nullptr;
        PFNGLBINDBUFFERPROC glBindBuffer = nullptr;
        PFNGLBUFFERDATAPROC glBufferData = nullptr;
        PFNGLMAPBUFFERRANGEPROC glMapBufferRange = nullptr;
        PFNGLUNMAPBUFFERPROC glUnmapBuffer = nullptr;
        void (APIENTRY* glReadPixels)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void*) = nullptr;

        PFNGLGETUNSIGNEDBYTEVEXTPROC glGetUnsignedBytevEXT = nullptr;
        PFNGLCREATEMEMORYOBJECTSEXTPROC glCreateMemoryObjectsEXT = nullptr;
        PFNGLDELETEMEMORYOBJECTSEXTPROC glDeleteMemoryObjectsEXT = nullptr;
        PFNGLIMPORTMEMORYWIN32HANDLEEXTPROC glImportMemoryWin32HandleEXT = nullptr;
        PFNGLTEXSTORAGEMEM2DEXTPROC glTexStorageMem2DEXT = nullptr;
        PFNGLMEMORYOBJECTPARAMETERIVEXTPROC glMemoryObjectParameterivEXT = nullptr;

        PFNGLGENSEMAPHORESEXTPROC glGenSemaphoresEXT = nullptr;
        PFNGLDELETESEMAPHORESEXTPROC glDeleteSemaphoresEXT = nullptr;
        PFNGLIMPORTSEMAPHOREWIN32HANDLEEXTPROC glImportSemaphoreWin32HandleEXT = nullptr;
        PFNGLSEMAPHOREPARAMETERUI64VEXTPROC glSemaphoreParameterui64vEXT = nullptr;
        PFNGLSIGNALSEMAPHOREEXTPROC glSignalSemaphoreEXT = nullptr;
        PFNGLWAITSEMAPHOREEXTPROC glWaitSemaphoreEXT = nullptr;
    };

    enum class UpscalerBackend : int
    {
        Off = 0,
        Auto = 1,
        DlssSr = 2,
        Fsr31 = 3,
    };

    enum class QualityMode : int
    {
        NativeAA = 0,
        Quality = 1,
        Balanced = 2,
        Performance = 3,
        UltraPerformance = 4,
        Custom = 5,
    };

    struct UpscalerSettings
    {
        UpscalerBackend backend = UpscalerBackend::Auto;
        QualityMode quality = QualityMode::Quality;
        float customScale = 0.67f;
        int dlssPreset = 0;         // 0=Auto (K/M/L), 1=K, 2=J, 3=M, 4=L
        float sharpness = 0.25f;    // FSR 3.1 RCAS sharpening [0..1]
        float mipBiasOffset = -0.5f;
        bool linearHdr = true;
        int debugView = 0;          // 0=Off, 1=Split, 2=RawBilinear, 3=MV, 4=Depth
        DlssNrSettings nr{};
    };

    struct FgSettings
    {
        int backend = 0;             // 0 = Auto (DLSS-G -> FSR3), 1 = NVIDIA DLSS-G, 2 = AMD FSR 3.1 FG
        int mode = 1;                // 0 = Off, 1 = Fixed (2x-6x DLSS-G, 2x FSR3), 2 = Dynamic MFG (DLSS-G)
        int multiplier = 2;          // 2..6 in Fixed mode
        float dynamicTargetFps = 0.0f; // 0 = auto monitor refresh rate
        int reflexMode = 2;          // 0 = Off, 1 = On, 2 = On + Boost (DLSS-G)
        bool uiRecomposition = true;
        int debugView = 0;           // 0=Off, 1=MV Dir, 2=MV Speed, 3=Depth, 4=UI Mask, 5=UI Only
    };

    // Camera metadata + live F2 settings read back from RT_UpMeta (20x1 RGBA32F)
    struct CameraMeta
    {
        bool valid = false;
        float proj[16]{};
        float view[16]{};
        float invView[16]{};
        float eyePos[4]{};
        float nearPlane = 1.0f;
        float farPlane = 10000.0f;
        float fovRad = 1.0472f;
        bool isInterior = false;
        bool depthInverted = true;
        FgSettings fg{};
    };

    struct SharedTexturePair
    {
        Microsoft::WRL::ComPtr<ID3D12Resource> d3dTex;
        HANDLE sharedHandle = nullptr;
        GLuint glMemObj = 0;
        GLuint glTex = 0;
        GLuint glFbo = 0;
        DXGI_FORMAT dxgiFormat = DXGI_FORMAT_UNKNOWN;
        GLenum glInternalFormat = 0;
    };

    class D3D12StreamlinePresenter
    {
    public:
        D3D12StreamlinePresenter() = default;
        ~D3D12StreamlinePresenter();

        bool EnsureInitialized(
            HWND parentHwnd, int width, int height, const GlProcs& gl,
            const std::wstring& pluginDir, int requestedBackend = 0);
        void Shutdown(const GlProcs* gl, bool fromProcessDetach = false);

        // Copies OpenMW's GL textures into the 4 zero-copy shared D3D12 textures (Y-flipped),
        // runs HDR10 composite (Backbuffer + HUDless + UIAlpha), drives DLSS-G or FSR 3.1 FG, and presents!
        bool PresentFrame(
            const GlProcs& gl,
            GLuint glSceneTex,
            GLuint glUiTex,
            GLuint glDepthTex,
            GLuint glMvecTex,
            bool hasUiOverlay,
            bool sceneIsHdrLinear,
            float uiPaperWhiteNits,
            float fallbackSdrNits,
            const CameraMeta& cam,
            const FgSettings& fg,
            bool hdrDisplayActive,
            bool uiColorKeyBlack = false);

        // Super Resolution (DLSS-SR + AMD FSR 3.1.6) running on the exact same D3D12 device & Streamline session!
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

        void ResetUpscalerHistory() { m_upHasPrevCam = false; m_fsrHistValid = false; m_dlssNr.ResetHistory(); }
        void SetVisible(bool visible);

        bool ExecuteUpscale(
            const GlProcs& gl,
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
            const UpscalerSettings& settings);

        bool IsInitialized() const { return m_initialized; }
        bool IsDlssGSupported() const { return m_dlssGSupported; }
        bool IsDlssSrSupported() const { return m_dlssSrSupported; }
        bool IsFsrSrSupported() const { return m_fsrSrSupported; }
        bool IsDlssNrAvailable() { return m_dlssNr.HasDll(m_pluginDir); }
        bool IsDlssNrActive() const { return m_dlssNr.IsActive(); }
        double LastDlssNrGpuMs() const { return m_dlssNr.LastGpuMs(); }
        void ReleaseDlssNrResources();
        bool IsFsr3Active() const { return m_activeBackend == 2 && m_fsr3Initialized; }
        const char* ActiveUpscalerName() const;
        const char* ActiveBackendName() const
        {
            if (m_activeBackend == 2 && m_fsr3Initialized) return "FSR3";
            if (m_activeBackend == 1 && m_dlssGSupported)  return "DLSS-G";
            return m_hdrColorSpaceActive ? "HDR10" : "SDR";
        }
        uint32_t MaxFgMultiplier() const { return (m_activeBackend == 2) ? 2u : (m_maxFramesToGen + 1); }
        uint32_t LastPresentedCount() const { return m_lastPresentedCount; }
        static bool IsDisplayHdrActive(HWND hwnd);

    private:
        bool InitStreamline(const std::wstring& pluginDir);
        bool InitFidelityFX(const std::wstring& pluginDir);
        bool CreateDeviceAndQueue(LUID glLuid, bool haveGlLuid, bool useStreamline);
        bool InitDeviceBackend(const std::wstring& pluginDir, LUID glLuid, bool haveGlLuid, int requestedBackend);
        void ShutdownDeviceOnly();
        bool CreateChildWindowAndSwapchain(HWND parentHwnd, int width, int height, bool hdrDisplayActive);
        bool CreatePipelineAndDescriptors();
        bool CreateUpscalerComputePipeline();
        bool CreateSharedTextures(int width, int height, const GlProcs& gl);
        void DestroySharedTextures(const GlProcs* gl);
        void CreateUpscalerSemaphores(const GlProcs& gl);
        void DestroyUpscalerSemaphores(const GlProcs* gl);
        bool EnsureFsrUpscalerContext(int displayW, int displayH, bool depthInverted);
        void DestroyFsrUpscalerContext();
        bool EnsureFsrReactiveResources();
        void DestroyFsrReactiveResources(bool destroyPipeline);
        bool EnsureFsrFgContext(bool depthInverted, bool hdrColor);
        void DestroyFsrFgContext();
        void WaitForGpuIdle();

        bool m_initialized = false;
        enum class AsyncInitState : int { Idle = 0, Running = 1, DeviceReady = 2, Failed = 3 };
        std::atomic<int> m_asyncInitState{ static_cast<int>(AsyncInitState::Idle) };
        std::thread m_asyncInitThread;
        int m_requestedBackend = 0;  // 0=Auto, 1=DLSS-G, 2=FSR3
        int m_activeBackend = 0;     // 1=DLSS-G, 2=FSR3
        bool m_slInitialized = false;
        bool m_fsr3Initialized = false;
        bool m_dlssGSupported = false;
        bool m_dlssSrSupported = false;
        bool m_fsrSrSupported = false;
        bool m_reflexSupported = false;
        bool m_allowTearing = false;
        bool m_hdrColorSpaceActive = false;
        bool m_lastReset = true;
        bool m_fsrFgEnabledLogged = false;
        bool m_fsrFgStateLoggedValid = false;
        uint64_t m_fsrFrameId = 0;
        uint64_t m_lastFrameTimeQpc = 0;
        uint64_t m_qpcFreq = 0;
        void* m_ffxSwapChainCtx = nullptr;
        void* m_ffxFgCtx = nullptr;
        bool m_ffxFgDepthInv = true;
        bool m_ffxFgHdr = true;
        HMODULE m_ffxModule = nullptr;

        HWND m_parentHwnd = nullptr;
        HWND m_childHwnd = nullptr;
        bool m_childVisible = false;
        int m_width = 0;
        int m_height = 0;

        uint32_t m_maxFramesToGen = 1;
        bool m_dynamicMfgSupported = false;
        uint32_t m_lastPresentedCount = 1;
        FgSettings m_appliedFg{};
        bool m_appliedFgValid = false;
        int m_appliedReflexMode = -1;
        uint32_t m_frameIndex = 0;

        bool m_hasPrevCam = false;
        float m_prevCamPos[3]{};
        bool m_prevIsInterior = false;
        float m_prevViewToWorld[16]{};
        float m_prevViewToClip[16]{};

        // Native & SL-proxy D3D12/DXGI interfaces
        Microsoft::WRL::ComPtr<IDXGIFactory4> m_nativeFactory;
        IDXGIFactory4* m_proxyFactory = nullptr;
        Microsoft::WRL::ComPtr<ID3D12Device> m_nativeDevice;
        ID3D12Device* m_proxyDevice = nullptr;
        Microsoft::WRL::ComPtr<ID3D12CommandQueue> m_cmdQueue;
        Microsoft::WRL::ComPtr<IDXGISwapChain3> m_proxySwapChain;

        static constexpr uint32_t kBufferCount = 3;
        Microsoft::WRL::ComPtr<ID3D12Resource> m_backBuffers[kBufferCount];
        Microsoft::WRL::ComPtr<ID3D12CommandAllocator> m_cmdAllocators[kBufferCount];
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> m_cmdList;
        Microsoft::WRL::ComPtr<ID3D12Fence> m_fence;
        HANDLE m_fenceEvent = nullptr;
        uint64_t m_fenceValues[kBufferCount]{};
        uint64_t m_nextFenceValue = 1;

        Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_rtvHeap;
        Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_srvHeap;
        uint32_t m_rtvStride = 0;
        uint32_t m_srvStride = 0;

        Microsoft::WRL::ComPtr<ID3D12RootSignature> m_rootSig;
        Microsoft::WRL::ComPtr<ID3D12PipelineState> m_pso;

        // Shared GL <-> D3D12 input textures
        SharedTexturePair m_sharedScene; // RGBA16F
        SharedTexturePair m_sharedUi;    // RGBA8
        SharedTexturePair m_sharedDepth; // R32F
        SharedTexturePair m_sharedMvec;  // RG16F

        // Internal D3D12 outputs for DLSS-G UI separation
        Microsoft::WRL::ComPtr<ID3D12Resource> m_hudlessHdr10; // R10G10B10A2_UNORM
        Microsoft::WRL::ComPtr<ID3D12Resource> m_uiAlphaTex;   // R8_UNORM

        // Reusable GL read FBO for blitting source textures
        GLuint m_glReadFbo = 0;

        // Unified Super Resolution (DLSS-SR + AMD FSR 3.1.6) resources on the same D3D12 device
        static constexpr uint32_t kUpRingSize = 2;
        struct UpSharedSlot
        {
            SharedTexturePair colorIn;    // RGBA16F
            SharedTexturePair depthIn;    // R32F
            SharedTexturePair mvecIn;     // RG16F
            SharedTexturePair displayOut; // RGBA16F UAV
        };
        UpSharedSlot m_upSlots[kUpRingSize]{};
        Microsoft::WRL::ComPtr<ID3D12Resource> m_upscaledLinearOut;
        Microsoft::WRL::ComPtr<ID3D12CommandAllocator> m_upCmdAllocators[kUpRingSize];
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> m_upCmdList;
        uint64_t m_upRingFenceValues[kUpRingSize]{};
        uint32_t m_upRingIdx = 0;

        Microsoft::WRL::ComPtr<ID3D12RootSignature> m_upPostRootSig;
        Microsoft::WRL::ComPtr<ID3D12PipelineState> m_upPostPso;
        Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_upPostHeap;
        uint32_t m_upPostDescStride = 0;

        // Lazy-allocated FSR 3.1 SR dynamic-object EMA reactive mask (0 VRAM/GPU cost when DLSS-SR active)
        Microsoft::WRL::ComPtr<ID3D12RootSignature> m_fsrReactiveRootSig;
        Microsoft::WRL::ComPtr<ID3D12PipelineState> m_fsrReactivePso;
        Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_fsrReactiveHeap;
        Microsoft::WRL::ComPtr<ID3D12Resource> m_fsrHistTex[2]; // RGBA16F ping-pong EMA history
        Microsoft::WRL::ComPtr<ID3D12Resource> m_fsrReactiveTex; // R8_UNORM reactive & T&C mask
        uint32_t m_fsrHistPing = 0;
        bool m_fsrHistValid = false;
        int m_fsrPrevRenderW = 0;
        int m_fsrPrevRenderH = 0;

        // Zero-stall GL_EXT_semaphore_win32 <-> ID3D12Fence sync for ExecuteUpscale
        bool m_upGpuSyncActive = false;
        bool m_upGpuSyncVerified = false;
        Microsoft::WRL::ComPtr<ID3D12Fence> m_upGlToD3dFence;
        Microsoft::WRL::ComPtr<ID3D12Fence> m_upD3dToGlFence;
        HANDLE m_upGlToD3dHandle = nullptr;
        HANDLE m_upD3dToGlHandle = nullptr;
        GLuint m_upGlToD3dSem = 0;
        GLuint m_upD3dToGlSem = 0;
        uint64_t m_upGlToD3dVal = 0;
        uint64_t m_upD3dToGlVal = 0;

        // Per-frame state handed off from ExecuteUpscale -> PresentFrame (shared FrameToken + render-res depth/MVs!)
        void* m_curFrameToken = nullptr; // sl::FrameToken* allocated once per frame and shared by DLSS-SR + DLSS-G
        bool m_upRanThisFrame = false;
        uint32_t m_lastUpSlot = 0;
        int m_lastUpRenderW = 0;
        int m_lastUpRenderH = 0;
        float m_lastUpJitterX = 0.0f;
        float m_lastUpJitterY = 0.0f;
        UpscalerBackend m_lastUpBackend = UpscalerBackend::Off;
        bool m_loggedSrFallback = false;

        // DLSS-SR / FSR 3.1.6 context state
        int m_appliedDlssSrMode = -1;
        int m_appliedDlssSrPreset = -1;
        bool m_appliedDlssSrHdr = true;
        void* m_ffxUpscaleCtx = nullptr;
        bool m_ffxUpscaleDepthInv = true;
        bool m_upHasPrevCam = false;
        float m_upPrevCamPos[3]{};
        bool m_upPrevIsInterior = false;
        float m_upPrevViewToWorld[16]{};
        float m_upPrevViewToClip[16]{};

        // Streamline dynamic module handle
        HMODULE m_slModule = nullptr;

        // DLSS 5 Neural Rendering (NGX Feature 18, lazy-loaded when enabled & DLL present)
        std::wstring m_pluginDir;
        DlssNrPass m_dlssNr;
        Microsoft::WRL::ComPtr<ID3D12Resource> m_nrLinearOut;
    };
}
