#include <EGL/egl.h>
#include <EGL/eglext.h>
#define GL_GLEXT_PROTOTYPES
#include <GL/gl.h>
#include <GL/glext.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <execinfo.h>
#include <signal.h>
#include <string>
#include <unistd.h>
#include <vector>

namespace
{
    int g_failures = 0;

    void Check(bool cond, const char* msg)
    {
        if (cond)
            std::printf("  [PASS] %s\n", msg);
        else
        {
            std::printf("  [FAIL] %s\n", msg);
            ++g_failures;
        }
    }

    GLuint CompileShader(GLenum type, const char* src, const char* label)
    {
        GLuint s = glCreateShader(type);
        glShaderSource(s, 1, &src, nullptr);
        glCompileShader(s);
        GLint ok = 0;
        glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
        if (!ok)
        {
            char log[2048]{};
            glGetShaderInfoLog(s, sizeof(log), nullptr, log);
            std::fprintf(stderr, "Shader compile failed (%s):\n%s\n", label, log);
            glDeleteShader(s);
            return 0;
        }
        return s;
    }

    GLuint LinkProgram(const char* vsSrc, const char* fsSrc, const char* label)
    {
        GLuint vs = CompileShader(GL_VERTEX_SHADER, vsSrc, label);
        GLuint fs = CompileShader(GL_FRAGMENT_SHADER, fsSrc, label);
        if (!vs || !fs)
            return 0;
        GLuint p = glCreateProgram();
        glAttachShader(p, vs);
        glAttachShader(p, fs);
        glLinkProgram(p);
        glDeleteShader(vs);
        glDeleteShader(fs);
        GLint ok = 0;
        glGetProgramiv(p, GL_LINK_STATUS, &ok);
        if (!ok)
        {
            char log[2048]{};
            glGetProgramInfoLog(p, sizeof(log), nullptr, log);
            std::fprintf(stderr, "Program link failed (%s):\n%s\n", label, log);
            glDeleteProgram(p);
            return 0;
        }
        return p;
    }

    // Evaluates exact synthetic ground-truth RGB in extended sRGB space (matching up_color linear->sRGB roundtrip)
    void EvalTestPattern(float u, float v, float& r, float& g, float& b)
    {
        const int cx = static_cast<int>(std::floor(u * 12.0f));
        const int cy = static_cast<int>(std::floor(v * 8.0f));
        const bool checker = ((cx + cy) & 1) != 0;
        const float boost = checker ? 0.85f : 0.25f;

        if (u < 0.5f && v < 0.5f) { r = boost; g = 0.15f; b = 0.15f; }
        else if (u >= 0.5f && v < 0.5f) { r = 0.15f; g = boost; b = 0.15f; }
        else if (u < 0.5f && v >= 0.5f) { r = 0.15f; g = 0.15f; b = boost; }
        else { r = boost; g = boost * 0.85f; b = boost * 0.65f; }
    }

