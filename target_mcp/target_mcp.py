#!/usr/bin/env python3
"""
Target MCP — runs on the debugged VM.

Start (auto-elevates to Administrator on Windows):
    python target_mcp.py

Install deps once:
    pip install -r requirements.txt
"""
from __future__ import annotations

import argparse
import logging
import sys
from pathlib import Path

# Ensure imports resolve when launched as a script
_ROOT = Path(__file__).resolve().parent
if str(_ROOT) not in sys.path:
    sys.path.insert(0, str(_ROOT))

from admin import is_admin, require_admin_or_elevate
from config import (
    DEFAULT_HOST,
    DEFAULT_PATH,
    DEFAULT_PORT,
    LOG_FORMAT,
    get_service_username,
    log_file_path,
    resolve_token,
)
from mcp_logger import init_session_log, shutdown_session_log
from mcp_middleware import TargetMcpLoggingMiddleware
from resources import register_resources
from security import get_local_ipv4_addresses
from tools import register_all_tools


def _build_mcp(token: str):
    from fastmcp import FastMCP

    try:
        from fastmcp.server.auth.providers.jwt import StaticTokenVerifier
    except ImportError:
        StaticTokenVerifier = None  # type: ignore[misc, assignment]

    if StaticTokenVerifier is not None:
        verifier = StaticTokenVerifier(
            tokens={
                token: {
                    "client_id": "target-mcp",
                    "scopes": ["target:exec"],
                }
            },
            required_scopes=["target:exec"],
        )
        return FastMCP(name="target-mcp", auth=verifier)

    logging.getLogger(__name__).warning(
        "StaticTokenVerifier not available; starting WITHOUT HTTP auth. "
        "Upgrade fastmcp or set a debug-network firewall rule."
    )
    return FastMCP(name="target-mcp")


def _configure_logging(debug: bool) -> None:
    level = logging.DEBUG if debug else logging.INFO
    handlers: list[logging.Handler] = [logging.StreamHandler(sys.stdout)]
    try:
        # Append after init_session_log() truncated the file
        handlers.append(logging.FileHandler(log_file_path(), mode="a", encoding="utf-8"))
    except OSError:
        pass
    logging.basicConfig(level=level, format=LOG_FORMAT, handlers=handlers, force=True)


def _print_banner(host: str, port: int, path: str, username: str, token: str) -> None:
    ips = get_local_ipv4_addresses()
    print("=" * 60)
    print("Target MCP (debugged VM)")
    print(f"  admin={is_admin()}")
    print(f"  windows_user={username}")
    print(f"  listen=http://{host}:{port}{path}")
    if ips:
        print("  connect from Host Cursor using one of:")
        for ip in ips:
            print(f"    http://{ip}:{port}{path}")
    else:
        print("  (no non-loopback IPv4 detected — check VM network)")
    print(f"  TARGET_MCP_TOKEN={token}  (stable, derived from windows_user)")
    print("  Log file:", log_file_path())
    print("=" * 60)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Target MCP server (runs on debugged VM)")
    parser.add_argument("--host", default=DEFAULT_HOST, help=f"Bind address (default {DEFAULT_HOST})")
    parser.add_argument("--port", default=DEFAULT_PORT, type=int, help=f"Port (default {DEFAULT_PORT})")
    parser.add_argument("--path", default=DEFAULT_PATH, help=f"HTTP path (default {DEFAULT_PATH})")
    parser.add_argument("--no-elevate", action="store_true", help="Do not auto UAC-elevate (fail if not admin)")
    parser.add_argument("--debug", action="store_true", help="Verbose logging")
    parser.add_argument(
        "--show-token",
        action="store_true",
        help="Print token for current Windows user and exit (for Host Cursor config)",
    )
    args = parser.parse_args(argv)

    username = get_service_username()
    token = resolve_token(username)

    if args.show_token:
        print(f"windows_user={username}")
        print(f"TARGET_MCP_TOKEN={token}")
        return 0

    require_admin_or_elevate(no_elevate=args.no_elevate)

    init_session_log(
        host=args.host,
        port=args.port,
        path=args.path,
        username=username,
    )
    _configure_logging(args.debug)

    mcp = _build_mcp(token)
    mcp.add_middleware(TargetMcpLoggingMiddleware())
    register_all_tools(mcp)
    register_resources(mcp)

    _print_banner(args.host, args.port, args.path, username, token)

    try:
        mcp.run(transport="streamable-http", host=args.host, port=args.port, path=args.path)
    except KeyboardInterrupt:
        pass
    finally:
        shutdown_session_log()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
