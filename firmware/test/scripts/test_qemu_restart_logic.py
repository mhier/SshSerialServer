# SPDX-FileCopyrightText: 2026 Martin Hierholzer <martin.hierholzer@desy.de>
# SPDX-License-Identifier: GPL-3.0-only
"""Fast logic checks for the QEMU restart/fallback harness (SPEC-012)."""

import sys
import threading
from pathlib import Path
from types import SimpleNamespace

import pytest

QEMU_DIR = Path(__file__).resolve().parents[1] / "qemu"
sys.path.insert(0, str(QEMU_DIR))

import conftest  # noqa: E402


class _FakeDevice:
    def __init__(self, *, unfinished=False, first_failure=None,
                 fallback_failure=None, fallback_log="fallback boot\n"):
        self._cond = threading.Condition()
        self._lines = []
        self.unfinished = unfinished
        self.first_failure = first_failure
        self.fallback_failure = fallback_failure
        self.fallback_log = fallback_log
        self.calls = []

    def wait_for(self, pattern, timeout=conftest.BOOT_TIMEOUT_S,
                 watch_crash=False):
        self.calls.append(("wait_for", pattern, timeout, watch_crash))
        if self.first_failure is not None:
            raise self.first_failure
        return pattern

    def _emulated_reset_unfinished(self):
        self.calls.append(("_emulated_reset_unfinished",))
        return self.unfinished

    def log_mark(self):
        self.calls.append(("log_mark",))
        return 7

    def power_cycle(self, timeout=conftest.BOOT_TIMEOUT_S):
        self.calls.append(("power_cycle", timeout))

    def wait_for_log(self, mark, pattern, count=1,
                     timeout=conftest.BOOT_TIMEOUT_S, watch_crash=False):
        self.calls.append(
            ("wait_for_log", mark, pattern, count, timeout, watch_crash))
        if self.fallback_failure is not None:
            raise self.fallback_failure
        return [pattern]

    def log_since(self, mark):
        self.calls.append(("log_since", mark))
        return self.fallback_log


def _reset_checker(lines):
    return SimpleNamespace(_cond=threading.Condition(), _lines=list(lines))


def test_emulated_reset_unfinished_classifies_reset_cause():
    check = conftest.QemuDevice._emulated_reset_unfinished
    assert check(_reset_checker([
        "rst:0x1 (POWERON_RESET)\n",
        "boot complete\n",
    ])) is False
    assert check(_reset_checker([
        "boot complete\n",
        "rst:0xc (SW_CPU_RESET)\n",
        "partition table\n",
    ])) is True
    assert check(_reset_checker([
        "rst:0xc (SW_CPU_RESET)\n",
        "boot complete\n",
    ])) is False
    assert check(_reset_checker([])) is False


def test_wait_after_restart_does_not_mask_ordinary_failure():
    failure = pytest.fail.Exception("timeout waiting for pattern")
    dev = _FakeDevice(unfinished=False, first_failure=failure)
    try:
        conftest.wait_after_restart(dev, "expected line", timeout=5)
        raise AssertionError("ordinary failure was swallowed")
    except pytest.fail.Exception as exc:
        assert exc is failure
    assert not any(call[0] == "power_cycle" for call in dev.calls)


def test_wait_after_restart_rewait_forwards_timeout():
    dev = _FakeDevice(unfinished=True,
                      first_failure=pytest.fail.Exception("timeout"))
    conftest.wait_after_restart(dev, "expected line", timeout=17)
    assert ("power_cycle", 17) in dev.calls
    assert ("wait_for_log", 7, "expected line", 1, 17, True) in dev.calls


def test_wait_after_restart_reports_missing_fallback_pattern():
    dev = _FakeDevice(
        unfinished=True,
        first_failure=pytest.fail.Exception("timeout"),
        fallback_failure=pytest.fail.Exception("timeout"),
        fallback_log="v1 boot complete\n",
    )
    try:
        conftest.wait_after_restart(dev, "health marking DISABLED",
                                    timeout=9)
        raise AssertionError("missing fallback pattern was swallowed")
    except conftest.FallbackBootMissed as exc:
        assert isinstance(exc, pytest.fail.Exception)
        assert exc.pattern == "health marking DISABLED"
        assert "v1 boot complete" in exc.log
    assert ("log_since", 7) in dev.calls


def test_wait_after_restart_propagates_fallback_crash():
    crash = conftest.QemuCrash("fallback boot panicked")
    dev = _FakeDevice(
        unfinished=True,
        first_failure=pytest.fail.Exception("timeout"),
        fallback_failure=crash,
    )
    try:
        conftest.wait_after_restart(dev, "expected line", timeout=9)
        raise AssertionError("fallback crash was swallowed")
    except conftest.QemuCrash as exc:
        assert exc is crash


def test_wait_boot_after_restart_forwards_timeout():
    failure = pytest.fail.Exception("timeout")
    dev = _FakeDevice(unfinished=True, first_failure=failure)
    conftest.QemuDevice.wait_boot_after_restart(dev, timeout=23)
    assert ("wait_for", "boot complete", 23, True) in dev.calls
    assert ("power_cycle", 23) in dev.calls
