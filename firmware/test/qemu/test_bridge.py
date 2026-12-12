"""QEMU-09 (serial-bridge logic) and QEMU-11 (history replay) - SPEC-012.

The stub transport (CONFIG_APP_QEMU_TEST=y) is fed by the qemu_uart_feed exec
command (the documented fallback path, REQ-008-06). Note: with the
single-session model, bytes cannot be injected while a console session runs
(qemu_uart_feed needs its own exec connection), so "live" delivery during a
session is verified indirectly: the reader task forwards whatever the stub
holds at attach time through the history replay.
"""

import subprocess

from conftest import ssh_run  # noqa: F401


def feed(client_key, port, data: bytes):  # noqa: ANN001, ANN202
    hex_data = data.hex()
    result = ssh_run(client_key, port, f"qemu_uart_feed {hex_data}")
    assert result.returncode == 0, result.stderr
    return result


def test_bridge_round_trip(qemu, client_key):  # noqa: ARG001
    """QEMU-09: the stub transport feeds the bridge; assert a byte-exact
    round trip over the SSH channel and clean Ctrl-] termination.
    Covers REQ-008-02/04/06."""
    payload = b"hello from the pi\r\n[  OK  ] boot\n\x1b[2Jline without LF"
    feed(client_key, qemu.port, payload)

    # console: the fed bytes arrive (replay), then the session stays open
    # until the escape. Send Ctrl-] on the channel's stdin.
    proc = subprocess.Popen(
        ["ssh", "-p", str(qemu.port), "-i", str(client_key),
         "-o", "UserKnownHostsFile=" + str(qemu.log_path.parent / "known_hosts"),
         "-o", "StrictHostKeyChecking=accept-new", "-o", "LogLevel=ERROR",
         f"console@127.0.0.1", "console"],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
    )
    import time
    time.sleep(3)  # let the replay arrive
    proc.stdin.write(b"\x1d")  # Ctrl-]
    proc.stdin.flush()
    try:
        out, err = proc.communicate(timeout=30)
    except subprocess.TimeoutExpired:
        proc.kill()
        out, err = proc.communicate()
        raise AssertionError("console session did not end on Ctrl-]")
    assert proc.returncode == 0, err.decode(errors="replace")
    assert payload in out, "bridged bytes are not byte-exact"


def test_history_replay(qemu, client_key):  # noqa: ARG001
    """QEMU-11: feed synthetic Pi bytes before any session exists -> console
    -> the fed bytes arrive first; feed more than the buffer holds -> only
    the newest lines are replayed. Covers REQ-008-07/08."""
    # More than the 4096-byte history budget: only the newest lines survive.
    payload = b""
    for i in range(400):
        payload += f"line {i:03d} some pi output\n".encode()
    assert len(payload) > 4096
    feed(client_key, qemu.port, payload)

    proc = subprocess.Popen(
        ["ssh", "-p", str(qemu.port), "-i", str(client_key),
         "-o", "UserKnownHostsFile=" + str(qemu.log_path.parent / "known_hosts"),
         "-o", "StrictHostKeyChecking=accept-new", "-o", "LogLevel=ERROR",
         "console@127.0.0.1", "console"],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
    )
    import time
    time.sleep(3)
    proc.stdin.write(b"\x1d")
    proc.stdin.flush()
    out, err = proc.communicate(timeout=30)
    text = out.decode(errors="replace")
    # The oldest lines were dropped; the newest ones are present, in order.
    assert "line 399" in text
    assert "line 000" not in text
    assert text.index("line 390") < text.index("line 399")


def test_history_disabled_blank_start(images, client_key):  # noqa: ARG001
    """QEMU-11 (second half): a CONFIG_APP_RPI_HISTORY_ENABLE=n build starts
    console blank (degraded mode, REQ-008-08)."""
    import shutil
    import subprocess as sp

    from conftest import QemuDevice, RUN_DIR, make_flash_image

    flash = RUN_DIR / "flash-nohist.bin"
    shutil.copyfile(make_flash_image(images, "nohist", RUN_DIR / "flash-nh-base.bin"),
                    flash)
    dev = QemuDevice(flash, "nohist")
    dev.boot()

    # Feeding is a no-op without the reader task; console must start blank:
    # the first bytes received are only what the (empty) transport delivers.
    proc = sp.Popen(
        ["ssh", "-p", str(dev.port), "-i", str(client_key),
         "-o", "UserKnownHostsFile=" + str(RUN_DIR / "known_hosts"),
         "-o", "StrictHostKeyChecking=accept-new", "-o", "LogLevel=ERROR",
         "console@127.0.0.1", "console"],
        stdin=sp.PIPE, stdout=sp.PIPE, stderr=sp.PIPE,
    )
    import time
    time.sleep(2)
    proc.stdin.write(b"\x1d")
    proc.stdin.flush()
    out, err = proc.communicate(timeout=30)
    assert proc.returncode == 0, err.decode(errors="replace")
    assert out == b"", "console must start blank with history disabled"
    dev.stop()