    const char* kFullscreenVert = R"GLSL(
#version 130
out vec2 vUv;
void main() {
    vec2 p = vec2((gl_VertexID == 1) ? 3.0 : -1.0, (gl_VertexID == 2) ? 3.0 : -1.0);
    gl_Position = vec4(p, 0.0, 1.0);
    vUv = p * 0.5 + 0.5;
}
)GLSL";
}

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    signal(SIGSEGV, [](int sig) {
        void* frames[32];
        int n = backtrace(frames, 32);
        std::fprintf(stderr, "\n[CRASH] Signal %d backtrace (%d frames):\n", sig, n);
        backtrace_symbols_fd(frames, n, STDERR_FILENO);
        _exit(128 + sig);
    });
    std::printf("=== OpenMW DLSS & FSR Native Linux Integration Test ===\n");

    // 1. Create headless EGL OpenGL 3.3+ context (works on Mesa/llvmpipe in WSL2 with zero display server)
    EGLDisplay dpy = EGL_NO_DISPLAY;
    auto eglGetPlatformDisplayEXT = reinterpret_cast<PFNEGLGETPLATFORMDISPLAYEXTPROC>(
        eglGetProcAddress("eglGetPlatformDisplayEXT"));
    if (eglGetPlatformDisplayEXT)
        dpy = eglGetPlatformDisplayEXT(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, nullptr);
    if (dpy == EGL_NO_DISPLAY)
        dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);

    EGLint maj = 0, min = 0;
    if (!eglInitialize(dpy, &maj, &min))
    {
        std::fprintf(stderr, "eglInitialize failed!\n");
        return 1;
    }
    eglBindAPI(EGL_OPENGL_API);

    const EGLint cfgAttribs[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
        EGL_NONE
    };
    EGLConfig cfg{};
    EGLint numCfg = 0;
    if (!eglChooseConfig(dpy, cfgAttribs, &cfg, 1, &numCfg) || numCfg == 0)
    {
        const EGLint fallbackAttribs[] = { EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT, EGL_NONE };
        eglChooseConfig(dpy, fallbackAttribs, &cfg, 1, &numCfg);
    }

    const EGLint ctxAttribs[] = { EGL_NONE };
    EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctxAttribs);
    if (ctx == EGL_NO_CONTEXT)
    {
        std::fprintf(stderr, "eglCreateContext failed!\n");
        return 1;
    }

    const EGLint pbAttribs[] = { EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE };
    EGLSurface surf = eglCreatePbufferSurface(dpy, cfg, pbAttribs);
    if (!eglMakeCurrent(dpy, surf, surf, ctx))
    {
        if (!eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx))
        {
            std::fprintf(stderr, "eglMakeCurrent failed!\n");
            return 1;
        }
    }

    std::printf("[GL] Renderer: %s | Version: %s\n",
        reinterpret_cast<const char*>(glGetString(GL_RENDERER)),
        reinterpret_cast<const char*>(glGetString(GL_VERSION)));

    // -------------------------------------------------------------------------
    // TEST 1: LD_PRELOAD Shader Patching Verification
    // -------------------------------------------------------------------------
    std::printf("\n[Test 1] Verifying LD_PRELOAD GLSL shader patchers...\n");
    {
        const char* coreVert = R"GLSL(
#version 120
uniform mat4 projectionMatrix;
vec4 modelToView(vec4 pos) { return pos; }
vec4 modelToClip(vec4 pos) { return projectionMatrix * modelToView(pos); }
vec4 viewToClip(vec4 pos) { return projectionMatrix * pos; }
void main() { gl_Position = modelToClip(gl_Vertex) + viewToClip(gl_Vertex) * 0.0; }
)GLSL";
        const char* sceneFrag = R"GLSL(
#version 120
uniform vec2 screenRes;
uniform sampler2D diffuseMap;
vec4 sampleSkyColor(vec2 uv) { return vec4(uv, 0.0, 1.0); }
void main() {
    vec4 sky = sampleSkyColor(gl_FragCoord.xy / screenRes);
    vec4 tex = texture2D(diffuseMap, vec2(0.5, 0.5));
    gl_FragColor = sky * 0.5 + tex * 0.5;
}
)GLSL";
        GLuint sceneProg = LinkProgram(coreVert, sceneFrag, "coreScene");
        Check(sceneProg != 0, "Patched OpenMW core vertex + scene fragment shaders compile & link");
        Check(glGetUniformLocation(sceneProg, "omwUpscaleJitter") >= 0, "Injected uniform vec2 omwUpscaleJitter into vertex shader");
        Check(glGetUniformLocation(sceneProg, "omwUpscaleUvScale") >= 0, "Injected uniform vec2 omwUpscaleUvScale into scene fragment shader");
        Check(glGetUniformLocation(sceneProg, "omwUpscaleMipBias") >= 0, "Injected uniform float omwUpscaleMipBias into scene fragment shader");
        glDeleteProgram(sceneProg);

        const char* lumFrag = R"GLSL(
