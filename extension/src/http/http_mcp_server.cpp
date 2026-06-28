#include "pch.h"

#include "http/http_mcp_server.h"

#include "command/command_utilities.h"
#include "utils/constants.h"
#include "utils/logger.h"
#include <Windows.h>
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <sstream>
#include <vector>

// Winsock
#include <winsock2.h>
#include <ws2tcpip.h>

#pragma comment(lib, "Ws2_32.lib")

static std::string ToLower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return (char)std::tolower(c); });
    return s;
}

static std::string Trim(std::string s) {
    auto notSpace = [](unsigned char c) { return !std::isspace(c); };
    s.erase(s.begin(), std::find_if(s.begin(), s.end(), notSpace));
    s.erase(std::find_if(s.rbegin(), s.rend(), notSpace).base(), s.end());
    return s;
}

// WinDbg output may contain non-UTF-8 bytes; nlohmann::json strict mode throws on dump and can crash the HTTP thread
static std::string SanitizeUtf8(std::string s) {
    std::string out;
    out.reserve(s.size());
    const unsigned char* b = reinterpret_cast<const unsigned char*>(s.data());
    size_t i = 0;
    const size_t n = s.size();
    while (i < n) {
        const unsigned char c = b[i];
        if (c <= 0x7F) {
            out.push_back(static_cast<char>(c));
            ++i;
        } else if ((c & 0xE0) == 0xC0 && i + 1 < n && (b[i + 1] & 0xC0) == 0x80) {
            out.push_back(static_cast<char>(b[i]));
            out.push_back(static_cast<char>(b[i + 1]));
            i += 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < n &&
                   (b[i + 1] & 0xC0) == 0x80 && (b[i + 2] & 0xC0) == 0x80) {
            out.push_back(static_cast<char>(b[i]));
            out.push_back(static_cast<char>(b[i + 1]));
            out.push_back(static_cast<char>(b[i + 2]));
            i += 3;
        } else if ((c & 0xF8) == 0xF0 && i + 3 < n &&
                   (b[i + 1] & 0xC0) == 0x80 && (b[i + 2] & 0xC0) == 0x80 && (b[i + 3] & 0xC0) == 0x80) {
            out.push_back(static_cast<char>(b[i]));
            out.push_back(static_cast<char>(b[i + 1]));
            out.push_back(static_cast<char>(b[i + 2]));
            out.push_back(static_cast<char>(b[i + 3]));
            i += 4;
        } else {
            out.push_back('?');
            ++i;
        }
    }
    return out;
}

static std::string SafeJsonDump(const json& j) {
    try {
        return j.dump(-1, ' ', false, json::error_handler_t::replace);
    } catch (const std::exception& e) {
        MCP_LOG_ERROR(std::string("SafeJsonDump failed: ") + e.what());
        return R"({"jsonrpc":"2.0","id":null,"error":{"code":-32603,"message":"Response serialization failed"}})";
    } catch (...) {
        MCP_LOG_ERROR("SafeJsonDump failed: unknown error");
        return R"({"jsonrpc":"2.0","id":null,"error":{"code":-32603,"message":"Response serialization failed"}})";
    }
}

static bool IsKernelSession() {
    try {
        std::string ver = CommandUtilities::ExecuteWinDbgCommand("version", Constants::QUICK_TIMEOUT_MS);
        std::string verLow = ToLower(ver);
        if (verLow.find("kernel version") != std::string::npos ||
            verLow.find("kernel bitmap dump") != std::string::npos ||
            verLow.find("kernel memory dump") != std::string::npos) {
            return true;
        }

        std::string out = CommandUtilities::ExecuteWinDbgCommand(".effmach", Constants::QUICK_TIMEOUT_MS);
        std::string low = ToLower(out);
        if (low.find("_kernel") != std::string::npos || low.find("kernel mode") != std::string::npos) {
            return true;
        }
        if (low.find("user") != std::string::npos || low.find("x64") != std::string::npos || low.find("x86") != std::string::npos) {
            return false;
        }
    } catch (...) {
        // ignore
    }
    return false;
}

HttpMcpServer::HttpMcpServer() {
    RegisterDefaultHandlers();
}

HttpMcpServer::~HttpMcpServer() {
    Stop();
}

bool HttpMcpServer::Start(const std::string& host, uint16_t port, const std::string& path) {
    if (m_running.load()) {
        return m_port != 0;
    }

    m_host = host.empty() ? "127.0.0.1" : host;
    m_path = path.empty() ? "/mcp" : path;
    if (m_path[0] != '/') {
        m_path = "/" + m_path;
    }

    // port==0: scan from HTTP_PORT_MIN for a free port (multi WinDbg instance support)
    // port!=0: bind only the requested port
    if (port == 0) {
        m_portStart = Constants::HTTP_PORT_MIN;
        m_portEnd = Constants::HTTP_PORT_MAX;
    } else {
        m_portStart = port;
        m_portEnd = port;
    }
    m_port = 0;

    auto bindPromise = std::make_shared<std::promise<bool>>();
    auto bindFuture = bindPromise->get_future();
    m_bindPromise = bindPromise;

    m_stopping.store(false);
    m_running.store(true);
    m_thread = std::thread(&HttpMcpServer::ServerThreadMain, this);

    if (bindFuture.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
        MCP_LOG_ERROR("HTTP MCP server bind timed out");
        Stop();
        return false;
    }
    const bool ok = bindFuture.get();
    if (!ok) {
        MCP_LOG_ERROR(std::string("HTTP MCP server bind failed in range ")
            + std::to_string(m_portStart) + "-" + std::to_string(m_portEnd));
        Stop();
        return false;
    }
    MCP_LOG_INFO(std::string("HTTP MCP listening on port ") + std::to_string(m_port));
    return true;
}

