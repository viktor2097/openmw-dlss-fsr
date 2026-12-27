#include <reshade.hpp>

#include "config.hpp"
#include "fullscreen_guard.hpp"
#include "gl_defs.hpp"
#include "d3d12_sl_presenter.hpp"
#include "upscaler_shader_patch.hpp"
#include "../shared/omw_shader_patch.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace
{
    using Clock = std::chrono::steady_clock;

    constexpr float kUnifiedMetaMagic = 20260401.0f;
    constexpr float kNrMetaMagic      = 20260403.0f;
    constexpr GLenum GL_RENDERBUFFER_INTERNAL_FMT = 0x8D44;
    constexpr GLenum GL_TEXTURE_WRAP_S_ENUM       = 0x2802;
    constexpr GLenum GL_TEXTURE_WRAP_T_ENUM       = 0x2803;
    constexpr GLenum GL_CLAMP_TO_EDGE_ENUM        = 0x812F;
    constexpr int    kFpDepthTexUnit              = 15;

    struct FboClassification
    {
        bool isMainScene = false;
        bool isFirstPerson = false;
        bool isPingPong = false;
        int depthW = 0;
        int depthH = 0;
        int samples = 0;
    };

    struct SceneUniforms
    {
        GLint jitterLoc = -1;
        GLint uvScaleLoc = -1;
        GLint sceneUvScaleLoc = -1;
        GLint mipBiasLoc = -1;
        GLint exactMipBiasLoc = -1;
    };

    struct MvecUniforms
    {
        GLint renderResLoc = -1;
        GLint jitterNdcLoc = -1;
        GLint fpDepthSamplerLoc = -1;
        GLint hasFpDepthLoc = -1;
        GLint objMvSamplerLoc = -1;
        GLint hasObjMvLoc = -1;
    };

    struct PreUpPostUniforms
    {
        GLint uvScaleLoc = -1;
        GLint jitterLoc = -1;
    };

    struct FpDepthUniforms
    {
        GLint fpDepthSamplerLoc = -1;
        GLint hasFpDepthLoc = -1;
        GLint objMvSamplerLoc = -1;
        GLint hasObjMvLoc = -1;
    };

    struct UnifiedMetaData
    {
        omwfg::CameraMeta cam{};
        omwfg::UpscalerSettings up{};
        bool hasUnifiedFg = false;
    };

    struct AddonState
    {
        bool glLoaded = false;
        omwfg::GlProcs gl{};
        omwfg::D3D12StreamlinePresenter presenter;
        std::wstring addonDir;

        HWND hwnd = nullptr;
        int width = 0;
        int height = 0;

        bool userHdrEnabled = true;
        bool displayHdrActive = true;

        bool virtualFboActive = false;
        bool virtualFboNeedsRender = false;
        bool logicalBackbufferBound = false;
        bool sawTrueHdrThisFrame = false;
        bool sawTrueHdrLastFrame = false;
        bool uiOverlayActive = false;
        bool hasUiDrawsThisFrame = false;
        bool inInternalCall = false;
        std::atomic<bool> reshadeOverlayOpen{ false };

        uint64_t frameCounter = 0;
        uint64_t upgradedCount = 0;

        uint64_t currentPipeline = 0;
        bool emissiveBoostEnabled = false;

        // Stock true_hdr.omwfx detection (optional: works standalone in SDR OR with stock true_hdr.omwfx in HDR10!)
        std::unordered_set<uint64_t> trueHdrPipelines;
        std::unordered_map<uint64_t, GLint> trueHdrEmissiveToggleLoc;
        std::unordered_map<uint64_t, GLint> trueHdrSdrOutputLoc;
        std::unordered_map<uint64_t, GLint> emissiveUniformLoc;
        std::unordered_map<uint64_t, GLint> starUniformLoc;

        // Upscaler + FG state (from omw_dlss_fsr.omwfx)
        int renderW = 0;
        int renderH = 0;
        float jitterPxX = 0.0f;
        float jitterPxY = 0.0f;
        float jitterNdcX = 0.0f;
        float jitterNdcY = 0.0f;
        float mipLodBias = 0.0f;
        float exactMipLodBias = 0.0f;

        bool upscalerActiveThisFrame = false;
        bool nrOnlyActiveThisFrame = false;
        bool sawUpscalerShaderLastFrame = false;
        bool sawUpscalerShaderThisFrame = false;
        bool upMetaRanThisFrame = false;

        // Cached viewport & bound-FBO state to avoid per-draw glGetIntegerv calls.
        GLint appVpX = 0;
        GLint appVpY = 0;
        GLsizei appVpW = 0;
        GLsizei appVpH = 0;
        bool viewportCurrentlyScaled = false;
        bool needFullViewportRestore = false;
        bool boundFboIsMainScene = false;
        bool boundFboIsFirstPerson = false;
        bool boundFboIsPingPong = false;
        bool warnedTrueHdrOrder = false;
        uint64_t displayListSkipCount = 0;

        // First-person viewmodel depth capture (fixes world-camera MV bleed on hands/weapons)
        GLuint primaryDepthObj = 0;
        GLuint primaryColorRbo = 0;
        GLuint boundDrawFbo = 0;
        GLuint firstPersonFbo = 0;
        bool firstPersonDrewThisFrame = false;
        bool fpDepthCapturedThisFrame = false;
        GLuint fpDepthFbo = 0;
        GLuint fpDepthTex = 0;
        GLint  fpDepthFmt = 0;
        int    fpDepthW = 0;
        int    fpDepthH = 0;
        bool   fpDepthUnitDirty = false;
        GLint  fpDepthSavedTex = 0;

        omwfg::CameraMeta lastCam{};
        omwfg::UpscalerSettings activeUpSettings{};

        std::unordered_map<uint64_t, SceneUniforms> scenePrograms;
        std::unordered_map<uint64_t, GLint> luminancePrograms;
        std::unordered_map<uint64_t, PreUpPostUniforms> preUpPostPrograms;
        std::unordered_map<uint64_t, MvecUniforms> mvecPrograms;
        std::unordered_map<uint64_t, FpDepthUniforms> depthPrograms;
        std::unordered_set<uint64_t> specialPipelines; // Union of up* + trueHdr for O(1) 3D fast-path check
        std::unordered_set<uint64_t> upMetaPipelines;
        std::unordered_set<uint64_t> upColorPipelines;
        std::unordered_set<uint64_t> upDepthPipelines;
        std::unordered_set<uint64_t> upMvecPipelines;
        std::unordered_set<uint64_t> upOutputPipelines;

        std::unordered_map<GLuint, FboClassification> fboCache;
        std::unordered_set<GLuint> sceneColorTextures;
        std::unordered_set<GLuint> pingPongColorTextures;

        GLuint upMetaTex = 0;
        GLuint upColorTex = 0;
        GLuint upDepthTex = 0;
        GLuint upMvecTex = 0;
        int upMetaTexWidth = 20;
        GLuint upMetaPbo = 0;
        GLuint upMetaReadFbo = 0;
        bool upMetaPboPending = false;
        int upMetaPboCols = 20;

        // Scratch FBOs/textures to upscale OpenMW's bound Unit_Depth & Unit_Normals for downstream post-FX
        GLuint auxSrcFbo = 0;
        GLuint auxDstFbo = 0;
        GLuint auxDepthTex = 0;
        GLint  auxDepthFmt = 0;
        GLuint auxNormTex = 0;
        GLint  auxNormFmt = 0;
        int    auxW = 0;
        int    auxH = 0;

        Clock::time_point lastUpFrameTime = Clock::now();
        uint64_t statsUpscaled = 0;

        // Virtual scene + SDR thumbnail/screenshot copy + UI FBOs
        GLuint hdrSceneFbo = 0;
        GLuint hdrSceneTex = 0;
        GLuint sdrCopyTex = 0;
        GLuint sdrReadFbo = 0;
        GLuint uiOverlayFbo = 0;
        GLuint uiOverlayTex = 0;
        GLuint depthStencilRbo = 0;
        int fboW = 0;
        int fboH = 0;

        // ReShade runtime & offscreen RGBA16F .fx target (supports Lilium HDR Analysis & user ReShade shaders)
        reshade::api::effect_runtime* runtime = nullptr;
        reshade::api::resource reshadeEffectRes = { 0 };
        reshade::api::resource_view reshadeEffectRtv = { 0 };
        GLuint reshadeEffectFbo = 0;
        int reshadeEffectW = 0;
        int reshadeEffectH = 0;
        bool ranReshadeTechniqueThisFrame = false;
        bool reshadeHdrCspApplied = false;

        // Live FPS telemetry
        Clock::time_point lastStatsTime = Clock::now();
        uint64_t statsBaseFrames = 0;

        GLuint ActiveVirtualBackbuffer() const
        {
            if (!virtualFboActive || hdrSceneFbo == 0)
                return 0;
            return (uiOverlayActive && uiOverlayFbo != 0) ? uiOverlayFbo : hdrSceneFbo;
        }
    };

    AddonState g_state;
}

HMODULE g_selfModule = nullptr;

namespace
{
    struct InternalGuard
    {
        bool prev;
        InternalGuard() : prev(g_state.inInternalCall) { g_state.inInternalCall = true; }
        ~InternalGuard() { g_state.inInternalCall = prev; }
    };

    bool IsOpenMwProcess()
    {
        wchar_t exePath[MAX_PATH * 2]{};
        GetModuleFileNameW(nullptr, exePath, static_cast<DWORD>(std::size(exePath)));
        std::wstring name = std::filesystem::path(exePath).filename().wstring();
        for (auto& ch : name) ch = static_cast<wchar_t>(towlower(ch));
        return name == L"openmw.exe";
    }

    void EnsureGlProcsLoaded()
    {
        if (g_state.glLoaded) return;

        wchar_t sysDir[MAX_PATH]{};
        UINT len = GetSystemDirectoryW(sysDir, MAX_PATH);
        std::wstring glPath = (len > 0) ? (std::wstring(sysDir) + L"\\opengl32.dll") : L"opengl32.dll";
        HMODULE hGl = GetModuleHandleW(glPath.c_str());
        if (!hGl) hGl = LoadLibraryW(glPath.c_str());
        if (!hGl) return;

        auto& g = g_state.gl;
        auto loadSys = [&](auto& dst, const char* name) {
            dst = reinterpret_cast<std::remove_reference_t<decltype(dst)>>(GetProcAddress(hGl, name));
        };
        loadSys(g.glGenTextures, "glGenTextures");
        loadSys(g.glDeleteTextures, "glDeleteTextures");
        loadSys(g.glBindTexture, "glBindTexture");
        loadSys(g.glTexImage2D, "glTexImage2D");
        loadSys(g.glTexParameteri, "glTexParameteri");
        loadSys(g.glGetTexImage, "glGetTexImage");
        loadSys(g.glReadPixels, "glReadPixels");
        loadSys(g.glGetTexLevelParameteriv, "glGetTexLevelParameteriv");
        loadSys(g.glGetIntegerv, "glGetIntegerv");
        loadSys(g.glGetBooleanv, "glGetBooleanv");
        loadSys(g.glGetFloatv, "glGetFloatv");
        loadSys(g.glDrawBuffer, "glDrawBuffer");
        loadSys(g.glViewport, "glViewport");
        loadSys(g.glScissor, "glScissor");
        loadSys(g.glClearColor, "glClearColor");
        loadSys(g.glClear, "glClear");
        loadSys(g.glFinish, "glFinish");
        loadSys(g.glFlush, "glFlush");
        loadSys(g.glEnable, "glEnable");
        loadSys(g.glDisable, "glDisable");
        loadSys(g.glIsEnabled, "glIsEnabled");
        loadSys(g.glColorMask, "glColorMask");
        loadSys(g.glDrawArrays, "glDrawArrays");
        loadSys(g.glGetError, "glGetError");
        loadSys(g.glGetString, "glGetString");
        loadSys(g.wglGetProcAddress, "wglGetProcAddress");
        if (!g.wglGetProcAddress) return;

        auto loadExt = [&](auto& dst, const char* p, const char* fb = nullptr) {
            void* fn = reinterpret_cast<void*>(g.wglGetProcAddress(p));
            if (!fn && fb) fn = reinterpret_cast<void*>(g.wglGetProcAddress(fb));
            dst = reinterpret_cast<std::remove_reference_t<decltype(dst)>>(fn);
        };
        loadExt(g.glActiveTexture, "glActiveTexture", "glActiveTextureARB");
        loadExt(g.glGenFramebuffers, "glGenFramebuffers", "glGenFramebuffersEXT");
        loadExt(g.glDeleteFramebuffers, "glDeleteFramebuffers", "glDeleteFramebuffersEXT");
        loadExt(g.glBindFramebuffer, "glBindFramebuffer", "glBindFramebufferEXT");
        loadExt(g.glFramebufferTexture2D, "glFramebufferTexture2D", "glFramebufferTexture2DEXT");
        loadExt(g.glFramebufferRenderbuffer, "glFramebufferRenderbuffer", "glFramebufferRenderbufferEXT");
        loadExt(g.glCheckFramebufferStatus, "glCheckFramebufferStatus", "glCheckFramebufferStatusEXT");
        loadExt(g.glGetFramebufferAttachmentParameteriv, "glGetFramebufferAttachmentParameteriv", "glGetFramebufferAttachmentParameterivEXT");
        loadExt(g.glDrawBuffers, "glDrawBuffers", "glDrawBuffersARB");
        loadExt(g.glBlitFramebuffer, "glBlitFramebuffer", "glBlitFramebufferEXT");
        loadExt(g.glGenRenderbuffers, "glGenRenderbuffers", "glGenRenderbuffersEXT");
        loadExt(g.glDeleteRenderbuffers, "glDeleteRenderbuffers", "glDeleteRenderbuffersEXT");
        loadExt(g.glBindRenderbuffer, "glBindRenderbuffer", "glBindRenderbufferEXT");
        loadExt(g.glRenderbufferStorage, "glRenderbufferStorage", "glRenderbufferStorageEXT");
        loadExt(g.glGetRenderbufferParameteriv, "glGetRenderbufferParameteriv", "glGetRenderbufferParameterivEXT");
        loadExt(g.glBlendFuncSeparate, "glBlendFuncSeparate", "glBlendFuncSeparateEXT");
        loadExt(g.glGetUniformLocation, "glGetUniformLocation", "glGetUniformLocationARB");
        loadExt(g.glGetUniformiv, "glGetUniformiv", "glGetUniformivARB");
        loadExt(g.glUniform1i, "glUniform1i", "glUniform1iARB");
        loadExt(g.glUniform1f, "glUniform1f", "glUniform1fARB");
        loadExt(g.glUniform2f, "glUniform2f", "glUniform2fARB");
        loadExt(g.glGenBuffers, "glGenBuffers", "glGenBuffersARB");
        loadExt(g.glDeleteBuffers, "glDeleteBuffers", "glDeleteBuffersARB");
        loadExt(g.glBindBuffer, "glBindBuffer", "glBindBufferARB");
        loadExt(g.glBufferData, "glBufferData", "glBufferDataARB");
        loadExt(g.glMapBufferRange, "glMapBufferRange");
        loadExt(g.glUnmapBuffer, "glUnmapBuffer", "glUnmapBufferARB");

        loadExt(g.glGetUnsignedBytevEXT, "glGetUnsignedBytevEXT");
        loadExt(g.glCreateMemoryObjectsEXT, "glCreateMemoryObjectsEXT");
        loadExt(g.glDeleteMemoryObjectsEXT, "glDeleteMemoryObjectsEXT");
        loadExt(g.glImportMemoryWin32HandleEXT, "glImportMemoryWin32HandleEXT");
        loadExt(g.glTexStorageMem2DEXT, "glTexStorageMem2DEXT");
        loadExt(g.glMemoryObjectParameterivEXT, "glMemoryObjectParameterivEXT");

        loadExt(g.glGenSemaphoresEXT, "glGenSemaphoresEXT");
        loadExt(g.glDeleteSemaphoresEXT, "glDeleteSemaphoresEXT");
        loadExt(g.glImportSemaphoreWin32HandleEXT, "glImportSemaphoreWin32HandleEXT");
        loadExt(g.glSemaphoreParameterui64vEXT, "glSemaphoreParameterui64vEXT");
        loadExt(g.glSignalSemaphoreEXT, "glSignalSemaphoreEXT");
        loadExt(g.glWaitSemaphoreEXT, "glWaitSemaphoreEXT");

        g_state.glLoaded = true;
    }

