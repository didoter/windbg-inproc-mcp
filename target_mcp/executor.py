"""Subprocess execution with timeout and output limits."""
from __future__ import annotations

import logging
import subprocess
import time
from dataclasses import dataclass
from typing import Literal

from config import DEFAULT_TIMEOUT_MS, MAX_OUTPUT_CHARS, MAX_TIMEOUT_MS
from security import SecurityError, validate_shell_command

logger = logging.getLogger(__name__)


@dataclass
class ExecResult:
    command: str
    exit_code: int
    stdout: str
    stderr: str
    timed_out: bool
    duration_ms: int

    def as_text(self) -> str:
        parts = [
            f"exit_code={self.exit_code}",
            f"timed_out={self.timed_out}",
            f"duration_ms={self.duration_ms}",
        ]
        if self.stdout:
            parts.append(f"--- stdout ---\n{self.stdout}")
        if self.stderr:
            parts.append(f"--- stderr ---\n{self.stderr}")
        return "\n".join(parts)


def _clamp_timeout(timeout_ms: int | None) -> int:
    ms = DEFAULT_TIMEOUT_MS if timeout_ms is None else int(timeout_ms)
    return max(1_000, min(ms, MAX_TIMEOUT_MS))


def _truncate(text: str) -> str:
    if len(text) <= MAX_OUTPUT_CHARS:
        return text
    return text[:MAX_OUTPUT_CHARS] + f"\n... [truncated, total {len(text)} chars]"


def run_process(
    args: list[str],
    *,
    shell: bool = False,
    timeout_ms: int | None = None,
    cwd: str | None = None,
    log_label: str | None = None,
) -> ExecResult:
    timeout_s = _clamp_timeout(timeout_ms) / 1000.0
    label = log_label or " ".join(args)
    logger.info("EXEC start: %s", label)
    started = time.perf_counter()
    timed_out = False
    try:
        proc = subprocess.run(
            args,
            shell=shell,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=timeout_s,
            cwd=cwd,
        )
        exit_code = proc.returncode
        stdout = _truncate(proc.stdout or "")
        stderr = _truncate(proc.stderr or "")
    except subprocess.TimeoutExpired as exc:
        timed_out = True
        exit_code = -1
        stdout = _truncate(exc.stdout or "") if exc.stdout else ""
        stderr = _truncate(exc.stderr or "") if exc.stderr else ""
        stderr = (stderr + "\n[timeout]").strip()
    duration_ms = int((time.perf_counter() - started) * 1000)
    logger.info("EXEC done: %s exit=%s ms=%s", label, exit_code, duration_ms)
    return ExecResult(
        command=label,
        exit_code=exit_code,
        stdout=stdout,
        stderr=stderr,
        timed_out=timed_out,
        duration_ms=duration_ms,
    )


def run_cmd(command: str, *, timeout_ms: int | None = None, cwd: str | None = None) -> ExecResult:
    validate_shell_command(command)
    return run_process(
        ["cmd.exe", "/c", command],
        timeout_ms=timeout_ms,
        cwd=cwd,
        log_label=command,
    )


def run_powershell(script: str, *, timeout_ms: int | None = None, cwd: str | None = None) -> ExecResult:
    validate_shell_command(script)
    return run_process(
        [
            "powershell.exe",
            "-NoProfile",
            "-NonInteractive",
            "-ExecutionPolicy",
            "Bypass",
            "-Command",
            script,
        ],
        timeout_ms=timeout_ms,
        cwd=cwd,
        log_label=script[:200],
    )


def sc_command(
    action: str,
    service_name: str,
    *,
    bin_path: str = "",
    display_name: str = "",
    start_type: str = "demand",
    timeout_ms: int | None = None,
) -> ExecResult:
    action = action.lower().strip()
    name = service_name.strip()
    if not name:
        raise SecurityError("service_name is required")
    if any(c in name for c in ";&|<>\"'"):
        raise SecurityError("Invalid characters in service_name")

    # sc.exe syntax varies by action
    if action == "query":
        cmd = f'sc.exe query "{name}"'
    elif action == "stop":
        cmd = f'sc.exe stop "{name}"'
    elif action == "start":
        cmd = f'sc.exe start "{name}"'
    elif action == "delete":
        cmd = f'sc.exe delete "{name}"'
    elif action == "create":
        if not bin_path.strip():
            raise SecurityError("bin_path is required for sc create")
        display = display_name or name
        cmd = (
            f'sc.exe create "{name}" type= kernel start= {start_type} '
            f'error= normal binPath= "{bin_path}" DisplayName= "{display}"'
        )
    else:
        raise SecurityError(f"Unsupported sc action: {action}")

    validate_shell_command(cmd)
    return run_cmd(cmd, timeout_ms=timeout_ms)


def run_sequence_item(
    item_type: Literal["cmd", "powershell", "sc"],
    payload: str,
    *,
    timeout_ms: int | None = None,
    sc_action: str | None = None,
    service_name: str | None = None,
) -> ExecResult:
    if item_type == "cmd":
        return run_cmd(payload, timeout_ms=timeout_ms)
    if item_type == "powershell":
        return run_powershell(payload, timeout_ms=timeout_ms)
    if item_type == "sc":
        if not sc_action or not service_name:
            raise SecurityError("sc sequence items require sc_action and service_name")
        return sc_command(sc_action, service_name, timeout_ms=timeout_ms)  # type: ignore[arg-type]
    raise SecurityError(f"Unknown sequence item type: {item_type}")
