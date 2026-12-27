#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "linux_log.hpp"
#include "vk_upscaler.hpp"
#include "omw_shader_patch.hpp"
#include "upscaler_shader_patch.hpp"

#include <GL/gl.h>
#include "omw_obj_mv_tracker.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifndef GL_FRAMEBUFFER
#define GL_FRAMEBUFFER                     0x8D40
#define GL_READ_FRAMEBUFFER                0x8CA8
#define GL_DRAW_FRAMEBUFFER                0x8CA9
#define GL_DRAW_FRAMEBUFFER_BINDING        0x8CA6
#define GL_READ_FRAMEBUFFER_BINDING        0x8CAA
#define GL_RENDERBUFFER                    0x8D41
#define GL_RENDERBUFFER_BINDING            0x8CA7
#define GL_RENDERBUFFER_WIDTH              0x8D42
#define GL_RENDERBUFFER_HEIGHT             0x8D43
#define GL_RENDERBUFFER_SAMPLES            0x8CAB
#define GL_COLOR_ATTACHMENT0               0x8CE0
#define GL_DEPTH_ATTACHMENT                0x8D00
#define GL_DEPTH_STENCIL_ATTACHMENT        0x821A
#define GL_DEPTH_STENCIL                   0x84F9
#define GL_DEPTH24_STENCIL8                0x88F0
#define GL_DEPTH32F_STENCIL8               0x8CAD
#define GL_UNSIGNED_INT_24_8               0x84FA
#define GL_FLOAT_32_UNSIGNED_INT_24_8_REV  0x8DAD
#define GL_FRAMEBUFFER_COMPLETE            0x8CD5
#define GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE 0x8CD0
#define GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME 0x8CD1
#define GL_RGBA16F                         0x881A
#define GL_RGB16F                          0x881B
#define GL_RG16F                           0x822F
#define GL_RGBA8                           0x8058
#define GL_HALF_FLOAT                      0x140B
#define GL_CLAMP_TO_EDGE                   0x812F
#define GL_TEXTURE0                        0x84C0
#define GL_ACTIVE_TEXTURE                  0x84E0
#define GL_TEXTURE_2D_MULTISAMPLE          0x9100
#define GL_TEXTURE_BINDING_2D_MULTISAMPLE  0x9104
#define GL_TEXTURE_SAMPLES                 0x9106
#define GL_CURRENT_PROGRAM                 0x8B8D
#define GL_SHADER_TYPE                     0x8B4F
#define GL_FRAGMENT_SHADER                 0x8B30
#define GL_VERTEX_SHADER                   0x8B31
#define GL_BLEND_DST_RGB                   0x80C8
#define GL_BLEND_SRC_RGB                   0x80C9
#define GL_BLEND_DST_ALPHA                 0x80CA
#define GL_BLEND_SRC_ALPHA                 0x80CB
#define GL_PIXEL_PACK_BUFFER               0x88EB
#define GL_PIXEL_PACK_BUFFER_BINDING       0x88ED
#define GL_STREAM_READ                     0x88E1
#define GL_READ_ONLY                       0x88B8
#define GL_TEXTURE_IMMUTABLE_FORMAT        0x912F
#define GL_TEXTURE_IMMUTABLE_LEVELS        0x82DF
#ifndef GL_RENDERBUFFER_INTERNAL_FORMAT
#define GL_RENDERBUFFER_INTERNAL_FORMAT    0x8D44
#endif
#endif
#ifndef GL_LIST_INDEX
#define GL_LIST_INDEX                      0x0B33
#endif

// Minimal SDL2, GLX, and EGL ABI declarations (no hard link dependency on SDL2/GLX/EGL).
extern "C" {
    struct SDL_Window;
    using SDL_GLContext = void*;
    using Uint8 = uint8_t;
    using Uint32 = uint32_t;
    using Sint32 = int32_t;
    using SDL_bool = int;

    struct SDL_WindowEvent
    {
        Uint32 type;
        Uint32 timestamp;
        Uint32 windowID;
        Uint8 event;
        Uint8 padding1;
        Uint8 padding2;
        Uint8 padding3;
        Sint32 data1;
        Sint32 data2;
    };

    union SDL_Event
    {
        Uint32 type;
        SDL_WindowEvent window;
        Uint8 padding[64];
    };

    using SDL_EventFilter = int (*)(void* userdata, SDL_Event* event);

    // GLX opaque types
    struct _XDisplay;
    using Display = _XDisplay;
    using GLXDrawable = unsigned long;
    using GLXContext = void*;

    // EGL opaque types
    using EGLDisplay = void*;
    using EGLSurface = void*;
    using EGLContext = void*;
    using EGLBoolean = unsigned int;
}

namespace
{
    using Clock = std::chrono::steady_clock;

    constexpr float kUnifiedMetaMagic = 20260401.0f;

    constexpr Uint32 kSdlWindowOpenGl = 0x00000002u;
    constexpr Uint32 kSdlWindowHidden = 0x00000008u;
    constexpr Uint32 kSdlWindowVulkan = 0x10000000u;

    constexpr Uint32 kSdlQuit = 0x100u;
    constexpr Uint32 kSdlWindowEvent = 0x200u;
    constexpr Uint8 kSdlWindowEventResized = 5u;
    constexpr Uint8 kSdlWindowEventSizeChanged = 6u;
    constexpr Uint8 kSdlWindowEventClose = 14u;

    struct FboClassification
    {
        bool isMainScene = false;
        bool isMainSceneColor = false;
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
        GLint projMatLoc = -1;
        GLint viewMatLoc = -1;
        GLint invViewMatLoc = -1;
        GLint mvModeLoc = -1;
        GLint prevMvpLoc = -1;
        GLint prevPosAttrLoc = -1;
        float cachedMvMode = 0.0f;
        bool writesObjMvFrag = false;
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
    };

    struct UnifiedMetaData
    {
        omwlinux::CameraMeta cam{};
        omwlinux::UpscalerSettings up{};
        bool hasUnifiedFg = false;
    };

    struct RealFuncs
    {
        // SDL2
        SDL_Window* (*SDL_CreateWindow)(const char*, int, int, int, int, Uint32) = nullptr;
        void (*SDL_DestroyWindow)(SDL_Window*) = nullptr;
        Uint32 (*SDL_GetWindowFlags)(SDL_Window*) = nullptr;
        Uint32 (*SDL_GetWindowID)(SDL_Window*) = nullptr;
        void (*SDL_GetWindowSize)(SDL_Window*, int*, int*) = nullptr;
        void (*SDL_SetWindowSize)(SDL_Window*, int, int) = nullptr;
        void (*SDL_AddEventWatch)(SDL_EventFilter, void*) = nullptr;
        int (*SDL_PushEvent)(SDL_Event*) = nullptr;
        SDL_GLContext (*SDL_GL_CreateContext)(SDL_Window*) = nullptr;
        void (*SDL_GL_DeleteContext)(SDL_GLContext) = nullptr;
        int (*SDL_GL_MakeCurrent)(SDL_Window*, SDL_GLContext) = nullptr;
        void (*SDL_GL_SwapWindow)(SDL_Window*) = nullptr;
        int (*SDL_GL_SetSwapInterval)(int) = nullptr;
        void (*SDL_GL_GetDrawableSize)(SDL_Window*, int*, int*) = nullptr;
        void* (*SDL_GL_GetProcAddress)(const char*) = nullptr;
        SDL_bool (*SDL_Vulkan_GetInstanceExtensions)(SDL_Window*, unsigned int*, const char**) = nullptr;
        SDL_bool (*SDL_Vulkan_CreateSurface)(SDL_Window*, VkInstance, VkSurfaceKHR*) = nullptr;
        void (*SDL_Vulkan_GetDrawableSize)(SDL_Window*, int*, int*) = nullptr;

        // GLX / EGL
        void* (*glXGetProcAddress)(const GLubyte*) = nullptr;
        void* (*glXGetProcAddressARB)(const GLubyte*) = nullptr;
        void (*glXSwapBuffers)(Display*, GLXDrawable) = nullptr;
        int (*glXMakeCurrent)(Display*, GLXDrawable, GLXContext) = nullptr;
        void (*glXDestroyContext)(Display*, GLXContext) = nullptr;

        void* (*eglGetProcAddress)(const char*) = nullptr;
        EGLBoolean (*eglSwapBuffers)(EGLDisplay, EGLSurface) = nullptr;
        EGLBoolean (*eglMakeCurrent)(EGLDisplay, EGLSurface, EGLSurface, EGLContext) = nullptr;
        EGLBoolean (*eglDestroyContext)(EGLDisplay, EGLContext) = nullptr;

        // Core & Extension GL
        void (*glTexStorage2D)(GLenum, GLsizei, GLenum, GLsizei, GLsizei) = nullptr;
        void (*glRenderbufferStorageMultisample)(GLenum, GLsizei, GLenum, GLsizei, GLsizei) = nullptr;
        void (*glFramebufferRenderbuffer)(GLenum, GLenum, GLenum, GLuint) = nullptr;
        void (*glFramebufferTexture)(GLenum, GLenum, GLuint, GLint) = nullptr;
        void (*glFramebufferTextureLayer)(GLenum, GLenum, GLuint, GLint, GLint) = nullptr;
        void (*glDrawBuffer)(GLenum) = nullptr;
        void (*glReadBuffer)(GLenum) = nullptr;
        void (*glShaderSource)(GLuint, GLsizei, const GLchar* const*, const GLint*) = nullptr;
        void (*glCompileShader)(GLuint) = nullptr;
        void (*glGetShaderiv)(GLuint, GLenum, GLint*) = nullptr;
        void (*glAttachShader)(GLuint, GLuint) = nullptr;
        void (*glLinkProgram)(GLuint) = nullptr;
        void (*glUseProgram)(GLuint) = nullptr;
        void (*glDeleteProgram)(GLuint) = nullptr;
        void (*glDeleteShader)(GLuint) = nullptr;
        void (*glDrawArrays)(GLenum, GLint, GLsizei) = nullptr;
        void (*glDrawElements)(GLenum, GLsizei, GLenum, const void*) = nullptr;
        void (*glDrawElementsBaseVertex)(GLenum, GLsizei, GLenum, const void*, GLint) = nullptr;
        void (*glDrawRangeElements)(GLenum, GLuint, GLuint, GLsizei, GLenum, const void*) = nullptr;
        void (*glDrawArraysInstanced)(GLenum, GLint, GLsizei, GLsizei) = nullptr;
        void (*glDrawElementsInstanced)(GLenum, GLsizei, GLenum, const void*, GLsizei) = nullptr;
        void (*glBlendFuncSeparate)(GLenum, GLenum, GLenum, GLenum) = nullptr;
        GLint (*glGetUniformLocation)(GLuint, const GLchar*) = nullptr;
        void (*glGetUniformiv)(GLuint, GLint, GLint*) = nullptr;
        void (*glGetUniformfv)(GLuint, GLint, GLfloat*) = nullptr;
        void (*glUniform1i)(GLint, GLint) = nullptr;
        void (*glUniform1f)(GLint, GLfloat) = nullptr;
        void (*glUniform2f)(GLint, GLfloat, GLfloat) = nullptr;
        void (*glClear)(GLbitfield) = nullptr;
        void (*glClearColor)(GLclampf, GLclampf, GLclampf, GLclampf) = nullptr;
        void (*glColorMask)(GLboolean, GLboolean, GLboolean, GLboolean) = nullptr;
        void (*glDepthMask)(GLboolean) = nullptr;
        void (*glViewport)(GLint, GLint, GLsizei, GLsizei) = nullptr;
        void (*glScissor)(GLint, GLint, GLsizei, GLsizei) = nullptr;
        void (*glGetBooleanv)(GLenum, GLboolean*) = nullptr;
        void (*glGetFloatv)(GLenum, GLfloat*) = nullptr;
        void (*glGetTexParameteriv)(GLenum, GLenum, GLint*) = nullptr;
        void (*glNewList)(GLuint, GLenum) = nullptr;
        void (*glEndList)(void) = nullptr;
        void (*glCallList)(GLuint) = nullptr;
        void (*glMatrixMode)(GLenum) = nullptr;
        void (*glLoadIdentity)(void) = nullptr;
        void (*glLoadMatrixf)(const GLfloat*) = nullptr;
        void (*glLoadMatrixd)(const GLdouble*) = nullptr;
        void (*glMultMatrixf)(const GLfloat*) = nullptr;
        void (*glMultMatrixd)(const GLdouble*) = nullptr;
        void (*glPushMatrix)(void) = nullptr;
        void (*glPopMatrix)(void) = nullptr;
        void (*glVertexPointer)(GLint, GLenum, GLsizei, const void*) = nullptr;
        void (*glBufferSubData)(GLenum, GLsizeiptr, GLsizeiptr, const void*) = nullptr;
        void (*glCopyBufferSubData)(GLenum, GLenum, GLsizeiptr, GLsizeiptr, GLsizeiptr) = nullptr;
        void (*glClearBufferfv)(GLenum, GLint, const GLfloat*) = nullptr;
        void (*glDisablei)(GLenum, GLuint) = nullptr;
        void (*glColorMaski)(GLuint, GLboolean, GLboolean, GLboolean, GLboolean) = nullptr;
        void (*glVertexAttribPointer)(GLuint, GLint, GLenum, GLboolean, GLsizei, const void*) = nullptr;
        void (*glEnableVertexAttribArray)(GLuint) = nullptr;
        void (*glDisableVertexAttribArray)(GLuint) = nullptr;
        GLint (*glGetAttribLocation)(GLuint, const GLchar*) = nullptr;
        void (*glUniformMatrix4fv)(GLint, GLsizei, GLboolean, const GLfloat*) = nullptr;

        omwlinux::GlInteropProcs interop{};
    };

    struct State
    {
        std::mutex mutex;
        bool initialized = false;
        bool isTargetProcess = false;
        bool eventWatchRegistered = false;
        bool vulkanWindowDisabled = false;
        bool glLoaded = false;
        bool inInternal = false;

        RealFuncs real{};
        omwlinux::VkUpscalerEngine engine;

        // Visible Vulkan SDL_Window* -> Hidden OpenGL SDL_Window*
        std::unordered_map<SDL_Window*, SDL_Window*> visToHidden;
        std::unordered_map<Uint32, SDL_Window*> idToVisWin;
        std::unordered_set<SDL_Window*> initialViewportDone;
        SDL_Window* activeVisWin = nullptr;
        int swapInterval = 1;
        int initFailures = 0;

        int width = 0;
        int height = 0;
        std::atomic<int> liveW{ 0 };
        std::atomic<int> liveH{ 0 };

        // Virtual scene + UI FBOs (windowed Vulkan mode)
        GLuint hdrSceneFbo = 0;
        GLuint hdrSceneTex = 0;
        GLuint uiOverlayFbo = 0;
        GLuint uiOverlayTex = 0;
        GLuint depthRbo = 0;
        int fboW = 0;
        int fboH = 0;

        GLuint logicalDrawFbo = 0;
        GLuint logicalReadFbo = 0;
        GLuint currentProgram = 0;
        bool virtualFboActive = false;
        bool sawTrueHdrThisFrame = false;
        bool sawTrueHdrLastFrame = false;
        bool trueHdrOutputsLinearThisFrame = false;
        bool uiOverlayActive = false;
        bool hasUiDrawsThisFrame = false;
        bool emissiveBoostEnabled = false;
        float scenePaperWhiteNits = 203.0f;
        float uiPaperWhiteNits = 200.0f;
        bool uiGamma22Decode = true;

        // Upscaler + FG pass tracking (matching Windows reshade_addon.cpp)
        uint64_t frameCounter = 0;
        uint64_t upgradedCount = 0;
        int renderW = 0;
        int renderH = 0;
        float jitterPxX = 0.0f;
        float jitterPxY = 0.0f;
        float jitterNdcX = 0.0f;
        float jitterNdcY = 0.0f;
        float mipLodBias = 0.0f;
        float exactMipLodBias = 0.0f;

        bool upscalerActiveThisFrame = false;
        bool objMvActiveThisFrame = false;
        bool sawUpscalerShaderLastFrame = false;
        bool sawUpscalerShaderThisFrame = false;
        bool upMetaRanThisFrame = false;

        GLint appVpX = 0;
        GLint appVpY = 0;
        GLsizei appVpW = 0;
        GLsizei appVpH = 0;
        bool viewportCurrentlyScaled = false;
        bool needFullViewportRestore = false;
        bool boundFboIsMainScene = false;
        bool boundFboIsMainSceneColor = false;
        bool boundFboIsFirstPerson = false;
        bool boundFboIsPingPong = false;
        int  boundFboSamples = 1;
        bool inDisplayList = false;
        bool warnedTrueHdrOrder = false;
        uint64_t displayListSkipCount = 0;

        // Per-object rigid & CPU-skinned motion vectors (shared with Windows Standalone)
        omwmv::GlApi objMvGl{};
        omwmv::ObjMvTracker objMv;
        bool   objMvUnitDirty = false;
        GLint  objMvSavedTex = 0;
        GLenum appActiveTexUnit = GL_TEXTURE0;
        bool   appActiveTexUnitKnown = false;
        bool   appTouchedObjMvUnit = false;
        bool   appTouchedFpDepthUnit = false;
        std::unordered_set<GLuint> objMvFragShaders;
        std::unordered_set<GLuint> objMvFragPrograms;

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
        std::unordered_map<GLuint, FpDepthUniforms> depthPrograms;

        omwlinux::CameraMeta lastCam{};
        omwlinux::UpscalerSettings activeUpSettings{};

        // Shader & program classification sets
        std::unordered_set<GLuint> trueHdrShaders;
        std::unordered_map<GLuint, omwhdr::TrueHdrStatics> trueHdrShaderStatics;
        std::unordered_set<GLuint> upMetaShaders;
        std::unordered_set<GLuint> upColorShaders;
        std::unordered_set<GLuint> upDepthShaders;
        std::unordered_set<GLuint> upMvecShaders;
        std::unordered_set<GLuint> upOutputShaders;

        std::unordered_set<GLuint> trueHdrPrograms;
        std::unordered_map<GLuint, omwhdr::TrueHdrStatics> trueHdrProgramStatics;
        std::unordered_map<GLuint, GLint> trueHdrEmissiveToggleLoc;
        std::unordered_map<GLuint, GLint> trueHdrSdrOutputLoc;
        std::unordered_map<GLuint, GLint> trueHdrUiNitsLoc;
        std::unordered_map<GLuint, GLint> trueHdrGamma22Loc;
        std::unordered_map<GLuint, GLint> emissiveUniformLoc;
        std::unordered_map<GLuint, GLint> starUniformLoc;

        std::unordered_map<GLuint, SceneUniforms> scenePrograms;
        std::unordered_map<GLuint, GLint> luminancePrograms;
        std::unordered_map<GLuint, PreUpPostUniforms> preUpPostPrograms;
        std::unordered_map<GLuint, MvecUniforms> mvecPrograms;
        std::unordered_set<GLuint> specialPrograms;
        std::unordered_set<GLuint> upMetaPrograms;
        std::unordered_set<GLuint> upColorPrograms;
        std::unordered_set<GLuint> upDepthPrograms;
        std::unordered_set<GLuint> upMvecPrograms;
        std::unordered_set<GLuint> upOutputPrograms;

        std::unordered_map<GLuint, FboClassification> fboCache;
        std::unordered_set<GLuint> sceneColorTextures;
        std::unordered_set<GLuint> pingPongColorTextures;

        GLuint upMetaTex = 0;
        GLuint upColorTex = 0;
        GLuint upDepthTex = 0;
        GLuint upMvecTex = 0;
        int upMetaTexWidth = 20;
        GLuint upMetaPbo = 0;
        bool upMetaPboPending = false;

        // Scratch FBOs/textures to upscale bound Unit_Depth (2) & Unit_Normals (4)
        GLuint auxSrcFbo = 0;
        GLuint auxDstFbo = 0;
        GLuint auxDepthTex = 0;
        GLint auxDepthFmt = 0;
        GLuint auxNormTex = 0;
        GLint auxNormFmt = 0;
        int auxW = 0;
        int auxH = 0;

        Clock::time_point lastUpFrameTime = Clock::now();
        Clock::time_point lastPresFrameTime = Clock::now();
        Clock::time_point lastStatsTime = Clock::now();
        uint64_t statsBaseFrames = 0;
        uint64_t statsUpscaled = 0;

        GLuint ActiveVirtualDrawFbo() const
        {
            if (!virtualFboActive || hdrSceneFbo == 0)
                return 0;
            return (uiOverlayActive && uiOverlayFbo != 0) ? uiOverlayFbo : hdrSceneFbo;
        }
    };

    State& S()
    {
        static State* s = new State();
        return *s;
    }

    struct InternalGuard
    {
        bool prev;
        InternalGuard() : prev(S().inInternal) { S().inInternal = true; }
        ~InternalGuard() { S().inInternal = prev; }
    };

    bool CheckIsTargetProcess()
    {
        if (const char* force = std::getenv("OPENMW_DLSS_FSR_FORCE"); force && force[0] == '1')
            return true;
        char buf[4096]{};
        ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
        if (n <= 0)
            return false;
        buf[n] = '\0';
        std::string name = std::filesystem::path(buf).filename().string();
        if (name != "openmw" &&
            name != ".openmw-wrapped" &&
            name != "openmw-wrapped" &&
            name != "test_linux_upscaler")
        {
            return false;
        }
        // Skip non-rendering helper / crash-catcher invocations so they never truncate the active log.
        if (FILE* f = std::fopen("/proc/self/cmdline", "rb"))
        {
            char cmd[4096]{};
            size_t len = std::fread(cmd, 1, sizeof(cmd) - 1, f);
            std::fclose(f);
            size_t pos = 0;
            while (pos < len)
            {
                const char* arg = cmd + pos;
                if (std::strcmp(arg, "--version") == 0 ||
                    std::strcmp(arg, "--help") == 0 ||
                    std::strstr(arg, "crash") != nullptr)
                {
                    return false;
                }
                pos += std::strlen(arg) + 1;
            }
        }
        return true;
    }

    template <typename T>
    T ResolveNextOrLib(T& cache, const char* name, const char* libA = nullptr, const char* libB = nullptr)
    {
        if (cache)
            return cache;
        void* p = dlsym(RTLD_NEXT, name);
        if (!p && libA)
        {
            if (void* h = dlopen(libA, RTLD_LAZY | RTLD_NOLOAD))
                p = dlsym(h, name);
        }
        if (!p && libB)
        {
            if (void* h = dlopen(libB, RTLD_LAZY | RTLD_NOLOAD))
                p = dlsym(h, name);
        }
        if (p)
            cache = reinterpret_cast<T>(p);
        return cache;
    }

