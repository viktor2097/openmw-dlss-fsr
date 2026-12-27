#include "dlss_nr_pass.hpp"
#include "config.hpp"

#include <d3dcompiler.h>
#include <psapi.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <string_view>
#include <vector>

namespace omwfg
{
    namespace
    {
        // Minimal public NGX D3D12 ABI definitions (zero proprietary NVIDIA headers).
        // Vtable order matches NVIDIA's nvsdk_ngx_params.h identically on MSVC x64.
        struct ID3D11Resource;
        struct NVSDK_NGX_Handle;

        enum NVSDK_NGX_Result : unsigned int
        {
            NVSDK_NGX_Result_Success = 0x1u,
            NVSDK_NGX_Result_Fail    = 0xBAD00000u,
        };

        constexpr unsigned int kNgxVersionApi = 0x0000015u;
        constexpr int kNgxFeatureNeuralRendering = 18;
        constexpr unsigned long long kNgxGenericAppId = 0x24480451ull;
        constexpr unsigned int kNgxResultCrashed = 0xBAD000FFu;

        inline bool NgxFailed(unsigned int r)
        {
            return (r & 0xFFF00000u) == NVSDK_NGX_Result_Fail;
        }

        struct NVSDK_NGX_Parameter
        {
            virtual void Set(const char* InName, unsigned long long InValue) = 0;
            virtual void Set(const char* InName, float InValue) = 0;
            virtual void Set(const char* InName, double InValue) = 0;
            virtual void Set(const char* InName, unsigned int InValue) = 0;
            virtual void Set(const char* InName, int InValue) = 0;
            virtual void Set(const char* InName, ID3D11Resource* InValue) = 0;
            virtual void Set(const char* InName, ID3D12Resource* InValue) = 0;
            virtual void Set(const char* InName, void* InValue) = 0;

            virtual NVSDK_NGX_Result Get(const char* InName, unsigned long long* OutValue) const = 0;
            virtual NVSDK_NGX_Result Get(const char* InName, float* OutValue) const = 0;
            virtual NVSDK_NGX_Result Get(const char* InName, double* OutValue) const = 0;
            virtual NVSDK_NGX_Result Get(const char* InName, unsigned int* OutValue) const = 0;
            virtual NVSDK_NGX_Result Get(const char* InName, int* OutValue) const = 0;
            virtual NVSDK_NGX_Result Get(const char* InName, ID3D11Resource** OutValue) const = 0;
            virtual NVSDK_NGX_Result Get(const char* InName, ID3D12Resource** OutValue) const = 0;
            virtual NVSDK_NGX_Result Get(const char* InName, void** OutValue) const = 0;

            virtual void Reset() = 0;
        };

        using PfnCoreGetCapParams   = unsigned int(__cdecl*)(NVSDK_NGX_Parameter**);
        using PfnCoreAllocParams    = unsigned int(__cdecl*)(NVSDK_NGX_Parameter**);
        using PfnCoreDestroyParams  = unsigned int(__cdecl*)(NVSDK_NGX_Parameter*);

        using PfnSnippetInitExt     = unsigned int(__cdecl*)(unsigned long long, const wchar_t*, ID3D12Device*, unsigned int, NVSDK_NGX_Parameter*);
        using PfnSnippetCreate      = unsigned int(__cdecl*)(ID3D12GraphicsCommandList*, int, NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
        using PfnSnippetEvaluate    = unsigned int(__cdecl*)(ID3D12GraphicsCommandList*, const NVSDK_NGX_Handle*, const NVSDK_NGX_Parameter*, void*);
        using PfnSnippetRelease     = unsigned int(__cdecl*)(NVSDK_NGX_Handle*);
        using PfnSnippetShutdown1   = unsigned int(__cdecl*)(ID3D12Device*);

        const char* NgxResultName(unsigned int r)
        {
            switch (r)
            {
            case 0x1u:        return "Success";
            case 0xBAD00001u: return "FAIL_FeatureNotSupported";
            case 0xBAD00002u: return "FAIL_PlatformError";
            case 0xBAD00003u: return "FAIL_FeatureAlreadyExists";
            case 0xBAD00004u: return "FAIL_FeatureNotFound";
            case 0xBAD00005u: return "FAIL_InvalidParameter";
            case 0xBAD00006u: return "FAIL_ScratchBufferTooSmall";
            case 0xBAD00007u: return "FAIL_NotInitialized";
            case 0xBAD00008u: return "FAIL_UnsupportedInputFormat";
            case 0xBAD00009u: return "FAIL_RWFlagMissing";
            case 0xBAD0000Au: return "FAIL_MissingInput";
            case 0xBAD0000Bu: return "FAIL_UnableToInitializeFeature";
            case 0xBAD0000Cu: return "FAIL_OutOfDate";
            case 0xBAD0000Du: return "FAIL_OutOfGPUMemory";
            case 0xBAD0000Eu: return "FAIL_UnsupportedFormat";
            case 0xBAD0000Fu: return "FAIL_UnableToWriteToAppDataPath";
            case 0xBAD00010u: return "FAIL_UnsupportedParameter";
            case 0xBAD00011u: return "FAIL_Denied";
            case 0xBAD00012u: return "FAIL_NotImplemented";
            case kNgxResultCrashed: return "SEH_Exception";
            default:          return "Unknown";
            }
        }

        // Thread-local IAT caller-path adapter for nvngx_dlssnr.dll only.
        // Only active during direct snippet calls on the calling thread; never alters other modules or processes.
        thread_local HMODULE g_tlsCallerAlias = nullptr;
        std::atomic<decltype(&GetModuleFileNameW)> g_origGetModuleFileNameW{ &GetModuleFileNameW };
        std::atomic<decltype(&GetModuleFileNameA)> g_origGetModuleFileNameA{ &GetModuleFileNameA };

        DWORD WINAPI NrCallerPathW(HMODULE hMod, LPWSTR buf, DWORD cap)
        {
            const auto orig = g_origGetModuleFileNameW.load(std::memory_order_acquire);
            if (g_tlsCallerAlias && hMod == g_tlsCallerAlias)
            {
                constexpr wchar_t kAlias[] = L"nvngx.dll";
                if (cap == 0)
                {
                    SetLastError(ERROR_INSUFFICIENT_BUFFER);
                    return 0;
                }
                const DWORD n = static_cast<DWORD>(std::min<size_t>(cap - 1, std::size(kAlias) - 1));
                std::memcpy(buf, kAlias, n * sizeof(wchar_t));
                buf[n] = L'\0';
                if (cap < std::size(kAlias))
                {
                    SetLastError(ERROR_INSUFFICIENT_BUFFER);
                    return cap;
                }
                return n;
            }
            return orig(hMod, buf, cap);
        }

        DWORD WINAPI NrCallerPathA(HMODULE hMod, LPSTR buf, DWORD cap)
        {
            const auto orig = g_origGetModuleFileNameA.load(std::memory_order_acquire);
            if (g_tlsCallerAlias && hMod == g_tlsCallerAlias)
            {
                constexpr char kAlias[] = "nvngx.dll";
                if (cap == 0)
                {
                    SetLastError(ERROR_INSUFFICIENT_BUFFER);
                    return 0;
                }
                const DWORD n = static_cast<DWORD>(std::min<size_t>(cap - 1, std::size(kAlias) - 1));
                std::memcpy(buf, kAlias, n);
                buf[n] = '\0';
                if (cap < std::size(kAlias))
                {
                    SetLastError(ERROR_INSUFFICIENT_BUFFER);
                    return cap;
                }
                return n;
            }
            return orig(hMod, buf, cap);
        }

        struct CallerScope
        {
            HMODULE prev = g_tlsCallerAlias;
            CallerScope()
            {
                HMODULE self = nullptr;
                GetModuleHandleExW(
                    GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                    reinterpret_cast<LPCWSTR>(&NrCallerPathW), &self);
                g_tlsCallerAlias = self;
            }
            ~CallerScope() { g_tlsCallerAlias = prev; }
        };

        struct ImportSlot
        {
            void** address = nullptr;
            bool   wide = true;
        };

        bool FindCallerPathImports(unsigned char* base, size_t imageSize, std::vector<ImportSlot>& outSlots)
        {
            outSlots.clear();
            auto inRange = [imageSize](size_t off, size_t len) {
                return off <= imageSize && len <= imageSize - off;
            };
            if (!inRange(0, sizeof(IMAGE_DOS_HEADER)))
                return false;
            const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
            if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew < 0 ||
                !inRange(static_cast<size_t>(dos->e_lfanew), sizeof(IMAGE_NT_HEADERS64)))
                return false;
            const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
            if (nt->Signature != IMAGE_NT_SIGNATURE ||
                nt->FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64 ||
                nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
                nt->FileHeader.SizeOfOptionalHeader < sizeof(IMAGE_OPTIONAL_HEADER64) ||
                nt->OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_IMPORT)
                return false;

            const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
            if (!dir.VirtualAddress || !inRange(dir.VirtualAddress, dir.Size))
                return false;

            std::vector<ImportSlot> found;
            for (size_t off = 0; off + sizeof(IMAGE_IMPORT_DESCRIPTOR) <= dir.Size; off += sizeof(IMAGE_IMPORT_DESCRIPTOR))
            {
                const auto* desc = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress + off);
                if (!desc->Name && !desc->FirstThunk && !desc->OriginalFirstThunk)
                {
                    outSlots = std::move(found);
                    return true;
                }
                if (!desc->FirstThunk)
                    return false;
                if (!desc->OriginalFirstThunk)
                    continue;

                for (size_t idx = 0;; ++idx)
                {
                    const size_t nameOff = static_cast<size_t>(desc->OriginalFirstThunk) + idx * sizeof(IMAGE_THUNK_DATA64);
                    const size_t slotOff = static_cast<size_t>(desc->FirstThunk) + idx * sizeof(IMAGE_THUNK_DATA64);
                    if (!inRange(nameOff, sizeof(IMAGE_THUNK_DATA64)) || !inRange(slotOff, sizeof(IMAGE_THUNK_DATA64)))
                        return false;
                    const ULONGLONG entry = reinterpret_cast<const IMAGE_THUNK_DATA64*>(base + nameOff)->u1.AddressOfData;
                    if (!entry)
                        break;
                    if (IMAGE_SNAP_BY_ORDINAL64(entry))
                        continue;
                    const size_t entryOff = static_cast<size_t>(entry);
                    if (!inRange(entryOff, sizeof(WORD) + 1))
                        return false;
                    const char* name = reinterpret_cast<const char*>(base + entryOff + sizeof(WORD));
                    const char* end = static_cast<const char*>(std::memchr(name, 0, imageSize - entryOff - sizeof(WORD)));
                    if (!end)
                        return false;
                    const std::string_view sym(name, static_cast<size_t>(end - name));
                    if (sym == "GetModuleFileNameW" || sym == "GetModuleFileNameA")
                    {
                        if (slotOff % alignof(void*) != 0)
                            return false;
                        found.push_back({ reinterpret_cast<void**>(base + slotOff), sym.back() == 'W' });
                    }
                }
            }
            return false;
        }

