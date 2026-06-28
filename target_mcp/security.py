"""Command and path safety checks."""
from __future__ import annotations

import re
from pathlib import Path

from config import COMMAND_BLOCKLIST, allowed_roots


class SecurityError(ValueError):
    """Raised when a command or path is not permitted."""


def validate_shell_command(command: str) -> None:
    if not command or not command.strip():
        raise SecurityError("Empty command")
    lowered = command.lower()
    for blocked in COMMAND_BLOCKLIST:
        if blocked in lowered:
            raise SecurityError(f"Command blocked for safety (matched: {blocked!r})")


def _normalize_path(path: str | Path) -> Path:
    try:
        return Path(path).expanduser().resolve()
    except OSError as exc:
        raise SecurityError(f"Invalid path: {path}") from exc


def is_path_allowed(path: str | Path, for_write: bool = False) -> bool:
    target = _normalize_path(path)
    for root in allowed_roots():
        try:
            root_resolved = root.resolve()
        except OSError:
            root_resolved = root
        try:
            target.relative_to(root_resolved)
            return True
        except ValueError:
            continue
    return False


def validate_file_path(path: str | Path, for_write: bool = False) -> Path:
    target = _normalize_path(path)
    if not is_path_allowed(target, for_write=for_write):
        roots = ", ".join(str(r) for r in allowed_roots())
        raise SecurityError(
            f"Path not allowed: {target}. "
            f"Allowed roots: {roots}. "
            "Set TARGET_MCP_ALLOWED_PATHS (semicolon-separated) to add more."
        )
    if for_write and target.is_dir():
        return target
    if for_write:
        parent = target.parent
        if not is_path_allowed(parent, for_write=True):
            raise SecurityError(f"Destination parent not allowed: {parent}")
    return target


def get_local_ipv4_addresses() -> list[str]:
    """Best-effort IPv4 list from ipconfig output."""
    import subprocess

    ips: list[str] = []
    try:
        proc = subprocess.run(
            ["ipconfig"],
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=15,
        )
        text = proc.stdout or ""
    except Exception:
        return ips

    for line in text.splitlines():
        line = line.strip()
        if "IPv4" in line or "IP Address" in line:
            match = re.search(r"(\d{1,3}(?:\.\d{1,3}){3})", line)
            if match:
                ip = match.group(1)
                if not ip.startswith("127.") and ip not in ips:
                    ips.append(ip)
    return ips