void HttpMcpServer::Stop() {
    if (m_stopping.exchange(true)) {
        return;
    }
    m_running.store(false);

    // Break blocking accept() by closing listening socket
    SOCKET s = INVALID_SOCKET;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        s = (SOCKET)m_listenSock;
        m_listenSock = INVALID_SOCKET;
    }
    if (s != INVALID_SOCKET) {
        closesocket(s);
    }

    if (!m_thread.joinable()) {
        return;
    }
    // Cannot join from the server thread itself (can happen on DLL unload)
    if (m_thread.get_id() == std::this_thread::get_id()) {
        m_thread.detach();
        return;
    }
    try {
        m_thread.join();
    } catch (const std::system_error& e) {
        MCP_LOG_WARN(std::string("HTTP server thread join failed: ") + e.what());
        if (m_thread.joinable()) {
            m_thread.detach();
        }
    } catch (...) {
        MCP_LOG_WARN("HTTP server thread join failed: unknown error");
        if (m_thread.joinable()) {
            m_thread.detach();
        }
    }
}

bool HttpMcpServer::IsRunning() const {
    return m_running.load();
}

std::string HttpMcpServer::GetEndpoint() const {
    std::ostringstream oss;
    oss << "http://" << m_host << ":" << m_port << m_path;
    return oss.str();
}

uint16_t HttpMcpServer::GetPort() const {
    return m_port;
}

static void LogMcpCatalog(const json& toolsResult, const json& resourcesResult);

static json MakeEmptyInputSchema() {
    return json{
        {"type", "object"},
        {"properties", json::object()},
        {"additionalProperties", false}
    };
}

static void ValidateToolsListSchemas(const json& tools) {
    for (const auto& tool : tools) {
        const std::string name = tool.value("name", "?");
        const json schema = tool.value("inputSchema", json::object());
        if (!schema.contains("properties") || schema["properties"].is_null() || !schema["properties"].is_object()) {
            MCP_LOG_WARN("tools/list schema invalid: tool=" + name + " inputSchema.properties must be object");
        }
    }
}

