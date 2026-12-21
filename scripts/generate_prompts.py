#!/usr/bin/env python3

from __future__ import annotations

import argparse
from pathlib import Path

from _codegen import _normalize, _raw_cpp_string, _write_if_changed

PROMPT_NAMES: tuple[str, ...] = (
    "system",
    "subagent",
    "subagent_research",
    "subagent_build",
    "title",
    "compaction",
    "make_skill",
    "review",
    "review_plan",
    "handoff",
)


def _render(prompts: dict[str, str]) -> str:
    lines = [
        "#include <string_view>",
        "",
        "namespace imza::prompts_detail {",
        "",
    ]
    for name in PROMPT_NAMES:
        lines.append(
            f"constexpr std::string_view {name.upper()} "
            f"= {_raw_cpp_string(_normalize(prompts[name]))};"
        )
    lines.extend(["", "} // namespace imza::prompts_detail", ""])
    return "\n".join(lines)


def _render_embedded(
    name: str, namespace: str, path: Path, *, inline: bool = False
) -> str:
    storage = "inline constexpr" if inline else "constexpr"
    return "\n".join([
        "#include <string_view>",
        "",
        f"namespace {namespace} {{",
        "",
        f"{storage} std::string_view {name} "
        f"= {_raw_cpp_string(_normalize(path.read_text(encoding='utf-8')))};",
        "",
        f"}} // namespace {namespace}",
        "",
    ])


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--source", type=Path, required=True)
    parser.add_argument("--banner", type=Path, required=True)
    parser.add_argument("--catalog", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()

    prompts: dict[str, str] = {}
    for name in PROMPT_NAMES:
        path = args.source / f"{name}.md"
        if not path.is_file():
            parser.error(f"prompt source is missing: {path}")
        prompts[name] = path.read_text(encoding="utf-8")
    _write_if_changed(args.output / "prompt_defaults.inc", _render(prompts))

    _write_if_changed(
        args.output / "banner.inc",
        _render_embedded("BANNER", "imza::ui_detail", args.banner))
    _write_if_changed(
        args.output / "mcp_catalog.inc",
        _render_embedded(
            "EMBEDDED_MCP_CATALOG", "imza", args.catalog, inline=True))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
