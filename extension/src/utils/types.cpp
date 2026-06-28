/**
 * @file types.cpp
 * @brief WinDbg extension initialization and HTTP MCP lifecycle.
 */
#include "pch.h"
#include <Windows.h>
#define KDEXT_64BIT
#include <DbgEng.h>
#include <WDBGEXTS.H>
#include <atlcomcli.h>
#include <memory>
#include "http/http_mcp_server.h"
#include "utils/constants.h"
#include "utils/logger.h"

#pragma comment(lib, "dbgeng")

// Define the ExtensionApis object here
WINDBG_EXTENSION_APIS64 ExtensionApis{ sizeof(ExtensionApis) };

std::unique_ptr<HttpMcpServer> g_httpMcpServer;

/**
 * @brief Initialize the debug extension.
 * 
 * This function is called when the extension is loaded by WinDbg.
 * It initializes the HTTP MCP server.
 * 
 * @param version Pointer to a version number to be set.
 * @param flags Pointer to flags to be set.
 * @return HRESULT indicating success or failure.
 */
HRESULT __stdcall DebugExtensionInitialize(PULONG version, PULONG flags) {
	// Always initialize log file early (path: same directory as current DLL).
	// Actual log writes are controlled by MCP_FILE_LOG macro.
	McpLog::Init();
	MCP_LOG_INFO("DebugExtensionInitialize: begin");

	if (!version || !flags) {
		return E_POINTER;
	}

	CComPtr<IDebugClient> client;
	HRESULT hr = DebugCreate(__uuidof(IDebugClient), (void**)&client);
	if (FAILED(hr)) {
		return hr;
	}

	CComQIPtr<IDebugControl> control(client);
	hr = control->GetWindbgExtensionApis64(&ExtensionApis);
	if (FAILED(hr)) {
		return hr;
	}

	*version = DEBUG_EXTENSION_VERSION(1, 0);
	*flags = 0;

	// Start in-proc HTTP MCP server
	g_httpMcpServer = std::make_unique<HttpMcpServer>();
	if (!g_httpMcpServer->Start(Constants::DEFAULT_HTTP_HOST, Constants::DEFAULT_HTTP_PORT, Constants::DEFAULT_HTTP_PATH)) {
		dprintf("Failed to start HTTP MCP server\n");
		MCP_LOG_ERROR("HTTP MCP server start failed");
	} else {
		dprintf("HTTP MCP server started at: %s\n", g_httpMcpServer->GetEndpoint().c_str());
		MCP_LOG_INFO(std::string("HTTP MCP server started: ") + g_httpMcpServer->GetEndpoint());
	}

	MCP_LOG_INFO("DebugExtensionInitialize: end");
	return S_OK;
}

/**
 * @brief Display help for the extension commands.
 * 
 * @param client Pointer to the debug client.
 * @param args Command arguments.
 * @return HRESULT indicating success or failure.
 */
STDAPI help(IDebugClient* client, PCSTR args) {
	dprintf("WinDbg In-Proc MCP Help\n");
	dprintf("  help - show this help\n");
	dprintf("  mcpserve - start the in-proc HTTP MCP server\n");
	dprintf("  mcphttpstop - stop the in-proc HTTP MCP server\n");
	dprintf("  mcphttpstatus - show HTTP MCP server status\n");

	return S_OK;
}

/**
 * @brief Start the MCP server.
 * 
 * @param client Pointer to the debug client.
 * @param args Command arguments.
 * @return HRESULT indicating success or failure.
 */
STDAPI mcpserve(IDebugClient* client, PCSTR args) {
	if (!g_httpMcpServer) {
		g_httpMcpServer = std::make_unique<HttpMcpServer>();
	}
	if (g_httpMcpServer->IsRunning()) {
		dprintf("HTTP MCP server is already running at: %s\n", g_httpMcpServer->GetEndpoint().c_str());
		return S_OK;
	}
	if (!g_httpMcpServer->Start(Constants::DEFAULT_HTTP_HOST, Constants::DEFAULT_HTTP_PORT, Constants::DEFAULT_HTTP_PATH)) {
		dprintf("Failed to start HTTP MCP server\n");
		return E_FAIL;
	}
	dprintf("HTTP MCP server started at: %s\n", g_httpMcpServer->GetEndpoint().c_str());
	return S_OK;
}

STDAPI mcphttpstop(IDebugClient* client, PCSTR args) {
	if (!g_httpMcpServer || !g_httpMcpServer->IsRunning()) {
		dprintf("HTTP MCP server is not running\n");
		return S_OK;
	}
	dprintf("Stopping HTTP MCP server...\n");
	g_httpMcpServer->Stop();
	dprintf("HTTP MCP server stopped\n");
	return S_OK;
}

STDAPI mcphttpstatus(IDebugClient* client, PCSTR args) {
	if (!g_httpMcpServer) {
		dprintf("HTTP MCP server has not been initialized\n");
		return S_OK;
	}
	if (g_httpMcpServer->IsRunning()) {
		dprintf("HTTP MCP server is running at: %s (port %u)\n",
			g_httpMcpServer->GetEndpoint().c_str(),
			(unsigned)g_httpMcpServer->GetPort());
	} else {
		dprintf("HTTP MCP server is not running\n");
	}
	return S_OK;
}

/**
 * @brief Uninitialize the debug extension.
 * 
 * This function is called when the extension is unloaded by WinDbg.
 * It cleans up resources used by the extension.
 */
extern "C"
void CALLBACK DebugExtensionUninitialize(void) {
	MCP_LOG_INFO("DebugExtensionUninitialize: begin");
	dprintf("WinDbg In-Proc MCP: Uninitializing...\n");

	if (g_httpMcpServer && g_httpMcpServer->IsRunning()) {
		dprintf("Stopping HTTP MCP server...\n");
		MCP_LOG_INFO("Stopping HTTP MCP server...");
		g_httpMcpServer->Stop();
		MCP_LOG_INFO("HTTP MCP server stopped");
	}

	g_httpMcpServer.reset();

	dprintf("WinDbg In-Proc MCP: Uninitialized\n");
	MCP_LOG_INFO("DebugExtensionUninitialize: end");
	McpLog::Shutdown();
}

