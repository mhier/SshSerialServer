"""Heap-loop: repeated connect/disconnect (and an aborted scp) asserting a
stable free heap and no session leak - REQ-003-07, NFR-000-06 (SPEC-012).

Every session end logs "session closed (<reason>), free heap: <n>" on UART0
after the session released its buffers; the test reads those figures from the
current run only (the log file is appended across runs and restarts)."""

import re
import subprocess
import time

from conftest import ssh_run

DRIFT_LIMIT = 8192


def _free_heap(line: str) -> int:
    match = re.search(r"free heap: (\d+)", line)
    assert match, line
    return int(match.group(1))


def _session_end(qemu, reason: str = "exec") -> int:
    """Wait for the next session-end line and return its free-heap figure."""
    line = qemu.wait_for(rf"session closed \({reason}\), free heap: \d+")
    return _free_heap(line)


def test_heap_stability(qemu, client_key, images):  # noqa: ARG001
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
    time.sleep(2)
    proc.kill()
    proc.wait(timeout=10)
    _session_end(qemu, reason="scp-failed")

    # The device still serves and has recovered the aborted transfer's heap
    # (transient buffer growth is tolerated, a leak is not).
    after = cycle()
    assert abs(after - baseline) < DRIFT_LIMIT, (baseline, after)

    # Nothing beyond the current run's sessions was counted.
    assert len(re.findall(r"session closed", qemu.log_since(mark))) == 13
