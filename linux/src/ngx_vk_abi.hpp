#pragma once

// Minimal binary-interface definitions for dynamically loading NVIDIA's
// libnvidia-ngx.so.1 runtime via dlopen/dlsym on Linux Vulkan.
// Contains only the public ABI struct layouts, enum values, and parameter key
// strings required for runtime interop — zero proprietary NVIDIA code or binaries.

#include <cstddef>
#include <cstdint>

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan.h>

struct ID3D11Resource;
struct ID3D12Resource;
struct NVSDK_NGX_Handle;
struct NVSDK_NGX_FeatureCommonInfo_Internal;

enum NVSDK_NGX_Version
{
    NVSDK_NGX_Version_API = 0x0000015
};

enum NVSDK_NGX_Result : unsigned int
{
    NVSDK_NGX_Result_Success                  = 0x1u,
    NVSDK_NGX_Result_Fail                     = 0xBAD00000u,
    NVSDK_NGX_Result_FAIL_FeatureNotSupported = NVSDK_NGX_Result_Fail | 1u,
    NVSDK_NGX_Result_FAIL_NotImplemented      = NVSDK_NGX_Result_Fail | 18u,
};

inline bool NVSDK_NGX_SUCCEED(NVSDK_NGX_Result v) { return (static_cast<unsigned int>(v) & 0xFFF00000u) != NVSDK_NGX_Result_Fail; }
inline bool NVSDK_NGX_FAILED(NVSDK_NGX_Result v)  { return (static_cast<unsigned int>(v) & 0xFFF00000u) == NVSDK_NGX_Result_Fail; }

enum NVSDK_NGX_Feature
{
    NVSDK_NGX_Feature_SuperSampling   = 1,
    NVSDK_NGX_Feature_FrameGeneration = 11,
};

enum NVSDK_NGX_PerfQuality_Value
{
    NVSDK_NGX_PerfQuality_Value_MaxPerf          = 0,
    NVSDK_NGX_PerfQuality_Value_Balanced         = 1,
    NVSDK_NGX_PerfQuality_Value_MaxQuality       = 2,
    NVSDK_NGX_PerfQuality_Value_UltraPerformance = 3,
    NVSDK_NGX_PerfQuality_Value_UltraQuality     = 4,
    NVSDK_NGX_PerfQuality_Value_DLAA             = 5,
};

enum NVSDK_NGX_DLSS_Hint_Render_Preset
{
    NVSDK_NGX_DLSS_Hint_Render_Preset_Default = 0,
    NVSDK_NGX_DLSS_Hint_Render_Preset_J       = 10,
    NVSDK_NGX_DLSS_Hint_Render_Preset_K       = 11,
    NVSDK_NGX_DLSS_Hint_Render_Preset_L       = 12,
    NVSDK_NGX_DLSS_Hint_Render_Preset_M       = 13,
};

enum NVSDK_NGX_DLSS_Feature_Flags
{
    NVSDK_NGX_DLSS_Feature_Flags_None          = 0,
    NVSDK_NGX_DLSS_Feature_Flags_IsHDR         = 1 << 0,
    NVSDK_NGX_DLSS_Feature_Flags_MVLowRes      = 1 << 1,
    NVSDK_NGX_DLSS_Feature_Flags_DepthInverted = 1 << 3,
};

enum NVSDK_NGX_EngineType
{
    NVSDK_NGX_ENGINE_TYPE_CUSTOM = 0,
};

enum NVSDK_NGX_Logging_Level
{
    NVSDK_NGX_LOGGING_LEVEL_OFF = 0,
};

enum NVSDK_NGX_Feature_Support_Result
{
    NVSDK_NGX_FeatureSupportResult_Supported = 0,
};

enum NVSDK_NGX_Application_Identifier_Type
{
    NVSDK_NGX_Application_Identifier_Type_Application_Id = 0,
    NVSDK_NGX_Application_Identifier_Type_Project_Id     = 1,
};

using NVSDK_NGX_AppLogCallback = void (*)(const char*, NVSDK_NGX_Logging_Level, NVSDK_NGX_Feature);
using PFN_NVSDK_NGX_ProgressCallback = void (*)(float, bool&);

struct NVSDK_NGX_PathListInfo
{
    const wchar_t* const* Path;
    unsigned int Length;
};

struct NVSDK_NGX_LoggingInfo
{
    NVSDK_NGX_AppLogCallback LoggingCallback;
    NVSDK_NGX_Logging_Level MinimumLoggingLevel;
    bool DisableOtherLoggingSinks;
};

struct NVSDK_NGX_FeatureCommonInfo
{
    NVSDK_NGX_PathListInfo PathListInfo;
    NVSDK_NGX_FeatureCommonInfo_Internal* InternalData;
    NVSDK_NGX_LoggingInfo LoggingInfo;
};

struct NVSDK_NGX_ProjectIdDescription
{
    const char* ProjectId;
    NVSDK_NGX_EngineType EngineType;
    const char* EngineVersion;
};

struct NVSDK_NGX_Application_Identifier
{
    NVSDK_NGX_Application_Identifier_Type IdentifierType;
    union
    {
        NVSDK_NGX_ProjectIdDescription ProjectDesc;
        unsigned long long ApplicationId;
    } v;
};

