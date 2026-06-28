/**
 * @file constants.h
 * @brief Common constants used throughout the WinDbg In-Proc MCP.
 */
#pragma once

#include <Windows.h>

namespace Constants {
    // Command timeouts (milliseconds)
    constexpr unsigned int DEFAULT_TIMEOUT_MS = 30000;
    constexpr unsigned int VERY_LONG_TIMEOUT_MS = 120000;
    constexpr unsigned int QUICK_TIMEOUT_MS = 10000;
    constexpr unsigned int NORMAL_TIMEOUT_MS = 30000;
    constexpr unsigned int SLOW_TIMEOUT_MS = 60000;
    constexpr unsigned int BULK_TIMEOUT_MS = 120000;
    constexpr unsigned int ANALYSIS_TIMEOUT_MS = 180000;

    // In-proc HTTP MCP settings
    constexpr const char* DEFAULT_HTTP_HOST = "127.0.0.1";
    constexpr unsigned short HTTP_PORT_MIN = 60000;
    constexpr unsigned short HTTP_PORT_MAX = 60999;
    constexpr unsigned short DEFAULT_HTTP_PORT = 0;  // 0 = scan from HTTP_PORT_MIN
    constexpr const char* DEFAULT_HTTP_PATH = "/mcp";
}
