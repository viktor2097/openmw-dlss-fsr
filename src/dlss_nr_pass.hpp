#pragma once

#include <d3d12.h>
#include <wrl/client.h>
#include <chrono>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace omwfg
{
    struct DlssNrSettings
    {
        bool  enabled     = false;
        float intensity   = 0.85f; // DLSSNR.Intensity [0..1]
        float localTone   = 0.5f;  // DLSSNR.LocalToneStrength [0..1]
        float localStruct = 0.5f;  // DLSSNR.LocalStructureStrength [0..1]
        int   style       = 0;     // DLSSNR.Style: 0=Balanced, 1=Sharp, 2=Cinematic
        int   preset      = 0;     // DLSSNR.Hint.Render.Preset: 0=Auto, 1=Original, 2=Optimized
        int   passes      = 1;     // Sequential NR passes [1..3] (each with independent temporal history)
        bool  useAutoMask = true;  // DLSSNR.UseAutoMask
        float skinStruct  = -1.0f; // DLSSNR.SkinStructureStrength (-1=auto, 0..2=override)
        int   maskBlend   = 0;     // DLSSNR.MaskBlendMode [0..2]
    };

    // Standalone NVIDIA DLSS 5 Neural Rendering (NGX Feature 18) D3D12 pass.
    // Dynamically loads nvngx_dlssnr.dll lazily ONLY when enabled and present — zero overhead when Off or absent.
    // Zero proprietary NVIDIA headers or binaries required at build time.
    class DlssNrPass
    {
    public:
        DlssNrPass() = default;
        ~DlssNrPass();

        DlssNrPass(const DlssNrPass&) = delete;
        DlssNrPass& operator=(const DlssNrPass&) = delete;

        static constexpr uint32_t kMaxRingSlots = 3;

        // Fast cached check for nvngx_dlssnr.dll in <pluginDir>\streamline\ or <pluginDir>\.
        bool HasDll(const std::wstring& pluginDir);

        // Executes Pre-SR (or Native) DLSS 5 Neural Rendering on cmdList:
        //   1. Reversible HDR Hybrid encode -> sRGB [0,1] proxy (or SDR passthrough)
        //   2. NGX Feature 18 EvaluateFeature(Color, Depth, MVec, Output)
        //   3. Highlight-preserving OkLab HDR resolve -> outLinear ([0..renderW, 0..renderH])
        //
        // Expected resource states on entry:
        //   colorIn   : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE (display-sized or render-sized, active top-left renderW x renderH)
        //   depthIn   : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE (active top-left renderW x renderH)
        //   mvecIn    : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE (active top-left renderW x renderH, normalized UV delta)
        //   outLinear : D3D12_RESOURCE_STATE_UNORDERED_ACCESS (same dimensions as colorIn; written at [0..renderW, 0..renderH])
        //
        // Resource states on exit match entry states (outLinear remains UNORDERED_ACCESS with UAV barrier issued).
        bool Execute(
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
            const std::function<void()>& waitForGpuIdle);

        void ResetHistory() { m_forceReset = true; }
        // Frees NGX feature handles and working textures while keeping the DLL/NGX runtime loaded.
        void ReleaseResources(const std::function<void()>& waitForGpuIdle = nullptr);
        void Shutdown(const std::function<void()>& waitForGpuIdle = nullptr);

        bool IsActive() const { return m_active; }
        double LastGpuMs() const { return m_lastGpuMs; }

    private:
        struct IatBinding
        {
            void** slot = nullptr;
            void*  original = nullptr;
            bool   wide = true;
        };

        bool EnsureRuntimeLoaded(ID3D12Device* device, const std::wstring& pluginDir);
        bool EnsurePipelinesAndTiming(ID3D12Device* device, ID3D12CommandQueue* queue);
        bool EnsureWorkingTextures(ID3D12Device* device, int w, int h, bool needPing);
        bool EnsureFeature(
            ID3D12Device* device,
            ID3D12CommandQueue* queue,
            int w,
            int h,
            const DlssNrSettings& settings,
            const std::function<void()>& waitForGpuIdle);
        void ReleaseFeatureOnly();
        void UnloadRuntime();

        static constexpr int kMaxPasses = 3;

        // Cached DLL discovery
        bool m_dllChecked = false;
        std::wstring m_checkedPluginDir;
        std::wstring m_dllPath;
        bool m_loggedMissing = false;

        // Runtime & NGX handles (opaque pointers to keep header free of NGX types)
        bool m_runtimeFailed = false;
        bool m_runtimeInitialized = false;
        bool m_coreOwnedByUs = false;
        bool m_snippetBorrowed = false;
        HMODULE m_coreModule = nullptr;
        HMODULE m_snippetModule = nullptr;
        std::vector<IatBinding> m_iatBindings;

        void* m_initParams = nullptr;            // NVSDK_NGX_Parameter*
        void* m_featureParams = nullptr;         // NVSDK_NGX_Parameter*
        void* m_featureHandles[kMaxPasses]{};    // NVSDK_NGX_Handle* (one per pass for independent temporal history)
        int   m_builtPasses = 0;
        ID3D12Device* m_boundDevice = nullptr;

        // Latched feature configuration (rebuilt when dimensions or tuning change)
        int m_featW = 0;
        int m_featH = 0;
        DlssNrSettings m_builtSettings{};
        bool m_hasPendingTuning = false;
        DlssNrSettings m_pendingSettings{};
        std::chrono::steady_clock::time_point m_pendingTuningSince{};
        bool m_forceReset = true;
        bool m_active = false;
        uint64_t m_evalCount = 0;

        // Dedicated command allocator/list for synchronous CreateFeature weight upload
        Microsoft::WRL::ComPtr<ID3D12CommandAllocator> m_createAlloc;
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> m_createCmdList;

        // Reversible HDR Encode & Resolve compute pipelines
        Microsoft::WRL::ComPtr<ID3D12RootSignature> m_codecRootSig;
        Microsoft::WRL::ComPtr<ID3D12PipelineState> m_encodePso;
        Microsoft::WRL::ComPtr<ID3D12PipelineState> m_resolvePso;
        Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_descHeap;
        uint32_t m_descStride = 0;

        // Working render-res textures (exact renderW x renderH)
        Microsoft::WRL::ComPtr<ID3D12Resource> m_proxyIn;  // RGBA16F UAV/SRV (sRGB proxy fed to DLSS-NR)
        Microsoft::WRL::ComPtr<ID3D12Resource> m_modelOut; // RGBA16F UAV/SRV (final sRGB output from DLSS-NR)
        Microsoft::WRL::ComPtr<ID3D12Resource> m_pingTex;  // Lazy RGBA16F ping-pong buffer (only allocated when passes > 1)
        int m_texW = 0;
        int m_texH = 0;

        // Hardware GPU timestamp queries (2 timestamps per ring slot)
        Microsoft::WRL::ComPtr<ID3D12QueryHeap> m_tsQueryHeap;
        Microsoft::WRL::ComPtr<ID3D12Resource> m_tsReadback;
        uint64_t m_gpuTimestampFreq = 0;
        bool m_tsSlotWritten[kMaxRingSlots]{};
        double m_lastGpuMs = 0.0;
    };
}
