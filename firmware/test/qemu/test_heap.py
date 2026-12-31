# SPDX-FileCopyrightText: 2026 Martin Hierholzer <martin.hierholzer@desy.de>
# SPDX-License-Identifier: GPL-3.0-only
"""Heap-loop: repeated connect/disconnect (and an aborted scp) asserting a
stable free heap and no session leak - REQ-003-07, NFR-000-06 (SPEC-012).

Every session end logs "session closed (<reason>), free heap: <n>" on UART0
after the session released its buffers; the test reads those figures from the
current run only (the log file is appended across runs and restarts)."""

import re
import subprocess

from conftest import ssh_args, ssh_run

DRIFT_LIMIT = 8192


def _free_heap(line: str) -> int:
    match = re.search(r"free heap: (\d+)", line)
    assert match, line
    return int(match.group(1))


def _session_end(qemu, reason: str = "exec", timeout: float = 60) -> int:
    """Wait for the next session-end line and return its free-heap figure."""
    line = qemu.wait_for(rf"session closed \({reason}\), free heap: \d+",
                         timeout=timeout)
    return _free_heap(line)


def test_heap_stability(qemu, client_key, images):
    mark = qemu.log_mark()

    def cycle() -> int:
        assert ssh_run(client_key, qemu.port, "status").returncode == 0
        return _session_end(qemu)

    baseline = cycle()  # warm-up session
    heaps = [cycle() for _ in range(10)]
    assert max(heaps) - min(heaps) < DRIFT_LIMIT, f"free heap drift: {heaps}"
    assert abs(max(heaps) - baseline) < DRIFT_LIMIT, (baseline, heaps)

    # An aborted scp: the client disappears mid-transfer, the device must
    # release the session and the OTA handle.
    v2_app, _ = images["v2"]
    proc = subprocess.Popen(
        ["scp", "-O", "-P", str(qemu.port), "-i", str(client_key),
         "-o", "StrictHostKeyChecking=accept-new", "-o", "LogLevel=ERROR",
         str(v2_app), "console@127.0.0.1:/firmware.bin"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
    )
    try:
        qemu.wait_for(r"scp receiving firmware\.bin", timeout=60)
    finally:
        proc.kill()
        proc.wait(timeout=10)
    _session_end(qemu, reason="scp-failed", timeout=120)

    # The device still serves and has recovered the aborted transfer's heap
    # (transient buffer growth is tolerated, a leak is not).
    after = cycle()
    assert abs(after - baseline) < DRIFT_LIMIT, (baseline, after)

    # Nothing beyond the current run's sessions was counted.
    assert len(re.findall(r"session closed", qemu.log_since(mark))) == 13


def test_heap_concurrent(qemu, client_key, images):
    """Concurrent heap loop (SPEC-012): a console bridge session stays active
    while command sessions connect and disconnect (status/fan and an aborted
    scp); the command-session figures do not drift and after the bridge ends
    the free heap is back at the pre-bridge baseline. Covers REQ-003-05,
    REQ-003-07, NFR-000-06."""
    mark = qemu.log_mark()

    def cycle(command: str = "status") -> int:
        assert ssh_run(client_key, qemu.port, command).returncode == 0
        return _session_end(qemu)

    baseline = cycle()  # warm-up before the bridge starts

    bridge = subprocess.Popen(
        ["ssh", *ssh_args(client_key, qemu.port),
         "console@127.0.0.1", "console"],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
    )
    try:
        qemu.wait_for(r"console session started", timeout=30)
        concurrent_baseline = cycle()

        heaps = [cycle("status" if i % 2 == 0 else "fan") for i in range(10)]
        assert max(heaps) - min(heaps) < DRIFT_LIMIT, f"free heap drift: {heaps}"
        assert abs(max(heaps) - concurrent_baseline) < DRIFT_LIMIT, \
            (concurrent_baseline, heaps)

        # An aborted scp while the bridge is active: the command slot frees
        # the OTA handle and the bridge stays untouched.
        v2_app, _ = images["v2"]
        scp = subprocess.Popen(
            ["scp", "-O", "-P", str(qemu.port), "-i", str(client_key),
             "-o", "StrictHostKeyChecking=accept-new", "-o", "LogLevel=ERROR",
             str(v2_app), "console@127.0.0.1:/firmware.bin"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        )
        try:
            qemu.wait_for(r"scp receiving firmware\.bin", timeout=60)
        finally:
            scp.kill()
            scp.wait(timeout=10)
        after_abort = _session_end(qemu, reason="scp-failed")
        assert abs(after_abort - concurrent_baseline) < DRIFT_LIMIT, \
            (concurrent_baseline, after_abort)
        assert bridge.poll() is None, "bridge session ended during commands"

        bridge.stdin.write(b"\x1d")
        bridge.stdin.flush()
        out, err = bridge.communicate(timeout=30)
        assert bridge.returncode == 0, err.decode(errors="replace")
        _session_end(qemu, reason="console")

        after_bridge = cycle()
        assert abs(after_bridge - baseline) < DRIFT_LIMIT, (baseline, after_bridge)
    finally:
        if bridge.poll() is None:
            bridge.kill()
            bridge.communicate()

    assert len(re.findall(r"session closed", qemu.log_since(mark))) == 15