void HttpMcpServer::RegisterDefaultHandlers() {
    // initialize
    m_handlers["initialize"] = [](const json& req) -> json {
        const json params = req.value("params", json::object());
        const json client = params.value("clientInfo", json::object());
        MCP_LOG_INFO(std::string("MCP initialize from client=")
            + client.value("name", "?") + " version=" + client.value("version", "?")
            + " protocol=" + params.value("protocolVersion", "?"));
        return {
            {"protocolVersion", "2024-11-05"},
            {"capabilities", {
                // listChanged=true: clients re-fetch tools/list after DLL hot reload
                {"tools", {{"listChanged", true}}},
                {"resources", {{"subscribe", false}, {"listChanged", true}}},
            }},
            {"serverInfo", {
                {"name", "windbg-inproc-mcp"},
                {"version", "1.0.0"}
            }}
        };
    };

    // ping: MCP keepalive (some clients call about every 5 minutes)
    m_handlers["ping"] = [](const json& req) -> json {
        (void)req;
        return json::object();
    };

    // notifications/initialized: post-handshake notification, no server-side logic
    m_handlers["notifications/initialized"] = [this](const json& req) -> json {
        (void)req;
        MCP_LOG_INFO("MCP session ready (notifications/initialized)");
        auto toolsIt = m_handlers.find("tools/list");
        auto resIt = m_handlers.find("resources/list");
        if (toolsIt != m_handlers.end() && resIt != m_handlers.end()) {
            try {
                const json emptyReq = json::object();
                LogMcpCatalog(toolsIt->second(emptyReq), resIt->second(emptyReq));
            } catch (const std::exception& e) {
                MCP_LOG_WARN(std::string("MCP catalog: enumerate failed: ") + e.what());
            } catch (...) {
                MCP_LOG_WARN("MCP catalog: enumerate failed (unknown error)");
            }
        }
        return json::object();
    };

    // tools/list
    m_handlers["tools/list"] = [](const json& req) -> json {
        (void)req;
        json tools = json::array();
        tools.push_back({
            {"name", "run_command"},
            {"description",
                "Execute a WinDbg command (timeout + classified errors). "
                "PERFORMANCE: avoid bare `!search` on full kernel/memory dumps (very slow, may timeout/block MCP). "
                "For locked pages / MDL leaks prefer: `!process <eprocess> 7`, `!poolfind <PoolTag>` (e.g. `!poolfind xoBV`), "
                "or scoped `!search -p <eprocess>` — not scanning all physical memory."},
            {"inputSchema", {
                {"type", "object"},
                {"properties", {
                    {"command", {
                        {"type", "string"},
                        {"description",
                            "WinDbg command. Avoid `!search <addr>` on full dumps; use `!poolfind`, "
                            "`!process <eprocess> 7`, or `!search -p <eprocess>` instead."}
                    }},
                    {"timeout_ms", {{"type", "integer"}, {"description", "Timeout in ms (default 30000; !search/!analyze use longer auto timeout)"}}}
                }},
                {"required", {"command"}}
            }}
        });
        tools.push_back({
            {"name", "run_sequence"},
            {"description",
                "Run multiple WinDbg commands sequentially. "
                "Do NOT put `!search` on full dumps in a sequence — one slow command blocks the rest and can hang MCP. "
                "Prefer targeted commands: `!process <eprocess> 7`, `!poolfind xoBV`, `!drvobj \\Driver\\...`. "
                "If a command times out, the sequence aborts when the debugger engine is still busy."},
            {"inputSchema", {
                {"type", "object"},
                {"properties", {
                    {"commands", {
                        {"type", "array"},
                        {"items", {{"type", "string"}}},
                        {"description",
                            "Ordered WinDbg commands. Avoid bare `!search` on full memory dumps; "
                            "use `!poolfind <tag>`, `!process <eprocess> 7`, or `!search -p <eprocess>`."}
                    }},
                    {"stop_on_error", {{"type", "boolean"}, {"description", "Stop sequence on first error (default false)"}}}
                }},
                {"required", {"commands"}}
            }}
        });
        tools.push_back({
            {"name", "breakpoint_and_continue"},
            {"description", "Set breakpoint and optionally continue execution"},
            {"inputSchema", {
                {"type", "object"},
                {"properties", {
                    {"breakpoint", {{"type", "string"}}},
                    {"continue_execution", {{"type", "boolean"}}},
                    {"clear_existing", {{"type", "boolean"}}}
                }},
                {"required", {"breakpoint"}}
            }}
        });
        tools.push_back({
            {"name", "break_debugger"},
            {"description",
                "Interrupt a running debug target (WinDbg `.break` / SetInterrupt). "
                "NOT for setting breakpoints - use breakpoint_and_continue for bp/bc/bl. "
                "Use when target is running after `g`, or when MCP reports engine busy after a timed-out command. "
                "Has little effect on crash-dump-only sessions."},
            {"inputSchema", MakeEmptyInputSchema()}
        });
        tools.push_back({
            {"name", "debug_session"},
            {"description", "Debug session status (minimal: version/session id/last execution time)"},
            {"inputSchema", {
                {"type", "object"},
                {"properties", {{"action", {{"type", "string"}}}}},
                {"required", {"action"}}
            }}
        });
        tools.push_back({
            {"name", "troubleshoot"},
            {"description",
                "Basic troubleshooting (symbols/connection/analyze/exception). "
                "action=analyze runs `!analyze -v` (slow on large dumps). "
                "For bugcheck 0x76 locked pages, follow up with `!process <eprocess> 7` and `!poolfind <tag>` — not bare `!search` on full dump."},
            {"inputSchema", {
                {"type", "object"},
                {"properties", {{"action", {{"type", "string"}}}}},
                {"required", {"action"}}
            }}
        });
        tools.push_back({
            {"name", "analyze_process"},
            {"description", "Analyze processes (list/info/switch)"},
            {"inputSchema", {
                {"type", "object"},
                {"properties", {
                    {"action", {{"type", "string"}}},
                    {"address", {{"type", "string"}}}
                }},
                {"required", {"action"}}
            }}
        });
        tools.push_back({
            {"name", "analyze_thread"},
            {"description", "Analyze threads (list/info/stack)"},
            {"inputSchema", {
                {"type", "object"},
                {"properties", {
                    {"action", {{"type", "string"}}},
                    {"address", {{"type", "string"}}},
                    {"count", {{"type", "integer"}}}
                }},
                {"required", {"action"}}
            }}
        });
        tools.push_back({
            {"name", "analyze_memory"},
            {"description", "Analyze memory (display/type/pte/regions)"},
            {"inputSchema", {
                {"type", "object"},
                {"properties", {
                    {"action", {{"type", "string"}}},
                    {"address", {{"type", "string"}}},
                    {"type_name", {{"type", "string"}}},
                    {"length", {{"type", "integer"}}}
                }},
                {"required", {"action"}}
            }}
        });
        tools.push_back({
            {"name", "analyze_kernel"},
            {"description", "Analyze kernel (modules/handles/idt/object/interrupts)"},
            {"inputSchema", {
                {"type", "object"},
                {"properties", {
                    {"action", {{"type", "string"}}},
                    {"address", {{"type", "string"}}}
                }},
                {"required", {"action"}}
            }}
        });

        ValidateToolsListSchemas(tools);
        return { {"tools", tools} };
    };

    // tools/call
    m_handlers["tools/call"] = [this](const json& req) -> json {
        const json params = req.value("params", json::object());
        const std::string name = params.value("name", "");
        const json args = params.value("arguments", json::object());

        auto makeText = [](const std::string& s) -> json {
            return json::array({ {{"type", "text"}, {"text", SanitizeUtf8(s)}} });
        };

        if (name == "run_command") {
            std::string cmd = args.value("command", "");
            unsigned int timeout = args.value("timeout_ms", (unsigned int)Constants::DEFAULT_TIMEOUT_MS);
            if (cmd.empty()) {
                return { {"content", makeText("Invalid arguments: command is required")} };
            }
            try {
                std::string out = CommandUtilities::ExecuteWinDbgCommand(cmd, timeout);
                if (out.empty()) out = "Command succeeded (no output)";
                return { {"content", makeText(out)} };
            }
            catch (const std::exception& e) {
                return { {"content", makeText(std::string("Command failed: ") + e.what())} };
            }
        }

        if (name == "run_sequence") {
            auto commands = args.value("commands", json::array());
            bool stopOnError = args.value("stop_on_error", false);
            if (!commands.is_array() || commands.empty()) {
                return { {"content", makeText("Invalid arguments: commands is required")} };
            }

            std::ostringstream oss;
            int ok = 0, fail = 0;
            for (auto& c : commands) {
                std::string cmd = c.get<std::string>();
                cmd = Trim(cmd);
                if (cmd.empty()) continue;
                oss << ">> " << cmd << "\n";
                try {
                    unsigned int timeoutMs = CommandUtilities::GetTimeoutForCommand(cmd);
                    std::string out = CommandUtilities::ExecuteWinDbgCommand(cmd, timeoutMs);
                    ok++;
                    if (!out.empty()) oss << out << "\n";
                }
                catch (const std::exception& e) {
                    fail++;
                    const std::string err = e.what();
                    oss << "ERROR: " << err << "\n";
                    // If the engine is busy, continuing the sequence would hang — abort
                    if (err.find("engine busy") != std::string::npos ||
                        err.find("could not be interrupted") != std::string::npos) {
                        oss << "Aborting sequence: debugger engine still busy.\n";
                        break;
                    }
                    if (stopOnError) break;
                }
                oss << "\n";
            }
            oss << "Summary: ok=" << ok << " fail=" << fail << "\n";
            return { {"content", makeText(oss.str())} };
        }

        if (name == "breakpoint_and_continue") {
            std::string bp = args.value("breakpoint", "");
            bool cont = args.value("continue_execution", true);
            bool clear = args.value("clear_existing", false);
            if (bp.empty()) {
                return { {"content", makeText("Invalid arguments: breakpoint is required")} };
            }
            std::ostringstream oss;
            try {
                if (clear) {
                    CommandUtilities::ExecuteWinDbgCommand("bc *", Constants::DEFAULT_TIMEOUT_MS);
                    oss << "Cleared all breakpoints.\n";
                }
                CommandUtilities::ExecuteWinDbgCommand(std::string("bp ") + bp, Constants::DEFAULT_TIMEOUT_MS);
                oss << "Breakpoint set: " << bp << "\n";
                oss << CommandUtilities::ExecuteWinDbgCommand("bl", Constants::DEFAULT_TIMEOUT_MS) << "\n";
                if (cont) {
                    CommandUtilities::ExecuteWinDbgCommand("g", Constants::DEFAULT_TIMEOUT_MS);
                    oss << "Continued execution (g).\n";
                }
                return { {"content", makeText(oss.str())} };
            }
            catch (const std::exception& e) {
                return { {"content", makeText(std::string("Breakpoint/continue failed: ") + e.what())} };
            }
        }

        if (name == "break_debugger") {
            MCP_LOG_INFO("break_debugger tool: invoke");
            try {
                std::string out = CommandUtilities::BreakDebugger();
                MCP_LOG_INFO("break_debugger tool: done");
                return { {"content", makeText(out)} };
            }
            catch (const std::exception& e) {
                MCP_LOG_ERROR(std::string("break_debugger tool failed: ") + e.what());
                return { {"content", makeText(std::string("break_debugger failed: ") + e.what())} };
            }
        }

        if (name == "debug_session") {
            std::string action = args.value("action", "status");
            if (action != "status") {
                return { {"content", makeText("Only action='status' is supported")} };
            }
            std::ostringstream oss;
            const bool isKernel = IsKernelSession();
            oss << "Mode: " << (isKernel ? "kernel" : "user") << "\n";
            oss << "Endpoint: " << GetEndpoint() << "\n";
            oss << "Port: " << m_port << " (auto from " << Constants::HTTP_PORT_MIN << " if multi-instance)\n";
            oss << "SessionId: " << CommandUtilities::GetSessionId() << "\n";
            oss << "LastExecutionTime(s): " << CommandUtilities::GetLastExecutionTime() << "\n";

            // Current process/thread context
            try {
                oss << "\nCurrent process (|.):\n";
                oss << CommandUtilities::ExecuteWinDbgCommand("|.", Constants::QUICK_TIMEOUT_MS) << "\n";
            } catch (...) {
                oss << "\nCurrent process (|.): <failed>\n";
            }
            try {
                oss << "\nCurrent thread (~.):\n";
                oss << CommandUtilities::ExecuteWinDbgCommand("~.", Constants::QUICK_TIMEOUT_MS) << "\n";
            } catch (...) {
                oss << "\nCurrent thread (~.): <failed>\n";
            }

            try {
                oss << "WinDbg: " << CommandUtilities::ExecuteWinDbgCommand("version", Constants::QUICK_TIMEOUT_MS) << "\n";
            }
            catch (...) {
                oss << "WinDbg: version failed (target may be disconnected)\n";
            }

            // Suggested next steps
            oss << "\nSuggested next commands:\n";
            if (isKernel) {
                oss << "- analyze_process(action='list')\n";
                oss << "- analyze_thread(action='list')\n";
                oss << "- analyze_kernel(action='modules')\n";
            } else {
                oss << "- analyze_process(action='list')  # use | in user-mode\n";
                oss << "- analyze_thread(action='list')   # use ~ in user-mode\n";
                oss << "- analyze_thread(action='stack', address='0', count=20)\n";
                oss << "- analyze_memory(action='regions')  # uses !address\n";
            }
            return { {"content", makeText(oss.str())} };
        }

        if (name == "troubleshoot") {
            std::string action = args.value("action", "");
            action = ToLower(Trim(action));
            try {
                if (action == "symbols") {
                    std::ostringstream oss;
                    oss << CommandUtilities::ExecuteWinDbgCommand(".sympath", Constants::SLOW_TIMEOUT_MS) << "\n";
                    oss << CommandUtilities::ExecuteWinDbgCommand(".reload", Constants::VERY_LONG_TIMEOUT_MS) << "\n";
                    return { {"content", makeText(oss.str())} };
                }
                if (action == "connection") {
                    std::string out = CommandUtilities::ExecuteWinDbgCommand("version", Constants::QUICK_TIMEOUT_MS);
                    return { {"content", makeText(std::string("Connection OK.\n") + out)} };
                }
                if (action == "analyze" || action == "exception") {
                    std::string out = CommandUtilities::ExecuteWinDbgCommand("!analyze -v", Constants::ANALYSIS_TIMEOUT_MS);
                    return { {"content", makeText(out)} };
                }
                return { {"content", makeText("Unknown action. Use: symbols/connection/analyze/exception")} };
            }
            catch (const std::exception& e) {
                return { {"content", makeText(std::string("troubleshoot failed: ") + e.what())} };
            }
        }

        // analyze_process
        if (name == "analyze_process") {
            std::string action = ToLower(Trim(args.value("action", "")));
            std::string address = Trim(args.value("address", ""));
            try {
                if (action == "list") {
                    std::string out;
                    if (IsKernelSession()) {
                        out = CommandUtilities::ExecuteWinDbgCommand("!process 0 0", Constants::ANALYSIS_TIMEOUT_MS);
                    } else {
                        // user-mode: use process list command
                        out = CommandUtilities::ExecuteWinDbgCommand("|", Constants::SLOW_TIMEOUT_MS);
                    }
                    return { {"content", makeText(out)} };
                }
                if (action == "info") {
                    if (address.empty()) return { {"content", makeText("Invalid arguments: address is required for action=info")} };
                    std::string out;
                    if (IsKernelSession()) {
                        std::string cmd = "!process " + address + " 7";
                        out = CommandUtilities::ExecuteWinDbgCommand(cmd, Constants::ANALYSIS_TIMEOUT_MS);
                    } else {
                        // user-mode: support either | index or pid
                        // 1) Try parse as integer -> treat as | index first
                        std::string idx = address;
                        bool isNumber = !idx.empty() && std::all_of(idx.begin(), idx.end(), [](char c) { return c >= '0' && c <= '9'; });

                        auto switchByIndex = [&](const std::string& i) -> std::string {
                            std::string cmd = "|" + i + "s";
                            return CommandUtilities::ExecuteWinDbgCommand(cmd, Constants::SLOW_TIMEOUT_MS);
                        };

                        auto findIndexByPid = [&](unsigned long pid) -> std::string {
                            // Parse `|` output lines: ".  0\tid: 2b2c\tattach\tname: ..."
                            std::string plist = CommandUtilities::ExecuteWinDbgCommand("|", Constants::SLOW_TIMEOUT_MS);
                            std::istringstream iss(plist);
                            std::string line;
                            while (std::getline(iss, line)) {
                                std::string low = ToLower(line);
                                auto idPos = low.find("id:");
                                if (idPos == std::string::npos) continue;
                                // extract index (after dot) and pid hex
                                // index is usually after "."
                                std::string indexStr;
                                {
                                    size_t dot = low.find('.');
                                    if (dot != std::string::npos) {
                                        size_t start = dot + 1;
                                        while (start < low.size() && std::isspace((unsigned char)low[start])) start++;
                                        size_t end = start;
                                        while (end < low.size() && std::isdigit((unsigned char)low[end])) end++;
                                        indexStr = low.substr(start, end - start);
                                    }
                                }
                                size_t pidStart = idPos + 3;
                                while (pidStart < low.size() && std::isspace((unsigned char)low[pidStart])) pidStart++;
                                size_t pidEnd = pidStart;
                                while (pidEnd < low.size() && std::isxdigit((unsigned char)low[pidEnd])) pidEnd++;
                                std::string pidHex = low.substr(pidStart, pidEnd - pidStart);
                                if (pidHex.empty() || indexStr.empty()) continue;
                                unsigned long linePid = std::strtoul(pidHex.c_str(), nullptr, 16);
                                if (linePid == pid) return indexStr;
                            }
                            return "";
                        };

                        std::string switchOut;
                        if (isNumber) {
                            switchOut = switchByIndex(idx);
                        } else {
                            // allow hex like 0x2b2c or plain hex 2b2c
                            std::string s = ToLower(idx);
                            if (s.rfind("0x", 0) == 0) s = s.substr(2);
                            unsigned long pid = std::strtoul(s.c_str(), nullptr, 16);
                            std::string foundIdx = findIndexByPid(pid);
                            if (foundIdx.empty()) {
                                return { {"content", makeText("analyze_process(info): pid not found in `|` output. Provide | index (e.g. '0') or pid hex (e.g. '0x2b2c').")} };
                            }
                            switchOut = switchByIndex(foundIdx);
                            idx = foundIdx;
                        }

                        out = "Switched process using |" + idx + "s:\n" + switchOut;
                        try {
                            out += "\n\n!peb:\n";
                            out += CommandUtilities::ExecuteWinDbgCommand("!peb", Constants::SLOW_TIMEOUT_MS);
                        } catch (...) {
                            out += "\n\nNote: !peb failed (symbols or context not ready).";
                        }

                        try {
                            out += "\n\nModules (lm):\n";
                            out += CommandUtilities::ExecuteWinDbgCommand("lm", Constants::SLOW_TIMEOUT_MS);
                        } catch (...) {
                            out += "\n\nNote: lm failed.";
                        }
                    }
                    return { {"content", makeText(out)} };
                }
                if (action == "switch") {
                    if (address.empty()) return { {"content", makeText("Invalid arguments: address is required for action=switch")} };
                    std::string cmd = ".process /i " + address;
                    std::string out = CommandUtilities::ExecuteWinDbgCommand(cmd, Constants::SLOW_TIMEOUT_MS);
                    return { {"content", makeText(out + "\nNote: run 'g' to let the target execute and finalize context switch.") } };
                }
                return { {"content", makeText("Unknown action. Use: list/info/switch")} };
            } catch (const std::exception& e) {
                return { {"content", makeText(std::string("analyze_process failed: ") + e.what())} };
            }
        }

        // analyze_thread
        if (name == "analyze_thread") {
            std::string action = ToLower(Trim(args.value("action", "")));
            std::string address = Trim(args.value("address", ""));
            int count = args.value("count", 20);
            if (count <= 0) count = 20;
            if (count > 200) count = 200;
            try {
                if (action == "list") {
                    std::string out;
                    if (IsKernelSession()) {
                        out = CommandUtilities::ExecuteWinDbgCommand("!thread", Constants::ANALYSIS_TIMEOUT_MS);
                    } else {
                        // user-mode: list threads with '~'
                        out = CommandUtilities::ExecuteWinDbgCommand("~", Constants::SLOW_TIMEOUT_MS);
                    }
                    return { {"content", makeText(out)} };
                }
                if (action == "info") {
                    if (address.empty()) return { {"content", makeText("Invalid arguments: address is required for action=info")} };
                    std::string out;
                    if (IsKernelSession()) {
                        std::string cmd = "!thread " + address;
                        out = CommandUtilities::ExecuteWinDbgCommand(cmd, Constants::ANALYSIS_TIMEOUT_MS);
                    } else {
                        // user-mode: switch to thread index then show registers/stack short
                        std::string sw = "~" + address + "s";
                        CommandUtilities::ExecuteWinDbgCommand(sw, Constants::SLOW_TIMEOUT_MS);
                        out = CommandUtilities::ExecuteWinDbgCommand("r", Constants::QUICK_TIMEOUT_MS);
                        out += "\n\nk:\n";
                        out += CommandUtilities::ExecuteWinDbgCommand("k 10", Constants::SLOW_TIMEOUT_MS);
                    }
                    return { {"content", makeText(out)} };
                }
                if (action == "stack") {
                    if (!address.empty()) {
                        // address accepts thread index or thread address
                        std::string sw = "~" + address + "s";
                        CommandUtilities::ExecuteWinDbgCommand(sw, Constants::SLOW_TIMEOUT_MS);
                    }
                    std::string cmd = "k " + std::to_string(count);
                    std::string out = CommandUtilities::ExecuteWinDbgCommand(cmd, Constants::SLOW_TIMEOUT_MS);
                    return { {"content", makeText(out)} };
                }
                return { {"content", makeText("Unknown action. Use: list/info/stack")} };
            } catch (const std::exception& e) {
                return { {"content", makeText(std::string("analyze_thread failed: ") + e.what())} };
            }
        }

        // analyze_memory
        if (name == "analyze_memory") {
            std::string action = ToLower(Trim(args.value("action", "")));
            std::string address = Trim(args.value("address", ""));
            std::string typeName = Trim(args.value("type_name", ""));
            int length = args.value("length", 32);
            if (length <= 0) length = 32;
            if (length > 4096) length = 4096;
            try {
                if (action == "display") {
                    if (address.empty()) return { {"content", makeText("Invalid arguments: address is required for action=display")} };
                    std::string cmd = "dd " + address + " l" + std::to_string(length);
                    std::string out = CommandUtilities::ExecuteWinDbgCommand(cmd, Constants::SLOW_TIMEOUT_MS);
                    return { {"content", makeText(out)} };
                }
                if (action == "type") {
                    if (address.empty() || typeName.empty()) return { {"content", makeText("Invalid arguments: address and type_name are required for action=type")} };
                    std::string cmd = "dt " + typeName + " " + address;
                    std::string out = CommandUtilities::ExecuteWinDbgCommand(cmd, Constants::ANALYSIS_TIMEOUT_MS);
                    return { {"content", makeText(out)} };
                }
                if (action == "pte") {
                    if (address.empty()) return { {"content", makeText("Invalid arguments: address is required for action=pte")} };
                    if (!IsKernelSession()) {
                        return { {"content", makeText("pte is kernel-only. Use action=regions (user-mode uses !address).")} };
                    }
                    std::string cmd = "!pte " + address;
                    std::string out = CommandUtilities::ExecuteWinDbgCommand(cmd, Constants::ANALYSIS_TIMEOUT_MS);
                    return { {"content", makeText(out)} };
                }
                if (action == "regions") {
                    std::string out;
                    if (IsKernelSession()) {
                        out = CommandUtilities::ExecuteWinDbgCommand("!vm", Constants::ANALYSIS_TIMEOUT_MS);
                    } else {
                        out = CommandUtilities::ExecuteWinDbgCommand("!address", Constants::ANALYSIS_TIMEOUT_MS);
                    }
                    return { {"content", makeText(out)} };
                }
                return { {"content", makeText("Unknown action. Use: display/type/pte/regions")} };
            } catch (const std::exception& e) {
                return { {"content", makeText(std::string("analyze_memory failed: ") + e.what())} };
            }
        }

        // analyze_kernel
        if (name == "analyze_kernel") {
            std::string action = ToLower(Trim(args.value("action", "")));
            std::string address = Trim(args.value("address", ""));
            try {
                if (action == "modules") {
                    std::string out = CommandUtilities::ExecuteWinDbgCommand("lm", Constants::BULK_TIMEOUT_MS);
                    return { {"content", makeText(out)} };
                }
                if (action == "handles") {
                    std::string out = CommandUtilities::ExecuteWinDbgCommand("!handle", Constants::BULK_TIMEOUT_MS);
                    return { {"content", makeText(out)} };
                }
                if (action == "idt") {
                    std::string out = CommandUtilities::ExecuteWinDbgCommand("!idt", Constants::BULK_TIMEOUT_MS);
                    return { {"content", makeText(out)} };
                }
                if (action == "object") {
                    if (address.empty()) return { {"content", makeText("Invalid arguments: address is required for action=object")} };
                    std::string cmd = "!object " + address;
                    std::string out = CommandUtilities::ExecuteWinDbgCommand(cmd, Constants::ANALYSIS_TIMEOUT_MS);
                    return { {"content", makeText(out)} };
                }
                if (action == "interrupts") {
                    if (!address.empty()) {
                        std::string cmd = "!pic " + address;
                        std::string out = CommandUtilities::ExecuteWinDbgCommand(cmd, Constants::ANALYSIS_TIMEOUT_MS);
                        return { {"content", makeText(out)} };
                    }
                    std::string out = CommandUtilities::ExecuteWinDbgCommand("!irql", Constants::SLOW_TIMEOUT_MS);
                    return { {"content", makeText(out)} };
                }
                return { {"content", makeText("Unknown action. Use: modules/handles/idt/object/interrupts")} };
            } catch (const std::exception& e) {
                return { {"content", makeText(std::string("analyze_kernel failed: ") + e.what())} };
            }
        }

        return { {"content", makeText("Unknown tool: " + name)} };
    };

    // resources/list
    m_handlers["resources/list"] = [](const json& req) -> json {
        (void)req;
        json resources = json::array();
        resources.push_back({ {"uri", "windbg://guide"}, {"name", "WinDbgGuide"}, {"mimeType", "text/markdown"} });
        return { {"resources", resources} };
    };

    // resources/subscribe: Cursor may subscribe; static docs only — return success, no push
    m_handlers["resources/subscribe"] = [](const json& req) -> json {
        (void)req;
        return json::object();
    };

    // resources/unsubscribe: pairs with subscribe; stateless no-op
    m_handlers["resources/unsubscribe"] = [](const json& req) -> json {
        (void)req;
        return json::object();
    };

    // resources/read
    m_handlers["resources/read"] = [](const json& req) -> json {
        const json params = req.value("params", json::object());
        const std::string uri = params.value("uri", "");

        auto make = [](const std::string& u, const std::string& txt) -> json {
            return json{
                {"contents", json::array({
                    {
                        {"uri", u},
                        {"mimeType", "text/markdown"},
                        {"text", txt}
                    }
                })}
            };
        };

        if (uri == "windbg://guide") {
            return make(uri,
                "## WinDbg In-Proc MCP Guide\n\n"
                "- Use `run_command` / `run_sequence` for WinDbg commands; use analyze_* tools for structured inspection.\n\n"
                "### Performance / slow commands\n\n"
                "- **`!search` on a full kernel or memory dump** scans physical memory and can take **minutes**, "
                "timeout, or block MCP. **Do not** use bare `!search <eprocess>` in `run_sequence` on full dumps.\n"
                "- **Prefer narrower commands** for locked pages / MDL / pool tag work:\n"
                "  - `!process <eprocess> 7` — process details (Vad Locked count, etc.)\n"
                "  - `!poolfind <PoolTag>` — e.g. `!poolfind xoBV` for VBox-related tags\n"
                "  - `!search -p <eprocess>` — search scoped to one process (still slower than poolfind)\n"
                "  - `!drvobj \\Driver\\<name>` — driver dispatch table\n"
                "- If MCP stops responding after a heavy command, call **break_debugger** or run **`.break`** in WinDbg, then reconnect MCP.\n"
                "- **break_debugger** = interrupt running target; **breakpoint_and_continue** = set bp + optional g.\n"
            );
        }

        return make(uri, "## Unknown resource\n\nURI not recognized.\n");
    };
}