        bool ReplaceIatSlot(void** slot, void* expected, void* replacement)
        {
            if (!slot || *slot != expected)
                return false;
            DWORD oldProt = 0;
            if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &oldProt))
                return false;
            const bool ok = (InterlockedCompareExchangePointer(slot, replacement, expected) == expected);
            DWORD ignored = 0;
            VirtualProtect(slot, sizeof(void*), oldProt, &ignored);
            return ok;
        }

        // SEH-guarded snippet call wrappers (no C++ objects with destructors inside __try).
        unsigned int GuardedInitExt(
            PfnSnippetInitExt fn, unsigned long long appId, const wchar_t* dataPath,
            ID3D12Device* dev, unsigned int ver, NVSDK_NGX_Parameter* params, DWORD* outExc)
        {
            __try
            {
                volatile unsigned int r = fn(appId, dataPath, dev, ver, params);
                return r;
            }
            __except (outExc ? (*outExc = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) : EXCEPTION_EXECUTE_HANDLER)
            {
                return kNgxResultCrashed;
            }
        }

        unsigned int GuardedCreateFeature(
            PfnSnippetCreate fn, ID3D12GraphicsCommandList* cl, NVSDK_NGX_Parameter* params,
            NVSDK_NGX_Handle** outHandle, DWORD* outExc)
        {
            __try
            {
                volatile unsigned int r = fn(cl, kNgxFeatureNeuralRendering, params, outHandle);
                return r;
            }
            __except (outExc ? (*outExc = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) : EXCEPTION_EXECUTE_HANDLER)
            {
                return kNgxResultCrashed;
            }
        }

        unsigned int GuardedEvaluateFeature(
            PfnSnippetEvaluate fn, ID3D12GraphicsCommandList* cl, const NVSDK_NGX_Handle* handle,
            const NVSDK_NGX_Parameter* params, DWORD* outExc)
        {
            __try
            {
                volatile unsigned int r = fn(cl, handle, params, nullptr);
                return r;
            }
            __except (outExc ? (*outExc = GetExceptionCode(), EXCEPTION_EXECUTE_HANDLER) : EXCEPTION_EXECUTE_HANDLER)
            {
                return kNgxResultCrashed;
            }
        }

        unsigned int GuardedReleaseFeature(PfnSnippetRelease fn, NVSDK_NGX_Handle* handle)
        {
            __try
            {
                volatile unsigned int r = fn(handle);
                return r;
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                return kNgxResultCrashed;
            }
        }

        unsigned int GuardedShutdown1(PfnSnippetShutdown1 fn, ID3D12Device* dev)
        {
            __try
            {
                volatile unsigned int r = fn(dev);
                return r;
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                return kNgxResultCrashed;
            }
        }

        std::wstring FindNgxCorePathFromRegistry()
        {
            const struct { const wchar_t* subkey; const wchar_t* value; } kQueries[] = {
                { L"SYSTEM\\CurrentControlSet\\Services\\nvlddmkm\\NGXCore", L"NGXPath" },
                { L"SOFTWARE\\NVIDIA Corporation\\Global\\NGXCore",          L"FullPath" },
            };
            for (const auto& q : kQueries)
            {
                HKEY hk = nullptr;
                if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, q.subkey, 0, KEY_READ, &hk) == ERROR_SUCCESS)
                {
                    wchar_t buf[MAX_PATH * 2]{};
                    DWORD cb = sizeof(buf);
                    DWORD type = 0;
                    LSTATUS st = RegQueryValueExW(hk, q.value, nullptr, &type, reinterpret_cast<LPBYTE>(buf), &cb);
                    RegCloseKey(hk);
                    if (st == ERROR_SUCCESS && (type == REG_SZ || type == REG_EXPAND_SZ) && buf[0])
                    {
                        std::filesystem::path p(buf);
                        if (std::filesystem::is_directory(p))
                            p /= L"_nvngx.dll";
                        if (std::filesystem::exists(p))
                            return p.wstring();
                    }
                }
            }
            return {};
        }

        std::wstring GetWritableNgxDataDir()
        {
            wchar_t localAppData[MAX_PATH]{};
            DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, MAX_PATH);
            std::filesystem::path dir = (n > 0 && n < MAX_PATH)
                ? (std::filesystem::path(localAppData) / L"openmw-dlss-fsr" / L"ngx")
                : (std::filesystem::temp_directory_path() / L"openmw-dlss-fsr-ngx");
            std::error_code ec;
            std::filesystem::create_directories(dir, ec);
            return dir.wstring();
        }

        void Transition(
            ID3D12GraphicsCommandList* cl,
            ID3D12Resource* res,
            D3D12_RESOURCE_STATES before,
            D3D12_RESOURCE_STATES after)
        {
            if (!cl || !res || before == after) return;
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
            if (!cl || !res) return;
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            b.UAV.pResource = res;
            cl->ResourceBarrier(1, &b);
        }

        bool SettingsDiffer(const DlssNrSettings& a, const DlssNrSettings& b)
        {
            return a.style != b.style ||
                   a.preset != b.preset ||
                   a.passes != b.passes ||
                   a.useAutoMask != b.useAutoMask ||
                   a.maskBlend != b.maskBlend ||
                   std::fabs(a.intensity - b.intensity) > 1e-3f ||
                   std::fabs(a.localTone - b.localTone) > 1e-3f ||
                   std::fabs(a.localStruct - b.localStruct) > 1e-3f ||
                   std::fabs(a.skinStruct - b.skinStruct) > 1e-3f;
        }

        void SetModelTuningParams(NVSDK_NGX_Parameter* p, const DlssNrSettings& s)
        {
            p->Set("DLSSNR.Intensity",              std::clamp(s.intensity, 0.0f, 1.0f));
            p->Set("DLSSNR.Style",                  static_cast<unsigned int>(std::clamp(s.style, 0, 2)));
            p->Set("DLSSNR.LocalStructureStrength", std::clamp(s.localStruct, 0.0f, 1.0f));
            p->Set("DLSSNR.LocalToneStrength",      std::clamp(s.localTone, 0.0f, 1.0f));
            p->Set("DLSSNR.SkinStructureStrength",  (s.skinStruct < 0.0f) ? -1.0f : std::clamp(s.skinStruct, 0.0f, 2.0f));
            p->Set("DLSSNR.UseAutoMask",            s.useAutoMask ? 1u : 0u);
            p->Set("DLSSNR.MaskBlendMode",          static_cast<unsigned int>(std::clamp(s.maskBlend, 0, 2)));
        }

        // Reversible HDR Hybrid Proxy Encode + OkLab Highlight-Preserving Resolve compute shaders.
        // In linear HDR mode (true_hdr.omwfx / uLinearHdr):
        //   - Encode maps [0..0.75] identity and smoothly rolls off [0.75..inf) -> [0.75..1.0) hue-preservingly
        //     via Neutwo, then encodes sRGB [0,1] for nvngx_dlssnr.dll.
        //   - Resolve decodes sRGB -> linear, restores exact HDR highlight headroom (originalLuma - proxyLuma)
        //     above the proxy while preserving model hue in OkLab and clamping extreme luminance ratios.
        // In SDR passthrough mode (!uLinearHdr): passes [0,1] sRGB through untouched.
        const char* kNrCodecHlsl = R"HLSL(
