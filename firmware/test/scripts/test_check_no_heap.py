# SPDX-FileCopyrightText: 2026 Martin Hierholzer <martin.hierholzer@desy.de>
# SPDX-License-Identifier: GPL-3.0-only
"""Regression tests for scripts/check_no_heap.py."""

import subprocess
import sys
from pathlib import Path

SCRIPT = Path(__file__).resolve().parents[2] / "scripts" / "check_no_heap.py"


def run_check(tmp_path, source):
    (tmp_path / "src").mkdir()
    (tmp_path / "src" / "sample.cpp").write_text(source, encoding="utf-8")
    return subprocess.run(
        [sys.executable, str(SCRIPT), str(tmp_path)],
        capture_output=True,
        text=True,
    )


def test_comment_marker_exempts_line(tmp_path):
    result = run_check(
        tmp_path,
        "void f() { (void)malloc(4); }  // heap-allow: documented exception\n",
    )
    assert result.returncode == 0, result.stderr
    assert result.stderr == ""


def test_block_comment_marker_exempts_line(tmp_path):
    result = run_check(
        tmp_path,
        "/* heap-allow: documented exception */ void f() { (void)malloc(4); }\n",
    )
    assert result.returncode == 0, result.stderr
    assert result.stderr == ""


def test_unmarked_line_is_reported(tmp_path):
    result = run_check(tmp_path, "void f() { (void)malloc(4); }\n")
    assert result.returncode == 1
    assert "sample.cpp:1:" in result.stderr


def test_block_comment_preserves_line_numbers(tmp_path):
    source = (
        "int a;\n"
        "/* multi\n"
        "   line\n"
        "   comment */\n"
        "void f() { (void)malloc(4); }\n"
    )
    result = run_check(tmp_path, source)
    assert result.returncode == 1
    assert "sample.cpp:5:" in result.stderr


def test_line_comment_preserves_line_numbers(tmp_path):
    source = (
        "int a;\n"
        "// single line comment\n"
        "void f() { (void)malloc(4); }\n"
    )
    result = run_check(tmp_path, source)
    assert result.returncode == 1
    assert "sample.cpp:3:" in result.stderr


def test_string_literal_marker_does_not_exempt_line(tmp_path):
    source = (
        "void f() { (void)malloc(4); }\n"
        'const char *marker = "heap-allow";\n'
    )
    result = run_check(tmp_path, source)
    assert result.returncode == 1
    assert "sample.cpp:1:" in result.stderr


def test_string_literal_marker_on_same_line_does_not_exempt(tmp_path):
    source = (
        'const char *marker = "heap-allow"; '
        "void f() { (void)malloc(4); }\n"
    )
    result = run_check(tmp_path, source)
    assert result.returncode == 1
    assert "sample.cpp:1:" in result.stderr


def test_unterminated_block_comment_at_eof(tmp_path):
    source = (
        "void f() { (void)malloc(4); }\n"
        "/* heap-allow: documented exception\n"
    )
    result = run_check(tmp_path, source)
    assert result.returncode == 1
    assert "sample.cpp:1:" in result.stderr