static std::string FormatJsonCompact(const json& j) {
    return McpLog::Truncate(j.dump());
}

static std::string JoinMcpItemField(const json& arr, const char* key) {
    std::ostringstream oss;
    bool first = true;
    for (const auto& item : arr) {
        if (!item.contains(key) || !item[key].is_string()) continue;
        if (!first) oss << ", ";
        first = false;
        oss << item[key].get<std::string>();
    }
    return oss.str();
}

static void LogMcpCatalog(const json& toolsResult, const json& resourcesResult) {
    const json& tools = toolsResult.value("tools", json::array());
    const json& resources = resourcesResult.value("resources", json::array());
    MCP_LOG_INFO(std::string("MCP catalog tools count=") + std::to_string(tools.size())
        + " [" + JoinMcpItemField(tools, "name") + "]");
    MCP_LOG_INFO(std::string("MCP catalog resources count=") + std::to_string(resources.size())
        + " [" + JoinMcpItemField(resources, "uri") + "]");
}

static std::string ExtractTextFromResult(const json& result) {
    std::ostringstream oss;
    if (result.contains("content") && result["content"].is_array()) {
        for (const auto& item : result["content"]) {
            if (item.contains("text") && item["text"].is_string()) {
                oss << item["text"].get<std::string>();
                if (!oss.str().empty() && oss.str().back() != '\n') oss << '\n';
            }
        }
    }
    if (result.contains("contents") && result["contents"].is_array()) {
        for (const auto& item : result["contents"]) {
            if (item.contains("text") && item["text"].is_string()) {
                oss << item["text"].get<std::string>();
                if (!oss.str().empty() && oss.str().back() != '\n') oss << '\n';
            }
        }
    }
    const std::string text = oss.str();
    if (!text.empty()) return McpLog::Truncate(text);
    return FormatJsonCompact(result);
}

