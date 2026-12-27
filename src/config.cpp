#include "config.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <mutex>
#include <share.h>
#include <string>

extern HMODULE g_selfModule;

namespace omwhdr
{
    namespace
    {
        std::mutex g_logMutex;
        FILE* g_logFile = nullptr;
        bool g_logOpenAttempted = false;
        bool g_verbose = false;

        // allowRegistry=false uses only kernel32 GetEnvironmentVariableW (safe during DllMain).
        // allowRegistry=true also queries User Shell Folders\Personal (handles OneDrive / relocated Documents).
        std::filesystem::path GetOpenMwUserDir(bool allowRegistry)
        {
            std::filesystem::path docsDir;
            if (allowRegistry)
            {
                HKEY hKey = nullptr;
                if (RegOpenKeyExW(
                        HKEY_CURRENT_USER,
                        L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\User Shell Folders",
                        0, KEY_READ, &hKey) == ERROR_SUCCESS)
                {
                    wchar_t raw[MAX_PATH * 2]{};
                    DWORD rawBytes = static_cast<DWORD>(sizeof(raw) - sizeof(wchar_t));
                    DWORD type = 0;
                    if (RegQueryValueExW(hKey, L"Personal", nullptr, &type, reinterpret_cast<LPBYTE>(raw), &rawBytes) == ERROR_SUCCESS &&
                        (type == REG_SZ || type == REG_EXPAND_SZ))
                    {
                        wchar_t expanded[MAX_PATH * 2]{};
                        const DWORD en = ExpandEnvironmentStringsW(raw, expanded, static_cast<DWORD>(std::size(expanded)));
                        if (en > 0 && en <= std::size(expanded))
                            docsDir = expanded;
                    }
                    RegCloseKey(hKey);
                }
            }
            if (docsDir.empty())
            {
                wchar_t prof[MAX_PATH * 2]{};
                const DWORD n = GetEnvironmentVariableW(L"USERPROFILE", prof, static_cast<DWORD>(std::size(prof)));
                if (n > 0 && n < std::size(prof))
                    docsDir = std::filesystem::path(prof) / L"Documents";
            }
            if (docsDir.empty())
                return {};
            return docsDir / L"My Games" / L"OpenMW";
        }

        void WriteLogLine(const char* level, const char* fmt, va_list args)
        {
            std::lock_guard<std::mutex> lock(g_logMutex);
            if (!g_logFile && !g_logOpenAttempted)
            {
                g_logOpenAttempted = true;
                auto path = GetPluginDirectory() / L"openmw_dlss_fsr.log";
                g_logFile = _wfsopen(path.c_str(), L"a", _SH_DENYNO);
                if (!g_logFile)
                {
                    auto userDir = GetOpenMwUserDir(false);
                    if (!userDir.empty())
                    {
                        std::error_code ec;
                        std::filesystem::create_directories(userDir, ec);
                        auto fb = userDir / L"openmw_dlss_fsr.log";
                        g_logFile = _wfsopen(fb.c_str(), L"a", _SH_DENYNO);
                    }
                }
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

    int ReadSavedFgBackendFromShadersYaml()
    {
        const auto userDir = GetOpenMwUserDir(true);
        if (userDir.empty())
            return 0;

        const auto yamlPath = userDir / L"shaders.yaml";
        FILE* f = _wfsopen(yamlPath.c_str(), L"r", _SH_DENYNO);
        if (!f)
            return 0;

        char line[512]{};
        bool inSection = false;
        int sectionIndent = -1;
        int result = 0;
        while (std::fgets(line, static_cast<int>(sizeof(line)), f))
        {
            int indent = 0;
            while (line[indent] == ' ') ++indent;
            const char* p = line + indent;
            if (*p == '\0' || *p == '\r' || *p == '\n' || *p == '#')
                continue;

            if (!inSection)
            {
                if (std::strncmp(p, "omw_dlss_fsr:", 13) == 0)
                {
                    inSection = true;
                    sectionIndent = indent;
                }
            }
            else
            {
                if (indent <= sectionIndent)
                    break;
                if (std::strncmp(p, "uFgBackend:", 11) == 0)
                {
                    char* endPtr = nullptr;
                    const long val = std::strtol(p + 11, &endPtr, 10);
                    if (endPtr != p + 11)
                        result = std::clamp(static_cast<int>(val), 0, 2);
                    break;
                }
            }
        }
        std::fclose(f);
        return result;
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