    template <typename T>
    T ResolveSdl(T& cache, const char* name)
    {
        return ResolveNextOrLib(cache, name, "libSDL2-2.0.so.0", "libSDL2.so");
    }

    template <typename T>
    T ResolveGlCore(T& cache, const char* name)
    {
        if (cache)
            return cache;
        void* p = dlsym(RTLD_NEXT, name);
        if (!p && S().real.SDL_GL_GetProcAddress)
            p = S().real.SDL_GL_GetProcAddress(name);
        if (!p)
        {
            if (void* h = dlopen("libGL.so.1", RTLD_LAZY | RTLD_NOLOAD))
                p = dlsym(h, name);
        }
        if (!p)
        {
            if (void* h = dlopen("libOpenGL.so.0", RTLD_LAZY | RTLD_NOLOAD))
                p = dlsym(h, name);
        }
        if (p)
            cache = reinterpret_cast<T>(p);
        return cache;
    }

    void* ResolveGlExt(const char* name)
    {
        if (auto sdlGetProc = ResolveSdl(S().real.SDL_GL_GetProcAddress, "SDL_GL_GetProcAddress"))
        {
            if (void* p = sdlGetProc(name))
                return p;
        }
        if (auto glxGetProc = ResolveNextOrLib(S().real.glXGetProcAddress, "glXGetProcAddress", "libGLX.so.0", "libGL.so.1"))
        {
            if (void* p = glxGetProc(reinterpret_cast<const GLubyte*>(name)))
                return p;
        }
        if (auto eglGetProc = ResolveNextOrLib(S().real.eglGetProcAddress, "eglGetProcAddress", "libEGL.so.1", nullptr))
        {
            if (void* p = eglGetProc(name))
                return p;
        }
        return dlsym(RTLD_NEXT, name);
    }

    void EnsureBootstrap()
    {
        if (S().initialized)
            return;
        S().initialized = true;
        S().isTargetProcess = CheckIsTargetProcess();
        if (S().isTargetProcess)
        {
            const char* wlDisp = std::getenv("WAYLAND_DISPLAY");
            const char* sdlDrv = std::getenv("SDL_VIDEODRIVER");
            const char* gsDisp = std::getenv("GAMESCOPE_WAYLAND_DISPLAY");
            const char* desk = std::getenv("XDG_CURRENT_DESKTOP");
            const bool inGamescope = (gsDisp && gsDisp[0] != '\0') ||
                                     (desk && std::strcmp(desk, "gamescope") == 0);
            if (!inGamescope && wlDisp && wlDisp[0] != '\0' && (!sdlDrv || sdlDrv[0] == '\0'))
            {
                setenv("SDL_VIDEODRIVER", "wayland", 0);
                omwhdr::LogInfo("[Linux] Auto-selected SDL_VIDEODRIVER=wayland for native Wayland Vulkan surface.");
            }
            omwhdr::LogInfo("OpenMW DLSS & FSR Linux LD_PRELOAD loaded (ReShade-free, native Vulkan NGX + AMD FidelityFX 3.1.4)");
        }
    }

    void EnsureGlExtensions()
    {
        if (S().glLoaded)
            return;

        auto load = [&](auto& dst, const char* primary, const char* fallback = nullptr) {
            if (dst) return;
            void* p = ResolveGlExt(primary);
            if (!p && fallback) p = ResolveGlExt(fallback);
            dst = reinterpret_cast<std::remove_reference_t<decltype(dst)>>(p);
        };

        auto& g = S().real.interop;
        ResolveGlCore(g.glGenTextures, "glGenTextures");
        ResolveGlCore(g.glDeleteTextures, "glDeleteTextures");
        ResolveGlCore(g.glBindTexture, "glBindTexture");
        ResolveGlCore(g.glTexImage2D, "glTexImage2D");
        ResolveGlCore(g.glTexSubImage2D, "glTexSubImage2D");
        ResolveGlCore(g.glTexParameteri, "glTexParameteri");
        ResolveGlCore(g.glGetTexImage, "glGetTexImage");
        ResolveGlCore(g.glGetTexLevelParameteriv, "glGetTexLevelParameteriv");
        ResolveGlCore(g.glGetIntegerv, "glGetIntegerv");
        ResolveGlCore(g.glGetString, "glGetString");
        ResolveGlCore(g.glGetError, "glGetError");
        ResolveGlCore(g.glFlush, "glFlush");
        ResolveGlCore(g.glFinish, "glFinish");
        ResolveGlCore(g.glReadPixels, "glReadPixels");
        ResolveGlCore(g.glPixelStorei, "glPixelStorei");
        ResolveGlCore(g.glIsEnabled, "glIsEnabled");
        ResolveGlCore(g.glEnable, "glEnable");
        ResolveGlCore(g.glDisable, "glDisable");

        ResolveGlCore(S().real.glDrawArrays, "glDrawArrays");
        ResolveGlCore(S().real.glDrawElements, "glDrawElements");
        ResolveGlCore(S().real.glDrawBuffer, "glDrawBuffer");
        ResolveGlCore(S().real.glReadBuffer, "glReadBuffer");
        ResolveGlCore(S().real.glClear, "glClear");
        ResolveGlCore(S().real.glClearColor, "glClearColor");
        ResolveGlCore(S().real.glColorMask, "glColorMask");
        ResolveGlCore(S().real.glDepthMask, "glDepthMask");
        ResolveGlCore(S().real.glViewport, "glViewport");
        ResolveGlCore(S().real.glScissor, "glScissor");
        ResolveGlCore(S().real.glGetBooleanv, "glGetBooleanv");
        ResolveGlCore(S().real.glGetFloatv, "glGetFloatv");
        ResolveGlCore(S().real.glGetTexParameteriv, "glGetTexParameteriv");
        ResolveGlCore(S().real.glNewList, "glNewList");
        ResolveGlCore(S().real.glEndList, "glEndList");
        ResolveGlCore(S().real.glCallList, "glCallList");
        ResolveGlCore(S().real.glMatrixMode, "glMatrixMode");
        ResolveGlCore(S().real.glLoadIdentity, "glLoadIdentity");
        ResolveGlCore(S().real.glLoadMatrixf, "glLoadMatrixf");
        ResolveGlCore(S().real.glLoadMatrixd, "glLoadMatrixd");
        ResolveGlCore(S().real.glMultMatrixf, "glMultMatrixf");
        ResolveGlCore(S().real.glMultMatrixd, "glMultMatrixd");
        ResolveGlCore(S().real.glPushMatrix, "glPushMatrix");
        ResolveGlCore(S().real.glPopMatrix, "glPopMatrix");
        ResolveGlCore(S().real.glVertexPointer, "glVertexPointer");

        load(g.glGetStringi, "glGetStringi");
        load(g.glActiveTexture, "glActiveTexture", "glActiveTextureARB");
        load(g.glGenFramebuffers, "glGenFramebuffers", "glGenFramebuffersEXT");
        load(g.glDeleteFramebuffers, "glDeleteFramebuffers", "glDeleteFramebuffersEXT");
        load(g.glBindFramebuffer, "glBindFramebuffer", "glBindFramebufferEXT");
        load(g.glFramebufferTexture2D, "glFramebufferTexture2D", "glFramebufferTexture2DEXT");
        load(g.glCheckFramebufferStatus, "glCheckFramebufferStatus", "glCheckFramebufferStatusEXT");
        load(g.glGetFramebufferAttachmentParameteriv, "glGetFramebufferAttachmentParameteriv", "glGetFramebufferAttachmentParameterivEXT");
        load(g.glBlitFramebuffer, "glBlitFramebuffer", "glBlitFramebufferEXT");
        load(g.glDrawBuffers, "glDrawBuffers", "glDrawBuffersARB");

        load(g.glGenRenderbuffers, "glGenRenderbuffers", "glGenRenderbuffersEXT");
        load(g.glDeleteRenderbuffers, "glDeleteRenderbuffers", "glDeleteRenderbuffersEXT");
        load(g.glBindRenderbuffer, "glBindRenderbuffer", "glBindRenderbufferEXT");
        load(g.glRenderbufferStorage, "glRenderbufferStorage", "glRenderbufferStorageEXT");
        load(g.glGetRenderbufferParameteriv, "glGetRenderbufferParameteriv", "glGetRenderbufferParameterivEXT");

        load(g.glGenBuffers, "glGenBuffers", "glGenBuffersARB");
        load(g.glDeleteBuffers, "glDeleteBuffers", "glDeleteBuffersARB");
        load(g.glBindBuffer, "glBindBuffer", "glBindBufferARB");
        load(g.glBufferData, "glBufferData", "glBufferDataARB");
        load(g.glMapBuffer, "glMapBuffer", "glMapBufferARB");
        load(g.glUnmapBuffer, "glUnmapBuffer", "glUnmapBufferARB");

        load(g.glGetUnsignedBytevEXT, "glGetUnsignedBytevEXT");
        load(g.glGetUnsignedBytei_vEXT, "glGetUnsignedBytei_vEXT");
        load(g.glCreateMemoryObjectsEXT, "glCreateMemoryObjectsEXT");
        load(g.glDeleteMemoryObjectsEXT, "glDeleteMemoryObjectsEXT");
        load(g.glImportMemoryFdEXT, "glImportMemoryFdEXT");
        load(g.glTexStorageMem2DEXT, "glTexStorageMem2DEXT");
        load(g.glMemoryObjectParameterivEXT, "glMemoryObjectParameterivEXT");

        load(g.glGenSemaphoresEXT, "glGenSemaphoresEXT");
        load(g.glDeleteSemaphoresEXT, "glDeleteSemaphoresEXT");
        load(g.glImportSemaphoreFdEXT, "glImportSemaphoreFdEXT");
        load(g.glSignalSemaphoreEXT, "glSignalSemaphoreEXT");
        load(g.glWaitSemaphoreEXT, "glWaitSemaphoreEXT");

        load(S().real.glTexStorage2D, "glTexStorage2D");
        load(S().real.glRenderbufferStorageMultisample, "glRenderbufferStorageMultisample", "glRenderbufferStorageMultisampleEXT");
        load(S().real.glFramebufferRenderbuffer, "glFramebufferRenderbuffer", "glFramebufferRenderbufferEXT");
        load(S().real.glFramebufferTexture, "glFramebufferTexture", "glFramebufferTextureARB");
        load(S().real.glFramebufferTextureLayer, "glFramebufferTextureLayer", "glFramebufferTextureLayerEXT");
        load(S().real.glShaderSource, "glShaderSource");
        load(S().real.glCompileShader, "glCompileShader");
        load(S().real.glGetShaderiv, "glGetShaderiv");
        load(S().real.glAttachShader, "glAttachShader");
        load(S().real.glLinkProgram, "glLinkProgram");
        load(S().real.glUseProgram, "glUseProgram");
        load(S().real.glDeleteProgram, "glDeleteProgram");
        load(S().real.glDeleteShader, "glDeleteShader");
        load(S().real.glDrawElementsBaseVertex, "glDrawElementsBaseVertex");
        load(S().real.glDrawRangeElements, "glDrawRangeElements");
        load(S().real.glDrawArraysInstanced, "glDrawArraysInstanced", "glDrawArraysInstancedARB");
        load(S().real.glDrawElementsInstanced, "glDrawElementsInstanced", "glDrawElementsInstancedARB");
        load(S().real.glBlendFuncSeparate, "glBlendFuncSeparate", "glBlendFuncSeparateEXT");
        load(S().real.glGetUniformLocation, "glGetUniformLocation");
        load(S().real.glGetUniformiv, "glGetUniformiv");
        load(S().real.glGetUniformfv, "glGetUniformfv");
        load(S().real.glUniform1i, "glUniform1i");
        load(S().real.glUniform1f, "glUniform1f");
        load(S().real.glUniform2f, "glUniform2f");
        load(S().real.glBufferSubData, "glBufferSubData", "glBufferSubDataARB");
        load(S().real.glCopyBufferSubData, "glCopyBufferSubData");
        load(S().real.glClearBufferfv, "glClearBufferfv");
        load(S().real.glDisablei, "glDisablei", "glDisableIndexedEXT");
        load(S().real.glColorMaski, "glColorMaski", "glColorMaskIndexedEXT");
        load(S().real.glVertexAttribPointer, "glVertexAttribPointer", "glVertexAttribPointerARB");
        load(S().real.glEnableVertexAttribArray, "glEnableVertexAttribArray", "glEnableVertexAttribArrayARB");
        load(S().real.glDisableVertexAttribArray, "glDisableVertexAttribArray", "glDisableVertexAttribArrayARB");
        load(S().real.glGetAttribLocation, "glGetAttribLocation", "glGetAttribLocationARB");
        load(S().real.glUniformMatrix4fv, "glUniformMatrix4fv", "glUniformMatrix4fvARB");

        auto& m = S().objMvGl;
        m.glGenTextures = g.glGenTextures;
        m.glDeleteTextures = g.glDeleteTextures;
        m.glBindTexture = g.glBindTexture;
        m.glTexImage2D = g.glTexImage2D;
        m.glTexParameteri = g.glTexParameteri;
        m.glGenRenderbuffers = g.glGenRenderbuffers;
        m.glDeleteRenderbuffers = g.glDeleteRenderbuffers;
        m.glBindRenderbuffer = g.glBindRenderbuffer;
        m.glRenderbufferStorageMultisample = S().real.glRenderbufferStorageMultisample;
        m.glGenFramebuffers = g.glGenFramebuffers;
        m.glDeleteFramebuffers = g.glDeleteFramebuffers;
        m.glBindFramebuffer = g.glBindFramebuffer;
        m.glFramebufferTexture2D = g.glFramebufferTexture2D;
        m.glFramebufferRenderbuffer = S().real.glFramebufferRenderbuffer;
        m.glCheckFramebufferStatus = g.glCheckFramebufferStatus;
        m.glBlitFramebuffer = g.glBlitFramebuffer;
        m.glDrawBuffers = g.glDrawBuffers;
        m.glClearBufferfv = S().real.glClearBufferfv;
        m.glDisablei = S().real.glDisablei;
        m.glColorMaski = S().real.glColorMaski;
        m.glGenBuffers = g.glGenBuffers;
        m.glDeleteBuffers = g.glDeleteBuffers;
        m.glBindBuffer = g.glBindBuffer;
        m.glBufferData = g.glBufferData;
        m.glCopyBufferSubData = S().real.glCopyBufferSubData;
        m.glVertexAttribPointer = S().real.glVertexAttribPointer;
        m.glEnableVertexAttribArray = S().real.glEnableVertexAttribArray;
        m.glDisableVertexAttribArray = S().real.glDisableVertexAttribArray;
        m.glUniform1f = S().real.glUniform1f;
        m.glUniformMatrix4fv = S().real.glUniformMatrix4fv;
        m.glGetIntegerv = g.glGetIntegerv;
        m.glIsEnabled = g.glIsEnabled;
        m.glDisable = g.glDisable;
        m.glEnable = g.glEnable;
        m.glScissor = S().real.glScissor;

        S().glLoaded = true;
    }

    void QueryVisibleDrawableSize(SDL_Window* visWin, int& outW, int& outH)
    {
        outW = 0;
        outH = 0;
        if (!visWin)
            return;
        if (auto vkDrawable = ResolveSdl(S().real.SDL_Vulkan_GetDrawableSize, "SDL_Vulkan_GetDrawableSize"))
            vkDrawable(visWin, &outW, &outH);
        if (outW <= 0 || outH <= 0)
        {
            if (auto winSize = ResolveSdl(S().real.SDL_GetWindowSize, "SDL_GetWindowSize"))
                winSize(visWin, &outW, &outH);
        }
    }

    int OnSdlEventWatch(void*, SDL_Event* ev)
    {
        if (!ev || ev->type != kSdlWindowEvent)
            return 1;
        SDL_Window* visWin = nullptr;
        size_t trackedCount = 0;
        {
            std::lock_guard<std::mutex> lock(S().mutex);
            auto it = S().idToVisWin.find(ev->window.windowID);
            if (it != S().idToVisWin.end())
                visWin = it->second;
            trackedCount = S().visToHidden.size();
        }
        if (!visWin)
            return 1;

        if (ev->window.event == kSdlWindowEventClose && trackedCount == 1)
        {
            if (auto pushEv = ResolveSdl(S().real.SDL_PushEvent, "SDL_PushEvent"))
            {
                SDL_Event q{};
                q.type = kSdlQuit;
                pushEv(&q);
            }
        }
        else if (ev->window.event == kSdlWindowEventResized || ev->window.event == kSdlWindowEventSizeChanged)
        {
            int dw = 0, dh = 0;
            QueryVisibleDrawableSize(visWin, dw, dh);
            if (dw < 64 || dh < 64) { dw = ev->window.data1; dh = ev->window.data2; }
            if (dw >= 64 && dh >= 64)
            {
                S().liveW.store(dw, std::memory_order_relaxed);
                S().liveH.store(dh, std::memory_order_relaxed);
            }
        }
        return 1;
    }

    SDL_Window* FindHiddenWindow(SDL_Window* visWin)
    {
        std::lock_guard<std::mutex> lock(S().mutex);
        auto it = S().visToHidden.find(visWin);
        return (it != S().visToHidden.end()) ? it->second : nullptr;
    }

    bool IsCompilingDisplayList()
    {
        if (S().inDisplayList)
            return true;
        if (!S().glLoaded || !S().real.interop.glGetIntegerv)
            return false;
        GLint listIdx = 0;
        S().real.interop.glGetIntegerv(GL_LIST_INDEX, &listIdx);
        return listIdx != 0;
    }

    void DestroyAuxUpscaleFbos()
    {
        if (!S().glLoaded) return;
        InternalGuard guard;
        auto& g = S().real.interop;
        if (S().auxSrcFbo && g.glDeleteFramebuffers) { g.glDeleteFramebuffers(1, &S().auxSrcFbo); S().auxSrcFbo = 0; }
        if (S().auxDstFbo && g.glDeleteFramebuffers) { g.glDeleteFramebuffers(1, &S().auxDstFbo); S().auxDstFbo = 0; }
        if (S().auxDepthTex && g.glDeleteTextures) { g.glDeleteTextures(1, &S().auxDepthTex); S().auxDepthTex = 0; }
        if (S().auxNormTex && g.glDeleteTextures) { g.glDeleteTextures(1, &S().auxNormTex); S().auxNormTex = 0; }
        if (S().fpDepthFbo && g.glDeleteFramebuffers) { g.glDeleteFramebuffers(1, &S().fpDepthFbo); S().fpDepthFbo = 0; }
        if (S().fpDepthTex && g.glDeleteTextures) { g.glDeleteTextures(1, &S().fpDepthTex); S().fpDepthTex = 0; }
        S().objMv.DestroyVelocityTargets(S().objMvGl);
        if (S().upMetaPbo && g.glDeleteBuffers) { g.glDeleteBuffers(1, &S().upMetaPbo); S().upMetaPbo = 0; }
        S().upMetaPboPending = false;
        S().auxDepthFmt = 0;
        S().auxNormFmt = 0;
        S().auxW = 0;
        S().auxH = 0;
        S().fpDepthFmt = 0;
        S().fpDepthW = 0;
        S().fpDepthH = 0;
    }

