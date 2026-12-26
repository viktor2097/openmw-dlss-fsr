#include "config.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdarg>
#include <cstdio>
#include <iterator>
#include <mutex>
#include <share.h>

extern HMODULE g_selfModule;

namespace omwhdr
{
    namespace
    {
        std::mutex g_logMutex;
        FILE* g_logFile = nullptr;
        bool g_verbose = false;

        void WriteLogLine(const char* level, const char* fmt, va_list args)
        {
            std::lock_guard<std::mutex> lock(g_logMutex);
            if (!g_logFile)
            {
                auto path = GetPluginDirectory() / L"openmw_dlss_fsr.log";
                g_logFile = _wfsopen(path.c_str(), L"a", _SH_DENYNO);
            }
            if (!g_logFile)
                return;

            SYSTEMTIME st{};
            GetLocalTime(&st);
            std::fprintf(g_logFile, "[%02u:%02u:%02u.%03u][%s] ",
                st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, level);
            std::vfprintf(g_logFile, fmt, args);
            std::fputc('\n', g_logFile);
            std::fflush(g_logFile);
        }
    }

    std::filesystem::path GetPluginDirectory()
    {
        wchar_t buf[MAX_PATH * 2]{};
        DWORD len = GetModuleFileNameW(g_selfModule, buf, static_cast<DWORD>(std::size(buf)));
        if (len == 0)
            return std::filesystem::current_path();
        return std::filesystem::path(buf).parent_path();
    }

    void InitLogging(bool verbose)
    {
        std::lock_guard<std::mutex> lock(g_logMutex);
        g_verbose = verbose;
    }

    void ShutdownLogging()
    {
        std::lock_guard<std::mutex> lock(g_logMutex);
        if (g_logFile)
        {
            std::fclose(g_logFile);
            g_logFile = nullptr;
        }
    }

    void LogInfo(const char* fmt, ...)
    {
        va_list args;
        va_start(args, fmt);
        WriteLogLine("INFO", fmt, args);
        va_end(args);
    }

    void LogWarn(const char* fmt, ...)
    {
        va_list args;
        va_start(args, fmt);
        WriteLogLine("WARN", fmt, args);
        va_end(args);
    }

    void LogError(const char* fmt, ...)
    {
        va_list args;
        va_start(args, fmt);
        WriteLogLine("ERR ", fmt, args);
        va_end(args);
    }

    void LogDebug(const char* fmt, ...)
    {
        if (!g_verbose)
            return;
        va_list args;
        va_start(args, fmt);
        WriteLogLine("DBG ", fmt, args);
        va_end(args);
    }
}
