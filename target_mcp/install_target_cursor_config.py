#!/usr/bin/env python3
"""
Write Cursor MCP config snippet for the Target server on the Host machine.

Token is derived from the Target VM Windows username (same algorithm as target_mcp.py).

Example:
  python install_target_cursor_config.py --host 192.168.x.x --user <vm-windows-user>
"""
from __future__ import annotations

import argparse
import getpass
import json
import sys
from pathlib import Path

# Allow running from repo root or target_mcp/
_ROOT = Path(__file__).resolve().parent
if str(_ROOT) not in sys.path:
    sys.path.insert(0, str(_ROOT))

from config import DEFAULT_PORT, token_from_username


def load_cursor_config(path: Path) -> dict:
    if path.is_file():
        return json.loads(path.read_text(encoding="utf-8"))
    return {"mcpServers": {}}


def main() -> int:
    parser = argparse.ArgumentParser(description="Add target-mcp entry to Cursor mcp.json on Host")
    parser.add_argument("--host", help="Target VM IP or hostname (if omitted, placeholder <TARGET_IP>)")
    parser.add_argument("--port", type=int, default=DEFAULT_PORT)
    parser.add_argument("--path", default="/mcp")
    parser.add_argument(
        "--user",
        help="Windows username on Target VM (default: this PC's user — usually wrong for Host; pass VM user)",
    )
    parser.add_argument("--name", default="target", help="MCP server name in config")
    parser.add_argument(
        "--config",
        default=str(Path.home() / ".cursor" / "mcp.json"),
        help="Path to Cursor mcp.json",
    )
    parser.add_argument("--dry-run", action="store_true")
    args = parser.parse_args()

    vm_user = (args.user or getpass.getuser()).strip()
    token = token_from_username(vm_user)

    target_host = args.host or "<TARGET_IP>"
    url = f"http://{target_host}:{args.port}{args.path}"
    entry = {
        "url": url,
        "description": "Target MCP (debugged VM shell/sc)",
        "headers": {"Authorization": f"Bearer {token}"},
    }

    config_path = Path(args.config)
    config = load_cursor_config(config_path)
    config.setdefault("mcpServers", {})[args.name] = entry

    text = json.dumps(config, indent=2, ensure_ascii=False)
    if args.dry_run:
        print(text)
        return 0

    config_path.parent.mkdir(parents=True, exist_ok=True)
    config_path.write_text(text + "\n", encoding="utf-8")
    print(f"Updated {config_path}")
    print(f"  vm windows_user: {vm_user}")
    print(f"  target url: {url}")
    print(f"  TARGET_MCP_TOKEN={token}")
    if not args.host:
        print("  Fix <TARGET_IP> after VM starts (or use target_health)")
    if not args.user:
        print("  Note: token uses THIS machine's username; if VM user differs, re-run with --user <vm_user>")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
