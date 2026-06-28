#include "pch.h"
#include "utils/logger.h"

#include <Windows.h>
#include <cstdio>
#include <share.h>
#include <mutex>
#include <sstream>

static std::mutex g_logMutex;
static std::string g_logPath;
static bool g_initialized = false;

static std::string GetDllDirectoryLogPath() {
    HMODULE hMod = nullptr;
    // Get the module that contains this function
    if (!GetModuleHandleExA(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            (LPCSTR)&GetDllDirectoryLogPath,
            &hMod)) {
        return "";
    }

    char path[MAX_PATH] = {0};
    DWORD n = GetModuleFileNameA(hMod, path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) {
        return "";
    }

    std::string p(path);
    // strip filename
    size_t pos = p.find_last_of("\\/");
    if (pos == std::string::npos) {
        return "windbgInprocMcp.log";
    }
    p = p.substr(0, pos + 1);
    p += "windbgInprocMcp.log";
    return p;
}

static std::string GetFallbackTempLogPath() {
    char buf[MAX_PATH] = {0};
    DWORD n = GetTempPathA(MAX_PATH, buf);
    if (n == 0 || n >= MAX_PATH) {
        return "C:\\Windows\\Temp\\windbgInprocMcp.log";
    }
    std::string p(buf);
    if (!p.empty() && (p.back() != '\\' && p.back() != '/')) {
        p.push_back('\\');
    }
    p += "windbgInprocMcp.log";
    return p;
}

static std::string Now() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char t[64];
    std::snprintf(t, sizeof(t), "%04u-%02u-%02u %02u:%02u:%02u.%03u",
        st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    return t;
}

static std::string GetDllFullPath() {
    HMODULE hMod = nullptr;
    if (!GetModuleHandleExA(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            (LPCSTR)&GetDllFullPath,
            &hMod)) {
        return "";
    }
    char path[MAX_PATH] = {0};
    DWORD n = GetModuleFileNameA(hMod, path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) {
        return "";
    }
    return std::string(path);
}

void McpLog::Init() {
    std::lock_guard<std::mutex> lock(g_logMutex);
    if (g_initialized) return;

    g_logPath = GetDllDirectoryLogPath();
    if (g_logPath.empty()) {
        g_logPath = GetFallbackTempLogPath();
    }

    // Truncate on each DLL load; do not append prior sessions
    FILE* f = _fsopen(g_logPath.c_str(), "w", _SH_DENYNO);
    if (f) {
        const DWORD pid = GetCurrentProcessId();
        const std::string dllPath = GetDllFullPath();
        std::fprintf(f, "==== LOG START %s ====\n", Now().c_str());
        std::fprintf(f, "PID=%lu\n", (unsigned long)pid);
        std::fprintf(f, "DLL=%s\n", dllPath.empty() ? "(unknown)" : dllPath.c_str());
        std::fprintf(f, "LOG=%s\n", g_logPath.c_str());
        std::fprintf(f, "----\n");
        std::fflush(f);
        std::fclose(f);
        g_initialized = true;
    }
}

void McpLog::Shutdown() {
    std::lock_guard<std::mutex> lock(g_logMutex);
    if (!g_initialized || g_logPath.empty()) return;
    FILE* f = _fsopen(g_logPath.c_str(), "a", _SH_DENYNO);
    if (f) {
        std::fprintf(f, "----\n");
        std::fprintf(f, "==== LOG END %s ====\n", Now().c_str());
        std::fflush(f);
        std::fclose(f);
    }
    g_initialized = false;
    g_logPath.clear();
}

std::string McpLog::Truncate(const std::string& s, size_t maxLen) {
    if (s.size() <= maxLen) return s;
    return s.substr(0, maxLen) + " ... [truncated, total " + std::to_string(s.size()) + " bytes]";
}

void McpLog::Write(const char* level, const std::string& msg) {
    Init();
    std::lock_guard<std::mutex> lock(g_logMutex);
    if (!g_initialized || g_logPath.empty()) return;
    FILE* f = _fsopen(g_logPath.c_str(), "a", _SH_DENYNO);
    if (!f) return;
    std::fprintf(f, "[%s] [%s] %s\n", Now().c_str(), level, msg.c_str());
    std::fflush(f);
    std::fclose(f);
}

void McpLog::WriteBlock(const char* level, const std::string& title, const std::string& body) {
    Init();
    std::lock_guard<std::mutex> lock(g_logMutex);
    if (!g_initialized || g_logPath.empty()) return;
    FILE* f = _fsopen(g_logPath.c_str(), "a", _SH_DENYNO);
    if (!f) return;
    std::fprintf(f, "[%s] [%s] %s\n", Now().c_str(), level, title.c_str());
    std::istringstream iss(body);
    std::string line;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::fprintf(f, "    %s\n", line.c_str());
    }
    std::fflush(f);
    std::fclose(f);
}