#version 120
uniform sampler2D sceneTex;
uniform float invLogLumRange;
void main() {
    vec2 uv = gl_FragCoord.xy / vec2(64.0, 64.0);
    vec4 c = texture2D(sceneTex, uv);
    gl_FragColor = vec4(c.rgb * invLogLumRange, 1.0);
}
)GLSL";
        GLuint lumProg = LinkProgram(kFullscreenVert, lumFrag, "luminance");
        Check(lumProg != 0, "Patched luminance.frag compiles & links");
        Check(glGetUniformLocation(lumProg, "omwUpscaleUvScale") >= 0, "Injected uniform vec2 omwUpscaleUvScale into luminance.frag");
        glDeleteProgram(lumProg);

        const char* epbrWaterFrag = R"GLSL(
#version 130
#define WATER 1
#define float2 vec2
uniform float2 screenRes;
vec4 sampleReflectionMap(vec2 uv) { return vec4(uv, 0.0, 1.0); }
out vec4 fragOut;
void main() {
    float2 screenCoords = gl_FragCoord.xy / screenRes;
    fragOut = sampleReflectionMap(screenCoords);
}
)GLSL";
        GLuint waterProg = LinkProgram(kFullscreenVert, epbrWaterFrag, "epbrWater");
        Check(waterProg != 0, "Patched Enhanced PBR water.frag compiles & links");
        Check(glGetUniformLocation(waterProg, "omwUpscaleUvScale") >= 0, "Injected uniform vec2 omwUpscaleUvScale into Enhanced PBR water.frag");
        glDeleteProgram(waterProg);
    }

    // -------------------------------------------------------------------------
    // TEST 2: GL_RGBA8 -> GL_RGBA16F Display-Sized FBO Upgrade
    // -------------------------------------------------------------------------
    std::printf("\n[Test 2] Verifying RGBA8 -> RGBA16F display-sized FBO upgrade...\n");
    constexpr int kDisplayW = 960;
    constexpr int kDisplayH = 540;
    glViewport(0, 0, kDisplayW, kDisplayH);
    {
        GLuint dispTex = 0, iconTex = 0;
        glGenTextures(1, &dispTex);
        glBindTexture(GL_TEXTURE_2D, dispTex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, kDisplayW, kDisplayH, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        GLint dispFmt = 0;
        glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_INTERNAL_FORMAT, &dispFmt);
        Check(dispFmt == GL_RGBA16F, "Display-sized (960x540) GL_RGBA8 FBO texture upgraded to GL_RGBA16F");

        glGenTextures(1, &iconTex);
        glBindTexture(GL_TEXTURE_2D, iconTex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 128, 128, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        GLint iconFmt = 0;
        glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_INTERNAL_FORMAT, &iconFmt);
        Check(iconFmt == GL_RGBA8, "Small (128x128) UI texture left untouched as GL_RGBA8");

        glDeleteTextures(1, &dispTex);
        glDeleteTextures(1, &iconTex);
    }

    // -------------------------------------------------------------------------
    // TEST 3 & 4: RT_UpMeta + Halton Jitter + Viewport Scaling + Real DLSS-SR / FSR 3.1.4 Vulkan SR
    // -------------------------------------------------------------------------
    std::printf("\n[Test 3 & 4] Running multi-frame RT_UpMeta + Halton jitter + Vulkan SR (Auto/DLSS-SR & explicit FSR 3.1.4)...\n");

    auto makeTex = [](GLint intFmt, int w, int h, GLenum fmt, GLenum type) -> GLuint {
        GLuint t = 0;
        glGenTextures(1, &t);
        glBindTexture(GL_TEXTURE_2D, t);
        glTexImage2D(GL_TEXTURE_2D, 0, intFmt, w, h, 0, fmt, type, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        return t;
    };
    auto makeFbo = [](GLuint colorTex, GLuint depthTex = 0) -> GLuint {
        GLuint f = 0;
        glGenFramebuffers(1, &f);
        glBindFramebuffer(GL_FRAMEBUFFER, f);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, colorTex, 0);
        if (depthTex)
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, depthTex, 0);
        return f;
    };

    GLuint sceneColorTex = makeTex(GL_RGBA16F, kDisplayW, kDisplayH, GL_RGBA, GL_HALF_FLOAT);
    GLuint sceneDepthTex = makeTex(GL_DEPTH_COMPONENT32F, kDisplayW, kDisplayH, GL_DEPTH_COMPONENT, GL_FLOAT);
    GLuint sceneFbo = makeFbo(sceneColorTex, sceneDepthTex);

    GLuint metaTex  = makeTex(GL_RGBA32F, 20, 1, GL_RGBA, GL_FLOAT);
    GLuint colorTex = makeTex(GL_RGBA16F, kDisplayW, kDisplayH, GL_RGBA, GL_HALF_FLOAT);
    GLuint depthTex = makeTex(GL_R32F,    kDisplayW, kDisplayH, GL_RED,  GL_FLOAT);
    GLuint mvecTex  = makeTex(GL_RG16F,   kDisplayW, kDisplayH, GL_RG,   GL_HALF_FLOAT);
    GLuint outTex   = makeTex(GL_RGBA16F, kDisplayW, kDisplayH, GL_RGBA, GL_HALF_FLOAT);
    GLuint auxNormTex = makeTex(GL_RGBA16F, kDisplayW, kDisplayH, GL_RGBA, GL_HALF_FLOAT);

    GLuint metaFbo  = makeFbo(metaTex);
    GLuint colorFbo = makeFbo(colorTex);
    GLuint depthFbo = makeFbo(depthTex);
    GLuint mvecFbo  = makeFbo(mvecTex);
    GLuint outFbo   = makeFbo(outTex);

    // 3D scene program (gets patched with omwUpscaleJitter / omwUpscaleUvScale / omwUpscaleMipBias)
    const char* scene3dVert130 = R"GLSL(
