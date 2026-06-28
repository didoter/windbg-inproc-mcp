#pragma once

#include <string>

/**
 * Optional file logging inside the DLL (unload busy / thread hang diagnostics).
 *
 * Usage:
 * - Call MCP_LOG_INFO / MCP_LOG_WARN / MCP_LOG_ERROR where needed
 * - Enable with compile macro MCP_FILE_LOG=1 (default off)
 *
 * Log file:
 * - Same directory as the loaded DLL: windbgInprocMcp.log (falls back to %TEMP%)
 * - Truncated on each DLL load (not appended across sessions)
 */

#ifndef MCP_FILE_LOG
#define MCP_FILE_LOG 0
#endif

namespace McpLog {
    void Init();
    void Shutdown();
    void Write(const char* level, const std::string& msg);
    /** Write a multi-line block (indented lines for params/results). */
    void WriteBlock(const char* level, const std::string& title, const std::string& body);
    /** Truncate long text so a single log line does not blow up the file. */
    std::string Truncate(const std::string& s, size_t maxLen = 8192);
}

#if MCP_FILE_LOG
#define MCP_LOG_INFO(msg)  McpLog::Write("INFO",  (msg))
#define MCP_LOG_WARN(msg)  McpLog::Write("WARN",  (msg))
#define MCP_LOG_ERROR(msg) McpLog::Write("ERROR", (msg))
#else
#define MCP_LOG_INFO(msg)  do {} while(0)
#define MCP_LOG_WARN(msg)  do {} while(0)
#define MCP_LOG_ERROR(msg) do {} while(0)
#endif