cbuffer NrCodecParams : register(b0)
{
    uint  width;
    uint  height;
    uint  linearHdr;
    float maxRatio;
};

Texture2D<float4>   gOriginal : register(t0);
Texture2D<float4>   gProxyIn  : register(t1);
Texture2D<float4>   gModelOut : register(t2);
RWTexture2D<float4> gOut      : register(u0);

static const float3 kLuma = float3(0.2126, 0.7152, 0.0722);

float3 Sanitize3(float3 v)
{
    return float3(
        isfinite(v.x) ? max(v.x, 0.0) : 0.0,
        isfinite(v.y) ? max(v.y, 0.0) : 0.0,
        isfinite(v.z) ? max(v.z, 0.0) : 0.0
    );
}

float3 LinearToSrgb(float3 v)
{
    v = saturate(v);
    return lerp(v * 12.92, 1.055 * pow(max(v, 1e-8), 1.0 / 2.4) - 0.055, step(0.0031308, v));
}

float3 SrgbToLinear(float3 v)
{
    v = saturate(v);
    return lerp(v / 12.92, pow((v + 0.055) / 1.055, 2.4), step(0.04045, v));
}

// Identity below k=0.75, C1-continuous hue-preserving Neutwo rolloff above 0.75 into [0.75, 1.0).
float HybridCurve(float m)
{
    const float k = 0.75;
    if (m <= k) return m;
    float e = (m - k) / (1.0 - k);
    return k + (1.0 - k) * (e * rsqrt(e * e + 1.0));
}

float3 HybridEncode(float3 v)
{
    v = max(v, 0.0);
    float m = max(v.r, max(v.g, v.b));
    if (m <= 1e-6) return v;
    return v * (HybridCurve(m) / m);
}

float3 CbrtSigned(float3 v)
{
    return sign(v) * pow(max(abs(v), 1e-12), 1.0 / 3.0);
}

float3 ToOkLab(float3 c)
{
    const float3x3 rgb_to_lms = {
        0.4122214708, 0.5363325363, 0.0514459929,
        0.2119034982, 0.6806995451, 0.1073969566,
        0.0883024619, 0.2817188376, 0.6299787005
    };
    const float3x3 lms_to_lab = {
        0.2104542553,  0.7936177850, -0.0040720468,
        1.9779984951, -2.4285922050,  0.4505937099,
        0.0259040371,  0.7827717662, -0.8086757660
    };
    return mul(lms_to_lab, CbrtSigned(mul(rgb_to_lms, c)));
}

float3 FromOkLab(float3 lab)
{
    const float3x3 lab_to_lms = {
        1.0,  0.3963377774,  0.2158037573,
        1.0, -0.1055613458, -0.0638541728,
        1.0, -0.0894841775, -1.2914855480
    };
    const float3x3 lms_to_rgb = {
         4.0767416621, -3.3077115913,  0.2309699292,
        -1.2684380046,  2.6097574011, -0.3413193965,
        -0.0041960863, -0.7034186147,  1.7076147010
    };
    float3 lms = mul(lab_to_lms, lab);
    return mul(lms_to_rgb, lms * lms * lms);
}

// Hue-preserving BT.709 gamut compression toward D65 neutral when OkLab produces negative channels.
float3 CompressNegativeGamut(float3 c)
{
    float minC = min(c.r, min(c.g, c.b));
    if (minC >= 0.0) return c;
    float y = max(dot(c, kLuma), 0.0);
    if (y <= 1e-8) return float3(0.0, 0.0, 0.0);
    float scale = saturate(y / max(y - minC, 1e-8));
    return max(y.xxx + (c - y.xxx) * scale, 0.0);
}

float3 HueOkLab(float3 targetLum, float3 sourceHue)
{
    float3 tLab = ToOkLab(max(targetLum, 0.0));
    float3 sLab = ToOkLab(max(sourceHue, 0.0));
    float tChroma = length(tLab.yz);
    float sChroma = length(sLab.yz);
    float2 hueDir = (sChroma > 1e-5) ? (sLab.yz / sChroma) : float2(0.0, 0.0);
    tLab.yz = hueDir * tChroma;
    return CompressNegativeGamut(FromOkLab(tLab));
}

[numthreads(8, 8, 1)]
void CSEncode(uint3 tid : SV_DispatchThreadID)
{
    if (tid.x >= width || tid.y >= height) return;
    float3 orig = Sanitize3(gOriginal.Load(int3(tid.xy, 0)).rgb);
    if (linearHdr == 0u)
    {
        gOut[tid.xy] = float4(saturate(orig), 1.0);
        return;
    }
    float3 proxyLin = HybridEncode(orig);
    gOut[tid.xy] = float4(LinearToSrgb(proxyLin), 1.0);
}

