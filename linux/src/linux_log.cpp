#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "linux_log.hpp"

#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dlfcn.h>
#include <filesystem>
#include <mutex>

namespace
{
    std::mutex g_logMutex;
    FILE* g_logFile = nullptr;
    bool g_logInited = false;
    bool g_logToStderr = false;
    bool g_verbose = false;

    std::filesystem::path ResolveLogPath()
    {
        if (const char* env = std::getenv("OPENMW_DLSS_FSR_LOG"); env && env[0] != '\0')
            return std::filesystem::path(env);

        const char* xdg = std::getenv("XDG_CONFIG_HOME");
        if (xdg && xdg[0] != '\0')
            return std::filesystem::path(xdg) / "openmw" / "openmw_dlss_fsr.log";

        const char* home = std::getenv("HOME");
        if (home && home[0] != '\0')
            return std::filesystem::path(home) / ".config" / "openmw" / "openmw_dlss_fsr.log";

        return std::filesystem::path("/tmp/openmw_dlss_fsr.log");
    }

    void WriteLog(const char* level, const char* fmt, va_list args)
    {
        std::lock_guard<std::mutex> lock(g_logMutex);
        if (!g_logInited)
        {
            g_logInited = true;
            if (const char* se = std::getenv("OPENMW_DLSS_FSR_STDERR"); se && se[0] == '1')
                g_logToStderr = true;
            if (const char* vb = std::getenv("OPENMW_DLSS_FSR_VERBOSE"); vb && vb[0] == '1')
                g_verbose = true;

            const auto logPath = ResolveLogPath();
            std::error_code ec;
            std::filesystem::create_directories(logPath.parent_path(), ec);
            g_logFile = std::fopen(logPath.c_str(), "w");
        }

        const auto now = std::chrono::system_clock::now();
        const std::time_t tt = std::chrono::system_clock::to_time_t(now);
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            now.time_since_epoch()) %
                        1000;
        struct tm tmBuf{};
        localtime_r(&tt, &tmBuf);

        char msg[2048];
        std::vsnprintf(msg, sizeof(msg), fmt, args);

        if (g_logFile)
        {
            std::fprintf(g_logFile, "[%02d:%02d:%02d.%03d] [%s] %s\n",
                tmBuf.tm_hour, tmBuf.tm_min, tmBuf.tm_sec, static_cast<int>(ms.count()), level, msg);
            std::fflush(g_logFile);
        }
        if (g_logToStderr)
        {
            std::fprintf(stderr, "[openmw-dlss-fsr] [%s] %s\n", level, msg);
            std::fflush(stderr);
        }
    }
}

namespace omwhdr
{
    void InitLogging()
    {
        LogInfo("Logger initialized");
    }

    void ShutdownLogging()
    {
        std::lock_guard<std::mutex> lock(g_logMutex);
        if (g_logFile)
        {
            std::fclose(g_logFile);
            g_logFile = nullptr;
        }
        g_logInited = false;
    }

    void LogInfo(const char* fmt, ...)
    {
        va_list args;
        va_start(args, fmt);
        WriteLog("INFO", fmt, args);
        va_end(args);
    }

    void LogWarn(const char* fmt, ...)
    {
        va_list args;
        va_start(args, fmt);
        WriteLog("WARN", fmt, args);
        va_end(args);
    }

    void LogError(const char* fmt, ...)
    {
        va_list args;
        va_start(args, fmt);
        WriteLog("ERROR", fmt, args);
        va_end(args);
    }

    void LogDebug(const char* fmt, ...)
    {
        if (!g_verbose)
            return;
        va_list args;
        va_start(args, fmt);
        WriteLog("DEBUG", fmt, args);
        va_end(args);
    }
}

namespace omwlinux
{
    std::string GetSelfLibraryDirectory()
    {
        Dl_info info{};
        if (dladdr(reinterpret_cast<void*>(&GetSelfLibraryDirectory), &info) && info.dli_fname)
        {
            std::error_code ec;
            auto p = std::filesystem::canonical(info.dli_fname, ec);
            if (!ec)
                return p.parent_path().string();
            return std::filesystem::path(info.dli_fname).parent_path().string();
        }
        return ".";
    }

    std::string GetDataDirectory()
    {
        const char* xdg = std::getenv("XDG_CACHE_HOME");
        std::filesystem::path dir = (xdg && xdg[0] != '\0')
            ? (std::filesystem::path(xdg) / "openmw-dlss-fsr")
            : (std::getenv("HOME")
                   ? (std::filesystem::path(std::getenv("HOME")) / ".cache" / "openmw-dlss-fsr")
                   : std::filesystem::path("/tmp/openmw-dlss-fsr"));
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        return dir.string();
    }
}
