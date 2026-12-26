#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "ngx_vk_loader.hpp"
#include "ngx_vk_abi.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <dlfcn.h>
#include <filesystem>

namespace omwlinux
{
    namespace
    {
        constexpr const char* kProjectId = "7a4e6b21-8f30-4c9a-91d2-5b8e3f4a1c02";
        constexpr const char* kEngineVersion = "0.51.0";
        constexpr unsigned long long kFallbackAppId = 0x4F4D57445550ull;

        std::wstring Utf8ToWide(const std::string& s)
        {
            std::wstring out;
            out.reserve(s.size());
            for (unsigned char c : s)
                out.push_back(static_cast<wchar_t>(c));
            return out;
        }

        NVSDK_NGX_PerfQuality_Value ToNgxPerfQuality(QualityMode q, float customScale)
        {
            switch (q)
            {
            case QualityMode::NativeAA:         return NVSDK_NGX_PerfQuality_Value_DLAA;
            case QualityMode::Quality:          return NVSDK_NGX_PerfQuality_Value_MaxQuality;
            case QualityMode::Balanced:         return NVSDK_NGX_PerfQuality_Value_Balanced;
            case QualityMode::Performance:      return NVSDK_NGX_PerfQuality_Value_MaxPerf;
            case QualityMode::UltraPerformance: return NVSDK_NGX_PerfQuality_Value_UltraPerformance;
            case QualityMode::Custom:
                if (customScale >= 0.99f) return NVSDK_NGX_PerfQuality_Value_DLAA;
                if (customScale >= 0.65f) return NVSDK_NGX_PerfQuality_Value_MaxQuality;
                if (customScale >= 0.57f) return NVSDK_NGX_PerfQuality_Value_Balanced;
                if (customScale >= 0.49f) return NVSDK_NGX_PerfQuality_Value_MaxPerf;
                return NVSDK_NGX_PerfQuality_Value_UltraPerformance;
            default:                            return NVSDK_NGX_PerfQuality_Value_MaxQuality;
            }
        }

        unsigned int ResolvePresetHint(int userPreset, unsigned int autoDefault)
        {
            switch (userPreset)
            {
            case 1:  return NVSDK_NGX_DLSS_Hint_Render_Preset_K;
            case 2:  return NVSDK_NGX_DLSS_Hint_Render_Preset_J;
            case 3:  return NVSDK_NGX_DLSS_Hint_Render_Preset_M;
            case 4:  return NVSDK_NGX_DLSS_Hint_Render_Preset_L;
            default: return autoDefault;
            }
        }

        // RTX 40 (Ada, PCI 0x26xx-0x28xx) and RTX 50 (Blackwell, PCI >= 0x2900) have native FP8 Tensor Cores
        // for fast DLSS 4.5 Preset M; RTX 20/30 (0x1E00-0x25FF) default to fast Preset K.
        bool IsAdaOrNewerNvidiaPciId(uint32_t devId)
        {
            return devId >= 0x2600u;
        }

        // Official NGX DLSS-G Vulkan parameter keys (from NVIDIA/DLSS include/nvsdk_ngx_defs_dlssg.h).
        constexpr const char* kParamFgAvailable          = "FrameGeneration.Available";
        constexpr const char* kParamFgNeedsUpdatedDriver = "FrameGeneration.NeedsUpdatedDriver";
        constexpr const char* kParamFgFeatureInitResult  = "FrameGeneration.FeatureInitResult";
        constexpr const char* kParamDlssgMultiFrameMax   = "DLSSG.MultiFrameCountMax";
        constexpr const char* kParamDlssgMultiFrameCount = "DLSSG.MultiFrameCount";
        constexpr const char* kParamDlssgMultiFrameIndex = "DLSSG.MultiFrameIndex";
        constexpr const char* kParamDlssgBackbufferFmt   = "DLSSG.BackbufferFormat";
        constexpr const char* kParamDlssgWidth           = "DLSSG.Width";
        constexpr const char* kParamDlssgHeight          = "DLSSG.Height";
        constexpr const char* kParamDlssgInternalWidth   = "DLSSG.InternalWidth";
        constexpr const char* kParamDlssgInternalHeight  = "DLSSG.InternalHeight";
        constexpr const char* kParamDlssgDynamicRes      = "DLSSG.DynamicResolution";
        constexpr const char* kParamDlssgUiRecompEnabled = "DLSSG.UserInterfaceRecompositionEnabled";
        constexpr const char* kParamDlssgBackbuffer      = "DLSSG.Backbuffer";
        constexpr const char* kParamDlssgMVecs           = "DLSSG.MVecs";
        constexpr const char* kParamDlssgDepth           = "DLSSG.Depth";
        constexpr const char* kParamDlssgHudless         = "DLSSG.HUDLess";
        constexpr const char* kParamDlssgUi              = "DLSSG.UI";
        constexpr const char* kParamDlssgUiAlpha         = "DLSSG.UIAlpha";
        constexpr const char* kParamDlssgDistField       = "DLSSG.BidirectionalDistortionField";
        constexpr const char* kParamDlssgOutInterp       = "DLSSG.OutputInterpolated";
        constexpr const char* kParamDlssgOutReal         = "DLSSG.OutputReal";
        constexpr const char* kParamDlssgOutDisable      = "DLSSG.OutputDisableInterpolation";
        constexpr const char* kParamDlssgBackbufFrameId  = "DLSSG.BackbufferFrameID";

        constexpr const char* kParamDlssgCamViewToClip   = "DLSSG.CameraViewToClip";
        constexpr const char* kParamDlssgClipToCamView   = "DLSSG.ClipToCameraView";
        constexpr const char* kParamDlssgClipToLensClip  = "DLSSG.ClipToLensClip";
        constexpr const char* kParamDlssgClipToPrevClip  = "DLSSG.ClipToPrevClip";
        constexpr const char* kParamDlssgPrevClipToClip  = "DLSSG.PrevClipToClip";

