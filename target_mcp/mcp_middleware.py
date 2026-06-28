"""MCP request/response logging middleware (windbgInprocMcp.log style)."""
from __future__ import annotations

from collections.abc import Sequence
from typing import Any

import mcp.types as mt
from fastmcp.server.dependencies import get_http_request
from fastmcp.server.middleware.middleware import CallNext, Middleware, MiddlewareContext
from fastmcp.tools.tool import ToolResult

import mcp_logger


def _request_id(context: MiddlewareContext[Any]) -> str | None:
    ctx = context.fastmcp_context
    if ctx is None:
        return None
    try:
        return ctx.request_id
    except RuntimeError:
        return None


def _log_request_line(method: str, *, req_id: str | None = None, extra: str = "") -> None:
    line = f"MCP >>> method={method}"
    if req_id:
        line += f" id={req_id}"
    if extra:
        line += extra
    mcp_logger.write_info(line)


class TargetMcpLoggingMiddleware(Middleware):
    """Log tools/call and resources/read with arguments and full result text."""

    async def on_message(
        self, context: MiddlewareContext[Any], call_next: CallNext[Any, Any]
    ) -> Any:
        if context.method == "tools/call":
            try:
                request = get_http_request()
                if request.method == "POST":
                    cl = request.headers.get("content-length")
                    if cl and cl.isdigit():
                        mcp_logger.log_http_post(int(cl))
            except Exception:
                pass
        return await call_next(context)

    async def on_call_tool(
        self,
        context: MiddlewareContext[mt.CallToolRequestParams],
        call_next: CallNext[mt.CallToolRequestParams, ToolResult],
    ) -> ToolResult:
        msg = context.message
        args = msg.arguments if msg.arguments is not None else {}
        req_id = _request_id(context)
        _log_request_line(
            "tools/call",
            req_id=req_id,
            extra=f' tool={msg.name} arguments={mcp_logger.format_json_compact(args)}',
        )
        result = await call_next(context)
        mcp_logger.write_block(
            "MCP <<< tools/call result:",
            mcp_logger.extract_tool_result_text(result),
        )
        return result

    async def on_read_resource(
        self,
        context: MiddlewareContext[mt.ReadResourceRequestParams],
        call_next: CallNext[mt.ReadResourceRequestParams, Sequence[Any]],
    ) -> Sequence[Any]:
        uri = context.message.uri
        req_id = _request_id(context)
        _log_request_line("resources/read", req_id=req_id, extra=f" uri={uri}")
        contents = await call_next(context)
        mcp_logger.write_block(
            "MCP <<< resources/read result:",
            mcp_logger.extract_resource_text(contents),
        )
        return contents

    async def on_list_tools(
        self,
        context: MiddlewareContext[mt.ListToolsRequest],
        call_next: CallNext[mt.ListToolsRequest, Sequence[Any]],
    ) -> Sequence[Any]:
        req_id = _request_id(context)
        _log_request_line("tools/list", req_id=req_id)
        tools = await call_next(context)
        names = [getattr(t, "name", str(t)) for t in tools]
        mcp_logger.write_info(f"MCP <<< tools/list -> tools count={len(names)} [{', '.join(names)}]")
        return tools

    async def on_initialize(
        self,
        context: MiddlewareContext[mt.InitializeRequest],
        call_next: CallNext[mt.InitializeRequest, mt.InitializeResult | None],
    ) -> mt.InitializeResult | None:
        req_id = _request_id(context)
        _log_request_line("initialize", req_id=req_id)
        result = await call_next(context)
        if result is not None:
            summary = (
                f"server={getattr(result.serverInfo, 'name', '')} "
                f"protocol={result.protocolVersion}"
            )
            mcp_logger.write_info(f"MCP <<< initialize -> {summary}")
        return result

    async def on_request(
        self,
        context: MiddlewareContext[mt.Request[Any, Any]],
        call_next: CallNext[mt.Request[Any, Any], Any],
    ) -> Any:
        method = context.method or "unknown"
        if method in {
            "tools/call",
            "resources/read",
            "tools/list",
            "initialize",
            "ping",
            "notifications/initialized",
        }:
            return await call_next(context)

        req_id = _request_id(context)
        _log_request_line(method, req_id=req_id)
        result = await call_next(context)
        mcp_logger.write_info(f"MCP <<< {method} -> ok")
        return result