static std::string SummarizeMcpResponse(const std::string& method, const json& response) {
    if (response.contains("error") && response["error"].is_object()) {
        const auto& err = response["error"];
        return std::string("ERROR code=") + std::to_string(err.value("code", 0))
            + " message=" + err.value("message", "");
    }
    if (!response.contains("result")) {
        return "(no result)";
    }
    const json& result = response["result"];
    if (method == "tools/call" || method == "resources/read") {
        return ExtractTextFromResult(result);
    }
    if (method == "tools/list") {
        const auto& tools = result.value("tools", json::array());
        return std::string("tools count=") + std::to_string(tools.size())
            + " [" + JoinMcpItemField(tools, "name") + "]";
    }
    if (method == "resources/list") {
        const auto& resources = result.value("resources", json::array());
        return std::string("resources count=") + std::to_string(resources.size())
            + " [" + JoinMcpItemField(resources, "uri") + "]";
    }
    if (method == "initialize") {
        return "server=" + result.value("serverInfo", json::object()).value("name", "")
            + " protocol=" + result.value("protocolVersion", "");
    }
    if (method == "ping" || method == "notifications/initialized") {
        return "ok";
    }
    if (method == "resources/subscribe" || method == "resources/unsubscribe") {
        return "ok (no-op, static resources)";
    }
    return FormatJsonCompact(result);
}