        constexpr const char* kParamDlssgJitterX         = "DLSSG.JitterOffsetX";
        constexpr const char* kParamDlssgJitterY         = "DLSSG.JitterOffsetY";
        constexpr const char* kParamDlssgMvecScaleX      = "DLSSG.MvecScaleX";
        constexpr const char* kParamDlssgMvecScaleY      = "DLSSG.MvecScaleY";
        constexpr const char* kParamDlssgPinholeX        = "DLSSG.CameraPinholeOffsetX";
        constexpr const char* kParamDlssgPinholeY        = "DLSSG.CameraPinholeOffsetY";
        constexpr const char* kParamDlssgCamPosX         = "DLSSG.CameraPosX";
        constexpr const char* kParamDlssgCamPosY         = "DLSSG.CameraPosY";
        constexpr const char* kParamDlssgCamPosZ         = "DLSSG.CameraPosZ";
        constexpr const char* kParamDlssgCamUpX          = "DLSSG.CameraUpX";
        constexpr const char* kParamDlssgCamUpY          = "DLSSG.CameraUpY";
        constexpr const char* kParamDlssgCamUpZ          = "DLSSG.CameraUpZ";
        constexpr const char* kParamDlssgCamRightX       = "DLSSG.CameraRightX";
        constexpr const char* kParamDlssgCamRightY       = "DLSSG.CameraRightY";
        constexpr const char* kParamDlssgCamRightZ       = "DLSSG.CameraRightZ";
        constexpr const char* kParamDlssgCamFwdX         = "DLSSG.CameraFwdX";
        constexpr const char* kParamDlssgCamFwdY         = "DLSSG.CameraFwdY";
        constexpr const char* kParamDlssgCamFwdZ         = "DLSSG.CameraFwdZ";
        constexpr const char* kParamDlssgCamNear         = "DLSSG.CameraNear";
        constexpr const char* kParamDlssgCamFar          = "DLSSG.CameraFar";
        constexpr const char* kParamDlssgCamFov          = "DLSSG.CameraFOV";
        constexpr const char* kParamDlssgCamAspect       = "DLSSG.CameraAspectRatio";
        constexpr const char* kParamDlssgColorHdr        = "DLSSG.ColorBuffersHDR";
        constexpr const char* kParamDlssgDepthInverted   = "DLSSG.DepthInverted";
        constexpr const char* kParamDlssgCamMotionInc    = "DLSSG.CameraMotionIncluded";
        constexpr const char* kParamDlssgReset           = "DLSSG.Reset";
        constexpr const char* kParamDlssgAutoReset       = "DLSSG.AutomodeOverrideReset";
        constexpr const char* kParamDlssgNotRendering    = "DLSSG.NotRenderingGameFrames";
        constexpr const char* kParamDlssgOrtho           = "DLSSG.OrthoProjection";
        constexpr const char* kParamDlssgMvecInvalid     = "DLSSG.MvecInvalidValue";
        constexpr const char* kParamDlssgMvecDilated     = "DLSSG.MvecDilated";
        constexpr const char* kParamDlssgMenuDetect      = "DLSSG.MenuDetectionEnabled";
        constexpr const char* kParamDlssgMinDepthSep     = "DLSSG.MinRelativeLinearDepthObjectSeparation";

        constexpr const char* kParamDlssgMvecSubX        = "DLSSG.MVecsSubrectBaseX";
        constexpr const char* kParamDlssgMvecSubY        = "DLSSG.MVecsSubrectBaseY";
        constexpr const char* kParamDlssgMvecSubW        = "DLSSG.MVecsSubrectWidth";
        constexpr const char* kParamDlssgMvecSubH        = "DLSSG.MVecsSubrectHeight";
        constexpr const char* kParamDlssgDepthSubX       = "DLSSG.DepthSubrectBaseX";
        constexpr const char* kParamDlssgDepthSubY       = "DLSSG.DepthSubrectBaseY";
        constexpr const char* kParamDlssgDepthSubW       = "DLSSG.DepthSubrectWidth";
        constexpr const char* kParamDlssgDepthSubH       = "DLSSG.DepthSubrectHeight";
        constexpr const char* kParamDlssgInBackSubX      = "DLSSG.InputBackbufferSubrectBaseX";
        constexpr const char* kParamDlssgInBackSubY      = "DLSSG.InputBackbufferSubrectBaseY";
        constexpr const char* kParamDlssgInBackSubW      = "DLSSG.InputBackbufferSubrectWidth";
        constexpr const char* kParamDlssgInBackSubH      = "DLSSG.InputBackbufferSubrectHeight";
        constexpr const char* kParamDlssgOutInterpSubX   = "DLSSG.OutputInterpolatedSubrectBaseX";
        constexpr const char* kParamDlssgOutInterpSubY   = "DLSSG.OutputInterpolatedSubrectBaseY";
        constexpr const char* kParamDlssgOutInterpSubW   = "DLSSG.OutputInterpolatedSubrectWidth";
        constexpr const char* kParamDlssgOutInterpSubH   = "DLSSG.OutputInterpolatedSubrectHeight";

        void AppendUnique(std::vector<std::string>& dst, const char* ext)
        {
            if (!ext || !ext[0])
                return;
            for (const auto& s : dst)
                if (s == ext)
                    return;
            dst.emplace_back(ext);
        }
    }

    // Direct libnvidia-ngx.so.1 core runtime ABI (verified against driver binary exports).
    struct NgxVkDlss::Procs
    {
        using PfnRequiredExt = NVSDK_NGX_Result (*)(
            unsigned int*, const char***, unsigned int*, const char***);
        using PfnGetInstExt = NVSDK_NGX_Result (*)(
            const NVSDK_NGX_FeatureDiscoveryInfo*, uint32_t*, VkExtensionProperties**);
        using PfnGetDevExt = NVSDK_NGX_Result (*)(
            VkInstance, VkPhysicalDevice, const NVSDK_NGX_FeatureDiscoveryInfo*, uint32_t*, VkExtensionProperties**);
        using PfnGetFeatureReq = NVSDK_NGX_Result (*)(
            VkInstance, VkPhysicalDevice, const NVSDK_NGX_FeatureDiscoveryInfo*, NVSDK_NGX_FeatureRequirement*);

        // Verified System V AMD64 ABI of NVSDK_NGX_VULKAN_Init_ProjectID_Ext in libnvidia-ngx.so.1:
        // (ProjectId, EngineType, EngineVersion, AppDataPath, Instance, PhysDev, Device, GIPA, GDPA, SDKVersion, FeatureInfo)
        using PfnInitProjectIdExt = NVSDK_NGX_Result (*)(
            const char*, NVSDK_NGX_EngineType, const char*, const wchar_t*,
            VkInstance, VkPhysicalDevice, VkDevice,
            PFN_vkGetInstanceProcAddr, PFN_vkGetDeviceProcAddr,
            NVSDK_NGX_Version, const NVSDK_NGX_FeatureCommonInfo*);

        // Verified System V AMD64 ABI of NVSDK_NGX_VULKAN_Init_Ext2 in libnvidia-ngx.so.1:
        // (AppId, AppDataPath, Instance, PhysDev, Device, GIPA, GDPA, SDKVersion, FeatureInfo)
        using PfnInitExt2 = NVSDK_NGX_Result (*)(
            unsigned long long, const wchar_t*,
            VkInstance, VkPhysicalDevice, VkDevice,
            PFN_vkGetInstanceProcAddr, PFN_vkGetDeviceProcAddr,
            NVSDK_NGX_Version, const NVSDK_NGX_FeatureCommonInfo*);

