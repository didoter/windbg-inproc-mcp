"""Windows administrator elevation helpers."""
from __future__ import annotations

import ctypes
import sys


def is_admin() -> bool:
    try:
        return bool(ctypes.windll.shell32.IsUserAnAdmin())
    except Exception:
        return False


def relaunch_as_admin() -> None:
    """Re-launch this script with UAC elevation (Windows only)."""
    if is_admin():
        return
    params = " ".join(f'"{arg}"' if " " in arg else arg for arg in sys.argv)
    # SW_SHOWNORMAL = 1
    rc = ctypes.windll.shell32.ShellExecuteW(
        None, "runas", sys.executable, params, None, 1
    )
    if rc <= 32:
        raise RuntimeError(
            f"Failed to elevate to administrator (ShellExecuteW returned {rc}). "
            "Please start this script from an elevated Command Prompt or PowerShell."
        )
    sys.exit(0)


def require_admin_or_elevate(no_elevate: bool = False) -> None:
    if is_admin():
        return
    if no_elevate:
        raise RuntimeError(
            "Target MCP must run as Administrator (required for sc.exe and driver paths). "
            "Restart without --no-elevate or open an elevated shell."
        )
    relaunch_as_admin()
