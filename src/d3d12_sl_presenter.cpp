#include "d3d12_sl_presenter.hpp"
#include "config.hpp"

#include <d3dcompiler.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <vector>

#include <sl.h>
#include <sl_consts.h>
#include <sl_dlss.h>
#include <sl_dlss_g.h>
#include <sl_reflex.h>
#include <sl_pcl.h>
#include <sl_matrix_helpers.h>

#include <ffx_api.h>
#include <dx12/ffx_api_dx12.h>
#include <ffx_framegeneration.h>
#include <dx12/ffx_api_framegeneration_dx12.h>
#include <ffx_upscale.h>

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")

namespace omwfg
{
    namespace
    {
        // Dynamically resolved Streamline core + feature function pointers
        struct SlApi
        {
            PFun_slInit* init = nullptr;
            PFun_slShutdown* shutdown = nullptr;
            PFun_slSetD3DDevice* setD3DDevice = nullptr;
            PFun_slUpgradeInterface* upgradeInterface = nullptr;
            PFun_slGetNativeInterface* getNativeInterface = nullptr;
            PFun_slIsFeatureSupported* isFeatureSupported = nullptr;
            PFun_slGetFeatureFunction* getFeatureFunction = nullptr;
            PFun_slGetNewFrameToken* getNewFrameToken = nullptr;
            PFun_slSetConstants* setConstants = nullptr;
            PFun_slSetTagForFrame* setTagForFrame = nullptr;
            PFun_slEvaluateFeature* evaluateFeature = nullptr;
            PFun_slFreeResources* freeResources = nullptr;

            PFun_slDLSSSetOptions* dlssSetOptions = nullptr;
            PFun_slDLSSGetOptimalSettings* dlssGetOptimalSettings = nullptr;
            PFun_slDLSSGetState* dlssGetState = nullptr;
            PFun_slDLSSGSetOptions* dlssgSetOptions = nullptr;
            PFun_slDLSSGGetState* dlssgGetState = nullptr;
            PFun_slReflexSetOptions* reflexSetOptions = nullptr;
            PFun_slReflexSleep* reflexSleep = nullptr;
            PFun_slReflexGetState* reflexGetState = nullptr;
            PFun_slPCLSetMarker* pclSetMarker = nullptr;
            PFun_slPCLSetOptions* pclSetOptions = nullptr;
        };

        SlApi g_sl;

        // Dynamically resolved AMD FidelityFX API function pointers
        struct FfxApiFuncs
        {
            PfnFfxCreateContext  createContext  = nullptr;
            PfnFfxDestroyContext destroyContext = nullptr;
            PfnFfxConfigure      configure      = nullptr;
            PfnFfxQuery          query          = nullptr;
            PfnFfxDispatch       dispatch       = nullptr;
        };

        FfxApiFuncs g_ffx;

        void FfxLogCallback(uint32_t type, const wchar_t* msg)
        {
            if (!msg || !msg[0]) return;
            if (type == FFX_API_MESSAGE_TYPE_ERROR)
                omwhdr::LogError("[FSR3] %ls", msg);
            else
                omwhdr::LogWarn("[FSR3] %ls", msg);
        }

        struct Fsr3CallbackCtx
        {
            ffxContext* fgCtx = nullptr;
            bool* hdrColorSpaceActive = nullptr;
            bool* lastReset = nullptr;
            uint32_t* lastPresentedCount = nullptr;
        };

        Fsr3CallbackCtx g_fsr3CbCtx{};

        ffxReturnCode_t Fsr3FrameGenDispatchCallback(ffxDispatchDescFrameGeneration* params, void* pUserCtx)
        {
            if (!params || !pUserCtx || !g_ffx.dispatch)
                return FFX_API_RETURN_ERROR_PARAMETER;
            auto* ctx = static_cast<Fsr3CallbackCtx*>(pUserCtx);
            if (!ctx->fgCtx || !*ctx->fgCtx)
                return FFX_API_RETURN_ERROR_PARAMETER;

            params->backbufferTransferFunction = (ctx->hdrColorSpaceActive && *ctx->hdrColorSpaceActive)
                ? FFX_API_BACKBUFFER_TRANSFER_FUNCTION_PQ
                : FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
            params->minMaxLuminance[0] = 0.0f;
            params->minMaxLuminance[1] = 1000.0f;
            params->reset = (ctx->lastReset && *ctx->lastReset);

            ffxReturnCode_t rc = g_ffx.dispatch(ctx->fgCtx, &params->header);
            if (ctx->lastPresentedCount)
                *ctx->lastPresentedCount = (rc == FFX_API_RETURN_OK) ? (1u + params->numGeneratedFrames) : 1u;
            return rc;
        }

        void SlLogCallback(sl::LogType type, const char* msg)
        {
            if (!msg) return;
            std::string s(msg);
            while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
            if (s.empty()) return;
            if (type == sl::LogType::eError)
                omwhdr::LogError("[SL] %s", s.c_str());
            else if (type == sl::LogType::eWarn)
                omwhdr::LogWarn("[SL] %s", s.c_str());
            else
                omwhdr::LogInfo("[SL] %s", s.c_str());
        }

        LRESULT CALLBACK ChildOverlayWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
        {
            if (msg == WM_NCHITTEST)
                return HTTRANSPARENT;
            if (msg == WM_ERASEBKGND)
                return 1;
            if (msg == WM_CLOSE)
            {
                DestroyWindow(hwnd);
                return 0;
            }
            return DefWindowProcW(hwnd, msg, wp, lp);
        }

        const wchar_t* kChildClassName = L"OpenMwHdrDlssgOverlayChild";

        struct AsyncChildState
        {
            std::atomic<HWND> parent{ nullptr };
            std::atomic<int> width{ 0 };
            std::atomic<int> height{ 0 };
            std::atomic<HWND> created{ nullptr };
            std::atomic<bool> hookArmed{ false };
            std::atomic<HHOOK> hook{ nullptr };
        };

        AsyncChildState g_asyncChild;

        HWND CreateChildOverlayDirect(HWND parent, int width, int height)
        {
            WNDCLASSEXW wc{};
            wc.cbSize = sizeof(wc);
            wc.lpfnWndProc = ChildOverlayWndProc;
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.lpszClassName = kChildClassName;
            RegisterClassExW(&wc);

            // Create hidden (no WS_VISIBLE) so the child overlay never flashes black before
            // the first valid D3D12 frame is presented into its swapchain.
            return CreateWindowExW(
                WS_EX_TRANSPARENT | WS_EX_NOPARENTNOTIFY | WS_EX_NOACTIVATE,
                kChildClassName,
                L"",
                WS_CHILD | WS_DISABLED | WS_CLIPSIBLINGS,
                0, 0, width, height,
                parent,
                nullptr,
                wc.hInstance,
                nullptr);
        }

        void CancelAsyncChildAcquire()
        {
            g_asyncChild.hookArmed.store(false, std::memory_order_release);
            if (HHOOK h = g_asyncChild.hook.exchange(nullptr, std::memory_order_acq_rel))
                UnhookWindowsHookEx(h);
            if (HWND orphan = g_asyncChild.created.exchange(nullptr, std::memory_order_acq_rel))
            {
                if (IsWindow(orphan))
                {
                    if (GetWindowThreadProcessId(orphan, nullptr) == GetCurrentThreadId())
                        DestroyWindow(orphan);
                    else
                        PostMessageW(orphan, WM_CLOSE, 0, 0);
                }
            }
            g_asyncChild.parent.store(nullptr, std::memory_order_release);
        }

        LRESULT CALLBACK ChildCreateGetMsgHook(int code, WPARAM wp, LPARAM lp)
        {
            if (code >= 0 && g_asyncChild.hookArmed.exchange(false, std::memory_order_acq_rel))
            {
                HWND p = g_asyncChild.parent.load(std::memory_order_acquire);
                int w = g_asyncChild.width.load(std::memory_order_acquire);
                int hgt = g_asyncChild.height.load(std::memory_order_acquire);
                if (p && IsWindow(p))
                {
                    RECT rc{};
                    if (GetClientRect(p, &rc) && (rc.right - rc.left) > 0 && (rc.bottom - rc.top) > 0)
                    {
                        w = rc.right - rc.left;
                        hgt = rc.bottom - rc.top;
                    }
                    if (w > 0 && hgt > 0)
                    {
                        HWND c = CreateChildOverlayDirect(p, w, hgt);
                        g_asyncChild.created.store(c, std::memory_order_release);
                    }
                }
            }
            return CallNextHookEx(nullptr, code, wp, lp);
        }

        // Non-blocking: creates hidden child HWND strictly on parent's own UI thread (zero deadlock, zero cross-thread input lag).
        HWND AcquireChildOnParentThread(HWND parent, int width, int height)
        {
            DWORD parentTid = GetWindowThreadProcessId(parent, nullptr);
            if (parentTid == 0 || parentTid == GetCurrentThreadId())
                return CreateChildOverlayDirect(parent, width, height);

            HWND existingParent = g_asyncChild.parent.load(std::memory_order_acquire);
            if (existingParent && existingParent != parent)
                CancelAsyncChildAcquire();

            HWND ready = g_asyncChild.created.exchange(nullptr, std::memory_order_acq_rel);
            if (ready)
            {
                if (HHOOK h = g_asyncChild.hook.exchange(nullptr, std::memory_order_acq_rel))
                    UnhookWindowsHookEx(h);
                g_asyncChild.parent.store(nullptr, std::memory_order_release);
                if (IsWindow(ready))
                    return ready;
            }

            if (!g_asyncChild.hook.load(std::memory_order_acquire))
            {
                g_asyncChild.parent.store(parent, std::memory_order_release);
                g_asyncChild.width.store(width, std::memory_order_release);
                g_asyncChild.height.store(height, std::memory_order_release);
                g_asyncChild.hookArmed.store(true, std::memory_order_release);
                HHOOK h = SetWindowsHookExW(WH_GETMESSAGE, ChildCreateGetMsgHook, nullptr, parentTid);
                g_asyncChild.hook.store(h, std::memory_order_release);
                PostMessageW(parent, WM_NULL, 0, 0);
            }
            else
            {
                PostMessageW(parent, WM_NULL, 0, 0);
            }
            return nullptr; // Try again on the next frame (1-2 frames later)
        }

        const char* kCompositeHlsl = R"HLSL(
cbuffer Params : register(b0)
{
    float uiScale;        // uiPaperWhiteNits / 80.0
    float fallbackScale;  // fallbackSdrNits / 80.0
    uint  flags;          // bit0=sceneIsHdrLinear, bit1=hasUi, bit2=hdr10Out
    uint  debugView;      // 0=Off, 1=MV Dir, 2=MV Speed, 3=Depth, 4=UI Mask, 5=UI Only
    float resX;
    float resY;
};

Texture2D<float4> gScene : register(t0);
Texture2D<float4> gUi    : register(t1);
Texture2D<float>  gDepth : register(t2);
Texture2D<float2> gMvec  : register(t3);
SamplerState      gSamp  : register(s0);

struct VSOut
{
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

VSOut VSMain(uint id : SV_VertexID)
{
    VSOut o;
    float2 p = float2((id == 1) ? 3.0 : -1.0, (id == 2) ? -3.0 : 1.0);
    o.pos = float4(p, 0.0, 1.0);
    o.uv  = float2(0.5 * p.x + 0.5, 0.5 - 0.5 * p.y);
    return o;
}

float3 Linear709ToPQ2020(float3 lin709_scrgb)
{
    // scRGB 1.0 = 80 nits
    float3 nits709 = max(lin709_scrgb, 0.0) * 80.0;
    float3 nits2020;
    nits2020.r = dot(nits709, float3(0.6274039, 0.3292830, 0.0433131));
    nits2020.g = dot(nits709, float3(0.0690973, 0.9195404, 0.0113623));
    nits2020.b = dot(nits709, float3(0.0163914, 0.0880133, 0.8955953));
    float3 y = saturate(max(nits2020, 0.0) / 10000.0);
    const float m1 = 0.1593017578125;
    const float m2 = 78.84375;
    const float c1 = 0.8359375;
    const float c2 = 18.8515625;
    const float c3 = 18.6875;
    float3 ym1 = pow(y, m1);
    return pow((c1 + c2 * ym1) / (1.0 + c3 * ym1), m2);
}

float3 LinearToSdr(float3 lin_scrgb, float paperScale)
{
    float3 x = saturate(max(lin_scrgb, 0.0) / max(paperScale, 0.1));
    return pow(x, 1.0 / 2.2);
}

float3 HeatmapColor(float t)
{
    t = saturate(t);
    float3 c0 = float3(0.02, 0.04, 0.15); // 0 px: dark navy
    float3 c1 = float3(0.00, 0.35, 1.00); // low: blue
    float3 c2 = float3(0.00, 0.90, 0.85); // med-low: cyan
    float3 c3 = float3(0.20, 0.95, 0.20); // med: green
    float3 c4 = float3(1.00, 0.90, 0.05); // high: yellow
    float3 c5 = float3(1.00, 0.10, 0.05); // extreme: red
    if (t < 0.2) return lerp(c0, c1, t / 0.2);
    if (t < 0.4) return lerp(c1, c2, (t - 0.2) / 0.2);
    if (t < 0.6) return lerp(c2, c3, (t - 0.4) / 0.2);
    if (t < 0.8) return lerp(c3, c4, (t - 0.6) / 0.2);
    return lerp(c4, c5, (t - 0.8) / 0.2);
}

struct PSOut
{
    float4 finalColor   : SV_Target0; // Swapchain backbuffer (composited HDR10 or SDR)
    float4 hudlessColor : SV_Target1; // HUD-less scene (same format/colorspace as backbuffer)
    float  uiAlpha      : SV_Target2; // Single-channel UI alpha for DLSS-G
};

float3 SrgbPiecewiseToLinear(float3 s)
{
    s = saturate(s);
    float3 lo = s / 12.92;
    float3 hi = pow((s + 0.055) / 1.055, 2.4);
    return (s <= 0.04045) ? lo : hi;
}

PSOut PSMain(VSOut i)
{
    PSOut o;
    float4 s = gScene.SampleLevel(gSamp, i.uv, 0);
    bool isHdrScene      = (flags & 1u) != 0u;
    bool hasUi           = (flags & 2u) != 0u;
    bool hdr10Out        = (flags & 4u) != 0u;
    bool uiColorKeyBlack = (flags & 8u) != 0u;

    // Stock true_hdr.omwfx encodes UI paper-white nits (magnitude) and gamma22 vs sRGB decode (sign)
    // right in gScene.a! Respect it automatically so stock true_hdr.omwfx needs zero edits.
    float effUiScale = uiScale;
    bool  uiGamma22  = true;
    if (isHdrScene && abs(s.a) >= 10.0 && abs(s.a) <= 2000.0)
    {
        effUiScale = abs(s.a) / 80.0;
        uiGamma22  = (s.a >= 0.0);
    }

    // Pure SDR passthrough fast path (no true_hdr.omwfx & SDR monitor -> exact 1:1 vanilla OpenMW colors)
    if (!isHdrScene && !hdr10Out && debugView == 0u)
    {
        float3 sceneSdr = saturate(s.rgb);
        float  alphaOut = 0.0;
        float3 finalSdr = sceneSdr;
        if (hasUi)
        {
            float4 u = gUi.SampleLevel(gSamp, i.uv, 0);
            if (uiColorKeyBlack)
            {
                float m = max(u.r, max(u.g, u.b));
                float a = smoothstep(0.002, 0.012, m);
                u = float4(saturate(u.rgb) * a, a);
            }
            alphaOut = saturate(u.a);
            finalSdr = sceneSdr * (1.0 - alphaOut) + saturate(u.rgb);
        }
        o.finalColor   = float4(finalSdr, 1.0);
        o.hudlessColor = float4(sceneSdr, 1.0);
        o.uiAlpha      = alphaOut;
        return o;
    }

    float3 sceneLin = isHdrScene
        ? max(s.rgb, 0.0)
        : pow(saturate(s.rgb), 2.2) * fallbackScale;

    float3 uiPremulLin = float3(0.0, 0.0, 0.0);
    float  alphaOut = 0.0;
    if (hasUi)
    {
        float4 u = gUi.SampleLevel(gSamp, i.uv, 0);
        if (uiColorKeyBlack)
        {
            float m = max(u.r, max(u.g, u.b));
            float a = smoothstep(0.002, 0.012, m);
            u = float4(saturate(u.rgb) * a, a);
        }
        alphaOut = saturate(u.a);
        if (alphaOut > 1e-4)
        {
            float3 uStraight = saturate(u.rgb / alphaOut);
            float3 uLin = uiGamma22 ? pow(uStraight, 2.2) : SrgbPiecewiseToLinear(uStraight);
            uiPremulLin = uLin * effUiScale * alphaOut;
        }
    }

    float3 finalLin = sceneLin * (1.0 - alphaOut) + uiPremulLin;

    if (debugView != 0u)
    {
        float dbgScale = max(effUiScale, 1.0);
        float sceneLuma = saturate(dot(sceneLin, float3(0.2126, 0.7152, 0.0722)) / max(dbgScale, 0.1));
        float3 dbgSrgb = float3(0.0, 0.0, 0.0);
        bool overlayUi = true;

        if (debugView == 1u)
        {
            // Motion Vector direction (exact DX buffer sent to Streamline):
            // +X right = Red, -X left = Cyan, +Y down = Green, -Y up = Magenta
            float2 mv = gMvec.SampleLevel(gSamp, i.uv, 0);
            bool bad = !(mv.x >= -1e5 && mv.x <= 1e5 && mv.y >= -1e5 && mv.y <= 1e5);
            if (bad)
            {
                dbgSrgb = float3(1.0, 0.0, 1.0);
            }
            else
            {
                float2 px = mv * float2(resX, resY);
                float2 v = clamp(px / 16.0, -1.0, 1.0);
                float3 dirCol = float3(0.05, 0.05, 0.06) + (sceneLuma * 0.14).xxx;
                dirCol += max(v.x, 0.0) * float3(1.0, 0.15, 0.05);
                dirCol += max(-v.x, 0.0) * float3(0.05, 0.85, 1.0);
                dirCol += max(v.y, 0.0) * float3(0.10, 1.0, 0.20);
                dirCol += max(-v.y, 0.0) * float3(0.95, 0.10, 0.90);
                dbgSrgb = saturate(dirCol);
            }
        }
        else if (debugView == 2u)
        {
            // Motion Vector pixel speed heatmap (0 -> 64 px/frame, log-scaled)
            float2 mv = gMvec.SampleLevel(gSamp, i.uv, 0);
            bool bad = !(mv.x >= -1e5 && mv.x <= 1e5 && mv.y >= -1e5 && mv.y <= 1e5);
            if (bad)
            {
                dbgSrgb = float3(1.0, 0.0, 1.0);
            }
            else
            {
                float speedPx = length(mv * float2(resX, resY));
                float t = log2(1.0 + speedPx) / log2(1.0 + 64.0);
                dbgSrgb = HeatmapColor(t);
            }
        }
        else if (debugView == 3u)
        {
            // Reverse-Z Depth buffer (exact R32F sent to Streamline):
            // 1.0 = near (white), mid/far = perceptually lifted grey, 0.0 = sky (dark blue)
            float d = gDepth.SampleLevel(gSamp, i.uv, 0);
            if (!(d >= 0.0 && d <= 1.0))
                dbgSrgb = float3(1.0, 0.0, 1.0);
            else if (d <= 1e-7)
                dbgSrgb = float3(0.02, 0.12, 0.35);
            else
            {
                float vis = pow(saturate(d), 0.15);
                dbgSrgb = float3(vis, vis, vis);
            }
        }
        else if (debugView == 4u)
        {
            // Exact kBufferTypeUIAlpha protection mask sent to DLSS-G
            // White = protected UI, dark tinted = 3D world interpolated by DLSS-G
            dbgSrgb = lerp(float3(0.0, 0.06, 0.12) + sceneLuma * 0.12, float3(1.0, 1.0, 1.0), alphaOut);
            overlayUi = false;
        }
        else if (debugView == 5u)
        {
            // Separated MyGUI UI buffer only (proves zero 3D world leaks into UI)
            finalLin = uiPremulLin;
            overlayUi = false;
        }

        if (debugView != 5u)
        {
            float3 dbgLin = pow(saturate(dbgSrgb), 2.2) * dbgScale;
            finalLin = overlayUi ? (dbgLin * (1.0 - alphaOut) + uiPremulLin) : dbgLin;
        }
    }

    if (hdr10Out)
    {
        o.finalColor   = float4(Linear709ToPQ2020(finalLin), 1.0);
        o.hudlessColor = float4(Linear709ToPQ2020(sceneLin), 1.0);
    }
    else
    {
        o.finalColor   = float4(LinearToSdr(finalLin, fallbackScale), 1.0);
        o.hudlessColor = float4(LinearToSdr(sceneLin, fallbackScale), 1.0);
    }
    o.uiAlpha = alphaOut;
    return o;
}
)HLSL";

