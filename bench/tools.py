#!/usr/bin/env python3
"""Tool adapters: turn matrix.json command templates into argv lists.

A template is a list of tokens. Placeholders (``{dgm}``, ``{input}``,
``{archive}``, ``{outdir}``, ``{out}``, ``{level}``) are expanded per call.
A literal ``>`` token means "redirect stdout to the next token": the adapter
returns that path separately so the runner can open the file itself.
"""

from __future__ import annotations

import shlex
import shutil
from dataclasses import dataclass, field
from pathlib import Path

PLACEHOLDERS = ("dgm", "input", "archive", "outdir", "out", "level")


def split_command(text: str) -> list[str]:
    """Split a user-supplied command (e.g. --dgm "C:/tools/dgm.exe") into argv."""
    return shlex.split(text, posix=False)


@dataclass
class Tool:
    name: str
    kind: str
    config: str
    executable: str
    available: bool
    archive_suffix: str = ".bin"
    level: int | None = None
    templates: dict = field(default_factory=dict)
    version: str | None = None
    reason: str = ""

    def argv(self, operation: str, values: dict) -> tuple[list[str], str | None] | None:
        """Return (argv, stdout_path) for *operation*, or None if unsupported."""
        tokens = self.templates.get(operation)
        if not tokens:
            return None
        expanded = {key: values.get(key) for key in PLACEHOLDERS}
        if expanded.get("level") is None:
            expanded["level"] = self.level
        argv: list[str] = []
        stdout_path: str | None = None
        index = 0
        while index < len(tokens):
            token = tokens[index]
            if token == ">":
                if index + 1 >= len(tokens):
                    raise ValueError(f"{self.name}: '>' without a target in '{operation}' template")
                stdout_path = _expand(tokens[index + 1], expanded)
                break
            argv.append(_expand(token, expanded))
            index += 1
        return argv, stdout_path


def _expand(token: str, values: dict) -> str:
    try:
        return token.format_map(values)
    except KeyError as exc:
        raise ValueError(f"unknown placeholder {exc} in template token '{token}'") from None


def _probe_version(tool: Tool, dgm: str, timeout: float = 20.0) -> str | None:
    template = tool.templates.get("version")
    if not template:
        return None
    argv, _ = tool.argv("version", {"dgm": dgm})
    if not argv:
        return None
    import subprocess

    try:
        completed = subprocess.run(
            argv,
            capture_output=True,
            timeout=timeout,
            creationflags=subprocess.CREATE_NO_WINDOW if hasattr(subprocess, "CREATE_NO_WINDOW") else 0,
        )
    except (OSError, subprocess.TimeoutExpired):
        return None
    text = (completed.stdout or b"") + b"\n" + (completed.stderr or b"")
    for line in text.decode("utf-8", "replace").splitlines():
        line = line.strip()
        if line:
            return line[:160]
    return None


def resolve_tools(matrix: dict, dgm: str) -> list[Tool]:
    """Instantiate every tool in the matrix, marking unavailable ones."""
    resolved: list[Tool] = []
    for spec in matrix.get("tools", []):
        executable_spec = spec["executable"]
        if executable_spec == "{dgm}":
            executable = dgm
            available = Path(executable).is_file()
            reason = "" if available else f"dgm executable not found: {executable}"
        else:
            found = shutil.which(executable_spec)
            executable = found or executable_spec
            available = found is not None
            reason = "" if available else f"'{executable_spec}' not found in PATH"
        tool = Tool(
            name=spec["name"],
            kind=spec.get("kind", "external"),
            config=str(spec.get("config", "")),
            executable=executable,
            available=available,
            archive_suffix=spec.get("archive_suffix", ".bin"),
            level=spec.get("level"),
            templates=spec.get("templates", {}),
            reason=reason,
        )
        if available:
            tool.version = _probe_version(tool, dgm)
        resolved.append(tool)
    return resolved


def select_tools(tools: list[Tool], names: list[str] | None) -> list[Tool]:
    """Filter by name; unknown names raise. Order follows *names* when given."""
    if not names:
        return tools
    by_name = {tool.name: tool for tool in tools}
    unknown = [name for name in names if name not in by_name]
    if unknown:
        raise SystemExit(f"unknown tool(s): {', '.join(unknown)} (known: {', '.join(by_name)})")
    return [by_name[name] for name in names]


def shared_executable(tool: Tool, dgm_path: str) -> str:
    """Key used to reuse one spawn-overhead measurement across dgm configs."""
    if tool.kind == "dgm":
        return str(Path(dgm_path).resolve())
    return tool.executable
