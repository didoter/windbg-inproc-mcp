"""Configuration for Target MCP (runs on the debugged VM)."""
from __future__ import annotations

import base64
import getpass
import hashlib
import hmac
import os
from pathlib import Path

# HTTP defaults (distinct from windbg-inproc-mcp on :60000+)
DEFAULT_HOST = "0.0.0.0"
HOST_MCP_PORT_MIN = 60000
DEFAULT_PORT = 60100
DEFAULT_PATH = "/mcp"

# Stable token derivation (debug lab; not for public internet)
_TOKEN_PEPPER = b"windbg-inproc-mcp:target-mcp:v1"

# Execution limits
DEFAULT_TIMEOUT_MS = 60_000
MAX_TIMEOUT_MS = 600_000
MAX_OUTPUT_CHARS = 256_000
MAX_READ_FILE_BYTES = 2_097_152  # 2 MiB
MAX_SEQUENCE_COMMANDS = 32

LOG_FORMAT = "%(asctime)s [%(levelname)s] %(name)s: %(message)s"

# Paths always allowed for copy_file / read_file (resolved at runtime)
_BUILTIN_ALLOWED_ROOTS = [
    r"C:\Windows\System32\drivers",
    r"C:\Windows\Temp",
]

# Shell command blocklist (case-insensitive substring match on full command)
COMMAND_BLOCKLIST = [
    "format ",
    "format.com",
    "diskpart",
    "bcdedit /delete",
    "bcdedit -delete",
    "reg delete",
    "net user ",
    "net localgroup ",
    "takeown /f c:\\",
    "icacls c:\\",
    "cipher /w:",
    "vssadmin delete",
    "wmic process call terminate",
    "shutdown /s",
    "shutdown /r",
    "shutdown /p",
    "shutdown -s",
    "shutdown -r",
    "shutdown -p",
    "del /f /s /q c:\\",
    "rd /s /q c:\\",
    "rmdir /s /q c:\\",
    "remove-item -recurse -force c:\\",
    "remove-item -recurse c:\\",
]


def _parse_extra_roots() -> list[Path]:
    raw = os.environ.get("TARGET_MCP_ALLOWED_PATHS", "")
    roots: list[Path] = []
    for part in raw.split(";"):
        part = part.strip()
        if part:
            roots.append(Path(part))
    return roots


def allowed_roots() -> list[Path]:
    roots = [Path(p) for p in _BUILTIN_ALLOWED_ROOTS]
    roots.append(Path(os.environ.get("TEMP", r"C:\Windows\Temp")))
    roots.append(Path(__file__).resolve().parent)
    roots.extend(_parse_extra_roots())
    # De-duplicate while preserving order
    seen: set[str] = set()
    unique: list[Path] = []
    for root in roots:
        key = str(root.resolve()) if root.exists() else str(root)
        if key not in seen:
            seen.add(key)
            unique.append(root)
    return unique


def get_service_username() -> str:
    """Windows account name (no domain) for the process running Target MCP."""
    user = os.environ.get("USERNAME", "").strip() or getpass.getuser().strip()
    if "\\" in user:
        user = user.split("\\", 1)[1]
    return user


def token_from_username(username: str | None = None) -> str:
    """Deterministic Bearer token from Windows username (stable across restarts)."""
    user = (username or get_service_username()).strip()
    if "\\" in user:
        user = user.split("\\", 1)[1]
    digest = hmac.new(
        _TOKEN_PEPPER,
        user.lower().encode("utf-8"),
        hashlib.sha256,
    ).digest()
    return base64.urlsafe_b64encode(digest).decode().rstrip("=")


def resolve_token(username: str | None = None) -> str:
    """Return auth token derived from the Windows username."""
    return token_from_username(username)


def log_file_path() -> Path:
    return Path(__file__).resolve().parent / "target_mcp.log"
