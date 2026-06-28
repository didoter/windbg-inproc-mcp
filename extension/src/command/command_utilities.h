#pragma once

#include "pch.h"
#include "../utils/constants.h"
#include <mutex>
#include <string>

/**
 * @brief WinDbg command execution helpers for the in-proc HTTP MCP server.
 */
class CommandUtilities {
public:
    static std::string ExecuteWinDbgCommand(
        const std::string& command,
        unsigned int timeoutMs = Constants::DEFAULT_TIMEOUT_MS);

    static std::string BreakDebugger();

    static unsigned int GetTimeoutForCommand(const std::string& command);

    static double GetLastExecutionTime();

    static std::string GetSessionId();

private:
    static std::mutex s_staticMembersMutex;
    static double g_lastExecutionTime;
    static std::string g_sessionId;

    static std::string GenerateSessionId();
};