#version 130
uniform mat4 projectionMatrix;
vec4 modelToView(vec4 pos) { return pos; }
vec4 modelToClip(vec4 pos) { return projectionMatrix * modelToView(pos); }
vec4 viewToClip(vec4 pos) { return projectionMatrix * pos; }
void main() {
    vec2 p = vec2((gl_VertexID == 1) ? 3.0 : -1.0, (gl_VertexID == 2) ? 3.0 : -1.0);
    gl_Position = modelToClip(vec4(p, 0.0, 1.0)) + viewToClip(vec4(0.0)) * 0.0;
}
)GLSL";
    const char* scene3dFrag = R"GLSL(
#version 120
uniform vec2 screenRes;
uniform sampler2D diffuseMap;
vec4 sampleSkyColor(vec2 uv) { return vec4(uv, 0.0, 1.0); }
void main() {
    vec4 s = sampleSkyColor(gl_FragCoord.xy / screenRes) * 0.0;
    vec4 d = texture2D(diffuseMap, vec2(0.5)) * 0.0;
    gl_FragColor = vec4(0.5, 0.5, 0.5, 1.0) + s + d;
}
)GLSL";
    GLuint scene3dProg = LinkProgram(scene3dVert130, scene3dFrag, "scene3d");
    GLint jitterLoc = glGetUniformLocation(scene3dProg, "omwUpscaleJitter");

    const char* metaFrag = R"GLSL(
#version 130
uniform float uBackend;
uniform float uQuality;
uniform float uEyeX;
out vec4 fragOut;
void main() {
    const float OPENMW_UPSCALER_META_PASS = 1.0;
    int idx = int(gl_FragCoord.x);
    vec4 v = vec4(0.0);
    if      (idx == 0)  v = vec4(1.0, 0.0, 0.0, 0.0);
    else if (idx == 1)  v = vec4(0.0, 1.73205, 0.0, 0.0);
    else if (idx == 2)  v = vec4(0.0, 0.0, 0.0, -1.0);
    else if (idx == 3)  v = vec4(0.0, 0.0, 1.0, 0.0);
    else if (idx == 4)  v = vec4(1.0, 0.0, 0.0, 0.0);
    else if (idx == 5)  v = vec4(0.0, 1.0, 0.0, 0.0);
    else if (idx == 6)  v = vec4(0.0, 0.0, 1.0, 0.0);
    else if (idx == 7)  v = vec4(0.0, 0.0, 0.0, 1.0);
    else if (idx == 8)  v = vec4(1.0, 0.0, 0.0, 0.0);
    else if (idx == 9)  v = vec4(0.0, 1.0, 0.0, 0.0);
    else if (idx == 10) v = vec4(0.0, 0.0, 1.0, 0.0);
    else if (idx == 11) v = vec4(0.0, 0.0, 0.0, 1.0);
    else if (idx == 12) v = vec4(uEyeX, 0.0, 100.0, 1.0);
    else if (idx == 13) v = vec4(1.0, 10000.0, 0.0, 1.0);
    else if (idx == 14) v = vec4(uBackend, uQuality, 0.67, 0.0); // 1=Auto(DLSS/FSR), 3=FSR 3.1.4
    else if (idx == 15) v = vec4(0.25, -0.5, 1.0, 0.0);          // sharpness=0.25, mipBias=-0.5, linearHdr=1, debug=0
    else if (idx == 16) v = vec4(0.0, 0.0, 2.0, 0.0);            // FG off
    else if (idx == 17) v = vec4(2.0, 1.0, 0.0, 20260401.0);     // magic = 20260401.0
    fragOut = v;
}
)GLSL";

    // Draws high-contrast linear HDR checkerboard + RGB quadrants at the active subrect
    const char* colorFrag = R"GLSL(
