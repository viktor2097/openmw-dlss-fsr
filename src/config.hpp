#pragma once

#include <filesystem>

namespace omwhdr
{
    std::filesystem::path GetPluginDirectory();
    void InitLogging(bool verbose);
    void ShutdownLogging();
    void LogInfo(const char* fmt, ...);
    void LogWarn(const char* fmt, ...);
    void LogError(const char* fmt, ...);
    void LogDebug(const char* fmt, ...);
}