static void LogMcpRequest(const json& request) {
    const std::string method = request.value("method", "");
    std::ostringstream oss;
    oss << "MCP >>> method=" << method;
    if (request.contains("id") && !request["id"].is_null()) {
        oss << " id=" << request["id"].dump();
    }
    if (request.contains("params") && request["params"].is_object()) {
        const json& params = request["params"];
        if (method == "tools/call") {
            oss << " tool=" << params.value("name", "");
            oss << " arguments=" << FormatJsonCompact(params.value("arguments", json::object()));
        } else if (method == "resources/read") {
            oss << " uri=" << params.value("uri", "");
        } else {
            oss << " params=" << FormatJsonCompact(params);
        }
    }
    MCP_LOG_INFO(oss.str());
}

static void LogMcpResponse(const std::string& method, const json& response) {
    const std::string summary = SummarizeMcpResponse(method, response);
    if (method == "tools/call" || method == "resources/read") {
        McpLog::WriteBlock("INFO", "MCP <<< " + method + " result:", summary);
    } else {
        MCP_LOG_INFO(std::string("MCP <<< ") + method + " -> " + summary);
    }
}

json HttpMcpServer::DispatchMcp(const json& request) {
    const std::string method = request.value("method", "");
    const json id = request.contains("id") ? request["id"] : json(nullptr);

    LogMcpRequest(request);

    auto it = m_handlers.find(method);
    if (it == m_handlers.end()) {
        json response = {
            {"jsonrpc", "2.0"},
            {"id", id},
            {"error", {{"code", -32601}, {"message", "Method not found: " + method}}}
        };
        LogMcpResponse(method, response);
        return response;
    }

    try {
        json result = it->second(request);
        json response = {
            {"jsonrpc", "2.0"},
            {"id", id},
            {"result", result}
        };
        LogMcpResponse(method, response);
        return response;
    }
    catch (const std::exception& e) {
        json response = {
            {"jsonrpc", "2.0"},
            {"id", id},
            {"error", {{"code", -32000}, {"message", std::string("Internal error: ") + e.what()}}}
        };
        LogMcpResponse(method, response);
        return response;
    }
}