        void Transition(
            ID3D12GraphicsCommandList* cl,
            ID3D12Resource* res,
            D3D12_RESOURCE_STATES before,
            D3D12_RESOURCE_STATES after)
        {
            if (before == after || !res) return;
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = res;
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b.Transition.StateBefore = before;
            b.Transition.StateAfter = after;
            cl->ResourceBarrier(1, &b);
        }

        void UavBarrier(ID3D12GraphicsCommandList* cl, ID3D12Resource* res)
        {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            b.UAV.pResource = res;
            cl->ResourceBarrier(1, &b);
        }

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

        sl::DLSSMode ToSlDlssMode(QualityMode q, float customScale)
        {
            switch (q)
            {
            case QualityMode::NativeAA:         return sl::DLSSMode::eDLAA;
            case QualityMode::Quality:          return sl::DLSSMode::eMaxQuality;
            case QualityMode::Balanced:         return sl::DLSSMode::eBalanced;
            case QualityMode::Performance:      return sl::DLSSMode::eMaxPerformance;
            case QualityMode::UltraPerformance: return sl::DLSSMode::eUltraPerformance;
            case QualityMode::Custom:
                if (customScale >= 0.99f) return sl::DLSSMode::eDLAA;
                if (customScale >= 0.65f) return sl::DLSSMode::eMaxQuality;
                if (customScale >= 0.57f) return sl::DLSSMode::eBalanced;
                if (customScale >= 0.49f) return sl::DLSSMode::eMaxPerformance;
                return sl::DLSSMode::eUltraPerformance;
            default:                            return sl::DLSSMode::eMaxQuality;
            }
        }

        sl::DLSSPreset ResolveDlssPreset(int userPreset, sl::DLSSPreset autoDefault)
        {
            switch (userPreset)
            {
            case 1:  return sl::DLSSPreset::ePresetK;
            case 2:  return sl::DLSSPreset::ePresetJ;
            case 3:  return sl::DLSSPreset::ePresetM;
            case 4:  return sl::DLSSPreset::ePresetL;
            default: return autoDefault;
            }
        }

        const char* kFsrReactiveComputeHlsl = R"HLSL(
cbuffer FsrReactiveParams : register(b0)
{
    uint  renderW;
    uint  renderH;
    uint  prevRenderW;
    uint  prevRenderH;
    uint  depthInverted;
    uint  hasPrev;
    float nearPlane;
    float farPlane;
    float emaAlpha;
    float invHistW;
    float invHistH;
};

Texture2D<float4>   gCurColor    : register(t0);
Texture2D<float>    gCurDepth    : register(t1);
Texture2D<float2>   gCurMvec     : register(t2);
Texture2D<float4>   gPrevHistory : register(t3);
RWTexture2D<float4> gOutHistory  : register(u0);
RWTexture2D<float>  gOutReactive : register(u1);
SamplerState        gLinear      : register(s0);

float LinearizeDepth(float d)
{
    float n = nearPlane;
    float f = farPlane;
    float denom = (depthInverted != 0u)
        ? max(n + d * (f - n), 1e-5)
        : max(f - d * (f - n), 1e-5);
    return clamp((n * f) / denom, n, f);
}

float3 PerceptualColor(float3 c)
{
    return log2(1.0 + max(c, 0.0));
}

[numthreads(8, 8, 1)]
void CSMain(uint3 tid : SV_DispatchThreadID)
{
    int2 gid = int2(tid.xy);
    if (gid.x >= int(renderW) || gid.y >= int(renderH))
        return;

    float curD = gCurDepth.Load(int3(gid, 0));
    float curLogZ = log2(1.0 + LinearizeDepth(curD));
    float3 curC = PerceptualColor(gCurColor.Load(int3(gid, 0)).rgb);
    float4 curHist = float4(curC, curLogZ);

    if (hasPrev == 0u || prevRenderW != renderW || prevRenderH != renderH)
    {
        gOutHistory[gid] = curHist;
        gOutReactive[gid] = 0.0;
        return;
    }

    float2 mv = gCurMvec.Load(int3(gid, 0));
    float2 prevPxF = (float2(gid) + 0.5) + mv * float2(float(renderW), float(renderH));
    int2 prevPx = int2(floor(prevPxF));

    if (prevPxF.x < 0.0 || prevPxF.y < 0.0 || prevPxF.x >= float(renderW) || prevPxF.y >= float(renderH))
    {
        gOutHistory[gid] = curHist;
        gOutReactive[gid] = 0.0;
        return;
    }

    // 3x3 reprojected EMA history bounds absorb +/-0.5px Halton jitter while catching moving NPCs
    // even at 300-500 FPS (<0.2 px/frame) via a frame-rate-independent ~100 ms EMA window.
    float minPrevLogZ = 1e30;
    float maxPrevLogZ = -1e30;
    float3 minPrevC = float3(1e30, 1e30, 1e30);
    float3 maxPrevC = float3(-1e30, -1e30, -1e30);
    int2 maxCoord = int2(int(renderW) - 1, int(renderH) - 1);

    [unroll]
    for (int dy = -1; dy <= 1; ++dy)
    {
        [unroll]
        for (int dx = -1; dx <= 1; ++dx)
        {
            int2 p = clamp(prevPx + int2(dx, dy), int2(0, 0), maxCoord);
            float4 h = gPrevHistory.Load(int3(p, 0));
            minPrevLogZ = min(minPrevLogZ, h.a);
            maxPrevLogZ = max(maxPrevLogZ, h.a);
            minPrevC = min(minPrevC, h.rgb);
            maxPrevC = max(maxPrevC, h.rgb);
        }
    }

    // Sub-pixel bilinear advection clamped to [0.5, renderSize - 0.5] inside the display-sized history texture.
    float2 clampedPrevPxF = clamp(prevPxF, float2(0.5, 0.5), float2(float(renderW) - 0.5, float(renderH) - 0.5));
    float4 prevCenter = gPrevHistory.SampleLevel(gLinear, clampedPrevPxF * float2(invHistW, invHistH), 0);

    // 1. Dynamic depth discrepancy (leading-edge foreground occlusion + trailing-edge reveal)
    float closeDiff = max(0.0, minPrevLogZ - curLogZ);
    float farDiff   = max(0.0, curLogZ - maxPrevLogZ);
    float depthReactive = smoothstep(0.08, 0.24, max(closeDiff, farDiff));

    // 2. Interior dynamic motion mismatch (animated limbs/armor inside NPC silhouette)
    float3 boxExtent = maxPrevC - minPrevC;
    float3 pad = boxExtent * 0.15 + float3(0.05, 0.05, 0.05);
    float3 outDist = max(float3(0.0, 0.0, 0.0), curC - (maxPrevC + pad))
                   + max(float3(0.0, 0.0, 0.0), (minPrevC - pad) - curC);
    float colorReactive = smoothstep(0.05, 0.22, length(outDist)) * 0.95;

    float reactive = clamp(max(depthReactive, colorReactive), 0.0, 0.95);

    gOutHistory[gid] = lerp(prevCenter, curHist, emaAlpha);
    gOutReactive[gid] = reactive;
}
)HLSL";