    void DestroyAuxUpscaleFbos()
    {
        if (!g_state.glLoaded) return;
        InternalGuard guard;
        auto& g = g_state.gl;
        if (g_state.auxSrcFbo) { g.glDeleteFramebuffers(1, &g_state.auxSrcFbo); g_state.auxSrcFbo = 0; }
        if (g_state.auxDstFbo) { g.glDeleteFramebuffers(1, &g_state.auxDstFbo); g_state.auxDstFbo = 0; }
        if (g_state.auxDepthTex) { g.glDeleteTextures(1, &g_state.auxDepthTex); g_state.auxDepthTex = 0; }
        if (g_state.auxNormTex) { g.glDeleteTextures(1, &g_state.auxNormTex); g_state.auxNormTex = 0; }
        if (g_state.fpDepthFbo) { g.glDeleteFramebuffers(1, &g_state.fpDepthFbo); g_state.fpDepthFbo = 0; }
        if (g_state.fpDepthTex) { g.glDeleteTextures(1, &g_state.fpDepthTex); g_state.fpDepthTex = 0; }
        if (g_state.upMetaPbo && g.glDeleteBuffers) { g.glDeleteBuffers(1, &g_state.upMetaPbo); g_state.upMetaPbo = 0; }
        if (g_state.upMetaReadFbo) { g.glDeleteFramebuffers(1, &g_state.upMetaReadFbo); g_state.upMetaReadFbo = 0; }
        g_state.upMetaPboPending = false;
        g_state.auxDepthFmt = 0;
        g_state.auxNormFmt = 0;
        g_state.auxW = 0;
        g_state.auxH = 0;
        g_state.fpDepthFmt = 0;
        g_state.fpDepthW = 0;
        g_state.fpDepthH = 0;
    }

