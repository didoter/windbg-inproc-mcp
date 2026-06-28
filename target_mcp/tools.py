"""MCP tool registration for Target MCP."""
from __future__ import annotations

import json
import logging
import shutil
import socket
from pathlib import Path

from fastmcp import FastMCP

from admin import is_admin
from config import (
    DEFAULT_PORT,
    MAX_READ_FILE_BYTES,
    MAX_SEQUENCE_COMMANDS,
    allowed_roots,
)
from executor import ExecResult, run_cmd, run_powershell, sc_command
from security import SecurityError, get_local_ipv4_addresses, validate_file_path

logger = logging.getLogger(__name__)


def _text(result: ExecResult | str) -> str:
    return result if isinstance(result, str) else result.as_text()


def register_all_tools(mcp: FastMCP) -> None:
    @mcp.tool()
    def target_health() -> str:
        """Return hostname, admin status, listen hints, and IPv4 addresses (for Cursor URL when VM IP changes)."""
        hostname = socket.gethostname()
        ips = get_local_ipv4_addresses()
        roots = [str(p) for p in allowed_roots()]
        lines = [
            f"hostname={hostname}",
            f"is_admin={is_admin()}",
            "role=target-mcp (runs on debugged VM)",
            f"ipv4_addresses={json.dumps(ips)}",
            f"allowed_file_roots={json.dumps(roots)}",
            f"cursor_hint: use http://<one-of-ipv4>:{DEFAULT_PORT}/mcp; Bearer token = HMAC(username)",
            "windbg_hint: if kernel debug break is active, this server will not respond until Host runs g",
        ]
        return "\n".join(lines)

    @mcp.tool()
    def run_shell(command: str, timeout_ms: int | None = None, cwd: str | None = None) -> str:
        """Run a cmd.exe command on this Target machine. Requires admin for many operations."""
        try:
            return _text(run_cmd(command, timeout_ms=timeout_ms, cwd=cwd))
        except SecurityError as exc:
            return f"ERROR: {exc}"

    @mcp.tool()
    def run_powershell_script(script: str, timeout_ms: int | None = None, cwd: str | None = None) -> str:
        """Run a PowerShell script on this Target machine (-NoProfile -NonInteractive)."""
        try:
            return _text(run_powershell(script, timeout_ms=timeout_ms, cwd=cwd))
        except SecurityError as exc:
            return f"ERROR: {exc}"

    @mcp.tool()
    def sc_control(
        action: str,
        service_name: str,
        bin_path: str | None = None,
        display_name: str | None = None,
        start_type: str = "demand",
        timeout_ms: int | None = None,
    ) -> str:
        """Control a Windows service via sc.exe (query/stop/start/delete/create). action=create needs bin_path."""
        try:
            return _text(
                sc_command(
                    action,
                    service_name,
                    bin_path=bin_path or "",
                    display_name=display_name or service_name,
                    start_type=start_type,
                    timeout_ms=timeout_ms,
                )
            )
        except SecurityError as exc:
            return f"ERROR: {exc}"

    @mcp.tool()
    def manage_driver(
        action: str,
        name: str,
        source_sys_path: str | None = None,
        start_type: str = "demand",
        timeout_ms: int | None = None,
    ) -> str:
        """
        Driver service helper for kernel drivers (non-PnP workflow).
        Actions: status, stop, start, install, reinstall, uninstall.
        install/reinstall copies .sys to System32\\drivers then sc create/start.
        """
        svc = name.replace(".sys", "").replace("\\", "").strip()
        if not svc:
            return "ERROR: invalid driver name"

        driver_dir = Path(r"C:\Windows\System32\drivers")
        dest_sys = driver_dir / f"{svc}.sys"
        lines: list[str] = []

        try:
            action_l = action.lower().strip()
            if action_l == "status":
                lines.append(_text(sc_command("query", svc, timeout_ms=timeout_ms)))
                lines.append(f"driver_file_exists={dest_sys.exists()} path={dest_sys}")
                return "\n".join(lines)

            if action_l == "stop":
                return _text(sc_command("stop", svc, timeout_ms=timeout_ms))

            if action_l == "start":
                return _text(sc_command("start", svc, timeout_ms=timeout_ms))

            if action_l in ("install", "reinstall"):
                if not source_sys_path:
                    return "ERROR: source_sys_path is required for install/reinstall"
                src = Path(source_sys_path).expanduser().resolve()
                if not src.is_file():
                    return f"ERROR: source file not found: {src}"
                if action_l == "reinstall":
                    lines.append(_text(sc_command("stop", svc, timeout_ms=timeout_ms)))
                    lines.append(_text(sc_command("delete", svc, timeout_ms=timeout_ms)))
                dest = validate_file_path(dest_sys, for_write=True)
                shutil.copy2(src, dest)
                lines.append(f"copied {src} -> {dest}")
                lines.append(
                    _text(
                        sc_command(
                            "create",
                            svc,
                            bin_path=str(dest),
                            display_name=svc,
                            start_type=start_type,
                            timeout_ms=timeout_ms,
                        )
                    )
                )
                lines.append(_text(sc_command("start", svc, timeout_ms=timeout_ms)))
                return "\n".join(lines)

            if action_l == "uninstall":
                lines.append(_text(sc_command("stop", svc, timeout_ms=timeout_ms)))
                lines.append(_text(sc_command("delete", svc, timeout_ms=timeout_ms)))
                if dest_sys.exists():
                    dest_sys.unlink()
                    lines.append(f"deleted {dest_sys}")
                return "\n".join(lines)

            return f"ERROR: unsupported action {action!r}"
        except SecurityError as exc:
            return f"ERROR: {exc}"
        except OSError as exc:
            return f"ERROR: {exc}"

    @mcp.tool()
    def copy_file(source: str, destination: str, overwrite: bool = True) -> str:
        """Copy a file within allowed directories (drivers folder, TEMP, TARGET_MCP_ALLOWED_PATHS)."""
        try:
            src = validate_file_path(source, for_write=False)
            dst = validate_file_path(destination, for_write=True)
            if not src.is_file():
                return f"ERROR: source not found: {src}"
            if dst.is_dir():
                dst = dst / src.name
            dst = validate_file_path(dst, for_write=True)
            if dst.exists() and not overwrite:
                return f"ERROR: destination exists (overwrite=false): {dst}"
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(src, dst)
            return f"copied {src} -> {dst}"
        except SecurityError as exc:
            return f"ERROR: {exc}"
        except OSError as exc:
            return f"ERROR: {exc}"

    @mcp.tool()
    def read_file(path: str, max_bytes: int | None = None) -> str:
        """Read a text or binary-as-hex preview from an allowed path."""
        limit = max_bytes if max_bytes is not None else MAX_READ_FILE_BYTES
        limit = max(1, min(int(limit), MAX_READ_FILE_BYTES))
        try:
            target = validate_file_path(path, for_write=False)
            if not target.is_file():
                return f"ERROR: not a file: {target}"
            data = target.read_bytes()
            if len(data) > limit:
                data = data[:limit]
                truncated = True
            else:
                truncated = False
            try:
                text = data.decode("utf-8")
                suffix = "\n[truncated]" if truncated else ""
                return text + suffix
            except UnicodeDecodeError:
                preview = data[:512].hex()
                suffix = " [truncated]" if truncated else ""
                return f"[binary] size={target.stat().st_size} hex_preview={preview}{suffix}"
        except SecurityError as exc:
            return f"ERROR: {exc}"
        except OSError as exc:
            return f"ERROR: {exc}"

    @mcp.tool()
    def run_sequence(
        steps_json: str,
        stop_on_error: bool = True,
        default_timeout_ms: int | None = None,
    ) -> str:
        """
        Run multiple steps. steps_json is a JSON array of objects:
        {"type":"cmd","command":"..."} |
        {"type":"powershell","script":"..."} |
        {"type":"sc","action":"stop","service_name":"MyDriver"}
        """
        try:
            steps = json.loads(steps_json)
        except json.JSONDecodeError as exc:
            return f"ERROR: invalid JSON: {exc}"

        if not isinstance(steps, list) or not steps:
            return "ERROR: steps_json must be a non-empty JSON array"
        if len(steps) > MAX_SEQUENCE_COMMANDS:
            return f"ERROR: too many steps (max {MAX_SEQUENCE_COMMANDS})"

        lines: list[str] = []
        ok = fail = 0
        for i, step in enumerate(steps):
            if not isinstance(step, dict):
                lines.append(f"step {i}: ERROR invalid step object")
                fail += 1
                if stop_on_error:
                    break
                continue
            stype = str(step.get("type", "cmd")).lower()
            lines.append(f"step {i} ({stype}):")
            try:
                if stype == "cmd":
                    result = run_cmd(
                        str(step.get("command", "")),
                        timeout_ms=step.get("timeout_ms", default_timeout_ms),
                        cwd=step.get("cwd"),
                    )
                elif stype == "powershell":
                    result = run_powershell(
                        str(step.get("script", "")),
                        timeout_ms=step.get("timeout_ms", default_timeout_ms),
                        cwd=step.get("cwd"),
                    )
                elif stype == "sc":
                    result = sc_command(
                        str(step.get("action", "")),
                        str(step.get("service_name", "")),
                        bin_path=str(step.get("bin_path", "")),
                        display_name=str(step.get("display_name", step.get("service_name", ""))),
                        start_type=str(step.get("start_type", "demand")),
                        timeout_ms=step.get("timeout_ms", default_timeout_ms),
                    )
                else:
                    raise SecurityError(f"unknown step type: {stype}")
                lines.append(result.as_text())
                if result.exit_code == 0 and not result.timed_out:
                    ok += 1
                else:
                    fail += 1
                    if stop_on_error:
                        break
            except (SecurityError, ValueError) as exc:
                lines.append(f"ERROR: {exc}")
                fail += 1
                if stop_on_error:
                    break
            lines.append("")

        lines.append(f"Summary: ok={ok} fail={fail}")
        return "\n".join(lines)
