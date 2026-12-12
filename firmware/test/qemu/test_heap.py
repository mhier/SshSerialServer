"""Heap-loop: repeated connect/disconnect (and an aborted scp) asserting a
stable free heap and no session leak - REQ-003-07, NFR-000-06 (SPEC-012).

Every session end logs "session closed (<reason>), free heap: <n>" on UART0;
the test extracts those figures and checks that they do not drift."""

import re
import subprocess
import time

from conftest import ssh_run  # noqa: F401


def test_heap_stability(qemu, client_key, images):  # noqa: ARG001
    # Warm-up session.
    assert ssh_run(client_key, qemu.port, "status").returncode == 0

    # Repeated connect/disconnect cycles.
    for _ in range(10):
        assert ssh_run(client_key, qemu.port, "status").returncode == 0

    # An aborted scp: the OTA handle is released, the device stays alive.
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

    # Let the device log the aborted session's end.
    deadline = time.time() + 15
    heaps = []
    while time.time() < deadline:
        heaps = [int(m) for m in re.findall(r"free heap: (\d+)",
                                            qemu.log_path.read_text())]
        if len(heaps) >= 12:
            break
        time.sleep(1)

    assert len(heaps) >= 12, f"too few session-end logs: {len(heaps)}"
    # No growth across the cycles (allow noise, forbid a trend).
    assert max(heaps) - min(heaps) < 8192, f"free heap drift: {heaps}"
    # The device still serves after the aborted transfer.
    assert ssh_run(client_key, qemu.port, "status").returncode == 0