    void CaptureFirstPersonDepth()
    {
        g_state.fpDepthCapturedThisFrame = false;
        if (!g_state.firstPersonDrewThisFrame || !g_state.firstPersonFbo ||
            !g_state.glLoaded || !g_state.gl.glBlitFramebuffer ||
            !g_state.gl.glGetFramebufferAttachmentParameteriv ||
            g_state.width <= 0 || g_state.height <= 0)
            return;

        InternalGuard guard;
        auto& g = g_state.gl;
        GLint prevRead = 0, prevDraw = 0, prevTex = 0, prevRb = 0;
        GLboolean prevScissor = g.glIsEnabled(GL_SCISSOR_TEST);
        g.glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &prevRead);
        g.glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &prevDraw);
        g.glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);
        if (g.glBindRenderbuffer) g.glGetIntegerv(GL_RENDERBUFFER_BINDING, &prevRb);
        if (prevScissor) g.glDisable(GL_SCISSOR_TEST);

        g.glBindFramebuffer(GL_READ_FRAMEBUFFER, g_state.firstPersonFbo);
        GLint objType = GL_NONE, objName = 0, depthFmt = 0;
        g.glGetFramebufferAttachmentParameteriv(GL_READ_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &objType);
        if (objType == GL_NONE)
            g.glGetFramebufferAttachmentParameteriv(GL_READ_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &objType);
        if (objType == GL_RENDERBUFFER || objType == GL_TEXTURE)
        {
            g.glGetFramebufferAttachmentParameteriv(GL_READ_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &objName);
            if (objName == 0)
                g.glGetFramebufferAttachmentParameteriv(GL_READ_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &objName);
            if (objType == GL_RENDERBUFFER && objName > 0 && g.glBindRenderbuffer && g.glGetRenderbufferParameteriv)
            {
                g.glBindRenderbuffer(GL_RENDERBUFFER, static_cast<GLuint>(objName));
                g.glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_INTERNAL_FMT, &depthFmt);
                g.glBindRenderbuffer(GL_RENDERBUFFER, static_cast<GLuint>(prevRb));
            }
            else if (objType == GL_TEXTURE && objName > 0 && g.glGetTexLevelParameteriv)
            {
                if (g.glGetError) while (g.glGetError() != GL_NO_ERROR) {}
                g.glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(objName));
                g.glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_INTERNAL_FORMAT, &depthFmt);
                g.glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex));
                if (depthFmt == 0)
                {
                    if (g.glGetError) while (g.glGetError() != GL_NO_ERROR) {}
                    GLint prevTexMs = 0;
                    g.glGetIntegerv(GL_TEXTURE_BINDING_2D_MULTISAMPLE, &prevTexMs);
                    g.glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, static_cast<GLuint>(objName));
                    g.glGetTexLevelParameteriv(GL_TEXTURE_2D_MULTISAMPLE, 0, GL_TEXTURE_INTERNAL_FORMAT, &depthFmt);
                    g.glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, static_cast<GLuint>(prevTexMs));
                    if (g.glGetError) while (g.glGetError() != GL_NO_ERROR) {}
                }
            }
        }

        if (depthFmt != 0)
        {
            const int dw = g_state.width;
            const int dh = g_state.height;
            if (!g_state.fpDepthTex || g_state.fpDepthFmt != depthFmt || g_state.fpDepthW != dw || g_state.fpDepthH != dh)
            {
                if (g_state.fpDepthTex) { g.glDeleteTextures(1, &g_state.fpDepthTex); g_state.fpDepthTex = 0; }
                if (!g_state.fpDepthFbo) g.glGenFramebuffers(1, &g_state.fpDepthFbo);
                g.glGenTextures(1, &g_state.fpDepthTex);
                g.glBindTexture(GL_TEXTURE_2D, g_state.fpDepthTex);

                GLenum srcFmt = GL_DEPTH_COMPONENT;
                GLenum srcType = GL_FLOAT;
                if (depthFmt == GL_DEPTH24_STENCIL8) { srcFmt = GL_DEPTH_STENCIL; srcType = GL_UNSIGNED_INT_24_8; }
                else if (depthFmt == GL_DEPTH32F_STENCIL8) { srcFmt = GL_DEPTH_STENCIL; srcType = GL_FLOAT_32_UNSIGNED_INT_24_8_REV; }

                g.glTexImage2D(GL_TEXTURE_2D, 0, depthFmt, dw, dh, 0, srcFmt, srcType, nullptr);
                g.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                g.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                g.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S_ENUM, GL_CLAMP_TO_EDGE_ENUM);
                g.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T_ENUM, GL_CLAMP_TO_EDGE_ENUM);
                g.glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex));

                const GLenum att = (depthFmt == GL_DEPTH24_STENCIL8 || depthFmt == GL_DEPTH32F_STENCIL8)
                    ? GL_DEPTH_STENCIL_ATTACHMENT : GL_DEPTH_ATTACHMENT;
                g.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, g_state.fpDepthFbo);
                if (g.glDrawBuffer) g.glDrawBuffer(GL_NONE);
                g.glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
                g.glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, att, GL_TEXTURE_2D, g_state.fpDepthTex, 0);
                g_state.fpDepthFmt = depthFmt;
                g_state.fpDepthW = dw;
                g_state.fpDepthH = dh;
            }
            else
            {
                g.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, g_state.fpDepthFbo);
            }

            if (g.glCheckFramebufferStatus(GL_READ_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE &&
                g.glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE)
            {
                const int cw = g_state.upscalerActiveThisFrame ? g_state.renderW : dw;
                const int ch = g_state.upscalerActiveThisFrame ? g_state.renderH : dh;
                g.glBlitFramebuffer(0, 0, cw, ch, 0, 0, cw, ch, GL_DEPTH_BUFFER_BIT, GL_NEAREST);
                g_state.fpDepthCapturedThisFrame = true;
            }
        }

        g.glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(prevRead));
        g.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(prevDraw));
        if (prevScissor) g.glEnable(GL_SCISSOR_TEST);
    }

    void RestoreFpDepthUnitIfBound()
    {
        if (!g_state.fpDepthUnitDirty || !g_state.glLoaded || !g_state.gl.glActiveTexture)
            return;
        InternalGuard guard;
        auto& g = g_state.gl;
        GLint prevActive = GL_TEXTURE0;
        g.glGetIntegerv(GL_ACTIVE_TEXTURE, &prevActive);
        g.glActiveTexture(static_cast<GLenum>(GL_TEXTURE0 + kFpDepthTexUnit));
        g.glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(g_state.fpDepthSavedTex));
        g.glActiveTexture(static_cast<GLenum>(prevActive));
        g_state.fpDepthUnitDirty = false;
        g_state.fpDepthSavedTex = 0;
    }

    void BindFpDepthUniforms(GLint samplerLoc, GLint hasLoc)
    {
        if (!g_state.glLoaded) return;
        auto& g = g_state.gl;
        const bool avail = g_state.fpDepthCapturedThisFrame && g_state.fpDepthTex != 0 &&
                           samplerLoc >= 0 && g.glActiveTexture && g.glUniform1i;
        if (avail)
        {
            InternalGuard guard;
            GLint prevActive = GL_TEXTURE0;
            g.glGetIntegerv(GL_ACTIVE_TEXTURE, &prevActive);
            g.glActiveTexture(static_cast<GLenum>(GL_TEXTURE0 + kFpDepthTexUnit));
            if (!g_state.fpDepthUnitDirty)
            {
                g.glGetIntegerv(GL_TEXTURE_BINDING_2D, &g_state.fpDepthSavedTex);
                g_state.fpDepthUnitDirty = true;
            }
            g.glBindTexture(GL_TEXTURE_2D, g_state.fpDepthTex);
            g.glActiveTexture(static_cast<GLenum>(prevActive));
            g.glUniform1i(samplerLoc, kFpDepthTexUnit);
        }
        else if (samplerLoc >= 0 && g.glUniform1i)
        {
            g.glUniform1i(samplerLoc, 0);
        }
        if (hasLoc >= 0 && g.glUniform1f)
            g.glUniform1f(hasLoc, avail ? 1.0f : 0.0f);
    }

    // Upscales OpenMW's bound post-processing opaque depth (Unit_Depth = 2) and normals (Unit_Normals = 4)
    // from [0..renderW, 0..renderH] to full [0..width, 0..height] right after ExecuteUpscale(),
    // so downstream depth/normal shaders (bloomlinear, debug, hdr_sky, HBAO, godrays, VAIO, wetworld) align 1:1.
    void UpscalePostProcessAuxBuffers()
    {
        if (!g_state.glLoaded || !g_state.gl.glActiveTexture || !g_state.gl.glBlitFramebuffer ||
            !g_state.gl.glGetTexLevelParameteriv || g_state.width <= 0 || g_state.height <= 0 ||
            (g_state.renderW >= g_state.width && g_state.renderH >= g_state.height))
            return;

        InternalGuard guard;
        auto& g = g_state.gl;

        GLint prevActiveTex = GL_TEXTURE0;
        GLint prevReadFbo = 0, prevDrawFbo = 0;
        GLboolean prevScissor = g.glIsEnabled(GL_SCISSOR_TEST);
        g.glGetIntegerv(GL_ACTIVE_TEXTURE, &prevActiveTex);
        g.glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &prevReadFbo);
        g.glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &prevDrawFbo);
        if (prevScissor) g.glDisable(GL_SCISSOR_TEST);

        if (g_state.auxW != g_state.width || g_state.auxH != g_state.height)
            DestroyAuxUpscaleFbos();

        if (!g_state.auxSrcFbo) g.glGenFramebuffers(1, &g_state.auxSrcFbo);
        if (!g_state.auxDstFbo) g.glGenFramebuffers(1, &g_state.auxDstFbo);
        g_state.auxW = g_state.width;
        g_state.auxH = g_state.height;

        const int rw = g_state.renderW;
        const int rh = g_state.renderH;
        const int dw = g_state.width;
        const int dh = g_state.height;

        auto upscaleBoundUnit = [&](GLenum unit, bool isDepth, GLuint& scratchTex, GLint& scratchFmt) {
            g.glActiveTexture(unit);
            GLint texId = 0;
            g.glGetIntegerv(GL_TEXTURE_BINDING_2D, &texId);
            if (texId <= 0) return;

            GLint tw = 0, th = 0, tfmt = 0;
            g.glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &tw);
            g.glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &th);
            g.glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_INTERNAL_FORMAT, &tfmt);
            if (tw != dw || th != dh || tfmt == 0) return;

            if (!scratchTex || scratchFmt != tfmt)
            {
                if (scratchTex) g.glDeleteTextures(1, &scratchTex);
                g.glGenTextures(1, &scratchTex);
                g.glBindTexture(GL_TEXTURE_2D, scratchTex);
                GLenum srcFmt = GL_RGBA;
                GLenum srcType = GL_UNSIGNED_BYTE;
                if (isDepth)
                {
                    if (tfmt == GL_DEPTH24_STENCIL8) { srcFmt = GL_DEPTH_STENCIL; srcType = GL_UNSIGNED_INT_24_8; }
                    else if (tfmt == GL_DEPTH32F_STENCIL8) { srcFmt = GL_DEPTH_STENCIL; srcType = GL_FLOAT_32_UNSIGNED_INT_24_8_REV; }
                    else { srcFmt = GL_DEPTH_COMPONENT; srcType = GL_FLOAT; }
                }
                else if (tfmt == GL_RGBA16F || tfmt == GL_RGB16F || tfmt == GL_RG16F)
                {
                    srcFmt = GL_RGBA;
                    srcType = GL_HALF_FLOAT;
                }
                g.glTexImage2D(GL_TEXTURE_2D, 0, tfmt, dw, dh, 0, srcFmt, srcType, nullptr);
                g.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                g.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                g.glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(texId));
                scratchFmt = tfmt;
            }

            const GLenum att = isDepth
                ? ((tfmt == GL_DEPTH24_STENCIL8 || tfmt == GL_DEPTH32F_STENCIL8) ? GL_DEPTH_STENCIL_ATTACHMENT : GL_DEPTH_ATTACHMENT)
                : GL_COLOR_ATTACHMENT0;
            const GLbitfield mask = isDepth ? GL_DEPTH_BUFFER_BIT : GL_COLOR_BUFFER_BIT;

            g.glBindFramebuffer(GL_READ_FRAMEBUFFER, g_state.auxSrcFbo);
            g.glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
            g.glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
            g.glFramebufferTexture2D(GL_READ_FRAMEBUFFER, att, GL_TEXTURE_2D, static_cast<GLuint>(texId), 0);

            g.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, g_state.auxDstFbo);
            g.glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
            g.glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
            g.glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, att, GL_TEXTURE_2D, scratchTex, 0);

            if (g.glCheckFramebufferStatus(GL_READ_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE &&
                g.glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE)
            {
                g.glBlitFramebuffer(0, 0, rw, rh, 0, 0, dw, dh, mask, GL_NEAREST);
                g.glBindFramebuffer(GL_READ_FRAMEBUFFER, g_state.auxDstFbo);
                g.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, g_state.auxSrcFbo);
                g.glBlitFramebuffer(0, 0, dw, dh, 0, 0, dw, dh, mask, GL_NEAREST);
            }
        };

        // PostProcessor::Unit_Depth = 2, PostProcessor::Unit_Normals = 4
        upscaleBoundUnit(GL_TEXTURE0 + 2, true,  g_state.auxDepthTex, g_state.auxDepthFmt);
        upscaleBoundUnit(GL_TEXTURE0 + 4, false, g_state.auxNormTex,  g_state.auxNormFmt);

        g.glActiveTexture(static_cast<GLenum>(prevActiveTex));
        g.glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(prevReadFbo));
        g.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(prevDrawFbo));
        if (prevScissor) g.glEnable(GL_SCISSOR_TEST);
    }

    void DestroyVirtualFbos()
    {
        DestroyAuxUpscaleFbos();
        InternalGuard guard;
        auto& g = g_state.gl;
        if (!g_state.glLoaded) return;
        if (g_state.sdrReadFbo) { g.glDeleteFramebuffers(1, &g_state.sdrReadFbo); g_state.sdrReadFbo = 0; }
        if (g_state.sdrCopyTex) { g.glDeleteTextures(1, &g_state.sdrCopyTex); g_state.sdrCopyTex = 0; }
        if (g_state.hdrSceneFbo) { g.glDeleteFramebuffers(1, &g_state.hdrSceneFbo); g_state.hdrSceneFbo = 0; }
        if (g_state.hdrSceneTex) { g.glDeleteTextures(1, &g_state.hdrSceneTex); g_state.hdrSceneTex = 0; }
        if (g_state.uiOverlayFbo) { g.glDeleteFramebuffers(1, &g_state.uiOverlayFbo); g_state.uiOverlayFbo = 0; }
        if (g_state.uiOverlayTex) { g.glDeleteTextures(1, &g_state.uiOverlayTex); g_state.uiOverlayTex = 0; }
        if (g_state.depthStencilRbo) { g.glDeleteRenderbuffers(1, &g_state.depthStencilRbo); g_state.depthStencilRbo = 0; }
        g_state.fboW = 0;
        g_state.fboH = 0;
    }

    bool EnsureVirtualFbos(int w, int h)
    {
        if (!g_state.glLoaded || w <= 0 || h <= 0) return false;
        if (g_state.hdrSceneFbo && g_state.uiOverlayFbo && g_state.fboW == w && g_state.fboH == h)
            return true;

        DestroyVirtualFbos();
        InternalGuard guard;
        auto& g = g_state.gl;
        GLint prevDraw = 0, prevTex = 0;
        g.glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &prevDraw);
        g.glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);

        g.glGenRenderbuffers(1, &g_state.depthStencilRbo);
        g.glBindRenderbuffer(GL_RENDERBUFFER, g_state.depthStencilRbo);
        g.glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, w, h);

        g.glGenTextures(1, &g_state.hdrSceneTex);
        g.glBindTexture(GL_TEXTURE_2D, g_state.hdrSceneTex);
        g.glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, w, h, 0, GL_RGBA, GL_HALF_FLOAT, nullptr);
        g.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        g.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);

        g.glGenTextures(1, &g_state.sdrCopyTex);
        g.glBindTexture(GL_TEXTURE_2D, g_state.sdrCopyTex);
        g.glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        g.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        g.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);

        g.glGenFramebuffers(1, &g_state.hdrSceneFbo);
        g.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, g_state.hdrSceneFbo);
        g.glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_state.hdrSceneTex, 0);
        g.glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, g_state.sdrCopyTex, 0);
        g.glFramebufferRenderbuffer(GL_DRAW_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, g_state.depthStencilRbo);
        if (g.glDrawBuffers)
        {
            const GLenum att0 = GL_COLOR_ATTACHMENT0;
            g.glDrawBuffers(1, &att0);
        }
        bool okScene = (g.glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);

        g.glGenFramebuffers(1, &g_state.sdrReadFbo);
        g.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, g_state.sdrReadFbo);
        g.glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_state.sdrCopyTex, 0);
        bool okSdr = (g.glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);

        g.glGenTextures(1, &g_state.uiOverlayTex);
        g.glBindTexture(GL_TEXTURE_2D, g_state.uiOverlayTex);
        g.glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        g.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        g.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        g.glGenFramebuffers(1, &g_state.uiOverlayFbo);
        g.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, g_state.uiOverlayFbo);
        g.glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_state.uiOverlayTex, 0);
        g.glFramebufferRenderbuffer(GL_DRAW_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, g_state.depthStencilRbo);
        bool okUi = (g.glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);

        g.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(prevDraw));
        g.glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex));

        if (!okScene || !okUi || !okSdr)
        {
            DestroyVirtualFbos();
            return false;
        }
        g_state.fboW = w;
        g_state.fboH = h;
        g_state.virtualFboNeedsRender = true;
        return true;
    }

    void ClearUiOverlay()
    {
        if (!g_state.uiOverlayFbo || !g_state.glLoaded) return;
        InternalGuard guard;
        auto& g = g_state.gl;
        GLint prevDraw = 0;
        GLboolean prevScissor = g.glIsEnabled(GL_SCISSOR_TEST);
        g.glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &prevDraw);
        if (prevScissor) g.glDisable(GL_SCISSOR_TEST);
        g.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, g_state.uiOverlayFbo);
        g.glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        g.glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
        g.glClear(GL_COLOR_BUFFER_BIT);
        g.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(prevDraw));
        if (prevScissor) g.glEnable(GL_SCISSOR_TEST);
    }

    void SwitchToUiOverlayFbo()
    {
        if (g_state.uiOverlayActive || !g_state.uiOverlayFbo || !g_state.virtualFboActive || !g_state.glLoaded)
            return;
        g_state.uiOverlayActive = true;
        if (g_state.logicalBackbufferBound)
        {
            InternalGuard guard;
            g_state.gl.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, g_state.uiOverlayFbo);
        }
    }

    bool IsCompilingDisplayList()
    {
        if (!g_state.glLoaded || !g_state.gl.glGetIntegerv) return false;
        GLint listIdx = 0;
        g_state.gl.glGetIntegerv(GL_LIST_INDEX, &listIdx);
        return listIdx != 0;
    }

    const FboClassification& ClassifyBoundDrawFbo(GLuint fbo)
    {
        static const FboClassification kNotMain{};
        if (fbo == 0 || fbo == g_state.hdrSceneFbo || fbo == g_state.uiOverlayFbo || fbo == g_state.sdrReadFbo ||
            fbo == g_state.auxSrcFbo || fbo == g_state.auxDstFbo || fbo == g_state.fpDepthFbo ||
            !g_state.glLoaded || !g_state.gl.glGetFramebufferAttachmentParameteriv)
            return kNotMain;

        if (auto it = g_state.fboCache.find(fbo); it != g_state.fboCache.end())
            return it->second;

        InternalGuard guard;
        auto& g = g_state.gl;
        FboClassification c{};

        GLint objType = GL_NONE;
        GLint objName = 0;
        g.glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &objType);
        if (objType == GL_NONE)
            g.glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &objType);

        GLint depthInternalFmt = 0;
        if (objType == GL_TEXTURE || objType == GL_RENDERBUFFER)
        {
            g.glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &objName);
            if (objName == 0)
                g.glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &objName);

            if (objType == GL_TEXTURE && objName > 0 && g.glGetTexLevelParameteriv)
            {
                GLint prevTex2D = 0;
                g.glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex2D);
                g.glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(objName));
                g.glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &c.depthW);
                g.glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &c.depthH);
                g.glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_INTERNAL_FORMAT, &depthInternalFmt);
                g.glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex2D));
                c.samples = 1;

                if (c.depthW <= 0 || c.depthH <= 0)
                {
                    if (g.glGetError) while (g.glGetError() != GL_NO_ERROR) {}
                    GLint prevTexMs = 0;
                    g.glGetIntegerv(GL_TEXTURE_BINDING_2D_MULTISAMPLE, &prevTexMs);
                    g.glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, static_cast<GLuint>(objName));
                    g.glGetTexLevelParameteriv(GL_TEXTURE_2D_MULTISAMPLE, 0, GL_TEXTURE_WIDTH, &c.depthW);
                    g.glGetTexLevelParameteriv(GL_TEXTURE_2D_MULTISAMPLE, 0, GL_TEXTURE_HEIGHT, &c.depthH);
                    g.glGetTexLevelParameteriv(GL_TEXTURE_2D_MULTISAMPLE, 0, GL_TEXTURE_SAMPLES, &c.samples);
                    g.glGetTexLevelParameteriv(GL_TEXTURE_2D_MULTISAMPLE, 0, GL_TEXTURE_INTERNAL_FORMAT, &depthInternalFmt);
                    g.glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, static_cast<GLuint>(prevTexMs));
                    if (g.glGetError) while (g.glGetError() != GL_NO_ERROR) {}
                }
            }
            else if (objType == GL_RENDERBUFFER && objName > 0 && g.glBindRenderbuffer && g.glGetRenderbufferParameteriv)
            {
                GLint prevRb = 0;
                g.glGetIntegerv(GL_RENDERBUFFER_BINDING, &prevRb);
                g.glBindRenderbuffer(GL_RENDERBUFFER, static_cast<GLuint>(objName));
                g.glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_WIDTH, &c.depthW);
                g.glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_HEIGHT, &c.depthH);
                g.glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_SAMPLES, &c.samples);
                g.glBindRenderbuffer(GL_RENDERBUFFER, static_cast<GLuint>(prevRb));
            }
        }

        GLint colorType = GL_NONE;
        GLint colorObj = 0;
        g.glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &colorType);
        if (colorType == GL_TEXTURE || colorType == GL_RENDERBUFFER)
            g.glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &colorObj);

        // Do not cache an FBO bound before OSG attaches its color/depth targets (e.g., right after F2
        // marks post-processor FBOs dirty), or it will be misclassified as !isMainScene for the whole frame.
        if (objType == GL_NONE && colorType == GL_NONE)
            return c;

        // Exclude display-sized SkyRTT (OpenMW hardcodes GL_DEPTH24_STENCIL8 on SkyRTT while main reverse-Z uses float32 depth).
        const bool isDisplaySizedSkyRtt = (g_state.lastCam.valid && g_state.lastCam.depthInverted &&
                                           objType == GL_TEXTURE && depthInternalFmt == GL_DEPTH24_STENCIL8);
        const bool isFirstPerson = (!isDisplaySizedSkyRtt &&
                                    g_state.width > 0 &&
                                    c.depthW == g_state.width &&
                                    c.depthH == g_state.height &&
                                    colorObj > 0 &&
                                    ((c.samples <= 1 && objType == GL_RENDERBUFFER && colorType == GL_TEXTURE &&
                                      g_state.sceneColorTextures.count(static_cast<GLuint>(colorObj)) > 0) ||
                                     (c.samples > 1 && colorType == GL_RENDERBUFFER &&
                                      static_cast<GLuint>(colorObj) == g_state.primaryColorRbo &&
                                      objName > 0 && g_state.primaryDepthObj != 0 &&
                                      static_cast<GLuint>(objName) != g_state.primaryDepthObj)));
        const bool isPrimaryOrDepth = (!isFirstPerson &&
                                       !isDisplaySizedSkyRtt &&
                                       g_state.width > 0 &&
                                       c.depthW == g_state.width &&
                                       c.depthH == g_state.height &&
                                       (objType == GL_TEXTURE || c.samples > 1));
        if (isPrimaryOrDepth)
        {
            if (colorType == GL_TEXTURE && colorObj > 0)
            {
                g_state.sceneColorTextures.insert(static_cast<GLuint>(colorObj));
                g_state.pingPongColorTextures.insert(static_cast<GLuint>(colorObj));
            }
            else if (colorType == GL_RENDERBUFFER && colorObj > 0 && g_state.primaryColorRbo == 0)
            {
                g_state.primaryColorRbo = static_cast<GLuint>(colorObj);
            }
            if (objName > 0 && g_state.primaryDepthObj == 0)
                g_state.primaryDepthObj = static_cast<GLuint>(objName);
        }

        c.isMainScene = isPrimaryOrDepth || isFirstPerson;
        c.isFirstPerson = isFirstPerson;
        c.isPingPong = (!c.isMainScene && objType == GL_NONE && colorType == GL_TEXTURE && colorObj > 0 &&
                        g_state.pingPongColorTextures.count(static_cast<GLuint>(colorObj)) > 0);
        auto [ins, _] = g_state.fboCache.emplace(fbo, c);
        return ins->second;
    }

    bool RefreshBoundFboIsMainScene()
    {
        if (g_state.sawUpscalerShaderThisFrame || !g_state.glLoaded)
        {
            g_state.boundFboIsMainScene = false;
            g_state.boundFboIsFirstPerson = false;
            g_state.boundFboIsPingPong = false;
            g_state.boundDrawFbo = 0;
            return false;
        }
        GLint drawFbo = 0;
        g_state.gl.glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &drawFbo);
        g_state.boundDrawFbo = static_cast<GLuint>(drawFbo);
        const FboClassification cls = ClassifyBoundDrawFbo(g_state.boundDrawFbo);
        g_state.boundFboIsMainScene = cls.isMainScene;
        g_state.boundFboIsFirstPerson = cls.isFirstPerson;
        g_state.boundFboIsPingPong  = cls.isPingPong;
        return g_state.boundFboIsMainScene;
    }

    bool WantPreUpPostScaledViewport(uint64_t pipelineHandle)
    {
        return g_state.upscalerActiveThisFrame &&
               !g_state.sawUpscalerShaderThisFrame &&
               g_state.boundFboIsPingPong &&
               g_state.specialPipelines.count(pipelineHandle) == 0 &&
               g_state.scenePrograms.count(pipelineHandle) == 0 &&
               g_state.luminancePrograms.count(pipelineHandle) == 0;
    }

    void RecordBoundPingPongUnits()
    {
        if (g_state.pingPongColorTextures.size() >= 8) return;
        if (!g_state.glLoaded || !g_state.gl.glActiveTexture || !g_state.gl.glGetIntegerv ||
            g_state.width <= 0 || g_state.height <= 0) return;
        InternalGuard guard;
        auto& g = g_state.gl;
        GLint prevActive = GL_TEXTURE0;
        g.glGetIntegerv(GL_ACTIVE_TEXTURE, &prevActive);
        bool added = false;
        for (int u = 0; u < 2; ++u)
        {
            const GLenum unit = static_cast<GLenum>(GL_TEXTURE0 + u);
            g.glActiveTexture(unit);
            GLint texId = 0;
            g.glGetIntegerv(GL_TEXTURE_BINDING_2D, &texId);
            if (texId > 0)
            {
                bool sizeOk = true;
                if (g.glGetTexLevelParameteriv)
                {
                    GLint tw = 0, th = 0;
                    g.glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &tw);
                    g.glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &th);
                    sizeOk = (tw == g_state.width && th == g_state.height);
                }
                if (sizeOk && g_state.pingPongColorTextures.insert(static_cast<GLuint>(texId)).second)
                    added = true;
            }
        }
        g.glActiveTexture(static_cast<GLenum>(prevActive));
        if (added)
        {
            g_state.fboCache.clear();
            RefreshBoundFboIsMainScene();
        }
    }

    void ApplyScaledViewport(int w, int h)
    {
        if (!g_state.glLoaded || !g_state.gl.glViewport || IsCompilingDisplayList()) return;
        InternalGuard guard;
        g_state.gl.glViewport(0, 0, w, h);
        g_state.viewportCurrentlyScaled = true;
    }

    void RestoreAppViewportIfScaled()
    {
        if (!g_state.viewportCurrentlyScaled || !g_state.glLoaded || !g_state.gl.glViewport || IsCompilingDisplayList()) return;
        InternalGuard guard;
        const GLsizei w = (g_state.appVpW > 0) ? g_state.appVpW : g_state.width;
        const GLsizei h = (g_state.appVpH > 0) ? g_state.appVpH : g_state.height;
        g_state.gl.glViewport(g_state.appVpX, g_state.appVpY, w, h);
        g_state.viewportCurrentlyScaled = false;
    }

    void UploadSceneUniforms(uint64_t pipelineHandle, bool scaled)
    {
        if (!pipelineHandle || !g_state.glLoaded || IsCompilingDisplayList()) return;
        auto it = g_state.scenePrograms.find(pipelineHandle);
        if (it == g_state.scenePrograms.end()) return;

        const GLuint targetProg = static_cast<GLuint>(pipelineHandle & 0xFFFFFFFFu);
        GLint curProg = 0;
        g_state.gl.glGetIntegerv(GL_CURRENT_PROGRAM, &curProg);
        if (static_cast<GLuint>(curProg) != targetProg) return;

        if (it->second.sceneUvScaleLoc >= 0 && g_state.gl.glUniform2f)
        {
            const bool active = g_state.upscalerActiveThisFrame && g_state.width > 0 && g_state.height > 0;
            g_state.gl.glUniform2f(
                it->second.sceneUvScaleLoc,
                active ? (static_cast<float>(g_state.renderW) / static_cast<float>(g_state.width)) : 1.0f,
                active ? (static_cast<float>(g_state.renderH) / static_cast<float>(g_state.height)) : 1.0f);
        }
        if (scaled)
        {
            if (it->second.jitterLoc >= 0 && g_state.gl.glUniform2f)
                g_state.gl.glUniform2f(it->second.jitterLoc, g_state.jitterNdcX, g_state.jitterNdcY);
            if (it->second.uvScaleLoc >= 0 && g_state.gl.glUniform2f)
                g_state.gl.glUniform2f(
                    it->second.uvScaleLoc,
                    static_cast<float>(g_state.renderW) / static_cast<float>(g_state.width),
                    static_cast<float>(g_state.renderH) / static_cast<float>(g_state.height));
            if (it->second.mipBiasLoc >= 0 && g_state.gl.glUniform1f)
                g_state.gl.glUniform1f(it->second.mipBiasLoc, g_state.mipLodBias);
            if (it->second.exactMipBiasLoc >= 0 && g_state.gl.glUniform1f)
                g_state.gl.glUniform1f(it->second.exactMipBiasLoc, g_state.exactMipLodBias);
        }
        else
        {
            if (it->second.jitterLoc >= 0 && g_state.gl.glUniform2f)
                g_state.gl.glUniform2f(it->second.jitterLoc, 0.0f, 0.0f);
            if (it->second.uvScaleLoc >= 0 && g_state.gl.glUniform2f)
                g_state.gl.glUniform2f(it->second.uvScaleLoc, 1.0f, 1.0f);
            if (it->second.mipBiasLoc >= 0 && g_state.gl.glUniform1f)
                g_state.gl.glUniform1f(it->second.mipBiasLoc, 0.0f);
            if (it->second.exactMipBiasLoc >= 0 && g_state.gl.glUniform1f)
                g_state.gl.glUniform1f(it->second.exactMipBiasLoc, 0.0f);
        }
    }

    void KickMetaPboReadback()
    {
        if (!g_state.glLoaded || !g_state.upMetaTex) return;
        auto& g = g_state.gl;
        if (!g.glGenBuffers || !g.glBindBuffer || !g.glBufferData || !g.glMapBufferRange || !g.glUnmapBuffer ||
            !g.glReadPixels || !g.glGenFramebuffers || !g.glBindFramebuffer || !g.glFramebufferTexture2D)
            return;

        InternalGuard guard;
        const int cols = (g_state.upMetaTexWidth >= 20) ? 20 : 16;
        GLint prevPbo = 0, prevRead = 0;
        g.glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &prevPbo);
        g.glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &prevRead);

        if (!g_state.upMetaPbo)
        {
            g.glGenBuffers(1, &g_state.upMetaPbo);
            g.glBindBuffer(GL_PIXEL_PACK_BUFFER, g_state.upMetaPbo);
            g.glBufferData(GL_PIXEL_PACK_BUFFER, 20 * 4 * sizeof(float), nullptr, GL_STREAM_READ);
        }
        else
        {
            g.glBindBuffer(GL_PIXEL_PACK_BUFFER, g_state.upMetaPbo);
        }
        if (!g_state.upMetaReadFbo)
            g.glGenFramebuffers(1, &g_state.upMetaReadFbo);

        g.glBindFramebuffer(GL_READ_FRAMEBUFFER, g_state.upMetaReadFbo);
        g.glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_state.upMetaTex, 0);
        g.glReadPixels(0, 0, cols, 1, GL_RGBA, GL_FLOAT, nullptr);
        g.glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(prevRead));
        g.glBindBuffer(GL_PIXEL_PACK_BUFFER, static_cast<GLuint>(prevPbo));

        g_state.upMetaPboPending = true;
        g_state.upMetaPboCols = cols;
    }

    UnifiedMetaData ReadUnifiedMeta()
    {
        UnifiedMetaData out{};
        out.cam = g_state.lastCam;
        out.up = g_state.activeUpSettings;
        if (!g_state.upMetaTex || !g_state.glLoaded || !g_state.gl.glGetTexImage)
            return out;

        InternalGuard guard;
        auto& g = g_state.gl;
        // Read current-frame 20x1 camera metadata (320 bytes). Prefer the async PBO DMA kicked off
        // immediately after up_meta (overlaps with up_color/up_depth/up_mvec with zero pipeline stall).
        int cols = (g_state.upMetaTexWidth >= 20) ? 20 : 16;
        float buf[20 * 4]{};

        bool readFromPbo = false;
        if (g_state.upMetaPboPending && g_state.upMetaPbo && g.glBindBuffer && g.glMapBufferRange && g.glUnmapBuffer)
        {
            cols = g_state.upMetaPboCols;
            GLint prevPbo = 0;
            g.glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &prevPbo);
            g.glBindBuffer(GL_PIXEL_PACK_BUFFER, g_state.upMetaPbo);
            const void* mapped = g.glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, cols * 4 * sizeof(float), GL_MAP_READ_BIT);
            if (mapped)
            {
                std::memcpy(buf, mapped, cols * 4 * sizeof(float));
                g.glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
                readFromPbo = true;
            }
            g.glBindBuffer(GL_PIXEL_PACK_BUFFER, static_cast<GLuint>(prevPbo));
            g_state.upMetaPboPending = false;
        }
        if (!readFromPbo)
        {
            GLint prevTex = 0;
            g.glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);
            g.glBindTexture(GL_TEXTURE_2D, g_state.upMetaTex);
            g.glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_FLOAT, buf);
            g.glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex));
        }

        if (std::fabs(buf[0]) < 1e-4f || std::fabs(buf[5]) < 1e-4f)
            return out;

        std::memcpy(out.cam.proj,    buf + 0,  sizeof(out.cam.proj));
        std::memcpy(out.cam.view,    buf + 16, sizeof(out.cam.view));
        std::memcpy(out.cam.invView, buf + 32, sizeof(out.cam.invView));
        std::memcpy(out.cam.eyePos,  buf + 48, sizeof(out.cam.eyePos));
        out.cam.nearPlane     = (buf[52] > 0.0f) ? buf[52] : 1.0f;
        out.cam.farPlane      = (buf[53] > out.cam.nearPlane) ? buf[53] : 10000.0f;
        out.cam.isInterior    = (buf[54] > 0.5f);
        out.cam.depthInverted = (buf[55] > 0.5f);
        out.cam.fovRad        = 2.0f * std::atan(1.0f / std::fabs(out.cam.proj[5]));
        out.cam.valid         = true;

        const bool isUnified = (cols >= 20 && std::fabs(buf[71] - kUnifiedMetaMagic) < 1.0f);
        out.hasUnifiedFg = isUnified;

        if (isUnified)
        {
            out.up.backend       = static_cast<omwfg::UpscalerBackend>(std::clamp(static_cast<int>(std::lround(buf[56])), 0, 3));
            out.up.quality       = static_cast<omwfg::QualityMode>(std::clamp(static_cast<int>(std::lround(buf[57])), 0, 5));
            out.up.customScale   = std::clamp(buf[58], 0.33f, 1.0f);
            out.up.dlssPreset    = std::clamp(static_cast<int>(std::lround(buf[59])), 0, 4);
            out.up.sharpness     = std::clamp(buf[60], 0.0f, 1.0f);
            out.up.mipBiasOffset = std::clamp(buf[61], -2.0f, 1.0f);
            out.up.linearHdr     = (buf[62] > 0.5f);
            out.up.debugView     = std::clamp(static_cast<int>(std::lround(buf[63])), 0, 4);

            out.cam.fg.backend          = std::clamp(static_cast<int>(std::lround(buf[64])), 0, 2);
            out.cam.fg.mode             = std::clamp(static_cast<int>(std::lround(buf[65])), 0, 2);
            out.cam.fg.multiplier       = std::clamp(static_cast<int>(std::lround(buf[66])), 2, 6);
            out.cam.fg.dynamicTargetFps = std::clamp(buf[67], 0.0f, 480.0f);
            out.cam.fg.reflexMode       = std::clamp(static_cast<int>(std::lround(buf[68])), 0, 2);
            out.cam.fg.uiRecomposition  = (buf[69] > 0.5f);
            out.cam.fg.debugView        = std::clamp(static_cast<int>(std::lround(buf[70])), 0, 5);

            if (std::fabs(buf[79] - kNrMetaMagic) < 1.0f)
            {
                out.up.nr.enabled     = (buf[72] > 0.5f);
                out.up.nr.intensity   = std::clamp(buf[73], 0.0f, 1.0f);
                out.up.nr.localTone   = std::clamp(buf[74], 0.0f, 1.0f);
                out.up.nr.localStruct = std::clamp(buf[75], 0.0f, 1.0f);
                out.up.nr.style       = std::clamp(static_cast<int>(std::lround(buf[76])), 0, 2);
                const int packed      = static_cast<int>(std::lround(buf[77]));
                out.up.nr.preset      = std::clamp(packed & 7, 0, 2);
                out.up.nr.passes      = std::clamp((packed >> 3) & 7, 1, 3);
                out.up.nr.useAutoMask = ((packed >> 6) & 1) != 0;
                out.up.nr.maskBlend   = std::clamp((packed >> 7) & 3, 0, 2);
                out.up.nr.skinStruct  = (buf[78] < 0.0f) ? -1.0f : std::clamp(buf[78], 0.0f, 2.0f);
            }
            else
            {
                out.up.nr = {};
            }
        }
        else
        {
            const int legacyB = std::clamp(static_cast<int>(std::lround(buf[56])), 0, 2);
            out.up.backend =
                (legacyB == 1) ? omwfg::UpscalerBackend::DlssSr :
                (legacyB == 2) ? omwfg::UpscalerBackend::Fsr31 : omwfg::UpscalerBackend::Off;
            out.up.quality       = static_cast<omwfg::QualityMode>(std::clamp(static_cast<int>(std::lround(buf[57])), 0, 5));
            out.up.customScale   = std::clamp(buf[58], 0.33f, 1.0f);
            out.up.dlssPreset    = std::clamp(static_cast<int>(std::lround(buf[59])), 0, 4);
            out.up.sharpness     = std::clamp(buf[60], 0.0f, 1.0f);
            out.up.mipBiasOffset = std::clamp(buf[61], -2.0f, 1.0f);
            out.up.linearHdr     = (buf[62] > 0.5f);
            out.up.debugView     = std::clamp(static_cast<int>(std::lround(buf[63])), 0, 4);
            out.cam.fg.mode      = 0;
        }
        return out;
    }

    void PrepareNextUpscalerFrame()
    {
        const omwfg::UpscalerBackend resolved =
            g_state.presenter.IsInitialized()
                ? g_state.presenter.ResolveUpscalerBackend(g_state.activeUpSettings.backend)
                : omwfg::UpscalerBackend::Off;

        const bool wantUpscale =
            g_state.sawUpscalerShaderLastFrame &&
            g_state.presenter.IsInitialized() &&
            resolved != omwfg::UpscalerBackend::Off &&
            g_state.width >= 160 && g_state.height >= 120;

        const bool wantNr =
            g_state.sawUpscalerShaderLastFrame &&
            g_state.presenter.IsInitialized() &&
            g_state.activeUpSettings.nr.enabled &&
            g_state.presenter.IsDlssNrAvailable() &&
            g_state.width >= 160 && g_state.height >= 120;

        if (!wantNr && g_state.presenter.IsDlssNrActive())
            g_state.presenter.ReleaseDlssNrResources();

        g_state.nrOnlyActiveThisFrame = !wantUpscale && wantNr;

        const bool wasActive = g_state.upscalerActiveThisFrame;
        g_state.upscalerActiveThisFrame = wantUpscale;
        if (wasActive && !wantUpscale)
        {
            g_state.needFullViewportRestore = true;
            g_state.presenter.ResetUpscalerHistory();
        }

        if (wantUpscale)
        {
            g_state.presenter.ComputeRenderResolution(
                g_state.activeUpSettings,
                g_state.width,
                g_state.height,
                g_state.renderW,
                g_state.renderH);

            omwfg::D3D12StreamlinePresenter::ComputeHaltonJitter(
                g_state.frameCounter,
                g_state.renderW,
                g_state.width,
                g_state.jitterPxX,
                g_state.jitterPxY);

            g_state.jitterNdcX =  2.0f * g_state.jitterPxX / static_cast<float>(g_state.renderW);
            g_state.jitterNdcY = -2.0f * g_state.jitterPxY / static_cast<float>(g_state.renderH);

            const float scale = static_cast<float>(g_state.renderW) / static_cast<float>(g_state.width);
            const float exactBias = std::clamp(std::log2(scale), -3.5f, 0.0f);
            const float extraWeight = std::clamp((1.0f - scale) * 4.0f, 0.0f, 1.0f);
            g_state.exactMipLodBias = exactBias;
            g_state.mipLodBias = std::clamp(exactBias + g_state.activeUpSettings.mipBiasOffset * extraWeight, -3.5f, 0.0f);
        }
        else
        {
            g_state.renderW = g_state.width;
            g_state.renderH = g_state.height;
            g_state.jitterPxX = 0.0f;
            g_state.jitterPxY = 0.0f;
            g_state.jitterNdcX = 0.0f;
            g_state.jitterNdcY = 0.0f;
            g_state.mipLodBias = 0.0f;
            g_state.exactMipLodBias = 0.0f;
        }
    }

    void CaptureBoundColorAttachment(GLuint& dstTex, int* outWidth = nullptr)
    {
        if (!g_state.glLoaded || !g_state.gl.glGetFramebufferAttachmentParameteriv)
            return;
        GLint obj = 0;
        g_state.gl.glGetFramebufferAttachmentParameteriv(
            GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &obj);
        if (obj > 0)
        {
            dstTex = static_cast<GLuint>(obj);
            if (outWidth && g_state.gl.glGetTexLevelParameteriv)
            {
                InternalGuard guard;
                GLint prevTex = 0;
                g_state.gl.glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);
                g_state.gl.glBindTexture(GL_TEXTURE_2D, dstTex);
                GLint w = 0;
                g_state.gl.glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &w);
                g_state.gl.glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex));
                if (w > 0) *outWidth = w;
            }
        }
    }

    void DestroyReshadeEffectTarget(reshade::api::device* device)
    {
        InternalGuard guard;
        if (g_state.reshadeEffectFbo && g_state.gl.glDeleteFramebuffers)
        {
            g_state.gl.glDeleteFramebuffers(1, &g_state.reshadeEffectFbo);
            g_state.reshadeEffectFbo = 0;
        }
        if (device)
        {
            if (g_state.reshadeEffectRtv != 0)
            {
                device->destroy_resource_view(g_state.reshadeEffectRtv);
                g_state.reshadeEffectRtv = { 0 };
            }
            if (g_state.reshadeEffectRes != 0)
            {
                device->destroy_resource(g_state.reshadeEffectRes);
                g_state.reshadeEffectRes = { 0 };
            }
        }
        else
        {
            g_state.reshadeEffectRtv = { 0 };
            g_state.reshadeEffectRes = { 0 };
        }
        g_state.reshadeEffectW = 0;
        g_state.reshadeEffectH = 0;
    }

    bool EnsureReshadeEffectTarget(reshade::api::effect_runtime* runtime, int w, int h)
    {
        if (!runtime || w <= 0 || h <= 0 || !g_state.gl.glGenFramebuffers ||
            !g_state.gl.glGetFramebufferAttachmentParameteriv)
            return false;
        if (g_state.reshadeEffectRtv != 0 && g_state.reshadeEffectFbo != 0 &&
            g_state.reshadeEffectW == w && g_state.reshadeEffectH == h)
            return true;

        auto* device = runtime->get_device();
        DestroyReshadeEffectTarget(device);

        InternalGuard guard;
        reshade::api::resource_desc desc(
            static_cast<uint32_t>(w), static_cast<uint32_t>(h), 1, 1,
            reshade::api::format::r16g16b16a16_float, 1,
            reshade::api::memory_heap::default_,
            reshade::api::resource_usage::render_target | reshade::api::resource_usage::shader_resource |
            reshade::api::resource_usage::copy_source | reshade::api::resource_usage::copy_dest);

        if (!device->create_resource(desc, nullptr, reshade::api::resource_usage::render_target, &g_state.reshadeEffectRes))
        {
            omwhdr::LogWarn("[ReShade] Failed to create RGBA16F effect target (%dx%d)", w, h);
            return false;
        }

        reshade::api::resource_view_desc viewDesc(reshade::api::format::r16g16b16a16_float);
        if (!device->create_resource_view(g_state.reshadeEffectRes, reshade::api::resource_usage::render_target, viewDesc, &g_state.reshadeEffectRtv))
        {
            DestroyReshadeEffectTarget(device);
            return false;
        }

        auto& g = g_state.gl;
        GLint prevDrawFbo = 0;
        g.glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &prevDrawFbo);

        auto* cmd = runtime->get_command_queue()->get_immediate_command_list();
        cmd->bind_render_targets_and_depth_stencil(1, &g_state.reshadeEffectRtv);
        GLint glTexId = 0;
        g.glGetFramebufferAttachmentParameteriv(
            GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &glTexId);

        if (glTexId <= 0)
        {
            g.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(prevDrawFbo));
            DestroyReshadeEffectTarget(device);
            return false;
        }

        g.glGenFramebuffers(1, &g_state.reshadeEffectFbo);
        g.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, g_state.reshadeEffectFbo);
        g.glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, static_cast<GLuint>(glTexId), 0);
        GLenum status = g.glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER);
        g.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(prevDrawFbo));

        if (status != GL_FRAMEBUFFER_COMPLETE)
        {
            DestroyReshadeEffectTarget(device);
            return false;
        }

        g_state.reshadeEffectW = w;
        g_state.reshadeEffectH = h;
        omwhdr::LogInfo("[ReShade] Created RGBA16F ReShade .fx effect target (%dx%d, tex=%d)", w, h, glTexId);
        return true;
    }

    bool HasEnabledReshadeEffects(reshade::api::effect_runtime* runtime)
    {
        if (!runtime || !runtime->get_effects_state())
            return false;
        bool anyEnabled = false;
        runtime->enumerate_techniques(nullptr, [&anyEnabled](reshade::api::effect_runtime* rt, reshade::api::effect_technique tech) {
            if (!anyEnabled && rt->get_technique_state(tech))
                anyEnabled = true;
        });
        return anyEnabled;
    }

    void ApplyReshadeHdrColorSpace(reshade::api::effect_runtime* runtime, bool hdrActive)
    {
        if (!runtime)
            return;
        if (hdrActive)
        {
            runtime->set_color_space(reshade::api::color_space::scrgb);
            runtime->set_preprocessor_definition("MANUAL_OVERRIDE_MODE_ENABLE", "1337");
            runtime->set_preprocessor_definition("SURFACE_FORMAT_OVERRIDE", "10");
            runtime->set_preprocessor_definition("SURFACE_CSP_OVERRIDE", "2");
        }
        else
        {
            runtime->set_color_space(reshade::api::color_space::srgb_nonlinear);
            runtime->set_preprocessor_definition("MANUAL_OVERRIDE_MODE_ENABLE", nullptr);
            runtime->set_preprocessor_definition("SURFACE_FORMAT_OVERRIDE", nullptr);
            runtime->set_preprocessor_definition("SURFACE_CSP_OVERRIDE", nullptr);
        }
        g_state.reshadeHdrCspApplied = hdrActive;
    }

    template <typename F>
    void WithFullClearState(F&& clear)
    {
        InternalGuard guard;
        auto& g = g_state.gl;
        const GLboolean scissor = g.glIsEnabled ? g.glIsEnabled(GL_SCISSOR_TEST) : GL_FALSE;
        GLboolean mask[4]{ GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE };
        if (g.glGetBooleanv) g.glGetBooleanv(GL_COLOR_WRITEMASK, mask);
        if (scissor && g.glDisable) g.glDisable(GL_SCISSOR_TEST);
        if (g.glColorMask) g.glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        clear();
        if (g.glColorMask) g.glColorMask(mask[0], mask[1], mask[2], mask[3]);
        if (scissor && g.glEnable) g.glEnable(GL_SCISSOR_TEST);
    }

    void OnInitEffectRuntime(reshade::api::effect_runtime* runtime)
    {
        if (runtime->get_device()->get_api() != reshade::api::device_api::opengl)
            return;
        g_state.runtime = runtime;
        HWND hwnd = static_cast<HWND>(runtime->get_hwnd());
        const bool hdrDisplay = hwnd && omwfg::D3D12StreamlinePresenter::IsDisplayHdrActive(hwnd);
        ApplyReshadeHdrColorSpace(runtime, hdrDisplay);
    }

    void OnDestroyEffectRuntime(reshade::api::effect_runtime* runtime)
    {
        if (g_state.runtime == runtime)
        {
            DestroyReshadeEffectTarget(runtime->get_device());
            g_state.runtime = nullptr;
            g_state.reshadeHdrCspApplied = false;
        }
    }

    void OnRenderTechnique(
        reshade::api::effect_runtime*,
        reshade::api::effect_technique,
        reshade::api::command_list*,
        reshade::api::resource_view rtv,
        reshade::api::resource_view)
    {
        if (rtv == g_state.reshadeEffectRtv && g_state.reshadeEffectRtv != 0)
            g_state.ranReshadeTechniqueThisFrame = true;
    }

    void OnReshadeFinishEffects(
        reshade::api::effect_runtime* runtime,
        reshade::api::command_list* cmd,
        reshade::api::resource_view rtv,
        reshade::api::resource_view)
    {
        if (!g_state.glLoaded || !g_state.presenter.IsInitialized() ||
            !g_state.virtualFboActive || g_state.virtualFboNeedsRender ||
            rtv == 0 || rtv == g_state.reshadeEffectRtv ||
            runtime->get_device()->get_api() != reshade::api::device_api::opengl)
            return;

        WithFullClearState([&] {
            const float zero[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
            cmd->clear_render_target_view(rtv, zero);
        });
    }

    void OnInitSwapchain(reshade::api::swapchain* swapchain, bool /*resize*/)
    {
        if (swapchain->get_device()->get_api() != reshade::api::device_api::opengl) return;
        EnsureGlProcsLoaded();
        HWND hwnd = static_cast<HWND>(swapchain->get_hwnd());
        auto desc = swapchain->get_device()->get_resource_desc(swapchain->get_back_buffer(0));
        g_state.hwnd = hwnd;
        g_state.width = static_cast<int>(desc.texture.width);
        g_state.height = static_cast<int>(desc.texture.height);
        g_state.renderW = g_state.width;
        g_state.renderH = g_state.height;
        g_state.appVpX = 0;
        g_state.appVpY = 0;
        g_state.appVpW = g_state.width;
        g_state.appVpH = g_state.height;
        g_state.fboCache.clear();
        g_state.sceneColorTextures.clear();
        g_state.pingPongColorTextures.clear();
        g_state.sawUpscalerShaderLastFrame = false;
        omwhdr::fullscreen_guard::Update(hwnd, g_state.userHdrEnabled);
        g_state.displayHdrActive = omwfg::D3D12StreamlinePresenter::IsDisplayHdrActive(hwnd);
        if (g_state.presenter.IsInitialized() && g_state.width >= 160 && g_state.height >= 120)
            g_state.virtualFboActive = EnsureVirtualFbos(g_state.width, g_state.height);
        else
            g_state.virtualFboActive = false;
    }

    void OnDestroySwapchain(reshade::api::swapchain* swapchain, bool resize)
    {
        if (swapchain->get_device()->get_api() != reshade::api::device_api::opengl) return;
        g_state.fboCache.clear();
        g_state.sceneColorTextures.clear();
        g_state.pingPongColorTextures.clear();
        g_state.sawUpscalerShaderLastFrame = false;
        if (!resize)
        {
            DestroyReshadeEffectTarget(swapchain->get_device());
            g_state.presenter.Shutdown(g_state.glLoaded ? &g_state.gl : nullptr);
            DestroyVirtualFbos();
            g_state.virtualFboActive = false;
            g_state.logicalBackbufferBound = false;
            omwhdr::fullscreen_guard::Shutdown();
        }
    }

    void OnDestroyResource(reshade::api::device* device, reshade::api::resource resource)
    {
        if (device->get_api() != reshade::api::device_api::opengl) return;
        constexpr uint64_t kGlTextureGeneric = 0x1702ull; // GL_TEXTURE (non-DSA ReShade GL handles)
        const uint64_t objType = resource.handle >> 40;
        if (objType == static_cast<uint64_t>(GL_TEXTURE_2D) || objType == kGlTextureGeneric)
        {
            const GLuint id = static_cast<GLuint>(resource.handle & 0xFFFFFFFFu);
            if (id != 0)
            {
                g_state.sceneColorTextures.erase(id);
                if (g_state.pingPongColorTextures.erase(id) > 0)
                    g_state.fboCache.clear();
            }
        }
    }

    bool OnCreateResource(
        reshade::api::device* device,
        reshade::api::resource_desc& desc,
        reshade::api::subresource_data* initial_data,
        reshade::api::resource_usage)
    {
        if (device->get_api() != reshade::api::device_api::opengl) return false;
        const bool isTarget = desc.type == reshade::api::resource_type::texture_2d ||
                              desc.type == reshade::api::resource_type::surface;
        if (initial_data != nullptr || !isTarget || desc.texture.levels > 1) return false;
        const bool isRgba8 = desc.texture.format == reshade::api::format::r8g8b8a8_unorm ||
                             desc.texture.format == reshade::api::format::r8g8b8a8_typeless;
        if (!isRgba8) return false;
        const int w = static_cast<int>(desc.texture.width);
        const int h = static_cast<int>(desc.texture.height);
        if (w < 320 || h < 200) return false;

        // During live resize, OpenMW recreates scene FBOs BEFORE ReShade updates g_state.width/height;
        // accept either cached swapchain size OR current HWND client rect so FP16 upgrades never miss.
        bool sizeMatches = (g_state.width <= 0 || g_state.height <= 0) || (w == g_state.width && h == g_state.height);
        if (!sizeMatches && g_state.hwnd)
        {
            RECT rc{};
            if (GetClientRect(g_state.hwnd, &rc))
                sizeMatches = (w == (rc.right - rc.left) && h == (rc.bottom - rc.top));
        }
        if (!sizeMatches) return false;

        desc.texture.format = reshade::api::format::r16g16b16a16_float;
        if (++g_state.upgradedCount <= 8)
            omwhdr::LogInfo("[DLSS/FSR] Upgraded OpenMW FBO texture (%dx%d) RGBA8 -> RGBA16F", w, h);
        return true;
    }

    bool OnCreatePipeline(
        reshade::api::device* device,
        reshade::api::pipeline_layout,
        uint32_t subobject_count,
        const reshade::api::pipeline_subobject* subobjects)
    {
        if (device->get_api() != reshade::api::device_api::opengl) return false;
        // Stable per-subobject storage: OpenMW 0.52+ links multiple shaders per stage
        // (e.g. objects.vert + lib/core/vertex.glsl, or objects.frag + lighting_fragment.glsl).
        thread_local std::deque<std::string> patchedStorage;
        patchedStorage.clear();
        bool modified = false;

        for (uint32_t i = 0; i < subobject_count; ++i)
        {
            if (subobjects[i].type != reshade::api::pipeline_subobject_type::vertex_shader &&
                subobjects[i].type != reshade::api::pipeline_subobject_type::pixel_shader)
                continue;
            auto* sh = static_cast<reshade::api::shader_desc*>(subobjects[i].data);
            if (!sh || !sh->code || sh->code_size == 0) continue;

            const bool isVert = (subobjects[i].type == reshade::api::pipeline_subobject_type::vertex_shader);
            const std::string_view src(static_cast<const char*>(sh->code), sh->code_size);

            std::string cur;
            bool changed = false;
            auto currentView = [&]() -> std::string_view { return changed ? std::string_view(cur) : src; };

            std::string next;
            if (omwhdr::PatchEmissiveShaderSource(currentView(), next))
            {
                cur = std::move(next);
                changed = true;
            }
            if (isVert)
            {
                if (omwup::PatchCoreVertexJitter(currentView(), next))
                {
                    cur = std::move(next);
                    changed = true;
                }
            }
            else
            {
                if (omwhdr::PatchNightSkyShaderSource(currentView(), next))
                {
                    cur = std::move(next);
                    changed = true;
                }
                if (omwhdr::PatchThirdPartyPostShaderSource(currentView(), next))
                {
                    cur = std::move(next);
                    changed = true;
                }
                if (omwup::PatchSceneFragmentForUpscaler(currentView(), next))
                {
                    cur = std::move(next);
                    changed = true;
                }
                if (omwup::PatchLuminanceFragmentForUpscaler(currentView(), next))
                {
                    cur = std::move(next);
                    changed = true;
                }
                if (omwup::PatchPreUpscalerPostShader(currentView(), next))
                {
                    cur = std::move(next);
                    changed = true;
                }
            }

            if (!changed) continue;
            patchedStorage.emplace_back(std::move(cur));
            sh->code = patchedStorage.back().data();
            sh->code_size = patchedStorage.back().size();
            modified = true;
        }
        return modified;
    }

    void OnInitPipeline(
        reshade::api::device* device,
        reshade::api::pipeline_layout,
        uint32_t subobject_count,
        const reshade::api::pipeline_subobject* subobjects,
        reshade::api::pipeline pipeline)
    {
        if (device->get_api() != reshade::api::device_api::opengl) return;
        constexpr uint64_t kGlProgramType = 0x82E2ull;
        if ((pipeline.handle >> 40) != kGlProgramType) return;
        EnsureGlProcsLoaded();

        const GLuint prog = static_cast<GLuint>(pipeline.handle & 0xFFFFFFFFu);

        for (uint32_t i = 0; i < subobject_count; ++i)
        {
            if (subobjects[i].type != reshade::api::pipeline_subobject_type::pixel_shader) continue;
            const auto* sh = static_cast<const reshade::api::shader_desc*>(subobjects[i].data);
            if (!sh || !sh->code || sh->code_size == 0) continue;
            const std::string_view src(static_cast<const char*>(sh->code), sh->code_size);

            if (src.find(omwhdr::kTrueHdrMarker) != std::string_view::npos)
            {
                g_state.trueHdrPipelines.insert(pipeline.handle);
                g_state.specialPipelines.insert(pipeline.handle);
                const auto statics = omwhdr::ParseTrueHdrStatics(src);
                if (statics.emissiveBoost.has_value())
                    g_state.emissiveBoostEnabled = *statics.emissiveBoost;
                if (prog && g_state.gl.glGetUniformLocation)
                {
                    GLint emLoc = g_state.gl.glGetUniformLocation(prog, "uHdrEmissiveBoost");
                    if (emLoc >= 0) g_state.trueHdrEmissiveToggleLoc[pipeline.handle] = emLoc;
                    GLint sdrLoc = g_state.gl.glGetUniformLocation(prog, "omwHdrSdrOutput");
                    if (sdrLoc >= 0) g_state.trueHdrSdrOutputLoc[pipeline.handle] = sdrLoc;
                }
                omwhdr::LogInfo("[HDR] Detected stock true_hdr.omwfx output pass (HDR10 PQ auto-enabled, emissiveBoost=%d)",
                    g_state.emissiveBoostEnabled ? 1 : 0);
            }

            if (src.find(omwup::kMarkerUpMeta) != std::string_view::npos)
            {
                g_state.upMetaPipelines.insert(pipeline.handle);
                g_state.specialPipelines.insert(pipeline.handle);
                g_state.fboCache.clear();
                g_state.sceneColorTextures.clear();
                g_state.presenter.ResetUpscalerHistory();
                omwhdr::LogInfo("[DLSS/FSR] Identified omw_dlss_fsr::up_meta pass");
            }
            if (src.find(omwup::kMarkerUpColor) != std::string_view::npos)
            {
                g_state.upColorPipelines.insert(pipeline.handle);
                g_state.specialPipelines.insert(pipeline.handle);
            }
            if (src.find(omwup::kMarkerUpDepth) != std::string_view::npos)
            {
                g_state.upDepthPipelines.insert(pipeline.handle);
                g_state.specialPipelines.insert(pipeline.handle);
                if (prog && g_state.glLoaded && g_state.gl.glGetUniformLocation)
                {
                    FpDepthUniforms du{};
                    du.fpDepthSamplerLoc = g_state.gl.glGetUniformLocation(prog, "omwUpFpDepth");
                    du.hasFpDepthLoc     = g_state.gl.glGetUniformLocation(prog, "omwUpHasFpDepth");
                    g_state.depthPrograms[pipeline.handle] = du;
                }
            }
            if (src.find(omwup::kMarkerUpMvec) != std::string_view::npos)
            {
                g_state.upMvecPipelines.insert(pipeline.handle);
                g_state.specialPipelines.insert(pipeline.handle);
                if (prog && g_state.glLoaded && g_state.gl.glGetUniformLocation)
                {
                    MvecUniforms mu{};
                    mu.renderResLoc      = g_state.gl.glGetUniformLocation(prog, "omwUpRenderRes");
                    mu.jitterNdcLoc      = g_state.gl.glGetUniformLocation(prog, "omwUpJitterNdc");
                    mu.fpDepthSamplerLoc = g_state.gl.glGetUniformLocation(prog, "omwUpFpDepth");
                    mu.hasFpDepthLoc     = g_state.gl.glGetUniformLocation(prog, "omwUpHasFpDepth");
                    mu.objMvSamplerLoc   = g_state.gl.glGetUniformLocation(prog, "omwUpObjMv");
                    mu.hasObjMvLoc       = g_state.gl.glGetUniformLocation(prog, "omwUpHasObjMv");
                    g_state.mvecPrograms[pipeline.handle] = mu;
                }
            }
            if (src.find(omwup::kMarkerUpOutput) != std::string_view::npos)
            {
                g_state.upOutputPipelines.insert(pipeline.handle);
                g_state.specialPipelines.insert(pipeline.handle);
                omwhdr::LogInfo("[DLSS/FSR] Identified omw_dlss_fsr::up_output bridge pass");
            }
        }

        if (prog && g_state.glLoaded && g_state.gl.glGetUniformLocation)
        {
            GLint loc = g_state.gl.glGetUniformLocation(prog, "omwHdrEmissiveBoost");
            if (loc >= 0) g_state.emissiveUniformLoc[pipeline.handle] = loc;
            GLint sLoc = g_state.gl.glGetUniformLocation(prog, "omwHdrStarGain");
            if (sLoc >= 0) g_state.starUniformLoc[pipeline.handle] = sLoc;

            SceneUniforms su{};
            su.jitterLoc       = g_state.gl.glGetUniformLocation(prog, "omwUpscaleJitter");
            su.uvScaleLoc      = g_state.gl.glGetUniformLocation(prog, "omwUpscaleUvScale");
            su.sceneUvScaleLoc = g_state.gl.glGetUniformLocation(prog, "omwUpscaleSceneUvScale");
            su.mipBiasLoc      = g_state.gl.glGetUniformLocation(prog, "omwUpscaleMipBias");
            su.exactMipBiasLoc = g_state.gl.glGetUniformLocation(prog, "omwUpscaleExactMipBias");
            PreUpPostUniforms preUp{};
            preUp.uvScaleLoc = g_state.gl.glGetUniformLocation(prog, "omwPreUpUvScale");
            preUp.jitterLoc  = g_state.gl.glGetUniformLocation(prog, "omwPreUpJitterNdc");
            if (preUp.uvScaleLoc >= 0 || preUp.jitterLoc >= 0)
                g_state.preUpPostPrograms[pipeline.handle] = preUp;
            else
                g_state.preUpPostPrograms.erase(pipeline.handle);
            if (su.jitterLoc < 0 && su.mipBiasLoc < 0 && su.exactMipBiasLoc < 0 &&
                su.sceneUvScaleLoc < 0 && su.uvScaleLoc >= 0)
                g_state.luminancePrograms[pipeline.handle] = su.uvScaleLoc;
            else if (su.jitterLoc >= 0 || su.uvScaleLoc >= 0 || su.sceneUvScaleLoc >= 0 ||
                     su.mipBiasLoc >= 0 || su.exactMipBiasLoc >= 0)
                g_state.scenePrograms[pipeline.handle] = su;
        }
    }

    void OnDestroyPipeline(reshade::api::device*, reshade::api::pipeline pipeline)
    {
        g_state.trueHdrPipelines.erase(pipeline.handle);
        g_state.trueHdrEmissiveToggleLoc.erase(pipeline.handle);
        g_state.trueHdrSdrOutputLoc.erase(pipeline.handle);
        g_state.emissiveUniformLoc.erase(pipeline.handle);
        g_state.starUniformLoc.erase(pipeline.handle);

        g_state.scenePrograms.erase(pipeline.handle);
        g_state.luminancePrograms.erase(pipeline.handle);
        g_state.preUpPostPrograms.erase(pipeline.handle);
        g_state.mvecPrograms.erase(pipeline.handle);
        g_state.depthPrograms.erase(pipeline.handle);
        g_state.specialPipelines.erase(pipeline.handle);
        g_state.upMetaPipelines.erase(pipeline.handle);
        g_state.upColorPipelines.erase(pipeline.handle);
        g_state.upDepthPipelines.erase(pipeline.handle);
        g_state.upMvecPipelines.erase(pipeline.handle);
        g_state.upOutputPipelines.erase(pipeline.handle);
    }

    void OnBindPipeline(reshade::api::command_list*, reshade::api::pipeline_stage stages, reshade::api::pipeline pipeline)
    {
        if (g_state.inInternalCall) return;
        if ((stages & reshade::api::pipeline_stage::pixel_shader) == reshade::api::pipeline_stage::pixel_shader ||
            (stages & reshade::api::pipeline_stage::vertex_shader) == reshade::api::pipeline_stage::vertex_shader ||
            stages == reshade::api::pipeline_stage::all_graphics)
        {
            g_state.currentPipeline = pipeline.handle;

            if (g_state.glLoaded && !IsCompilingDisplayList())
            {
                if (g_state.gl.glUniform1f)
                {
                    if (auto it = g_state.emissiveUniformLoc.find(pipeline.handle); it != g_state.emissiveUniformLoc.end())
                        g_state.gl.glUniform1f(it->second, (g_state.sawTrueHdrLastFrame && g_state.emissiveBoostEnabled) ? 1.5f : 1.0f);
                    if (auto it = g_state.starUniformLoc.find(pipeline.handle); it != g_state.starUniformLoc.end())
                        g_state.gl.glUniform1f(it->second, (g_state.sawTrueHdrLastFrame && g_state.displayHdrActive) ? 0.5f : 0.0f);
                }
                if (g_state.scenePrograms.count(pipeline.handle))
                {
                    const bool scale = g_state.upscalerActiveThisFrame && g_state.boundFboIsMainScene;
                    UploadSceneUniforms(pipeline.handle, scale);
                }
                else if (auto lumIt = g_state.luminancePrograms.find(pipeline.handle);
                         lumIt != g_state.luminancePrograms.end() && g_state.gl.glUniform2f)
                {
                    const float sx = (g_state.upscalerActiveThisFrame && g_state.width > 0)
                        ? (static_cast<float>(g_state.renderW) / static_cast<float>(g_state.width)) : 1.0f;
                    const float sy = (g_state.upscalerActiveThisFrame && g_state.height > 0)
                        ? (static_cast<float>(g_state.renderH) / static_cast<float>(g_state.height)) : 1.0f;
                    g_state.gl.glUniform2f(lumIt->second, sx, sy);
                }
                if (auto preIt = g_state.preUpPostPrograms.find(pipeline.handle);
                    preIt != g_state.preUpPostPrograms.end() && g_state.gl.glUniform2f)
                {
                    const bool preUp = g_state.upscalerActiveThisFrame && !g_state.sawUpscalerShaderThisFrame &&
                                       g_state.width > 0 && g_state.height > 0;
                    if (preIt->second.uvScaleLoc >= 0)
                    {
                        const float sx = preUp ? (static_cast<float>(g_state.renderW) / static_cast<float>(g_state.width)) : 1.0f;
                        const float sy = preUp ? (static_cast<float>(g_state.renderH) / static_cast<float>(g_state.height)) : 1.0f;
                        g_state.gl.glUniform2f(preIt->second.uvScaleLoc, sx, sy);
                    }
                    if (preIt->second.jitterLoc >= 0)
                    {
                        const float jx = g_state.upscalerActiveThisFrame ? g_state.jitterNdcX : 0.0f;
                        const float jy = g_state.upscalerActiveThisFrame ? g_state.jitterNdcY : 0.0f;
                        g_state.gl.glUniform2f(preIt->second.jitterLoc, jx, jy);
                    }
                }
            }
        }
    }

    void OnBindViewports(reshade::api::command_list*, uint32_t first, uint32_t count, const reshade::api::viewport* viewports)
    {
        if (g_state.inInternalCall || first != 0 || count == 0 || !viewports) return;
        if (IsCompilingDisplayList()) return;

        g_state.appVpX = static_cast<GLint>(viewports[0].x);
        g_state.appVpY = static_cast<GLint>(viewports[0].y);
        g_state.appVpW = static_cast<GLsizei>(viewports[0].width);
        g_state.appVpH = static_cast<GLsizei>(viewports[0].height);
        g_state.viewportCurrentlyScaled = false;

        if (g_state.upscalerActiveThisFrame &&
            g_state.appVpX == 0 && g_state.appVpY == 0 &&
            g_state.appVpW == g_state.width && g_state.appVpH == g_state.height)
        {
            const bool isMain = RefreshBoundFboIsMainScene();
            if (isMain || WantPreUpPostScaledViewport(g_state.currentPipeline))
                ApplyScaledViewport(g_state.renderW, g_state.renderH);
        }
    }

    void OnBindRenderTargets(
        reshade::api::command_list* cmd_list,
        uint32_t count,
        const reshade::api::resource_view*,
        reshade::api::resource_view)
    {
        if (g_state.inInternalCall || !g_state.glLoaded) return;
        if (cmd_list->get_device()->get_api() != reshade::api::device_api::opengl) return;

        // 1. Virtual backbuffer redirection for D3D12 HDR10/SDR + HUD-less FG
        if (g_state.virtualFboActive)
        {
            GLint curDrawFbo = 0;
            g_state.gl.glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &curDrawFbo);
            if (curDrawFbo == 0 && count > 0)
            {
                g_state.logicalBackbufferBound = true;
                const GLuint targetFbo = g_state.ActiveVirtualBackbuffer();
                if (targetFbo != 0)
                {
                    InternalGuard guard;
                    g_state.gl.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, targetFbo);
                }
            }
            else if (curDrawFbo != static_cast<GLint>(g_state.hdrSceneFbo) &&
                     curDrawFbo != static_cast<GLint>(g_state.uiOverlayFbo))
            {
                g_state.logicalBackbufferBound = false;
            }
        }

        // 2. Display-list-safe viewport policy + cached boundFboIsMainScene (eliminates per-draw GL queries!)
        if (IsCompilingDisplayList()) return;

        const bool isMainScene = RefreshBoundFboIsMainScene();
        if ((g_state.upscalerActiveThisFrame && isMainScene) || WantPreUpPostScaledViewport(g_state.currentPipeline))
        {
            ApplyScaledViewport(g_state.renderW, g_state.renderH);
            UploadSceneUniforms(g_state.currentPipeline, isMainScene);
        }
        else if (g_state.needFullViewportRestore && (isMainScene || g_state.boundFboIsPingPong))
        {
            if (g_state.gl.glViewport && g_state.width > 0 && g_state.height > 0)
            {
                InternalGuard guard;
                g_state.gl.glViewport(0, 0, g_state.width, g_state.height);
                g_state.viewportCurrentlyScaled = false;
                g_state.needFullViewportRestore = false;
            }
            UploadSceneUniforms(g_state.currentPipeline, false);
        }
        else
        {
            RestoreAppViewportIfScaled();
            UploadSceneUniforms(g_state.currentPipeline, false);
        }
    }

    bool HandleDrawCommon(bool isNonIndexed, uint32_t vertexCount, uint32_t instanceCount, uint32_t firstVertex)
    {
        if (g_state.inInternalCall || !g_state.glLoaded) return false;
        const uint64_t p = g_state.currentPipeline;

        // Fast path for normal 3D scene & post-FX draws.
        if (!g_state.uiOverlayActive && !g_state.logicalBackbufferBound && g_state.specialPipelines.count(p) == 0)
        {
            if (g_state.boundFboIsFirstPerson && g_state.boundDrawFbo != 0)
            {
                g_state.firstPersonFbo = g_state.boundDrawFbo;
                g_state.firstPersonDrewThisFrame = true;
            }
            if (g_state.pingPongColorTextures.size() < 8 && !g_state.sawUpscalerShaderThisFrame &&
                g_state.preUpPostPrograms.count(p) > 0)
            {
                RecordBoundPingPongUnits();
            }
            const bool wantScaled = (g_state.upscalerActiveThisFrame && g_state.boundFboIsMainScene) ||
                                    WantPreUpPostScaledViewport(p);
            if (wantScaled == g_state.viewportCurrentlyScaled && !g_state.needFullViewportRestore)
                return false;

            if (IsCompilingDisplayList())
            {
                if (++g_state.displayListSkipCount == 1)
                    omwhdr::LogInfo("[DisplayList] Detected OSG glNewList compilation; skipping GL state injection inside display list.");
                return false;
            }

            if (wantScaled)
                ApplyScaledViewport(g_state.renderW, g_state.renderH);
            else if (g_state.needFullViewportRestore && (g_state.boundFboIsMainScene || g_state.boundFboIsPingPong))
            {
                InternalGuard guard;
                g_state.gl.glViewport(0, 0, g_state.width, g_state.height);
                g_state.viewportCurrentlyScaled = false;
                g_state.needFullViewportRestore = false;
            }
            else if (g_state.viewportCurrentlyScaled)
            {
                RestoreAppViewportIfScaled();
            }
            UploadSceneUniforms(p, g_state.upscalerActiveThisFrame && g_state.boundFboIsMainScene);
            return false;
        }

        // 1. omw_dlss_fsr.omwfx passes
        if (g_state.upMetaPipelines.count(p))
        {
            RestoreAppViewportIfScaled();
            g_state.sawUpscalerShaderThisFrame = true;
            g_state.upMetaRanThisFrame = true;
            g_state.boundFboIsMainScene = false;
            g_state.boundFboIsFirstPerson = false;
            g_state.boundFboIsPingPong = false;
            CaptureBoundColorAttachment(g_state.upMetaTex, &g_state.upMetaTexWidth);
            return false;
        }
        if (g_state.upColorPipelines.count(p))
        {
            if (g_state.upMetaRanThisFrame && !g_state.upMetaPboPending)
                KickMetaPboReadback();
            RecordBoundPingPongUnits();
            CaptureBoundColorAttachment(g_state.upColorTex);
            if (g_state.upscalerActiveThisFrame)
                ApplyScaledViewport(g_state.renderW, g_state.renderH);
            else
                RestoreAppViewportIfScaled();
            return false;
        }
        if (g_state.upDepthPipelines.count(p))
        {
            CaptureFirstPersonDepth();
            if (auto it = g_state.depthPrograms.find(p); it != g_state.depthPrograms.end())
                BindFpDepthUniforms(it->second.fpDepthSamplerLoc, it->second.hasFpDepthLoc);
            CaptureBoundColorAttachment(g_state.upDepthTex);
            if (g_state.upscalerActiveThisFrame)
                ApplyScaledViewport(g_state.renderW, g_state.renderH);
            else
                RestoreAppViewportIfScaled();
            return false;
        }
        if (g_state.upMvecPipelines.count(p))
        {
            CaptureBoundColorAttachment(g_state.upMvecTex);
            if (auto it = g_state.mvecPrograms.find(p); it != g_state.mvecPrograms.end())
            {
                BindFpDepthUniforms(it->second.fpDepthSamplerLoc, it->second.hasFpDepthLoc);
                if (it->second.objMvSamplerLoc >= 0 && g_state.gl.glUniform1i)
                    g_state.gl.glUniform1i(it->second.objMvSamplerLoc, 0);
                if (it->second.hasObjMvLoc >= 0 && g_state.gl.glUniform1f)
                    g_state.gl.glUniform1f(it->second.hasObjMvLoc, 0.0f);
                if (g_state.gl.glUniform2f)
                {
                    if (it->second.renderResLoc >= 0)
                        g_state.gl.glUniform2f(it->second.renderResLoc, static_cast<float>(g_state.renderW), static_cast<float>(g_state.renderH));
                    if (it->second.jitterNdcLoc >= 0)
                        g_state.gl.glUniform2f(it->second.jitterNdcLoc, g_state.jitterNdcX, g_state.jitterNdcY);
                }
            }
            if (g_state.upscalerActiveThisFrame)
                ApplyScaledViewport(g_state.renderW, g_state.renderH);
            else
                RestoreAppViewportIfScaled();
            return false;
        }
        if (g_state.upOutputPipelines.count(p))
        {
            RestoreFpDepthUnitIfBound();
            if (g_state.gl.glViewport && g_state.width > 0 && g_state.height > 0)
            {
                InternalGuard guard;
                g_state.gl.glViewport(0, 0, g_state.width, g_state.height);
                g_state.viewportCurrentlyScaled = false;
            }
            g_state.sawUpscalerShaderThisFrame = true;
            g_state.boundFboIsMainScene = false;
            g_state.boundFboIsPingPong = false;
            if (g_state.sawTrueHdrThisFrame && !g_state.warnedTrueHdrOrder)
            {
                g_state.warnedTrueHdrOrder = true;
                omwhdr::LogWarn("[DLSS/FSR] WARNING: true_hdr.omwfx ran BEFORE omw_dlss_fsr! Move true_hdr to the bottom of your F2 shader list.");
            }
            if (!g_state.logicalBackbufferBound)
            {
                GLuint outTex = 0;
                CaptureBoundColorAttachment(outTex);
                if (outTex > 0 && g_state.pingPongColorTextures.insert(outTex).second)
                    g_state.fboCache.clear();
            }

            const omwfg::UpscalerSettings thisFrameSettings = g_state.activeUpSettings;
            const UnifiedMetaData meta = ReadUnifiedMeta();
            if (meta.cam.valid)
            {
                g_state.lastCam = meta.cam;
                g_state.activeUpSettings = meta.up;
            }

            if ((g_state.upscalerActiveThisFrame || g_state.nrOnlyActiveThisFrame) &&
                g_state.upColorTex && g_state.upDepthTex && g_state.upMvecTex &&
                g_state.presenter.IsInitialized())
            {
                GLint dstDrawFbo = 0;
                g_state.gl.glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &dstDrawFbo);

                const auto now = Clock::now();
                const float dtMs = std::chrono::duration<float, std::milli>(now - g_state.lastUpFrameTime).count();
                g_state.lastUpFrameTime = now;

                omwfg::UpscalerSettings runSettings = g_state.activeUpSettings;
                if (g_state.upscalerActiveThisFrame)
                {
                    if (runSettings.backend == omwfg::UpscalerBackend::Off &&
                        thisFrameSettings.backend != omwfg::UpscalerBackend::Off)
                    {
                        runSettings.backend = thisFrameSettings.backend;
                    }
                    runSettings.quality = thisFrameSettings.quality;
                    runSettings.customScale = thisFrameSettings.customScale;
                }
                else
                {
                    runSettings.backend = omwfg::UpscalerBackend::Off;
                }
                // Keep runSettings.linearHdr from Frame N's meta so it matches up_color (zero 1-frame flash).

                InternalGuard guard;
                const bool upOk = g_state.presenter.ExecuteUpscale(
                    g_state.gl,
                    g_state.upColorTex,
                    g_state.upDepthTex,
                    g_state.upMvecTex,
                    static_cast<GLuint>(dstDrawFbo),
                    g_state.renderW,
                    g_state.renderH,
                    g_state.jitterPxX,
                    g_state.jitterPxY,
                    dtMs,
                    g_state.lastCam,
                    runSettings);

                // Upscale OpenMW's bound Unit_Depth & Unit_Normals only when downstream post-FX shaders follow
                // (when logicalBackbufferBound is true, omw_dlss_fsr is the final pass before MyGUI -> skip 4 fullscreen blits!).
                if (!g_state.logicalBackbufferBound)
                    UpscalePostProcessAuxBuffers();

                if (upOk)
                {
                    ++g_state.statsUpscaled;
                    if (g_state.virtualFboActive && g_state.logicalBackbufferBound && !g_state.uiOverlayActive)
                    {
                        g_state.gl.glBindFramebuffer(GL_READ_FRAMEBUFFER, g_state.hdrSceneFbo);
                        SwitchToUiOverlayFbo();
                    }
                    return true;
                }

                // Graceful fallback if ExecuteUpscale() failed while scene was rendered at sub-native size
                if (g_state.upscalerActiveThisFrame && g_state.gl.glBlitFramebuffer && g_state.upColorTex && g_state.auxSrcFbo)
                {
                    GLint prevRead = 0;
                    g_state.gl.glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &prevRead);
                    g_state.gl.glBindFramebuffer(GL_READ_FRAMEBUFFER, g_state.auxSrcFbo);
                    g_state.gl.glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
                    g_state.gl.glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_state.upColorTex, 0);
                    g_state.gl.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(dstDrawFbo));
                    g_state.gl.glBlitFramebuffer(0, 0, g_state.renderW, g_state.renderH, 0, 0, g_state.width, g_state.height, GL_COLOR_BUFFER_BIT, GL_LINEAR);
                    g_state.gl.glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(prevRead));
                    if (g_state.virtualFboActive && g_state.logicalBackbufferBound && !g_state.uiOverlayActive)
                    {
                        g_state.gl.glBindFramebuffer(GL_READ_FRAMEBUFFER, g_state.hdrSceneFbo);
                        SwitchToUiOverlayFbo();
                    }
                    return true;
                }
            }

            // If up_output is the final pass directly into FBO 0 while upscaler is Off, execute it and switch to UI FBO!
            if (g_state.virtualFboActive && g_state.logicalBackbufferBound && !g_state.uiOverlayActive &&
                isNonIndexed && vertexCount == 3 && instanceCount <= 1 && g_state.gl.glDrawArrays)
            {
                InternalGuard guard;
                g_state.gl.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, g_state.hdrSceneFbo);
                g_state.gl.glDrawArrays(GL_TRIANGLES, static_cast<GLint>(firstVertex), static_cast<GLsizei>(vertexCount));
                g_state.gl.glBindFramebuffer(GL_READ_FRAMEBUFFER, g_state.hdrSceneFbo);
                SwitchToUiOverlayFbo();
                return true;
            }
            return false;
        }

        // 2. Stock unmodified true_hdr.omwfx output pass (HDR10 + SDR thumbnail/screenshot copy!)
        if (!g_state.uiOverlayActive && g_state.trueHdrPipelines.count(p))
        {
            const GLuint glProg = static_cast<GLuint>(p & 0xFFFFFFFFu);
            if (auto it = g_state.trueHdrEmissiveToggleLoc.find(p); it != g_state.trueHdrEmissiveToggleLoc.end() && g_state.gl.glGetUniformiv)
            {
                GLint toggleVal = 0;
                g_state.gl.glGetUniformiv(glProg, it->second, &toggleVal);
                g_state.emissiveBoostEnabled = (toggleVal != 0);
            }
            const bool wantTrueHdr = g_state.virtualFboActive && g_state.displayHdrActive;
            if (auto sdrIt = g_state.trueHdrSdrOutputLoc.find(p); sdrIt != g_state.trueHdrSdrOutputLoc.end() && g_state.gl.glUniform1f)
            {
                GLint curProg = 0;
                g_state.gl.glGetIntegerv(GL_CURRENT_PROGRAM, &curProg);
                if (static_cast<GLuint>(curProg) == glProg)
                    g_state.gl.glUniform1f(sdrIt->second, wantTrueHdr ? 0.0f : 1.0f);
            }

            if (!g_state.virtualFboActive)
                return false;

            g_state.sawTrueHdrThisFrame = true;
            if (g_state.logicalBackbufferBound && isNonIndexed && instanceCount <= 1 && g_state.gl.glDrawArrays)
            {
                InternalGuard guard;
                auto& g = g_state.gl;
                const bool writeSdrCopy = (g_state.sdrReadFbo != 0 && g.glDrawBuffers != nullptr);
                g.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, g_state.hdrSceneFbo);
                if (writeSdrCopy)
                {
                    const GLenum both[2] = { GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1 };
                    g.glDrawBuffers(2, both);
                }
                g.glDrawArrays(GL_TRIANGLES, static_cast<GLint>(firstVertex), static_cast<GLsizei>(vertexCount));
                if (writeSdrCopy)
                {
                    const GLenum sceneOnly = GL_COLOR_ATTACHMENT0;
                    g.glDrawBuffers(1, &sceneOnly);
                    g.glBindFramebuffer(GL_READ_FRAMEBUFFER, g_state.sdrReadFbo);
                }
                SwitchToUiOverlayFbo();
                return true;
            }
            return false;
        }

        // 3. Standalone SDR / third-party post-FX final fullscreen triangle into FBO 0 -> separate MyGUI!
        if (g_state.virtualFboActive && !g_state.uiOverlayActive && g_state.sawUpscalerShaderThisFrame &&
            g_state.logicalBackbufferBound && isNonIndexed && vertexCount == 3 && instanceCount <= 1 && g_state.gl.glDrawArrays)
        {
            InternalGuard guard;
            g_state.gl.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, g_state.hdrSceneFbo);
            g_state.gl.glDrawArrays(GL_TRIANGLES, static_cast<GLint>(firstVertex), static_cast<GLsizei>(vertexCount));
            g_state.gl.glBindFramebuffer(GL_READ_FRAMEBUFFER, g_state.hdrSceneFbo);
            SwitchToUiOverlayFbo();
            return true;
        }

        // 4. Separated MyGUI overlay draws
        if (g_state.virtualFboActive && g_state.uiOverlayActive && g_state.logicalBackbufferBound)
        {
            g_state.hasUiDrawsThisFrame = true;
            if (g_state.gl.glBlendFuncSeparate)
                g_state.gl.glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
            return false;
        }

        return false;
    }

    bool OnDraw(reshade::api::command_list*, uint32_t vertex_count, uint32_t instance_count, uint32_t first_vertex, uint32_t)
    {
        return HandleDrawCommon(true, vertex_count, instance_count, first_vertex);
    }

    bool OnDrawIndexed(reshade::api::command_list*, uint32_t, uint32_t, uint32_t, int32_t, uint32_t)
    {
        return HandleDrawCommon(false, 0, 1, 0);
    }

    bool OnOpenOverlay(reshade::api::effect_runtime*, bool open, reshade::api::input_source)
    {
        g_state.reshadeOverlayOpen.store(open, std::memory_order_relaxed);
        return false;
    }

    void OnPresent(
        reshade::api::command_queue* queue,
        reshade::api::swapchain*,
        const reshade::api::rect*, const reshade::api::rect*, uint32_t, const reshade::api::rect*)
    {
        if (queue->get_device()->get_api() != reshade::api::device_api::opengl) return;
        EnsureGlProcsLoaded();
        RestoreAppViewportIfScaled();

        if (!g_state.presenter.IsInitialized() || !g_state.virtualFboActive || g_state.virtualFboNeedsRender)
            return;

        // 1. Run any enabled ReShade .fx effects (including Lilium HDR Analysis) directly on our
        // 16-bit float hdrSceneFbo so they stay visible in HDR10/SDR even after closing Home.
        // Zero overhead when no ReShade .fx techniques are enabled.
        if (g_state.runtime && g_state.hdrSceneFbo != 0 && g_state.fboW > 0 && g_state.fboH > 0 &&
            HasEnabledReshadeEffects(g_state.runtime) &&
            EnsureReshadeEffectTarget(g_state.runtime, g_state.fboW, g_state.fboH))
        {
            InternalGuard guard;
            auto& g = g_state.gl;
            GLint prevRead = 0, prevDraw = 0;
            g.glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &prevRead);
            g.glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &prevDraw);
            const GLboolean scissor = g.glIsEnabled ? g.glIsEnabled(GL_SCISSOR_TEST) : GL_FALSE;
            if (scissor && g.glDisable) g.glDisable(GL_SCISSOR_TEST);

            // Flip Y between OpenGL's bottom-up hdrSceneFbo and ReShade's top-down FX space.
            g.glBindFramebuffer(GL_READ_FRAMEBUFFER, g_state.hdrSceneFbo);
            g.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, g_state.reshadeEffectFbo);
            g.glBlitFramebuffer(0, 0, g_state.fboW, g_state.fboH, 0, g_state.fboH, g_state.fboW, 0, GL_COLOR_BUFFER_BIT, GL_NEAREST);

            g_state.ranReshadeTechniqueThisFrame = false;
            auto* cmd = g_state.runtime->get_command_queue()->get_immediate_command_list();
            g_state.runtime->render_effects(cmd, g_state.reshadeEffectRtv, g_state.reshadeEffectRtv);

            if (g_state.ranReshadeTechniqueThisFrame)
            {
                g.glBindFramebuffer(GL_READ_FRAMEBUFFER, g_state.reshadeEffectFbo);
                g.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, g_state.hdrSceneFbo);
                g.glBlitFramebuffer(0, 0, g_state.fboW, g_state.fboH, 0, g_state.fboH, g_state.fboW, 0, GL_COLOR_BUFFER_BIT, GL_NEAREST);
            }

            if (scissor && g.glEnable) g.glEnable(GL_SCISSOR_TEST);
            g.glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(prevRead));
            g.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(prevDraw));
        }

        // 2. Clear physical FBO 0 before ReShade copies it for its Home overlay.
        WithFullClearState([] {
            auto& g = g_state.gl;
            GLint prevFbo = 0;
            GLfloat prevClear[4]{};
            g.glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &prevFbo);
            if (g.glGetFloatv) g.glGetFloatv(GL_COLOR_CLEAR_VALUE, prevClear);
            g.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
            if (g.glDrawBuffer) g.glDrawBuffer(GL_BACK);
            g.glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
            g.glClear(GL_COLOR_BUFFER_BIT);
            g.glClearColor(prevClear[0], prevClear[1], prevClear[2], prevClear[3]);
            g.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(prevFbo));
        });
    }

    void OnReshadePresent(reshade::api::effect_runtime* runtime)
    {
        if (runtime->get_device()->get_api() != reshade::api::device_api::opengl) return;
        EnsureGlProcsLoaded();
        RestoreAppViewportIfScaled();
        ++g_state.frameCounter;

        HWND hwnd = static_cast<HWND>(runtime->get_hwnd());
        auto desc = runtime->get_device()->get_resource_desc(runtime->get_back_buffer(0));
        const int w = static_cast<int>(desc.texture.width);
        const int h = static_cast<int>(desc.texture.height);
        g_state.hwnd = hwnd;
        g_state.width = w;
        g_state.height = h;

        omwhdr::fullscreen_guard::Update(hwnd, g_state.userHdrEnabled);
        if (g_state.frameCounter % 60 == 1)
            g_state.displayHdrActive = omwfg::D3D12StreamlinePresenter::IsDisplayHdrActive(hwnd);

        const bool useReshadeOverlay = g_state.reshadeOverlayOpen.load(std::memory_order_relaxed);
        const bool hdrOutput = g_state.sawTrueHdrThisFrame && g_state.displayHdrActive;

        // Keep ReShade / Lilium HDR color-space metadata synced with display HDR state so
        // Lilium doesn't fail/recompile on the 2D main menu before true_hdr.omwfx runs.
        if (g_state.displayHdrActive != g_state.reshadeHdrCspApplied)
            ApplyReshadeHdrColorSpace(runtime, g_state.displayHdrActive);

        // If omw_dlss_fsr was removed from F2 (or we're on the intro/main menu), invalidate stale FG inputs & debug views.
        omwfg::CameraMeta cam = g_state.upMetaRanThisFrame ? g_state.lastCam : omwfg::CameraMeta{};
        if (!g_state.upMetaRanThisFrame)
        {
            cam.fg.backend = g_state.lastCam.fg.backend;
            cam.fg.mode = 0;
            cam.fg.debugView = 0;
        }
        if (useReshadeOverlay)
            cam.fg.mode = 0;
        const GLuint fgDepthTex = g_state.upMetaRanThisFrame ? g_state.upDepthTex : 0;
        const GLuint fgMvecTex  = g_state.upMetaRanThisFrame ? g_state.upMvecTex  : 0;
        static bool s_savedFgBackendRead = false;
        if (!s_savedFgBackendRead)
        {
            s_savedFgBackendRead = true;
            g_state.lastCam.fg.backend = omwhdr::ReadSavedFgBackendFromShadersYaml();
            if (!g_state.upMetaRanThisFrame)
                cam.fg.backend = g_state.lastCam.fg.backend;
        }
        const int desiredBackend = cam.fg.backend;

        // Kick off / poll non-blocking D3D12 + Streamline initialization from frame 1 while OpenMW
        // renders the intro video natively into physical FBO 0 (zero freeze, zero black screen).
        bool presenterReady = false;
        if (w >= 160 && h >= 120)
            presenterReady = g_state.presenter.EnsureInitialized(hwnd, w, h, g_state.gl, g_state.addonDir, desiredBackend);

        if (presenterReady && g_state.virtualFboActive && EnsureVirtualFbos(w, h) && !g_state.virtualFboNeedsRender)
        {
            // When ReShade's Home overlay is open, capture it from FBO 0 into uiOverlayFbo so we
            // composite it directly over our live HDR10/SDR D3D12 output without ever leaving HDR.
            if (useReshadeOverlay && g_state.uiOverlayFbo && g_state.gl.glBlitFramebuffer)
            {
                InternalGuard guard;
                auto& g = g_state.gl;
                GLint prevRead = 0, prevDraw = 0;
                g.glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &prevRead);
                g.glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &prevDraw);
                const GLboolean scissor = g.glIsEnabled ? g.glIsEnabled(GL_SCISSOR_TEST) : GL_FALSE;
                if (scissor && g.glDisable) g.glDisable(GL_SCISSOR_TEST);
                g.glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
                g.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, g_state.uiOverlayFbo);
                g.glBlitFramebuffer(0, 0, w, h, 0, 0, g_state.fboW, g_state.fboH, GL_COLOR_BUFFER_BIT, GL_NEAREST);
                if (scissor && g.glEnable) g.glEnable(GL_SCISSOR_TEST);
                g.glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(prevRead));
                g.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(prevDraw));
            }

            const bool presented = g_state.presenter.PresentFrame(
                g_state.gl,
                g_state.hdrSceneTex,
                g_state.uiOverlayTex,
                fgDepthTex,
                fgMvecTex,
                useReshadeOverlay ? true : g_state.hasUiDrawsThisFrame,
                hdrOutput,
                200.0f,
                200.0f,
                cam,
                cam.fg,
                hdrOutput,
                useReshadeOverlay);

            if (presented)
            {
                // Reveal the hidden child HWND only AFTER a valid D3D12 frame has been presented!
                g_state.presenter.SetVisible(true);

                ++g_state.statsBaseFrames;
                auto now = Clock::now();
                double sec = std::chrono::duration<double>(now - g_state.lastStatsTime).count();
                if (sec >= 2.0)
                {
                    double baseFps = static_cast<double>(g_state.statsBaseFrames) / sec;
                    uint32_t presCount = g_state.presenter.LastPresentedCount();
                    char nrBuf[40]{};
                    if (g_state.presenter.IsDlssNrActive())
                        std::snprintf(nrBuf, sizeof(nrBuf), " | NR=ON (%.2fms)", g_state.presenter.LastDlssNrGpuMs());
                    omwhdr::LogInfo("[DLSS/FSR] base=%.1f FPS | FG=%s (mode=%d mult=%dx batch=%ux) | SR=%s (%dx%d->%dx%d, up=%llu/%llu)%s | mode=%s ui=%d",
                        baseFps,
                        g_state.presenter.ActiveBackendName(),
                        cam.fg.mode, cam.fg.multiplier, presCount,
                        g_state.upscalerActiveThisFrame ? g_state.presenter.ActiveUpscalerName() : "Off",
                        g_state.renderW, g_state.renderH, w, h,
                        static_cast<unsigned long long>(g_state.statsUpscaled),
                        static_cast<unsigned long long>(g_state.statsBaseFrames),
                        nrBuf,
                        hdrOutput ? "HDR10" : "SDR",
                        g_state.hasUiDrawsThisFrame ? 1 : 0);
                    g_state.lastStatsTime = now;
                    g_state.statsBaseFrames = 0;
                    g_state.statsUpscaled = 0;
                }
            }
        }

        // Copy clean tone-mapped SDR frame to FBO 0 so OpenMW save thumbnails, F12 screenshots,
        // and OBS/Discord window capture work cleanly (never black)!
        if (presenterReady && !useReshadeOverlay && g_state.virtualFboActive && !g_state.virtualFboNeedsRender && g_state.gl.glBlitFramebuffer)
        {
            InternalGuard guard;
            auto& g = g_state.gl;
            const GLuint srcFbo = (g_state.sawTrueHdrThisFrame && g_state.sdrReadFbo) ? g_state.sdrReadFbo : g_state.hdrSceneFbo;
            GLboolean prevScissor = g.glIsEnabled(GL_SCISSOR_TEST);
            if (prevScissor) g.glDisable(GL_SCISSOR_TEST);
            g.glBindFramebuffer(GL_READ_FRAMEBUFFER, srcFbo);
            g.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
            g.glBlitFramebuffer(0, 0, g_state.fboW, g_state.fboH, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
            if (prevScissor) g.glEnable(GL_SCISSOR_TEST);
        }

        // Reset per-frame tracking & clear UI overlay for next frame
        g_state.sawTrueHdrLastFrame = g_state.sawTrueHdrThisFrame;
        g_state.sawTrueHdrThisFrame = false;
        g_state.uiOverlayActive = false;
        g_state.hasUiDrawsThisFrame = false;
        g_state.sawUpscalerShaderLastFrame = g_state.sawUpscalerShaderThisFrame;
        g_state.sawUpscalerShaderThisFrame = false;
        g_state.upMetaRanThisFrame = false;
        g_state.upMetaPboPending = false;
        g_state.boundFboIsMainScene = false;
        g_state.boundFboIsFirstPerson = false;
        g_state.boundFboIsPingPong = false;
        g_state.boundDrawFbo = 0;
        g_state.primaryDepthObj = 0;
        g_state.primaryColorRbo = 0;
        g_state.firstPersonFbo = 0;
        g_state.firstPersonDrewThisFrame = false;
        g_state.fpDepthCapturedThisFrame = false;
        g_state.fboCache.clear();
        g_state.sceneColorTextures.clear();

        // Only divert FBO 0 into virtual HDR/UI FBOs once the D3D12 presenter is ready!
        if (presenterReady && w >= 160 && h >= 120 && EnsureVirtualFbos(w, h))
        {
            g_state.virtualFboActive = true;
            g_state.virtualFboNeedsRender = false;
            ClearUiOverlay();
            InternalGuard guard;
            g_state.gl.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, g_state.hdrSceneFbo);
            g_state.logicalBackbufferBound = true;
        }
        else
        {
            g_state.virtualFboActive = false;
            g_state.virtualFboNeedsRender = false;
            g_state.logicalBackbufferBound = false;
        }

        PrepareNextUpscalerFrame();
    }
}