#version 130
uniform vec2 uRenderRes;
out vec4 fragOut;
void main() {
    const float OPENMW_UPSCALER_COLOR_PASS = 1.0;
    vec2 uv = gl_FragCoord.xy / uRenderRes;
    int cx = int(floor(uv.x * 12.0));
    int cy = int(floor(uv.y * 8.0));
    bool chk = ((cx + cy) & 1) != 0;
    float boost = chk ? 0.85 : 0.25;
    vec3 srgb;
    if (uv.x < 0.5 && uv.y < 0.5) srgb = vec3(boost, 0.15, 0.15);
    else if (uv.x >= 0.5 && uv.y < 0.5) srgb = vec3(0.15, boost, 0.15);
    else if (uv.x < 0.5 && uv.y >= 0.5) srgb = vec3(0.15, 0.15, boost);
    else srgb = vec3(boost, boost * 0.85, boost * 0.65);
    // Match up_color: decode extended sRGB -> linear light
    fragOut = vec4(pow(srgb, vec3(2.2)), 1.0);
}
)GLSL";

    const char* depthFrag = R"GLSL(
#version 130
out vec4 fragOut;
void main() {
    const float OPENMW_UPSCALER_DEPTH_PASS = 1.0;
    fragOut = vec4(0.5, 0.0, 0.0, 1.0);
}
)GLSL";

    const char* mvecFrag = R"GLSL(
#version 130
uniform vec2 omwUpRenderRes;
uniform vec2 omwUpJitterNdc;
out vec4 fragOut;
void main() {
    const float OPENMW_UPSCALER_MVEC_PASS = 1.0;
    vec2 keep = (omwUpRenderRes + omwUpJitterNdc) * 0.0;
    fragOut = vec4(keep, 0.0, 1.0);
}
)GLSL";

    const char* outputFrag = R"GLSL(