struct NVSDK_NGX_FeatureDiscoveryInfo
{
    NVSDK_NGX_Version SDKVersion;
    NVSDK_NGX_Feature FeatureID;
    NVSDK_NGX_Application_Identifier Identifier;
    const wchar_t* ApplicationDataPath;
    const NVSDK_NGX_FeatureCommonInfo* FeatureInfo;
};

struct NVSDK_NGX_FeatureRequirement
{
    NVSDK_NGX_Feature_Support_Result FeatureSupported;
    unsigned int MinHWArchitecture;
    char MinOSVersion[255];
};

enum NVSDK_NGX_Resource_VK_Type
{
    NVSDK_NGX_RESOURCE_VK_TYPE_VK_IMAGEVIEW = 0,
    NVSDK_NGX_RESOURCE_VK_TYPE_VK_BUFFER    = 1,
};

struct NVSDK_NGX_ImageViewInfo_VK
{
    VkImageView ImageView;
    VkImage Image;
    VkImageSubresourceRange SubresourceRange;
    VkFormat Format;
    unsigned int Width;
    unsigned int Height;
};

struct NVSDK_NGX_BufferInfo_VK
{
    VkBuffer Buffer;
    unsigned int SizeInBytes;
};

struct NVSDK_NGX_Resource_VK
{
    union
    {
        NVSDK_NGX_ImageViewInfo_VK ImageViewInfo;
        NVSDK_NGX_BufferInfo_VK BufferInfo;
    } Resource;
    NVSDK_NGX_Resource_VK_Type Type;
    bool ReadWrite;
};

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

// DLSS-SR parameter key strings
#define NVSDK_NGX_Parameter_SuperSampling_Available                    "SuperSampling.Available"
#define NVSDK_NGX_Parameter_SuperSampling_NeedsUpdatedDriver           "SuperSampling.NeedsUpdatedDriver"
#define NVSDK_NGX_Parameter_CreationNodeMask                           "CreationNodeMask"
#define NVSDK_NGX_Parameter_VisibilityNodeMask                         "VisibilityNodeMask"
#define NVSDK_NGX_Parameter_Width                                      "Width"
#define NVSDK_NGX_Parameter_Height                                     "Height"
#define NVSDK_NGX_Parameter_OutWidth                                   "OutWidth"
#define NVSDK_NGX_Parameter_OutHeight                                  "OutHeight"
#define NVSDK_NGX_Parameter_PerfQualityValue                           "PerfQualityValue"
#define NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags                  "DLSS.Feature.Create.Flags"
#define NVSDK_NGX_Parameter_DLSS_Enable_Output_Subrects                "DLSS.Enable.Output.Subrects"
#define NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA               "DLSS.Hint.Render.Preset.DLAA"
#define NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality            "DLSS.Hint.Render.Preset.Quality"
#define NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced           "DLSS.Hint.Render.Preset.Balanced"
#define NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance        "DLSS.Hint.Render.Preset.Performance"
#define NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance   "DLSS.Hint.Render.Preset.UltraPerformance"
#define NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraQuality       "DLSS.Hint.Render.Preset.UltraQuality"
#define NVSDK_NGX_Parameter_Color                                      "Color"
#define NVSDK_NGX_Parameter_Depth                                      "Depth"
#define NVSDK_NGX_Parameter_MotionVectors                              "MotionVectors"
#define NVSDK_NGX_Parameter_Output                                     "Output"
#define NVSDK_NGX_Parameter_Jitter_Offset_X                            "Jitter.Offset.X"
#define NVSDK_NGX_Parameter_Jitter_Offset_Y                            "Jitter.Offset.Y"
#define NVSDK_NGX_Parameter_MV_Scale_X                                 "MV.Scale.X"
#define NVSDK_NGX_Parameter_MV_Scale_Y                                 "MV.Scale.Y"
#define NVSDK_NGX_Parameter_Reset                                      "Reset"
#define NVSDK_NGX_Parameter_FrameTimeDeltaInMsec                       "FrameTimeDeltaInMsec"
#define NVSDK_NGX_Parameter_DLSS_Pre_Exposure                          "DLSS.Pre.Exposure"
#define NVSDK_NGX_Parameter_DLSS_Exposure_Scale                        "DLSS.Exposure.Scale"
#define NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_X            "DLSS.Input.Color.Subrect.Base.X"
#define NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_Y            "DLSS.Input.Color.Subrect.Base.Y"
#define NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_X            "DLSS.Input.Depth.Subrect.Base.X"
#define NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_Y            "DLSS.Input.Depth.Subrect.Base.Y"
#define NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_X                "DLSS.Input.MV.Subrect.Base.X"
#define NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_Y                "DLSS.Input.MV.Subrect.Base.Y"
#define NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_X                 "DLSS.Output.Subrect.Base.X"
#define NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_Y                 "DLSS.Output.Subrect.Base.Y"
#define NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width       "DLSS.Render.Subrect.Dimensions.Width"
#define NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height      "DLSS.Render.Subrect.Dimensions.Height"