extern "C" __declspec(dllexport) const char* NAME = "OpenMW DLSS & FSR (Super Resolution + Frame Generation)";
extern "C" __declspec(dllexport) const char* DESCRIPTION = "Standalone NVIDIA DLSS 4.5 / DLSS-G (2x-6x/Dynamic) + AMD FSR 4 / 3.1 SR & FG for OpenMW 0.51.0 (works in SDR or automatically in HDR10 with stock true_hdr.omwfx).";

BOOL APIENTRY DllMain(HMODULE hModule, DWORD fdwReason, LPVOID)
{
    if (fdwReason == DLL_PROCESS_ATTACH)
    {
        g_selfModule = hModule;
        if (!IsOpenMwProcess())
            return TRUE;

        wchar_t modPath[MAX_PATH * 2]{};
        GetModuleFileNameW(hModule, modPath, static_cast<DWORD>(std::size(modPath)));
        g_state.addonDir = std::filesystem::path(modPath).parent_path().wstring();

        omwhdr::InitLogging(false);
        omwhdr::LogInfo("OpenMW DLSS & FSR (SR + FG) loaded (shader: omw_dlss_fsr.omwfx | optional HDR10: stock true_hdr.omwfx)");

        if (!reshade::register_addon(hModule))
            return FALSE;

        reshade::register_event<reshade::addon_event::init_effect_runtime>(OnInitEffectRuntime);
        reshade::register_event<reshade::addon_event::destroy_effect_runtime>(OnDestroyEffectRuntime);
        reshade::register_event<reshade::addon_event::init_swapchain>(OnInitSwapchain);
        reshade::register_event<reshade::addon_event::destroy_swapchain>(OnDestroySwapchain);
        reshade::register_event<reshade::addon_event::create_resource>(OnCreateResource);
        reshade::register_event<reshade::addon_event::destroy_resource>(OnDestroyResource);
        reshade::register_event<reshade::addon_event::create_pipeline>(OnCreatePipeline);
        reshade::register_event<reshade::addon_event::init_pipeline>(OnInitPipeline);
        reshade::register_event<reshade::addon_event::destroy_pipeline>(OnDestroyPipeline);
        reshade::register_event<reshade::addon_event::bind_pipeline>(OnBindPipeline);
        reshade::register_event<reshade::addon_event::bind_viewports>(OnBindViewports);
        reshade::register_event<reshade::addon_event::bind_render_targets_and_depth_stencil>(OnBindRenderTargets);
        reshade::register_event<reshade::addon_event::draw>(OnDraw);
        reshade::register_event<reshade::addon_event::draw_indexed>(OnDrawIndexed);
        reshade::register_event<reshade::addon_event::present>(OnPresent);
        reshade::register_event<reshade::addon_event::reshade_render_technique>(OnRenderTechnique);
        reshade::register_event<reshade::addon_event::reshade_finish_effects>(OnReshadeFinishEffects);
        reshade::register_event<reshade::addon_event::reshade_open_overlay>(OnOpenOverlay);
        reshade::register_event<reshade::addon_event::reshade_present>(OnReshadePresent);
    }
    else if (fdwReason == DLL_PROCESS_DETACH)
    {
        if (IsOpenMwProcess())
        {
            g_state.presenter.Shutdown(nullptr, true);
            omwhdr::fullscreen_guard::Shutdown();
            reshade::unregister_addon(hModule);
            omwhdr::ShutdownLogging();
        }
    }
    return TRUE;
}