        const char* kUpPostComputeHlsl = R"HLSL(
cbuffer PostParams : register(b0)
{
    uint  displayW;
    uint  displayH;
    uint  renderW;
    uint  renderH;
    uint  encodeSrgb;
    uint  debugView;
    float scaleU;
    float scaleV;
};

Texture2D<float4>   gUpscaled : register(t0);
Texture2D<float4>   gColorIn  : register(t1);
Texture2D<float>    gDepthIn  : register(t2);
Texture2D<float2>   gMvecIn   : register(t3);
RWTexture2D<float4> gOut      : register(u0);
SamplerState        gLinear   : register(s0);

float3 EncodeOut(float3 lin)
{
    float3 c = max(lin, 0.0);
    c = (c < 65504.0) ? c : 65504.0;
    return (encodeSrgb != 0u) ? pow(c, 1.0 / 2.2) : c;
}

[numthreads(8, 8, 1)]
void CSMain(uint3 tid : SV_DispatchThreadID)
{
    if (tid.x >= displayW || tid.y >= displayH)
        return;

    float2 uvFull = (float2(tid.xy) + 0.5) / float2(displayW, displayH);
    float2 uvRender = clamp(uvFull, 0.0, 1.0) * float2(scaleU, scaleV);
    float2 maxValidUv = (float2(renderW, renderH) - 0.5) / float2(displayW, displayH);
    uvRender = min(uvRender, maxValidUv);

    if (debugView == 0u)
    {
        float3 up = gUpscaled.Load(int3(tid.xy, 0)).rgb;
        gOut[tid.xy] = float4(EncodeOut(up), 1.0);
        return;
    }
    if (debugView == 1u)
    {
        uint splitX = displayW / 2u;
        if (tid.x == splitX || tid.x + 1u == splitX)
        {
            gOut[tid.xy] = float4(1.0, 1.0, 1.0, 1.0);
            return;
        }
        float3 col = (tid.x < splitX)
            ? gColorIn.SampleLevel(gLinear, uvRender, 0).rgb
            : gUpscaled.Load(int3(tid.xy, 0)).rgb;
        gOut[tid.xy] = float4(EncodeOut(col), 1.0);
        return;
    }
    if (debugView == 2u)
    {
        float3 raw = gColorIn.SampleLevel(gLinear, uvRender, 0).rgb;
        gOut[tid.xy] = float4(EncodeOut(raw), 1.0);
        return;
    }
    if (debugView == 3u)
    {
        int2 rPx = min(int2(uvFull * float2(renderW, renderH)), int2(renderW - 1u, renderH - 1u));
        float2 mv = gMvecIn.Load(int3(rPx, 0));
        float2 px = mv * float2(renderW, renderH);
        float2 v = clamp(px / 12.0, -1.0, 1.0);
        float3 c = float3(0.06, 0.06, 0.08);
        c += max(v.x, 0.0) * float3(1.0, 0.15, 0.05);
        c += max(-v.x, 0.0) * float3(0.05, 0.85, 1.0);
        c += max(v.y, 0.0) * float3(0.10, 1.0, 0.20);
        c += max(-v.y, 0.0) * float3(0.95, 0.10, 0.90);
        gOut[tid.xy] = float4(saturate(c), 1.0);
        return;
    }
    int2 rPx = min(int2(uvFull * float2(renderW, renderH)), int2(renderW - 1u, renderH - 1u));
    float d = gDepthIn.Load(int3(rPx, 0));
    float3 dc = (d <= 1e-6) ? float3(0.02, 0.12, 0.38) : pow(saturate(d), 0.15).xxx;
    gOut[tid.xy] = float4(dc, 1.0);
}
)HLSL";

        sl::float4x4 ToSlMat(const float m[16])
        {
            sl::float4x4 r{};
            r[0] = sl::float4(m[0], m[1], m[2], m[3]);
            r[1] = sl::float4(m[4], m[5], m[6], m[7]);
            r[2] = sl::float4(m[8], m[9], m[10], m[11]);
            r[3] = sl::float4(m[12], m[13], m[14], m[15]);
            return r;
        }
    }

    D3D12StreamlinePresenter::~D3D12StreamlinePresenter()
    {
        Shutdown(nullptr);
    }

    bool D3D12StreamlinePresenter::IsDisplayHdrActive(HWND hwnd)
    {
        HMONITOR mon = hwnd ? MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST) : nullptr;
        if (!mon) return false;
        Microsoft::WRL::ComPtr<IDXGIFactory4> f;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&f)))) return false;
        Microsoft::WRL::ComPtr<IDXGIAdapter1> ad;
        for (UINT i = 0; f->EnumAdapters1(i, &ad) != DXGI_ERROR_NOT_FOUND; ++i, ad.Reset())
        {
            Microsoft::WRL::ComPtr<IDXGIOutput> out;
            for (UINT j = 0; ad->EnumOutputs(j, &out) != DXGI_ERROR_NOT_FOUND; ++j, out.Reset())
            {
                Microsoft::WRL::ComPtr<IDXGIOutput6> out6;
                if (SUCCEEDED(out.As(&out6)))
                {
                    DXGI_OUTPUT_DESC1 desc{};
                    if (SUCCEEDED(out6->GetDesc1(&desc)) && desc.Monitor == mon)
                        return desc.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
                }
            }
        }
        return false;
    }

    bool D3D12StreamlinePresenter::InitStreamline(const std::wstring& pluginDir)
    {
        if (m_slInitialized)
            return true;

        std::wstring dllPath = pluginDir + L"\\sl.interposer.dll";
        if (!std::filesystem::exists(dllPath))
        {
            std::wstring subPath = pluginDir + L"\\streamline\\sl.interposer.dll";
            if (std::filesystem::exists(subPath))
                dllPath = subPath;
        }

        m_slModule = LoadLibraryW(dllPath.c_str());
        if (!m_slModule)
        {
            omwhdr::LogWarn("[SL] sl.interposer.dll not found (%ls); running D3D12 HDR10 without DLSS-G", dllPath.c_str());
            return false;
        }

        auto loadFn = [&](auto& dst, const char* name) {
            dst = reinterpret_cast<std::remove_reference_t<decltype(dst)>>(GetProcAddress(m_slModule, name));
            return dst != nullptr;
        };

        bool ok =
            loadFn(g_sl.init, "slInit") &&
            loadFn(g_sl.shutdown, "slShutdown") &&
            loadFn(g_sl.setD3DDevice, "slSetD3DDevice") &&
            loadFn(g_sl.upgradeInterface, "slUpgradeInterface") &&
            loadFn(g_sl.getNativeInterface, "slGetNativeInterface") &&
            loadFn(g_sl.isFeatureSupported, "slIsFeatureSupported") &&
            loadFn(g_sl.getFeatureFunction, "slGetFeatureFunction") &&
            loadFn(g_sl.getNewFrameToken, "slGetNewFrameToken") &&
            loadFn(g_sl.setConstants, "slSetConstants") &&
            loadFn(g_sl.setTagForFrame, "slSetTagForFrame") &&
            loadFn(g_sl.evaluateFeature, "slEvaluateFeature") &&
            loadFn(g_sl.freeResources, "slFreeResources");

        if (!ok)
        {
            omwhdr::LogError("[SL] Failed to resolve core exports from sl.interposer.dll");
            return false;
        }

        std::wstring slDir = std::filesystem::path(dllPath).parent_path().wstring();
        const wchar_t* paths[1] = { slDir.c_str() };
        const sl::Feature features[] = { sl::kFeaturePCL, sl::kFeatureReflex, sl::kFeatureDLSS, sl::kFeatureDLSS_G };

        sl::Preferences pref{};
        pref.showConsole = false;
        pref.logLevel = sl::LogLevel::eDefault;
        pref.pathsToPlugins = paths;
        pref.numPathsToPlugins = 1;
        pref.pathToLogsAndData = slDir.c_str();
        pref.logMessageCallback = SlLogCallback;
        pref.flags =
            sl::PreferenceFlags::eUseManualHooking |
            sl::PreferenceFlags::eUseFrameBasedResourceTagging |
            sl::PreferenceFlags::eDisableCLStateTracking |
            sl::PreferenceFlags::eUseDXGIFactoryProxy;
        pref.featuresToLoad = features;
        pref.numFeaturesToLoad = static_cast<uint32_t>(std::size(features));
        pref.engine = sl::EngineType::eCustom;
        pref.engineVersion = "0.51.0";
        pref.projectId = "7a4e6b21-8f30-4c9a-91d2-5b8e3f4a1c02";
        pref.renderAPI = sl::RenderAPI::eD3D12;

        sl::Result res = g_sl.init(pref, sl::kSDKVersion);
        if (res != sl::Result::eOk)
        {
            omwhdr::LogError("[SL] slInit failed (result=%d)", static_cast<int>(res));
            return false;
        }

        m_slInitialized = true;
        omwhdr::LogInfo("[SL] Streamline SDK initialized (manual hooking, D3D12, plugins=%ls)", slDir.c_str());
        return true;
    }

    bool D3D12StreamlinePresenter::InitFidelityFX(const std::wstring& pluginDir)
    {
        if (m_fsr3Initialized && m_ffxModule)
            return true;

        std::wstring ffxDir = pluginDir + L"\\fidelityfx";
        std::wstring loaderPath = ffxDir + L"\\amd_fidelityfx_loader_dx12.dll";
        if (!std::filesystem::exists(loaderPath))
        {
            ffxDir = pluginDir;
            loaderPath = pluginDir + L"\\amd_fidelityfx_loader_dx12.dll";
        }
        if (!std::filesystem::exists(loaderPath))
        {
            omwhdr::LogWarn("[FSR3] amd_fidelityfx_loader_dx12.dll not found under %ls", pluginDir.c_str());
            return false;
        }

        m_ffxModule = LoadLibraryExW(loaderPath.c_str(), nullptr,
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        if (!m_ffxModule)
        {
            omwhdr::LogError("[FSR3] LoadLibraryExW(%ls) failed (err=%lu)", loaderPath.c_str(), GetLastError());
            return false;
        }

        g_ffx.createContext  = reinterpret_cast<PfnFfxCreateContext>(GetProcAddress(m_ffxModule, "ffxCreateContext"));
        g_ffx.destroyContext = reinterpret_cast<PfnFfxDestroyContext>(GetProcAddress(m_ffxModule, "ffxDestroyContext"));
        g_ffx.configure      = reinterpret_cast<PfnFfxConfigure>(GetProcAddress(m_ffxModule, "ffxConfigure"));
        g_ffx.query          = reinterpret_cast<PfnFfxQuery>(GetProcAddress(m_ffxModule, "ffxQuery"));
        g_ffx.dispatch       = reinterpret_cast<PfnFfxDispatch>(GetProcAddress(m_ffxModule, "ffxDispatch"));

        if (!g_ffx.createContext || !g_ffx.destroyContext || !g_ffx.configure || !g_ffx.query || !g_ffx.dispatch)
        {
            omwhdr::LogError("[FSR3] Missing FidelityFX API exports in amd_fidelityfx_loader_dx12.dll");
            FreeLibrary(m_ffxModule);
            m_ffxModule = nullptr;
            return false;
        }

        ffxConfigureDescGlobalDebug dbg{};
        dbg.header.type = FFX_API_CONFIGURE_DESC_TYPE_GLOBALDEBUG;
        dbg.effectId = FFX_API_EFFECT_ID_FRAMEGENERATION;
        dbg.fpMessage = FfxLogCallback;
        dbg.debugLevel = FFX_API_CONFIGURE_GLOBALDEBUG_LEVEL_WARNINGS;
        g_ffx.configure(nullptr, &dbg.header);

        m_fsr3Initialized = true;
        m_fsrSrSupported = std::filesystem::exists(ffxDir + L"\\amd_fidelityfx_upscaler_dx12.dll");
        omwhdr::LogInfo("[FSR3] AMD FidelityFX loader initialized (%ls | FSR-FG=YES | FSR-SR=%s)",
            ffxDir.c_str(), m_fsrSrSupported ? "YES" : "NO");
        return true;
    }

    bool D3D12StreamlinePresenter::CreateDeviceAndQueue(LUID glLuid, bool haveGlLuid, bool useStreamline)
    {
        if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&m_nativeFactory))))
        {
            omwhdr::LogError("[D3D12] CreateDXGIFactory2 failed");
            return false;
        }

        // Check tearing support
        Microsoft::WRL::ComPtr<IDXGIFactory5> f5;
        if (SUCCEEDED(m_nativeFactory.As(&f5)))
        {
            BOOL tear = FALSE;
            if (SUCCEEDED(f5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tear, sizeof(tear))))
                m_allowTearing = (tear == TRUE);
        }

        Microsoft::WRL::ComPtr<IDXGIAdapter1> chosenAdapter;
        DXGI_ADAPTER_DESC1 chosenDesc{};
        for (UINT i = 0; ; ++i)
        {
            Microsoft::WRL::ComPtr<IDXGIAdapter1> ad;
            if (m_nativeFactory->EnumAdapters1(i, &ad) == DXGI_ERROR_NOT_FOUND)
                break;
            DXGI_ADAPTER_DESC1 desc{};
            if (FAILED(ad->GetDesc1(&desc)) || (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
                continue;
            if (haveGlLuid && desc.AdapterLuid.LowPart == glLuid.LowPart && desc.AdapterLuid.HighPart == glLuid.HighPart)
            {
                chosenAdapter = ad;
                chosenDesc = desc;
                break;
            }
            if (!chosenAdapter)
            {
                chosenAdapter = ad;
                chosenDesc = desc;
            }
        }

        if (!chosenAdapter)
        {
            omwhdr::LogError("[D3D12] No hardware DXGI adapter found");
            return false;
        }

        omwhdr::LogInfo("[D3D12] Selected adapter: '%ls' (Vendor=0x%04X, LUID=0x%08X:%08X)",
            chosenDesc.Description, chosenDesc.VendorId, chosenDesc.AdapterLuid.HighPart, chosenDesc.AdapterLuid.LowPart);

        if (m_slInitialized)
        {
            sl::AdapterInfo info{};
            info.deviceLUID = reinterpret_cast<uint8_t*>(&chosenDesc.AdapterLuid);
            info.deviceLUIDSizeInBytes = sizeof(LUID);
            sl::Result dlssSrRes = g_sl.isFeatureSupported(sl::kFeatureDLSS, info);
            sl::Result dlssgRes  = g_sl.isFeatureSupported(sl::kFeatureDLSS_G, info);
            sl::Result reflexRes = g_sl.isFeatureSupported(sl::kFeatureReflex, info);
            m_dlssSrSupported = (dlssSrRes == sl::Result::eOk);
            m_dlssGSupported  = useStreamline && (dlssgRes == sl::Result::eOk);
            m_reflexSupported = useStreamline && (reflexRes == sl::Result::eOk);
            omwhdr::LogInfo("[SL] Feature support on adapter: DLSS-SR=%s (res=%d), DLSS-G=%s (res=%d), Reflex=%s (res=%d)",
                m_dlssSrSupported ? "YES" : "NO", static_cast<int>(dlssSrRes),
                m_dlssGSupported  ? "YES" : "NO", static_cast<int>(dlssgRes),
                m_reflexSupported ? "YES" : "NO", static_cast<int>(reflexRes));
        }

        if (FAILED(D3D12CreateDevice(chosenAdapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&m_nativeDevice))))
        {
            omwhdr::LogError("[D3D12] D3D12CreateDevice failed");
            return false;
        }

        m_proxyDevice = m_nativeDevice.Get();
        m_proxyFactory = m_nativeFactory.Get();

        if (m_slInitialized)
        {
            if (g_sl.setD3DDevice(m_nativeDevice.Get()) != sl::Result::eOk)
            {
                omwhdr::LogError("[SL] slSetD3DDevice failed");
                m_dlssGSupported = false;
                m_dlssSrSupported = false;
            }
            else
            {
                if (useStreamline)
                {
                    void* pDev = m_nativeDevice.Get();
                    if (g_sl.upgradeInterface(&pDev) == sl::Result::eOk)
                        m_proxyDevice = static_cast<ID3D12Device*>(pDev);
                    else
                        omwhdr::LogWarn("[SL] slUpgradeInterface(ID3D12Device) failed");

                    void* pFac = m_nativeFactory.Get();
                    if (g_sl.upgradeInterface(&pFac) == sl::Result::eOk)
                        m_proxyFactory = static_cast<IDXGIFactory4*>(pFac);
                    else
                        omwhdr::LogWarn("[SL] slUpgradeInterface(IDXGIFactory4) failed");
                }

                // Resolve DLSS-SR functions (works in BOTH DLSS-G and FSR3-FG modes!)
                if (m_dlssSrSupported)
                {
                    void* f1 = nullptr; void* f2 = nullptr; void* f3 = nullptr;
                    g_sl.getFeatureFunction(sl::kFeatureDLSS, "slDLSSSetOptions", f1);
                    g_sl.getFeatureFunction(sl::kFeatureDLSS, "slDLSSGetOptimalSettings", f2);
                    g_sl.getFeatureFunction(sl::kFeatureDLSS, "slDLSSGetState", f3);
                    g_sl.dlssSetOptions = reinterpret_cast<PFun_slDLSSSetOptions*>(f1);
                    g_sl.dlssGetOptimalSettings = reinterpret_cast<PFun_slDLSSGetOptimalSettings*>(f2);
                    g_sl.dlssGetState = reinterpret_cast<PFun_slDLSSGetState*>(f3);
                    if (!g_sl.dlssSetOptions)
                    {
                        omwhdr::LogWarn("[SL] Missing DLSS-SR feature functions");
                        m_dlssSrSupported = false;
                    }
                }

                // Resolve DLSS-G & Reflex functions when Streamline owns swapchain
                if (useStreamline && m_dlssGSupported)
                {
                    void* f1 = nullptr; void* f2 = nullptr;
                    g_sl.getFeatureFunction(sl::kFeatureDLSS_G, "slDLSSGSetOptions", f1);
                    g_sl.getFeatureFunction(sl::kFeatureDLSS_G, "slDLSSGGetState", f2);
                    g_sl.dlssgSetOptions = reinterpret_cast<PFun_slDLSSGSetOptions*>(f1);
                    g_sl.dlssgGetState = reinterpret_cast<PFun_slDLSSGGetState*>(f2);
                    if (!g_sl.dlssgSetOptions || !g_sl.dlssgGetState)
                    {
                        omwhdr::LogWarn("[SL] Missing DLSS-G feature functions");
                        m_dlssGSupported = false;
                    }
                }
                if (useStreamline && m_reflexSupported)
                {
                    void* f1 = nullptr; void* f2 = nullptr; void* f3 = nullptr;
                    g_sl.getFeatureFunction(sl::kFeatureReflex, "slReflexSetOptions", f1);
                    g_sl.getFeatureFunction(sl::kFeatureReflex, "slReflexSleep", f2);
                    g_sl.getFeatureFunction(sl::kFeatureReflex, "slReflexGetState", f3);
                    g_sl.reflexSetOptions = reinterpret_cast<PFun_slReflexSetOptions*>(f1);
                    g_sl.reflexSleep = reinterpret_cast<PFun_slReflexSleep*>(f2);
                    g_sl.reflexGetState = reinterpret_cast<PFun_slReflexGetState*>(f3);
                }
                if (useStreamline)
                {
                    void* f1 = nullptr; void* f2 = nullptr;
                    g_sl.getFeatureFunction(sl::kFeaturePCL, "slPCLSetMarker", f1);
                    g_sl.getFeatureFunction(sl::kFeaturePCL, "slPCLSetOptions", f2);
                    g_sl.pclSetMarker = reinterpret_cast<PFun_slPCLSetMarker*>(f1);
                    g_sl.pclSetOptions = reinterpret_cast<PFun_slPCLSetOptions*>(f2);
                }
            }
        }

        // Create Command Queue via PROXY device when Streamline owns swapchain (native device for FSR3 swapchain)
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        qd.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
        if (FAILED(m_proxyDevice->CreateCommandQueue(&qd, IID_PPV_ARGS(&m_cmdQueue))))
        {
            omwhdr::LogError("[D3D12] CreateCommandQueue failed");
            return false;
        }

        for (uint32_t i = 0; i < kBufferCount; ++i)
        {
            if (FAILED(m_nativeDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&m_cmdAllocators[i]))))
                return false;
        }
        if (FAILED(m_nativeDevice->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_cmdAllocators[0].Get(), nullptr, IID_PPV_ARGS(&m_cmdList))))
            return false;
        m_cmdList->Close();

        for (uint32_t i = 0; i < kUpRingSize; ++i)
        {
            if (FAILED(m_nativeDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&m_upCmdAllocators[i]))))
                return false;
        }
        if (FAILED(m_nativeDevice->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_upCmdAllocators[0].Get(), nullptr, IID_PPV_ARGS(&m_upCmdList))))
            return false;
        m_upCmdList->Close();

        if (FAILED(m_nativeDevice->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_fence))))
            return false;
        m_fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!m_fenceEvent) return false;

        return true;
    }

    bool D3D12StreamlinePresenter::CreateChildWindowAndSwapchain(HWND /*parentHwnd*/, int width, int height, bool hdrDisplayActive)
    {
        if (!m_childHwnd)
            return false;

        DXGI_SWAP_CHAIN_DESC1 scDesc{};
        scDesc.Width = static_cast<UINT>(width);
        scDesc.Height = static_cast<UINT>(height);
        // DLSS-G HDR requirement (Section 11.0): R10G10B10A2_UNORM + HDR10 PQ BT.2020 (NOT FP16 scRGB!)
        scDesc.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
        scDesc.SampleDesc.Count = 1;
        scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        scDesc.BufferCount = kBufferCount;
        scDesc.Scaling = DXGI_SCALING_STRETCH;
        scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        scDesc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        scDesc.Flags = m_allowTearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;

        if (m_activeBackend == 2 && m_fsr3Initialized)
        {
            IDXGISwapChain4* rawSc4 = nullptr;
            ffxCreateContextDescFrameGenerationSwapChainForHwndDX12 scCreate{};
            scCreate.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_FOR_HWND_DX12;
            scCreate.swapchain = &rawSc4;
            scCreate.hwnd = m_childHwnd;
            scCreate.desc = &scDesc;
            scCreate.fullscreenDesc = nullptr;
            scCreate.dxgiFactory = m_nativeFactory.Get();
            scCreate.gameQueue = m_cmdQueue.Get();

            ffxCreateContextDescFrameGenerationSwapChainVersionDX12 scVer{};
            scVer.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_VERSION_DX12;
            scVer.version = FFX_FRAMEGENERATION_SWAPCHAIN_DX12_VERSION;
            scCreate.header.pNext = &scVer.header;

            ffxReturnCode_t rc = g_ffx.createContext(&m_ffxSwapChainCtx, &scCreate.header, nullptr);
            if (rc != FFX_API_RETURN_OK || !rawSc4)
            {
                omwhdr::LogError("[FSR3] Failed to create FSR3 FrameGen swapchain (rc=%u)", rc);
                return false;
            }
            m_proxySwapChain.Attach(rawSc4);
            m_nativeFactory->MakeWindowAssociation(m_childHwnd, DXGI_MWA_NO_ALT_ENTER);
        }
        else
        {
            Microsoft::WRL::ComPtr<IDXGISwapChain1> sc1;
            HRESULT hr = m_proxyFactory->CreateSwapChainForHwnd(
                m_cmdQueue.Get(), m_childHwnd, &scDesc, nullptr, nullptr, &sc1);
            if (FAILED(hr))
            {
                omwhdr::LogError("[D3D12] CreateSwapChainForHwnd failed (hr=0x%08X)", static_cast<unsigned>(hr));
                return false;
            }

            m_proxyFactory->MakeWindowAssociation(m_childHwnd, DXGI_MWA_NO_ALT_ENTER);

            if (FAILED(sc1.As(&m_proxySwapChain)))
            {
                omwhdr::LogError("[D3D12] QI IDXGISwapChain3 failed");
                return false;
            }
        }

        m_hdrColorSpaceActive = hdrDisplayActive;
        DXGI_COLOR_SPACE_TYPE cs = hdrDisplayActive
            ? DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020
            : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
        HRESULT hr = m_proxySwapChain->SetColorSpace1(cs);
        omwhdr::LogInfo("[D3D12] Created HDR10/%s swapchain (%dx%d, R10G10B10A2, colorSpace=%s, hr=0x%08X)",
            (m_activeBackend == 2) ? "FSR3-FG" : "DLSS-G",
            width, height, hdrDisplayActive ? "HDR10 PQ BT.2020" : "SDR sRGB", static_cast<unsigned>(hr));

        // Descriptor heaps: 5 RTVs (3 backbuffers + 1 hudlessHdr10 + 1 uiAlpha), 2 SRVs (scene + ui)
        D3D12_DESCRIPTOR_HEAP_DESC rtvDesc{};
        rtvDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        rtvDesc.NumDescriptors = kBufferCount + 2;
        if (FAILED(m_nativeDevice->CreateDescriptorHeap(&rtvDesc, IID_PPV_ARGS(&m_rtvHeap))))
            return false;
        m_rtvStride = m_nativeDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

        D3D12_DESCRIPTOR_HEAP_DESC srvDesc{};
        srvDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        srvDesc.NumDescriptors = 4;
        srvDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(m_nativeDevice->CreateDescriptorHeap(&srvDesc, IID_PPV_ARGS(&m_srvHeap))))
            return false;
        m_srvStride = m_nativeDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

        D3D12_CPU_DESCRIPTOR_HANDLE rtvH = m_rtvHeap->GetCPUDescriptorHandleForHeapStart();
        for (uint32_t i = 0; i < kBufferCount; ++i)
        {
            if (FAILED(m_proxySwapChain->GetBuffer(i, IID_PPV_ARGS(&m_backBuffers[i]))))
                return false;
            m_nativeDevice->CreateRenderTargetView(m_backBuffers[i].Get(), nullptr, rtvH);
            rtvH.ptr += m_rtvStride;
        }

        // Create internal HUD-less HDR10 target & UI Alpha target for DLSS-G UI separation
        D3D12_HEAP_PROPERTIES defaultHeap{};
        defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;

        auto makeRt = [&](DXGI_FORMAT fmt, D3D12_RESOURCE_STATES initState, Microsoft::WRL::ComPtr<ID3D12Resource>& outRes, D3D12_CPU_DESCRIPTOR_HANDLE h) -> bool {
            D3D12_RESOURCE_DESC rd{};
            rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            rd.Width = static_cast<UINT64>(width);
            rd.Height = static_cast<UINT>(height);
            rd.DepthOrArraySize = 1;
            rd.MipLevels = 1;
            rd.Format = fmt;
            rd.SampleDesc.Count = 1;
            rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
            if (FAILED(m_nativeDevice->CreateCommittedResource(
                    &defaultHeap, D3D12_HEAP_FLAG_NONE, &rd,
                    initState, nullptr, IID_PPV_ARGS(&outRes))))
                return false;
            m_nativeDevice->CreateRenderTargetView(outRes.Get(), nullptr, h);
            return true;
        };

        const D3D12_RESOURCE_STATES hudlessInitState = (m_activeBackend == 2)
            ? (D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
            : D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        if (!makeRt(DXGI_FORMAT_R10G10B10A2_UNORM, hudlessInitState, m_hudlessHdr10, rtvH)) return false;
        rtvH.ptr += m_rtvStride;
        if (!makeRt(DXGI_FORMAT_R8_UNORM, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, m_uiAlphaTex, rtvH)) return false;

        // Create AMD FSR 3.1 Frame Generation context when FSR3 backend is active
        if (m_activeBackend == 2 && m_fsr3Initialized)
        {
            LARGE_INTEGER freq{};
            QueryPerformanceFrequency(&freq);
            m_qpcFreq = static_cast<uint64_t>(freq.QuadPart);
            m_lastFrameTimeQpc = 0;
            m_fsrFrameId = 0;
            if (!EnsureFsrFgContext(true, hdrDisplayActive))
                return false;
        }

        // Enable Reflex Low Latency + query DLSS-G capabilities
        if (m_activeBackend == 1 && m_slInitialized)
        {
            if (g_sl.reflexSetOptions)
            {
                sl::ReflexOptions ro{};
                ro.mode = sl::ReflexMode::eLowLatencyWithBoost;
                g_sl.reflexSetOptions(ro);
            }
            if (m_dlssGSupported && g_sl.dlssgGetState)
            {
                sl::ViewportHandle vp(0);
                sl::DLSSGState st{};
                if (g_sl.dlssgGetState(vp, st, nullptr) == sl::Result::eOk)
                {
                    m_maxFramesToGen = (st.numFramesToGenerateMax >= 1) ? st.numFramesToGenerateMax : 1;
                    m_dynamicMfgSupported = (st.bIsDynamicMFGSupported == sl::Boolean::eTrue);
                    omwhdr::LogInfo("[SL] DLSS-G ready: maxMultiplier=%ux (numFramesToGenerateMax=%u), dynamicMFG=%d, vsyncAvail=%d",
                        m_maxFramesToGen + 1, m_maxFramesToGen,
                        m_dynamicMfgSupported ? 1 : 0,
                        st.bIsVsyncSupportAvailable == sl::Boolean::eTrue ? 1 : 0);
                }
            }
        }

        return true;
    }

    bool D3D12StreamlinePresenter::CreatePipelineAndDescriptors()
    {
        Microsoft::WRL::ComPtr<ID3DBlob> vsBlob, psBlob, errBlob;
        if (FAILED(D3DCompile(kCompositeHlsl, std::strlen(kCompositeHlsl), "composite", nullptr, nullptr,
                "VSMain", "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &vsBlob, &errBlob)))
        {
            omwhdr::LogError("[D3D12] VS compile failed: %s", errBlob ? static_cast<const char*>(errBlob->GetBufferPointer()) : "?");
            return false;
        }
        if (FAILED(D3DCompile(kCompositeHlsl, std::strlen(kCompositeHlsl), "composite", nullptr, nullptr,
                "PSMain", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &psBlob, &errBlob)))
        {
            omwhdr::LogError("[D3D12] PS compile failed: %s", errBlob ? static_cast<const char*>(errBlob->GetBufferPointer()) : "?");
            return false;
        }

        D3D12_DESCRIPTOR_RANGE srvRange{};
        srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srvRange.NumDescriptors = 4;
        srvRange.BaseShaderRegister = 0;

        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.ShaderRegister = 0;
        params[0].Constants.Num32BitValues = 6;
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable.NumDescriptorRanges = 1;
        params[1].DescriptorTable.pDescriptorRanges = &srvRange;
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        D3D12_STATIC_SAMPLER_DESC samp{};
        samp.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
        samp.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samp.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samp.ShaderRegister = 0;
        samp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        D3D12_ROOT_SIGNATURE_DESC rsd{};
        rsd.NumParameters = 2;
        rsd.pParameters = params;
        rsd.NumStaticSamplers = 1;
        rsd.pStaticSamplers = &samp;

        Microsoft::WRL::ComPtr<ID3DBlob> sigBlob;
        if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, &errBlob)))
            return false;
        if (FAILED(m_nativeDevice->CreateRootSignature(0, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(), IID_PPV_ARGS(&m_rootSig))))
            return false;

        D3D12_GRAPHICS_PIPELINE_STATE_DESC pso{};
        pso.pRootSignature = m_rootSig.Get();
        pso.VS = { vsBlob->GetBufferPointer(), vsBlob->GetBufferSize() };
        pso.PS = { psBlob->GetBufferPointer(), psBlob->GetBufferSize() };
        pso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        pso.BlendState.RenderTarget[1].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        pso.BlendState.RenderTarget[2].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        pso.SampleMask = UINT_MAX;
        pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pso.NumRenderTargets = 3;
        pso.RTVFormats[0] = DXGI_FORMAT_R10G10B10A2_UNORM;
        pso.RTVFormats[1] = DXGI_FORMAT_R10G10B10A2_UNORM;
        pso.RTVFormats[2] = DXGI_FORMAT_R8_UNORM;
        pso.SampleDesc.Count = 1;

        if (FAILED(m_nativeDevice->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&m_pso))))
        {
            omwhdr::LogError("[D3D12] CreateGraphicsPipelineState failed");
            return false;
        }
        return true;
    }

    bool D3D12StreamlinePresenter::CreateUpscalerComputePipeline()
    {
        Microsoft::WRL::ComPtr<ID3DBlob> csBlob, errBlob;
        if (FAILED(D3DCompile(kUpPostComputeHlsl, std::strlen(kUpPostComputeHlsl), "up_post_cs",
                nullptr, nullptr, "CSMain", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &csBlob, &errBlob)))
        {
            omwhdr::LogError("[D3D12] Upscaler PostCS compile failed: %s",
                errBlob ? static_cast<const char*>(errBlob->GetBufferPointer()) : "?");
            return false;
        }

        D3D12_DESCRIPTOR_RANGE ranges[2]{};
        ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        ranges[0].NumDescriptors = 4;
        ranges[0].BaseShaderRegister = 0;
        ranges[0].OffsetInDescriptorsFromTableStart = 0;

        ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        ranges[1].NumDescriptors = 1;
        ranges[1].BaseShaderRegister = 0;
        ranges[1].OffsetInDescriptorsFromTableStart = 4;

        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.ShaderRegister = 0;
        params[0].Constants.Num32BitValues = 8;
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable.NumDescriptorRanges = 2;
        params[1].DescriptorTable.pDescriptorRanges = ranges;
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        D3D12_STATIC_SAMPLER_DESC samp{};
        samp.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        samp.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samp.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samp.ShaderRegister = 0;
        samp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        D3D12_ROOT_SIGNATURE_DESC rsd{};
        rsd.NumParameters = 2;
        rsd.pParameters = params;
        rsd.NumStaticSamplers = 1;
        rsd.pStaticSamplers = &samp;

        Microsoft::WRL::ComPtr<ID3DBlob> sigBlob;
        if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, &errBlob)))
            return false;
        if (FAILED(m_nativeDevice->CreateRootSignature(0, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(), IID_PPV_ARGS(&m_upPostRootSig))))
            return false;

        D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
        pso.pRootSignature = m_upPostRootSig.Get();
        pso.CS = { csBlob->GetBufferPointer(), csBlob->GetBufferSize() };
        if (FAILED(m_nativeDevice->CreateComputePipelineState(&pso, IID_PPV_ARGS(&m_upPostPso))))
            return false;

        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.NumDescriptors = 5 * kUpRingSize;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(m_nativeDevice->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&m_upPostHeap))))
            return false;
        m_upPostDescStride = m_nativeDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        return true;
    }

    bool D3D12StreamlinePresenter::CreateSharedTextures(int width, int height, const GlProcs& gl)
    {
        if (!gl.glCreateMemoryObjectsEXT || !gl.glImportMemoryWin32HandleEXT || !gl.glTexStorageMem2DEXT)
        {
            omwhdr::LogError("[GL-D3D12] GL_EXT_memory_object_win32 is required for D3D12 zero-copy sharing");
            return false;
        }

        auto makeShared = [&](SharedTexturePair& pair, DXGI_FORMAT dxFmt, GLenum glFmt, bool allowUav, const char* label) -> bool {
            pair.dxgiFormat = dxFmt;
            pair.glInternalFormat = glFmt;

            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC rd{};
            rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            rd.Width = static_cast<UINT64>(width);
            rd.Height = static_cast<UINT>(height);
            rd.DepthOrArraySize = 1;
            rd.MipLevels = 1;
            rd.Format = dxFmt;
            rd.SampleDesc.Count = 1;
            rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS |
                       (allowUav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE);

            HRESULT hr = m_nativeDevice->CreateCommittedResource(
                &hp, D3D12_HEAP_FLAG_SHARED, &rd,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&pair.d3dTex));
            if (FAILED(hr))
            {
                omwhdr::LogError("[GL-D3D12] CreateCommittedResource(%s) failed (0x%08X)", label, static_cast<unsigned>(hr));
                return false;
            }

            hr = m_nativeDevice->CreateSharedHandle(pair.d3dTex.Get(), nullptr, GENERIC_ALL, nullptr, &pair.sharedHandle);
            if (FAILED(hr) || !pair.sharedHandle)
            {
                omwhdr::LogError("[GL-D3D12] CreateSharedHandle(%s) failed (0x%08X)", label, static_cast<unsigned>(hr));
                return false;
            }

            D3D12_RESOURCE_ALLOCATION_INFO allocInfo = m_nativeDevice->GetResourceAllocationInfo(0, 1, &rd);

            gl.glCreateMemoryObjectsEXT(1, &pair.glMemObj);
            if (gl.glMemoryObjectParameterivEXT)
            {
                GLint dedicated = GL_TRUE;
                gl.glMemoryObjectParameterivEXT(pair.glMemObj, GL_DEDICATED_MEMORY_OBJECT_EXT, &dedicated);
            }
            gl.glImportMemoryWin32HandleEXT(pair.glMemObj, allocInfo.SizeInBytes, GL_HANDLE_TYPE_D3D12_RESOURCE_EXT, pair.sharedHandle);

            GLint prevTex = 0, prevDrawFbo = 0;
            gl.glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);
            gl.glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &prevDrawFbo);

            gl.glGenTextures(1, &pair.glTex);
            gl.glBindTexture(GL_TEXTURE_2D, pair.glTex);
            gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_TILING_EXT, GL_OPTIMAL_TILING_EXT);
            gl.glTexStorageMem2DEXT(GL_TEXTURE_2D, 1, glFmt, width, height, pair.glMemObj, 0);
            gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

            gl.glGenFramebuffers(1, &pair.glFbo);
            gl.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, pair.glFbo);
            gl.glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, pair.glTex, 0);
            GLenum status = gl.glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER);

            gl.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(prevDrawFbo));
            gl.glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex));

            if (status != GL_FRAMEBUFFER_COMPLETE)
            {
                omwhdr::LogError("[GL-D3D12] Shared FBO(%s) incomplete: 0x%X", label, status);
                return false;
            }
            return true;
        };

        if (!makeShared(m_sharedScene, DXGI_FORMAT_R16G16B16A16_FLOAT, GL_RGBA16F, false, "scene")) return false;
        if (!makeShared(m_sharedUi,    DXGI_FORMAT_R8G8B8A8_UNORM,     GL_RGBA8,   false, "ui"))    return false;
        if (!makeShared(m_sharedDepth, DXGI_FORMAT_R32_FLOAT,          GL_R32F,    false, "depth")) return false;
        if (!makeShared(m_sharedMvec,  DXGI_FORMAT_R16G16_FLOAT,       GL_RG16F,   false, "mvec"))  return false;

        // Double-buffered shared GL <-> D3D12 upscaler ring (colorIn, depthIn, mvecIn, displayOut)
        for (uint32_t s = 0; s < kUpRingSize; ++s)
        {
            if (!makeShared(m_upSlots[s].colorIn,    DXGI_FORMAT_R16G16B16A16_FLOAT, GL_RGBA16F, false, "upColorIn"))    return false;
            if (!makeShared(m_upSlots[s].depthIn,    DXGI_FORMAT_R32_FLOAT,          GL_R32F,    false, "upDepthIn"))    return false;
            if (!makeShared(m_upSlots[s].mvecIn,     DXGI_FORMAT_R16G16_FLOAT,       GL_RG16F,   false, "upMvecIn"))     return false;
            if (!makeShared(m_upSlots[s].displayOut, DXGI_FORMAT_R16G16B16A16_FLOAT, GL_RGBA16F, true,  "upDisplayOut")) return false;
        }

        // Internal D3D12 UAV texture written by DLSS-SR / FSR 3.1.6
        {
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC rd{};
            rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            rd.Width = static_cast<UINT64>(width);
            rd.Height = static_cast<UINT>(height);
            rd.DepthOrArraySize = 1;
            rd.MipLevels = 1;
            rd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            rd.SampleDesc.Count = 1;
            rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            if (FAILED(m_nativeDevice->CreateCommittedResource(
                    &hp, D3D12_HEAP_FLAG_NONE, &rd,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&m_upscaledLinearOut))))
            {
                omwhdr::LogError("[D3D12] Failed to create m_upscaledLinearOut (%dx%d)", width, height);
                return false;
            }
        }

        // Populate descriptors for upscaler post-compute pass (5 per ring slot: t0..t3 + u0)
        D3D12_CPU_DESCRIPTOR_HANDLE upH = m_upPostHeap->GetCPUDescriptorHandleForHeapStart();
        for (uint32_t s = 0; s < kUpRingSize; ++s)
        {
            m_nativeDevice->CreateShaderResourceView(m_upscaledLinearOut.Get(), nullptr, upH);            upH.ptr += m_upPostDescStride;
            m_nativeDevice->CreateShaderResourceView(m_upSlots[s].colorIn.d3dTex.Get(), nullptr, upH);    upH.ptr += m_upPostDescStride;
            m_nativeDevice->CreateShaderResourceView(m_upSlots[s].depthIn.d3dTex.Get(), nullptr, upH);    upH.ptr += m_upPostDescStride;
            m_nativeDevice->CreateShaderResourceView(m_upSlots[s].mvecIn.d3dTex.Get(), nullptr, upH);     upH.ptr += m_upPostDescStride;
            m_nativeDevice->CreateUnorderedAccessView(m_upSlots[s].displayOut.d3dTex.Get(), nullptr, nullptr, upH); upH.ptr += m_upPostDescStride;
        }

        gl.glGenFramebuffers(1, &m_glReadFbo);

        // Bind SRVs for composite/debug shader: t0=scene, t1=ui, t2=depth, t3=mvec
        D3D12_CPU_DESCRIPTOR_HANDLE srvH = m_srvHeap->GetCPUDescriptorHandleForHeapStart();
        m_nativeDevice->CreateShaderResourceView(m_sharedScene.d3dTex.Get(), nullptr, srvH);
        srvH.ptr += m_srvStride;
        m_nativeDevice->CreateShaderResourceView(m_sharedUi.d3dTex.Get(), nullptr, srvH);
        srvH.ptr += m_srvStride;
        m_nativeDevice->CreateShaderResourceView(m_sharedDepth.d3dTex.Get(), nullptr, srvH);
        srvH.ptr += m_srvStride;
        m_nativeDevice->CreateShaderResourceView(m_sharedMvec.d3dTex.Get(), nullptr, srvH);

        omwhdr::LogInfo("[GL-D3D12] Created shared presenter + %ux upscaler textures (%dx%d)", kUpRingSize, width, height);
        return true;
    }

    void D3D12StreamlinePresenter::DestroySharedTextures(const GlProcs* gl)
    {
        if (gl && gl->glFinish)
            gl->glFinish();

        DestroyFsrReactiveResources(false);

        auto destroyOne = [&](SharedTexturePair& p) {
            if (gl)
            {
                if (p.glFbo && gl->glDeleteFramebuffers) gl->glDeleteFramebuffers(1, &p.glFbo);
                if (p.glTex && gl->glDeleteTextures) gl->glDeleteTextures(1, &p.glTex);
                if (p.glMemObj && gl->glDeleteMemoryObjectsEXT) gl->glDeleteMemoryObjectsEXT(1, &p.glMemObj);
            }
            p.glFbo = 0; p.glTex = 0; p.glMemObj = 0;
            if (p.sharedHandle) { CloseHandle(p.sharedHandle); p.sharedHandle = nullptr; }
            p.d3dTex.Reset();
        };
        destroyOne(m_sharedScene);
        destroyOne(m_sharedUi);
        destroyOne(m_sharedDepth);
        destroyOne(m_sharedMvec);
        for (uint32_t s = 0; s < kUpRingSize; ++s)
        {
            destroyOne(m_upSlots[s].colorIn);
            destroyOne(m_upSlots[s].depthIn);
            destroyOne(m_upSlots[s].mvecIn);
            destroyOne(m_upSlots[s].displayOut);
        }
        m_upscaledLinearOut.Reset();
        if (gl && m_glReadFbo && gl->glDeleteFramebuffers)
            gl->glDeleteFramebuffers(1, &m_glReadFbo);
        m_glReadFbo = 0;
    }

    void D3D12StreamlinePresenter::CreateUpscalerSemaphores(const GlProcs& gl)
    {
        m_upGpuSyncActive = false;
        if (!gl.glGenSemaphoresEXT || !gl.glImportSemaphoreWin32HandleEXT ||
            !gl.glSemaphoreParameterui64vEXT || !gl.glSignalSemaphoreEXT || !gl.glWaitSemaphoreEXT)
        {
            omwhdr::LogWarn("[GL-D3D12] GL_EXT_semaphore_win32 unavailable; upscaler using CPU sync fallback");
            return;
        }

        auto makePair = [&](Microsoft::WRL::ComPtr<ID3D12Fence>& fence, HANDLE& handle, GLuint& glSem) -> bool {
            if (FAILED(m_nativeDevice->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence))))
                return false;
            if (FAILED(m_nativeDevice->CreateSharedHandle(fence.Get(), nullptr, GENERIC_ALL, nullptr, &handle)) || !handle)
                return false;
            gl.glGenSemaphoresEXT(1, &glSem);
            if (!glSem) return false;
            if (gl.glGetError) while (gl.glGetError() != GL_NO_ERROR) {}
            gl.glImportSemaphoreWin32HandleEXT(glSem, GL_HANDLE_TYPE_D3D12_FENCE_EXT, handle);
            if (gl.glGetError)
            {
                GLenum err = gl.glGetError();
                if (err != GL_NO_ERROR)
                {
                    omwhdr::LogWarn("[GL-D3D12] glImportSemaphoreWin32HandleEXT error 0x%X", err);
                    return false;
                }
            }
            return true;
        };

        if (makePair(m_upGlToD3dFence, m_upGlToD3dHandle, m_upGlToD3dSem) &&
            makePair(m_upD3dToGlFence, m_upD3dToGlHandle, m_upD3dToGlSem))
        {
            m_upGlToD3dVal = 0;
            m_upD3dToGlVal = 0;
            m_upGpuSyncActive = true;
            m_upGpuSyncVerified = false;
            omwhdr::LogInfo("[GL-D3D12] Zero-stall GPU semaphore sync active for upscaler (2-slot ring)");
        }
        else
        {
            DestroyUpscalerSemaphores(&gl);
        }
    }

    void D3D12StreamlinePresenter::DestroyUpscalerSemaphores(const GlProcs* gl)
    {
        if (gl && gl->glDeleteSemaphoresEXT)
        {
            if (m_upGlToD3dSem) gl->glDeleteSemaphoresEXT(1, &m_upGlToD3dSem);
            if (m_upD3dToGlSem) gl->glDeleteSemaphoresEXT(1, &m_upD3dToGlSem);
        }
        m_upGlToD3dSem = 0;
        m_upD3dToGlSem = 0;
        if (m_upGlToD3dHandle) { CloseHandle(m_upGlToD3dHandle); m_upGlToD3dHandle = nullptr; }
        if (m_upD3dToGlHandle) { CloseHandle(m_upD3dToGlHandle); m_upD3dToGlHandle = nullptr; }
        m_upGlToD3dFence.Reset();
        m_upD3dToGlFence.Reset();
        m_upGlToD3dVal = 0;
        m_upD3dToGlVal = 0;
        m_upGpuSyncActive = false;
        m_upGpuSyncVerified = false;
    }

    bool D3D12StreamlinePresenter::EnsureFsrUpscalerContext(int displayW, int displayH, bool depthInverted)
    {
        if (!m_fsr3Initialized || !m_fsrSrSupported || !g_ffx.createContext)
            return false;
        if (m_ffxUpscaleCtx && m_ffxUpscaleDepthInv == depthInverted)
            return true;

        DestroyFsrUpscalerContext();

        ffxCreateContextDescUpscale upCreate{};
        upCreate.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
        upCreate.flags = FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE |
                         FFX_UPSCALE_ENABLE_AUTO_EXPOSURE |
                         (depthInverted ? FFX_UPSCALE_ENABLE_DEPTH_INVERTED : 0u);
        upCreate.maxRenderSize = { static_cast<uint32_t>(displayW), static_cast<uint32_t>(displayH) };
        upCreate.maxUpscaleSize = { static_cast<uint32_t>(displayW), static_cast<uint32_t>(displayH) };
        upCreate.fpMessage = FfxLogCallback;

        ffxCreateBackendDX12Desc dx12{};
        dx12.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
        dx12.device = m_nativeDevice.Get();
        upCreate.header.pNext = &dx12.header;

        ffxReturnCode_t rc = g_ffx.createContext(&m_ffxUpscaleCtx, &upCreate.header, nullptr);
        if (rc != FFX_API_RETURN_OK || !m_ffxUpscaleCtx)
        {
            omwhdr::LogError("[FSR-SR] ffxCreateContext(UPSCALE) failed (rc=%u)", rc);
            m_ffxUpscaleCtx = nullptr;
            return false;
        }
        m_ffxUpscaleDepthInv = depthInverted;
        const char* upVerName = "3.1.6";
        ffxQueryGetProviderVersion verQ{};
        verQ.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
        if (g_ffx.query && g_ffx.query(&m_ffxUpscaleCtx, &verQ.header) == FFX_API_RETURN_OK && verQ.versionName)
            upVerName = verQ.versionName;
        omwhdr::LogInfo("[FSR-SR] Created AMD FSR Upscaler context (provider=%s, %dx%d, revZ=%d)",
            upVerName, displayW, displayH, depthInverted ? 1 : 0);
        return true;
    }

    void D3D12StreamlinePresenter::DestroyFsrUpscalerContext()
    {
        if (m_ffxUpscaleCtx && g_ffx.destroyContext)
        {
            WaitForGpuIdle();
            g_ffx.destroyContext(&m_ffxUpscaleCtx, nullptr);
        }
        m_ffxUpscaleCtx = nullptr;
        m_fsrHistValid = false;
    }

    void D3D12StreamlinePresenter::DestroyFsrReactiveResources(bool destroyPipeline)
    {
        m_fsrHistTex[0].Reset();
        m_fsrHistTex[1].Reset();
        m_fsrReactiveTex.Reset();
        m_fsrReactiveHeap.Reset();
        m_fsrHistPing = 0;
        m_fsrHistValid = false;
        m_fsrPrevRenderW = 0;
        m_fsrPrevRenderH = 0;
        if (destroyPipeline)
        {
            m_fsrReactivePso.Reset();
            m_fsrReactiveRootSig.Reset();
        }
    }

    bool D3D12StreamlinePresenter::EnsureFsrReactiveResources()
    {
        if (!m_nativeDevice || m_width <= 0 || m_height <= 0 || !m_upSlots[0].colorIn.d3dTex)
            return false;

        if (!m_fsrReactivePso)
        {
            Microsoft::WRL::ComPtr<ID3DBlob> csBlob, errBlob;
            if (FAILED(D3DCompile(kFsrReactiveComputeHlsl, std::strlen(kFsrReactiveComputeHlsl), "fsr_reactive_cs",
                    nullptr, nullptr, "CSMain", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &csBlob, &errBlob)))
            {
                omwhdr::LogWarn("[FSR-SR] Reactive CS compile failed: %s",
                    errBlob ? static_cast<const char*>(errBlob->GetBufferPointer()) : "?");
                return false;
            }

            D3D12_DESCRIPTOR_RANGE ranges[2]{};
            ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            ranges[0].NumDescriptors = 4;
            ranges[0].BaseShaderRegister = 0;
            ranges[0].OffsetInDescriptorsFromTableStart = 0;

            ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
            ranges[1].NumDescriptors = 2;
            ranges[1].BaseShaderRegister = 0;
            ranges[1].OffsetInDescriptorsFromTableStart = 4;

            D3D12_ROOT_PARAMETER params[2]{};
            params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            params[0].Constants.ShaderRegister = 0;
            params[0].Constants.Num32BitValues = 11;
            params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

            params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[1].DescriptorTable.NumDescriptorRanges = 2;
            params[1].DescriptorTable.pDescriptorRanges = ranges;
            params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

            D3D12_STATIC_SAMPLER_DESC samp{};
            samp.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
            samp.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            samp.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            samp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            samp.ShaderRegister = 0;
            samp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

            D3D12_ROOT_SIGNATURE_DESC rsd{};
            rsd.NumParameters = 2;
            rsd.pParameters = params;
            rsd.NumStaticSamplers = 1;
            rsd.pStaticSamplers = &samp;

            Microsoft::WRL::ComPtr<ID3DBlob> sigBlob;
            if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, &errBlob)))
                return false;
            if (FAILED(m_nativeDevice->CreateRootSignature(0, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(), IID_PPV_ARGS(&m_fsrReactiveRootSig))))
                return false;

            D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
            pso.pRootSignature = m_fsrReactiveRootSig.Get();
            pso.CS = { csBlob->GetBufferPointer(), csBlob->GetBufferSize() };
            if (FAILED(m_nativeDevice->CreateComputePipelineState(&pso, IID_PPV_ARGS(&m_fsrReactivePso))))
            {
                m_fsrReactiveRootSig.Reset();
                return false;
            }
        }

        if (m_fsrReactiveTex && m_fsrHistTex[0] && m_fsrHistTex[1] && m_fsrReactiveHeap)
            return true;

        DestroyFsrReactiveResources(false);

        auto makeTex = [&](DXGI_FORMAT fmt, Microsoft::WRL::ComPtr<ID3D12Resource>& out) -> bool {
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC rd{};
            rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            rd.Width = static_cast<UINT64>(m_width);
            rd.Height = static_cast<UINT>(m_height);
            rd.DepthOrArraySize = 1;
            rd.MipLevels = 1;
            rd.Format = fmt;
            rd.SampleDesc.Count = 1;
            rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            return SUCCEEDED(m_nativeDevice->CreateCommittedResource(
                &hp, D3D12_HEAP_FLAG_NONE, &rd,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&out)));
        };

        if (!makeTex(DXGI_FORMAT_R16G16B16A16_FLOAT, m_fsrHistTex[0]) ||
            !makeTex(DXGI_FORMAT_R16G16B16A16_FLOAT, m_fsrHistTex[1]) ||
            !makeTex(DXGI_FORMAT_R8_UNORM, m_fsrReactiveTex))
        {
            DestroyFsrReactiveResources(false);
            return false;
        }

        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.NumDescriptors = 6 * kUpRingSize * 2;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(m_nativeDevice->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&m_fsrReactiveHeap))))
        {
            DestroyFsrReactiveResources(false);
            return false;
        }

        // Table index = (slot * 2 + outPing) * 6 -> t0:color, t1:depth, t2:mvec, t3:prevHist, u0:outHist, u1:outReactive
        D3D12_CPU_DESCRIPTOR_HANDLE h = m_fsrReactiveHeap->GetCPUDescriptorHandleForHeapStart();
        for (uint32_t s = 0; s < kUpRingSize; ++s)
        {
            for (uint32_t outPing = 0; outPing < 2; ++outPing)
            {
                const uint32_t prevPing = 1u - outPing;
                m_nativeDevice->CreateShaderResourceView(m_upSlots[s].colorIn.d3dTex.Get(), nullptr, h); h.ptr += m_upPostDescStride;
                m_nativeDevice->CreateShaderResourceView(m_upSlots[s].depthIn.d3dTex.Get(), nullptr, h); h.ptr += m_upPostDescStride;
                m_nativeDevice->CreateShaderResourceView(m_upSlots[s].mvecIn.d3dTex.Get(),  nullptr, h); h.ptr += m_upPostDescStride;
                m_nativeDevice->CreateShaderResourceView(m_fsrHistTex[prevPing].Get(),      nullptr, h); h.ptr += m_upPostDescStride;
                m_nativeDevice->CreateUnorderedAccessView(m_fsrHistTex[outPing].Get(), nullptr, nullptr, h); h.ptr += m_upPostDescStride;
                m_nativeDevice->CreateUnorderedAccessView(m_fsrReactiveTex.Get(),      nullptr, nullptr, h); h.ptr += m_upPostDescStride;
            }
        }

        omwhdr::LogInfo("[FSR-SR] Dynamic-object EMA reactive mask ready (%dx%d)", m_width, m_height);
        return true;
    }

    void D3D12StreamlinePresenter::WaitForGpuIdle()
    {
        if (!m_cmdQueue || !m_fence || !m_fenceEvent) return;
        const uint64_t val = m_nextFenceValue++;
        if (SUCCEEDED(m_cmdQueue->Signal(m_fence.Get(), val)))
        {
            if (m_fence->GetCompletedValue() < val)
            {
                m_fence->SetEventOnCompletion(val, m_fenceEvent);
                WaitForSingleObject(m_fenceEvent, 2000);
            }
        }
    }

    void D3D12StreamlinePresenter::ShutdownDeviceOnly()
    {
        WaitForGpuIdle();
        m_upPostPso.Reset();
        m_upPostRootSig.Reset();
        m_upPostHeap.Reset();
        m_pso.Reset();
        m_rootSig.Reset();
        m_rtvHeap.Reset();
        m_srvHeap.Reset();
        m_cmdList.Reset();
        m_upCmdList.Reset();
        for (uint32_t i = 0; i < kBufferCount; ++i)
            m_cmdAllocators[i].Reset();
        for (uint32_t i = 0; i < kUpRingSize; ++i)
            m_upCmdAllocators[i].Reset();
        m_cmdQueue.Reset();
        m_fence.Reset();
        if (m_fenceEvent) { CloseHandle(m_fenceEvent); m_fenceEvent = nullptr; }

        if (m_slInitialized && g_sl.shutdown)
        {
            g_sl.shutdown();
            m_slInitialized = false;
        }
        m_proxyDevice = nullptr;
        m_proxyFactory = nullptr;
        m_nativeDevice.Reset();
        m_nativeFactory.Reset();

        if (m_slModule)
        {
            FreeLibrary(m_slModule);
            m_slModule = nullptr;
        }
        g_sl = {};
        if (m_ffxModule)
        {
            FreeLibrary(m_ffxModule);
            m_ffxModule = nullptr;
        }
        g_ffx = {};

        m_fsr3Initialized = false;
        m_activeBackend = 0;
        m_dlssGSupported = false;
        m_dlssSrSupported = false;
        m_fsrSrSupported = false;
        m_reflexSupported = false;
        m_dynamicMfgSupported = false;
    }

    bool D3D12StreamlinePresenter::InitDeviceBackend(
        const std::wstring& pluginDir, LUID glLuid, bool haveGlLuid, int requestedBackend)
    {
        auto tryBackend = [&](int backend) -> bool {
            m_activeBackend = backend;
            if (backend == 1)
            {
                if (!InitStreamline(pluginDir))
                    return false;
                InitFidelityFX(pluginDir);
                if (!CreateDeviceAndQueue(glLuid, haveGlLuid, true))
                    return false;
                if (!m_dlssGSupported)
                {
                    omwhdr::LogWarn("[FG] NVIDIA DLSS-G unsupported on this GPU/OS; falling back to AMD FSR 3.1 FG");
                    return false;
                }
            }
            else if (backend == 2)
            {
                if (!InitFidelityFX(pluginDir))
                    return false;
                InitStreamline(pluginDir);
                if (!CreateDeviceAndQueue(glLuid, haveGlLuid, false))
                    return false;
            }
            else
            {
                InitStreamline(pluginDir);
                InitFidelityFX(pluginDir);
                if (!CreateDeviceAndQueue(glLuid, haveGlLuid, false))
                    return false;
            }

            if (!CreatePipelineAndDescriptors())
                return false;
            if (!CreateUpscalerComputePipeline())
                return false;
            return true;
        };

        int order[3] = { 1, 2, 0 };
        if (requestedBackend == 2)
        {
            order[0] = 2;
            order[1] = 1;
            order[2] = 0;
        }
        for (int idx = 0; idx < 3; ++idx)
        {
            if (idx > 0)
                ShutdownDeviceOnly();
            if (tryBackend(order[idx]))
                return true;
        }
        ShutdownDeviceOnly();
        return false;
    }

    bool D3D12StreamlinePresenter::EnsureInitialized(
        HWND parentHwnd, int width, int height, const GlProcs& gl, const std::wstring& pluginDir, int requestedBackend)
    {
        if (!parentHwnd || width <= 0 || height <= 0)
            return false;

        m_pluginDir = pluginDir;

        const int clampedReq = std::clamp(requestedBackend, 0, 2);
        const bool backendMatches =
            (m_requestedBackend == clampedReq) ||
            (clampedReq != 0 && m_activeBackend == clampedReq) ||
            (clampedReq <= 1 && m_requestedBackend <= 1);
        if (m_initialized && m_parentHwnd == parentHwnd && m_width == width && m_height == height && backendMatches)
        {
            m_requestedBackend = clampedReq;
            return true;
        }

        const bool wasInitialized = m_initialized;
        if (wasInitialized)
        {
            omwhdr::LogInfo("[FG] Reinitializing D3D12 presenter (size=%dx%d, backend %d -> %d)",
                width, height, m_requestedBackend, clampedReq);
            Shutdown(&gl);
        }

        // Initial startup: run heavy Streamline/NGX/D3D12 device init (~3s) on a background
        // worker thread so OpenMW's intro video never freezes on launch.
        if (!wasInitialized)
        {
            const auto st = static_cast<AsyncInitState>(m_asyncInitState.load(std::memory_order_acquire));
            if (st == AsyncInitState::Idle)
            {
                LUID glLuid{};
                bool haveGlLuid = false;
                if (gl.glGetUnsignedBytevEXT)
                {
                    gl.glGetUnsignedBytevEXT(GL_DEVICE_LUID_EXT, reinterpret_cast<GLubyte*>(&glLuid));
                    haveGlLuid = (glLuid.LowPart != 0 || glLuid.HighPart != 0);
                }
                m_requestedBackend = clampedReq;
                m_asyncInitState.store(static_cast<int>(AsyncInitState::Running), std::memory_order_release);
                std::wstring dirCopy = pluginDir;
                m_asyncInitThread = std::thread([this, dirCopy = std::move(dirCopy), glLuid, haveGlLuid, clampedReq]() {
                    const bool ok = InitDeviceBackend(dirCopy, glLuid, haveGlLuid, clampedReq);
                    m_asyncInitState.store(
                        static_cast<int>(ok ? AsyncInitState::DeviceReady : AsyncInitState::Failed),
                        std::memory_order_release);
                });
                return false;
            }
            if (st == AsyncInitState::Running)
                return false;
            if (m_asyncInitThread.joinable())
                m_asyncInitThread.join();
            if (st == AsyncInitState::Failed)
                return false;
            // st == AsyncInitState::DeviceReady: keep state as DeviceReady until Phase 2 completes
            // so waiting 1-2 frames for AcquireChildOnParentThread never tears down or restarts device init.
        }
        else
        {
            LUID glLuid{};
            bool haveGlLuid = false;
            if (gl.glGetUnsignedBytevEXT)
            {
                gl.glGetUnsignedBytevEXT(GL_DEVICE_LUID_EXT, reinterpret_cast<GLubyte*>(&glLuid));
                haveGlLuid = (glLuid.LowPart != 0 || glLuid.HighPart != 0);
            }
            m_requestedBackend = clampedReq;
            if (!InitDeviceBackend(pluginDir, glLuid, haveGlLuid, clampedReq))
            {
                Shutdown(&gl);
                return false;
            }
            m_asyncInitState.store(static_cast<int>(AsyncInitState::DeviceReady), std::memory_order_release);
        }

        // Phase 2 on GL thread (~30ms): acquire hidden child HWND on parent UI thread,
        // then create DXGI swapchain and shared GL/D3D12 textures.
        if (!m_childHwnd)
        {
            m_childHwnd = AcquireChildOnParentThread(parentHwnd, width, height);
            if (!m_childHwnd)
                return false; // Non-blocking: retry next frame without tearing down D3D12/Streamline!
            m_childVisible = false;
            omwhdr::LogInfo("[D3D12] Created hidden click-through child HWND on parent UI thread (parentTid=%lu, childTid=%lu)",
                GetWindowThreadProcessId(parentHwnd, nullptr), GetWindowThreadProcessId(m_childHwnd, nullptr));
        }

        {
            RECT cRc{};
            if (GetClientRect(m_childHwnd, &cRc) &&
                ((cRc.right - cRc.left) != width || (cRc.bottom - cRc.top) != height))
            {
                SetWindowPos(m_childHwnd, nullptr, 0, 0, width, height,
                    SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
            }
        }

        m_parentHwnd = parentHwnd;
        m_width = width;
        m_height = height;

        const bool hdrOn = IsDisplayHdrActive(parentHwnd);
        if (!CreateChildWindowAndSwapchain(parentHwnd, width, height, hdrOn) ||
            !CreateSharedTextures(width, height, gl))
        {
            Shutdown(&gl);
            return false;
        }
        CreateUpscalerSemaphores(gl);

        m_asyncInitState.store(static_cast<int>(AsyncInitState::Idle), std::memory_order_relaxed);
        m_initialized = true;
        return true;
    }

    void D3D12StreamlinePresenter::DestroyFsrFgContext()
    {
        if (m_ffxFgCtx && g_ffx.configure)
        {
            ffxConfigureDescFrameGeneration off{};
            off.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
            off.swapChain = m_proxySwapChain.Get();
            off.frameGenerationEnabled = false;
            off.frameID = ++m_fsrFrameId;
            g_ffx.configure(&m_ffxFgCtx, &off.header);
        }
        WaitForGpuIdle();
        if (m_ffxFgCtx && g_ffx.destroyContext)
        {
            g_ffx.destroyContext(&m_ffxFgCtx, nullptr);
            m_ffxFgCtx = nullptr;
        }
        m_fsrFgStateLoggedValid = false;
    }

    bool D3D12StreamlinePresenter::EnsureFsrFgContext(bool depthInverted, bool hdrColor)
    {
        if (m_activeBackend != 2 || !m_fsr3Initialized || !m_nativeDevice || !g_ffx.createContext)
            return false;
        if (m_ffxFgCtx && m_ffxFgDepthInv == depthInverted && m_ffxFgHdr == hdrColor)
            return true;

        if (m_ffxFgCtx)
            DestroyFsrFgContext();

        // Omit FFX_FRAMEGENERATION_ENABLE_DISPLAY_RESOLUTION_MOTION_VECTORS so FSR 3.1 FG cleanly
        // accepts EITHER render-res depth/MVs (when upscaler is ON) OR display-res depth/MVs (when Off).
        ffxCreateContextDescFrameGeneration fgCreate{};
        fgCreate.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
        fgCreate.flags =
            (hdrColor ? FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE : 0u) |
            (depthInverted ? FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED : 0u);
        fgCreate.displaySize = { static_cast<uint32_t>(m_width), static_cast<uint32_t>(m_height) };
        fgCreate.maxRenderSize = { static_cast<uint32_t>(m_width), static_cast<uint32_t>(m_height) };
        fgCreate.backBufferFormat = FFX_API_SURFACE_FORMAT_R10G10B10A2_UNORM;

        ffxCreateBackendDX12Desc dx12Backend{};
        dx12Backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
        dx12Backend.device = m_nativeDevice.Get();

        ffxCreateContextDescFrameGenerationVersion fgVer{};
        fgVer.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION;
        fgVer.version = FFX_FRAMEGENERATION_VERSION;

        fgCreate.header.pNext = &dx12Backend.header;
        dx12Backend.header.pNext = &fgVer.header;

        ffxReturnCode_t rc = g_ffx.createContext(&m_ffxFgCtx, &fgCreate.header, nullptr);
        if (rc != FFX_API_RETURN_OK || !m_ffxFgCtx)
        {
            omwhdr::LogError("[FSR3] ffxCreateContext(FrameGeneration) failed (rc=%u)", rc);
            return false;
        }

        m_ffxFgDepthInv = depthInverted;
        m_ffxFgHdr = hdrColor;

        ffxQueryGetProviderVersion verQ{};
        verQ.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
        const char* verName = "unknown";
        if (g_ffx.query(&m_ffxFgCtx, &verQ.header) == FFX_API_RETURN_OK && verQ.versionName)
            verName = verQ.versionName;

        g_fsr3CbCtx.fgCtx = &m_ffxFgCtx;
        g_fsr3CbCtx.hdrColorSpaceActive = &m_hdrColorSpaceActive;
        g_fsr3CbCtx.lastReset = &m_lastReset;
        g_fsr3CbCtx.lastPresentedCount = &m_lastPresentedCount;

        omwhdr::LogInfo("[FSR3] AMD Frame Generation ready: provider=%s, maxMultiplier=2x (%dx%d, %s, revZ=%d)",
            verName, m_width, m_height, hdrColor ? "HDR10" : "SDR", depthInverted ? 1 : 0);
        return true;
    }

    void D3D12StreamlinePresenter::Shutdown(const GlProcs* gl, bool fromProcessDetach)
    {
        CancelAsyncChildAcquire();
        if (m_asyncInitThread.joinable())
        {
            if (fromProcessDetach)
            {
                // Under DLL_PROCESS_DETACH loader lock we must neither join nor tear down
                // device/module state that the worker thread may still be touching.
                m_asyncInitThread.detach();
                m_asyncInitState.store(static_cast<int>(AsyncInitState::Idle), std::memory_order_relaxed);
                return;
            }
            m_asyncInitThread.join();
        }
        m_asyncInitState.store(static_cast<int>(AsyncInitState::Idle), std::memory_order_relaxed);
        if (m_activeBackend == 2 && m_fsr3Initialized && m_ffxFgCtx && g_ffx.configure)
        {
            ffxConfigureDescFrameGeneration offCfg{};
            offCfg.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
            offCfg.swapChain = m_proxySwapChain.Get();
            offCfg.frameGenerationEnabled = false;
            offCfg.frameID = ++m_fsrFrameId;
            g_ffx.configure(&m_ffxFgCtx, &offCfg.header);
        }
        if (m_activeBackend == 2 && m_fsr3Initialized && m_ffxSwapChainCtx && g_ffx.dispatch)
        {
            ffxDispatchDescFrameGenerationSwapChainWaitForPresentsDX12 waitDesc{};
            waitDesc.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WAIT_FOR_PRESENTS_DX12;
            g_ffx.dispatch(&m_ffxSwapChainCtx, &waitDesc.header);
        }

        if (m_slInitialized && m_dlssGSupported && g_sl.dlssgSetOptions)
        {
            sl::ViewportHandle vp(0);
            sl::DLSSGOptions off{};
            off.mode = sl::DLSSGMode::eOff;
            g_sl.dlssgSetOptions(vp, off);
        }

        WaitForGpuIdle();
        m_dlssNr.Shutdown([this]() { WaitForGpuIdle(); });
        m_nrLinearOut.Reset();
        DestroyFsrUpscalerContext();
        DestroyFsrReactiveResources(true);
        DestroyUpscalerSemaphores(gl);
        DestroySharedTextures(gl);

        if (m_ffxFgCtx && g_ffx.destroyContext)
        {
            g_ffx.destroyContext(&m_ffxFgCtx, nullptr);
            m_ffxFgCtx = nullptr;
        }

        m_hudlessHdr10.Reset();
        m_uiAlphaTex.Reset();
        for (uint32_t i = 0; i < kBufferCount; ++i)
        {
            m_backBuffers[i].Reset();
            m_fenceValues[i] = 0;
        }
        for (uint32_t i = 0; i < kUpRingSize; ++i)
            m_upRingFenceValues[i] = 0;
        m_proxySwapChain.Reset();

        if (m_ffxSwapChainCtx && g_ffx.destroyContext)
        {
            g_ffx.destroyContext(&m_ffxSwapChainCtx, nullptr);
            m_ffxSwapChainCtx = nullptr;
        }

        ShutdownDeviceOnly();

        if (m_childHwnd)
        {
            if (GetWindowThreadProcessId(m_childHwnd, nullptr) == GetCurrentThreadId())
                DestroyWindow(m_childHwnd);
            else
                PostMessageW(m_childHwnd, WM_CLOSE, 0, 0);
            m_childHwnd = nullptr;
            m_childVisible = false;
        }

        m_initialized = false;
        m_appliedFgValid = false;
        m_appliedReflexMode = -1;
        m_appliedDlssSrMode = -1;
        m_appliedDlssSrPreset = -1;
        m_appliedDlssSrHdr = true;
        m_fsrFgStateLoggedValid = false;
        m_hasPrevCam = false;
        m_upHasPrevCam = false;
        m_curFrameToken = nullptr;
        m_upRanThisFrame = false;
        m_lastUpRenderW = 0;
        m_lastUpRenderH = 0;
        m_lastUpBackend = UpscalerBackend::Off;
        m_loggedSrFallback = false;
        m_width = 0;
        m_height = 0;
    }

    void D3D12StreamlinePresenter::SetVisible(bool visible)
    {
        if (!m_childHwnd || m_childVisible == visible)
            return;
        m_childVisible = visible;
        ShowWindowAsync(m_childHwnd, visible ? SW_SHOWNA : SW_HIDE);
    }

    const char* D3D12StreamlinePresenter::ActiveUpscalerName() const
    {
        switch (m_lastUpBackend)
        {
        case UpscalerBackend::DlssSr: return "DLSS-SR";
        case UpscalerBackend::Fsr31:  return "FSR 3.1";
        default:                      return "Off";
        }
    }

    void D3D12StreamlinePresenter::ComputeHaltonJitter(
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

    UpscalerBackend D3D12StreamlinePresenter::ResolveUpscalerBackend(UpscalerBackend requested) const
    {
        if (requested == UpscalerBackend::Off)
            return UpscalerBackend::Off;
        if (requested == UpscalerBackend::Auto)
        {
            if (m_dlssSrSupported) return UpscalerBackend::DlssSr;
            if (m_fsrSrSupported)  return UpscalerBackend::Fsr31;
            return UpscalerBackend::Off;
        }
        if (requested == UpscalerBackend::DlssSr)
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

    void D3D12StreamlinePresenter::ComputeRenderResolution(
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

        if (resolved == UpscalerBackend::DlssSr &&
            m_dlssSrSupported && g_sl.dlssGetOptimalSettings)
        {
            sl::DLSSOptions opts{};
            opts.mode = ToSlDlssMode(settings.quality, settings.customScale);
            opts.outputWidth = static_cast<uint32_t>(displayW);
            opts.outputHeight = static_cast<uint32_t>(displayH);
            sl::DLSSOptimalSettings optimal{};
            if (g_sl.dlssGetOptimalSettings(opts, optimal) == sl::Result::eOk &&
                optimal.optimalRenderWidth >= 64 && optimal.optimalRenderHeight >= 64)
            {
                if (settings.quality != QualityMode::Custom)
                {
                    outRenderW = std::clamp(static_cast<int>(optimal.optimalRenderWidth), 64, displayW);
                    outRenderH = std::clamp(static_cast<int>(optimal.optimalRenderHeight), 64, displayH);
                    return;
                }
                // For Custom scale, clamp cleanly inside DLSS's reported [min..max] valid render range
                const float scale = std::clamp(settings.customScale, 0.33f, 1.0f);
                int rw = (static_cast<int>(std::lround(displayW * scale)) + 1) & ~1;
                int rh = (static_cast<int>(std::lround(displayH * scale)) + 1) & ~1;
                const int minW = std::max(64, static_cast<int>(optimal.renderWidthMin));
                const int minH = std::max(64, static_cast<int>(optimal.renderHeightMin));
                const int maxW = (optimal.renderWidthMax >= static_cast<uint32_t>(minW)) ? std::min(displayW, static_cast<int>(optimal.renderWidthMax)) : displayW;
                const int maxH = (optimal.renderHeightMax >= static_cast<uint32_t>(minH)) ? std::min(displayH, static_cast<int>(optimal.renderHeightMax)) : displayH;
                outRenderW = std::clamp(rw, minW, maxW);
                outRenderH = std::clamp(rh, minH, maxH);
                return;
            }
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

    void D3D12StreamlinePresenter::ReleaseDlssNrResources()
    {
        bool waited = false;
        auto waitOnce = [this, &waited]() {
            if (!waited) { WaitForGpuIdle(); waited = true; }
        };
        m_dlssNr.ReleaseResources(waitOnce);
        if (m_nrLinearOut)
        {
            waitOnce();
            m_nrLinearOut.Reset();
        }
    }

    bool D3D12StreamlinePresenter::ExecuteUpscale(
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
        const UpscalerSettings& settings)
    {
        if (!m_initialized || !glColorInTex || !glDepthInTex || !glMvecInTex)
            return false;

        const UpscalerBackend activeBackend = ResolveUpscalerBackend(settings.backend);
        const bool wantNr = settings.nr.enabled && m_dlssNr.HasDll(m_pluginDir);
        if (!wantNr)
            ReleaseDlssNrResources();
        if (activeBackend == UpscalerBackend::Off && !wantNr)
            return false;
        if (!m_loggedSrFallback && settings.backend != UpscalerBackend::Auto &&
            settings.backend != UpscalerBackend::Off && activeBackend != settings.backend)
        {
            m_loggedSrFallback = true;
            omwhdr::LogWarn("[SR] Requested upscaler backend unavailable on this GPU; automatically falling back to %s",
                activeBackend == UpscalerBackend::DlssSr ? "NVIDIA DLSS-SR" : "AMD FSR 4 / 3.1");
        }

        renderW = std::clamp(renderW, 64, m_width);
        renderH = std::clamp(renderH, 64, m_height);

        const uint32_t slot = m_upRingIdx;
        m_upRingIdx = (m_upRingIdx + 1u) % kUpRingSize;
        if (m_upRingFenceValues[slot] != 0 && m_fence->GetCompletedValue() < m_upRingFenceValues[slot])
        {
            m_fence->SetEventOnCompletion(m_upRingFenceValues[slot], m_fenceEvent);
            WaitForSingleObject(m_fenceEvent, 2000);
        }
        UpSharedSlot& sh = m_upSlots[slot];

        // 1. Copy render-res GL inputs [0..renderW, 0..renderH] -> D3D12 top-left (Y-flipped)
        {
            GLint prevRead = 0, prevDraw = 0;
            GLboolean prevScissor = gl.glIsEnabled(GL_SCISSOR_TEST);
            gl.glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &prevRead);
            gl.glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &prevDraw);
            if (prevScissor) gl.glDisable(GL_SCISSOR_TEST);

            auto blitSubrectFlipY = [&](GLuint srcTex, GLuint dstFbo) {
                gl.glBindFramebuffer(GL_READ_FRAMEBUFFER, m_glReadFbo);
                gl.glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, srcTex, 0);
                gl.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, dstFbo);
                gl.glBlitFramebuffer(0, 0, renderW, renderH, 0, renderH, renderW, 0, GL_COLOR_BUFFER_BIT, GL_NEAREST);
            };
            blitSubrectFlipY(glColorInTex, sh.colorIn.glFbo);
            blitSubrectFlipY(glDepthInTex, sh.depthIn.glFbo);
            blitSubrectFlipY(glMvecInTex,  sh.mvecIn.glFbo);

            gl.glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(prevRead));
            gl.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(prevDraw));
            if (prevScissor) gl.glEnable(GL_SCISSOR_TEST);

            if (m_upGpuSyncActive)
            {
                if (!m_upGpuSyncVerified && gl.glGetError)
                    while (gl.glGetError() != GL_NO_ERROR) {}
                const uint64_t sigVal = ++m_upGlToD3dVal;
                const GLuint allTexs[4] = { sh.colorIn.glTex, sh.depthIn.glTex, sh.mvecIn.glTex, sh.displayOut.glTex };
                const GLenum allLayouts[4] = { GL_LAYOUT_GENERAL_EXT, GL_LAYOUT_GENERAL_EXT, GL_LAYOUT_GENERAL_EXT, GL_LAYOUT_GENERAL_EXT };
                gl.glSemaphoreParameterui64vEXT(m_upGlToD3dSem, GL_D3D12_FENCE_VALUE_EXT, &sigVal);
                gl.glSignalSemaphoreEXT(m_upGlToD3dSem, 0, nullptr, 4, allTexs, allLayouts);
                gl.glFlush();
                if (!m_upGpuSyncVerified && gl.glGetError)
                {
                    GLenum err = gl.glGetError();
                    if (err != GL_NO_ERROR)
                    {
                        omwhdr::LogWarn("[GL-D3D12] Upscaler glSignalSemaphoreEXT error 0x%X; falling back to CPU sync", err);
                        m_upGpuSyncActive = false;
                        gl.glFinish();
                    }
                }
            }
            else
            {
                gl.glFinish();
            }
        }

        // 2. Discontinuity / resolution-change / menu-stall temporal reset check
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

        // 3. Record D3D12 upscaler command list
        m_upCmdAllocators[slot]->Reset();
        m_upCmdList->Reset(m_upCmdAllocators[slot].Get(), nullptr);

        Transition(m_upCmdList.Get(), sh.colorIn.d3dTex.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Transition(m_upCmdList.Get(), sh.depthIn.d3dTex.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Transition(m_upCmdList.Get(), sh.mvecIn.d3dTex.Get(),  D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

        bool upscaleOk = false;
        bool nrRan = false;
        ID3D12Resource* srColorIn = sh.colorIn.d3dTex.Get();

        // 3A. Optional DLSS 5 Neural Rendering (NGX Feature 18) Pre-SR (or standalone Native 4K when SR=Off)
        if (wantNr)
        {
            ID3D12Resource* nrDst = m_upscaledLinearOut.Get();
            if (activeBackend != UpscalerBackend::Off)
            {
                if (!m_nrLinearOut)
                {
                    D3D12_HEAP_PROPERTIES hp{};
                    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
                    D3D12_RESOURCE_DESC rd{};
                    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                    rd.Width = static_cast<UINT64>(m_width);
                    rd.Height = static_cast<UINT>(m_height);
                    rd.DepthOrArraySize = 1;
                    rd.MipLevels = 1;
                    rd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
                    rd.SampleDesc.Count = 1;
                    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                    if (FAILED(m_nativeDevice->CreateCommittedResource(
                            &hp, D3D12_HEAP_FLAG_NONE, &rd,
                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&m_nrLinearOut))))
                    {
                        omwhdr::LogError("[DLSS-NR] Failed to create m_nrLinearOut (%dx%d)", m_width, m_height);
                    }
                }
                nrDst = m_nrLinearOut.Get();
            }

            if (activeBackend == UpscalerBackend::Off && m_nrLinearOut)
            {
                WaitForGpuIdle();
                m_nrLinearOut.Reset();
            }

            if (nrDst)
            {
                nrRan = m_dlssNr.Execute(
                    m_nativeDevice.Get(),
                    m_cmdQueue.Get(),
                    m_upCmdList.Get(),
                    sh.colorIn.d3dTex.Get(),
                    sh.depthIn.d3dTex.Get(),
                    sh.mvecIn.d3dTex.Get(),
                    nrDst,
                    renderW,
                    renderH,
                    settings.linearHdr,
                    cam.depthInverted,
                    reset,
                    settings.nr,
                    m_pluginDir,
                    slot,
                    [this]() { WaitForGpuIdle(); });
            }

            if (nrRan)
            {
                if (activeBackend != UpscalerBackend::Off)
                {
                    Transition(m_upCmdList.Get(), m_nrLinearOut.Get(),
                        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    srColorIn = m_nrLinearOut.Get();
                }
                else
                {
                    upscaleOk = true;
                }
            }
        }

        if (activeBackend == UpscalerBackend::DlssSr && m_dlssSrSupported && g_sl.evaluateFeature)
        {
            sl::FrameToken* frameToken = static_cast<sl::FrameToken*>(m_curFrameToken);
            if (!frameToken && g_sl.getNewFrameToken)
            {
                const uint32_t thisFrame = ++m_frameIndex;
                if (g_sl.getNewFrameToken(frameToken, &thisFrame) == sl::Result::eOk && frameToken)
                {
                    m_curFrameToken = frameToken;
                    if (m_activeBackend == 1 && g_sl.pclSetMarker)
                    {
                        g_sl.pclSetMarker(sl::PCLMarker::eSimulationStart, *frameToken);
                        g_sl.pclSetMarker(sl::PCLMarker::eSimulationEnd, *frameToken);
                        g_sl.pclSetMarker(sl::PCLMarker::eRenderSubmitStart, *frameToken);
                    }
                }
            }

            sl::ViewportHandle viewport(0);
            if (frameToken)
            {
                const sl::DLSSMode slMode = ToSlDlssMode(settings.quality, settings.customScale);
                if (m_appliedDlssSrMode != static_cast<int>(slMode) ||
                    m_appliedDlssSrPreset != settings.dlssPreset ||
                    m_appliedDlssSrHdr != settings.linearHdr)
                {
                    sl::DLSSOptions opts{};
                    opts.mode = slMode;
                    opts.outputWidth = static_cast<uint32_t>(m_width);
                    opts.outputHeight = static_cast<uint32_t>(m_height);
                    opts.preExposure = 1.0f;
                    opts.exposureScale = 1.0f;
                    opts.colorBuffersHDR = settings.linearHdr ? sl::Boolean::eTrue : sl::Boolean::eFalse;
                    // OpenMW's scene is already exposure-normalized (1.0 = reference white), NOT unexposed physical radiance.
                    // Disabling DLSS auto-exposure preserves authentic HDR lamppost/highlight luminance in dark scenes.
                    opts.useAutoExposure = sl::Boolean::eFalse;
                    opts.alphaUpscalingEnabled = sl::Boolean::eFalse;
                    // Smart Auto preset: RTX 40/50 (native FP8 Tensor Cores, m_dlssGSupported) -> DLSS 4.5 Preset M
                    // (eliminates Preset K/J linear-HDR bright-edge dark erosion at ~0% perf cost).
                    // RTX 20/30 (no native FP8) -> DLSS 4 Preset K (avoids 15-30% FP8-emulation slowdown; M stays selectable).
                    const sl::DLSSPreset autoStd = m_dlssGSupported ? sl::DLSSPreset::ePresetM : sl::DLSSPreset::ePresetK;
                    opts.dlaaPreset             = ResolveDlssPreset(settings.dlssPreset, autoStd);
                    opts.qualityPreset          = ResolveDlssPreset(settings.dlssPreset, autoStd);
                    opts.balancedPreset         = ResolveDlssPreset(settings.dlssPreset, autoStd);
                    opts.performancePreset      = ResolveDlssPreset(settings.dlssPreset, autoStd);
                    opts.ultraPerformancePreset = ResolveDlssPreset(settings.dlssPreset, sl::DLSSPreset::ePresetL);
                    opts.ultraQualityPreset     = ResolveDlssPreset(settings.dlssPreset, autoStd);

                    sl::Result optRes = g_sl.dlssSetOptions(viewport, opts);
                    omwhdr::LogInfo("[SL] DLSS-SR options -> mode=%d preset=%d out=%dx%d hdr=%d (res=%d)",
                        static_cast<int>(slMode), settings.dlssPreset, m_width, m_height,
                        settings.linearHdr ? 1 : 0, static_cast<int>(optRes));
                    m_appliedDlssSrMode = static_cast<int>(slMode);
                    m_appliedDlssSrPreset = settings.dlssPreset;
                    m_appliedDlssSrHdr = settings.linearHdr;
                }

                sl::Constants consts{};
                if (cam.valid)
                {
                    consts.cameraViewToClip = ToSlMat(cam.proj);
                    sl::matrixFullInvert(consts.clipToCameraView, consts.cameraViewToClip);

                    sl::float4x4 viewToWorld = ToSlMat(cam.invView);
                    consts.cameraRight = sl::float3(viewToWorld[0].x, viewToWorld[0].y, viewToWorld[0].z);
                    consts.cameraUp    = sl::float3(viewToWorld[1].x, viewToWorld[1].y, viewToWorld[1].z);
                    consts.cameraFwd   = sl::float3(-viewToWorld[2].x, -viewToWorld[2].y, -viewToWorld[2].z);
                    consts.cameraPos   = sl::float3(cam.eyePos[0], cam.eyePos[1], cam.eyePos[2]);

                    if (m_upHasPrevCam && !reset)
                    {
                        sl::float4x4 prevV2W = ToSlMat(m_upPrevViewToWorld);
                        sl::float4x4 prevV2C = ToSlMat(m_upPrevViewToClip);
                        sl::float4x4 camToPrevCam{};
                        sl::calcCameraToPrevCamera(camToPrevCam, viewToWorld, prevV2W);
                        sl::float4x4 clipToPrevCam{};
                        sl::matrixMul(clipToPrevCam, consts.clipToCameraView, camToPrevCam);
                        sl::matrixMul(consts.clipToPrevClip, clipToPrevCam, prevV2C);
                        sl::matrixFullInvert(consts.prevClipToClip, consts.clipToPrevClip);
                    }
                    else
                    {
                        const float id[16] = { 1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1 };
                        consts.clipToPrevClip = ToSlMat(id);
                        consts.prevClipToClip = ToSlMat(id);
                    }
                }
                else
                {
                    const float id[16] = { 1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1 };
                    consts.cameraViewToClip = ToSlMat(id);
                    consts.clipToCameraView = ToSlMat(id);
                    consts.clipToPrevClip   = ToSlMat(id);
                    consts.prevClipToClip   = ToSlMat(id);
                    consts.cameraRight = sl::float3(1, 0, 0);
                    consts.cameraUp    = sl::float3(0, 1, 0);
                    consts.cameraFwd   = sl::float3(0, 0, -1);
                    consts.cameraPos   = sl::float3(0, 0, 0);
                }

                consts.jitterOffset = sl::float2(jitterPxX, jitterPxY);
                consts.cameraPinholeOffset = sl::float2(0.0f, 0.0f);
                consts.mvecScale = sl::float2(1.0f, 1.0f);
                consts.cameraNear = cam.nearPlane;
                consts.cameraFar = cam.farPlane;
                consts.cameraFOV = cam.fovRad;
                consts.cameraAspectRatio = static_cast<float>(m_width) / static_cast<float>(m_height);
                consts.depthInverted = cam.depthInverted ? sl::Boolean::eTrue : sl::Boolean::eFalse;
                consts.cameraMotionIncluded = sl::Boolean::eTrue;
                consts.motionVectors3D = sl::Boolean::eFalse;
                consts.reset = reset ? sl::Boolean::eTrue : sl::Boolean::eFalse;
                consts.orthographicProjection = sl::Boolean::eFalse;
                consts.motionVectorsDilated = sl::Boolean::eFalse;
                consts.motionVectorsJittered = sl::Boolean::eFalse;
                g_sl.setConstants(consts, *frameToken, viewport);

                sl::Extent inExt{ 0, 0, static_cast<uint32_t>(renderW), static_cast<uint32_t>(renderH) };
                sl::Extent outExt{ 0, 0, static_cast<uint32_t>(m_width), static_cast<uint32_t>(m_height) };

                sl::Resource rInColor(sl::ResourceType::eTex2d, srColorIn, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                sl::Resource rDepth(sl::ResourceType::eTex2d,   sh.depthIn.d3dTex.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                sl::Resource rMvec(sl::ResourceType::eTex2d,    sh.mvecIn.d3dTex.Get(),  D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                sl::Resource rOutColor(sl::ResourceType::eTex2d, m_upscaledLinearOut.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

                sl::ResourceTag tags[4] = {
                    sl::ResourceTag(&rInColor,  sl::kBufferTypeScalingInputColor,  sl::ResourceLifecycle::eValidUntilEvaluate, &inExt),
                    sl::ResourceTag(&rDepth,    sl::kBufferTypeDepth,              sl::ResourceLifecycle::eValidUntilEvaluate, &inExt),
                    sl::ResourceTag(&rMvec,     sl::kBufferTypeMotionVectors,      sl::ResourceLifecycle::eValidUntilEvaluate, &inExt),
                    sl::ResourceTag(&rOutColor, sl::kBufferTypeScalingOutputColor, sl::ResourceLifecycle::eValidUntilEvaluate, &outExt),
                };
                g_sl.setTagForFrame(*frameToken, viewport, tags, 4, m_upCmdList.Get());

                const sl::BaseStructure* inputs[] = { &viewport };
                sl::Result evalRes = g_sl.evaluateFeature(sl::kFeatureDLSS, *frameToken, inputs, 1, m_upCmdList.Get());
                if (evalRes == sl::Result::eOk)
                    upscaleOk = true;
                else
                    omwhdr::LogWarn("[SL] slEvaluateFeature(DLSS) failed (res=%d)", static_cast<int>(evalRes));
            }
        }
        else if (activeBackend == UpscalerBackend::Fsr31 && m_fsrSrSupported)
        {
            if (EnsureFsrUpscalerContext(m_width, m_height, cam.depthInverted))
            {
                const float nearP = std::max(cam.nearPlane, 0.1f);
                const float farP = std::max(cam.farPlane, nearP + 1.0f);

                bool hasReactiveMask = false;
                if (EnsureFsrReactiveResources())
                {
                    const uint32_t outPing = 1u - m_fsrHistPing;
                    const bool validPrev = m_fsrHistValid && !reset &&
                                           m_fsrPrevRenderW == renderW && m_fsrPrevRenderH == renderH;

                    Transition(m_upCmdList.Get(), m_fsrHistTex[outPing].Get(),
                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    Transition(m_upCmdList.Get(), m_fsrReactiveTex.Get(),
                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

                    ID3D12DescriptorHeap* rHeaps[] = { m_fsrReactiveHeap.Get() };
                    m_upCmdList->SetDescriptorHeaps(1, rHeaps);
                    m_upCmdList->SetComputeRootSignature(m_fsrReactiveRootSig.Get());
                    m_upCmdList->SetPipelineState(m_fsrReactivePso.Get());

                    struct FsrReactiveConsts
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
                        float invHistW;
                        float invHistH;
                    } rc{};
                    rc.renderW = static_cast<uint32_t>(renderW);
                    rc.renderH = static_cast<uint32_t>(renderH);
                    rc.prevRenderW = static_cast<uint32_t>(m_fsrPrevRenderW);
                    rc.prevRenderH = static_cast<uint32_t>(m_fsrPrevRenderH);
                    rc.depthInverted = cam.depthInverted ? 1u : 0u;
                    rc.hasPrev = validPrev ? 1u : 0u;
                    rc.nearPlane = nearP;
                    rc.farPlane = farP;
                    rc.emaAlpha = std::clamp(1.0f - std::exp(-std::clamp(frameDeltaMs, 0.5f, 100.0f) / 100.0f), 0.015f, 0.45f);
                    rc.invHistW = 1.0f / static_cast<float>(m_width);
                    rc.invHistH = 1.0f / static_cast<float>(m_height);

                    D3D12_GPU_DESCRIPTOR_HANDLE rGpuH = m_fsrReactiveHeap->GetGPUDescriptorHandleForHeapStart();
                    rGpuH.ptr += static_cast<UINT64>(slot * 2u + outPing) * 6ull * m_upPostDescStride;
                    m_upCmdList->SetComputeRoot32BitConstants(0, 11, &rc, 0);
                    m_upCmdList->SetComputeRootDescriptorTable(1, rGpuH);
                    m_upCmdList->Dispatch(static_cast<UINT>((renderW + 7) / 8), static_cast<UINT>((renderH + 7) / 8), 1);

                    UavBarrier(m_upCmdList.Get(), m_fsrHistTex[outPing].Get());
                    UavBarrier(m_upCmdList.Get(), m_fsrReactiveTex.Get());
                    Transition(m_upCmdList.Get(), m_fsrHistTex[outPing].Get(),
                        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    Transition(m_upCmdList.Get(), m_fsrReactiveTex.Get(),
                        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

                    m_fsrHistPing = outPing;
                    m_fsrHistValid = true;
                    m_fsrPrevRenderW = renderW;
                    m_fsrPrevRenderH = renderH;
                    hasReactiveMask = true;
                }

                ffxDispatchDescUpscale dd{};
                dd.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
                dd.commandList = m_upCmdList.Get();
                dd.color = ffxApiGetResourceDX12(srColorIn, FFX_API_RESOURCE_STATE_COMPUTE_READ);
                dd.depth = ffxApiGetResourceDX12(sh.depthIn.d3dTex.Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
                dd.motionVectors = ffxApiGetResourceDX12(sh.mvecIn.d3dTex.Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
                if (hasReactiveMask)
                {
                    // Drive both reactive (resets accumulation) and transparencyAndComposition
                    // (suppresses fNewLockIntensity & LumaInstability on moving zero-MV NPCs).
                    FfxApiResource reactRes = ffxApiGetResourceDX12(m_fsrReactiveTex.Get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
                    dd.reactive = reactRes;
                    dd.transparencyAndComposition = reactRes;
                }
                dd.output = ffxApiGetResourceDX12(m_upscaledLinearOut.Get(), FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
                dd.jitterOffset = { jitterPxX, jitterPxY };
                dd.motionVectorScale = { static_cast<float>(renderW), static_cast<float>(renderH) };
                dd.renderSize = { static_cast<uint32_t>(renderW), static_cast<uint32_t>(renderH) };
                dd.upscaleSize = { static_cast<uint32_t>(m_width), static_cast<uint32_t>(m_height) };
                dd.enableSharpening = (settings.sharpness > 0.001f);
                dd.sharpness = std::clamp(settings.sharpness, 0.0f, 1.0f);
                dd.frameTimeDelta = std::clamp(frameDeltaMs, 1.0f, 1000.0f);
                dd.preExposure = 1.0f;
                dd.reset = reset;
                dd.cameraNear = nearP;
                dd.cameraFar = farP;
                dd.cameraFovAngleVertical = std::clamp(cam.fovRad, 0.1f, 3.0f);
                dd.viewSpaceToMetersFactor = 0.0142875f;
                dd.flags = settings.linearHdr ? 0u : FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB;

                ffxReturnCode_t rc = g_ffx.dispatch(&m_ffxUpscaleCtx, &dd.header);
                if (rc == FFX_API_RETURN_OK)
                    upscaleOk = true;
                else
                    omwhdr::LogWarn("[FSR-SR] ffxDispatch(UPSCALE) failed (rc=%u)", rc);
            }
        }

        if (nrRan && activeBackend != UpscalerBackend::Off && m_nrLinearOut)
        {
            Transition(m_upCmdList.Get(), m_nrLinearOut.Get(),
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }

        if (cam.valid)
        {
            std::memcpy(m_upPrevViewToWorld, cam.invView, sizeof(m_upPrevViewToWorld));
            std::memcpy(m_upPrevViewToClip,  cam.proj,    sizeof(m_upPrevViewToClip));
            m_upPrevCamPos[0] = cam.eyePos[0];
            m_upPrevCamPos[1] = cam.eyePos[1];
            m_upPrevCamPos[2] = cam.eyePos[2];
            m_upPrevIsInterior = cam.isInterior;
            m_upHasPrevCam = true;
        }
        m_lastUpBackend = activeBackend;
        m_lastUpRenderW = renderW;
        m_lastUpRenderH = renderH;
        m_lastUpJitterX = jitterPxX;
        m_lastUpJitterY = jitterPxY;

        if (!upscaleOk)
        {
            Transition(m_upCmdList.Get(), sh.colorIn.d3dTex.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
            Transition(m_upCmdList.Get(), sh.depthIn.d3dTex.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
            Transition(m_upCmdList.Get(), sh.mvecIn.d3dTex.Get(),  D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
            m_upCmdList->Close();
            if (m_upGpuSyncActive)
                m_cmdQueue->Wait(m_upGlToD3dFence.Get(), m_upGlToD3dVal);
            ID3D12CommandList* lists[] = { m_upCmdList.Get() };
            m_cmdQueue->ExecuteCommandLists(1, lists);
            const uint64_t fVal = m_nextFenceValue++;
            m_cmdQueue->Signal(m_fence.Get(), fVal);
            m_upRingFenceValues[slot] = fVal;
            if (m_upGpuSyncActive)
            {
                const uint64_t waitVal = ++m_upD3dToGlVal;
                m_cmdQueue->Signal(m_upD3dToGlFence.Get(), waitVal);
                const GLuint allTexs[4] = { sh.colorIn.glTex, sh.depthIn.glTex, sh.mvecIn.glTex, sh.displayOut.glTex };
                const GLenum allLayouts[4] = { GL_LAYOUT_GENERAL_EXT, GL_LAYOUT_GENERAL_EXT, GL_LAYOUT_GENERAL_EXT, GL_LAYOUT_GENERAL_EXT };
                gl.glSemaphoreParameterui64vEXT(m_upD3dToGlSem, GL_D3D12_FENCE_VALUE_EXT, &waitVal);
                gl.glWaitSemaphoreEXT(m_upD3dToGlSem, 0, nullptr, 4, allTexs, allLayouts);
            }
            else
            {
                WaitForGpuIdle();
            }
            m_upHasPrevCam = false;
            return false;
        }

        // 4. Post-compute pass: Linear HDR -> OpenMW extended sRGB + optional debug views
        UavBarrier(m_upCmdList.Get(), m_upscaledLinearOut.Get());
        Transition(m_upCmdList.Get(), m_upscaledLinearOut.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Transition(m_upCmdList.Get(), sh.displayOut.d3dTex.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

        ID3D12DescriptorHeap* heaps[] = { m_upPostHeap.Get() };
        m_upCmdList->SetDescriptorHeaps(1, heaps);
        m_upCmdList->SetComputeRootSignature(m_upPostRootSig.Get());
        m_upCmdList->SetPipelineState(m_upPostPso.Get());

        struct PostConsts
        {
            uint32_t displayW;
            uint32_t displayH;
            uint32_t renderW;
            uint32_t renderH;
            uint32_t encodeSrgb;
            uint32_t debugView;
            float scaleU;
            float scaleV;
        } pc{};
        pc.displayW = static_cast<uint32_t>(m_width);
        pc.displayH = static_cast<uint32_t>(m_height);
        pc.renderW = static_cast<uint32_t>(renderW);
        pc.renderH = static_cast<uint32_t>(renderH);
        pc.encodeSrgb = settings.linearHdr ? 1u : 0u;
        pc.debugView = static_cast<uint32_t>(std::clamp(settings.debugView, 0, 4));
        pc.scaleU = static_cast<float>(renderW) / static_cast<float>(m_width);
        pc.scaleV = static_cast<float>(renderH) / static_cast<float>(m_height);

        D3D12_GPU_DESCRIPTOR_HANDLE slotGpuH = m_upPostHeap->GetGPUDescriptorHandleForHeapStart();
        slotGpuH.ptr += static_cast<UINT64>(slot) * 5ull * m_upPostDescStride;
        m_upCmdList->SetComputeRoot32BitConstants(0, 8, &pc, 0);
        m_upCmdList->SetComputeRootDescriptorTable(1, slotGpuH);
        m_upCmdList->Dispatch(static_cast<UINT>((m_width + 7) / 8), static_cast<UINT>((m_height + 7) / 8), 1);

        UavBarrier(m_upCmdList.Get(), sh.displayOut.d3dTex.Get());
        Transition(m_upCmdList.Get(), sh.displayOut.d3dTex.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
        Transition(m_upCmdList.Get(), m_upscaledLinearOut.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        Transition(m_upCmdList.Get(), sh.colorIn.d3dTex.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        Transition(m_upCmdList.Get(), sh.depthIn.d3dTex.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        Transition(m_upCmdList.Get(), sh.mvecIn.d3dTex.Get(),  D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);

        m_upCmdList->Close();
        if (m_upGpuSyncActive)
            m_cmdQueue->Wait(m_upGlToD3dFence.Get(), m_upGlToD3dVal);

        ID3D12CommandList* lists[] = { m_upCmdList.Get() };
        m_cmdQueue->ExecuteCommandLists(1, lists);

        const uint64_t ringVal = m_nextFenceValue++;
        m_cmdQueue->Signal(m_fence.Get(), ringVal);
        m_upRingFenceValues[slot] = ringVal;

        if (m_upGpuSyncActive)
        {
            const uint64_t waitVal = ++m_upD3dToGlVal;
            m_cmdQueue->Signal(m_upD3dToGlFence.Get(), waitVal);
            const GLuint allTexs[4] = { sh.colorIn.glTex, sh.depthIn.glTex, sh.mvecIn.glTex, sh.displayOut.glTex };
            const GLenum allLayouts[4] = { GL_LAYOUT_GENERAL_EXT, GL_LAYOUT_GENERAL_EXT, GL_LAYOUT_GENERAL_EXT, GL_LAYOUT_GENERAL_EXT };
            gl.glSemaphoreParameterui64vEXT(m_upD3dToGlSem, GL_D3D12_FENCE_VALUE_EXT, &waitVal);
            gl.glWaitSemaphoreEXT(m_upD3dToGlSem, 0, nullptr, 4, allTexs, allLayouts);
            if (!m_upGpuSyncVerified)
            {
                GLenum err = gl.glGetError ? gl.glGetError() : GL_NO_ERROR;
                if (err != GL_NO_ERROR)
                {
                    omwhdr::LogWarn("[GL-D3D12] Upscaler glWaitSemaphoreEXT error 0x%X; falling back to CPU sync", err);
                    m_upGpuSyncActive = false;
                    WaitForGpuIdle();
                }
                else
                {
                    m_upGpuSyncVerified = true;
                    omwhdr::LogInfo("[GL-D3D12] Upscaler GPU semaphore round-trip verified (GL_NO_ERROR)");
                }
            }
        }
        else
        {
            WaitForGpuIdle();
        }

        // 5. Blit full-res upscaled result from sh.displayOut (Y-flipped back to GL bottom-up) into OpenMW's draw FBO
        {
            GLint prevRead = 0, prevDraw = 0;
            GLboolean prevScissor = gl.glIsEnabled(GL_SCISSOR_TEST);
            gl.glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &prevRead);
            gl.glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &prevDraw);
            if (prevScissor) gl.glDisable(GL_SCISSOR_TEST);

            gl.glBindFramebuffer(GL_READ_FRAMEBUFFER, sh.displayOut.glFbo);
            gl.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, dstDrawFbo);
            gl.glBlitFramebuffer(0, 0, m_width, m_height, 0, m_height, m_width, 0, GL_COLOR_BUFFER_BIT, GL_NEAREST);

            gl.glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(prevRead));
            gl.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(prevDraw));
            if (prevScissor) gl.glEnable(GL_SCISSOR_TEST);
        }

        m_upRanThisFrame = true;
        m_lastUpSlot = slot;
        return true;
    }

    bool D3D12StreamlinePresenter::PresentFrame(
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
        bool uiColorKeyBlack)
    {
        if (!m_initialized || !m_proxySwapChain || !glSceneTex)
        {
            m_curFrameToken = nullptr;
            m_upRanThisFrame = false;
            return false;
        }

        // Capture & auto-reset per-frame upscaler handoff state on exit
        const bool upActiveThisFrame = m_upRanThisFrame;
        const uint32_t upSlot = m_lastUpSlot;
        const int fgDepthW = upActiveThisFrame ? m_lastUpRenderW : m_width;
        const int fgDepthH = upActiveThisFrame ? m_lastUpRenderH : m_height;
        const float fgJitterX = upActiveThisFrame ? m_lastUpJitterX : 0.0f;
        const float fgJitterY = upActiveThisFrame ? m_lastUpJitterY : 0.0f;
        ID3D12Resource* fgDepthRes = upActiveThisFrame ? m_upSlots[upSlot].depthIn.d3dTex.Get() : m_sharedDepth.d3dTex.Get();
        ID3D12Resource* fgMvecRes  = upActiveThisFrame ? m_upSlots[upSlot].mvecIn.d3dTex.Get()  : m_sharedMvec.d3dTex.Get();
        const bool haveFgDepthMvec = upActiveThisFrame || (glDepthTex != 0 && glMvecTex != 0);

        struct FrameHandoffReset
        {
            void*& tok;
            bool& ran;
            ~FrameHandoffReset() { tok = nullptr; ran = false; }
        } handoffReset{ m_curFrameToken, m_upRanThisFrame };

        // Keep child window sized to parent client area without blocking parent thread
        RECT rc{};
        if (GetClientRect(m_parentHwnd, &rc))
        {
            int cw = rc.right - rc.left;
            int ch = rc.bottom - rc.top;
            if (cw > 0 && ch > 0 && (cw != m_width || ch != m_height))
                return false; // Caller will re-init on resize
        }

        // Update color space if Windows HDR toggled live
        if (hdrDisplayActive != m_hdrColorSpaceActive)
        {
            m_hdrColorSpaceActive = hdrDisplayActive;
            m_proxySwapChain->SetColorSpace1(hdrDisplayActive
                ? DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020
                : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
        }

        // Acquire current swapchain backbuffer index & wait BEFORE CPU-sync fallback overwrites shared textures!
        const uint32_t bbIdx = m_proxySwapChain->GetCurrentBackBufferIndex();
        if (m_fence->GetCompletedValue() < m_fenceValues[bbIdx])
        {
            m_fence->SetEventOnCompletion(m_fenceValues[bbIdx], m_fenceEvent);
            WaitForSingleObject(m_fenceEvent, 2000);
        }

        // 1. Copy OpenMW's GL textures into the 4 shared D3D12 textures (Y-flipped to DX top-down).
        {
            GLint prevRead = 0, prevDraw = 0;
            GLboolean prevScissor = gl.glIsEnabled(GL_SCISSOR_TEST);
            gl.glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &prevRead);
            gl.glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &prevDraw);
            if (prevScissor) gl.glDisable(GL_SCISSOR_TEST);

            auto blitFlipY = [&](GLuint srcTex, GLuint dstFbo, int srcW, int srcH) {
                if (!srcTex || !dstFbo) return;
                gl.glBindFramebuffer(GL_READ_FRAMEBUFFER, m_glReadFbo);
                gl.glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, srcTex, 0);
                gl.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, dstFbo);
                gl.glBlitFramebuffer(0, 0, srcW, srcH, 0, m_height, m_width, 0, GL_COLOR_BUFFER_BIT, GL_NEAREST);
            };

            blitFlipY(glSceneTex, m_sharedScene.glFbo, m_width, m_height);
            if (hasUiOverlay && glUiTex)
                blitFlipY(glUiTex, m_sharedUi.glFbo, m_width, m_height);
            // When upscaler ran this frame, D3D12 already has clean render-res depth & unjittered MVs in m_upSlots[upSlot].
            // For FG debug views 1..3 during upscaling, stretch the exact active [0..fgDepthW, 0..fgDepthH] region to full screen.
            if (!upActiveThisFrame || (fg.debugView >= 1 && fg.debugView <= 3))
            {
                const int srcW = upActiveThisFrame ? fgDepthW : m_width;
                const int srcH = upActiveThisFrame ? fgDepthH : m_height;
                if (glDepthTex)
                    blitFlipY(glDepthTex, m_sharedDepth.glFbo, srcW, srcH);
                if (glMvecTex)
                    blitFlipY(glMvecTex, m_sharedMvec.glFbo, srcW, srcH);
            }

            gl.glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(prevRead));
            gl.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(prevDraw));
            if (prevScissor) gl.glEnable(GL_SCISSOR_TEST);

            // Zero-stall GPU semaphore handoff GL -> D3D12
            if (m_upGpuSyncActive)
            {
                const uint64_t sigVal = ++m_upGlToD3dVal;
                const GLuint fgTexs[4] = { m_sharedScene.glTex, m_sharedUi.glTex, m_sharedDepth.glTex, m_sharedMvec.glTex };
                const GLenum fgLayouts[4] = { GL_LAYOUT_GENERAL_EXT, GL_LAYOUT_GENERAL_EXT, GL_LAYOUT_GENERAL_EXT, GL_LAYOUT_GENERAL_EXT };
                gl.glSemaphoreParameterui64vEXT(m_upGlToD3dSem, GL_D3D12_FENCE_VALUE_EXT, &sigVal);
                gl.glSignalSemaphoreEXT(m_upGlToD3dSem, 0, nullptr, 4, fgTexs, fgLayouts);
                gl.glFlush();
            }
            else
            {
                gl.glFinish();
            }
        }

        // 2. Streamline frame token + Reflex markers (reuses token created by DLSS-SR in ExecuteUpscale).
        sl::FrameToken* frameToken = static_cast<sl::FrameToken*>(m_curFrameToken);
        const bool constantsAlreadySetByDlssSr = (frameToken != nullptr);
        sl::ViewportHandle viewport(0);
        uint32_t thisFrame = m_frameIndex;

        if (!frameToken && m_slInitialized && g_sl.getNewFrameToken)
        {
            thisFrame = ++m_frameIndex;
            g_sl.getNewFrameToken(frameToken, &thisFrame);
            if (frameToken && m_activeBackend == 1)
            {
                if (g_sl.reflexSleep) g_sl.reflexSleep(*frameToken);
                if (g_sl.pclSetMarker)
                {
                    g_sl.pclSetMarker(sl::PCLMarker::eSimulationStart, *frameToken);
                    g_sl.pclSetMarker(sl::PCLMarker::eSimulationEnd, *frameToken);
                    g_sl.pclSetMarker(sl::PCLMarker::eRenderSubmitStart, *frameToken);
                }
            }
        }

        // 4. Record D3D12 HDR10 composite pass (Backbuffer + HUDless HDR10 + UI Alpha)
        m_cmdAllocators[bbIdx]->Reset();
        m_cmdList->Reset(m_cmdAllocators[bbIdx].Get(), m_pso.Get());

        const D3D12_RESOURCE_STATES hudlessReadState = (m_activeBackend == 2)
            ? (D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
            : D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;

        Transition(m_cmdList.Get(), m_backBuffers[bbIdx].Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
        Transition(m_cmdList.Get(), m_hudlessHdr10.Get(), hudlessReadState, D3D12_RESOURCE_STATE_RENDER_TARGET);
        Transition(m_cmdList.Get(), m_uiAlphaTex.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);

        D3D12_CPU_DESCRIPTOR_HANDLE rtvBase = m_rtvHeap->GetCPUDescriptorHandleForHeapStart();
        D3D12_CPU_DESCRIPTOR_HANDLE rtvs[3] = {
            { rtvBase.ptr + static_cast<SIZE_T>(bbIdx) * m_rtvStride },
            { rtvBase.ptr + static_cast<SIZE_T>(kBufferCount + 0) * m_rtvStride },
            { rtvBase.ptr + static_cast<SIZE_T>(kBufferCount + 1) * m_rtvStride }
        };
        m_cmdList->OMSetRenderTargets(3, rtvs, FALSE, nullptr);

        D3D12_VIEWPORT vp{};
        vp.Width = static_cast<float>(m_width);
        vp.Height = static_cast<float>(m_height);
        vp.MaxDepth = 1.0f;
        D3D12_RECT scissor{ 0, 0, m_width, m_height };
        m_cmdList->RSSetViewports(1, &vp);
        m_cmdList->RSSetScissorRects(1, &scissor);

        ID3D12DescriptorHeap* heaps[] = { m_srvHeap.Get() };
        m_cmdList->SetDescriptorHeaps(1, heaps);
        m_cmdList->SetGraphicsRootSignature(m_rootSig.Get());

        struct RootConsts { float uiScale; float fallbackScale; uint32_t flags; uint32_t debugView; float resX; float resY; } rcConsts{};
        rcConsts.uiScale = uiPaperWhiteNits / 80.0f;
        rcConsts.fallbackScale = fallbackSdrNits / 80.0f;
        rcConsts.flags = (sceneIsHdrLinear ? 1u : 0u) | (hasUiOverlay ? 2u : 0u) | (m_hdrColorSpaceActive ? 4u : 0u) | (uiColorKeyBlack ? 8u : 0u);
        rcConsts.debugView = static_cast<uint32_t>(std::clamp(fg.debugView, 0, 5));
        rcConsts.resX = static_cast<float>(m_width);
        rcConsts.resY = static_cast<float>(m_height);
        m_cmdList->SetGraphicsRoot32BitConstants(0, 6, &rcConsts, 0);
        m_cmdList->SetGraphicsRootDescriptorTable(1, m_srvHeap->GetGPUDescriptorHandleForHeapStart());
        m_cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        m_cmdList->DrawInstanced(3, 1, 0, 0);

        if (rcConsts.debugView == 1u || rcConsts.debugView == 2u)
            Transition(m_cmdList.Get(), m_sharedMvec.d3dTex.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        else if (rcConsts.debugView == 3u)
            Transition(m_cmdList.Get(), m_sharedDepth.d3dTex.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);

        Transition(m_cmdList.Get(), m_backBuffers[bbIdx].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
        Transition(m_cmdList.Get(), m_hudlessHdr10.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, hudlessReadState);
        Transition(m_cmdList.Get(), m_uiAlphaTex.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);

        // 5A. AMD FSR 3.1 Frame Generation path
        if (m_activeBackend == 2 && m_fsr3Initialized)
        {
            if (cam.valid)
                EnsureFsrFgContext(cam.depthInverted, hdrDisplayActive);
            if (!m_ffxFgCtx)
                return false;

            LARGE_INTEGER nowQpc{};
            QueryPerformanceCounter(&nowQpc);
            float dtMs = 16.666f;
            if (m_lastFrameTimeQpc != 0 && m_qpcFreq > 0)
            {
                double dt = static_cast<double>(nowQpc.QuadPart - m_lastFrameTimeQpc) * 1000.0 / static_cast<double>(m_qpcFreq);
                dtMs = static_cast<float>(std::clamp(dt, 0.5, 100.0));
            }
            m_lastFrameTimeQpc = static_cast<uint64_t>(nowQpc.QuadPart);

            bool reset = !m_hasPrevCam || (cam.valid && cam.isInterior != m_prevIsInterior);
            if (cam.valid && m_hasPrevCam)
            {
                float dx = cam.eyePos[0] - m_prevCamPos[0];
                float dy = cam.eyePos[1] - m_prevCamPos[1];
                float dz = cam.eyePos[2] - m_prevCamPos[2];
                if (dx * dx + dy * dy + dz * dz > 500.0f * 500.0f)
                    reset = true;
            }
            if (cam.valid)
            {
                m_prevCamPos[0] = cam.eyePos[0];
                m_prevCamPos[1] = cam.eyePos[1];
                m_prevCamPos[2] = cam.eyePos[2];
                m_prevIsInterior = cam.isInterior;
                m_hasPrevCam = true;
            }
            m_lastReset = reset;

            const bool canRunFsr = (fg.mode != 0) && (fg.debugView == 0) &&
                                   cam.valid && haveFgDepthMvec;
            const uint64_t fid = ++m_fsrFrameId;

            if (!m_fsrFgStateLoggedValid || canRunFsr != m_fsrFgEnabledLogged)
            {
                omwhdr::LogInfo("[FSR3] Frame Generation -> %s (2x, render=%dx%d, uiHudless=%d, debugView=%d)",
                    canRunFsr ? "ON" : "OFF", fgDepthW, fgDepthH,
                    (fg.uiRecomposition && hasUiOverlay) ? 1 : 0, fg.debugView);
                m_fsrFgEnabledLogged = canRunFsr;
                m_fsrFgStateLoggedValid = true;
            }

            ffxConfigureDescFrameGeneration cfg{};
            cfg.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
            cfg.swapChain = m_proxySwapChain.Get();
            cfg.presentCallback = nullptr;
            cfg.presentCallbackUserContext = nullptr;
            cfg.frameGenerationCallback = &Fsr3FrameGenDispatchCallback;
            cfg.frameGenerationCallbackUserContext = &g_fsr3CbCtx;
            cfg.frameGenerationEnabled = canRunFsr;
            cfg.allowAsyncWorkloads = false;
            cfg.HUDLessColor = (canRunFsr && fg.uiRecomposition && hasUiOverlay)
                ? ffxApiGetResourceDX12(m_hudlessHdr10.Get(), FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ)
                : FfxApiResource{};
            cfg.flags = 0;
            cfg.onlyPresentGenerated = false;
            cfg.generationRect = { 0, 0, m_width, m_height };
            cfg.frameID = fid;
            g_ffx.configure(&m_ffxFgCtx, &cfg.header);

            if (canRunFsr)
            {
                Transition(m_cmdList.Get(), fgDepthRes, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                Transition(m_cmdList.Get(), fgMvecRes,  D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

                ffxDispatchDescFrameGenerationPrepareV2 prep{};
                prep.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
                prep.frameID = fid;
                prep.flags = 0;
                prep.commandList = m_cmdList.Get();
                prep.renderSize = { static_cast<uint32_t>(fgDepthW), static_cast<uint32_t>(fgDepthH) };
                prep.jitterOffset = { fgJitterX, fgJitterY };
                prep.motionVectorScale = { static_cast<float>(fgDepthW), static_cast<float>(fgDepthH) };
                prep.frameTimeDelta = dtMs;
                prep.reset = reset;
                prep.cameraNear = cam.nearPlane;
                prep.cameraFar = cam.farPlane;
                prep.cameraFovAngleVertical = cam.fovRad;
                prep.viewSpaceToMetersFactor = 0.0142875f;
                prep.depth = ffxApiGetResourceDX12(fgDepthRes, FFX_API_RESOURCE_STATE_COMPUTE_READ);
                prep.motionVectors = ffxApiGetResourceDX12(fgMvecRes, FFX_API_RESOURCE_STATE_COMPUTE_READ);

                sl::float4x4 viewToWorld = ToSlMat(cam.invView);
                prep.cameraPosition[0] = cam.eyePos[0]; prep.cameraPosition[1] = cam.eyePos[1]; prep.cameraPosition[2] = cam.eyePos[2];
                prep.cameraRight[0]    = viewToWorld[0].x; prep.cameraRight[1]    = viewToWorld[0].y; prep.cameraRight[2]    = viewToWorld[0].z;
                prep.cameraUp[0]       = viewToWorld[1].x; prep.cameraUp[1]       = viewToWorld[1].y; prep.cameraUp[2]       = viewToWorld[1].z;
                prep.cameraForward[0]  = -viewToWorld[2].x; prep.cameraForward[1] = -viewToWorld[2].y; prep.cameraForward[2] = -viewToWorld[2].z;

                g_ffx.dispatch(&m_ffxFgCtx, &prep.header);

                Transition(m_cmdList.Get(), fgDepthRes, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
                Transition(m_cmdList.Get(), fgMvecRes,  D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
            }
            else
            {
                m_lastPresentedCount = 1;
            }

            m_cmdList->Close();
            if (m_upGpuSyncActive)
                m_cmdQueue->Wait(m_upGlToD3dFence.Get(), m_upGlToD3dVal);
            ID3D12CommandList* lists[] = { m_cmdList.Get() };
            m_cmdQueue->ExecuteCommandLists(1, lists);

            const UINT presentFlags = m_allowTearing ? DXGI_PRESENT_ALLOW_TEARING : 0;
            HRESULT hr = m_proxySwapChain->Present(0, presentFlags);

            m_fenceValues[bbIdx] = m_nextFenceValue++;
            m_cmdQueue->Signal(m_fence.Get(), m_fenceValues[bbIdx]);
            if (m_upGpuSyncActive)
            {
                const uint64_t waitVal = ++m_upD3dToGlVal;
                m_cmdQueue->Signal(m_upD3dToGlFence.Get(), waitVal);
                const GLuint fgTexs[4] = { m_sharedScene.glTex, m_sharedUi.glTex, m_sharedDepth.glTex, m_sharedMvec.glTex };
                const GLenum fgLayouts[4] = { GL_LAYOUT_GENERAL_EXT, GL_LAYOUT_GENERAL_EXT, GL_LAYOUT_GENERAL_EXT, GL_LAYOUT_GENERAL_EXT };
                gl.glSemaphoreParameterui64vEXT(m_upD3dToGlSem, GL_D3D12_FENCE_VALUE_EXT, &waitVal);
                gl.glWaitSemaphoreEXT(m_upD3dToGlSem, 0, nullptr, 4, fgTexs, fgLayouts);
            }
            return SUCCEEDED(hr);
        }

        // 5B. NVIDIA Streamline DLSS-G path (HDR10 and SDR)
        const bool fgRequested = (fg.mode == 1 && fg.multiplier >= 2) || (fg.mode == 2);
        const bool canRunFg = (m_activeBackend == 1) && m_slInitialized && m_dlssGSupported && frameToken &&
                              fgRequested && cam.valid && haveFgDepthMvec;

        if (m_activeBackend == 1 && m_slInitialized && frameToken)
        {
            if (m_reflexSupported && g_sl.reflexSetOptions)
            {
                // NVIDIA DLSS-G strictly requires Reflex to be active (otherwise SL returns eDLSSGStatusFailReflexNotDetectedAtRuntime).
                int rMode = std::clamp(fg.reflexMode, 0, 2);
                if (canRunFg && rMode == 0)
                    rMode = 1;
                if (rMode != m_appliedReflexMode)
                {
                    sl::ReflexOptions ro{};
                    ro.mode = (rMode == 0) ? sl::ReflexMode::eOff
                            : (rMode == 1) ? sl::ReflexMode::eLowLatency
                                           : sl::ReflexMode::eLowLatencyWithBoost;
                    g_sl.reflexSetOptions(ro);
                    omwhdr::LogInfo("[SL] Reflex mode -> %s", rMode == 0 ? "OFF" : (rMode == 1 ? "ON" : "ON + Boost"));
                    m_appliedReflexMode = rMode;
                }
            }

            // Keep previous-frame camera state fresh even when DLSS-SR already uploaded constants,
            // so toggling SR off mid-turn with DLSS-G on has zero stale-matrix frame!
            if (cam.valid && constantsAlreadySetByDlssSr)
            {
                std::memcpy(m_prevViewToWorld, cam.invView, sizeof(m_prevViewToWorld));
                std::memcpy(m_prevViewToClip, cam.proj, sizeof(m_prevViewToClip));
                m_prevCamPos[0] = cam.eyePos[0];
                m_prevCamPos[1] = cam.eyePos[1];
                m_prevCamPos[2] = cam.eyePos[2];
                m_prevIsInterior = cam.isInterior;
                m_hasPrevCam = true;
            }
            // Only call slSetConstants here if DLSS-SR didn't already set them for this exact frameToken!
            if (cam.valid && !constantsAlreadySetByDlssSr)
            {
                sl::Constants consts{};
                consts.cameraViewToClip = ToSlMat(cam.proj);
                sl::matrixFullInvert(consts.clipToCameraView, consts.cameraViewToClip);

                sl::float4x4 viewToWorld = ToSlMat(cam.invView);
                consts.cameraRight = sl::float3(viewToWorld[0].x, viewToWorld[0].y, viewToWorld[0].z);
                consts.cameraUp    = sl::float3(viewToWorld[1].x, viewToWorld[1].y, viewToWorld[1].z);
                consts.cameraFwd   = sl::float3(-viewToWorld[2].x, -viewToWorld[2].y, -viewToWorld[2].z);
                consts.cameraPos   = sl::float3(cam.eyePos[0], cam.eyePos[1], cam.eyePos[2]);

                bool reset = !m_hasPrevCam || (cam.isInterior != m_prevIsInterior);
                if (m_hasPrevCam)
                {
                    float dx = cam.eyePos[0] - m_prevCamPos[0];
                    float dy = cam.eyePos[1] - m_prevCamPos[1];
                    float dz = cam.eyePos[2] - m_prevCamPos[2];
                    if (dx * dx + dy * dy + dz * dz > 500.0f * 500.0f)
                        reset = true;
                }

                if (m_hasPrevCam && !reset)
                {
                    sl::float4x4 prevV2W = ToSlMat(m_prevViewToWorld);
                    sl::float4x4 prevV2C = ToSlMat(m_prevViewToClip);
                    sl::float4x4 camToPrevCam{};
                    sl::calcCameraToPrevCamera(camToPrevCam, viewToWorld, prevV2W);
                    sl::float4x4 clipToPrevCam{};
                    sl::matrixMul(clipToPrevCam, consts.clipToCameraView, camToPrevCam);
                    sl::matrixMul(consts.clipToPrevClip, clipToPrevCam, prevV2C);
                    sl::matrixFullInvert(consts.prevClipToClip, consts.clipToPrevClip);
                }
                else
                {
                    const float id[16] = { 1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1 };
                    consts.clipToPrevClip = ToSlMat(id);
                    consts.prevClipToClip = ToSlMat(id);
                }

                std::memcpy(m_prevViewToWorld, cam.invView, sizeof(m_prevViewToWorld));
                std::memcpy(m_prevViewToClip, cam.proj, sizeof(m_prevViewToClip));
                m_prevCamPos[0] = cam.eyePos[0];
                m_prevCamPos[1] = cam.eyePos[1];
                m_prevCamPos[2] = cam.eyePos[2];
                m_prevIsInterior = cam.isInterior;
                m_hasPrevCam = true;

                consts.jitterOffset = sl::float2(fgJitterX, fgJitterY);
                consts.cameraPinholeOffset = sl::float2(0.0f, 0.0f);
                consts.mvecScale = sl::float2(1.0f, 1.0f);
                consts.cameraNear = cam.nearPlane;
                consts.cameraFar = cam.farPlane;
                consts.cameraFOV = cam.fovRad;
                consts.cameraAspectRatio = static_cast<float>(m_width) / static_cast<float>(m_height);
                consts.depthInverted = cam.depthInverted ? sl::Boolean::eTrue : sl::Boolean::eFalse;
                consts.cameraMotionIncluded = sl::Boolean::eTrue;
                consts.motionVectors3D = sl::Boolean::eFalse;
                consts.reset = reset ? sl::Boolean::eTrue : sl::Boolean::eFalse;
                consts.orthographicProjection = sl::Boolean::eFalse;
                consts.motionVectorsDilated = sl::Boolean::eFalse;
                consts.motionVectorsJittered = sl::Boolean::eFalse;

                g_sl.setConstants(consts, *frameToken, viewport);
            }

            if (canRunFg && g_sl.setTagForFrame)
            {
                sl::Extent fullExt{ 0, 0, static_cast<uint32_t>(m_width), static_cast<uint32_t>(m_height) };
                sl::Extent depthExt{ 0, 0, static_cast<uint32_t>(fgDepthW), static_cast<uint32_t>(fgDepthH) };
                sl::Resource rDepth(sl::ResourceType::eTex2d, fgDepthRes, D3D12_RESOURCE_STATE_COMMON);
                sl::Resource rMvec(sl::ResourceType::eTex2d, fgMvecRes, D3D12_RESOURCE_STATE_COMMON);
                sl::Resource rHudless(sl::ResourceType::eTex2d, m_hudlessHdr10.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                sl::Resource rUiAlpha(sl::ResourceType::eTex2d, m_uiAlphaTex.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);

                sl::ResourceTag tags[5] = {
                    sl::ResourceTag(nullptr,   sl::kBufferTypeBackbuffer,    sl::ResourceLifecycle::eValidUntilPresent, &fullExt),
                    sl::ResourceTag(&rDepth,   sl::kBufferTypeDepth,         sl::ResourceLifecycle::eValidUntilPresent, &depthExt),
                    sl::ResourceTag(&rMvec,    sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilPresent, &depthExt),
                    sl::ResourceTag(&rHudless, sl::kBufferTypeHUDLessColor,  sl::ResourceLifecycle::eValidUntilPresent, &fullExt),
                    sl::ResourceTag(&rUiAlpha, sl::kBufferTypeUIAlpha,       sl::ResourceLifecycle::eValidUntilPresent, &fullExt),
                };
                g_sl.setTagForFrame(*frameToken, viewport, tags, 5, m_cmdList.Get());
            }

            if (m_dlssGSupported && g_sl.dlssgSetOptions)
            {
                FgSettings desired{};
                if (canRunFg)
                {
                    desired = fg;
                    if (desired.mode == 2 && !m_dynamicMfgSupported)
                    {
                        desired.mode = 1;
                        desired.multiplier = std::clamp(desired.multiplier, 2, static_cast<int>(m_maxFramesToGen + 1));
                    }
                    else if (desired.mode == 1)
                    {
                        desired.multiplier = std::clamp(desired.multiplier, 2, static_cast<int>(m_maxFramesToGen + 1));
                    }
                }
                else
                {
                    desired.mode = 0;
                    desired.multiplier = 1;
                    desired.dynamicTargetFps = fg.dynamicTargetFps;
                    desired.uiRecomposition = fg.uiRecomposition;
                }

                const bool changed = !m_appliedFgValid ||
                    desired.mode != m_appliedFg.mode ||
                    desired.multiplier != m_appliedFg.multiplier ||
                    std::fabs(desired.dynamicTargetFps - m_appliedFg.dynamicTargetFps) > 0.5f ||
                    desired.uiRecomposition != m_appliedFg.uiRecomposition;

                if (changed)
                {
                    sl::DLSSGOptions opts{};
                    if (desired.mode == 2)
                    {
                        opts.mode = sl::DLSSGMode::eDynamic;
                        opts.dynamicTargetFrameRate = (desired.dynamicTargetFps >= 30.0f) ? desired.dynamicTargetFps : 0.0f;
                    }
                    else if (desired.mode == 1)
                    {
                        opts.mode = sl::DLSSGMode::eOn;
                        opts.numFramesToGenerate = static_cast<uint32_t>(desired.multiplier - 1);
                    }
                    else
                    {
                        opts.mode = sl::DLSSGMode::eOff;
                        opts.numFramesToGenerate = 1;
                    }
                    opts.flags = sl::DLSSGFlags::eRetainResourcesWhenOff | sl::DLSSGFlags::eEnableFullscreenMenuDetection;
                    opts.enableUserInterfaceRecomposition = desired.uiRecomposition ? sl::Boolean::eTrue : sl::Boolean::eFalse;
                    sl::Result sr = g_sl.dlssgSetOptions(viewport, opts);
                    omwhdr::LogInfo("[SL] DLSS-G -> mode=%s mult=%dx dynTarget=%.0f uiRecomp=%d (res=%d)",
                        desired.mode == 2 ? "DYNAMIC" : (desired.mode == 1 ? "FIXED" : "OFF"),
                        desired.multiplier, desired.dynamicTargetFps, desired.uiRecomposition ? 1 : 0,
                        static_cast<int>(sr));
                    m_appliedFg = desired;
                    m_appliedFgValid = true;
                }
            }
        }

        m_cmdList->Close();
        if (m_upGpuSyncActive)
            m_cmdQueue->Wait(m_upGlToD3dFence.Get(), m_upGlToD3dVal);
        ID3D12CommandList* lists[] = { m_cmdList.Get() };
        m_cmdQueue->ExecuteCommandLists(1, lists);

        if (m_activeBackend == 1 && m_slInitialized && frameToken && g_sl.pclSetMarker)
        {
            g_sl.pclSetMarker(sl::PCLMarker::eRenderSubmitEnd, *frameToken);
            g_sl.pclSetMarker(sl::PCLMarker::ePresentStart, *frameToken);
        }

        const UINT presentFlags = m_allowTearing ? DXGI_PRESENT_ALLOW_TEARING : 0;
        HRESULT hr = m_proxySwapChain->Present(0, presentFlags);

        if (m_activeBackend == 1 && m_slInitialized && frameToken && g_sl.pclSetMarker)
            g_sl.pclSetMarker(sl::PCLMarker::ePresentEnd, *frameToken);

        m_fenceValues[bbIdx] = m_nextFenceValue++;
        m_cmdQueue->Signal(m_fence.Get(), m_fenceValues[bbIdx]);
        if (m_upGpuSyncActive)
        {
            const uint64_t waitVal = ++m_upD3dToGlVal;
            m_cmdQueue->Signal(m_upD3dToGlFence.Get(), waitVal);
            const GLuint fgTexs[4] = { m_sharedScene.glTex, m_sharedUi.glTex, m_sharedDepth.glTex, m_sharedMvec.glTex };
            const GLenum fgLayouts[4] = { GL_LAYOUT_GENERAL_EXT, GL_LAYOUT_GENERAL_EXT, GL_LAYOUT_GENERAL_EXT, GL_LAYOUT_GENERAL_EXT };
            gl.glSemaphoreParameterui64vEXT(m_upD3dToGlSem, GL_D3D12_FENCE_VALUE_EXT, &waitVal);
            gl.glWaitSemaphoreEXT(m_upD3dToGlSem, 0, nullptr, 4, fgTexs, fgLayouts);
        }

        // Query live DLSS-G status, actual presented frame count, and dynamic max multiplier
        // (dynamically honors any external Streamline capability updates, e.g. RTX 30/40 unlockers).
        if (m_activeBackend == 0)
        {
            m_lastPresentedCount = 1;
        }
        else if (m_activeBackend == 1 && m_slInitialized && m_dlssGSupported && g_sl.dlssgGetState && (thisFrame % 30 == 0))
        {
            sl::DLSSGState st{};
            if (g_sl.dlssgGetState(viewport, st, nullptr) == sl::Result::eOk)
            {
                m_lastPresentedCount = st.numFramesActuallyPresented;
                if (st.numFramesToGenerateMax >= 1 && st.numFramesToGenerateMax != m_maxFramesToGen)
                    m_maxFramesToGen = st.numFramesToGenerateMax;
                if (st.status != sl::DLSSGStatus::eOk)
                    omwhdr::LogWarn("[SL] DLSS-G runtime status=0x%X (frame=%u)", static_cast<uint32_t>(st.status), thisFrame);
            }
        }

        return SUCCEEDED(hr);
    }
}