    void CaptureFirstPersonDepth()
    {
        S().fpDepthCapturedThisFrame = false;
        auto& g = S().real.interop;
        if (!S().firstPersonDrewThisFrame || !S().firstPersonFbo ||
            !S().glLoaded || !g.glBlitFramebuffer ||
            !g.glGetFramebufferAttachmentParameteriv ||
            S().width <= 0 || S().height <= 0)
            return;

        InternalGuard guard;
        GLint prevRead = 0, prevDraw = 0, prevTex = 0, prevRb = 0;
        GLboolean prevScissor = g.glIsEnabled ? g.glIsEnabled(GL_SCISSOR_TEST) : GL_FALSE;
        g.glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &prevRead);
        g.glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &prevDraw);
        g.glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);
        if (g.glBindRenderbuffer) g.glGetIntegerv(GL_RENDERBUFFER_BINDING, &prevRb);
        if (prevScissor && g.glDisable) g.glDisable(GL_SCISSOR_TEST);

        g.glBindFramebuffer(GL_READ_FRAMEBUFFER, S().firstPersonFbo);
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
                g.glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_INTERNAL_FORMAT, &depthFmt);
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
            const int dw = S().width;
            const int dh = S().height;
            if (!S().fpDepthTex || S().fpDepthFmt != depthFmt || S().fpDepthW != dw || S().fpDepthH != dh)
            {
                if (S().fpDepthTex && g.glDeleteTextures) { g.glDeleteTextures(1, &S().fpDepthTex); S().fpDepthTex = 0; }
                if (!S().fpDepthFbo && g.glGenFramebuffers) g.glGenFramebuffers(1, &S().fpDepthFbo);
                g.glGenTextures(1, &S().fpDepthTex);
                g.glBindTexture(GL_TEXTURE_2D, S().fpDepthTex);

                GLenum srcFmt = GL_DEPTH_COMPONENT;
                GLenum srcType = GL_FLOAT;
                if (depthFmt == GL_DEPTH24_STENCIL8) { srcFmt = GL_DEPTH_STENCIL; srcType = GL_UNSIGNED_INT_24_8; }
                else if (depthFmt == GL_DEPTH32F_STENCIL8) { srcFmt = GL_DEPTH_STENCIL; srcType = GL_FLOAT_32_UNSIGNED_INT_24_8_REV; }

                g.glTexImage2D(GL_TEXTURE_2D, 0, depthFmt, dw, dh, 0, srcFmt, srcType, nullptr);
                g.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
                g.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                g.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                g.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                g.glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex));

                const GLenum att = (depthFmt == GL_DEPTH24_STENCIL8 || depthFmt == GL_DEPTH32F_STENCIL8)
                    ? GL_DEPTH_STENCIL_ATTACHMENT : GL_DEPTH_ATTACHMENT;
                g.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, S().fpDepthFbo);
                if (S().real.glDrawBuffer) S().real.glDrawBuffer(GL_NONE);
                g.glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
                g.glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, att, GL_TEXTURE_2D, S().fpDepthTex, 0);
                S().fpDepthFmt = depthFmt;
                S().fpDepthW = dw;
                S().fpDepthH = dh;
            }
            else
            {
                g.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, S().fpDepthFbo);
            }

            if (g.glCheckFramebufferStatus(GL_READ_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE &&
                g.glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE)
            {
                const int cw = S().upscalerActiveThisFrame ? S().renderW : dw;
                const int ch = S().upscalerActiveThisFrame ? S().renderH : dh;
                g.glBlitFramebuffer(0, 0, cw, ch, 0, 0, cw, ch, GL_DEPTH_BUFFER_BIT, GL_NEAREST);
                S().fpDepthCapturedThisFrame = true;
            }
        }

        g.glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(prevRead));
        g.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(prevDraw));
        if (prevScissor && g.glEnable) g.glEnable(GL_SCISSOR_TEST);
    }

    void RestoreFpDepthUnitIfBound()
    {
        if ((!S().fpDepthUnitDirty && !S().objMvUnitDirty) || !S().glLoaded || !S().real.interop.glActiveTexture)
            return;
        InternalGuard guard;
        auto& g = S().real.interop;
        constexpr int kFpDepthUnit = 15;
        constexpr int kObjMvUnit = 14;
        GLint prevActive = static_cast<GLint>(S().appActiveTexUnit);
        if (!S().appActiveTexUnitKnown)
            g.glGetIntegerv(GL_ACTIVE_TEXTURE, &prevActive);
        if (S().fpDepthUnitDirty)
        {
            g.glActiveTexture(static_cast<GLenum>(GL_TEXTURE0 + kFpDepthUnit));
            g.glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(S().fpDepthSavedTex));
            S().fpDepthUnitDirty = false;
            S().fpDepthSavedTex = 0;
        }
        if (S().objMvUnitDirty)
        {
            g.glActiveTexture(static_cast<GLenum>(GL_TEXTURE0 + kObjMvUnit));
            g.glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(S().objMvSavedTex));
            S().objMvUnitDirty = false;
            S().objMvSavedTex = 0;
        }
        g.glActiveTexture(static_cast<GLenum>(prevActive));
    }

    void BindObjMvUniforms(GLint samplerLoc, GLint hasLoc)
    {
        if (!S().glLoaded) return;
        auto& g = S().real.interop;
        constexpr int kObjMvUnit = 14;
        const bool avail = S().objMvActiveThisFrame && S().objMv.HasValidVelocityThisFrame() &&
                           samplerLoc >= 0 && g.glActiveTexture && S().real.glUniform1i;
        if (avail)
        {
            InternalGuard guard;
            const int cw = S().upscalerActiveThisFrame ? S().renderW : S().width;
            const int ch = S().upscalerActiveThisFrame ? S().renderH : S().height;
            S().objMv.ResolveIfMsaa(S().objMvGl, cw, ch);

            GLint prevActive = static_cast<GLint>(S().appActiveTexUnit);
            if (!S().appActiveTexUnitKnown)
                g.glGetIntegerv(GL_ACTIVE_TEXTURE, &prevActive);
            g.glActiveTexture(static_cast<GLenum>(GL_TEXTURE0 + kObjMvUnit));
            if (!S().objMvUnitDirty)
            {
                if (S().appTouchedObjMvUnit)
                    g.glGetIntegerv(GL_TEXTURE_BINDING_2D, &S().objMvSavedTex);
                else
                    S().objMvSavedTex = 0;
                S().objMvUnitDirty = true;
            }
            g.glBindTexture(GL_TEXTURE_2D, S().objMv.VelocityTex());
            g.glActiveTexture(static_cast<GLenum>(prevActive));
            S().real.glUniform1i(samplerLoc, kObjMvUnit);
        }
        else if (samplerLoc >= 0 && S().real.glUniform1i)
        {
            S().real.glUniform1i(samplerLoc, 0);
        }
        if (hasLoc >= 0 && S().real.glUniform1f)
            S().real.glUniform1f(hasLoc, avail ? 1.0f : 0.0f);
    }

    void BindFpDepthUniforms(GLint samplerLoc, GLint hasLoc)
    {
        if (!S().glLoaded) return;
        auto& g = S().real.interop;
        constexpr int kFpDepthUnit = 15;
        const bool avail = S().fpDepthCapturedThisFrame && S().fpDepthTex != 0 &&
                           samplerLoc >= 0 && g.glActiveTexture && S().real.glUniform1i;
        if (avail)
        {
            if (!S().fpDepthUnitDirty)
            {
                InternalGuard guard;
                GLint prevActive = static_cast<GLint>(S().appActiveTexUnit);
                if (!S().appActiveTexUnitKnown)
                    g.glGetIntegerv(GL_ACTIVE_TEXTURE, &prevActive);
                g.glActiveTexture(static_cast<GLenum>(GL_TEXTURE0 + kFpDepthUnit));
                if (S().appTouchedFpDepthUnit)
                    g.glGetIntegerv(GL_TEXTURE_BINDING_2D, &S().fpDepthSavedTex);
                else
                    S().fpDepthSavedTex = 0;
                S().fpDepthUnitDirty = true;
                g.glBindTexture(GL_TEXTURE_2D, S().fpDepthTex);
                g.glActiveTexture(static_cast<GLenum>(prevActive));
            }
            S().real.glUniform1i(samplerLoc, kFpDepthUnit);
        }
        else if (samplerLoc >= 0 && S().real.glUniform1i)
        {
            S().real.glUniform1i(samplerLoc, 0);
        }
        if (hasLoc >= 0 && S().real.glUniform1f)
            S().real.glUniform1f(hasLoc, avail ? 1.0f : 0.0f);
    }

    // Upscales OpenMW's bound post-processing Unit_Depth (2) and Unit_Normals (4) from [0..renderW, 0..renderH]
    // to full [0..width, 0..height] right after ExecuteUpscale(), so Rafael's Shader Pack (HBAO, VAIO, DIVE, godrays)
    // aligns 1:1 with the upscaled scene!
    void UpscalePostProcessAuxBuffers()
    {
        auto& g = S().real.interop;
        if (!S().glLoaded || !g.glActiveTexture || !g.glBlitFramebuffer || !g.glGetTexLevelParameteriv ||
            S().width <= 0 || S().height <= 0 || (S().renderW >= S().width && S().renderH >= S().height))
            return;

        InternalGuard guard;
        GLint prevActive = GL_TEXTURE0, prevRead = 0, prevDraw = 0;
        GLboolean prevScissor = g.glIsEnabled ? g.glIsEnabled(GL_SCISSOR_TEST) : GL_FALSE;
        g.glGetIntegerv(GL_ACTIVE_TEXTURE, &prevActive);
        g.glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &prevRead);
        g.glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &prevDraw);
        if (prevScissor && g.glDisable) g.glDisable(GL_SCISSOR_TEST);

        if (S().auxW != S().width || S().auxH != S().height)
            DestroyAuxUpscaleFbos();
        if (!S().auxSrcFbo) g.glGenFramebuffers(1, &S().auxSrcFbo);
        if (!S().auxDstFbo) g.glGenFramebuffers(1, &S().auxDstFbo);
        S().auxW = S().width;
        S().auxH = S().height;

        const int rw = S().renderW, rh = S().renderH;
        const int dw = S().width, dh = S().height;

        auto upscaleUnit = [&](GLenum unit, bool isDepth, GLuint& scratchTex, GLint& scratchFmt) {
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
                GLenum srcFmt = GL_RGBA, srcType = GL_UNSIGNED_BYTE;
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

            g.glBindFramebuffer(GL_READ_FRAMEBUFFER, S().auxSrcFbo);
            g.glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
            g.glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
            g.glFramebufferTexture2D(GL_READ_FRAMEBUFFER, att, GL_TEXTURE_2D, static_cast<GLuint>(texId), 0);

            g.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, S().auxDstFbo);
            g.glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
            g.glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
            g.glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, att, GL_TEXTURE_2D, scratchTex, 0);

            if (g.glCheckFramebufferStatus(GL_READ_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE &&
                g.glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE)
            {
                g.glBlitFramebuffer(0, 0, rw, rh, 0, 0, dw, dh, mask, GL_NEAREST);
                g.glBindFramebuffer(GL_READ_FRAMEBUFFER, S().auxDstFbo);
                g.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, S().auxSrcFbo);
                g.glBlitFramebuffer(0, 0, dw, dh, 0, 0, dw, dh, mask, GL_NEAREST);
            }
        };

        upscaleUnit(GL_TEXTURE0 + 2, true, S().auxDepthTex, S().auxDepthFmt);
        upscaleUnit(GL_TEXTURE0 + 4, false, S().auxNormTex, S().auxNormFmt);

        g.glActiveTexture(static_cast<GLenum>(prevActive));
        g.glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(prevRead));
        g.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(prevDraw));
        if (prevScissor && g.glEnable) g.glEnable(GL_SCISSOR_TEST);
    }

    void DestroyVirtualFbos()
    {
        DestroyAuxUpscaleFbos();
        if (!S().glLoaded) return;
        InternalGuard guard;
        auto& g = S().real.interop;
        if (S().hdrSceneFbo && g.glDeleteFramebuffers) g.glDeleteFramebuffers(1, &S().hdrSceneFbo);
        if (S().uiOverlayFbo && g.glDeleteFramebuffers) g.glDeleteFramebuffers(1, &S().uiOverlayFbo);
        if (S().hdrSceneTex && g.glDeleteTextures) g.glDeleteTextures(1, &S().hdrSceneTex);
        if (S().uiOverlayTex && g.glDeleteTextures) g.glDeleteTextures(1, &S().uiOverlayTex);
        if (S().depthRbo && g.glDeleteRenderbuffers) g.glDeleteRenderbuffers(1, &S().depthRbo);
        S().hdrSceneFbo = S().uiOverlayFbo = S().hdrSceneTex = S().uiOverlayTex = S().depthRbo = 0;
        S().fboW = S().fboH = 0;
    }

    bool EnsureVirtualFbos(int w, int h)
    {
        auto& g = S().real.interop;
        if (w < 64 || h < 64 || !S().glLoaded || !g.glGenFramebuffers)
            return false;
        if (S().hdrSceneFbo && S().fboW == w && S().fboH == h)
            return true;

        DestroyVirtualFbos();
        InternalGuard guard;
        GLint prevDraw = 0, prevRead = 0, prevTex = 0, prevRbo = 0;
        g.glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &prevDraw);
        g.glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &prevRead);
        g.glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);
        g.glGetIntegerv(GL_RENDERBUFFER_BINDING, &prevRbo);

        g.glGenRenderbuffers(1, &S().depthRbo);
        g.glBindRenderbuffer(GL_RENDERBUFFER, S().depthRbo);
        g.glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, w, h);

        auto makeTarget = [&](GLenum internalFmt, GLenum type, GLuint& fbo, GLuint& tex) -> bool {
            g.glGenTextures(1, &tex);
            g.glBindTexture(GL_TEXTURE_2D, tex);
            g.glTexImage2D(GL_TEXTURE_2D, 0, static_cast<GLint>(internalFmt), w, h, 0, GL_RGBA, type, nullptr);
            g.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            g.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            g.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            g.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

            g.glGenFramebuffers(1, &fbo);
            g.glBindFramebuffer(GL_FRAMEBUFFER, fbo);
            g.glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
            S().real.glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, S().depthRbo);
            return g.glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
        };

        bool ok = makeTarget(GL_RGBA16F, GL_HALF_FLOAT, S().hdrSceneFbo, S().hdrSceneTex) &&
                  makeTarget(GL_RGBA8, GL_UNSIGNED_BYTE, S().uiOverlayFbo, S().uiOverlayTex);

        g.glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex));
        g.glBindRenderbuffer(GL_RENDERBUFFER, static_cast<GLuint>(prevRbo));
        g.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(prevDraw));
        g.glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(prevRead));

        if (!ok)
        {
            DestroyVirtualFbos();
            return false;
        }
        S().fboW = w;
        S().fboH = h;
        return true;
    }

    void SwitchToUiOverlayFbo()
    {
        if (S().uiOverlayActive || !S().uiOverlayFbo || !S().virtualFboActive || !S().glLoaded)
            return;
        InternalGuard guard;
        auto& g = S().real.interop;
        const GLboolean scissor = g.glIsEnabled ? g.glIsEnabled(GL_SCISSOR_TEST) : GL_FALSE;
        GLboolean mask[4]{ GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE };
        GLfloat prevClear[4]{};
        S().real.glGetBooleanv(GL_COLOR_WRITEMASK, mask);
        S().real.glGetFloatv(GL_COLOR_CLEAR_VALUE, prevClear);
        if (scissor && g.glDisable) g.glDisable(GL_SCISSOR_TEST);
        S().real.glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        g.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, S().uiOverlayFbo);
        S().real.glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
        S().real.glClear(GL_COLOR_BUFFER_BIT);
        S().real.glClearColor(prevClear[0], prevClear[1], prevClear[2], prevClear[3]);
        S().real.glColorMask(mask[0], mask[1], mask[2], mask[3]);
        if (scissor && g.glEnable) g.glEnable(GL_SCISSOR_TEST);
        S().uiOverlayActive = true;
    }

    struct UiBlendGuard
    {
        bool active = false;
        GLint prevSrcRgb = 0, prevDstRgb = 0, prevSrcA = 0, prevDstA = 0;

        UiBlendGuard()
        {
            if (!S().real.glBlendFuncSeparate || !S().real.interop.glGetIntegerv)
                return;
            S().real.interop.glGetIntegerv(GL_BLEND_SRC_RGB, &prevSrcRgb);
            S().real.interop.glGetIntegerv(GL_BLEND_DST_RGB, &prevDstRgb);
            S().real.interop.glGetIntegerv(GL_BLEND_SRC_ALPHA, &prevSrcA);
            S().real.interop.glGetIntegerv(GL_BLEND_DST_ALPHA, &prevDstA);
            if (prevSrcRgb == GL_SRC_ALPHA && prevDstRgb == GL_ONE_MINUS_SRC_ALPHA)
            {
                S().real.glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
                active = true;
            }
            else if (prevDstRgb == GL_ONE)
            {
                S().real.glBlendFuncSeparate(static_cast<GLenum>(prevSrcRgb), GL_ONE, GL_ZERO, GL_ONE);
                active = true;
            }
        }

        ~UiBlendGuard()
        {
            if (active && S().real.glBlendFuncSeparate)
            {
                S().real.glBlendFuncSeparate(
                    static_cast<GLenum>(prevSrcRgb), static_cast<GLenum>(prevDstRgb),
                    static_cast<GLenum>(prevSrcA), static_cast<GLenum>(prevDstA));
            }
        }
    };

    const FboClassification& ClassifyBoundDrawFbo(GLuint fbo)
    {
        static const FboClassification kNotMain{};
        auto& g = S().real.interop;
        if (fbo == 0 || fbo == S().hdrSceneFbo || fbo == S().uiOverlayFbo ||
            fbo == S().auxSrcFbo || fbo == S().auxDstFbo || fbo == S().fpDepthFbo ||
            S().objMv.IsOwnFbo(fbo) ||
            !S().glLoaded || !g.glGetFramebufferAttachmentParameteriv)
            return kNotMain;

        if (auto it = S().fboCache.find(fbo); it != S().fboCache.end())
            return it->second;

        InternalGuard guard;
        FboClassification c{};
        GLint objType = GL_NONE, objName = 0, depthFmt = 0;
        g.glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &objType);
        if (objType == GL_NONE)
            g.glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &objType);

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
                g.glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_INTERNAL_FORMAT, &depthFmt);
                g.glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex2D));
                c.samples = 1;

                if (c.depthW <= 0 || c.depthH <= 0)
                {
                    if (g.glGetError) while (g.glGetError() != GL_NO_ERROR) {}
                    GLint prevMs = 0;
                    g.glGetIntegerv(GL_TEXTURE_BINDING_2D_MULTISAMPLE, &prevMs);
                    g.glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, static_cast<GLuint>(objName));
                    g.glGetTexLevelParameteriv(GL_TEXTURE_2D_MULTISAMPLE, 0, GL_TEXTURE_WIDTH, &c.depthW);
                    g.glGetTexLevelParameteriv(GL_TEXTURE_2D_MULTISAMPLE, 0, GL_TEXTURE_HEIGHT, &c.depthH);
                    g.glGetTexLevelParameteriv(GL_TEXTURE_2D_MULTISAMPLE, 0, GL_TEXTURE_SAMPLES, &c.samples);
                    g.glGetTexLevelParameteriv(GL_TEXTURE_2D_MULTISAMPLE, 0, GL_TEXTURE_INTERNAL_FORMAT, &depthFmt);
                    g.glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, static_cast<GLuint>(prevMs));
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

        GLint colorType = GL_NONE, colorObj = 0;
        g.glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &colorType);
        if (colorType == GL_TEXTURE || colorType == GL_RENDERBUFFER)
            g.glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &colorObj);

        const bool isDisplaySizedSkyRtt = (S().lastCam.valid && S().lastCam.depthInverted &&
                                           objType == GL_TEXTURE && depthFmt == GL_DEPTH24_STENCIL8);
        const bool isFirstPerson = (!isDisplaySizedSkyRtt && S().width > 0 &&
                                    c.depthW == S().width && c.depthH == S().height &&
                                    colorObj > 0 &&
                                    ((c.samples <= 1 && objType == GL_RENDERBUFFER && colorType == GL_TEXTURE &&
                                      S().sceneColorTextures.count(static_cast<GLuint>(colorObj)) > 0) ||
                                     (c.samples > 1 && colorType == GL_RENDERBUFFER &&
                                      static_cast<GLuint>(colorObj) == S().primaryColorRbo &&
                                      objName > 0 && S().primaryDepthObj != 0 &&
                                      static_cast<GLuint>(objName) != S().primaryDepthObj)));
        const bool isPrimaryOrDepth = (!isFirstPerson && !isDisplaySizedSkyRtt && S().width > 0 &&
                                       c.depthW == S().width && c.depthH == S().height &&
                                       (objType == GL_TEXTURE || c.samples > 1));
        if (isPrimaryOrDepth)
        {
            if (colorType == GL_TEXTURE && colorObj > 0)
            {
                S().sceneColorTextures.insert(static_cast<GLuint>(colorObj));
                S().pingPongColorTextures.insert(static_cast<GLuint>(colorObj));
            }
            else if (colorType == GL_RENDERBUFFER && colorObj > 0 && S().primaryColorRbo == 0)
            {
                S().primaryColorRbo = static_cast<GLuint>(colorObj);
            }
            if (objName > 0 && S().primaryDepthObj == 0)
                S().primaryDepthObj = static_cast<GLuint>(objName);
        }

        c.isMainScene = isPrimaryOrDepth || isFirstPerson;
        c.isMainSceneColor = isPrimaryOrDepth && (colorType == GL_TEXTURE || colorType == GL_RENDERBUFFER) && colorObj > 0;
        c.isFirstPerson = isFirstPerson;
        c.isPingPong = (!c.isMainScene && objType == GL_NONE && colorType == GL_TEXTURE && colorObj > 0 &&
                        S().pingPongColorTextures.count(static_cast<GLuint>(colorObj)) > 0);
        // Do not cache an incomplete/unattached FBO while OSG is still setting up its attachments.
        if (objType == GL_NONE && colorType == GL_NONE)
            return kNotMain;
        auto [ins, _] = S().fboCache.emplace(fbo, c);
        return ins->second;
    }

    bool RefreshBoundFboIsMainScene()
    {
        if (S().sawUpscalerShaderThisFrame || !S().glLoaded || !S().real.interop.glGetIntegerv)
        {
            S().boundFboIsMainScene = false;
            S().boundFboIsMainSceneColor = false;
            S().boundFboIsFirstPerson = false;
            S().boundFboIsPingPong = false;
            S().boundDrawFbo = 0;
            S().boundFboSamples = 1;
            return false;
        }
        GLint drawFbo = 0;
        S().real.interop.glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &drawFbo);
        S().boundDrawFbo = static_cast<GLuint>(drawFbo);
        const FboClassification cls = ClassifyBoundDrawFbo(S().boundDrawFbo);
        S().boundFboIsMainScene = cls.isMainScene;
        S().boundFboIsMainSceneColor = cls.isMainSceneColor;
        S().boundFboIsFirstPerson = cls.isFirstPerson;
        S().boundFboIsPingPong  = cls.isPingPong;
        S().boundFboSamples     = (cls.samples > 1) ? cls.samples : 1;
        return S().boundFboIsMainScene;
    }

    void SyncObjMvFboAttachment()
    {
        if (!S().glLoaded || IsCompilingDisplayList()) return;
        InternalGuard guard;
        if (S().objMvActiveThisFrame &&
            (S().boundFboIsMainSceneColor || S().boundFboIsFirstPerson) &&
            S().boundDrawFbo != 0)
        {
            const int cw = S().upscalerActiveThisFrame ? S().renderW : S().width;
            const int ch = S().upscalerActiveThisFrame ? S().renderH : S().height;
            S().objMv.ReenterIfAttachedFbo(
                S().objMvGl, S().boundDrawFbo, S().width, S().height,
                S().boundFboSamples, cw, ch, S().boundFboIsFirstPerson);
        }
        else
        {
            S().objMv.OnLeaveMainSceneFbo(S().objMvGl);
        }
    }

    bool WantPreUpPostScaledViewport(GLuint prog)
    {
        return S().upscalerActiveThisFrame &&
               !S().sawUpscalerShaderThisFrame &&
               S().boundFboIsPingPong &&
               S().specialPrograms.count(prog) == 0 &&
               S().scenePrograms.count(prog) == 0 &&
               S().luminancePrograms.count(prog) == 0;
    }

    void RecordBoundPingPongUnits()
    {
        if (S().pingPongColorTextures.size() >= 8) return;
        if (!S().glLoaded || !S().real.interop.glActiveTexture || !S().real.interop.glGetIntegerv ||
            S().width <= 0 || S().height <= 0) return;
        InternalGuard guard;
        auto& g = S().real.interop;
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
                    sizeOk = (tw == S().width && th == S().height);
                }
                if (sizeOk && S().pingPongColorTextures.insert(static_cast<GLuint>(texId)).second)
                    added = true;
            }
        }
        g.glActiveTexture(static_cast<GLenum>(prevActive));
        if (added)
        {
            S().fboCache.clear();
            RefreshBoundFboIsMainScene();
        }
    }

    void ApplyScaledViewport(int w, int h)
    {
        if (!S().glLoaded || !S().real.glViewport || IsCompilingDisplayList())
            return;
        InternalGuard guard;
        S().real.glViewport(0, 0, w, h);
        S().viewportCurrentlyScaled = true;
    }

    void RestoreAppViewportIfScaled()
    {
        if (!S().viewportCurrentlyScaled || !S().glLoaded || !S().real.glViewport || IsCompilingDisplayList())
            return;
        InternalGuard guard;
        const GLsizei w = (S().appVpW > 0) ? S().appVpW : S().width;
        const GLsizei h = (S().appVpH > 0) ? S().appVpH : S().height;
        S().real.glViewport(S().appVpX, S().appVpY, w, h);
        S().viewportCurrentlyScaled = false;
    }

    void UploadSceneUniforms(GLuint prog, bool scaled)
    {
        if (!prog || !S().glLoaded || IsCompilingDisplayList())
            return;
        auto it = S().scenePrograms.find(prog);
        if (it == S().scenePrograms.end())
            return;

        GLint curProg = 0;
        S().real.interop.glGetIntegerv(GL_CURRENT_PROGRAM, &curProg);
        if (static_cast<GLuint>(curProg) != prog)
            return;

        if (!S().boundFboIsMainSceneColor && it->second.mvModeLoc >= 0 && it->second.cachedMvMode != 0.0f && S().real.glUniform1f)
        {
            S().real.glUniform1f(it->second.mvModeLoc, 0.0f);
            it->second.cachedMvMode = 0.0f;
        }

        if (it->second.sceneUvScaleLoc >= 0 && S().real.glUniform2f)
        {
            const bool active = S().upscalerActiveThisFrame && S().width > 0 && S().height > 0;
            S().real.glUniform2f(it->second.sceneUvScaleLoc,
                active ? (static_cast<float>(S().renderW) / static_cast<float>(S().width)) : 1.0f,
                active ? (static_cast<float>(S().renderH) / static_cast<float>(S().height)) : 1.0f);
        }
        if (scaled && S().width > 0 && S().height > 0)
        {
            if (it->second.jitterLoc >= 0 && S().real.glUniform2f)
                S().real.glUniform2f(it->second.jitterLoc, S().jitterNdcX, S().jitterNdcY);
            if (it->second.uvScaleLoc >= 0 && S().real.glUniform2f)
                S().real.glUniform2f(it->second.uvScaleLoc,
                    static_cast<float>(S().renderW) / static_cast<float>(S().width),
                    static_cast<float>(S().renderH) / static_cast<float>(S().height));
            if (it->second.mipBiasLoc >= 0 && S().real.glUniform1f)
                S().real.glUniform1f(it->second.mipBiasLoc, S().mipLodBias);
            if (it->second.exactMipBiasLoc >= 0 && S().real.glUniform1f)
                S().real.glUniform1f(it->second.exactMipBiasLoc, S().exactMipLodBias);
        }
        else
        {
            if (it->second.jitterLoc >= 0 && S().real.glUniform2f)
                S().real.glUniform2f(it->second.jitterLoc, 0.0f, 0.0f);
            if (it->second.uvScaleLoc >= 0 && S().real.glUniform2f)
                S().real.glUniform2f(it->second.uvScaleLoc, 1.0f, 1.0f);
            if (it->second.mipBiasLoc >= 0 && S().real.glUniform1f)
                S().real.glUniform1f(it->second.mipBiasLoc, 0.0f);
            if (it->second.exactMipBiasLoc >= 0 && S().real.glUniform1f)
                S().real.glUniform1f(it->second.exactMipBiasLoc, 0.0f);
        }
    }

    void CaptureBoundColorAttachment(GLuint& dstTex, int* outWidth = nullptr)
    {
        auto& g = S().real.interop;
        if (!S().glLoaded || !g.glGetFramebufferAttachmentParameteriv)
            return;
        GLint obj = 0;
        g.glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &obj);
        if (obj > 0)
        {
            dstTex = static_cast<GLuint>(obj);
            if (outWidth && g.glGetTexLevelParameteriv)
            {
                InternalGuard guard;
                GLint prevTex = 0, w = 0;
                g.glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);
                g.glBindTexture(GL_TEXTURE_2D, dstTex);
                g.glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &w);
                g.glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex));
                if (w > 0) *outWidth = w;
            }
        }
    }

    UnifiedMetaData ReadUnifiedMeta()
    {
        UnifiedMetaData out{};
        out.cam = S().lastCam;
        out.up = S().activeUpSettings;
        auto& g = S().real.interop;
        if (!S().upMetaTex || !S().glLoaded || !g.glGetTexImage)
            return out;

        InternalGuard guard;
        const int cols = (S().upMetaTexWidth >= 20) ? 20 : 16;
        float buf[20 * 4]{};

        bool readFromPbo = false;
        if (S().upMetaPboPending && S().upMetaPbo && g.glBindBuffer && g.glMapBuffer && g.glUnmapBuffer)
        {
            GLint prevPbo = 0;
            g.glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &prevPbo);
            g.glBindBuffer(GL_PIXEL_PACK_BUFFER, S().upMetaPbo);
            if (void* mapped = g.glMapBuffer(GL_PIXEL_PACK_BUFFER, GL_READ_ONLY))
            {
                std::memcpy(buf, mapped, static_cast<size_t>(cols) * 4 * sizeof(float));
                g.glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
                readFromPbo = true;
            }
            g.glBindBuffer(GL_PIXEL_PACK_BUFFER, static_cast<GLuint>(prevPbo));
            S().upMetaPboPending = false;
        }
        if (!readFromPbo)
        {
            GLint prevTex = 0;
            g.glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);
            g.glBindTexture(GL_TEXTURE_2D, S().upMetaTex);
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
            out.up.backend       = static_cast<omwlinux::UpscalerBackend>(std::clamp(static_cast<int>(std::lround(buf[56])), 0, 3));
            out.up.quality       = static_cast<omwlinux::QualityMode>(std::clamp(static_cast<int>(std::lround(buf[57])), 0, 5));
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
        }
        return out;
    }

    void PrepareNextUpscalerFrame()
    {
        const omwlinux::UpscalerBackend resolved =
            S().engine.IsInitialized()
                ? S().engine.ResolveUpscalerBackend(S().activeUpSettings.backend)
                : omwlinux::UpscalerBackend::Off;

        const bool wantUpscale =
            S().sawUpscalerShaderLastFrame &&
            S().engine.IsInitialized() &&
            resolved != omwlinux::UpscalerBackend::Off &&
            S().width >= 160 && S().height >= 120;

        const bool wasActive = S().upscalerActiveThisFrame;
        S().upscalerActiveThisFrame = wantUpscale;
        if (wasActive && !wantUpscale)
        {
            S().needFullViewportRestore = true;
            S().engine.ResetUpscalerHistory();
        }

        const bool wantFgOrDebugMv =
            S().sawUpscalerShaderLastFrame &&
            S().width >= 160 && S().height >= 120 &&
            (S().lastCam.fg.mode != 0 || S().lastCam.fg.debugView != 0 || S().activeUpSettings.debugView == 3);
        const bool wantObjMv = (wantUpscale || wantFgOrDebugMv) && S().objMvGl.IsReadyForObjMv();
        if (S().objMvActiveThisFrame && !wantObjMv)
        {
            InternalGuard guard;
            S().objMv.DestroyVelocityTargets(S().objMvGl);
        }
        S().objMvActiveThisFrame = wantObjMv;

        if (wantUpscale)
        {
            S().engine.ComputeRenderResolution(S().activeUpSettings, S().width, S().height, S().renderW, S().renderH);
            omwlinux::VkUpscalerEngine::ComputeHaltonJitter(
                S().frameCounter, S().renderW, S().width, S().jitterPxX, S().jitterPxY);
            S().jitterNdcX =  2.0f * S().jitterPxX / static_cast<float>(S().renderW);
            S().jitterNdcY = -2.0f * S().jitterPxY / static_cast<float>(S().renderH);
            const float scale = static_cast<float>(S().renderW) / static_cast<float>(S().width);
            const float exactBias = std::clamp(std::log2(scale), -3.5f, 0.0f);
            const float extraWeight = std::clamp((1.0f - scale) * 4.0f, 0.0f, 1.0f);
            S().exactMipLodBias = exactBias;
            S().mipLodBias = std::clamp(exactBias + S().activeUpSettings.mipBiasOffset * extraWeight, -3.5f, 0.0f);
        }
        else
        {
            S().renderW = S().width;
            S().renderH = S().height;
            S().jitterPxX = 0.0f;
            S().jitterPxY = 0.0f;
            S().jitterNdcX = 0.0f;
            S().jitterNdcY = 0.0f;
            S().mipLodBias = 0.0f;
            S().exactMipLodBias = 0.0f;
        }
    }

    void EndOfFrameReset()
    {
        RestoreFpDepthUnitIfBound();
        S().objMv.EndFrame(
            S().upMetaRanThisFrame && S().lastCam.valid,
            S().lastCam.valid ? S().lastCam.view : nullptr,
            S().lastCam.valid ? S().lastCam.proj : nullptr,
            S().lastCam.valid ? S().lastCam.eyePos : nullptr,
            S().lastCam.isInterior);
        S().sawTrueHdrLastFrame = S().sawTrueHdrThisFrame;
        S().sawTrueHdrThisFrame = false;
        S().trueHdrOutputsLinearThisFrame = false;
        S().uiOverlayActive = false;
        S().hasUiDrawsThisFrame = false;
        S().sawUpscalerShaderLastFrame = S().sawUpscalerShaderThisFrame;
        S().sawUpscalerShaderThisFrame = false;
        S().upMetaRanThisFrame = false;
        S().upMetaPboPending = false;
        S().boundFboIsMainScene = false;
        S().boundFboIsMainSceneColor = false;
        S().boundFboIsFirstPerson = false;
        S().boundFboIsPingPong = false;
        S().boundDrawFbo = 0;
        S().boundFboSamples = 1;
        S().primaryDepthObj = 0;
        S().primaryColorRbo = 0;
        S().firstPersonFbo = 0;
        S().firstPersonDrewThisFrame = false;
        S().fpDepthCapturedThisFrame = false;
        S().fboCache.clear();
        S().sceneColorTextures.clear();
        PrepareNextUpscalerFrame();
    }

    bool ShouldUpgradeRgba8(GLenum fmt, GLsizei w, GLsizei h)
    {
        if (fmt != GL_RGBA && fmt != GL_RGBA8)
            return false;
        if (w < 320 || h < 200)
            return false;
        const int lw = S().liveW.load(std::memory_order_relaxed);
        const int lh = S().liveH.load(std::memory_order_relaxed);
        const bool matchesCached = (S().width > 0 && S().height > 0 && w == S().width && h == S().height);
        const bool matchesLive = (lw > 0 && lh > 0 && w == lw && h == lh);
        if ((S().width > 0 && S().height > 0) || (lw > 0 && lh > 0))
            return matchesCached || matchesLive;
        return true;
    }

    void ActivateContextForVisibleWindow(SDL_Window* visWin)
    {
        EnsureGlExtensions();
        S().activeVisWin = visWin;
        int w = 0, h = 0;
        QueryVisibleDrawableSize(visWin, w, h);
        if (w >= 64 && h >= 64)
        {
            S().width = w;
            S().height = h;
            S().renderW = w;
            S().renderH = h;
            S().appVpW = w;
            S().appVpH = h;
            S().liveW.store(w, std::memory_order_relaxed);
            S().liveH.store(h, std::memory_order_relaxed);
            S().virtualFboActive = EnsureVirtualFbos(w, h);
            if (S().virtualFboActive && S().real.interop.glBindFramebuffer)
            {
                InternalGuard guard;
                S().real.interop.glBindFramebuffer(GL_FRAMEBUFFER, S().hdrSceneFbo);
                S().logicalDrawFbo = 0;
                S().logicalReadFbo = 0;
                if (S().initialViewportDone.insert(visWin).second)
                {
                    if (S().real.glViewport) S().real.glViewport(0, 0, w, h);
                    if (S().real.glScissor) S().real.glScissor(0, 0, w, h);
                }
            }
        }
    }

    // Returns true if the draw call was fully handled internally (caller should NOT invoke real GL draw).
    bool HandleDrawCommon(bool isNonIndexed, GLenum mode, GLint firstVertex, GLsizei vertexCount, GLsizei instanceCount)
    {
        if (S().inInternal || !S().glLoaded)
            return false;
        const GLuint p = S().currentProgram;

        // Fast path for normal 3D scene & post-FX draws.
        if (!S().uiOverlayActive && S().logicalDrawFbo != 0 && S().specialPrograms.count(p) == 0)
        {
            if (S().boundFboIsFirstPerson && S().boundDrawFbo != 0)
            {
                S().firstPersonFbo = S().boundDrawFbo;
                S().firstPersonDrewThisFrame = true;
            }
            if (S().pingPongColorTextures.size() < 8 && !S().sawUpscalerShaderThisFrame &&
                S().preUpPostPrograms.count(p) > 0)
            {
                RecordBoundPingPongUnits();
            }
            const bool wantScaled = (S().upscalerActiveThisFrame && S().boundFboIsMainScene) ||
                                    WantPreUpPostScaledViewport(p);
            if (wantScaled == S().viewportCurrentlyScaled && !S().needFullViewportRestore)
                return false;

            if (IsCompilingDisplayList())
            {
                if (++S().displayListSkipCount == 1)
                    omwhdr::LogInfo("[DisplayList] Detected OSG glNewList compilation; skipping GL state injection inside display list.");
                return false;
            }

            if (wantScaled)
                ApplyScaledViewport(S().renderW, S().renderH);
            else if (S().needFullViewportRestore && (S().boundFboIsMainScene || S().boundFboIsPingPong))
            {
                InternalGuard guard;
                S().real.glViewport(0, 0, S().width, S().height);
                S().viewportCurrentlyScaled = false;
                S().needFullViewportRestore = false;
            }
            else if (S().viewportCurrentlyScaled)
            {
                RestoreAppViewportIfScaled();
            }
            UploadSceneUniforms(p, S().upscalerActiveThisFrame && S().boundFboIsMainScene);
            return false;
        }

        // 1. omw_dlss_fsr.omwfx passes
        if (S().upMetaPrograms.count(p))
        {
            RestoreAppViewportIfScaled();
            S().sawUpscalerShaderThisFrame = true;
            S().upMetaRanThisFrame = true;
            S().boundFboIsMainScene = false;
            S().boundFboIsFirstPerson = false;
            S().boundFboIsPingPong = false;
            CaptureBoundColorAttachment(S().upMetaTex, &S().upMetaTexWidth);

            // Execute up_meta now and immediately kick off an async 320-byte PBO readback
            // so the DMA overlaps with up_color / up_depth / up_mvec instead of stalling later.
            auto& g = S().real.interop;
            if (isNonIndexed && instanceCount <= 1 && S().real.glDrawArrays &&
                g.glGenBuffers && g.glBindBuffer && g.glBufferData && g.glReadPixels && g.glMapBuffer && g.glUnmapBuffer)
            {
                InternalGuard guard;
                S().real.glDrawArrays(mode, firstVertex, vertexCount);

                const int cols = (S().upMetaTexWidth >= 20) ? 20 : 16;
                GLint prevRead = 0, prevDraw = 0, prevPbo = 0;
                g.glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &prevRead);
                g.glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &prevDraw);
                g.glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &prevPbo);

                if (S().upMetaPbo == 0)
                {
                    g.glGenBuffers(1, &S().upMetaPbo);
                    g.glBindBuffer(GL_PIXEL_PACK_BUFFER, S().upMetaPbo);
                    g.glBufferData(GL_PIXEL_PACK_BUFFER, 20 * 4 * sizeof(float), nullptr, GL_STREAM_READ);
                }
                else
                {
                    g.glBindBuffer(GL_PIXEL_PACK_BUFFER, S().upMetaPbo);
                }
                g.glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(prevDraw));
                g.glReadPixels(0, 0, cols, 1, GL_RGBA, GL_FLOAT, nullptr);
                g.glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(prevRead));
                g.glBindBuffer(GL_PIXEL_PACK_BUFFER, static_cast<GLuint>(prevPbo));
                S().upMetaPboPending = true;
                return true;
            }
            return false;
        }
        if (S().upColorPrograms.count(p))
        {
            RecordBoundPingPongUnits();
            CaptureBoundColorAttachment(S().upColorTex);
            if (S().upscalerActiveThisFrame)
                ApplyScaledViewport(S().renderW, S().renderH);
            else
                RestoreAppViewportIfScaled();
            return false;
        }
        if (S().upDepthPrograms.count(p))
        {
            CaptureFirstPersonDepth();
            if (auto it = S().depthPrograms.find(p); it != S().depthPrograms.end())
                BindFpDepthUniforms(it->second.fpDepthSamplerLoc, it->second.hasFpDepthLoc);
            CaptureBoundColorAttachment(S().upDepthTex);
            if (S().upscalerActiveThisFrame)
                ApplyScaledViewport(S().renderW, S().renderH);
            else
                RestoreAppViewportIfScaled();
            return false;
        }
        if (S().upMvecPrograms.count(p))
        {
            CaptureBoundColorAttachment(S().upMvecTex);
            if (auto it = S().mvecPrograms.find(p); it != S().mvecPrograms.end())
            {
                BindFpDepthUniforms(it->second.fpDepthSamplerLoc, it->second.hasFpDepthLoc);
                BindObjMvUniforms(it->second.objMvSamplerLoc, it->second.hasObjMvLoc);
                if (S().real.glUniform2f)
                {
                    if (it->second.renderResLoc >= 0)
                        S().real.glUniform2f(it->second.renderResLoc, static_cast<float>(S().renderW), static_cast<float>(S().renderH));
                    if (it->second.jitterNdcLoc >= 0)
                        S().real.glUniform2f(it->second.jitterNdcLoc, S().jitterNdcX, S().jitterNdcY);
                }
            }
            if (S().upscalerActiveThisFrame)
                ApplyScaledViewport(S().renderW, S().renderH);
            else
                RestoreAppViewportIfScaled();
            return false;
        }
        if (S().upOutputPrograms.count(p))
        {
            RestoreFpDepthUnitIfBound();
            if (S().real.glViewport && S().width > 0 && S().height > 0)
            {
                InternalGuard guard;
                S().real.glViewport(0, 0, S().width, S().height);
                S().viewportCurrentlyScaled = false;
            }
            S().sawUpscalerShaderThisFrame = true;
            S().boundFboIsMainScene = false;
            S().boundFboIsPingPong = false;
            if (S().sawTrueHdrThisFrame && !S().warnedTrueHdrOrder)
            {
                S().warnedTrueHdrOrder = true;
                omwhdr::LogWarn("[DLSS/FSR] WARNING: true_hdr.omwfx ran BEFORE omw_dlss_fsr! Move true_hdr to the bottom of your F2 shader list.");
            }
            if (S().logicalDrawFbo != 0)
            {
                GLuint outTex = 0;
                CaptureBoundColorAttachment(outTex);
                if (outTex > 0 && S().pingPongColorTextures.insert(outTex).second)
                    S().fboCache.clear();
            }

            const omwlinux::UpscalerSettings thisFrameSettings = S().activeUpSettings;
            const UnifiedMetaData meta = ReadUnifiedMeta();
            if (meta.cam.valid)
            {
                S().lastCam = meta.cam;
                S().activeUpSettings = meta.up;
            }

            // Lazily initialize headless Vulkan upscaler if running on raw GLX/EGL without SDL2 Vulkan surface
            if (!S().engine.IsInitialized() && S().width >= 160 && S().height >= 120 && !S().activeVisWin)
            {
                InternalGuard guard;
                S().engine.InitializeHeadless(S().width, S().height, S().real.interop);
            }

            if (S().upscalerActiveThisFrame &&
                S().upColorTex && S().upDepthTex && S().upMvecTex &&
                S().engine.IsInitialized())
            {
                GLint dstDrawFbo = 0;
                S().real.interop.glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &dstDrawFbo);

                const auto now = Clock::now();
                const float dtMs = std::chrono::duration<float, std::milli>(now - S().lastUpFrameTime).count();
                S().lastUpFrameTime = now;

                omwlinux::UpscalerSettings runSettings = S().activeUpSettings;
                if (runSettings.backend == omwlinux::UpscalerBackend::Off &&
                    thisFrameSettings.backend != omwlinux::UpscalerBackend::Off)
                    runSettings.backend = thisFrameSettings.backend;
                runSettings.quality = thisFrameSettings.quality;
                runSettings.customScale = thisFrameSettings.customScale;
                // Keep runSettings.linearHdr from Frame N's meta so it matches up_color (zero 1-frame flash).

                const bool directToPresent = S().virtualFboActive && S().logicalDrawFbo == 0 &&
                                             !S().uiOverlayActive && S().engine.IsWindowed();

                InternalGuard guard;
                const bool upOk = S().engine.ExecuteUpscale(
                    S().real.interop,
                    S().upColorTex,
                    S().upDepthTex,
                    S().upMvecTex,
                    static_cast<GLuint>(dstDrawFbo),
                    S().renderW,
                    S().renderH,
                    S().jitterPxX,
                    S().jitterPxY,
                    dtMs,
                    S().lastCam,
                    runSettings,
                    directToPresent);

                // Only upscale OpenMW's Unit_Depth & Unit_Normals when downstream post-shaders follow omw_dlss_fsr.
                if (!directToPresent)
                    UpscalePostProcessAuxBuffers();

                if (upOk)
                {
                    ++S().statsUpscaled;
                    if (S().virtualFboActive && S().logicalDrawFbo == 0 && !S().uiOverlayActive)
                    {
                        S().real.interop.glBindFramebuffer(GL_READ_FRAMEBUFFER, S().hdrSceneFbo);
                        SwitchToUiOverlayFbo();
                    }
                    return true;
                }
            }

            if (S().virtualFboActive && S().logicalDrawFbo == 0 && !S().uiOverlayActive &&
                isNonIndexed && vertexCount == 3 && instanceCount <= 1 && S().real.glDrawArrays)
            {
                InternalGuard guard;
                S().real.interop.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, S().hdrSceneFbo);
                S().real.glDrawArrays(mode, firstVertex, vertexCount);
                S().real.interop.glBindFramebuffer(GL_READ_FRAMEBUFFER, S().hdrSceneFbo);
                SwitchToUiOverlayFbo();
                return true;
            }
            return false;
        }

        // 2. Stock unmodified true_hdr.omwfx output pass
        if (S().virtualFboActive && !S().uiOverlayActive && S().trueHdrPrograms.count(p))
        {
            const auto stIt = S().trueHdrProgramStatics.find(p);
            const omwhdr::TrueHdrStatics statics = (stIt != S().trueHdrProgramStatics.end()) ? stIt->second : omwhdr::TrueHdrStatics{};
            if (auto it = S().trueHdrEmissiveToggleLoc.find(p); it != S().trueHdrEmissiveToggleLoc.end() && S().real.glGetUniformiv)
            {
                GLint tv = 0;
                S().real.glGetUniformiv(p, it->second, &tv);
                S().emissiveBoostEnabled = (tv != 0);
            }
            else if (statics.emissiveBoost)
            {
                S().emissiveBoostEnabled = *statics.emissiveBoost;
            }
            if (statics.paperWhiteNits)
                S().scenePaperWhiteNits = *statics.paperWhiteNits;
            if (auto it = S().trueHdrUiNitsLoc.find(p); it != S().trueHdrUiNitsLoc.end() && S().real.glGetUniformfv)
            {
                GLfloat nits = 200.0f;
                S().real.glGetUniformfv(p, it->second, &nits);
                if (nits >= 10.0f && nits <= 2000.0f)
                    S().uiPaperWhiteNits = nits;
            }
            else if (statics.uiPaperWhiteNits)
            {
                S().uiPaperWhiteNits = *statics.uiPaperWhiteNits;
            }
            if (auto it = S().trueHdrGamma22Loc.find(p); it != S().trueHdrGamma22Loc.end() && S().real.glGetUniformiv)
            {
                GLint g22 = 1;
                S().real.glGetUniformiv(p, it->second, &g22);
                S().uiGamma22Decode = (g22 != 0);
            }
            else if (statics.gamma22Decode)
            {
                S().uiGamma22Decode = *statics.gamma22Decode;
            }

            bool sdrOutputActive = false;
            if (auto sdrIt = S().trueHdrSdrOutputLoc.find(p); sdrIt != S().trueHdrSdrOutputLoc.end() && S().real.glUniform1f)
            {
                sdrOutputActive = !S().engine.IsHdrSwapchain();
                S().real.glUniform1f(sdrIt->second, sdrOutputActive ? 1.0f : 0.0f);
            }

            S().sawTrueHdrThisFrame = true;
            S().trueHdrOutputsLinearThisFrame = !sdrOutputActive;
            if (S().logicalDrawFbo == 0 && isNonIndexed && instanceCount <= 1 && S().real.glDrawArrays)
            {
                InternalGuard guard;
                S().real.interop.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, S().hdrSceneFbo);
                S().real.glDrawArrays(mode, firstVertex, vertexCount);
                S().real.interop.glBindFramebuffer(GL_READ_FRAMEBUFFER, S().hdrSceneFbo);
                SwitchToUiOverlayFbo();
                return true;
            }
            return false;
        }

        // 3. Standalone SDR / third-party post-FX final fullscreen triangle into FBO 0 -> separate MyGUI!
        if (S().virtualFboActive && !S().uiOverlayActive && S().sawUpscalerShaderThisFrame &&
            S().logicalDrawFbo == 0 && isNonIndexed && vertexCount == 3 && instanceCount <= 1 && S().real.glDrawArrays)
        {
            InternalGuard guard;
            S().real.interop.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, S().hdrSceneFbo);
            S().real.glDrawArrays(mode, firstVertex, vertexCount);
            S().real.interop.glBindFramebuffer(GL_READ_FRAMEBUFFER, S().hdrSceneFbo);
            SwitchToUiOverlayFbo();
            return true;
        }

        return false;
    }

    // Forward declaration of exported hook functions for GetProcAddress lookup table
    void* LookupHookedProc(const char* name);

    void OnFboAttachmentChanged(GLenum target)
    {
        if (!S().isTargetProcess || S().inInternal)
            return;
        if (target == GL_FRAMEBUFFER || target == GL_DRAW_FRAMEBUFFER)
        {
            if (S().logicalDrawFbo != 0)
            {
                S().fboCache.erase(S().logicalDrawFbo);
                S().objMv.OnFboModified(S().logicalDrawFbo);
            }
            if (!IsCompilingDisplayList())
            {
                const bool isMain = RefreshBoundFboIsMainScene();
                SyncObjMvFboAttachment();
                if (S().upscalerActiveThisFrame && isMain)
                {
                    ApplyScaledViewport(S().renderW, S().renderH);
                    UploadSceneUniforms(S().currentProgram, true);
                }
            }
        }
        else if (target == GL_READ_FRAMEBUFFER && S().logicalReadFbo != 0)
        {
            S().fboCache.erase(S().logicalReadFbo);
        }
    }

    omwmv::DrawPrepResult PrepareObjMvDraw(
        bool isDisplayList, GLuint listId, bool isNonIndexed, GLenum mode, GLsizei count, const void* indices)
    {
        if (!S().isTargetProcess || S().inInternal || S().inDisplayList || !S().objMvActiveThisFrame ||
            !(S().boundFboIsMainSceneColor || S().boundFboIsFirstPerson) || S().boundDrawFbo == 0)
            return {};
        auto it = S().scenePrograms.find(S().currentProgram);
        const bool writesObjMv = (it != S().scenePrograms.end()) && it->second.writesObjMvFrag && (it->second.prevMvpLoc >= 0);
        InternalGuard guard;
        if (!S().objMv.IsAttachedOnBoundFbo())
        {
            if (!writesObjMv)
                return {};
            const int cw = S().upscalerActiveThisFrame ? S().renderW : S().width;
            const int ch = S().upscalerActiveThisFrame ? S().renderH : S().height;
            S().objMv.AttachToBoundMainSceneFbo(
                S().objMvGl, S().boundDrawFbo, S().width, S().height,
                S().boundFboSamples, cw, ch, S().boundFboIsFirstPerson);
            if (!S().objMv.IsAttachedOnBoundFbo())
                return {};
        }
        float dummyMode = 0.0f;
        return S().objMv.PrepareMainSceneDraw(
            S().objMvGl,
            isDisplayList,
            listId,
            isNonIndexed,
            mode,
            count,
            indices,
            writesObjMv,
            (it != S().scenePrograms.end()) ? it->second.mvModeLoc : -1,
            (it != S().scenePrograms.end()) ? it->second.prevMvpLoc : -1,
            (it != S().scenePrograms.end()) ? it->second.prevPosAttrLoc : -1,
            (it != S().scenePrograms.end()) ? it->second.cachedMvMode : dummyMode,
            S().boundFboIsFirstPerson);
    }

    void FinishObjMvDraw(const omwmv::DrawPrepResult& prep)
    {
        if (prep.boundPrevPosAttrib)
        {
            InternalGuard guard;
            S().objMv.FinishMainSceneDraw(S().objMvGl, prep);
        }
    }

    __attribute__((constructor)) void OnLoad()
    {
        EnsureBootstrap();
    }
}