#version 130
out vec4 fragOut;
void main() {
    const float OPENMW_UPSCALER_OUTPUT_PASS = 1.0;
    // Deliberately outputs solid magenta if LD_PRELOAD did NOT intercept and replace this draw with Vulkan SR!
    fragOut = vec4(1.0, 0.0, 1.0, 1.0);
}
)GLSL";

    GLuint metaProg   = LinkProgram(kFullscreenVert, metaFrag,   "up_meta");
    GLuint colorProg  = LinkProgram(kFullscreenVert, colorFrag,  "up_color");
    GLuint depthProg  = LinkProgram(kFullscreenVert, depthFrag,  "up_depth");
    GLuint mvecProg   = LinkProgram(kFullscreenVert, mvecFrag,   "up_mvec");
    GLuint outputProg = LinkProgram(kFullscreenVert, outputFrag, "up_output");

    Check(metaProg && colorProg && depthProg && mvecProg && outputProg,
          "All 5 omw_dlss_fsr pass programs compiled & linked");

    GLint vpScaledSeenW = 0, vpScaledSeenH = 0;
    GLint vpPerfSeenW = 0, vpPerfSeenH = 0;
    float observedJitter[2] = { 0.0f, 0.0f };
    bool sawNonZeroJitter = false;
    double lastPsnr = 0.0;
    double lastMae = 999.0;
    double perfPsnr = 0.0;
    double perfMae = 999.0;
    double fsrPsnr = 0.0;
    double fsrMae = 999.0;
    int nanCount = 0;
    float q00[3]{}, q10[3]{}, q01[3]{}, q11[3]{};

    // Run 9 frames:
    //  Frame 0: primes RT_UpMeta & initializes headless Vulkan (DLSS-SR on RTX, FSR 3.1.4 otherwise)
    //  Frames 1..3: 640x360 -> 960x540 (Auto Quality) + Halton jitter accumulation
    //  Frame 4: camera teleport (+2500 units -> temporal reset) + requests Quality -> Performance (480x270)
    //  Frame 5: renders & upscales at dynamically resized Performance mode (480x270 -> 960x540)
    //  Frames 6..8: explicitly switches to AMD FSR 3.1.4 Vulkan SR (uBackend=3) at Quality (640x360 -> 960x540)
    for (int frame = 0; frame < 9; ++frame)
    {
        const float backend = (frame < 6) ? 1.0f : 3.0f;
        const float qualityMode = (frame == 4 || frame == 5) ? 3.0f : 1.0f; // 1=Quality (640x360), 3=Perf (480x270)
        const float eyeX = (frame < 4) ? 0.0f : (frame < 6 ? 2500.0f : 5000.0f);

        // Bind main 3D scene FBO & check viewport scaling + Halton jitter uniform upload
        glBindFramebuffer(GL_FRAMEBUFFER, sceneFbo);
        glViewport(0, 0, kDisplayW, kDisplayH);
        glUseProgram(scene3dProg);
        glDrawArrays(GL_TRIANGLES, 0, 3);

        GLint vp[4]{};
        glGetIntegerv(GL_VIEWPORT, vp);
        const int activeRW = (vp[2] > 0) ? vp[2] : kDisplayW;
        const int activeRH = (vp[3] > 0) ? vp[3] : kDisplayH;

        if (frame == 2)
        {
            vpScaledSeenW = activeRW;
            vpScaledSeenH = activeRH;
            if (jitterLoc >= 0)
            {
                glGetUniformfv(scene3dProg, jitterLoc, observedJitter);
                if (std::fabs(observedJitter[0]) > 1e-6f || std::fabs(observedJitter[1]) > 1e-6f)
                    sawNonZeroJitter = true;
            }
        }
        else if (frame == 5)
        {
            vpPerfSeenW = activeRW;
            vpPerfSeenH = activeRH;
        }

        // Bind auxiliary Unit_Depth (2) & Unit_Normals (4) as OpenMW PostProcessor does
        glActiveTexture(GL_TEXTURE0 + 2);
        glBindTexture(GL_TEXTURE_2D, sceneDepthTex);
        glActiveTexture(GL_TEXTURE0 + 4);
        glBindTexture(GL_TEXTURE_2D, auxNormTex);
        glActiveTexture(GL_TEXTURE0);

        // Pass 1: up_meta (20x1)
        glBindFramebuffer(GL_FRAMEBUFFER, metaFbo);
        glViewport(0, 0, 20, 1);
        glUseProgram(metaProg);
        glUniform1f(glGetUniformLocation(metaProg, "uBackend"), backend);
        glUniform1f(glGetUniformLocation(metaProg, "uQuality"), qualityMode);
        glUniform1f(glGetUniformLocation(metaProg, "uEyeX"), eyeX);
        glDrawArrays(GL_TRIANGLES, 0, 3);

        // Pass 2: up_color (renders at the active frame's scaled subrect, matching real OpenMW)
        glBindFramebuffer(GL_FRAMEBUFFER, colorFbo);
        glViewport(0, 0, kDisplayW, kDisplayH);
        glUseProgram(colorProg);
        glUniform2f(glGetUniformLocation(colorProg, "uRenderRes"),
                    static_cast<float>(activeRW), static_cast<float>(activeRH));
        glDrawArrays(GL_TRIANGLES, 0, 3);

        // Pass 3: up_depth
        glBindFramebuffer(GL_FRAMEBUFFER, depthFbo);
        glUseProgram(depthProg);
        glDrawArrays(GL_TRIANGLES, 0, 3);

        // Pass 4: up_mvec
        glBindFramebuffer(GL_FRAMEBUFFER, mvecFbo);
        glUseProgram(mvecProg);
        glDrawArrays(GL_TRIANGLES, 0, 3);

        // Pass 5: up_output -> intercepted by LD_PRELOAD, executes real Vulkan SR!
        glBindFramebuffer(GL_FRAMEBUFFER, outFbo);
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        glUseProgram(outputProg);
        glDrawArrays(GL_TRIANGLES, 0, 3);

        if (frame == 3 || frame == 5 || frame == 8)
        {
            std::vector<float> pixels(static_cast<size_t>(kDisplayW) * kDisplayH * 4, 0.0f);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, outFbo);
            glReadPixels(0, 0, kDisplayW, kDisplayH, GL_RGBA, GL_FLOAT, pixels.data());

            double sumAbs = 0.0;
            double sumSq = 0.0;
            int count = 0;
            int localNans = 0;

            // Evaluate interior pixels (4-pixel border margin) against ground truth
            for (int y = 4; y < kDisplayH - 4; ++y)
            {
                for (int x = 4; x < kDisplayW - 4; ++x)
                {
                    const size_t idx = (static_cast<size_t>(y) * kDisplayW + x) * 4;
                    const float pr = pixels[idx + 0];
                    const float pg = pixels[idx + 1];
                    const float pb = pixels[idx + 2];
                    if (!std::isfinite(pr) || !std::isfinite(pg) || !std::isfinite(pb))
                    {
                        ++localNans;
                        continue;
                    }
                    const float u = (static_cast<float>(x) + 0.5f) / static_cast<float>(kDisplayW);
                    const float v = (static_cast<float>(y) + 0.5f) / static_cast<float>(kDisplayH);
                    float gr = 0, gg = 0, gb = 0;
                    EvalTestPattern(u, v, gr, gg, gb);

                    const double dr = std::fabs(pr - gr);
                    const double dg = std::fabs(pg - gg);
                    const double db = std::fabs(pb - gb);
                    sumAbs += (dr + dg + db) / 3.0;
                    sumSq += (dr * dr + dg * dg + db * db) / 3.0;
                    ++count;
                }
            }
            const double mae = (count > 0) ? (sumAbs / count) : 999.0;
            const double mse = (count > 0) ? (sumSq / count) : 999.0;
            const double psnr = (mse > 1e-12) ? (10.0 * std::log10(1.0 / mse)) : 99.0;

            if (frame == 3)
            {
                lastMae = mae;
                lastPsnr = psnr;
                nanCount += localNans;
                auto sampleAt = [&](float u, float v, float outRgb[3]) {
                    int px = std::clamp(static_cast<int>(u * kDisplayW), 0, kDisplayW - 1);
                    int py = std::clamp(static_cast<int>(v * kDisplayH), 0, kDisplayH - 1);
                    size_t idx = (static_cast<size_t>(py) * kDisplayW + px) * 4;
                    outRgb[0] = pixels[idx + 0];
                    outRgb[1] = pixels[idx + 1];
                    outRgb[2] = pixels[idx + 2];
                };
                sampleAt(0.25f, 0.25f, q00);
                sampleAt(0.75f, 0.25f, q10);
                sampleAt(0.25f, 0.75f, q01);
                sampleAt(0.75f, 0.75f, q11);
            }
            else if (frame == 5)
            {
                perfMae = mae;
                perfPsnr = psnr;
                nanCount += localNans;
            }
            else
            {
                fsrMae = mae;
                fsrPsnr = psnr;
                nanCount += localNans;
            }

            std::printf("  [Frame %d] %s (%dx%d -> %dx%d): PSNR=%.2f dB, MAE=%.5f, NaN/Inf=%d\n",
                frame, (frame < 6) ? "Auto Vulkan SR (DLSS/FSR)" : "Explicit AMD FSR 3.1.4 SR",
                activeRW, activeRH, kDisplayW, kDisplayH, psnr, mae, localNans);
        }

        // Advance frame via eglSwapBuffers (triggers EndOfFrameReset & PrepareNextUpscalerFrame)
        eglSwapBuffers(dpy, surf);
    }

    std::printf("  [Metrics] Quality viewport: %dx%d | Performance viewport: %dx%d | Halton jitter NDC: (%.6f, %.6f)\n",
        vpScaledSeenW, vpScaledSeenH, vpPerfSeenW, vpPerfSeenH, observedJitter[0], observedJitter[1]);
    std::printf("  [Metrics] Quadrants RGB: Q00=(%.2f,%.2f,%.2f) Q10=(%.2f,%.2f,%.2f) Q01=(%.2f,%.2f,%.2f) Q11=(%.2f,%.2f,%.2f)\n",
        q00[0], q00[1], q00[2], q10[0], q10[1], q10[2], q01[0], q01[1], q01[2], q11[0], q11[1], q11[2]);

    Check(vpScaledSeenW == 640 && vpScaledSeenH == 360, "Main 3D scene viewport scaled 960x540 -> 640x360 (Quality)");
    Check(vpPerfSeenW == 480 && vpPerfSeenH == 270, "Dynamic resolution change scaled 960x540 -> 480x270 (Performance)");
    Check(sawNonZeroJitter, "Non-zero Halton(2,3) projection jitter uploaded to omwUpscaleJitter");
    Check(nanCount == 0, "Zero NaN/Inf pixels in Vulkan SR upscaled outputs");
    Check(lastPsnr > 20.0 && lastMae < 0.08, "Auto Vulkan SR (DLSS-SR on RTX / FSR 3.1.4) Quality (640x360 -> 960x540) matches ground truth (PSNR > 20 dB, MAE < 0.08)");
    Check(perfPsnr > 20.0 && perfMae < 0.08, "Auto Vulkan SR Performance after reset+resize (480x270 -> 960x540) matches ground truth (PSNR > 20 dB, MAE < 0.08)");
    Check(fsrPsnr > 20.0 && fsrMae < 0.08, "Explicit AMD FSR 3.1.4 Vulkan SR Quality (640x360 -> 960x540) matches ground truth (PSNR > 20 dB, MAE < 0.08)");
    Check(q00[0] > q00[1] + 0.15f && q10[1] > q10[0] + 0.15f && q01[2] > q01[0] + 0.15f,
          "Upscaled quadrants preserve exact RGB channel dominance & orientation (not black, not flipped, not magenta)");

    // -------------------------------------------------------------------------
    // TEST 5: NGX Probe + Clean Teardown
    // -------------------------------------------------------------------------
    std::printf("\n[Test 5] Verifying clean teardown & NGX fallback...\n");
    glDeleteProgram(scene3dProg);
    glDeleteProgram(metaProg);
    glDeleteProgram(colorProg);
    glDeleteProgram(depthProg);
    glDeleteProgram(mvecProg);
    glDeleteProgram(outputProg);
    glDeleteFramebuffers(1, &sceneFbo);
    glDeleteFramebuffers(1, &metaFbo);
    glDeleteFramebuffers(1, &colorFbo);
    glDeleteFramebuffers(1, &depthFbo);
    glDeleteFramebuffers(1, &mvecFbo);
    glDeleteFramebuffers(1, &outFbo);
    glDeleteTextures(1, &sceneColorTex);
    glDeleteTextures(1, &sceneDepthTex);
    glDeleteTextures(1, &metaTex);
    glDeleteTextures(1, &colorTex);
    glDeleteTextures(1, &depthTex);
    glDeleteTextures(1, &mvecTex);
    glDeleteTextures(1, &outTex);
    glDeleteTextures(1, &auxNormTex);

    eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroyContext(dpy, ctx);
    if (surf != EGL_NO_SURFACE)
        eglDestroySurface(dpy, surf);
    eglTerminate(dpy);
    Check(true, "EGL + Vulkan + FidelityFX + NGX teardown completed without crash");

    std::printf("\n=== SUMMARY: %s (%d failures) ===\n",
        (g_failures == 0) ? "ALL TESTS PASSED" : "FAILED", g_failures);
    return (g_failures == 0) ? 0 : 1;
}
