#!/usr/bin/env python3
"""SPEC-000 acceptance check: no heap in project code.

Fails (exit 1) if a firmware source uses new/delete/malloc/calloc/realloc/free
or an allocating standard container. Comments and string literals are
stripped first so prose cannot trip the check; a line that genuinely must use
one of the forbidden tokens is exempted by containing the marker
"heap-allow" in its original text (documented RAII exceptions, SPEC-000).
Line numbers are preserved in the stripped text.

Invoked from src/CMakeLists.txt at configure time (SPEC-001-08: the build
fails loudly)."""

import re
import sys
from pathlib import Path

PATTERNS = [
    # allocating standard containers (string_view is fine)
    re.compile(r"\bstd::(?!string_view\b)"
               r"(string|vector|map|list|set|multimap|multiset|deque|forward_list|"
               r"unordered_map|unordered_set|unordered_multimap|unordered_multiset|"
               r"basic_string)\b"),
    # C allocation functions
    re.compile(r"\b(malloc|calloc|realloc|free)\s*\("),
    # new / delete expressions
    re.compile(r"\bnew\s+[A-Za-z_(]"),
    re.compile(r"\bdelete\s*[\[(]"),
]


def strip_comments_and_strings(text: str) -> str:
    out = []
    i = 0
    n = len(text)
    while i < n:
        c = text[i]
        if c == "/" and i + 1 < n and text[i + 1] == "*":
            i += 2
            while i < n:
                if text[i] == "*" and i + 1 < n and text[i + 1] == "/":
                    i += 2
                    break
                if text[i] == "\n":
                    out.append("\n")
                i += 1
            continue
        if c == "/" and i + 1 < n and text[i + 1] == "/":
            j = text.find("\n", i)
            if j < 0:
                break
            i = j
            continue
        if c in "\"'":
            quote = c
            i += 1
            newlines = 0
            while i < n:
                if text[i] == "\\":
                    if i + 1 < n and text[i + 1] == "\n":
                        newlines += 1
                    i += 2
                    continue
                if text[i] == quote:
                    i += 1
                    break
                if text[i] == "\n":  # unterminated (raw continuation) - stop
                    break
                i += 1
            out.append('""')  # replace the literal with an empty one
            out.append("\n" * newlines)
            continue
        out.append(c)
        i += 1
    return "".join(out)


def main() -> int:
    root = Path(sys.argv[1])
    targets = sorted(list(root.glob("src/*.cpp")) + list(root.glob("src/*.hpp")) +
                     list(root.glob("header/*.hpp")))
    violations = 0
    for path in targets:
        text = path.read_text(encoding="utf-8", errors="replace")
        original_lines = text.splitlines()
        stripped = strip_comments_and_strings(text)
        for lineno, line in enumerate(stripped.splitlines(), start=1):
            original = original_lines[lineno - 1] if lineno <= len(original_lines) else ""
            if "heap-allow" in original:
                continue
            for pattern in PATTERNS:
                m = pattern.search(line)
                if m:
                    print(f"{path}:{lineno}: heap use forbidden (SPEC-000): "
                          f"{m.group(0)!r} in: {line.strip()}", file=sys.stderr)
                    violations += 1
                    break
    if violations:
        print(f"check_no_heap: {violations} violation(s)", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