#pragma GCC visibility push(default)
extern "C"
{
    // ---- SDL2 Window / Context / Swap Hooks ----

    SDL_Window* SDL_CreateWindow(const char* title, int x, int y, int w, int h, Uint32 flags)
    {
        EnsureBootstrap();
        auto realCreate = ResolveSdl(S().real.SDL_CreateWindow, "SDL_CreateWindow");
        if (!realCreate)
            return nullptr;

        if (!S().isTargetProcess || S().vulkanWindowDisabled || !(flags & kSdlWindowOpenGl))
            return realCreate(title, x, y, w, h, flags);

        auto vkGetExts = ResolveSdl(S().real.SDL_Vulkan_GetInstanceExtensions, "SDL_Vulkan_GetInstanceExtensions");
        auto vkCreateSurf = ResolveSdl(S().real.SDL_Vulkan_CreateSurface, "SDL_Vulkan_CreateSurface");
        if (!vkGetExts || !vkCreateSurf)
        {
            S().vulkanWindowDisabled = true;
            return realCreate(title, x, y, w, h, flags);
        }

        const Uint32 visFlags = (flags & ~kSdlWindowOpenGl) | kSdlWindowVulkan;
        SDL_Window* visWin = realCreate(title, x, y, w, h, visFlags);
        if (!visWin)
        {
            S().vulkanWindowDisabled = true;
            return realCreate(title, x, y, w, h, flags);
        }

        omwlinux::SdlVulkanTarget probe{ visWin, vkGetExts, vkCreateSurf };
        if (!omwlinux::VkUpscalerEngine::ProbeVulkanSurfaceSupport(probe, false))
        {
            if (auto realDestroy = ResolveSdl(S().real.SDL_DestroyWindow, "SDL_DestroyWindow"))
                realDestroy(visWin);
            S().vulkanWindowDisabled = true;
            omwhdr::LogWarn("[Linux] Vulkan surface probe failed; staying on native OpenGL window (headless SR still available).");
            return realCreate(title, x, y, w, h, flags);
        }

        SDL_Window* hiddenGl = realCreate("openmw-dlss-gl", 0, 0, 1, 1, kSdlWindowOpenGl | kSdlWindowHidden);
        if (!hiddenGl)
        {
            if (auto realDestroy = ResolveSdl(S().real.SDL_DestroyWindow, "SDL_DestroyWindow"))
                realDestroy(visWin);
            return nullptr;
        }

        Uint32 winId = 0;
        if (auto getId = ResolveSdl(S().real.SDL_GetWindowID, "SDL_GetWindowID"))
            winId = getId(visWin);

        {
            std::lock_guard<std::mutex> lock(S().mutex);
            S().visToHidden[visWin] = hiddenGl;
            if (winId != 0)
                S().idToVisWin[winId] = visWin;
            if (!S().eventWatchRegistered)
            {
                if (auto addWatch = ResolveSdl(S().real.SDL_AddEventWatch, "SDL_AddEventWatch"))
                {
                    addWatch(&OnSdlEventWatch, nullptr);
                    S().eventWatchRegistered = true;
                }
            }
        }

        int dw = w, dh = h;
        QueryVisibleDrawableSize(visWin, dw, dh);
        if (dw >= 64 && dh >= 64)
        {
            S().liveW.store(dw, std::memory_order_relaxed);
            S().liveH.store(dh, std::memory_order_relaxed);
        }
        omwhdr::LogInfo("[Linux] Created Vulkan visible window (%dx%d, drawable=%dx%d) + hidden OpenGL backing window.", w, h, dw, dh);
        return visWin;
    }

    void SDL_DestroyWindow(SDL_Window* window)
    {
        EnsureBootstrap();
        SDL_Window* hiddenGl = nullptr;
        if (S().isTargetProcess && window)
        {
            {
                std::lock_guard<std::mutex> lock(S().mutex);
                if (auto it = S().visToHidden.find(window); it != S().visToHidden.end())
                {
                    hiddenGl = it->second;
                    S().visToHidden.erase(it);
                }
                for (auto idIt = S().idToVisWin.begin(); idIt != S().idToVisWin.end(); )
                {
                    if (idIt->second == window) idIt = S().idToVisWin.erase(idIt);
                    else ++idIt;
                }
            }
            S().initialViewportDone.erase(window);
            if (S().engine.IsInitialized() && S().engine.TargetWindow() == window)
                S().engine.Shutdown(S().glLoaded ? &S().real.interop : nullptr);
            if (S().activeVisWin == window)
                S().activeVisWin = nullptr;
        }
        if (auto realDestroy = ResolveSdl(S().real.SDL_DestroyWindow, "SDL_DestroyWindow"))
        {
            if (hiddenGl) realDestroy(hiddenGl);
            realDestroy(window);
        }
    }

    Uint32 SDL_GetWindowFlags(SDL_Window* window)
    {
        EnsureBootstrap();
        auto realFlags = ResolveSdl(S().real.SDL_GetWindowFlags, "SDL_GetWindowFlags");
        if (!realFlags) return 0;
        Uint32 f = realFlags(window);
        if (S().isTargetProcess && window && FindHiddenWindow(window) != nullptr)
            f = (f & ~kSdlWindowVulkan) | kSdlWindowOpenGl;
        return f;
    }

    void SDL_SetWindowSize(SDL_Window* window, int w, int h)
    {
        EnsureBootstrap();
        if (auto realSet = ResolveSdl(S().real.SDL_SetWindowSize, "SDL_SetWindowSize"))
            realSet(window, w, h);
        if (S().isTargetProcess && window && FindHiddenWindow(window) != nullptr)
        {
            int dw = w, dh = h;
            QueryVisibleDrawableSize(window, dw, dh);
            if (dw >= 64 && dh >= 64)
            {
                S().liveW.store(dw, std::memory_order_relaxed);
                S().liveH.store(dh, std::memory_order_relaxed);
            }
        }
    }

    void SDL_GL_GetDrawableSize(SDL_Window* window, int* w, int* h)
    {
        EnsureBootstrap();
        if (S().isTargetProcess && window && FindHiddenWindow(window) != nullptr)
        {
            int dw = 0, dh = 0;
            QueryVisibleDrawableSize(window, dw, dh);
            if (dw >= 64 && dh >= 64)
            {
                S().liveW.store(dw, std::memory_order_relaxed);
                S().liveH.store(dh, std::memory_order_relaxed);
            }
            if (w) *w = dw;
            if (h) *h = dh;
            return;
        }
        if (auto realGet = ResolveSdl(S().real.SDL_GL_GetDrawableSize, "SDL_GL_GetDrawableSize"))
            realGet(window, w, h);
    }

    SDL_GLContext SDL_GL_CreateContext(SDL_Window* window)
    {
        EnsureBootstrap();
        auto realCreate = ResolveSdl(S().real.SDL_GL_CreateContext, "SDL_GL_CreateContext");
        if (!realCreate) return nullptr;
        if (S().isTargetProcess && window)
        {
            if (SDL_Window* hiddenGl = FindHiddenWindow(window))
            {
                SDL_GLContext ctx = realCreate(hiddenGl);
                if (ctx) ActivateContextForVisibleWindow(window);
                return ctx;
            }
        }
        return realCreate(window);
    }

    void SDL_GL_DeleteContext(SDL_GLContext context)
    {
        EnsureBootstrap();
        if (S().isTargetProcess)
        {
            if (S().engine.IsInitialized())
                S().engine.Shutdown(S().glLoaded ? &S().real.interop : nullptr);
            if (S().glLoaded)
            {
                InternalGuard guard;
                S().objMv.DestroyAllGlResources(S().objMvGl);
            }
            DestroyVirtualFbos();
            S().virtualFboActive = false;
            S().fboCache.clear();
            S().sceneColorTextures.clear();
            S().pingPongColorTextures.clear();
        }
        if (auto realDel = ResolveSdl(S().real.SDL_GL_DeleteContext, "SDL_GL_DeleteContext"))
            realDel(context);
    }

    int SDL_GL_MakeCurrent(SDL_Window* window, SDL_GLContext context)
    {
        EnsureBootstrap();
        auto realMc = ResolveSdl(S().real.SDL_GL_MakeCurrent, "SDL_GL_MakeCurrent");
        if (!realMc) return -1;
        if (S().isTargetProcess && window)
        {
            if (SDL_Window* hiddenGl = FindHiddenWindow(window))
            {
                int rc = realMc(hiddenGl, context);
                if (rc == 0 && context != nullptr)
                    ActivateContextForVisibleWindow(window);
                return rc;
            }
        }
        return realMc(window, context);
    }

    int SDL_GL_SetSwapInterval(int interval)
    {
        EnsureBootstrap();
        if (S().isTargetProcess && !S().vulkanWindowDisabled)
        {
            bool hasTracked = false;
            {
                std::lock_guard<std::mutex> lock(S().mutex);
                hasTracked = !S().visToHidden.empty();
            }
            if (hasTracked)
            {
                S().swapInterval = interval;
                if (auto realSet = ResolveSdl(S().real.SDL_GL_SetSwapInterval, "SDL_GL_SetSwapInterval"))
                    realSet(0);
                return 0;
            }
        }
        if (auto realSet = ResolveSdl(S().real.SDL_GL_SetSwapInterval, "SDL_GL_SetSwapInterval"))
            return realSet(interval);
        return -1;
    }

    void SDL_GL_SwapWindow(SDL_Window* window)
    {
        EnsureBootstrap();
        if (!S().isTargetProcess || S().vulkanWindowDisabled || !window || FindHiddenWindow(window) == nullptr)
        {
            if (S().isTargetProcess)
            {
                RestoreAppViewportIfScaled();
                ++S().frameCounter;
                EndOfFrameReset();
            }
            if (auto realSwap = ResolveSdl(S().real.SDL_GL_SwapWindow, "SDL_GL_SwapWindow"))
                realSwap(window);
            return;
        }

        EnsureGlExtensions();
        RestoreAppViewportIfScaled();
        ++S().frameCounter;

        int curW = 0, curH = 0;
        QueryVisibleDrawableSize(window, curW, curH);

        if (S().virtualFboActive && S().hdrSceneFbo && S().fboW >= 64 && S().fboH >= 64)
        {
            InternalGuard guard;
            if (!S().engine.IsInitialized() && S().initFailures < 2)
            {
                int refreshHz = 0;
                {
                    struct SdlDisplayMode { uint32_t format; int w; int h; int refresh_rate; void* driverdata; };
                    using PfnGetDispIdx = int (*)(SDL_Window*);
                    using PfnGetCurMode = int (*)(int, SdlDisplayMode*);
                    PfnGetDispIdx getIdx = nullptr;
                    PfnGetCurMode getMode = nullptr;
                    ResolveSdl(getIdx, "SDL_GetWindowDisplayIndex");
                    ResolveSdl(getMode, "SDL_GetCurrentDisplayMode");
                    if (getIdx && getMode)
                    {
                        SdlDisplayMode dm{};
                        const int idx = getIdx(window);
                        if (idx >= 0 && getMode(idx, &dm) == 0 && dm.refresh_rate > 0)
                            refreshHz = dm.refresh_rate;
                    }
                }
                omwlinux::SdlVulkanTarget target{
                    window,
                    ResolveSdl(S().real.SDL_Vulkan_GetInstanceExtensions, "SDL_Vulkan_GetInstanceExtensions"),
                    ResolveSdl(S().real.SDL_Vulkan_CreateSurface, "SDL_Vulkan_CreateSurface"),
                    refreshHz
                };
                if (!S().engine.InitializeWindowed(target, S().fboW, S().fboH, S().swapInterval, S().real.interop))
                    ++S().initFailures;
            }
            else if (S().engine.IsInitialized() &&
                     (S().engine.Width() != S().fboW || S().engine.Height() != S().fboH ||
                      S().engine.SwapInterval() != S().swapInterval))
            {
                if (curW >= 64 && curH >= 64)
                    S().engine.Resize(S().fboW, S().fboH, S().swapInterval, S().real.interop);
            }

            if (S().engine.IsWindowed())
            {
                omwlinux::CameraMeta cam = S().upMetaRanThisFrame ? S().lastCam : omwlinux::CameraMeta{};
                if (!S().upMetaRanThisFrame)
                {
                    cam.fg.backend = S().lastCam.fg.backend;
                    cam.fg.mode = 0;
                    cam.fg.debugView = 0;
                }
                const GLuint fgDepth = S().upMetaRanThisFrame ? S().upDepthTex : 0;
                const GLuint fgMvec = S().upMetaRanThisFrame ? S().upMvecTex : 0;

                const auto presNow = Clock::now();
                const float presDtMs = std::chrono::duration<float, std::milli>(presNow - S().lastPresFrameTime).count();
                S().lastPresFrameTime = presNow;

                const float activeUiNits = S().sawTrueHdrThisFrame ? S().uiPaperWhiteNits : 200.0f;
                const bool activeUiGamma22 = S().sawTrueHdrThisFrame ? S().uiGamma22Decode : true;

                const bool ok = S().engine.PresentFrame(
                    S().real.interop,
                    S().hdrSceneTex,
                    S().uiOverlayTex,
                    fgDepth,
                    fgMvec,
                    S().hasUiDrawsThisFrame,
                    S().trueHdrOutputsLinearThisFrame,
                    activeUiNits,
                    200.0f,
                    S().scenePaperWhiteNits,
                    presDtMs,
                    cam,
                    cam.fg,
                    activeUiGamma22);

                if (!ok && curW >= 64 && curH >= 64)
                {
                    S().engine.Resize(curW, curH, S().swapInterval, S().real.interop);
                }
                else if (ok)
                {
                    ++S().statsBaseFrames;
                    const auto now = Clock::now();
                    const double sec = std::chrono::duration<double>(now - S().lastStatsTime).count();
                    if (sec >= 2.0)
                    {
                        const double baseFps = static_cast<double>(S().statsBaseFrames) / sec;
                        omwhdr::LogInfo("[DLSS/FSR-Linux] base=%.1f FPS | FG=%s (mode=%d batch=%ux) | SR=%s (%dx%d->%dx%d, up=%llu/%llu) | interop=%s",
                            baseFps,
                            S().engine.ActiveFgBackendName(),
                            cam.fg.mode,
                            S().engine.LastPresentedCount(),
                            S().upscalerActiveThisFrame ? S().engine.ActiveUpscalerName() : "Off",
                            S().renderW, S().renderH, S().width, S().height,
                            static_cast<unsigned long long>(S().statsUpscaled),
                            static_cast<unsigned long long>(S().statsBaseFrames),
                            S().engine.InteropModeName());
                        S().lastStatsTime = now;
                        S().statsBaseFrames = 0;
                        S().statsUpscaled = 0;
                    }
                }
            }
        }

        if (curW >= 64 && curH >= 64)
        {
            if (curW != S().width || curH != S().height)
            {
                S().pingPongColorTextures.clear();
                S().sawUpscalerShaderThisFrame = false;
            }
            S().width = curW;
            S().height = curH;
            S().liveW.store(curW, std::memory_order_relaxed);
            S().liveH.store(curH, std::memory_order_relaxed);
            S().virtualFboActive = EnsureVirtualFbos(curW, curH);
        }
        if (S().real.interop.glBindFramebuffer)
        {
            InternalGuard guard;
            if (S().logicalDrawFbo == 0)
                S().real.interop.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, S().virtualFboActive ? S().hdrSceneFbo : 0);
            if (S().logicalReadFbo == 0)
                S().real.interop.glBindFramebuffer(GL_READ_FRAMEBUFFER, S().virtualFboActive ? S().hdrSceneFbo : 0);
        }
        EndOfFrameReset();
    }

    // ---- GLX / EGL Lifecycle Hooks (X11/GLX and Wayland/EGL non-SDL fallback) ----

    void glXSwapBuffers(Display* dpy, GLXDrawable drawable)
    {
        EnsureBootstrap();
        if (S().isTargetProcess && !S().activeVisWin)
        {
            EnsureGlExtensions();
            RestoreAppViewportIfScaled();
            ++S().frameCounter;
            EndOfFrameReset();
        }
        if (auto realFn = ResolveNextOrLib(S().real.glXSwapBuffers, "glXSwapBuffers", "libGLX.so.0", "libGL.so.1"))
            realFn(dpy, drawable);
    }

    int glXMakeCurrent(Display* dpy, GLXDrawable drawable, GLXContext ctx)
    {
        EnsureBootstrap();
        auto realFn = ResolveNextOrLib(S().real.glXMakeCurrent, "glXMakeCurrent", "libGLX.so.0", "libGL.so.1");
        int rc = realFn ? realFn(dpy, drawable, ctx) : 0;
        if (S().isTargetProcess && rc != 0 && ctx != nullptr && !S().activeVisWin)
            EnsureGlExtensions();
        return rc;
    }

    void glXDestroyContext(Display* dpy, GLXContext ctx)
    {
        EnsureBootstrap();
        if (S().isTargetProcess && !S().activeVisWin && S().engine.IsInitialized())
        {
            S().engine.Shutdown(S().glLoaded ? &S().real.interop : nullptr);
            if (S().glLoaded)
            {
                InternalGuard guard;
                S().objMv.DestroyAllGlResources(S().objMvGl);
            }
            DestroyAuxUpscaleFbos();
            S().fboCache.clear();
            S().sceneColorTextures.clear();
            S().pingPongColorTextures.clear();
        }
        if (auto realFn = ResolveNextOrLib(S().real.glXDestroyContext, "glXDestroyContext", "libGLX.so.0", "libGL.so.1"))
            realFn(dpy, ctx);
    }

    EGLBoolean eglSwapBuffers(EGLDisplay dpy, EGLSurface surface)
    {
        EnsureBootstrap();
        if (S().isTargetProcess && !S().activeVisWin)
        {
            EnsureGlExtensions();
            RestoreAppViewportIfScaled();
            ++S().frameCounter;
            EndOfFrameReset();
        }
        if (auto realFn = ResolveNextOrLib(S().real.eglSwapBuffers, "eglSwapBuffers", "libEGL.so.1", nullptr))
            return realFn(dpy, surface);
        return 0;
    }

    EGLBoolean eglMakeCurrent(EGLDisplay dpy, EGLSurface draw, EGLSurface read, EGLContext ctx)
    {
        EnsureBootstrap();
        auto realFn = ResolveNextOrLib(S().real.eglMakeCurrent, "eglMakeCurrent", "libEGL.so.1", nullptr);
        EGLBoolean rc = realFn ? realFn(dpy, draw, read, ctx) : 0;
        if (S().isTargetProcess && rc != 0 && ctx != nullptr && !S().activeVisWin)
            EnsureGlExtensions();
        return rc;
    }

    EGLBoolean eglDestroyContext(EGLDisplay dpy, EGLContext ctx)
    {
        EnsureBootstrap();
        if (S().isTargetProcess && !S().activeVisWin && S().engine.IsInitialized())
        {
            S().engine.Shutdown(S().glLoaded ? &S().real.interop : nullptr);
            if (S().glLoaded)
            {
                InternalGuard guard;
                S().objMv.DestroyAllGlResources(S().objMvGl);
            }
            DestroyAuxUpscaleFbos();
            S().fboCache.clear();
            S().sceneColorTextures.clear();
            S().pingPongColorTextures.clear();
        }
        if (auto realFn = ResolveNextOrLib(S().real.eglDestroyContext, "eglDestroyContext", "libEGL.so.1", nullptr))
            return realFn(dpy, ctx);
        return 0;
    }

    // ---- ProcAddress Hooks ----

    void* SDL_GL_GetProcAddress(const char* proc)
    {
        EnsureBootstrap();
        if (S().isTargetProcess && proc)
        {
            if (void* hooked = LookupHookedProc(proc))
                return hooked;
        }
        auto realFn = ResolveSdl(S().real.SDL_GL_GetProcAddress, "SDL_GL_GetProcAddress");
        return realFn ? realFn(proc) : nullptr;
    }

    void* glXGetProcAddress(const GLubyte* procName)
    {
        EnsureBootstrap();
        if (S().isTargetProcess && procName)
        {
            if (void* hooked = LookupHookedProc(reinterpret_cast<const char*>(procName)))
                return hooked;
        }
        auto realFn = ResolveNextOrLib(S().real.glXGetProcAddress, "glXGetProcAddress", "libGLX.so.0", "libGL.so.1");
        return realFn ? realFn(procName) : nullptr;
    }

    void* glXGetProcAddressARB(const GLubyte* procName)
    {
        EnsureBootstrap();
        if (S().isTargetProcess && procName)
        {
            if (void* hooked = LookupHookedProc(reinterpret_cast<const char*>(procName)))
                return hooked;
        }
        auto realFn = ResolveNextOrLib(S().real.glXGetProcAddressARB, "glXGetProcAddressARB", "libGLX.so.0", "libGL.so.1");
        return realFn ? realFn(procName) : nullptr;
    }

    void* eglGetProcAddress(const char* procname)
    {
        EnsureBootstrap();
        if (S().isTargetProcess && procname)
        {
            if (void* hooked = LookupHookedProc(procname))
                return hooked;
        }
        auto realFn = ResolveNextOrLib(S().real.eglGetProcAddress, "eglGetProcAddress", "libEGL.so.1", nullptr);
        return realFn ? realFn(procname) : nullptr;
    }

    // ---- FP16 FBO Upgrade Hooks ----

    void glTexImage2D(GLenum target, GLint level, GLint internalformat, GLsizei width, GLsizei height, GLint border, GLenum format, GLenum type, const void* pixels)
    {
        EnsureBootstrap();
        auto realFn = ResolveGlCore(S().real.interop.glTexImage2D, "glTexImage2D");
        if (!realFn) return;
        if (S().isTargetProcess && !S().inInternal && target == GL_TEXTURE_2D && level == 0 && pixels == nullptr &&
            ShouldUpgradeRgba8(static_cast<GLenum>(internalformat), width, height))
        {
            internalformat = GL_RGBA16F;
            type = GL_HALF_FLOAT;
            if (++S().upgradedCount <= 12)
                omwhdr::LogInfo("[DLSS/FSR] Upgraded OpenMW FBO texture (%dx%d) RGBA8 -> RGBA16F", width, height);
        }
        realFn(target, level, internalformat, width, height, border, format, type, pixels);
    }

    void glDeleteTextures(GLsizei n, const GLuint* textures)
    {
        EnsureBootstrap();
        auto realFn = ResolveGlCore(S().real.interop.glDeleteTextures, "glDeleteTextures");
        if (!realFn) return;
        if (S().isTargetProcess && !S().inInternal && textures && n > 0)
        {
            bool erasedPingPong = false;
            for (GLsizei i = 0; i < n; ++i)
            {
                const GLuint id = textures[i];
                if (id == 0) continue;
                S().sceneColorTextures.erase(id);
                if (S().pingPongColorTextures.erase(id) > 0)
                    erasedPingPong = true;
            }
            if (erasedPingPong)
                S().fboCache.clear();
        }
        realFn(n, textures);
    }

    void glTexStorage2D(GLenum target, GLsizei levels, GLenum internalformat, GLsizei width, GLsizei height)
    {
        EnsureBootstrap();
        EnsureGlExtensions();
        if (!S().real.glTexStorage2D) return;
        bool upgraded = false;
        if (S().isTargetProcess && !S().inInternal && target == GL_TEXTURE_2D && levels == 1 &&
            ShouldUpgradeRgba8(internalformat, width, height))
        {
            internalformat = GL_RGBA16F;
            upgraded = true;
        }
        // Guard against OSG 3.6.5 re-calling glTexStorage2D on an immutable texture with identical params
        if (S().isTargetProcess && !S().inInternal && target == GL_TEXTURE_2D &&
            S().real.glGetTexParameteriv && S().real.interop.glGetTexLevelParameteriv)
        {
            GLint immutable = 0;
            S().real.glGetTexParameteriv(target, GL_TEXTURE_IMMUTABLE_FORMAT, &immutable);
            if (immutable == GL_TRUE)
            {
                GLint immLevels = 0, curW = 0, curH = 0, curFmt = 0;
                S().real.glGetTexParameteriv(target, GL_TEXTURE_IMMUTABLE_LEVELS, &immLevels);
                S().real.interop.glGetTexLevelParameteriv(target, 0, GL_TEXTURE_WIDTH, &curW);
                S().real.interop.glGetTexLevelParameteriv(target, 0, GL_TEXTURE_HEIGHT, &curH);
                S().real.interop.glGetTexLevelParameteriv(target, 0, GL_TEXTURE_INTERNAL_FORMAT, &curFmt);
                if (immLevels == levels && curW == width && curH == height &&
                    static_cast<GLenum>(curFmt) == internalformat)
                    return;
            }
        }
        if (upgraded && ++S().upgradedCount <= 12)
            omwhdr::LogInfo("[DLSS/FSR] Upgraded OpenMW FBO storage (%dx%d) RGBA8 -> RGBA16F", width, height);
        S().real.glTexStorage2D(target, levels, internalformat, width, height);
    }

    void glRenderbufferStorage(GLenum target, GLenum internalformat, GLsizei width, GLsizei height)
    {
        EnsureBootstrap();
        EnsureGlExtensions();
        if (!S().real.interop.glRenderbufferStorage) return;
        if (S().isTargetProcess && !S().inInternal && ShouldUpgradeRgba8(internalformat, width, height))
            internalformat = GL_RGBA16F;
        S().real.interop.glRenderbufferStorage(target, internalformat, width, height);
    }

    void glRenderbufferStorageMultisample(GLenum target, GLsizei samples, GLenum internalformat, GLsizei width, GLsizei height)
    {
        EnsureBootstrap();
        EnsureGlExtensions();
        if (!S().real.glRenderbufferStorageMultisample) return;
        if (S().isTargetProcess && !S().inInternal && ShouldUpgradeRgba8(internalformat, width, height))
            internalformat = GL_RGBA16F;
        S().real.glRenderbufferStorageMultisample(target, samples, internalformat, width, height);
    }

    // ---- Shader Patching & Program Tracking Hooks ----

    void glShaderSource(GLuint shader, GLsizei count, const GLchar* const* string, const GLint* length)
    {
        EnsureBootstrap();
        EnsureGlExtensions();
        if (!S().real.glShaderSource) return;

        if (S().isTargetProcess && !S().inInternal && string && count > 0)
        {
            std::string combined;
            for (GLsizei i = 0; i < count; ++i)
            {
                if (!string[i]) continue;
                if (length && length[i] >= 0) combined.append(string[i], static_cast<size_t>(length[i]));
                else combined.append(string[i]);
            }

            GLint shaderType = 0;
            if (S().real.glGetShaderiv)
                S().real.glGetShaderiv(shader, GL_SHADER_TYPE, &shaderType);
            const bool isVert = (shaderType == GL_VERTEX_SHADER);
            const bool isFrag = (shaderType == GL_FRAGMENT_SHADER) || (shaderType == 0);

            if (isFrag)
            {
                if (combined.find(omwhdr::kTrueHdrMarker) != std::string::npos)
                {
                    S().trueHdrShaders.insert(shader);
                    S().trueHdrShaderStatics[shader] = omwhdr::ParseTrueHdrStatics(combined);
                }
                if (combined.find(omwup::kMarkerUpMeta) != std::string::npos)
                    S().upMetaShaders.insert(shader);
                if (combined.find(omwup::kMarkerUpColor) != std::string::npos)
                    S().upColorShaders.insert(shader);
                if (combined.find(omwup::kMarkerUpDepth) != std::string::npos)
                    S().upDepthShaders.insert(shader);
                if (combined.find(omwup::kMarkerUpMvec) != std::string::npos)
                    S().upMvecShaders.insert(shader);
                if (combined.find(omwup::kMarkerUpOutput) != std::string::npos)
                    S().upOutputShaders.insert(shader);
            }

            std::string cur;
            bool changed = false;
            auto curView = [&]() -> std::string_view { return changed ? std::string_view(cur) : std::string_view(combined); };
            std::string next;

            if (omwhdr::PatchEmissiveShaderSource(curView(), next))
            {
                cur = std::move(next);
                changed = true;
            }
            if (isVert)
            {
                if (omwup::PatchCoreVertexJitter(curView(), next, true))
                {
                    cur = std::move(next);
                    changed = true;
                }
            }
            if (isFrag)
            {
                if (omwhdr::PatchNightSkyShaderSource(curView(), next))
                {
                    cur = std::move(next);
                    changed = true;
                }
                if (omwhdr::PatchThirdPartyPostShaderSource(curView(), next))
                {
                    cur = std::move(next);
                    changed = true;
                }
                if (omwup::PatchSceneFragmentForUpscaler(curView(), next, true))
                {
                    if (next.find("gl_FragData[2]") != std::string::npos)
                        S().objMvFragShaders.insert(shader);
                    cur = std::move(next);
                    changed = true;
                }
                if (omwup::PatchLuminanceFragmentForUpscaler(curView(), next))
                {
                    cur = std::move(next);
                    changed = true;
                }
                if (omwup::PatchPreUpscalerPostShader(curView(), next))
                {
                    cur = std::move(next);
                    changed = true;
                }
            }

            if (changed)
            {
                const GLchar* ptr = cur.c_str();
                const GLint len = static_cast<GLint>(cur.size());
                S().real.glShaderSource(shader, 1, &ptr, &len);
                return;
            }
        }
        S().real.glShaderSource(shader, count, string, length);
    }

    void glCompileShader(GLuint shader)
    {
        EnsureBootstrap();
        EnsureGlExtensions();
        if (S().real.glCompileShader)
            S().real.glCompileShader(shader);
    }

    void glAttachShader(GLuint program, GLuint shader)
    {
        EnsureBootstrap();
        EnsureGlExtensions();
        if (!S().real.glAttachShader) return;
        if (S().isTargetProcess)
        {
            if (S().trueHdrShaders.count(shader))
            {
                S().trueHdrPrograms.insert(program);
                S().specialPrograms.insert(program);
                S().trueHdrProgramStatics[program] = S().trueHdrShaderStatics[shader];
            }
            if (S().upMetaShaders.count(shader))
            {
                S().upMetaPrograms.insert(program);
                S().specialPrograms.insert(program);
            }
            if (S().upColorShaders.count(shader))
            {
                S().upColorPrograms.insert(program);
                S().specialPrograms.insert(program);
            }
            if (S().upDepthShaders.count(shader))
            {
                S().upDepthPrograms.insert(program);
                S().specialPrograms.insert(program);
            }
            if (S().upMvecShaders.count(shader))
            {
                S().upMvecPrograms.insert(program);
                S().specialPrograms.insert(program);
            }
            if (S().upOutputShaders.count(shader))
            {
                S().upOutputPrograms.insert(program);
                S().specialPrograms.insert(program);
            }
            if (S().objMvFragShaders.count(shader))
                S().objMvFragPrograms.insert(program);
        }
        S().real.glAttachShader(program, shader);
    }

    void glLinkProgram(GLuint program)
    {
        EnsureBootstrap();
        EnsureGlExtensions();
        if (!S().real.glLinkProgram) return;
        S().real.glLinkProgram(program);

        if (S().isTargetProcess && program != 0 && S().real.glGetUniformLocation)
        {
            const GLint eLoc = S().real.glGetUniformLocation(program, "omwHdrEmissiveBoost");
            if (eLoc >= 0) S().emissiveUniformLoc[program] = eLoc;
            else S().emissiveUniformLoc.erase(program);

            const GLint sLoc = S().real.glGetUniformLocation(program, "omwHdrStarGain");
            if (sLoc >= 0) S().starUniformLoc[program] = sLoc;
            else S().starUniformLoc.erase(program);

            if (S().trueHdrPrograms.count(program))
            {
                const GLint tLoc = S().real.glGetUniformLocation(program, "uHdrEmissiveBoost");
                if (tLoc >= 0) S().trueHdrEmissiveToggleLoc[program] = tLoc;
                const GLint sdrLoc = S().real.glGetUniformLocation(program, "omwHdrSdrOutput");
                if (sdrLoc >= 0) S().trueHdrSdrOutputLoc[program] = sdrLoc;
                const GLint uiNitsLoc = S().real.glGetUniformLocation(program, "uUiPaperWhiteNits");
                if (uiNitsLoc >= 0) S().trueHdrUiNitsLoc[program] = uiNitsLoc;
                const GLint g22Loc = S().real.glGetUniformLocation(program, "uGamma22Decode");
                if (g22Loc >= 0) S().trueHdrGamma22Loc[program] = g22Loc;
                if (auto stIt = S().trueHdrProgramStatics.find(program); stIt != S().trueHdrProgramStatics.end())
                {
                    if (stIt->second.emissiveBoost)
                        S().emissiveBoostEnabled = *stIt->second.emissiveBoost;
                    if (stIt->second.uiPaperWhiteNits)
                        S().uiPaperWhiteNits = *stIt->second.uiPaperWhiteNits;
                    if (stIt->second.gamma22Decode)
                        S().uiGamma22Decode = *stIt->second.gamma22Decode;
                }
                omwhdr::LogInfo("[HDR] Identified stock true_hdr.omwfx output pass");
            }
            if (S().upMetaPrograms.count(program))
            {
                S().fboCache.clear();
                S().sceneColorTextures.clear();
                S().engine.ResetUpscalerHistory();
                omwhdr::LogInfo("[DLSS/FSR] Identified omw_dlss_fsr::up_meta pass");
            }
            if (S().upDepthPrograms.count(program))
            {
                FpDepthUniforms du{};
                du.fpDepthSamplerLoc = S().real.glGetUniformLocation(program, "omwUpFpDepth");
                du.hasFpDepthLoc     = S().real.glGetUniformLocation(program, "omwUpHasFpDepth");
                S().depthPrograms[program] = du;
            }
            if (S().upMvecPrograms.count(program))
            {
                MvecUniforms mu{};
                mu.renderResLoc      = S().real.glGetUniformLocation(program, "omwUpRenderRes");
                mu.jitterNdcLoc      = S().real.glGetUniformLocation(program, "omwUpJitterNdc");
                mu.fpDepthSamplerLoc = S().real.glGetUniformLocation(program, "omwUpFpDepth");
                mu.hasFpDepthLoc     = S().real.glGetUniformLocation(program, "omwUpHasFpDepth");
                mu.objMvSamplerLoc   = S().real.glGetUniformLocation(program, "omwUpObjMv");
                mu.hasObjMvLoc       = S().real.glGetUniformLocation(program, "omwUpHasObjMv");
                S().mvecPrograms[program] = mu;
            }
            if (S().upOutputPrograms.count(program))
            {
                omwhdr::LogInfo("[DLSS/FSR] Identified omw_dlss_fsr::up_output bridge pass");
            }

            SceneUniforms su{};
            su.jitterLoc       = S().real.glGetUniformLocation(program, "omwUpscaleJitter");
            su.uvScaleLoc      = S().real.glGetUniformLocation(program, "omwUpscaleUvScale");
            su.sceneUvScaleLoc = S().real.glGetUniformLocation(program, "omwUpscaleSceneUvScale");
            su.mipBiasLoc      = S().real.glGetUniformLocation(program, "omwUpscaleMipBias");
            su.exactMipBiasLoc = S().real.glGetUniformLocation(program, "omwUpscaleExactMipBias");
            su.projMatLoc      = S().real.glGetUniformLocation(program, "projectionMatrix");
            su.viewMatLoc      = S().real.glGetUniformLocation(program, "osg_ViewMatrix");
            su.invViewMatLoc   = S().real.glGetUniformLocation(program, "osg_ViewMatrixInverse");
            su.mvModeLoc       = S().real.glGetUniformLocation(program, "omwMvMode");
            su.prevMvpLoc      = S().real.glGetUniformLocation(program, "omwPrevMvp");
            su.prevPosAttrLoc  = S().real.glGetAttribLocation ? S().real.glGetAttribLocation(program, "omwPrevPos") : -1;
            su.cachedMvMode    = 0.0f;
            su.writesObjMvFrag = (S().objMvFragPrograms.count(program) > 0);
            PreUpPostUniforms preUp{};
            preUp.uvScaleLoc = S().real.glGetUniformLocation(program, "omwPreUpUvScale");
            preUp.jitterLoc  = S().real.glGetUniformLocation(program, "omwPreUpJitterNdc");
            if (preUp.uvScaleLoc >= 0 || preUp.jitterLoc >= 0)
                S().preUpPostPrograms[program] = preUp;
            else
                S().preUpPostPrograms.erase(program);
            if (su.jitterLoc < 0 && su.mipBiasLoc < 0 && su.exactMipBiasLoc < 0 &&
                su.sceneUvScaleLoc < 0 && su.uvScaleLoc >= 0)
                S().luminancePrograms[program] = su.uvScaleLoc;
            else if (su.jitterLoc >= 0 || su.uvScaleLoc >= 0 || su.sceneUvScaleLoc >= 0 ||
                     su.mipBiasLoc >= 0 || su.exactMipBiasLoc >= 0)
                S().scenePrograms[program] = su;
        }
    }

    void glUseProgram(GLuint program)
    {
        EnsureBootstrap();
        EnsureGlExtensions();
        if (!S().real.glUseProgram) return;
        S().real.glUseProgram(program);

        if (S().isTargetProcess && !S().inInternal)
        {
            S().currentProgram = program;
            if (!IsCompilingDisplayList())
            {
                if (S().real.glUniform1f)
                {
                    if (auto it = S().emissiveUniformLoc.find(program); it != S().emissiveUniformLoc.end())
                        S().real.glUniform1f(it->second, (S().sawTrueHdrLastFrame && S().emissiveBoostEnabled) ? 1.5f : 1.0f);
                    if (auto it = S().starUniformLoc.find(program); it != S().starUniformLoc.end())
                        S().real.glUniform1f(it->second, (S().sawTrueHdrLastFrame && S().engine.IsHdrSwapchain()) ? 0.5f : 0.0f);
                }
                if (S().scenePrograms.count(program))
                {
                    const bool scale = S().upscalerActiveThisFrame && S().boundFboIsMainScene;
                    UploadSceneUniforms(program, scale);
                }
                else if (auto lumIt = S().luminancePrograms.find(program);
                         lumIt != S().luminancePrograms.end() && S().real.glUniform2f)
                {
                    const float sx = (S().upscalerActiveThisFrame && S().width > 0)
                        ? (static_cast<float>(S().renderW) / static_cast<float>(S().width)) : 1.0f;
                    const float sy = (S().upscalerActiveThisFrame && S().height > 0)
                        ? (static_cast<float>(S().renderH) / static_cast<float>(S().height)) : 1.0f;
                    S().real.glUniform2f(lumIt->second, sx, sy);
                }
                if (auto preIt = S().preUpPostPrograms.find(program);
                    preIt != S().preUpPostPrograms.end() && S().real.glUniform2f)
                {
                    const bool preUp = S().upscalerActiveThisFrame && !S().sawUpscalerShaderThisFrame &&
                                       S().width > 0 && S().height > 0;
                    if (preIt->second.uvScaleLoc >= 0)
                    {
                        const float sx = preUp ? (static_cast<float>(S().renderW) / static_cast<float>(S().width)) : 1.0f;
                        const float sy = preUp ? (static_cast<float>(S().renderH) / static_cast<float>(S().height)) : 1.0f;
                        S().real.glUniform2f(preIt->second.uvScaleLoc, sx, sy);
                    }
                    if (preIt->second.jitterLoc >= 0)
                    {
                        const float jx = S().upscalerActiveThisFrame ? S().jitterNdcX : 0.0f;
                        const float jy = S().upscalerActiveThisFrame ? S().jitterNdcY : 0.0f;
                        S().real.glUniform2f(preIt->second.jitterLoc, jx, jy);
                    }
                }
            }
        }
    }

    void glDeleteProgram(GLuint program)
    {
        EnsureBootstrap();
        EnsureGlExtensions();
        if (!S().real.glDeleteProgram) return;
        if (S().isTargetProcess)
        {
            S().trueHdrPrograms.erase(program);
            S().trueHdrProgramStatics.erase(program);
            S().trueHdrEmissiveToggleLoc.erase(program);
            S().trueHdrSdrOutputLoc.erase(program);
            S().trueHdrUiNitsLoc.erase(program);
            S().trueHdrGamma22Loc.erase(program);
            S().emissiveUniformLoc.erase(program);
            S().starUniformLoc.erase(program);
            S().scenePrograms.erase(program);
            S().luminancePrograms.erase(program);
            S().preUpPostPrograms.erase(program);
            S().mvecPrograms.erase(program);
            S().depthPrograms.erase(program);
            S().specialPrograms.erase(program);
            S().upMetaPrograms.erase(program);
            S().upColorPrograms.erase(program);
            S().upDepthPrograms.erase(program);
            S().upMvecPrograms.erase(program);
            S().upOutputPrograms.erase(program);
            S().objMvFragPrograms.erase(program);
            if (S().currentProgram == program) S().currentProgram = 0;
        }
        S().real.glDeleteProgram(program);
    }

    void glDeleteShader(GLuint shader)
    {
        EnsureBootstrap();
        EnsureGlExtensions();
        if (!S().real.glDeleteShader) return;
        if (S().isTargetProcess)
        {
            S().trueHdrShaders.erase(shader);
            S().trueHdrShaderStatics.erase(shader);
            S().upMetaShaders.erase(shader);
            S().upColorShaders.erase(shader);
            S().upDepthShaders.erase(shader);
            S().upMvecShaders.erase(shader);
            S().upOutputShaders.erase(shader);
            S().objMvFragShaders.erase(shader);
        }
        S().real.glDeleteShader(shader);
    }

    // ---- Viewport & Framebuffer Hooks ----

    void glViewport(GLint x, GLint y, GLsizei width, GLsizei height)
    {
        EnsureBootstrap();
        auto realFn = ResolveGlCore(S().real.glViewport, "glViewport");
        if (!realFn) return;

        if (S().isTargetProcess && !S().inInternal && !IsCompilingDisplayList())
        {
            S().appVpX = x;
            S().appVpY = y;
            S().appVpW = width;
            S().appVpH = height;
            S().viewportCurrentlyScaled = false;

            // In headless / non-SDL mode, infer target display dimensions from full-screen viewport
            if (!S().activeVisWin && x == 0 && y == 0 && width >= 160 && height >= 120 &&
                (S().width == 0 || (width > S().width && height >= S().height)))
            {
                S().width = width;
                S().height = height;
                S().liveW.store(width, std::memory_order_relaxed);
                S().liveH.store(height, std::memory_order_relaxed);
                if (S().renderW == 0) { S().renderW = width; S().renderH = height; }
            }

            if (S().upscalerActiveThisFrame &&
                x == 0 && y == 0 && width == S().width && height == S().height)
            {
                const bool isMain = RefreshBoundFboIsMainScene();
                if (isMain || WantPreUpPostScaledViewport(S().currentProgram))
                {
                    realFn(0, 0, S().renderW, S().renderH);
                    S().viewportCurrentlyScaled = true;
                    return;
                }
            }
        }
        realFn(x, y, width, height);
    }

    void glBindFramebuffer(GLenum target, GLuint framebuffer)
    {
        EnsureBootstrap();
        EnsureGlExtensions();
        if (!S().real.interop.glBindFramebuffer) return;

        if (S().isTargetProcess && !S().inInternal)
        {
            if (S().virtualFboActive)
            {
                if (framebuffer != 0 && (framebuffer == S().hdrSceneFbo || framebuffer == S().uiOverlayFbo))
                    framebuffer = 0;

                if (target == GL_FRAMEBUFFER || target == GL_DRAW_FRAMEBUFFER)
                    S().logicalDrawFbo = framebuffer;
                if (target == GL_FRAMEBUFFER || target == GL_READ_FRAMEBUFFER)
                    S().logicalReadFbo = framebuffer;

                if (framebuffer == 0)
                {
                    InternalGuard guard;
                    if (target == GL_FRAMEBUFFER)
                    {
                        S().real.interop.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, S().ActiveVirtualDrawFbo());
                        S().real.interop.glBindFramebuffer(GL_READ_FRAMEBUFFER, S().hdrSceneFbo);
                    }
                    else if (target == GL_READ_FRAMEBUFFER)
                    {
                        S().real.interop.glBindFramebuffer(GL_READ_FRAMEBUFFER, S().hdrSceneFbo);
                    }
                    else
                    {
                        S().real.interop.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, S().ActiveVirtualDrawFbo());
                    }
                    S().boundFboIsMainScene = false;
                    S().boundFboIsMainSceneColor = false;
                    S().boundFboIsFirstPerson = false;
                    S().boundFboIsPingPong = false;
                    S().boundDrawFbo = 0;
                    S().boundFboSamples = 1;
                    S().objMv.OnLeaveMainSceneFbo(S().objMvGl);
                    RestoreAppViewportIfScaled();
                    UploadSceneUniforms(S().currentProgram, false);
                    return;
                }
            }
            else
            {
                if (target == GL_FRAMEBUFFER || target == GL_DRAW_FRAMEBUFFER)
                    S().logicalDrawFbo = framebuffer;
                if (target == GL_FRAMEBUFFER || target == GL_READ_FRAMEBUFFER)
                    S().logicalReadFbo = framebuffer;
            }

            S().real.interop.glBindFramebuffer(target, framebuffer);

            if ((target == GL_FRAMEBUFFER || target == GL_DRAW_FRAMEBUFFER) && !IsCompilingDisplayList())
            {
                const bool isMain = RefreshBoundFboIsMainScene();
                SyncObjMvFboAttachment();
                if ((S().upscalerActiveThisFrame && isMain) || WantPreUpPostScaledViewport(S().currentProgram))
                {
                    ApplyScaledViewport(S().renderW, S().renderH);
                    UploadSceneUniforms(S().currentProgram, isMain);
                }
                else if (S().needFullViewportRestore && (isMain || S().boundFboIsPingPong))
                {
                    if (S().real.glViewport && S().width > 0 && S().height > 0)
                    {
                        InternalGuard guard;
                        S().real.glViewport(0, 0, S().width, S().height);
                        S().viewportCurrentlyScaled = false;
                        S().needFullViewportRestore = false;
                    }
                    UploadSceneUniforms(S().currentProgram, false);
                }
                else
                {
                    RestoreAppViewportIfScaled();
                    UploadSceneUniforms(S().currentProgram, false);
                }
            }
            return;
        }
        S().real.interop.glBindFramebuffer(target, framebuffer);
    }

    void glDeleteFramebuffers(GLsizei n, const GLuint* framebuffers)
    {
        EnsureBootstrap();
        EnsureGlExtensions();
        if (!S().real.interop.glDeleteFramebuffers) return;
        bool reboundDraw = false, reboundRead = false;
        if (S().isTargetProcess && !S().inInternal && framebuffers && n > 0)
        {
            for (GLsizei i = 0; i < n; ++i)
            {
                if (framebuffers[i] == 0) continue;
                S().fboCache.erase(framebuffers[i]);
                S().objMv.OnFboDeleted(framebuffers[i]);
                if (framebuffers[i] == S().firstPersonFbo) { S().firstPersonFbo = 0; S().firstPersonDrewThisFrame = false; }
                if (framebuffers[i] == S().logicalDrawFbo) { S().logicalDrawFbo = 0; reboundDraw = true; }
                if (framebuffers[i] == S().logicalReadFbo) { S().logicalReadFbo = 0; reboundRead = true; }
            }
        }
        S().real.interop.glDeleteFramebuffers(n, framebuffers);
        if (S().virtualFboActive && (reboundDraw || reboundRead) && S().real.interop.glBindFramebuffer)
        {
            InternalGuard guard;
            if (reboundDraw) S().real.interop.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, S().ActiveVirtualDrawFbo());
            if (reboundRead) S().real.interop.glBindFramebuffer(GL_READ_FRAMEBUFFER, S().hdrSceneFbo);
        }
    }

    void glFramebufferTexture2D(GLenum target, GLenum attachment, GLenum textarget, GLuint texture, GLint level)
    {
        EnsureBootstrap();
        EnsureGlExtensions();
        if (!S().real.interop.glFramebufferTexture2D) return;
        S().real.interop.glFramebufferTexture2D(target, attachment, textarget, texture, level);
        OnFboAttachmentChanged(target);
    }

    void glFramebufferRenderbuffer(GLenum target, GLenum attachment, GLenum renderbuffertarget, GLuint renderbuffer)
    {
        EnsureBootstrap();
        EnsureGlExtensions();
        if (!S().real.glFramebufferRenderbuffer) return;
        S().real.glFramebufferRenderbuffer(target, attachment, renderbuffertarget, renderbuffer);
        OnFboAttachmentChanged(target);
    }

    void glFramebufferTexture(GLenum target, GLenum attachment, GLuint texture, GLint level)
    {
        EnsureBootstrap();
        EnsureGlExtensions();
        if (!S().real.glFramebufferTexture) return;
        S().real.glFramebufferTexture(target, attachment, texture, level);
        OnFboAttachmentChanged(target);
    }

    void glFramebufferTextureLayer(GLenum target, GLenum attachment, GLuint texture, GLint level, GLint layer)
    {
        EnsureBootstrap();
        EnsureGlExtensions();
        if (!S().real.glFramebufferTextureLayer) return;
        S().real.glFramebufferTextureLayer(target, attachment, texture, level, layer);
        OnFboAttachmentChanged(target);
    }

    void glGetIntegerv(GLenum pname, GLint* data)
    {
        EnsureBootstrap();
        auto realFn = ResolveGlCore(S().real.interop.glGetIntegerv, "glGetIntegerv");
        if (!realFn) return;
        realFn(pname, data);
        if (S().isTargetProcess && !S().inInternal && S().virtualFboActive && data)
        {
            if (pname == GL_DRAW_FRAMEBUFFER_BINDING || pname == GL_READ_FRAMEBUFFER_BINDING)
            {
                const GLuint v = static_cast<GLuint>(*data);
                if (v != 0 && (v == S().hdrSceneFbo || v == S().uiOverlayFbo))
                    *data = 0;
            }
        }
    }

    void glDrawBuffer(GLenum buf)
    {
        EnsureBootstrap();
        auto realFn = ResolveGlCore(S().real.glDrawBuffer, "glDrawBuffer");
        if (!realFn) return;
        if (S().isTargetProcess && !S().inInternal && S().virtualFboActive && S().logicalDrawFbo == 0)
        {
            if (buf == GL_BACK || buf == GL_BACK_LEFT || buf == GL_FRONT_AND_BACK)
                buf = GL_COLOR_ATTACHMENT0;
        }
        realFn(buf);
    }

    void glReadBuffer(GLenum src)
    {
        EnsureBootstrap();
        auto realFn = ResolveGlCore(S().real.glReadBuffer, "glReadBuffer");
        if (!realFn) return;
        if (S().isTargetProcess && !S().inInternal && S().virtualFboActive && S().logicalReadFbo == 0)
        {
            if (src == GL_BACK || src == GL_BACK_LEFT || src == GL_FRONT_AND_BACK)
                src = GL_COLOR_ATTACHMENT0;
        }
        realFn(src);
    }

    void glReadPixels(GLint x, GLint y, GLsizei width, GLsizei height, GLenum format, GLenum type, void* pixels)
    {
        EnsureBootstrap();
        auto realFn = ResolveGlCore(S().real.interop.glReadPixels, "glReadPixels");
        if (!realFn) return;

        if (S().isTargetProcess && !S().inInternal && S().virtualFboActive &&
            S().logicalReadFbo == 0 && width > 0 && height > 0)
        {
            auto& g = S().real.interop;
            InternalGuard guard;

            // In directToPresent mode the upscaler wrote straight to Vulkan m_upDisplayOut,
            // leaving hdrSceneFbo unwritten. Blit the upscaled scene back on demand for F12 / save thumbnails
            // (including PBO readbacks).
            if (S().engine.HasDirectUpscaleOutput())
                S().engine.BlitDirectOutputToGlFbo(g, S().hdrSceneFbo);

            GLint packPbo = 0;
            if (g.glGetIntegerv)
                g.glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &packPbo);

            if (packPbo == 0 && pixels != nullptr)
            {
                const bool supportedFmt =
                    (type == GL_UNSIGNED_BYTE) &&
                    (format == GL_RGB || format == GL_RGBA || format == GL_BGR || format == GL_BGRA);
                const bool needTonemap = S().trueHdrOutputsLinearThisFrame;
                const bool needUiComposite = S().hasUiDrawsThisFrame && S().uiOverlayFbo != 0;

                if (supportedFmt && (needTonemap || needUiComposite) &&
                    g.glGetIntegerv && g.glPixelStorei && g.glBindFramebuffer)
                {
                    GLint prevReadFbo = 0;
                    GLint packAlign = 4, packRowLen = 0, packSkipPx = 0, packSkipRows = 0;
                    g.glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &prevReadFbo);
                    g.glGetIntegerv(GL_PACK_ALIGNMENT, &packAlign);
                    g.glGetIntegerv(GL_PACK_ROW_LENGTH, &packRowLen);
                    g.glGetIntegerv(GL_PACK_SKIP_PIXELS, &packSkipPx);
                    g.glGetIntegerv(GL_PACK_SKIP_ROWS, &packSkipRows);

                    g.glPixelStorei(GL_PACK_ALIGNMENT, 1);
                    g.glPixelStorei(GL_PACK_ROW_LENGTH, 0);
                    g.glPixelStorei(GL_PACK_SKIP_PIXELS, 0);
                    g.glPixelStorei(GL_PACK_SKIP_ROWS, 0);

                    const size_t pxCount = static_cast<size_t>(width) * static_cast<size_t>(height);
                    std::vector<float> sceneF;
                    std::vector<uint8_t> sceneU8;
                    std::vector<uint8_t> uiU8;

                    g.glBindFramebuffer(GL_READ_FRAMEBUFFER, S().hdrSceneFbo);
                    if (needTonemap)
                    {
                        sceneF.resize(pxCount * 4u);
                        realFn(x, y, width, height, GL_RGBA, GL_FLOAT, sceneF.data());
                    }
                    else
                    {
                        sceneU8.resize(pxCount * 4u);
                        realFn(x, y, width, height, GL_RGBA, GL_UNSIGNED_BYTE, sceneU8.data());
                    }

                    if (needUiComposite)
                    {
                        uiU8.resize(pxCount * 4u);
                        g.glBindFramebuffer(GL_READ_FRAMEBUFFER, S().uiOverlayFbo);
                        realFn(x, y, width, height, GL_RGBA, GL_UNSIGNED_BYTE, uiU8.data());
                    }

                    g.glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(prevReadFbo));
                    g.glPixelStorei(GL_PACK_ALIGNMENT, packAlign);
                    g.glPixelStorei(GL_PACK_ROW_LENGTH, packRowLen);
                    g.glPixelStorei(GL_PACK_SKIP_PIXELS, packSkipPx);
                    g.glPixelStorei(GL_PACK_SKIP_ROWS, packSkipRows);

                    const int comps = (format == GL_RGB || format == GL_BGR) ? 3 : 4;
                    const bool swapRb = (format == GL_BGR || format == GL_BGRA);
                    const int align = std::max<int>(packAlign, 1);
                    const size_t rowPixels = (packRowLen > 0) ? static_cast<size_t>(packRowLen) : static_cast<size_t>(width);
                    const size_t rawRowBytes = rowPixels * static_cast<size_t>(comps);
                    const size_t rowStride = ((rawRowBytes + static_cast<size_t>(align) - 1u) / static_cast<size_t>(align)) * static_cast<size_t>(align);
                    auto* dstBase = static_cast<uint8_t*>(pixels) +
                        static_cast<size_t>(std::max<GLint>(packSkipRows, 0)) * rowStride +
                        static_cast<size_t>(std::max<GLint>(packSkipPx, 0)) * static_cast<size_t>(comps);

                    const float invPaper = 80.0f / std::max(S().scenePaperWhiteNits, 10.0f);
                    const bool g22 = S().uiGamma22Decode;
                    auto encodeSdr = [g22](float v) noexcept -> float {
                        v = std::clamp(v, 0.0f, 1.0f);
                        if (g22)
                            return std::pow(v, 1.0f / 2.2f);
                        return (v <= 0.0031308f) ? (v * 12.92f) : (1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f);
                    };

                    for (GLsizei row = 0; row < height; ++row)
                    {
                        uint8_t* dstRow = dstBase + static_cast<size_t>(row) * rowStride;
                        for (GLsizei col = 0; col < width; ++col)
                        {
                            const size_t idx = (static_cast<size_t>(row) * static_cast<size_t>(width) + static_cast<size_t>(col)) * 4u;
                            float r = 0.0f, gr = 0.0f, b = 0.0f;
                            if (needTonemap)
                            {
                                auto san = [](float v) noexcept -> float {
                                    return std::isfinite(v) ? std::clamp(v, 0.0f, 125.0f) : 0.0f;
                                };
                                r = san(sceneF[idx + 0]) * invPaper;
                                gr = san(sceneF[idx + 1]) * invPaper;
                                b = san(sceneF[idx + 2]) * invPaper;
                                const float peak = std::max(r, std::max(gr, b));
                                constexpr float kShoulder = 0.85f;
                                if (peak > kShoulder)
                                {
                                    const float excess = peak - kShoulder;
                                    const float scale = (kShoulder + (1.0f - kShoulder) * (excess / (excess + (1.0f - kShoulder)))) / peak;
                                    r *= scale; gr *= scale; b *= scale;
                                }
                                r = encodeSdr(r);
                                gr = encodeSdr(gr);
                                b = encodeSdr(b);
                            }
                            else
                            {
                                r = static_cast<float>(sceneU8[idx + 0]) * (1.0f / 255.0f);
                                gr = static_cast<float>(sceneU8[idx + 1]) * (1.0f / 255.0f);
                                b = static_cast<float>(sceneU8[idx + 2]) * (1.0f / 255.0f);
                            }

                            if (needUiComposite)
                            {
                                const float ua = static_cast<float>(uiU8[idx + 3]) * (1.0f / 255.0f);
                                const float invA = 1.0f - ua;
                                r = std::clamp(static_cast<float>(uiU8[idx + 0]) * (1.0f / 255.0f) + r * invA, 0.0f, 1.0f);
                                gr = std::clamp(static_cast<float>(uiU8[idx + 1]) * (1.0f / 255.0f) + gr * invA, 0.0f, 1.0f);
                                b = std::clamp(static_cast<float>(uiU8[idx + 2]) * (1.0f / 255.0f) + b * invA, 0.0f, 1.0f);
                            }

                            const uint8_t outR = static_cast<uint8_t>(std::lround(r * 255.0f));
                            const uint8_t outG = static_cast<uint8_t>(std::lround(gr * 255.0f));
                            const uint8_t outB = static_cast<uint8_t>(std::lround(b * 255.0f));
                            uint8_t* dst = dstRow + static_cast<size_t>(col) * static_cast<size_t>(comps);
                            dst[0] = swapRb ? outB : outR;
                            dst[1] = outG;
                            dst[2] = swapRb ? outR : outB;
                            if (comps == 4) dst[3] = 255u;
                        }
                    }
                    return;
                }
            }
        }
        realFn(x, y, width, height, format, type, pixels);
    }

    // ---- Draw Call Hooks ----

    void glDrawArrays(GLenum mode, GLint first, GLsizei count)
    {
        EnsureBootstrap();
        auto realFn = ResolveGlCore(S().real.glDrawArrays, "glDrawArrays");
        if (!realFn) return;
        if (S().isTargetProcess && !S().inInternal)
        {
            if (HandleDrawCommon(true, mode, first, count, 1))
                return;
            if (S().virtualFboActive && S().uiOverlayActive && S().logicalDrawFbo == 0)
            {
                InternalGuard guard;
                S().real.interop.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, S().uiOverlayFbo);
                S().hasUiDrawsThisFrame = true;
                UiBlendGuard blend;
                realFn(mode, first, count);
                return;
            }
            const auto prep = PrepareObjMvDraw(false, 0, true, mode, count, nullptr);
            realFn(mode, first, count);
            FinishObjMvDraw(prep);
            return;
        }
        realFn(mode, first, count);
    }

    void glDrawElements(GLenum mode, GLsizei count, GLenum type, const void* indices)
    {
        EnsureBootstrap();
        auto realFn = ResolveGlCore(S().real.glDrawElements, "glDrawElements");
        if (!realFn) return;
        if (S().isTargetProcess && !S().inInternal)
        {
            if (HandleDrawCommon(false, mode, 0, count, 1))
                return;
            if (S().virtualFboActive && S().uiOverlayActive && S().logicalDrawFbo == 0)
            {
                InternalGuard guard;
                S().real.interop.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, S().uiOverlayFbo);
                S().hasUiDrawsThisFrame = true;
                UiBlendGuard blend;
                realFn(mode, count, type, indices);
                return;
            }
            const auto prep = PrepareObjMvDraw(false, 0, false, mode, count, indices);
            realFn(mode, count, type, indices);
            FinishObjMvDraw(prep);
            return;
        }
        realFn(mode, count, type, indices);
    }

    void glDrawElementsBaseVertex(GLenum mode, GLsizei count, GLenum type, const void* indices, GLint basevertex)
    {
        EnsureBootstrap();
        EnsureGlExtensions();
        if (!S().real.glDrawElementsBaseVertex) return;
        if (S().isTargetProcess && !S().inInternal)
        {
            if (HandleDrawCommon(false, mode, 0, count, 1))
                return;
            if (S().virtualFboActive && S().uiOverlayActive && S().logicalDrawFbo == 0)
            {
                InternalGuard guard;
                S().real.interop.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, S().uiOverlayFbo);
                S().hasUiDrawsThisFrame = true;
                UiBlendGuard blend;
                S().real.glDrawElementsBaseVertex(mode, count, type, indices, basevertex);
                return;
            }
            const auto prep = PrepareObjMvDraw(false, 0, false, mode, count, indices);
            S().real.glDrawElementsBaseVertex(mode, count, type, indices, basevertex);
            FinishObjMvDraw(prep);
            return;
        }
        S().real.glDrawElementsBaseVertex(mode, count, type, indices, basevertex);
    }

    void glDrawRangeElements(GLenum mode, GLuint start, GLuint end, GLsizei count, GLenum type, const void* indices)
    {
        EnsureBootstrap();
        EnsureGlExtensions();
        if (!S().real.glDrawRangeElements) return;
        if (S().isTargetProcess && !S().inInternal)
        {
            if (HandleDrawCommon(false, mode, 0, count, 1))
                return;
            if (S().virtualFboActive && S().uiOverlayActive && S().logicalDrawFbo == 0)
            {
                InternalGuard guard;
                S().real.interop.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, S().uiOverlayFbo);
                S().hasUiDrawsThisFrame = true;
                UiBlendGuard blend;
                S().real.glDrawRangeElements(mode, start, end, count, type, indices);
                return;
            }
            const auto prep = PrepareObjMvDraw(false, 0, false, mode, count, indices);
            S().real.glDrawRangeElements(mode, start, end, count, type, indices);
            FinishObjMvDraw(prep);
            return;
        }
        S().real.glDrawRangeElements(mode, start, end, count, type, indices);
    }

    void glDrawArraysInstanced(GLenum mode, GLint first, GLsizei count, GLsizei instancecount)
    {
        EnsureBootstrap();
        EnsureGlExtensions();
        if (!S().real.glDrawArraysInstanced) return;
        if (S().isTargetProcess && !S().inInternal)
        {
            if (HandleDrawCommon(true, mode, first, count, instancecount))
                return;
            const auto prep = PrepareObjMvDraw(false, 0, true, mode, count, nullptr);
            S().real.glDrawArraysInstanced(mode, first, count, instancecount);
            FinishObjMvDraw(prep);
            return;
        }
        S().real.glDrawArraysInstanced(mode, first, count, instancecount);
    }

    void glDrawElementsInstanced(GLenum mode, GLsizei count, GLenum type, const void* indices, GLsizei instancecount)
    {
        EnsureBootstrap();
        EnsureGlExtensions();
        if (!S().real.glDrawElementsInstanced) return;
        if (S().isTargetProcess && !S().inInternal)
        {
            if (HandleDrawCommon(false, mode, 0, count, instancecount))
                return;
            const auto prep = PrepareObjMvDraw(false, 0, false, mode, count, indices);
            S().real.glDrawElementsInstanced(mode, count, type, indices, instancecount);
            FinishObjMvDraw(prep);
            return;
        }
        S().real.glDrawElementsInstanced(mode, count, type, indices, instancecount);
    }

    // ---- Per-Object & Skinned MV Hooks ----

    void glNewList(GLuint list, GLenum mode)
    {
        EnsureBootstrap();
        if (S().isTargetProcess && !S().inInternal)
            S().inDisplayList = true;
        if (auto realFn = ResolveGlCore(S().real.glNewList, "glNewList"))
            realFn(list, mode);
    }

    void glEndList(void)
    {
        EnsureBootstrap();
        if (auto realFn = ResolveGlCore(S().real.glEndList, "glEndList"))
            realFn();
        if (S().isTargetProcess && !S().inInternal)
            S().inDisplayList = false;
    }

    void glCallList(GLuint list)
    {
        EnsureBootstrap();
        auto realFn = ResolveGlCore(S().real.glCallList, "glCallList");
        if (!realFn) return;
        const auto prep = PrepareObjMvDraw(true, list, true, 0, 0, nullptr);
        realFn(list);
        FinishObjMvDraw(prep);
    }

    void glMatrixMode(GLenum mode)
    {
        EnsureBootstrap();
        if (S().isTargetProcess && !S().inInternal && !S().inDisplayList)
            S().objMv.OnMatrixMode(mode);
        if (auto realFn = ResolveGlCore(S().real.glMatrixMode, "glMatrixMode"))
            realFn(mode);
    }

    void glLoadIdentity(void)
    {
        EnsureBootstrap();
        if (S().isTargetProcess && !S().inInternal && !S().inDisplayList)
            S().objMv.OnLoadIdentity();
        if (auto realFn = ResolveGlCore(S().real.glLoadIdentity, "glLoadIdentity"))
            realFn();
    }

    void glLoadMatrixf(const GLfloat* m)
    {
        EnsureBootstrap();
        if (S().isTargetProcess && !S().inInternal && !S().inDisplayList)
            S().objMv.OnLoadMatrixf(m);
        if (auto realFn = ResolveGlCore(S().real.glLoadMatrixf, "glLoadMatrixf"))
            realFn(m);
    }

    void glLoadMatrixd(const GLdouble* m)
    {
        EnsureBootstrap();
        if (S().isTargetProcess && !S().inInternal && !S().inDisplayList)
            S().objMv.OnLoadMatrixd(m);
        if (auto realFn = ResolveGlCore(S().real.glLoadMatrixd, "glLoadMatrixd"))
            realFn(m);
    }

    void glMultMatrixf(const GLfloat* m)
    {
        EnsureBootstrap();
        if (S().isTargetProcess && !S().inInternal && !S().inDisplayList)
            S().objMv.OnMultMatrixf(m);
        if (auto realFn = ResolveGlCore(S().real.glMultMatrixf, "glMultMatrixf"))
            realFn(m);
    }

    void glMultMatrixd(const GLdouble* m)
    {
        EnsureBootstrap();
        if (S().isTargetProcess && !S().inInternal && !S().inDisplayList)
            S().objMv.OnMultMatrixd(m);
        if (auto realFn = ResolveGlCore(S().real.glMultMatrixd, "glMultMatrixd"))
            realFn(m);
    }

    void glPushMatrix(void)
    {
        EnsureBootstrap();
        if (S().isTargetProcess && !S().inInternal && !S().inDisplayList)
            S().objMv.OnPushMatrix();
        if (auto realFn = ResolveGlCore(S().real.glPushMatrix, "glPushMatrix"))
            realFn();
    }

    void glPopMatrix(void)
    {
        EnsureBootstrap();
        if (S().isTargetProcess && !S().inInternal && !S().inDisplayList)
            S().objMv.OnPopMatrix();
        if (auto realFn = ResolveGlCore(S().real.glPopMatrix, "glPopMatrix"))
            realFn();
    }

    void glVertexPointer(GLint size, GLenum type, GLsizei stride, const void* pointer)
    {
        EnsureBootstrap();
        if (S().isTargetProcess && !S().inInternal)
            S().objMv.OnVertexPointer(size, type, stride, pointer);
        if (auto realFn = ResolveGlCore(S().real.glVertexPointer, "glVertexPointer"))
            realFn(size, type, stride, pointer);
    }

    void glEnable(GLenum cap)
    {
        EnsureBootstrap();
        if (auto realFn = ResolveGlCore(S().real.interop.glEnable, "glEnable"))
            realFn(cap);
        if (S().isTargetProcess && !S().inInternal && !S().inDisplayList)
        {
            InternalGuard guard;
            S().objMv.OnEnableDisable(cap, true, S().objMvGl);
        }
    }

    void glDisable(GLenum cap)
    {
        EnsureBootstrap();
        if (auto realFn = ResolveGlCore(S().real.interop.glDisable, "glDisable"))
            realFn(cap);
        if (S().isTargetProcess && !S().inInternal && !S().inDisplayList)
        {
            InternalGuard guard;
            S().objMv.OnEnableDisable(cap, false, S().objMvGl);
        }
    }

    void glScissor(GLint x, GLint y, GLsizei width, GLsizei height)
    {
        EnsureBootstrap();
        if (S().isTargetProcess && !S().inInternal && !S().inDisplayList)
            S().objMv.OnScissor(x, y, width, height);
        if (auto realFn = ResolveGlCore(S().real.glScissor, "glScissor"))
            realFn(x, y, width, height);
    }

    void glActiveTexture(GLenum texture)
    {
        EnsureBootstrap();
        EnsureGlExtensions();
        if (S().isTargetProcess && !S().inInternal && !S().inDisplayList)
        {
            S().appActiveTexUnit = texture;
            S().appActiveTexUnitKnown = true;
            if (texture == static_cast<GLenum>(GL_TEXTURE0 + 14))
                S().appTouchedObjMvUnit = true;
            else if (texture == static_cast<GLenum>(GL_TEXTURE0 + 15))
                S().appTouchedFpDepthUnit = true;
        }
        if (S().real.interop.glActiveTexture)
            S().real.interop.glActiveTexture(texture);
    }

    void glDepthMask(GLboolean flag)
    {
        EnsureBootstrap();
        if (S().isTargetProcess && !S().inInternal && !S().inDisplayList)
            S().objMv.OnDepthMask(flag);
        if (auto realFn = ResolveGlCore(S().real.glDepthMask, "glDepthMask"))
            realFn(flag);
    }

    void glColorMask(GLboolean red, GLboolean green, GLboolean blue, GLboolean alpha)
    {
        EnsureBootstrap();
        if (S().isTargetProcess && !S().inInternal && !S().inDisplayList)
            S().objMv.OnColorMask(red, green, blue, alpha);
        if (auto realFn = ResolveGlCore(S().real.glColorMask, "glColorMask"))
            realFn(red, green, blue, alpha);
    }

    void glClear(GLbitfield mask)
    {
        EnsureBootstrap();
        if (auto realFn = ResolveGlCore(S().real.glClear, "glClear"))
            realFn(mask);
        if (S().isTargetProcess && !S().inInternal && !S().inDisplayList && S().objMv.IsAttachedOnBoundFbo())
        {
            InternalGuard guard;
            S().objMv.OnPostMainSceneClear(S().objMvGl, mask);
        }
    }

    void glBindBuffer(GLenum target, GLuint buffer)
    {
        EnsureBootstrap();
        EnsureGlExtensions();
        if (S().isTargetProcess && !S().inInternal)
            S().objMv.OnBindBuffer(target, buffer);
        if (S().real.interop.glBindBuffer)
            S().real.interop.glBindBuffer(target, buffer);
    }

    void glDeleteBuffers(GLsizei n, const GLuint* buffers)
    {
        EnsureBootstrap();
        EnsureGlExtensions();
        if (S().isTargetProcess && !S().inInternal)
        {
            InternalGuard guard;
            S().objMv.OnDeleteBuffers(n, buffers, S().objMvGl);
        }
        if (S().real.interop.glDeleteBuffers)
            S().real.interop.glDeleteBuffers(n, buffers);
    }

    void glBufferData(GLenum target, GLsizeiptr size, const void* data, GLenum usage)
    {
        EnsureBootstrap();
        EnsureGlExtensions();
        if (S().isTargetProcess && !S().inInternal)
            S().objMv.OnBufferData(target, size);
        if (S().real.interop.glBufferData)
            S().real.interop.glBufferData(target, size, data, usage);
    }

    void glBufferSubData(GLenum target, GLsizeiptr offset, GLsizeiptr size, const void* data)
    {
        EnsureBootstrap();
        EnsureGlExtensions();
        if (S().isTargetProcess && !S().inInternal)
        {
            InternalGuard guard;
            S().objMv.OnPreBufferSubData(target, offset, size, S().objMvGl);
        }
        if (S().real.glBufferSubData)
            S().real.glBufferSubData(target, offset, size, data);
    }

    void glDrawBuffers(GLsizei n, const GLenum* bufs)
    {
        EnsureBootstrap();
        EnsureGlExtensions();
        if (S().isTargetProcess && !S().inInternal && !S().inDisplayList && S().objMv.IsAttachedOnBoundFbo())
        {
            InternalGuard guard;
            if (S().objMv.MaybeUpgradeDrawBuffers(S().objMvGl, n, bufs))
                return;
        }
        if (S().real.interop.glDrawBuffers)
            S().real.interop.glDrawBuffers(n, bufs);
    }

    void glBlitFramebuffer(
        GLint srcX0, GLint srcY0, GLint srcX1, GLint srcY1,
        GLint dstX0, GLint dstY0, GLint dstX1, GLint dstY1,
        GLbitfield mask, GLenum filter)
    {
        EnsureBootstrap();
        EnsureGlExtensions();
        if (!S().real.interop.glBlitFramebuffer) return;
        if (S().isTargetProcess && !S().inInternal && !S().inDisplayList &&
            (mask & GL_COLOR_BUFFER_BIT) != 0 && S().objMv.VelocityTex() != 0 &&
            (S().objMv.IsAttachedOnBoundFbo() || S().boundFboIsMainSceneColor || S().boundFboIsFirstPerson))
        {
            InternalGuard guard;
            const auto blitGuard = S().objMv.BeginColorBlitGuard(S().objMvGl);
            S().real.interop.glBlitFramebuffer(srcX0, srcY0, srcX1, srcY1, dstX0, dstY0, dstX1, dstY1, mask, filter);
            S().objMv.EndColorBlitGuard(S().objMvGl, blitGuard);
            return;
        }
        S().real.interop.glBlitFramebuffer(srcX0, srcY0, srcX1, srcY1, dstX0, dstY0, dstX1, dstY1, mask, filter);
    }

    void glUniformMatrix4fv(GLint location, GLsizei count, GLboolean transpose, const GLfloat* value)
    {
        EnsureBootstrap();
        EnsureGlExtensions();
        if (S().isTargetProcess && !S().inInternal && !S().inDisplayList &&
            (S().boundFboIsMainSceneColor || S().boundFboIsFirstPerson) &&
            count >= 1 && transpose == GL_FALSE && value)
        {
            if (auto it = S().scenePrograms.find(S().currentProgram); it != S().scenePrograms.end())
            {
                if (S().boundFboIsFirstPerson)
                {
                    if (location == it->second.projMatLoc && it->second.projMatLoc >= 0)
                        S().objMv.OnUniformFpProj(value);
                }
                else
                {
                    if (location == it->second.invViewMatLoc && it->second.invViewMatLoc >= 0)
                        S().objMv.OnUniformInvView(value);
                    else if (location == it->second.viewMatLoc && it->second.viewMatLoc >= 0)
                        S().objMv.OnUniformView(value);
                    else if (location == it->second.projMatLoc && it->second.projMatLoc >= 0)
                        S().objMv.OnUniformProj(value);
                }
            }
        }
        if (S().real.glUniformMatrix4fv)
            S().real.glUniformMatrix4fv(location, count, transpose, value);
    }
}
#pragma GCC visibility pop

