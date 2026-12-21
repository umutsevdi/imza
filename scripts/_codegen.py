"""Shared helpers for Imza's build-time code generators.

A private module, not an entry point: the generators in this directory
import it, nothing else does.
"""

from __future__ import annotations

import hashlib
from pathlib import Path


def _cpp_string(value: str) -> str:
    escaped = (
        value.replace("\\", "\\\\")
        .replace('"', '\\"')
        .replace("\n", "\\n")
        .replace("\r", "\\r")
        .replace("\t", "\\t")
    )
    return f'"{escaped}"'


def _raw_cpp_string(value: str) -> str:
    digest = hashlib.sha256(value.encode("utf-8")).hexdigest()[:8]
    delimiter = f"imza_{digest}"
    if f'){delimiter}"' in value:
        raise ValueError("Unable to construct a safe raw C++ string delimiter")
    return f'R"{delimiter}({value}){delimiter}"'


def _normalize(text: str) -> str:
    return text.rstrip("\n\r \t")


def _write_if_changed(path: Path, content: str) -> None:
    if path.is_file() and path.read_text(encoding="utf-8") == content:
        return
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(content, encoding="utf-8")
