#pragma once

#include <filesystem>

namespace omwhdr
{
    std::filesystem::path GetPluginDirectory();
    // Pre-reads omw_dlss_fsr.uFgBackend (0..2) from OpenMW's shaders.yaml so background startup
    // boots directly into the user's saved FG backend with zero reinit freeze on first save load.
    int ReadSavedFgBackendFromShadersYaml();
    void InitLogging(bool verbose);
    void ShutdownLogging();
    void LogInfo(const char* fmt, ...);
    void LogWarn(const char* fmt, ...);
    void LogError(const char* fmt, ...);
    void LogDebug(const char* fmt, ...);
}