[numthreads(8, 8, 1)]
void CSResolve(uint3 tid : SV_DispatchThreadID)
{
    if (tid.x >= width || tid.y >= height) return;
    float4 origSample = gOriginal.Load(int3(tid.xy, 0));
    float3 orig = Sanitize3(origSample.rgb);
    float3 modelSrgb = Sanitize3(gModelOut.Load(int3(tid.xy, 0)).rgb);

    if (linearHdr == 0u)
    {
        gOut[tid.xy] = float4(saturate(modelSrgb), origSample.a);
        return;
    }

    float3 proxy = SrgbToLinear(Sanitize3(gProxyIn.Load(int3(tid.xy, 0)).rgb));
    float3 model = SrgbToLinear(modelSrgb);

    float origY  = dot(orig, kLuma);
    float proxyY = dot(proxy, kLuma);
    float modelY = dot(model, kLuma);

    float3 result = orig;
    if (modelY > 1e-5)
    {
        float ratio;
        if (origY < proxyY)
            ratio = origY / max(proxyY, 1e-6);
        else
            ratio = (modelY + max(0.0, origY - proxyY)) / modelY;

        float3 upgraded = HueOkLab(model * ratio, model);
        float upY = dot(upgraded, kLuma);
        const float kFloor = 1.0 / 512.0;
        float lumaRatio = (upY + kFloor) / (origY + kFloor);
        float guard = max(maxRatio, 1.0);
        float bounded = clamp(lumaRatio, 1.0 / guard, guard);
        result = upgraded * (bounded / max(lumaRatio, 1e-6));
    }

    result = Sanitize3(result);
    result = min(result, float3(65504.0, 65504.0, 65504.0));
    gOut[tid.xy] = float4(result, origSample.a);
}
)HLSL";
    }

    DlssNrPass::~DlssNrPass()
    {
        Shutdown();
    }

    bool DlssNrPass::HasDll(const std::wstring& pluginDir)
    {
        if (m_dllChecked && m_checkedPluginDir == pluginDir)
            return !m_dllPath.empty();

        m_dllChecked = true;
        m_checkedPluginDir = pluginDir;
        m_dllPath.clear();

        if (pluginDir.empty())
            return false;

        const std::wstring candidates[2] = {
            pluginDir + L"\\streamline\\nvngx_dlssnr.dll",
            pluginDir + L"\\nvngx_dlssnr.dll",
        };
        for (const auto& c : candidates)
        {
            std::error_code ec;
            if (std::filesystem::exists(c, ec))
            {
                m_dllPath = std::filesystem::absolute(c, ec).lexically_normal().wstring();
                return true;
            }
        }
        return false;
    }

    bool DlssNrPass::EnsureRuntimeLoaded(ID3D12Device* device, const std::wstring& pluginDir)
    {
        if (m_runtimeInitialized && m_boundDevice == device)
            return true;
        if (m_runtimeFailed || !device)
            return false;
        if (!HasDll(pluginDir))
        {
            if (!m_loggedMissing)
            {
                m_loggedMissing = true;
                omwhdr::LogInfo("[DLSS-NR] nvngx_dlssnr.dll not found under %ls\\streamline\\; DLSS 5 Neural Rendering inactive",
                    pluginDir.c_str());
            }
            return false;
        }

        // 1. Locate _nvngx.dll (already loaded by Streamline sl.common.dll, or load from DriverStore via registry).
        if (!m_coreModule)
        {
            m_coreModule = GetModuleHandleW(L"_nvngx.dll");
            m_coreOwnedByUs = false;
            if (!m_coreModule)
            {
                const std::wstring corePath = FindNgxCorePathFromRegistry();
                if (!corePath.empty())
                {
                    m_coreModule = LoadLibraryW(corePath.c_str());
                    m_coreOwnedByUs = (m_coreModule != nullptr);
                }
            }
            if (!m_coreModule)
            {
                omwhdr::LogError("[DLSS-NR] Could not locate NVIDIA NGX core (_nvngx.dll)");
                m_runtimeFailed = true;
                return false;
            }
        }

        auto getCapParams   = reinterpret_cast<PfnCoreGetCapParams>(GetProcAddress(m_coreModule, "NVSDK_NGX_D3D12_GetCapabilityParameters"));
        auto allocParams    = reinterpret_cast<PfnCoreAllocParams>(GetProcAddress(m_coreModule, "NVSDK_NGX_D3D12_AllocateParameters"));
        auto destroyParams  = reinterpret_cast<PfnCoreDestroyParams>(GetProcAddress(m_coreModule, "NVSDK_NGX_D3D12_DestroyParameters"));
        if ((!getCapParams && !allocParams) || !destroyParams)
        {
            omwhdr::LogError("[DLSS-NR] _nvngx.dll missing D3D12 parameter allocator exports");
            m_runtimeFailed = true;
            return false;
        }

        // 2. Load nvngx_dlssnr.dll directly & install scoped IAT caller-path adapter.
        if (!m_snippetModule)
        {
            m_snippetBorrowed = (GetModuleHandleExW(0, m_dllPath.c_str(), &m_snippetModule) != FALSE);
            if (!m_snippetModule)
                m_snippetModule = LoadLibraryExW(m_dllPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
            if (!m_snippetModule)
            {
                omwhdr::LogError("[DLSS-NR] LoadLibraryExW(%ls) failed (err=%lu)", m_dllPath.c_str(), GetLastError());
                m_runtimeFailed = true;
                return false;
            }

            auto fnInit = reinterpret_cast<PfnSnippetInitExt>(GetProcAddress(m_snippetModule, "NVSDK_NGX_D3D12_Init_Ext"));
            auto fnCreate = reinterpret_cast<PfnSnippetCreate>(GetProcAddress(m_snippetModule, "NVSDK_NGX_D3D12_CreateFeature"));
            auto fnEval = reinterpret_cast<PfnSnippetEvaluate>(GetProcAddress(m_snippetModule, "NVSDK_NGX_D3D12_EvaluateFeature"));
            auto fnRelease = reinterpret_cast<PfnSnippetRelease>(GetProcAddress(m_snippetModule, "NVSDK_NGX_D3D12_ReleaseFeature"));
            auto fnShutdown = reinterpret_cast<PfnSnippetShutdown1>(GetProcAddress(m_snippetModule, "NVSDK_NGX_D3D12_Shutdown1"));
            if (!fnInit || !fnCreate || !fnEval || !fnRelease || !fnShutdown)
            {
                omwhdr::LogError("[DLSS-NR] %ls is missing required NGX D3D12 exports", m_dllPath.c_str());
                UnloadRuntime();
                m_runtimeFailed = true;
                return false;
            }

            MODULEINFO mi{};
            std::vector<ImportSlot> slots;
            if (!GetModuleInformation(GetCurrentProcess(), m_snippetModule, &mi, sizeof(mi)) ||
                !FindCallerPathImports(static_cast<unsigned char*>(mi.lpBaseOfDll), mi.SizeOfImage, slots))
            {
                omwhdr::LogError("[DLSS-NR] Failed to inspect import table of %ls", m_dllPath.c_str());
                UnloadRuntime();
                m_runtimeFailed = true;
                return false;
            }

            void* origW = nullptr;
            void* origA = nullptr;
            for (const auto& s : slots)
            {
                void*& orig = s.wide ? origW : origA;
                if (!*s.address || (orig && orig != *s.address))
                {
                    omwhdr::LogError("[DLSS-NR] Conflicting caller-path import targets in %ls", m_dllPath.c_str());
                    UnloadRuntime();
                    m_runtimeFailed = true;
                    return false;
                }
                orig = *s.address;
            }
            if (origW) g_origGetModuleFileNameW.store(reinterpret_cast<decltype(&GetModuleFileNameW)>(origW), std::memory_order_release);
            if (origA) g_origGetModuleFileNameA.store(reinterpret_cast<decltype(&GetModuleFileNameA)>(origA), std::memory_order_release);

            for (const auto& s : slots)
            {
                void* orig = s.wide ? origW : origA;
                void* repl = s.wide ? reinterpret_cast<void*>(&NrCallerPathW) : reinterpret_cast<void*>(&NrCallerPathA);
                if (!ReplaceIatSlot(s.address, orig, repl))
                {
                    omwhdr::LogError("[DLSS-NR] Failed to adapt caller-path IAT slot in %ls", m_dllPath.c_str());
                    UnloadRuntime();
                    m_runtimeFailed = true;
                    return false;
                }
                m_iatBindings.push_back({ s.address, orig, s.wide });
            }

            omwhdr::LogInfo("[DLSS-NR] Loaded %ls directly (%zu caller-path IAT bindings)",
                m_dllPath.c_str(), m_iatBindings.size());
        }

        // 3. Allocate capability parameter block and initialize snippet on device.
        NVSDK_NGX_Parameter* initParams = nullptr;
        unsigned int allocRes = NVSDK_NGX_Result_Fail;
        if (getCapParams)
            allocRes = getCapParams(&initParams);
        if (NgxFailed(allocRes) || !initParams)
        {
            if (allocParams)
                allocRes = allocParams(&initParams);
        }
        if (NgxFailed(allocRes) || !initParams)
        {
            omwhdr::LogError("[DLSS-NR] Failed to allocate NGX parameter block (res=0x%08X %s)",
                allocRes, NgxResultName(allocRes));
            UnloadRuntime();
            m_runtimeFailed = true;
            return false;
        }
        m_initParams = initParams;

        const std::wstring dataDir = GetWritableNgxDataDir();
        auto fnInit = reinterpret_cast<PfnSnippetInitExt>(GetProcAddress(m_snippetModule, "NVSDK_NGX_D3D12_Init_Ext"));
        DWORD excCode = 0;
        unsigned int initRes = 0;
        {
            CallerScope scope;
            initRes = GuardedInitExt(fnInit, kNgxGenericAppId, dataDir.c_str(), device, kNgxVersionApi, initParams, &excCode);
        }
        omwhdr::LogInfo("[DLSS-NR] NVSDK_NGX_D3D12_Init_Ext -> 0x%08X (%s)%s",
            initRes, NgxResultName(initRes), excCode ? " [SEH caught]" : "");

        if (NgxFailed(initRes))
        {
            if (excCode)
                omwhdr::LogError("[DLSS-NR] Init_Ext raised exception 0x%08X", static_cast<unsigned>(excCode));
            UnloadRuntime();
            m_runtimeFailed = true;
            return false;
        }

        m_boundDevice = device;
        m_runtimeInitialized = true;
        return true;
    }

    bool DlssNrPass::EnsurePipelinesAndTiming(ID3D12Device* device, ID3D12CommandQueue* queue)
    {
        if (m_codecRootSig && m_encodePso && m_resolvePso && m_descHeap && m_createAlloc && m_createCmdList)
            return true;

        Microsoft::WRL::ComPtr<ID3DBlob> encBlob, resBlob, errBlob;
        if (FAILED(D3DCompile(kNrCodecHlsl, std::strlen(kNrCodecHlsl), "dlss_nr_codec", nullptr, nullptr,
                "CSEncode", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &encBlob, &errBlob)))
        {
            omwhdr::LogError("[DLSS-NR] Encode CS compile failed: %s",
                errBlob ? static_cast<const char*>(errBlob->GetBufferPointer()) : "?");
            return false;
        }
        errBlob.Reset();
        if (FAILED(D3DCompile(kNrCodecHlsl, std::strlen(kNrCodecHlsl), "dlss_nr_codec", nullptr, nullptr,
                "CSResolve", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &resBlob, &errBlob)))
        {
            omwhdr::LogError("[DLSS-NR] Resolve CS compile failed: %s",
                errBlob ? static_cast<const char*>(errBlob->GetBufferPointer()) : "?");
            return false;
        }

        // Descriptor table per ring slot (4 descriptors): t0=gOriginal, t1=gProxyIn, t2=gModelOut, u0=gOut
        // Two sub-tables per ring slot: [encode: 4 descs] [resolve: 4 descs] -> 8 descriptors per slot.
        D3D12_DESCRIPTOR_RANGE ranges[2]{};
        ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        ranges[0].NumDescriptors = 3;
        ranges[0].BaseShaderRegister = 0;
        ranges[0].OffsetInDescriptorsFromTableStart = 0;

        ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        ranges[1].NumDescriptors = 1;
        ranges[1].BaseShaderRegister = 0;
        ranges[1].OffsetInDescriptorsFromTableStart = 3;

        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.ShaderRegister = 0;
        params[0].Constants.Num32BitValues = 4;
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable.NumDescriptorRanges = 2;
        params[1].DescriptorTable.pDescriptorRanges = ranges;
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        D3D12_ROOT_SIGNATURE_DESC rsd{};
        rsd.NumParameters = 2;
        rsd.pParameters = params;

        Microsoft::WRL::ComPtr<ID3DBlob> sigBlob;
        if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, &errBlob)))
            return false;
        if (FAILED(device->CreateRootSignature(0, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(), IID_PPV_ARGS(&m_codecRootSig))))
            return false;

        D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
        pso.pRootSignature = m_codecRootSig.Get();
        pso.CS = { encBlob->GetBufferPointer(), encBlob->GetBufferSize() };
        if (FAILED(device->CreateComputePipelineState(&pso, IID_PPV_ARGS(&m_encodePso))))
            return false;

        pso.CS = { resBlob->GetBufferPointer(), resBlob->GetBufferSize() };
        if (FAILED(device->CreateComputePipelineState(&pso, IID_PPV_ARGS(&m_resolvePso))))
            return false;

        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.NumDescriptors = kMaxRingSlots * 8;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&m_descHeap))))
            return false;
        m_descStride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

        if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&m_createAlloc))))
            return false;
        if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_createAlloc.Get(), nullptr, IID_PPV_ARGS(&m_createCmdList))))
            return false;
        m_createCmdList->Close();

        // Hardware GPU timestamp queries (optional telemetry — failure is non-fatal).
        if (queue && SUCCEEDED(queue->GetTimestampFrequency(&m_gpuTimestampFreq)) && m_gpuTimestampFreq > 0)
        {
            D3D12_QUERY_HEAP_DESC qhd{};
            qhd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
            qhd.Count = kMaxRingSlots * 2;
            if (SUCCEEDED(device->CreateQueryHeap(&qhd, IID_PPV_ARGS(&m_tsQueryHeap))))
            {
                D3D12_HEAP_PROPERTIES rbHeap{};
                rbHeap.Type = D3D12_HEAP_TYPE_READBACK;
                D3D12_RESOURCE_DESC rbDesc{};
                rbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                rbDesc.Width = sizeof(uint64_t) * kMaxRingSlots * 2;
                rbDesc.Height = 1;
                rbDesc.DepthOrArraySize = 1;
                rbDesc.MipLevels = 1;
                rbDesc.Format = DXGI_FORMAT_UNKNOWN;
                rbDesc.SampleDesc.Count = 1;
                rbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                if (FAILED(device->CreateCommittedResource(
                        &rbHeap, D3D12_HEAP_FLAG_NONE, &rbDesc,
                        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&m_tsReadback))))
                {
                    m_tsQueryHeap.Reset();
                }
            }
        }
        return true;
    }

    bool DlssNrPass::EnsureWorkingTextures(ID3D12Device* device, int w, int h, bool needPing)
    {
        if (m_proxyIn && m_modelOut && (!needPing || m_pingTex) && m_texW == w && m_texH == h)
            return true;

        auto makeTex = [&](Microsoft::WRL::ComPtr<ID3D12Resource>& out) -> bool {
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC rd{};
            rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            rd.Width = static_cast<UINT64>(w);
            rd.Height = static_cast<UINT>(h);
            rd.DepthOrArraySize = 1;
            rd.MipLevels = 1;
            rd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            rd.SampleDesc.Count = 1;
            rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            return SUCCEEDED(device->CreateCommittedResource(
                &hp, D3D12_HEAP_FLAG_NONE, &rd,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&out)));
        };

        if (m_texW != w || m_texH != h || !m_proxyIn || !m_modelOut)
        {
            m_proxyIn.Reset();
            m_modelOut.Reset();
            m_pingTex.Reset();
            m_texW = 0;
            m_texH = 0;
            if (!makeTex(m_proxyIn) || !makeTex(m_modelOut))
            {
                m_proxyIn.Reset();
                m_modelOut.Reset();
                omwhdr::LogError("[DLSS-NR] Failed to allocate %dx%d RGBA16F working textures", w, h);
                return false;
            }
            m_texW = w;
            m_texH = h;
        }

        if (needPing && !m_pingTex)
        {
            if (!makeTex(m_pingTex))
            {
                omwhdr::LogError("[DLSS-NR] Failed to allocate %dx%d RGBA16F multi-pass ping texture", w, h);
                return false;
            }
        }
        else if (!needPing && m_pingTex)
        {
            m_pingTex.Reset();
        }
        return true;
    }

    void DlssNrPass::ReleaseFeatureOnly()
    {
        if (m_snippetModule)
        {
            auto fnRelease = reinterpret_cast<PfnSnippetRelease>(GetProcAddress(m_snippetModule, "NVSDK_NGX_D3D12_ReleaseFeature"));
            for (int i = 0; i < kMaxPasses; ++i)
            {
                if (m_featureHandles[i])
                {
                    if (fnRelease)
                    {
                        CallerScope scope;
                        GuardedReleaseFeature(fnRelease, static_cast<NVSDK_NGX_Handle*>(m_featureHandles[i]));
                    }
                    m_featureHandles[i] = nullptr;
                }
            }
        }
        else
        {
            for (int i = 0; i < kMaxPasses; ++i)
                m_featureHandles[i] = nullptr;
        }
        m_builtPasses = 0;
        if (m_featureParams && m_coreModule)
        {
            auto destroyParams = reinterpret_cast<PfnCoreDestroyParams>(GetProcAddress(m_coreModule, "NVSDK_NGX_D3D12_DestroyParameters"));
            if (destroyParams)
                destroyParams(static_cast<NVSDK_NGX_Parameter*>(m_featureParams));
            m_featureParams = nullptr;
        }
        m_featW = 0;
        m_featH = 0;
        m_forceReset = true;
    }

    bool DlssNrPass::EnsureFeature(
        ID3D12Device* device,
        ID3D12CommandQueue* queue,
        int w,
        int h,
        const DlssNrSettings& settings,
        const std::function<void()>& waitForGpuIdle)
    {
        if (!m_runtimeInitialized || !m_snippetModule || !m_coreModule || !queue)
            return false;

        const bool hasFeature = (m_builtPasses > 0 && m_featureHandles[0] != nullptr);
        const bool sizeChanged = (m_featW != w || m_featH != h);
        const bool tuningChanged = hasFeature && SettingsDiffer(m_builtSettings, settings);

        if (hasFeature && !sizeChanged && !tuningChanged)
        {
            m_hasPendingTuning = false;
            return true;
        }

        // Debounce live F2 slider drags by 150 ms before rebuilding the feature so sliding feels smooth.
        if (hasFeature && !sizeChanged && tuningChanged)
        {
            const auto now = std::chrono::steady_clock::now();
            if (!m_hasPendingTuning || SettingsDiffer(m_pendingSettings, settings))
            {
                m_hasPendingTuning = true;
                m_pendingSettings = settings;
                m_pendingTuningSince = now;
                return true; // Keep running current feature while user drags slider
            }
            const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - m_pendingTuningSince).count();
            if (elapsedMs < 150)
                return true;
        }

        m_hasPendingTuning = false;

        // Flush in-flight GPU work before releasing old feature or resizing working textures.
        if (waitForGpuIdle)
            waitForGpuIdle();

        ReleaseFeatureOnly();

        const int numPasses = std::clamp(settings.passes, 1, kMaxPasses);
        if (!EnsureWorkingTextures(device, w, h, numPasses > 1))
            return false;

        auto getCapParams = reinterpret_cast<PfnCoreGetCapParams>(GetProcAddress(m_coreModule, "NVSDK_NGX_D3D12_GetCapabilityParameters"));
        auto allocParams  = reinterpret_cast<PfnCoreAllocParams>(GetProcAddress(m_coreModule, "NVSDK_NGX_D3D12_AllocateParameters"));
        NVSDK_NGX_Parameter* params = nullptr;
        unsigned int allocRes = NVSDK_NGX_Result_Fail;
        if (getCapParams)
            allocRes = getCapParams(&params);
        if (NgxFailed(allocRes) || !params)
        {
            if (allocParams)
                allocRes = allocParams(&params);
        }
        if (NgxFailed(allocRes) || !params)
        {
            omwhdr::LogError("[DLSS-NR] Allocate feature params failed (0x%08X %s)", allocRes, NgxResultName(allocRes));
            return false;
        }
        m_featureParams = params;

        const unsigned int uw = static_cast<unsigned int>(w);
        const unsigned int uh = static_cast<unsigned int>(h);
        const unsigned int preset = static_cast<unsigned int>(std::clamp(settings.preset, 0, 2));

        params->Set("CreationNodeMask", 1u);
        params->Set("VisibilityNodeMask", 1u);
        params->Set("Width", uw);
        params->Set("Height", uh);
        params->Set("OutWidth", uw);
        params->Set("OutHeight", uh);
        params->Set("PerfQualityValue", 2u);

        params->Set("DLSSNR.Enabled", 1u);
        params->Set("DLSSNR.Width", uw);
        params->Set("DLSSNR.Height", uh);
        params->Set("DLSSNR.Hint.Render.Preset", preset);
        SetModelTuningParams(params, settings);

        params->Set("DLSSNR.UICorrection", 1u);
        params->Set("DLSSNR.ControlMask", static_cast<ID3D12Resource*>(nullptr));
        params->Set("DLSSNR.UI",          static_cast<ID3D12Resource*>(nullptr));
        params->Set("DLSSNR.UIAlpha",     static_cast<ID3D12Resource*>(nullptr));
        params->Set("DLSSNR.Backbuffer",  static_cast<ID3D12Resource*>(nullptr));
        for (const char* k : {
            "DLSSNR.UISubrectBaseX", "DLSSNR.UISubrectBaseY", "DLSSNR.UISubrectWidth", "DLSSNR.UISubrectHeight",
            "DLSSNR.UIAlphaSubrectBaseX", "DLSSNR.UIAlphaSubrectBaseY", "DLSSNR.UIAlphaSubrectWidth", "DLSSNR.UIAlphaSubrectHeight",
            "DLSSNR.BackbufferSubrectBaseX", "DLSSNR.BackbufferSubrectBaseY", "DLSSNR.BackbufferSubrectWidth", "DLSSNR.BackbufferSubrectHeight"
        })
        {
            params->Set(k, 0u);
        }

        // Record & synchronously execute CreateFeature(18) for each pass (1..3) so GPU weight upload
        // completes BEFORE first EvaluateFeature and every pass has independent temporal history!
        m_createAlloc->Reset();
        m_createCmdList->Reset(m_createAlloc.Get(), nullptr);

        auto fnCreate = reinterpret_cast<PfnSnippetCreate>(GetProcAddress(m_snippetModule, "NVSDK_NGX_D3D12_CreateFeature"));
        DWORD excCode = 0;
        unsigned int createRes = NVSDK_NGX_Result_Success;
        int createdCount = 0;
        for (int passIdx = 0; passIdx < numPasses; ++passIdx)
        {
            NVSDK_NGX_Handle* handle = nullptr;
            {
                CallerScope scope;
                createRes = GuardedCreateFeature(fnCreate, m_createCmdList.Get(), params, &handle, &excCode);
            }
            if (NgxFailed(createRes) || !handle)
                break;
            m_featureHandles[passIdx] = handle;
            ++createdCount;
        }

        m_createCmdList->Close();
        if (createdCount == numPasses)
        {
            ID3D12CommandList* lists[] = { m_createCmdList.Get() };
            queue->ExecuteCommandLists(1, lists);
            if (waitForGpuIdle)
                waitForGpuIdle();
        }

        omwhdr::LogInfo("[DLSS-NR] CreateFeature(18, %dx%d, passes=%d, preset=%u, style=%d, int=%.2f, tone=%.2f, struct=%.2f, mask=%d, skin=%.2f, blend=%d) -> 0x%08X (%s)",
            w, h, numPasses, preset, settings.style, settings.intensity, settings.localTone, settings.localStruct,
            settings.useAutoMask ? 1 : 0, settings.skinStruct, settings.maskBlend,
            createRes, NgxResultName(createRes));

        if (createdCount != numPasses)
        {
            if (excCode)
                omwhdr::LogError("[DLSS-NR] CreateFeature(18) raised exception 0x%08X", static_cast<unsigned>(excCode));
            ReleaseFeatureOnly();
            // Only lock out the runtime if even single-pass creation fails (multi-pass can hit VRAM limits on smaller GPUs).
            if (numPasses == 1)
                m_runtimeFailed = true;
            return false;
        }

        m_builtPasses = numPasses;
        m_featW = w;
        m_featH = h;
        m_builtSettings = settings;
        m_forceReset = true;
        return true;
    }

    bool DlssNrPass::Execute(
        ID3D12Device* device,
        ID3D12CommandQueue* queue,
        ID3D12GraphicsCommandList* cmdList,
        ID3D12Resource* colorIn,
        ID3D12Resource* depthIn,
        ID3D12Resource* mvecIn,
        ID3D12Resource* outLinear,
        int renderW,
        int renderH,
        bool linearHdr,
        bool depthInverted,
        bool reset,
        const DlssNrSettings& settings,
        const std::wstring& pluginDir,
        uint32_t ringSlot,
        const std::function<void()>& waitForGpuIdle)
    {
        m_active = false;
        if (!settings.enabled || !device || !queue || !cmdList || !colorIn || !depthIn || !mvecIn || !outLinear ||
            renderW < 64 || renderH < 64)
            return false;

        if (!EnsureRuntimeLoaded(device, pluginDir))
            return false;
        if (!EnsurePipelinesAndTiming(device, queue))
            return false;
        if (!EnsureFeature(device, queue, renderW, renderH, settings, waitForGpuIdle))
            return false;

        const uint32_t slot = ringSlot % kMaxRingSlots;

        // Read back completed GPU timestamp for this ring slot (fence already waited by caller).
        if (m_tsReadback && m_gpuTimestampFreq > 0 && m_tsSlotWritten[slot])
        {
            uint64_t* mapped = nullptr;
            D3D12_RANGE range{ sizeof(uint64_t) * slot * 2, sizeof(uint64_t) * (slot * 2 + 2) };
            if (SUCCEEDED(m_tsReadback->Map(0, &range, reinterpret_cast<void**>(&mapped))) && mapped)
            {
                const uint64_t t0 = mapped[slot * 2 + 0];
                const uint64_t t1 = mapped[slot * 2 + 1];
                D3D12_RANGE empty{ 0, 0 };
                m_tsReadback->Unmap(0, &empty);
                if (t1 > t0)
                {
                    const double ms = static_cast<double>(t1 - t0) * 1000.0 / static_cast<double>(m_gpuTimestampFreq);
                    m_lastGpuMs = (m_lastGpuMs <= 0.0) ? ms : (m_lastGpuMs * 0.85 + ms * 0.15);
                }
            }
        }

        if (m_tsQueryHeap)
            cmdList->EndQuery(m_tsQueryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2 + 0);

        // Populate per-slot descriptors (safe because caller already waited on this ring slot's fence).
        const UINT64 slotBaseIdx = static_cast<UINT64>(slot) * 8ull;
        D3D12_CPU_DESCRIPTOR_HANDLE encCpu = m_descHeap->GetCPUDescriptorHandleForHeapStart();
        encCpu.ptr += static_cast<SIZE_T>(slotBaseIdx) * m_descStride;
        D3D12_GPU_DESCRIPTOR_HANDLE encGpu = m_descHeap->GetGPUDescriptorHandleForHeapStart();
        encGpu.ptr += slotBaseIdx * m_descStride;

        // Sub-table 0 (Encode): t0=colorIn, t1=colorIn (unused), t2=colorIn (unused), u0=m_proxyIn
        device->CreateShaderResourceView(colorIn, nullptr, encCpu);              encCpu.ptr += m_descStride;
        device->CreateShaderResourceView(colorIn, nullptr, encCpu);              encCpu.ptr += m_descStride;
        device->CreateShaderResourceView(colorIn, nullptr, encCpu);              encCpu.ptr += m_descStride;
        device->CreateUnorderedAccessView(m_proxyIn.Get(), nullptr, nullptr, encCpu); encCpu.ptr += m_descStride;

        // Sub-table 1 (Resolve): t0=colorIn, t1=m_proxyIn, t2=m_modelOut, u0=outLinear
        D3D12_GPU_DESCRIPTOR_HANDLE resGpu = encGpu;
        resGpu.ptr += 4ull * m_descStride;
        device->CreateShaderResourceView(colorIn, nullptr, encCpu);              encCpu.ptr += m_descStride;
        device->CreateShaderResourceView(m_proxyIn.Get(), nullptr, encCpu);      encCpu.ptr += m_descStride;
        device->CreateShaderResourceView(m_modelOut.Get(), nullptr, encCpu);     encCpu.ptr += m_descStride;
        device->CreateUnorderedAccessView(outLinear, nullptr, nullptr, encCpu);

        struct CodecConsts
        {
            uint32_t width;
            uint32_t height;
            uint32_t linearHdr;
            float    maxRatio;
        } cc{};
        cc.width = static_cast<uint32_t>(renderW);
        cc.height = static_cast<uint32_t>(renderH);
        cc.linearHdr = linearHdr ? 1u : 0u;
        cc.maxRatio = 4.0f;

        const UINT gx = static_cast<UINT>((renderW + 7) / 8);
        const UINT gy = static_cast<UINT>((renderH + 7) / 8);

        // 1. Encode: colorIn -> m_proxyIn (sRGB [0,1] proxy)
        ID3D12DescriptorHeap* heaps[] = { m_descHeap.Get() };
        cmdList->SetDescriptorHeaps(1, heaps);
        cmdList->SetComputeRootSignature(m_codecRootSig.Get());
        cmdList->SetPipelineState(m_encodePso.Get());
        cmdList->SetComputeRoot32BitConstants(0, 4, &cc, 0);
        cmdList->SetComputeRootDescriptorTable(1, encGpu);
        cmdList->Dispatch(gx, gy, 1);

        UavBarrier(cmdList, m_proxyIn.Get());
        Transition(cmdList, m_proxyIn.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

        // 2. Evaluate NGX Feature 18 (1..3 sequential passes; keeps m_proxyIn intact and always lands final output in m_modelOut)
        auto* p = static_cast<NVSDK_NGX_Parameter*>(m_featureParams);
        const unsigned int uw = static_cast<unsigned int>(renderW);
        const unsigned int uh = static_cast<unsigned int>(renderH);
        const bool doReset = reset || m_forceReset;
        const int numPasses = std::clamp(m_builtPasses, 1, kMaxPasses);

        p->Set("DLSSNR.Depth",  depthIn);
        p->Set("DLSSNR.MVec",   mvecIn);

        p->Set("DLSSNR.Enabled",       1u);
        p->Set("DLSSNR.Width",         uw);
        p->Set("DLSSNR.Height",        uh);
        p->Set("DLSSNR.DepthInverted", depthInverted ? 1u : 0u);
        p->Set("DLSSNR.Reset",         doReset ? 1u : 0u);

        p->Set("DLSSNR.ColorSubrectBaseX",  0u);
        p->Set("DLSSNR.ColorSubrectBaseY",  0u);
        p->Set("DLSSNR.ColorSubrectWidth",  uw);
        p->Set("DLSSNR.ColorSubrectHeight", uh);

        p->Set("DLSSNR.OutputSubrectBaseX",  0u);
        p->Set("DLSSNR.OutputSubrectBaseY",  0u);
        p->Set("DLSSNR.OutputSubrectWidth",  uw);
        p->Set("DLSSNR.OutputSubrectHeight", uh);

        p->Set("DLSSNR.DepthSubrectBaseX",  0u);
        p->Set("DLSSNR.DepthSubrectBaseY",  0u);
        p->Set("DLSSNR.DepthSubrectWidth",  uw);
        p->Set("DLSSNR.DepthSubrectHeight", uh);

        p->Set("DLSSNR.MVecSubrectBaseX",  0u);
        p->Set("DLSSNR.MVecSubrectBaseY",  0u);
        p->Set("DLSSNR.MVecSubrectWidth",  uw);
        p->Set("DLSSNR.MVecSubrectHeight", uh);

        // OpenMW's up_mvec outputs normalized DX UV deltas; NGX expects scale -> pixels of MVec subrect.
        p->Set("DLSSNR.MVecScaleX", static_cast<float>(renderW));
        p->Set("DLSSNR.MVecScaleY", static_cast<float>(renderH));

        SetModelTuningParams(p, m_builtSettings);

        auto fnEval = reinterpret_cast<PfnSnippetEvaluate>(GetProcAddress(m_snippetModule, "NVSDK_NGX_D3D12_EvaluateFeature"));
        DWORD excCode = 0;
        unsigned int evalRes = NVSDK_NGX_Result_Success;

        // Route ping-pong so final pass always writes into m_modelOut while leaving m_proxyIn untouched:
        //   passes=1: proxyIn -> modelOut
        //   passes=2: proxyIn -> pingTex -> modelOut
        //   passes=3: proxyIn -> modelOut -> pingTex -> modelOut
        ID3D12Resource* pingSrc = m_proxyIn.Get();
        bool pingTexInSrv = false;
        bool modelOutInSrv = false;

        for (int passIdx = 0; passIdx < numPasses; ++passIdx)
        {
            const bool isLast = (passIdx == numPasses - 1);
            ID3D12Resource* passDst = isLast ? m_modelOut.Get()
                                             : (((numPasses - 1 - passIdx) & 1) ? m_pingTex.Get() : m_modelOut.Get());

            if (passDst == m_pingTex.Get() && pingTexInSrv)
            {
                Transition(cmdList, m_pingTex.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                pingTexInSrv = false;
            }
            else if (passDst == m_modelOut.Get() && modelOutInSrv)
            {
                Transition(cmdList, m_modelOut.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                modelOutInSrv = false;
            }

            p->Set("DLSSNR.Color",  pingSrc);
            p->Set("DLSSNR.Output", passDst);
            {
                CallerScope scope;
                evalRes = GuardedEvaluateFeature(
                    fnEval, cmdList, static_cast<const NVSDK_NGX_Handle*>(m_featureHandles[passIdx]), p, &excCode);
            }
            if (NgxFailed(evalRes))
                break;

            if (!isLast)
            {
                UavBarrier(cmdList, passDst);
                Transition(cmdList, passDst, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                if (passDst == m_pingTex.Get())  pingTexInSrv  = true;
                if (passDst == m_modelOut.Get()) modelOutInSrv = true;
                pingSrc = passDst;
            }
        }

        if (pingTexInSrv)
            Transition(cmdList, m_pingTex.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

        if (NgxFailed(evalRes))
        {
            omwhdr::LogError("[DLSS-NR] EvaluateFeature(18) failed: 0x%08X (%s)%s",
                evalRes, NgxResultName(evalRes), excCode ? " [SEH caught]" : "");
            if (modelOutInSrv)
                Transition(cmdList, m_modelOut.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            Transition(cmdList, m_proxyIn.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            m_runtimeFailed = true;
            return false;
        }

        if (++m_evalCount == 1)
        {
            omwhdr::LogInfo("[DLSS-NR] First EvaluateFeature(18) succeeded: NVSDK_NGX_Result_Success (%dx%d, passes=%d, %s, revZ=%d)",
                renderW, renderH, numPasses, linearHdr ? "Linear HDR Hybrid+OkLab" : "SDR sRGB", depthInverted ? 1 : 0);
        }
        m_forceReset = false;

        // 3. Resolve: restore HDR highlights & hue from (colorIn, m_proxyIn, m_modelOut) -> outLinear
        // Note: EvaluateFeature may clobber compute root signature & descriptor heaps; explicitly re-bind both!
        UavBarrier(cmdList, m_modelOut.Get());
        Transition(cmdList, m_modelOut.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

        cmdList->SetDescriptorHeaps(1, heaps);
        cmdList->SetComputeRootSignature(m_codecRootSig.Get());
        cmdList->SetPipelineState(m_resolvePso.Get());
        cmdList->SetComputeRoot32BitConstants(0, 4, &cc, 0);
        cmdList->SetComputeRootDescriptorTable(1, resGpu);
        cmdList->Dispatch(gx, gy, 1);

        UavBarrier(cmdList, outLinear);
        Transition(cmdList, m_modelOut.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        Transition(cmdList, m_proxyIn.Get(),  D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

        if (m_tsQueryHeap && m_tsReadback)
        {
            cmdList->EndQuery(m_tsQueryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2 + 1);
            cmdList->ResolveQueryData(
                m_tsQueryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP,
                slot * 2, 2,
                m_tsReadback.Get(), sizeof(uint64_t) * slot * 2);
            m_tsSlotWritten[slot] = true;
        }

        m_active = true;
        return true;
    }

    void DlssNrPass::UnloadRuntime()
    {
        ReleaseFeatureOnly();

        if (m_runtimeInitialized && m_snippetModule && m_boundDevice && !m_snippetBorrowed)
        {
            auto fnShutdown = reinterpret_cast<PfnSnippetShutdown1>(GetProcAddress(m_snippetModule, "NVSDK_NGX_D3D12_Shutdown1"));
            if (fnShutdown)
            {
                CallerScope scope;
                GuardedShutdown1(fnShutdown, m_boundDevice);
            }
        }
        m_runtimeInitialized = false;
        m_boundDevice = nullptr;

        if (m_initParams && m_coreModule)
        {
            auto destroyParams = reinterpret_cast<PfnCoreDestroyParams>(GetProcAddress(m_coreModule, "NVSDK_NGX_D3D12_DestroyParameters"));
            if (destroyParams)
                destroyParams(static_cast<NVSDK_NGX_Parameter*>(m_initParams));
            m_initParams = nullptr;
        }

        for (const auto& b : m_iatBindings)
        {
            void* current = b.wide ? reinterpret_cast<void*>(&NrCallerPathW) : reinterpret_cast<void*>(&NrCallerPathA);
            ReplaceIatSlot(b.slot, current, b.original);
        }
        m_iatBindings.clear();

        if (m_snippetModule)
        {
            FreeLibrary(m_snippetModule);
            m_snippetModule = nullptr;
        }
        m_snippetBorrowed = false;

        if (m_coreModule && m_coreOwnedByUs)
        {
            FreeLibrary(m_coreModule);
        }
        m_coreModule = nullptr;
        m_coreOwnedByUs = false;
    }

    void DlssNrPass::ReleaseResources(const std::function<void()>& waitForGpuIdle)
    {
        if (m_builtPasses > 0 || m_proxyIn || m_modelOut || m_pingTex)
        {
            if (waitForGpuIdle)
                waitForGpuIdle();
            ReleaseFeatureOnly();
            m_proxyIn.Reset();
            m_modelOut.Reset();
            m_pingTex.Reset();
            m_texW = 0;
            m_texH = 0;
        }
        for (uint32_t i = 0; i < kMaxRingSlots; ++i)
            m_tsSlotWritten[i] = false;
        m_lastGpuMs = 0.0;
        m_active = false;
        m_hasPendingTuning = false;
        m_forceReset = true;
    }

    void DlssNrPass::Shutdown(const std::function<void()>& waitForGpuIdle)
    {
        ReleaseResources(waitForGpuIdle);
        UnloadRuntime();

        m_tsQueryHeap.Reset();
        m_tsReadback.Reset();
        m_descHeap.Reset();
        m_encodePso.Reset();
        m_resolvePso.Reset();
        m_codecRootSig.Reset();
        m_createCmdList.Reset();
        m_createAlloc.Reset();

        m_gpuTimestampFreq = 0;
        m_evalCount = 0;
        m_runtimeFailed = false;
        m_loggedMissing = false;
    }
}