bool HttpMcpServer::TryParseHttpRequest(const std::string& raw, std::string& method, std::string& path, std::string& body) {
    // very small parser: request line + headers + body (Content-Length)
    const std::string sep = "\r\n\r\n";
    size_t headerEnd = raw.find(sep);
    if (headerEnd == std::string::npos) return false;

    std::string header = raw.substr(0, headerEnd);
    body = raw.substr(headerEnd + sep.size());

    std::istringstream iss(header);
    std::string line;
    if (!std::getline(iss, line)) return false;
    if (!line.empty() && line.back() == '\r') line.pop_back();

    std::istringstream rl(line);
    std::string httpver;
    rl >> method >> path >> httpver;
    method = ToLower(method);
    if (method.empty() || path.empty()) return false;

    // If Content-Length exists, ensure we have full body
    size_t contentLen = 0;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        auto pos = line.find(':');
        if (pos == std::string::npos) continue;
        std::string key = ToLower(Trim(line.substr(0, pos)));
        std::string val = Trim(line.substr(pos + 1));
        if (key == "content-length") {
            contentLen = (size_t)std::stoul(val);
        }
    }
    if (contentLen > 0 && body.size() < contentLen) return false;
    if (contentLen > 0) body = body.substr(0, contentLen);
    return true;
}

