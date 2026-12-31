#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Martin Hierholzer <martin.hierholzer@desy.de>
# SPDX-License-Identifier: GPL-3.0-only
"""QEMU test registry parity check (SPEC-001-10 step 9).

Fails (exit 1) if a pytest test function in test/qemu/test_*.py has no entry
in the CMake QEMU test registry, or if a registry entry names a test function
that no longer exists. The qemu-images fixture setup is registered as a whole
file and covers the test functions of test_prepare.py.

Invoked from cmake/fw_tests.cmake at configure time."""

import ast
import re
import sys
from pathlib import Path

FIXTURE_SETUP_FILE = "test_prepare.py"
REGISTRY_RE = re.compile(
    r'_fw_add_qemu_test\(\s*([^\s")]+)\s+"([^"]+)"\s*\)')
SETUP_TEST_RE = re.compile(
    r'add_test\(\s*NAME\s+qemu-images\b[^)]*test_prepare\.py', re.DOTALL)


def _is_fixture(node: ast.FunctionDef) -> bool:
    for decorator in node.decorator_list:
        target = decorator.func if isinstance(decorator, ast.Call) else decorator
        if isinstance(target, ast.Attribute):
            name = target.attr
        elif isinstance(target, ast.Name):
            name = target.id
        else:
            continue
        if name == "fixture":
            return True
    return False


def _discover_tests(test_dir: Path) -> dict[str, set[str]]:
    tests: dict[str, set[str]] = {}
    for path in sorted(test_dir.glob("test_*.py")):
        tree = ast.parse(path.read_text(encoding="utf-8"), filename=str(path))
        names = {
            node.name
            for node in tree.body
            if isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef))
            and node.name.startswith("test_")
            and not _is_fixture(node)
        }
        tests[path.name] = names
    return tests


def _read_registry(cmake_file: Path) -> tuple[set[str], bool]:
    text = "\n".join(
        line.split("#", 1)[0] for line in
        cmake_file.read_text(encoding="utf-8").splitlines())
    nodes = set()
    for match in REGISTRY_RE.finditer(text):
        node = match.group(2)
        if "::" not in node:
            print(f"{cmake_file}: registry node {node!r} is not a pytest "
                  f"node id", file=sys.stderr)
            continue
        nodes.add(node)
    return nodes, bool(SETUP_TEST_RE.search(text))


def main() -> int:
    if len(sys.argv) != 3:
        print("usage: check_qemu_test_registry.py <test-dir> "
              "<fw_tests.cmake>", file=sys.stderr)
        return 2
    test_dir = Path(sys.argv[1])
    cmake_file = Path(sys.argv[2])

    discovered = _discover_tests(test_dir)
    registered, has_setup_test = _read_registry(cmake_file)

    if FIXTURE_SETUP_FILE in discovered:
        if has_setup_test:
            registered |= {f"{FIXTURE_SETUP_FILE}::{name}"
                           for name in discovered[FIXTURE_SETUP_FILE]}
        else:
            print(f"{cmake_file}: missing the qemu-images setup test for "
                  f"{FIXTURE_SETUP_FILE}", file=sys.stderr)

    expected = {
        f"{filename}::{name}"
        for filename, names in discovered.items() for name in names
    }
    missing = sorted(expected - registered)
    unknown = sorted(registered - expected)
    for node in missing:
        print(f"{test_dir}: QEMU test {node} is not registered in "
              f"{cmake_file}", file=sys.stderr)
    for node in unknown:
        print(f"{cmake_file}: registry entry {node} has no test function in "
              f"{test_dir}", file=sys.stderr)
    if missing or unknown or (FIXTURE_SETUP_FILE in discovered
                              and not has_setup_test):
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
