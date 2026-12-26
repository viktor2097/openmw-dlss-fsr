#pragma once

#include <GL/gl.h>
#include <cstddef>
#include <cstdint>
#include <string>

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan.h>

struct SDL_Window;

namespace omwhdr
{
    void InitLogging();
    void ShutdownLogging();
    void LogInfo(const char* fmt, ...);
    void LogWarn(const char* fmt, ...);
    void LogError(const char* fmt, ...);
    void LogDebug(const char* fmt, ...);
}

namespace omwlinux
{
    using PfnSdlVulkanGetInstanceExtensions = int (*)(SDL_Window*, unsigned int*, const char**);
    using PfnSdlVulkanCreateSurface = int (*)(SDL_Window*, VkInstance, VkSurfaceKHR*);

    struct SdlVulkanTarget
    {
        SDL_Window* window = nullptr;
        PfnSdlVulkanGetInstanceExtensions getInstanceExtensions = nullptr;
        PfnSdlVulkanCreateSurface createSurface = nullptr;
        int refreshHz = 0;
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
        int dlssPreset = 0;         // 0=Auto (M on RTX 40/50, K on RTX 20/30, L on UltraPerf), 1=K, 2=J, 3=M, 4=L
        float sharpness = 0.25f;    // FSR 3.1 RCAS sharpening [0..1]
        float mipBiasOffset = -0.5f;
        bool linearHdr = true;
        int debugView = 0;          // 0=Off, 1=Split, 2=RawBilinear, 3=MV, 4=Depth
    };

    struct FgSettings
    {
        int backend = 0;             // 0=Auto (DLSS-G on RTX 40/50 if snippet present, else FSR 3.1 FG), 1=DLSS-G, 2=FSR 3.1 FG
        int mode = 0;                // 0=Off, 1=Fixed (2x-6x DLSS-G / 2x FSR 3.1), 2=Dynamic MFG (DLSS-G / 2x FSR 3.1)
        int multiplier = 2;
        float dynamicTargetFps = 0.0f;
        int reflexMode = 2;
        bool uiRecomposition = true;
        int debugView = 0;           // 0=Off, 1=MV Dir, 2=MV Speed, 3=Depth, 4=UI Mask, 5=UI Only
    };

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

    struct GlInteropProcs
    {
        void (*glGenTextures)(GLsizei, GLuint*) = nullptr;
        void (*glDeleteTextures)(GLsizei, const GLuint*) = nullptr;
        void (*glBindTexture)(GLenum, GLuint) = nullptr;
        void (*glTexImage2D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void*) = nullptr;
        void (*glTexSubImage2D)(GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const void*) = nullptr;
        void (*glTexParameteri)(GLenum, GLenum, GLint) = nullptr;
        void (*glGetTexImage)(GLenum, GLint, GLenum, GLenum, void*) = nullptr;
        void (*glGetTexLevelParameteriv)(GLenum, GLint, GLenum, GLint*) = nullptr;
        void (*glGetIntegerv)(GLenum, GLint*) = nullptr;
        const GLubyte* (*glGetString)(GLenum) = nullptr;
        const GLubyte* (*glGetStringi)(GLenum, GLuint) = nullptr;
        GLenum (*glGetError)() = nullptr;
        void (*glFlush)() = nullptr;
        void (*glFinish)() = nullptr;
        void (*glReadPixels)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void*) = nullptr;
        void (*glPixelStorei)(GLenum, GLint) = nullptr;
        GLboolean (*glIsEnabled)(GLenum) = nullptr;
        void (*glEnable)(GLenum) = nullptr;
        void (*glDisable)(GLenum) = nullptr;
        void (*glActiveTexture)(GLenum) = nullptr;

        void (*glGenFramebuffers)(GLsizei, GLuint*) = nullptr;
        void (*glDeleteFramebuffers)(GLsizei, const GLuint*) = nullptr;
        void (*glBindFramebuffer)(GLenum, GLuint) = nullptr;
        void (*glFramebufferTexture2D)(GLenum, GLenum, GLenum, GLuint, GLint) = nullptr;
        GLenum (*glCheckFramebufferStatus)(GLenum) = nullptr;
        void (*glGetFramebufferAttachmentParameteriv)(GLenum, GLenum, GLenum, GLint*) = nullptr;
        void (*glBlitFramebuffer)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum) = nullptr;
        void (*glDrawBuffers)(GLsizei, const GLenum*) = nullptr;

        void (*glGenRenderbuffers)(GLsizei, GLuint*) = nullptr;
        void (*glDeleteRenderbuffers)(GLsizei, const GLuint*) = nullptr;
        void (*glBindRenderbuffer)(GLenum, GLuint) = nullptr;
        void (*glRenderbufferStorage)(GLenum, GLenum, GLsizei, GLsizei) = nullptr;
        void (*glGetRenderbufferParameteriv)(GLenum, GLenum, GLint*) = nullptr;

        void (*glGenBuffers)(GLsizei, GLuint*) = nullptr;
        void (*glDeleteBuffers)(GLsizei, const GLuint*) = nullptr;
        void (*glBindBuffer)(GLenum, GLuint) = nullptr;
        void (*glBufferData)(GLenum, std::ptrdiff_t, const void*, GLenum) = nullptr;
        void* (*glMapBuffer)(GLenum, GLenum) = nullptr;
        GLboolean (*glUnmapBuffer)(GLenum) = nullptr;

        void (*glGetUnsignedBytevEXT)(GLenum, GLubyte*) = nullptr;
        void (*glGetUnsignedBytei_vEXT)(GLenum, GLuint, GLubyte*) = nullptr;
        void (*glCreateMemoryObjectsEXT)(GLsizei, GLuint*) = nullptr;
        void (*glDeleteMemoryObjectsEXT)(GLsizei, const GLuint*) = nullptr;
        void (*glImportMemoryFdEXT)(GLuint, std::uint64_t, GLenum, GLint) = nullptr;
        void (*glTexStorageMem2DEXT)(GLenum, GLsizei, GLenum, GLsizei, GLsizei, GLuint, std::uint64_t) = nullptr;
        void (*glMemoryObjectParameterivEXT)(GLuint, GLenum, const GLint*) = nullptr;

        void (*glGenSemaphoresEXT)(GLsizei, GLuint*) = nullptr;
        void (*glDeleteSemaphoresEXT)(GLsizei, const GLuint*) = nullptr;
        void (*glImportSemaphoreFdEXT)(GLuint, GLenum, GLint) = nullptr;
        void (*glSignalSemaphoreEXT)(GLuint, GLuint, const GLuint*, GLuint, const GLuint*, const GLenum*) = nullptr;
        void (*glWaitSemaphoreEXT)(GLuint, GLuint, const GLuint*, GLuint, const GLuint*, const GLenum*) = nullptr;
    };

    std::string GetSelfLibraryDirectory();
    std::string GetDataDirectory();
}