std::string HttpMcpServer::BuildHttpResponse(int statusCode, const std::string& contentType, const std::string& body) {
    std::ostringstream oss;
    oss << "HTTP/1.1 " << statusCode << " " << (statusCode == 200 ? "OK" : "ERROR") << "\r\n";
    oss << "Content-Type: " << contentType << "\r\n";
    oss << "Content-Length: " << body.size() << "\r\n";
    oss << "Connection: close\r\n";
    oss << "\r\n";
    oss << body;
    return oss.str();
}

void HttpMcpServer::ServerThreadMain() {
    auto signalBind = [this](bool ok) {
        if (m_bindPromise) {
            try {
                m_bindPromise->set_value(ok);
            } catch (...) {
            }
            m_bindPromise.reset();
        }
    };

    WSADATA wsaData{};
    if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0) {
        dprintf("HttpMcpServer: WSAStartup failed\n");
        m_running.store(false);
        signalBind(false);
        return;
    }

    SOCKET listenSock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listenSock == INVALID_SOCKET) {
        dprintf("HttpMcpServer: socket() failed\n");
        WSACleanup();
        m_running.store(false);
        signalBind(false);
        return;
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    inet_pton(AF_INET, m_host.c_str(), &addr.sin_addr);

    int opt = 1;
    setsockopt(listenSock, SOL_SOCKET, SO_REUSEADDR, (const char*)&opt, sizeof(opt));

    uint16_t boundPort = 0;
    for (uint16_t p = m_portStart; p <= m_portEnd; ++p) {
        addr.sin_port = htons(p);
        if (bind(listenSock, (sockaddr*)&addr, sizeof(addr)) != SOCKET_ERROR) {
            boundPort = p;
            break;
        }
    }

    if (boundPort == 0) {
        dprintf("HttpMcpServer: bind failed (ports %u-%u)\n",
            (unsigned)m_portStart, (unsigned)m_portEnd);
        closesocket(listenSock);
        WSACleanup();
        m_running.store(false);
        signalBind(false);
        return;
    }

    m_port = boundPort;

    if (listen(listenSock, 16) == SOCKET_ERROR) {
        dprintf("HttpMcpServer: listen failed (port %u)\n", (unsigned)m_port);
        closesocket(listenSock);
        WSACleanup();
        m_running.store(false);
        m_port = 0;
        signalBind(false);
        return;
    }

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_listenSock = (SOCKET)listenSock;
    }

    dprintf("HttpMcpServer: listening on %s\n", GetEndpoint().c_str());
    signalBind(true);

    while (m_running.load()) {
        SOCKET client = INVALID_SOCKET;
        try {
        client = accept(listenSock, nullptr, nullptr);
        if (client == INVALID_SOCKET) {
            if (!m_running.load()) break;
            continue;
        }

        std::string raw;
        raw.reserve(8192);
        char buf[4096];
        int r = 0;
        // read until headers+body complete (best-effort)
        while ((r = recv(client, buf, (int)sizeof(buf), 0)) > 0) {
            raw.append(buf, buf + r);
            // stop when we already have header end + enough body
            std::string method, path, body;
            if (TryParseHttpRequest(raw, method, path, body)) {
                break;
            }
            if (raw.size() > 2 * 1024 * 1024) { // hard cap 2MB
                break;
            }
        }

        std::string method, path, body;
        if (!TryParseHttpRequest(raw, method, path, body)) {
            std::string resp = BuildHttpResponse(400, "text/plain; charset=utf-8", "Bad Request");
            send(client, resp.c_str(), (int)resp.size(), 0);
            closesocket(client);
            continue;
        }

        if (path != m_path) {
            std::string resp = BuildHttpResponse(404, "text/plain; charset=utf-8", "Not Found");
            send(client, resp.c_str(), (int)resp.size(), 0);
            closesocket(client);
            continue;
        }

        if (method != "post") {
            std::string resp = BuildHttpResponse(405, "text/plain; charset=utf-8", "Method Not Allowed");
            send(client, resp.c_str(), (int)resp.size(), 0);
            closesocket(client);
            continue;
        }

        json response;
        try {
            json req = json::parse(body);
            MCP_LOG_INFO(std::string("HTTP POST ") + path + " body_bytes=" + std::to_string(body.size()));
            response = DispatchMcp(req);
        }
        catch (const std::exception& e) {
            MCP_LOG_ERROR(std::string("HTTP JSON parse error: ") + e.what());
            response = {
                {"jsonrpc", "2.0"},
                {"id", nullptr},
                {"error", {{"code", -32700}, {"message", std::string("Parse error: ") + e.what()}}}
            };
        }

        std::string out = SafeJsonDump(response);
        std::string resp = BuildHttpResponse(200, "application/json", out);
        send(client, resp.c_str(), (int)resp.size(), 0);
        closesocket(client);
        } catch (const std::exception& e) {
            MCP_LOG_ERROR(std::string("HTTP request handler error: ") + e.what());
            if (client != INVALID_SOCKET) {
                std::string resp = BuildHttpResponse(500, "text/plain; charset=utf-8", "Internal Server Error");
                send(client, resp.c_str(), (int)resp.size(), 0);
                closesocket(client);
            }
        } catch (...) {
            MCP_LOG_ERROR("HTTP request handler error: unknown exception");
            if (client != INVALID_SOCKET) {
                std::string resp = BuildHttpResponse(500, "text/plain; charset=utf-8", "Internal Server Error");
                send(client, resp.c_str(), (int)resp.size(), 0);
                closesocket(client);
            }
        }
    }

    closesocket(listenSock);
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_listenSock == (SOCKET)listenSock) {
            m_listenSock = INVALID_SOCKET;
        }
    }
    WSACleanup();
}

