@echo off
REM Start Target MCP on the debugged VM (requests Administrator UAC if needed).
cd /d "%~dp0"
where py >nul 2>&1 && py -3 target_mcp.py %* || python target_mcp.py %*