namespace
{
    void* LookupHookedProc(const char* name)
    {
        if (!name) return nullptr;
        struct Entry { const char* name; void* fn; };
        static const Entry kTable[] = {
            { "glTexImage2D",                      reinterpret_cast<void*>(&glTexImage2D) },
            { "glDeleteTextures",                  reinterpret_cast<void*>(&glDeleteTextures) },
            { "glTexStorage2D",                    reinterpret_cast<void*>(&glTexStorage2D) },
            { "glRenderbufferStorage",             reinterpret_cast<void*>(&glRenderbufferStorage) },
            { "glRenderbufferStorageEXT",          reinterpret_cast<void*>(&glRenderbufferStorage) },
            { "glRenderbufferStorageMultisample",  reinterpret_cast<void*>(&glRenderbufferStorageMultisample) },
            { "glRenderbufferStorageMultisampleEXT", reinterpret_cast<void*>(&glRenderbufferStorageMultisample) },
            { "glBindFramebuffer",                 reinterpret_cast<void*>(&glBindFramebuffer) },
            { "glBindFramebufferEXT",              reinterpret_cast<void*>(&glBindFramebuffer) },
            { "glDeleteFramebuffers",              reinterpret_cast<void*>(&glDeleteFramebuffers) },
            { "glDeleteFramebuffersEXT",           reinterpret_cast<void*>(&glDeleteFramebuffers) },
            { "glFramebufferTexture2D",            reinterpret_cast<void*>(&glFramebufferTexture2D) },
            { "glFramebufferTexture2DEXT",         reinterpret_cast<void*>(&glFramebufferTexture2D) },
            { "glFramebufferRenderbuffer",         reinterpret_cast<void*>(&glFramebufferRenderbuffer) },
            { "glFramebufferRenderbufferEXT",      reinterpret_cast<void*>(&glFramebufferRenderbuffer) },
            { "glFramebufferTexture",              reinterpret_cast<void*>(&glFramebufferTexture) },
            { "glFramebufferTextureARB",           reinterpret_cast<void*>(&glFramebufferTexture) },
            { "glFramebufferTextureEXT",           reinterpret_cast<void*>(&glFramebufferTexture) },
            { "glFramebufferTextureLayer",         reinterpret_cast<void*>(&glFramebufferTextureLayer) },
            { "glFramebufferTextureLayerEXT",      reinterpret_cast<void*>(&glFramebufferTextureLayer) },
            { "glGetIntegerv",                     reinterpret_cast<void*>(&glGetIntegerv) },
            { "glDrawBuffer",                      reinterpret_cast<void*>(&glDrawBuffer) },
            { "glReadBuffer",                      reinterpret_cast<void*>(&glReadBuffer) },
            { "glReadPixels",                      reinterpret_cast<void*>(&glReadPixels) },
            { "glViewport",                        reinterpret_cast<void*>(&glViewport) },
            { "glShaderSource",                    reinterpret_cast<void*>(&glShaderSource) },
            { "glCompileShader",                   reinterpret_cast<void*>(&glCompileShader) },
            { "glAttachShader",                    reinterpret_cast<void*>(&glAttachShader) },
            { "glLinkProgram",                     reinterpret_cast<void*>(&glLinkProgram) },
            { "glUseProgram",                      reinterpret_cast<void*>(&glUseProgram) },
            { "glDeleteProgram",                   reinterpret_cast<void*>(&glDeleteProgram) },
            { "glDeleteShader",                    reinterpret_cast<void*>(&glDeleteShader) },
            { "glDrawArrays",                      reinterpret_cast<void*>(&glDrawArrays) },
            { "glDrawElements",                    reinterpret_cast<void*>(&glDrawElements) },
            { "glDrawElementsBaseVertex",          reinterpret_cast<void*>(&glDrawElementsBaseVertex) },
            { "glDrawRangeElements",               reinterpret_cast<void*>(&glDrawRangeElements) },
            { "glDrawArraysInstanced",             reinterpret_cast<void*>(&glDrawArraysInstanced) },
            { "glDrawArraysInstancedARB",          reinterpret_cast<void*>(&glDrawArraysInstanced) },
            { "glDrawElementsInstanced",           reinterpret_cast<void*>(&glDrawElementsInstanced) },
            { "glDrawElementsInstancedARB",        reinterpret_cast<void*>(&glDrawElementsInstanced) },
            { "glNewList",                         reinterpret_cast<void*>(&glNewList) },
            { "glEndList",                         reinterpret_cast<void*>(&glEndList) },
            { "glCallList",                        reinterpret_cast<void*>(&glCallList) },
            { "glMatrixMode",                      reinterpret_cast<void*>(&glMatrixMode) },
            { "glLoadIdentity",                    reinterpret_cast<void*>(&glLoadIdentity) },
            { "glLoadMatrixf",                     reinterpret_cast<void*>(&glLoadMatrixf) },
            { "glLoadMatrixd",                     reinterpret_cast<void*>(&glLoadMatrixd) },
            { "glMultMatrixf",                     reinterpret_cast<void*>(&glMultMatrixf) },
            { "glMultMatrixd",                     reinterpret_cast<void*>(&glMultMatrixd) },
            { "glPushMatrix",                      reinterpret_cast<void*>(&glPushMatrix) },
            { "glPopMatrix",                       reinterpret_cast<void*>(&glPopMatrix) },
            { "glVertexPointer",                   reinterpret_cast<void*>(&glVertexPointer) },
            { "glEnable",                          reinterpret_cast<void*>(&glEnable) },
            { "glDisable",                         reinterpret_cast<void*>(&glDisable) },
            { "glScissor",                         reinterpret_cast<void*>(&glScissor) },
            { "glActiveTexture",                   reinterpret_cast<void*>(&glActiveTexture) },
            { "glActiveTextureARB",                reinterpret_cast<void*>(&glActiveTexture) },
            { "glDepthMask",                       reinterpret_cast<void*>(&glDepthMask) },
            { "glColorMask",                       reinterpret_cast<void*>(&glColorMask) },
            { "glClear",                           reinterpret_cast<void*>(&glClear) },
            { "glBindBuffer",                      reinterpret_cast<void*>(&glBindBuffer) },
            { "glBindBufferARB",                   reinterpret_cast<void*>(&glBindBuffer) },
            { "glDeleteBuffers",                   reinterpret_cast<void*>(&glDeleteBuffers) },
            { "glDeleteBuffersARB",                reinterpret_cast<void*>(&glDeleteBuffers) },
            { "glBufferData",                      reinterpret_cast<void*>(&glBufferData) },
            { "glBufferDataARB",                   reinterpret_cast<void*>(&glBufferData) },
            { "glBufferSubData",                   reinterpret_cast<void*>(&glBufferSubData) },
            { "glBufferSubDataARB",                reinterpret_cast<void*>(&glBufferSubData) },
            { "glDrawBuffers",                     reinterpret_cast<void*>(&glDrawBuffers) },
            { "glDrawBuffersARB",                  reinterpret_cast<void*>(&glDrawBuffers) },
            { "glBlitFramebuffer",                 reinterpret_cast<void*>(&glBlitFramebuffer) },
            { "glBlitFramebufferEXT",              reinterpret_cast<void*>(&glBlitFramebuffer) },
            { "glUniformMatrix4fv",                reinterpret_cast<void*>(&glUniformMatrix4fv) },
            { "glUniformMatrix4fvARB",             reinterpret_cast<void*>(&glUniformMatrix4fv) },
        };
        for (const auto& e : kTable)
        {
            if (std::strcmp(name, e.name) == 0)
                return e.fn;
        }
        return nullptr;
    }
}
