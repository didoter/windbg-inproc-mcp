"""MCP resources for Target MCP."""
from __future__ import annotations

from fastmcp import FastMCP

GUIDE_TEXT = """# Target MCP Guide

Runs on the **debugged VM** (Target). Cursor on the Host connects via HTTP.

## Pair with windbg-inproc-mcp (Host)

| Task | MCP server |
|------|------------|
| Breakpoints, `!drvobj`, memory, `g` | `windbg-inproc-mcp` (WinDbg DLL on Host) |
| `sc stop`, shell, copy driver | `target` (this server on VM) |

## Kernel debug break freezes this server

When the VM is broken into kernel debugging, **the whole Target OS is halted**.
This HTTP server will not respond until the Host runs `g` (go).

Typical driver stop workflow:

1. `windbg`: `break_debugger` or already broken
2. `windbg`: `run_command("g")` — let VM run
3. `target`: `sc_control(action="stop", service_name="MyDriver")`
4. `windbg`: `break_debugger` — break again for debugging

## VM IP not fixed

Call `target_health` to list current `ipv4_addresses`, then update Host Cursor `mcp.json` URL.

## Auth

The Bearer token is **deterministically derived** from the Target VM **Windows username** (HMAC-SHA256). It is **stable across restarts**; no environment variable is required.

On the VM:

```bat
python target_mcp.py --show-token
```

Configure Cursor on the Host (`--user` must be the **VM username**, not the Host username):

```bat
python install_target_cursor_config.py --host 192.168.x.x --user YourVmUserName
```

Or add manually to `mcp.json`:

```json
"target": {
  "url": "http://<vm-ip>:60100/mcp",
  "headers": { "Authorization": "Bearer <token-from-show-token>" }
}
```

## Allowed file paths

- `C:\\Windows\\System32\\drivers`
- `%TEMP%`
- Extra roots: env `TARGET_MCP_ALLOWED_PATHS` (semicolon-separated)

## Tools

- `target_health` — hostname, admin, IPs
- `run_shell` / `run_powershell_script`
- `sc_control` — query/stop/start/delete/create
- `manage_driver` — install/reinstall/uninstall kernel driver services
- `copy_file` / `read_file` — within allowed roots
- `run_sequence` — JSON array of cmd/powershell/sc steps
"""


def register_resources(mcp: FastMCP) -> None:
    @mcp.resource("target://guide")
    def target_guide() -> str:
        return GUIDE_TEXT
