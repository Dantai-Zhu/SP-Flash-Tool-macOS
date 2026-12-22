#!/usr/bin/env python3
"""Static API-surface check for the macOS CoreCompat port.

Reads the 5.2404 API header and CoreCompat.cpp as text; it never compiles or
loads the application.  Verifies the counts and missing-name list recorded in
docs/api_surface_audit.txt.
"""

from __future__ import annotations

import re
import sys
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
HEADER = ROOT / "source/BootRom/flashtool_api.h"
SOURCE = ROOT / "source/CoreCompat/CoreCompat.cpp"
AUDIT = ROOT / "docs/api_surface_audit.txt"


def without_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    return re.sub(r"//[^\n]*", "", text)


def declared_names(text: str) -> set[str]:
    names: set[str] = set()
    for chunk in without_comments(text).split("LIBEXPORT")[1:]:
        statement = chunk.split(";", 1)[0]
        matches = re.findall(r"\b(FlashTool_[A-Za-z0-9_]+)\s*\(", statement)
        if matches:
            names.add(matches[-1])
    return names


def defined_names(text: str) -> set[str]:
    # All CoreCompat definitions start at column zero and end in '('.
    return set(
        re.findall(
            r"(?m)^[^;\n{}]*\b(FlashTool_[A-Za-z0-9_]+)\s*\(",
            without_comments(text),
        )
    )


def main() -> int:
    declared = declared_names(HEADER.read_text(encoding="utf-8"))
    defined = defined_names(SOURCE.read_text(encoding="utf-8"))
    undefined_declared = defined - declared
    missing = declared - defined

    print(f"declared={len(declared)} defined_in_CoreCompat_source={len(defined)} missing={len(missing)}")
    print(f"defined_but_not_declared={len(undefined_declared)}")
    if undefined_declared:
        print("  " + "\n  ".join(sorted(undefined_declared)))
        return 1

    audit = AUDIT.read_text(encoding="utf-8")
    expected_counts = (
        f"declared_unique={len(declared)} "
        f"defined_in_CoreCompat_source={len(defined)} "
        f"still_without_definition={len(missing)}"
    )
    if expected_counts not in audit:
        print(f"counts stale in {AUDIT.name}; expected: {expected_counts}")
        return 1

    marker = re.search(r"SOURCE_STILL_MISSING_AFTER_ROUND\d+:", audit)
    if not marker:
        print(f"missing list marker not found in {AUDIT.name}")
        return 1
    listed = set(
        re.findall(
            r"(?m)^\s+(FlashTool_[A-Za-z0-9_]+)\s*$",
            audit[marker.end():],
        )
    )
    if listed != missing:
        print(f"missing list mismatch in {AUDIT.name}")
        print("  documented-only: " + ", ".join(sorted(listed - missing)))
        print("  source-only: " + ", ".join(sorted(missing - listed)))
        return 1

    print("api_surface_audit.txt matches source (static check only; no build performed)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
