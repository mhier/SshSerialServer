# SPDX-FileCopyrightText: 2026 Martin Hierholzer <martin.hierholzer@desy.de>
# SPDX-License-Identifier: GPL-3.0-only
"""QEMU-09 (serial-bridge logic) and QEMU-11 (history replay) - SPEC-012.

The stub transport (CONFIG_APP_QEMU_TEST=y) is fed by the qemu_uart_feed exec
command and its UART2 TX is drained by the qemu_uart_tx exec command (the
documented fallback path, REQ-008-06). Note: with the single-session model,
bytes cannot be injected while a console session runs (qemu_uart_feed needs
its own exec connection), so "live" delivery during a session is verified
indirectly: the reader task forwards whatever the stub holds at attach time
through the history replay.
"""

import subprocess

from conftest import ssh_args, ssh_run  # noqa: F401

# An exec command is limited to CONFIG_APP_SSH_CMD_MAX_LEN (512) bytes; each
# fed chunk stays well below it after the hex expansion (2 chars per byte).
FEED_CHUNK_BYTES = 240


def feed(client_key, port, data: bytes):  # noqa: ANN001, ANN202
    """Feed the stub transport in chunks the exec command limit can carry."""
    for start in range(0, len(data), FEED_CHUNK_BYTES):
        hex_data = data[start:start + FEED_CHUNK_BYTES].hex()
        result = ssh_run(client_key, port, f"qemu_uart_feed {hex_data}")
        assert result.returncode == 0, result.stderr
    return None


def drain_tx(client_key, port):  # noqa: ANN001, ANN202
    """Drain the stub transport's UART2 TX bytes (up to 64 per call)."""
    result = ssh_run(client_key, port, "qemu_uart_tx")
    assert result.returncode == 0, result.stderr
    line = result.stdout.rstrip("\r\n")
    assert line.startswith("tx: "), result.stdout
    return bytes.fromhex(line[4:])


def test_bridge_round_trip(qemu, client_key):  # noqa: ARG001
    """QEMU-09: the stub transport feeds the bridge; assert a byte-exact
    round trip over the SSH channel and clean Ctrl-] termination.
    Covers REQ-008-02/04/06."""
    payload = b"hello from the pi\r\n[  OK  ] boot\n\x1b[2Jline without LF"
    feed(client_key, qemu.port, payload)

    # console: the fed bytes arrive (replay), then the session stays open
    # until the escape. Send normal bytes (including Ctrl-C) first: channel
    # input must not end the session (the data event is not a connection
    # error; Ctrl-C belongs to the Pi, only Ctrl-] escapes).
    proc = subprocess.Popen(
        ["ssh", *ssh_args(client_key, qemu.port),
         f"console@127.0.0.1", "console"],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
    )
    import time
    time.sleep(3)  # let the replay arrive
    proc.stdin.write(b"hello \x03 to the pi\r\n")
    proc.stdin.flush()
    time.sleep(0.5)
    assert proc.poll() is None, "console session ended on normal channel input"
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
    qemu.wait_for(r"bridge closed \(escape\)", timeout=30)


def test_shell_console(qemu, client_key):  # noqa: ARG001
    """QEMU-09: an interactive login (shell request with PTY, no exec command)
    opens the console bridge without `-t`. Covers REQ-005-01, REQ-003-04,
    REQ-008-02."""
    payload = b"shell login replay\r\n"
    feed(client_key, qemu.port, payload)

    proc = subprocess.Popen(
        ["ssh", "-tt", *ssh_args(client_key, qemu.port),
         "console@127.0.0.1"],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
    )
    import time
    time.sleep(3)  # let the replay arrive
    assert proc.poll() is None, "interactive login session ended early"
    proc.stdin.write(b"\x03")  # Ctrl-C belongs to the Pi, not the bridge
    proc.stdin.write(b"\x1d")  # Ctrl-]
    proc.stdin.flush()
    try:
        out, err = proc.communicate(timeout=30)
    except subprocess.TimeoutExpired:
        proc.kill()
        out, err = proc.communicate()
        raise AssertionError("interactive console session did not end on Ctrl-]")
    assert proc.returncode == 0, err.decode(errors="replace")
    assert payload in out, "replayed bytes missing in the interactive session"
    qemu.wait_for(r"bridge closed \(escape\)", timeout=30)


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
        ["ssh", *ssh_args(client_key, qemu.port),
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
    import subprocess as sp

    from conftest import QemuDevice, RUN_DIR, make_flash_image

    flash = RUN_DIR / "flash-nohist.bin"
    make_flash_image(images, "nohist", flash)
    dev = QemuDevice(flash, "nohist")
    dev.boot()

    # Feeding is a no-op without the reader task; console must start blank:
    # the first bytes received are only what the (empty) transport delivers.
    proc = sp.Popen(
        ["ssh", *ssh_args(client_key, dev.port),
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

def test_bridge_input_before_escape(qemu, client_key):  # noqa: ARG001
    """QEMU-09: input bytes before the escape in the same channel chunk are
    handled before the escape ends the bridge (no truncation of the chunk, no
    local echo, and the prefix reaches UART2). Covers REQ-008-02, REQ-008-04."""
    replay = b"bridge ready for input\r\n"
    feed(client_key, qemu.port, replay)
    prefix = b"typed before the escape\r\n"

    proc = subprocess.Popen(
        ["ssh", *ssh_args(client_key, qemu.port),
         "console@127.0.0.1", "console"],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
    )
    try:
        qemu.wait_for(r"console session started", timeout=30)
        proc.stdin.write(prefix + b"\x1d")
        proc.stdin.flush()
        out, err = proc.communicate(timeout=30)
    except subprocess.TimeoutExpired:
        proc.kill()
        out, err = proc.communicate()
        raise AssertionError("console session did not end on Ctrl-]")
    assert proc.returncode == 0, err.decode(errors="replace")
    # The channel carries the replayed Pi output only: input is forwarded to
    # UART2 and never echoed into the SSH stream.
    assert out == replay, out
    qemu.wait_for(r"bridge closed \(escape\)", timeout=30)
    # The prefix bytes were written to the stub's UART2 TX before the escape
    # ended the bridge.
    assert drain_tx(client_key, qemu.port) == prefix
