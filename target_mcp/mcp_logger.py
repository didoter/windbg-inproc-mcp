"""File logging for Target MCP (windbgInprocMcp.log-style)."""
from __future__ import annotations

import json
import os
import sys
import threading
from datetime import datetime
from pathlib import Path
from typing import Any

from config import log_file_path

_LOG_LOCK = threading.Lock()
_INITIALIZED = False
_MAX_BODY_CHARS = 8192


def _now() -> str:
    return datetime.now().strftime("%Y-%m-%d %H:%M:%S.%f")[:-3]


def _write_raw(lines: list[str]) -> None:
    path = log_file_path()
    with _LOG_LOCK:
        with path.open("a", encoding="utf-8", errors="replace") as f:
            for line in lines:
                f.write(line)
                if not line.endswith("\n"):
                    f.write("\n")
            f.flush()


def init_session_log(*, host: str, port: int, path: str, username: str) -> None:
    """Truncate log file on each server start (same as windbgInprocMcp.dll reload)."""
    global _INITIALIZED
    log_path = log_file_path()
    with _LOG_LOCK:
        with log_path.open("w", encoding="utf-8", errors="replace") as f:
            f.write(f"==== LOG START {_now()} ====\n")
            f.write(f"PID={os.getpid()}\n")
            f.write(f"SCRIPT={Path(__file__).resolve().parent / 'target_mcp.py'}\n")
            f.write(f"LOG={log_path}\n")
            f.write(f"LISTEN=http://{host}:{port}{path}\n")
            f.write(f"USERNAME={username}\n")
            f.write(f"TOKEN=HMAC-SHA256(username)\n")
            f.write("----\n")
            f.flush()
        _INITIALIZED = True


def shutdown_session_log() -> None:
    global _INITIALIZED
    if not _INITIALIZED:
        return
    _write_raw(["----", f"==== LOG END {_now()} ===="])
    _INITIALIZED = False


def write_info(message: str) -> None:
    _write_raw([f"[{_now()}] [INFO] {message}"])


def write_block(title: str, body: str) -> None:
    lines = [f"[{_now()}] [INFO] {title}"]
    for line in body.splitlines():
        lines.append(f"    {line}")
    _write_raw(lines)


def truncate_text(text: str, max_len: int = _MAX_BODY_CHARS) -> str:
    if len(text) <= max_len:
        return text
    return text[:max_len] + f" ... [truncated, total {len(text)} bytes]"


def format_json_compact(value: Any) -> str:
    try:
        return json.dumps(value, ensure_ascii=False, separators=(",", ":"), default=str)
    except TypeError:
        return str(value)


def extract_tool_result_text(result: Any) -> str:
    """Extract human-readable text from FastMCP ToolResult."""
    if result is None:
        return "(no result)"

    structured = getattr(result, "structured_content", None)
    if isinstance(structured, dict) and structured.get("result") is not None:
        return truncate_text(str(structured["result"]))

    parts: list[str] = []
    content = getattr(result, "content", None)
    if content:
        for block in content:
            text = getattr(block, "text", None)
            if text is None and isinstance(block, dict):
                text = block.get("text")
            if text:
                parts.append(str(text))

    if parts:
        return truncate_text("\n".join(parts))

    if structured is not None:
        return truncate_text(format_json_compact(structured))

    return truncate_text(str(result))


def extract_resource_text(contents: Any) -> str:
    if not contents:
        return "(empty resource)"
    parts: list[str] = []
    for item in contents:
        text = getattr(item, "text", None) or getattr(item, "blob", None)
        if text is None and isinstance(item, dict):
            text = item.get("text") or item.get("blob")
        if text is not None:
            if isinstance(text, bytes):
                text = text.decode("utf-8", errors="replace")
            parts.append(str(text))
    return truncate_text("\n".join(parts)) if parts else truncate_text(str(contents))


def log_http_post(body_bytes: int) -> None:
    write_info(f"HTTP POST /mcp body_bytes={body_bytes}")