        // Verified System V AMD64 ABI of NVSDK_NGX_VULKAN_Shutdown1 in libnvidia-ngx.so.1:
        // (VkDevice device, int* outRemainingRefs)
        using PfnShutdown1 = NVSDK_NGX_Result (*)(VkDevice, int*);
        using PfnShutdown = NVSDK_NGX_Result (*)();
        using PfnAllocParams = NVSDK_NGX_Result (*)(NVSDK_NGX_Parameter**);
        using PfnGetCapParams = NVSDK_NGX_Result (*)(NVSDK_NGX_Parameter**);
        using PfnDestroyParams = NVSDK_NGX_Result (*)(NVSDK_NGX_Parameter*);
        using PfnCreateFeature1 = NVSDK_NGX_Result (*)(
            VkDevice, VkCommandBuffer, NVSDK_NGX_Feature, const NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
        using PfnCreateFeature = NVSDK_NGX_Result (*)(
            VkCommandBuffer, NVSDK_NGX_Feature, const NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
        using PfnReleaseFeature = NVSDK_NGX_Result (*)(NVSDK_NGX_Handle*);
        using PfnEvaluateFeature = NVSDK_NGX_Result (*)(
            VkCommandBuffer, const NVSDK_NGX_Handle*, const NVSDK_NGX_Parameter*, PFN_NVSDK_NGX_ProgressCallback);

        PfnRequiredExt requiredExt = nullptr;
        PfnGetInstExt getInstExt = nullptr;
        PfnGetDevExt getDevExt = nullptr;
        PfnGetFeatureReq getFeatureReq = nullptr;
        PfnInitProjectIdExt initProjectIdExt = nullptr;
        PfnInitExt2 initExt2 = nullptr;
        PfnShutdown1 shutdown1 = nullptr;
        PfnShutdown shutdown = nullptr;
        PfnAllocParams allocParams = nullptr;
        PfnGetCapParams getCapParams = nullptr;
        PfnDestroyParams destroyParams = nullptr;
        PfnCreateFeature1 createFeature1 = nullptr;
        PfnCreateFeature createFeature = nullptr;
        PfnReleaseFeature releaseFeature = nullptr;
        PfnEvaluateFeature evaluateFeature = nullptr;
    };

    NgxVkDlss::~NgxVkDlss()
    {
        Shutdown();
    }

    std::wstring NgxVkDlss::BuildDataPathW() const
    {
        return Utf8ToWide(GetDataDirectory());
    }

    std::vector<std::wstring> NgxVkDlss::BuildSearchPathsW() const
    {
        std::vector<std::wstring> paths;
        const std::string selfDir = GetSelfLibraryDirectory();
        paths.push_back(Utf8ToWide(selfDir));
        paths.push_back(Utf8ToWide(selfDir + "/ngx"));
        paths.push_back(Utf8ToWide(selfDir + "/dlss"));
        paths.push_back(L"/usr/lib/nvidia/wine");
        paths.push_back(L"/usr/lib");
        paths.push_back(L"/usr/lib64");
        return paths;
    }

    bool NgxVkDlss::ProbeLibrary()
    {
        if (m_lib && m_p)
            return true;

        const char* candidates[] = {
            "libnvidia-ngx.so.1",
            "libnvidia-ngx.so",
            "/usr/lib/libnvidia-ngx.so.1",
            "/usr/lib64/libnvidia-ngx.so.1",
            "/usr/lib/x86_64-linux-gnu/libnvidia-ngx.so.1",
            "/usr/lib/wsl/lib/libnvidia-ngx.so.1",
        };

        const char* loadedName = nullptr;
        for (const char* path : candidates)
        {
            m_lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
            if (m_lib)
            {
                loadedName = path;
                break;
            }
        }
        if (!m_lib)
        {
            omwhdr::LogInfo("[NGX-VK] libnvidia-ngx.so.1 not present on system (AMD/Intel or no NVIDIA driver); DLSS-SR unavailable.");
            return false;
        }

        m_p = new Procs();
        auto load = [&](auto& dst, const char* sym) {
            dst = reinterpret_cast<std::remove_reference_t<decltype(dst)>>(dlsym(m_lib, sym));
        };
        load(m_p->requiredExt, "NVSDK_NGX_VULKAN_RequiredExtensions");
        load(m_p->getInstExt, "NVSDK_NGX_VULKAN_GetFeatureInstanceExtensionRequirements");
        load(m_p->getDevExt, "NVSDK_NGX_VULKAN_GetFeatureDeviceExtensionRequirements");
        load(m_p->getFeatureReq, "NVSDK_NGX_VULKAN_GetFeatureRequirements");
        load(m_p->initProjectIdExt, "NVSDK_NGX_VULKAN_Init_ProjectID_Ext");
        load(m_p->initExt2, "NVSDK_NGX_VULKAN_Init_Ext2");
        load(m_p->shutdown1, "NVSDK_NGX_VULKAN_Shutdown1");
        load(m_p->shutdown, "NVSDK_NGX_VULKAN_Shutdown");
        load(m_p->allocParams, "NVSDK_NGX_VULKAN_AllocateParameters");
        load(m_p->getCapParams, "NVSDK_NGX_VULKAN_GetCapabilityParameters");
        load(m_p->destroyParams, "NVSDK_NGX_VULKAN_DestroyParameters");
        load(m_p->createFeature1, "NVSDK_NGX_VULKAN_CreateFeature1");
        load(m_p->createFeature, "NVSDK_NGX_VULKAN_CreateFeature");
        load(m_p->releaseFeature, "NVSDK_NGX_VULKAN_ReleaseFeature");
        load(m_p->evaluateFeature, "NVSDK_NGX_VULKAN_EvaluateFeature");

        const bool hasCore =
            (m_p->initProjectIdExt || m_p->initExt2) &&
            m_p->allocParams &&
            m_p->destroyParams &&
            (m_p->createFeature1 || m_p->createFeature) &&
            m_p->releaseFeature &&
            m_p->evaluateFeature;

        if (!hasCore)
        {
            omwhdr::LogWarn("[NGX-VK] Loaded '%s' but required Vulkan NGX exports were missing.", loadedName);
            delete m_p;
            m_p = nullptr;
            dlclose(m_lib);
            m_lib = nullptr;
            return false;
        }

        omwhdr::LogInfo("[NGX-VK] Dynamically loaded NVIDIA NGX runtime: %s", loadedName);
        return true;
    }

    bool NgxVkDlss::QueryInstanceExtensions(std::vector<std::string>& outExts) const
    {
        if (!m_p)
            return false;

        bool anySuccess = false;
        if (m_p->getInstExt)
        {
            const std::wstring dataPath = BuildDataPathW();
            const std::vector<std::wstring> searchPaths = BuildSearchPathsW();
            std::vector<const wchar_t*> pathPtrs;
            pathPtrs.reserve(searchPaths.size());
            for (const auto& s : searchPaths)
                pathPtrs.push_back(s.c_str());

            NVSDK_NGX_FeatureCommonInfo commonInfo{};
            commonInfo.PathListInfo.Path = pathPtrs.data();
            commonInfo.PathListInfo.Length = static_cast<unsigned int>(pathPtrs.size());

            const NVSDK_NGX_Feature features[2] = {
                NVSDK_NGX_Feature_SuperSampling,
                NVSDK_NGX_Feature_FrameGeneration
            };
            for (NVSDK_NGX_Feature feat : features)
            {
                NVSDK_NGX_FeatureDiscoveryInfo disc{};
                disc.SDKVersion = NVSDK_NGX_Version_API;
                disc.FeatureID = feat;
                disc.Identifier.IdentifierType = NVSDK_NGX_Application_Identifier_Type_Project_Id;
                disc.Identifier.v.ProjectDesc.ProjectId = kProjectId;
                disc.Identifier.v.ProjectDesc.EngineType = NVSDK_NGX_ENGINE_TYPE_CUSTOM;
                disc.Identifier.v.ProjectDesc.EngineVersion = kEngineVersion;
                disc.ApplicationDataPath = dataPath.c_str();
                disc.FeatureInfo = &commonInfo;

                uint32_t extCount = 0;
                VkExtensionProperties* extProps = nullptr;
                NVSDK_NGX_Result rc = m_p->getInstExt(&disc, &extCount, &extProps);
                if (NVSDK_NGX_SUCCEED(rc))
                {
                    anySuccess = true;
                    for (uint32_t i = 0; i < extCount && extProps; ++i)
                        AppendUnique(outExts, extProps[i].extensionName);
                }
            }
        }

        // Native Linux libnvidia-ngx.so.1 stubs GetFeatureInstanceExtensionRequirements with
        // NVSDK_NGX_Result_FAIL_NotImplemented; fall back to NVSDK_NGX_VULKAN_RequiredExtensions.
        if (m_p->requiredExt)
        {
            unsigned int instCount = 0, devCount = 0;
            const char** instExts = nullptr;
            const char** devExts = nullptr;
            if (NVSDK_NGX_SUCCEED(m_p->requiredExt(&instCount, &instExts, &devCount, &devExts)))
            {
                anySuccess = true;
                for (unsigned int i = 0; i < instCount && instExts; ++i)
                    AppendUnique(outExts, instExts[i]);
            }
        }
        return anySuccess;
    }

    bool NgxVkDlss::QueryDeviceSupportAndExtensions(
        VkInstance instance,
        VkPhysicalDevice physDev,
        std::vector<std::string>& outExts) const
    {
        if (!m_p || !m_p->getFeatureReq)
            return false;

        const std::wstring dataPath = BuildDataPathW();
        const std::vector<std::wstring> searchPaths = BuildSearchPathsW();
        std::vector<const wchar_t*> pathPtrs;
        pathPtrs.reserve(searchPaths.size());
        for (const auto& s : searchPaths)
            pathPtrs.push_back(s.c_str());

        NVSDK_NGX_FeatureCommonInfo commonInfo{};
        commonInfo.PathListInfo.Path = pathPtrs.data();
        commonInfo.PathListInfo.Length = static_cast<unsigned int>(pathPtrs.size());

        auto makeDisc = [&](NVSDK_NGX_Feature feat) {
            NVSDK_NGX_FeatureDiscoveryInfo disc{};
            disc.SDKVersion = NVSDK_NGX_Version_API;
            disc.FeatureID = feat;
            disc.Identifier.IdentifierType = NVSDK_NGX_Application_Identifier_Type_Project_Id;
            disc.Identifier.v.ProjectDesc.ProjectId = kProjectId;
            disc.Identifier.v.ProjectDesc.EngineType = NVSDK_NGX_ENGINE_TYPE_CUSTOM;
            disc.Identifier.v.ProjectDesc.EngineVersion = kEngineVersion;
            disc.ApplicationDataPath = dataPath.c_str();
            disc.FeatureInfo = &commonInfo;
            return disc;
        };

        bool srSupported = false;
        bool fgSupported = false;

        {
            NVSDK_NGX_FeatureDiscoveryInfo disc = makeDisc(NVSDK_NGX_Feature_SuperSampling);
            NVSDK_NGX_FeatureRequirement req{};
            NVSDK_NGX_Result rReq = m_p->getFeatureReq(instance, physDev, &disc, &req);
            if (NVSDK_NGX_SUCCEED(rReq) && req.FeatureSupported == NVSDK_NGX_FeatureSupportResult_Supported)
            {
                srSupported = true;
                if (m_p->getDevExt)
                {
                    uint32_t extCount = 0;
                    VkExtensionProperties* extProps = nullptr;
                    if (NVSDK_NGX_SUCCEED(m_p->getDevExt(instance, physDev, &disc, &extCount, &extProps)))
                    {
                        for (uint32_t i = 0; i < extCount && extProps; ++i)
                            AppendUnique(outExts, extProps[i].extensionName);
                    }
                }
            }
            else if (rReq == NVSDK_NGX_Result_FAIL_NotImplemented)
            {
                omwhdr::LogInfo("[NGX-VK] DLSS-SR snippet (libnvidia-ngx-dlss.so.*) not found in search paths (rc=0x%X); place NVIDIA's libnvidia-ngx-dlss.so.* next to libopenmw_dlss_fsr.so to enable DLSS-SR. Using FSR 3.1.",
                    static_cast<unsigned int>(rReq));
            }
            else
            {
                omwhdr::LogInfo("[NGX-VK] DLSS-SR not supported on selected Vulkan GPU (rc=0x%X, supportBits=0x%X); will use FSR 3.1.",
                    static_cast<unsigned int>(rReq), static_cast<unsigned int>(req.FeatureSupported));
            }
        }

        {
            NVSDK_NGX_FeatureDiscoveryInfo disc = makeDisc(NVSDK_NGX_Feature_FrameGeneration);
            NVSDK_NGX_FeatureRequirement req{};
            NVSDK_NGX_Result rReq = m_p->getFeatureReq(instance, physDev, &disc, &req);
            if (NVSDK_NGX_SUCCEED(rReq) && req.FeatureSupported == NVSDK_NGX_FeatureSupportResult_Supported)
            {
                fgSupported = true;
                if (m_p->getDevExt)
                {
                    uint32_t extCount = 0;
                    VkExtensionProperties* extProps = nullptr;
                    if (NVSDK_NGX_SUCCEED(m_p->getDevExt(instance, physDev, &disc, &extCount, &extProps)))
                    {
                        for (uint32_t i = 0; i < extCount && extProps; ++i)
                            AppendUnique(outExts, extProps[i].extensionName);
                    }
                }
            }
            else if (rReq == NVSDK_NGX_Result_FAIL_NotImplemented)
            {
                omwhdr::LogInfo("[NGX-VK] DLSS-G snippet (libnvidia-ngx-dlssg.so.*) not found in search paths (rc=0x%X); place NVIDIA's libnvidia-ngx-dlssg.so.* next to libopenmw_dlss_fsr.so to enable native Linux DLSS-G.",
                    static_cast<unsigned int>(rReq));
            }
            else
            {
                omwhdr::LogInfo("[NGX-VK] DLSS-G not supported on selected Vulkan GPU (rc=0x%X, supportBits=0x%X); will use FSR 3.1 FG.",
                    static_cast<unsigned int>(rReq), static_cast<unsigned int>(req.FeatureSupported));
            }
        }

        if (!srSupported && !fgSupported)
            return false;

        // Native Linux snippets often stub GetFeatureDeviceExtensionRequirements;
        // always merge NVSDK_NGX_VULKAN_RequiredExtensions as a baseline.
        if (m_p->requiredExt)
        {
            unsigned int instCount = 0, devCount = 0;
            const char** instExts = nullptr;
            const char** devExts = nullptr;
            if (NVSDK_NGX_SUCCEED(m_p->requiredExt(&instCount, &instExts, &devCount, &devExts)))
            {
                for (unsigned int i = 0; i < devCount && devExts; ++i)
                    AppendUnique(outExts, devExts[i]);
            }
        }
        return true;
    }

    bool NgxVkDlss::Initialize(
        VkInstance instance,
        VkPhysicalDevice physDev,
        VkDevice device,
        PFN_vkGetInstanceProcAddr gipa,
        PFN_vkGetDeviceProcAddr gdpa,
        uint32_t pciDeviceId)
    {
        if (!m_lib || !m_p || !device)
            return false;

        ShutdownDeviceOnly();

        m_device = device;
        m_isAdaOrBlackwell = IsAdaOrNewerNvidiaPciId(pciDeviceId);

        const std::wstring dataPath = BuildDataPathW();
        const std::vector<std::wstring> searchPaths = BuildSearchPathsW();
        std::vector<const wchar_t*> pathPtrs;
        pathPtrs.reserve(searchPaths.size());
        for (const auto& s : searchPaths)
            pathPtrs.push_back(s.c_str());

        NVSDK_NGX_FeatureCommonInfo commonInfo{};
        commonInfo.PathListInfo.Path = pathPtrs.data();
        commonInfo.PathListInfo.Length = static_cast<unsigned int>(pathPtrs.size());

        NVSDK_NGX_Result rc = NVSDK_NGX_Result_Fail;
        if (m_p->initProjectIdExt)
        {
            rc = m_p->initProjectIdExt(
                kProjectId,
                NVSDK_NGX_ENGINE_TYPE_CUSTOM,
                kEngineVersion,
                dataPath.c_str(),
                instance,
                physDev,
                device,
                gipa,
                gdpa,
                NVSDK_NGX_Version_API,
                &commonInfo);
        }
        if (NVSDK_NGX_FAILED(rc) && m_p->initExt2)
        {
            rc = m_p->initExt2(
                kFallbackAppId,
                dataPath.c_str(),
                instance,
                physDev,
                device,
                gipa,
                gdpa,
                NVSDK_NGX_Version_API,
                &commonInfo);
        }

        if (NVSDK_NGX_FAILED(rc))
        {
            omwhdr::LogWarn("[NGX-VK] NGX Vulkan init returned 0x%X (falling back to AMD FSR 3.1).",
                static_cast<unsigned int>(rc));
            m_device = VK_NULL_HANDLE;
            return false;
        }
        m_initialized = true;

        NVSDK_NGX_Parameter* capParams = nullptr;
        if (m_p->getCapParams && NVSDK_NGX_SUCCEED(m_p->getCapParams(&capParams)) && capParams)
        {
            int avail = 0;
            int needsDriver = 0;
            capParams->Get(NVSDK_NGX_Parameter_SuperSampling_Available, &avail);
            capParams->Get(NVSDK_NGX_Parameter_SuperSampling_NeedsUpdatedDriver, &needsDriver);
            m_dlssAvailable = (avail != 0);
            if (!m_dlssAvailable)
            {
                omwhdr::LogWarn("[NGX-VK] NGX initialized, but DLSS-SR reported unavailable (needsUpdatedDriver=%d). "
                                "Ensure libnvidia-ngx-dlss.so.* is installed or placed next to libopenmw_dlss_fsr.so.",
                                needsDriver);
            }

            int fgAvail = 0;
            int fgNeedsDriver = 0;
            int fgInitRes = 0;
            unsigned int fgMaxGen = 1u;
            capParams->Get(kParamFgAvailable, &fgAvail);
            capParams->Get(kParamFgNeedsUpdatedDriver, &fgNeedsDriver);
            capParams->Get(kParamFgFeatureInitResult, &fgInitRes);
            if (NVSDK_NGX_FAILED(capParams->Get(kParamDlssgMultiFrameMax, &fgMaxGen)) || fgMaxGen < 1u)
                fgMaxGen = 1u;
            m_dlssGAvailable = (fgAvail != 0);
            m_dlssGMaxGeneratedFrames = std::clamp<uint32_t>(fgMaxGen, 1u, 5u);
            if (!m_dlssGAvailable)
            {
                omwhdr::LogInfo("[NGX-VK] Native Linux DLSS-G unavailable (initResult=0x%X, needsDriver=%d); "
                                "place libnvidia-ngx-dlssg.so.* next to libopenmw_dlss_fsr.so to enable DLSS-G. FSR 3.1 FG remains available.",
                                static_cast<unsigned int>(fgInitRes), fgNeedsDriver);
            }

            m_p->destroyParams(capParams);
        }
        else
        {
            m_dlssAvailable = true;
            m_dlssGAvailable = false;
            m_dlssGMaxGeneratedFrames = 1;
        }

        if (m_dlssAvailable)
        {
            if (NVSDK_NGX_FAILED(m_p->allocParams(&m_params)) || !m_params)
            {
                omwhdr::LogWarn("[NGX-VK] NVSDK_NGX_VULKAN_AllocateParameters (DLSS-SR) failed.");
                m_dlssAvailable = false;
            }
            else
            {
                omwhdr::LogInfo("[NGX-VK] Native Linux NVIDIA DLSS-SR ready (pciDevice=0x%04X, autoPreset=%s)",
                    pciDeviceId, m_isAdaOrBlackwell ? "M (Ada/Blackwell FP8)" : "K (Turing/Ampere)");
            }
        }

        if (m_dlssGAvailable)
        {
            if (NVSDK_NGX_FAILED(m_p->allocParams(&m_fgParams)) || !m_fgParams)
            {
                omwhdr::LogWarn("[NGX-VK] NVSDK_NGX_VULKAN_AllocateParameters (DLSS-G) failed.");
                m_dlssGAvailable = false;
            }
            else
            {
                omwhdr::LogInfo("[NGX-VK] Native Linux NVIDIA DLSS-G ready (maxGeneratedFrames=%u -> up to %ux FG)",
                    m_dlssGMaxGeneratedFrames, m_dlssGMaxGeneratedFrames + 1u);
            }
        }

        return m_dlssAvailable || m_dlssGAvailable;
    }

    void NgxVkDlss::ReleaseFeature()
    {
        if (m_feature && m_p && m_p->releaseFeature)
        {
            m_p->releaseFeature(m_feature);
            m_feature = nullptr;
        }
        m_featOutW = 0;
        m_featOutH = 0;
        m_featMode = -1;
        m_featPreset = -1;
    }

    void NgxVkDlss::ReleaseFrameGenFeature()
    {
        if (m_fgFeature && m_p && m_p->releaseFeature)
        {
            m_p->releaseFeature(m_fgFeature);
            m_fgFeature = nullptr;
        }
        m_fgDispW = 0;
        m_fgDispH = 0;
        m_fgRendW = 0;
        m_fgRendH = 0;
        m_fgFormat = VK_FORMAT_UNDEFINED;
    }

    bool NgxVkDlss::EnsureFeature(VkCommandBuffer cmd, const DlssVkEvalInputs& in)
    {
        if (!IsAvailable() || !m_params)
            return false;

        const NVSDK_NGX_PerfQuality_Value pq = ToNgxPerfQuality(in.settings.quality, in.settings.customScale);
        const bool needRecreate =
            !m_feature ||
            m_featOutW != in.outputWidth ||
            m_featOutH != in.outputHeight ||
            m_featMode != static_cast<int>(pq) ||
            m_featPreset != in.settings.dlssPreset ||
            m_featHdr != in.settings.linearHdr ||
            m_featRevZ != in.depthInverted;

        if (!needRecreate)
            return true;

        ReleaseFeature();
        m_params->Reset();

        int flags = NVSDK_NGX_DLSS_Feature_Flags_MVLowRes;
        if (in.settings.linearHdr)
            flags |= NVSDK_NGX_DLSS_Feature_Flags_IsHDR;
        if (in.depthInverted)
            flags |= NVSDK_NGX_DLSS_Feature_Flags_DepthInverted;

        const unsigned int autoStd = m_isAdaOrBlackwell
            ? NVSDK_NGX_DLSS_Hint_Render_Preset_M
            : NVSDK_NGX_DLSS_Hint_Render_Preset_K;
        const unsigned int pStd = ResolvePresetHint(in.settings.dlssPreset, autoStd);
        const unsigned int pUperf = ResolvePresetHint(in.settings.dlssPreset, NVSDK_NGX_DLSS_Hint_Render_Preset_L);

        m_params->Set(NVSDK_NGX_Parameter_CreationNodeMask, 1u);
        m_params->Set(NVSDK_NGX_Parameter_VisibilityNodeMask, 1u);
        m_params->Set(NVSDK_NGX_Parameter_Width, in.renderWidth);
        m_params->Set(NVSDK_NGX_Parameter_Height, in.renderHeight);
        m_params->Set(NVSDK_NGX_Parameter_OutWidth, in.outputWidth);
        m_params->Set(NVSDK_NGX_Parameter_OutHeight, in.outputHeight);
        m_params->Set(NVSDK_NGX_Parameter_PerfQualityValue, static_cast<int>(pq));
        m_params->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, flags);
        m_params->Set(NVSDK_NGX_Parameter_DLSS_Enable_Output_Subrects, 0);

        m_params->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA, pStd);
        m_params->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality, pStd);
        m_params->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced, pStd);
        m_params->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance, pStd);
        m_params->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance, pUperf);
        m_params->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraQuality, pStd);

        NVSDK_NGX_Result rc = m_p->createFeature1
            ? m_p->createFeature1(m_device, cmd, NVSDK_NGX_Feature_SuperSampling, m_params, &m_feature)
            : m_p->createFeature(cmd, NVSDK_NGX_Feature_SuperSampling, m_params, &m_feature);

        if (NVSDK_NGX_FAILED(rc) || !m_feature)
        {
            omwhdr::LogWarn("[NGX-VK] NVSDK_NGX_VULKAN_CreateFeature(SuperSampling) failed (rc=0x%X).",
                static_cast<unsigned int>(rc));
            m_feature = nullptr;
            return false;
        }

        m_featOutW = in.outputWidth;
        m_featOutH = in.outputHeight;
        m_featMode = static_cast<int>(pq);
        m_featPreset = in.settings.dlssPreset;
        m_featHdr = in.settings.linearHdr;
        m_featRevZ = in.depthInverted;

        omwhdr::LogInfo("[NGX-VK] Created DLSS-SR feature (%ux%u -> %ux%u, mode=%d, preset=%u, hdr=%d, revZ=%d)",
            in.renderWidth, in.renderHeight, in.outputWidth, in.outputHeight,
            static_cast<int>(pq), pStd, in.settings.linearHdr ? 1 : 0, in.depthInverted ? 1 : 0);
        return true;
    }

    bool NgxVkDlss::Evaluate(VkCommandBuffer cmd, const DlssVkEvalInputs& in)
    {
        if (!EnsureFeature(cmd, in))
            return false;

        const VkImageSubresourceRange colorRange{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };

        NVSDK_NGX_Resource_VK rColor{};
        rColor.Type = NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW;
        rColor.Resource.ImageViewInfo = { in.colorView, in.colorImage, colorRange, in.colorFormat, in.colorWidth, in.colorHeight };
        rColor.ReadWrite = false;

        NVSDK_NGX_Resource_VK rDepth{};
        rDepth.Type = NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW;
        rDepth.Resource.ImageViewInfo = { in.depthView, in.depthImage, colorRange, in.depthFormat, in.colorWidth, in.colorHeight };
        rDepth.ReadWrite = false;

        NVSDK_NGX_Resource_VK rMvec{};
        rMvec.Type = NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW;
        rMvec.Resource.ImageViewInfo = { in.mvecView, in.mvecImage, colorRange, in.mvecFormat, in.colorWidth, in.colorHeight };
        rMvec.ReadWrite = false;

        NVSDK_NGX_Resource_VK rOut{};
        rOut.Type = NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW;
        rOut.Resource.ImageViewInfo = { in.outputView, in.outputImage, colorRange, in.outputFormat, in.outputWidth, in.outputHeight };
        rOut.ReadWrite = true;

        m_params->Set(NVSDK_NGX_Parameter_Color, static_cast<void*>(&rColor));
        m_params->Set(NVSDK_NGX_Parameter_Depth, static_cast<void*>(&rDepth));
        m_params->Set(NVSDK_NGX_Parameter_MotionVectors, static_cast<void*>(&rMvec));
        m_params->Set(NVSDK_NGX_Parameter_Output, static_cast<void*>(&rOut));

        m_params->Set(NVSDK_NGX_Parameter_Jitter_Offset_X, in.jitterPxX);
        m_params->Set(NVSDK_NGX_Parameter_Jitter_Offset_Y, in.jitterPxY);
        m_params->Set(NVSDK_NGX_Parameter_MV_Scale_X, static_cast<float>(in.renderWidth));
        m_params->Set(NVSDK_NGX_Parameter_MV_Scale_Y, static_cast<float>(in.renderHeight));
        m_params->Set(NVSDK_NGX_Parameter_Reset, in.reset ? 1 : 0);
        m_params->Set(NVSDK_NGX_Parameter_FrameTimeDeltaInMsec, std::clamp(in.frameDeltaMs, 1.0f, 1000.0f));
        m_params->Set(NVSDK_NGX_Parameter_DLSS_Pre_Exposure, 1.0f);
        m_params->Set(NVSDK_NGX_Parameter_DLSS_Exposure_Scale, 1.0f);

        m_params->Set(NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_X, 0u);
        m_params->Set(NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_Y, 0u);
        m_params->Set(NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_X, 0u);
        m_params->Set(NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_Y, 0u);
        m_params->Set(NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_X, 0u);
        m_params->Set(NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_Y, 0u);
        m_params->Set(NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_X, 0u);
        m_params->Set(NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_Y, 0u);
        m_params->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, in.renderWidth);
        m_params->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, in.renderHeight);

        NVSDK_NGX_Result rc = m_p->evaluateFeature(cmd, m_feature, m_params, nullptr);
        if (NVSDK_NGX_FAILED(rc))
        {
            omwhdr::LogWarn("[NGX-VK] NVSDK_NGX_VULKAN_EvaluateFeature(DLSS-SR) failed (rc=0x%X).",
                static_cast<unsigned int>(rc));
            return false;
        }
        return true;
    }

    bool NgxVkDlss::EnsureFgFeature(VkCommandBuffer cmd, const DlssGVkEvalInputs& in)
    {
        if (!IsFrameGenAvailable() || !m_fgParams)
            return false;

        const bool needRecreate =
            !m_fgFeature ||
            m_fgDispW != in.displayWidth ||
            m_fgDispH != in.displayHeight ||
            m_fgFormat != in.backbufferFormat;

        if (!needRecreate)
            return true;

        ReleaseFrameGenFeature();
        m_fgParams->Reset();

        m_fgParams->Set(NVSDK_NGX_Parameter_CreationNodeMask, 1u);
        m_fgParams->Set(NVSDK_NGX_Parameter_VisibilityNodeMask, 1u);
        m_fgParams->Set(NVSDK_NGX_Parameter_Width, in.displayWidth);
        m_fgParams->Set(NVSDK_NGX_Parameter_Height, in.displayHeight);
        m_fgParams->Set(kParamDlssgWidth, in.displayWidth);
        m_fgParams->Set(kParamDlssgHeight, in.displayHeight);
        m_fgParams->Set(kParamDlssgBackbufferFmt, static_cast<unsigned int>(in.backbufferFormat));
        m_fgParams->Set(kParamDlssgInternalWidth, in.renderWidth);
        m_fgParams->Set(kParamDlssgInternalHeight, in.renderHeight);
        m_fgParams->Set(kParamDlssgDynamicRes, 1u);
        // We interpolate the pure HUD-less frame and composite crisp UI on top in Vulkan.
        m_fgParams->Set(kParamDlssgUiRecompEnabled, 0u);

        NVSDK_NGX_Result rc = m_p->createFeature1
            ? m_p->createFeature1(m_device, cmd, NVSDK_NGX_Feature_FrameGeneration, m_fgParams, &m_fgFeature)
            : m_p->createFeature(cmd, NVSDK_NGX_Feature_FrameGeneration, m_fgParams, &m_fgFeature);

        if (NVSDK_NGX_FAILED(rc) || !m_fgFeature)
        {
            omwhdr::LogWarn("[NGX-VK] NVSDK_NGX_VULKAN_CreateFeature(FrameGeneration) failed (%ux%u fmt=%u, rc=0x%X).",
                in.displayWidth, in.displayHeight, static_cast<unsigned int>(in.backbufferFormat),
                static_cast<unsigned int>(rc));
            m_fgFeature = nullptr;
            return false;
        }

        m_fgDispW = in.displayWidth;
        m_fgDispH = in.displayHeight;
        m_fgRendW = in.renderWidth;
        m_fgRendH = in.renderHeight;
        m_fgFormat = in.backbufferFormat;

        omwhdr::LogInfo("[NGX-VK] Created DLSS-G feature (%ux%u fmt=%u, render=%ux%u, maxGen=%u)",
            in.displayWidth, in.displayHeight, static_cast<unsigned int>(in.backbufferFormat),
            in.renderWidth, in.renderHeight, m_dlssGMaxGeneratedFrames);
        return true;
    }

    bool NgxVkDlss::EvaluateFrameGen(VkCommandBuffer cmd, const DlssGVkEvalInputs& in)
    {
        if (!EnsureFgFeature(cmd, in))
            return false;

        const VkImageSubresourceRange colorRange{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };

        NVSDK_NGX_Resource_VK rBack{};
        rBack.Type = NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW;
        rBack.Resource.ImageViewInfo = { in.backbufferView, in.backbufferImage, colorRange, in.backbufferFormat, in.displayWidth, in.displayHeight };
        rBack.ReadWrite = false;

        NVSDK_NGX_Resource_VK rDepth{};
        rDepth.Type = NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW;
        rDepth.Resource.ImageViewInfo = { in.depthView, in.depthImage, colorRange, in.depthFormat, in.depthWidth, in.depthHeight };
        rDepth.ReadWrite = false;

        NVSDK_NGX_Resource_VK rMvec{};
        rMvec.Type = NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW;
        rMvec.Resource.ImageViewInfo = { in.mvecView, in.mvecImage, colorRange, in.mvecFormat, in.mvecWidth, in.mvecHeight };
        rMvec.ReadWrite = false;

        NVSDK_NGX_Resource_VK rOut{};
        rOut.Type = NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW;
        rOut.Resource.ImageViewInfo = { in.outputInterpView, in.outputInterpImage, colorRange, in.outputInterpFormat, in.displayWidth, in.displayHeight };
        rOut.ReadWrite = true;

        float camViewToClip[16];
        float clipToCamView[16];
        float clipToLensClip[16] = { 1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1 };
        float clipToPrevClip[16];
        float prevClipToClip[16];
        std::memcpy(camViewToClip, in.cameraViewToClip, sizeof(camViewToClip));
        std::memcpy(clipToCamView, in.clipToCameraView, sizeof(clipToCamView));
        std::memcpy(clipToPrevClip, in.clipToPrevClip, sizeof(clipToPrevClip));
        std::memcpy(prevClipToClip, in.prevClipToClip, sizeof(prevClipToClip));

        m_fgParams->Set(kParamDlssgBackbuffer, static_cast<void*>(&rBack));
        m_fgParams->Set(kParamDlssgMVecs, static_cast<void*>(&rMvec));
        m_fgParams->Set(kParamDlssgDepth, static_cast<void*>(&rDepth));
        m_fgParams->Set(kParamDlssgHudless, static_cast<void*>(nullptr));
        m_fgParams->Set(kParamDlssgUi, static_cast<void*>(nullptr));
        m_fgParams->Set(kParamDlssgUiAlpha, static_cast<void*>(nullptr));
        m_fgParams->Set(kParamDlssgDistField, static_cast<void*>(nullptr));
        m_fgParams->Set(kParamDlssgOutInterp, static_cast<void*>(&rOut));
        m_fgParams->Set(kParamDlssgOutReal, static_cast<void*>(nullptr));
        m_fgParams->Set(kParamDlssgOutDisable, static_cast<void*>(nullptr));

        const uint32_t mfCount = std::clamp<uint32_t>(in.multiFrameCount, 1u, m_dlssGMaxGeneratedFrames);
        const uint32_t mfIndex = std::clamp<uint32_t>(in.multiFrameIndex, 1u, mfCount);
        m_fgParams->Set(kParamDlssgMultiFrameCount, static_cast<unsigned int>(mfCount));
        m_fgParams->Set(kParamDlssgMultiFrameIndex, static_cast<unsigned int>(mfIndex));
        m_fgParams->Set(kParamDlssgBackbufFrameId, static_cast<unsigned long long>(in.backbufferFrameId));

        m_fgParams->Set(kParamDlssgCamViewToClip, static_cast<void*>(camViewToClip));
        m_fgParams->Set(kParamDlssgClipToCamView, static_cast<void*>(clipToCamView));
        m_fgParams->Set(kParamDlssgClipToLensClip, static_cast<void*>(clipToLensClip));
        m_fgParams->Set(kParamDlssgClipToPrevClip, static_cast<void*>(clipToPrevClip));
        m_fgParams->Set(kParamDlssgPrevClipToClip, static_cast<void*>(prevClipToClip));

        // Backbuffer is already upscaled/unjittered; MV buffer holds UV-space motion vectors,
        // and NGX DLSS-G scales them into pixel units of the motion-vector image.
        m_fgParams->Set(kParamDlssgJitterX, 0.0f);
        m_fgParams->Set(kParamDlssgJitterY, 0.0f);
        m_fgParams->Set(kParamDlssgMvecScaleX, static_cast<float>(in.renderWidth));
        m_fgParams->Set(kParamDlssgMvecScaleY, static_cast<float>(in.renderHeight));
        m_fgParams->Set(kParamDlssgPinholeX, 0.0f);
        m_fgParams->Set(kParamDlssgPinholeY, 0.0f);

        m_fgParams->Set(kParamDlssgCamPosX, in.cameraPos[0]);
        m_fgParams->Set(kParamDlssgCamPosY, in.cameraPos[1]);
        m_fgParams->Set(kParamDlssgCamPosZ, in.cameraPos[2]);
        m_fgParams->Set(kParamDlssgCamUpX, in.cameraUp[0]);
        m_fgParams->Set(kParamDlssgCamUpY, in.cameraUp[1]);
        m_fgParams->Set(kParamDlssgCamUpZ, in.cameraUp[2]);
        m_fgParams->Set(kParamDlssgCamRightX, in.cameraRight[0]);
        m_fgParams->Set(kParamDlssgCamRightY, in.cameraRight[1]);
        m_fgParams->Set(kParamDlssgCamRightZ, in.cameraRight[2]);
        m_fgParams->Set(kParamDlssgCamFwdX, in.cameraFwd[0]);
        m_fgParams->Set(kParamDlssgCamFwdY, in.cameraFwd[1]);
        m_fgParams->Set(kParamDlssgCamFwdZ, in.cameraFwd[2]);

        m_fgParams->Set(kParamDlssgCamNear, in.cameraNear);
        m_fgParams->Set(kParamDlssgCamFar, in.cameraFar);
        m_fgParams->Set(kParamDlssgCamFov, in.cameraFovRad);
        m_fgParams->Set(kParamDlssgCamAspect, in.cameraAspectRatio);

        m_fgParams->Set(kParamDlssgColorHdr, in.colorBuffersHdr ? 1u : 0u);
        m_fgParams->Set(kParamDlssgDepthInverted, in.depthInverted ? 1u : 0u);
        m_fgParams->Set(kParamDlssgCamMotionInc, 1u);
        m_fgParams->Set(kParamDlssgReset, in.reset ? 1u : 0u);
        m_fgParams->Set(kParamDlssgAutoReset, 0u);
        m_fgParams->Set(kParamDlssgNotRendering, 0u);
        m_fgParams->Set(kParamDlssgOrtho, 0u);
        m_fgParams->Set(kParamDlssgMvecInvalid, 0.0f);
        m_fgParams->Set(kParamDlssgMvecDilated, 0u);
        m_fgParams->Set(kParamDlssgMenuDetect, 0u);
        m_fgParams->Set(kParamDlssgMinDepthSep, 40.0f);

        m_fgParams->Set(kParamDlssgMvecSubX, 0u);
        m_fgParams->Set(kParamDlssgMvecSubY, 0u);
        m_fgParams->Set(kParamDlssgMvecSubW, in.renderWidth);
        m_fgParams->Set(kParamDlssgMvecSubH, in.renderHeight);
        m_fgParams->Set(kParamDlssgDepthSubX, 0u);
        m_fgParams->Set(kParamDlssgDepthSubY, 0u);
        m_fgParams->Set(kParamDlssgDepthSubW, in.renderWidth);
        m_fgParams->Set(kParamDlssgDepthSubH, in.renderHeight);
        m_fgParams->Set(kParamDlssgInBackSubX, 0u);
        m_fgParams->Set(kParamDlssgInBackSubY, 0u);
        m_fgParams->Set(kParamDlssgInBackSubW, in.displayWidth);
        m_fgParams->Set(kParamDlssgInBackSubH, in.displayHeight);
        m_fgParams->Set(kParamDlssgOutInterpSubX, 0u);
        m_fgParams->Set(kParamDlssgOutInterpSubY, 0u);
        m_fgParams->Set(kParamDlssgOutInterpSubW, in.displayWidth);
        m_fgParams->Set(kParamDlssgOutInterpSubH, in.displayHeight);

        NVSDK_NGX_Result rc = m_p->evaluateFeature(cmd, m_fgFeature, m_fgParams, nullptr);

        // Clear all stack-local pointers so m_fgParams never retains dangling pointers.
        const char* ptrKeys[] = {
            kParamDlssgBackbuffer, kParamDlssgMVecs, kParamDlssgDepth, kParamDlssgHudless,
            kParamDlssgUi, kParamDlssgUiAlpha, kParamDlssgDistField, kParamDlssgOutInterp,
            kParamDlssgOutReal, kParamDlssgOutDisable, kParamDlssgCamViewToClip,
            kParamDlssgClipToCamView, kParamDlssgClipToLensClip, kParamDlssgClipToPrevClip,
            kParamDlssgPrevClipToClip
        };
        for (const char* k : ptrKeys)
            m_fgParams->Set(k, static_cast<void*>(nullptr));

        if (NVSDK_NGX_FAILED(rc))
        {
            omwhdr::LogWarn("[NGX-VK] NVSDK_NGX_VULKAN_EvaluateFeature(DLSS-G idx=%u/%u) failed (rc=0x%X).",
                mfIndex, mfCount, static_cast<unsigned int>(rc));
            return false;
        }
        return true;
    }

    void NgxVkDlss::ShutdownDeviceOnly()
    {
        ReleaseFrameGenFeature();
        ReleaseFeature();
        if (m_fgParams && m_p && m_p->destroyParams)
        {
            m_p->destroyParams(m_fgParams);
            m_fgParams = nullptr;
        }
        if (m_params && m_p && m_p->destroyParams)
        {
            m_p->destroyParams(m_params);
            m_params = nullptr;
        }
        if (m_initialized && m_p)
        {
            if (m_p->shutdown1)
            {
                int remainingRefs = 0;
                m_p->shutdown1(m_device, &remainingRefs);
            }
            else if (m_p->shutdown)
            {
                m_p->shutdown();
            }
            m_initialized = false;
        }
        m_dlssAvailable = false;
        m_dlssGAvailable = false;
        m_dlssGMaxGeneratedFrames = 1;
        m_device = VK_NULL_HANDLE;
    }

    void NgxVkDlss::Shutdown()
    {
        ShutdownDeviceOnly();
        if (m_p)
        {
            delete m_p;
            m_p = nullptr;
        }
        if (m_lib)
        {
            dlclose(m_lib);
            m_lib = nullptr;
        }
    }
}
