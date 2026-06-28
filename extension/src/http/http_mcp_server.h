#pragma once

#include "../include/json.hpp"
#include <atomic>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>

using json = nlohmann::json;

// Forward-declare SOCKET without pulling winsock headers into all compile units
using SOCKET = uintptr_t;

/**
 * @brief In-process HTTP MCP server inside WinDbg.
 *
 * - Binds to loopback only (default 127.0.0.1)
 * - Implements initialize / tools.list / tools.call / resources.list / resources.read
 * - HTTP/1.1 transport (POST + Content-Length) for MCP Host clients
 */
class HttpMcpServer {
public:
    using McpHandler = std::function<json(const json&)>;

    HttpMcpServer();
    ~HttpMcpServer();

    bool Start(const std::string& host, uint16_t port, const std::string& path);
    void Stop();
    bool IsRunning() const;

    std::string GetEndpoint() const;
    uint16_t GetPort() const;

private:
    void ServerThreadMain();
    void RegisterDefaultHandlers();

    // HTTP helpers
    static bool TryParseHttpRequest(const std::string& raw, std::string& method, std::string& path, std::string& body);
    static std::string BuildHttpResponse(int statusCode, const std::string& contentType, const std::string& body);

    // MCP dispatcher
    json DispatchMcp(const json& request);

private:
    std::atomic<bool> m_running{ false };
    std::atomic<bool> m_stopping{ false };
    std::thread m_thread;
    std::mutex m_mutex;

    // Used to break blocking accept() during Stop/unload
    SOCKET m_listenSock = (SOCKET)(~(uintptr_t)0);

    std::string m_host = "127.0.0.1";
    uint16_t m_port = 0;              // port actually bound
    uint16_t m_portStart = 60000;     // scan range start (inclusive)
    uint16_t m_portEnd = 60999;       // scan range end (inclusive)
    std::string m_path = "/mcp";

    std::shared_ptr<std::promise<bool>> m_bindPromise;

    std::unordered_map<std::string, McpHandler> m_handlers;
};
