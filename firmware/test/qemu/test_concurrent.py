"""QEMU-12 (concurrent sessions) and QEMU-13 (console slot contention) -
SPEC-012.

The console slot carries the bridge session (stub transport, as in tests 9 and
11) while the command slot serves separate SSH connections (status, fan,
bootsel, restart/recovery, scp, reboot). Bridge streams and command channels
stay separate; assertions use per-test log marks so sessions do not
contaminate each other.
"""

import os
import re
import subprocess
import threading
import time

import pytest

from conftest import (OTA_REBOOT_MARK, QemuCrash, QemuDevice, RUN_DIR,  # noqa: F401
                      make_flash_image, ssh_args, ssh_run)

FEED_CHUNK_BYTES = 240
CONSOLE_REFUSED = "console session already active; use 'console kill' to terminate it"


def feed_stub(client_key, port, data: bytes) -> None:
    """Feed the stub serial transport in chunks the exec command cap carries."""
    for start in range(0, len(data), FEED_CHUNK_BYTES):
        hex_data = data[start:start + FEED_CHUNK_BYTES].hex()
        result = ssh_run(client_key, port, f"qemu_uart_feed {hex_data}")
        assert result.returncode == 0, result.stderr


class ConsoleSession:
    """One active `ssh console` bridge session with a pumped stdout stream."""

    def __init__(self, client_key, port):
        self.proc = subprocess.Popen(
            ["ssh", *ssh_args(client_key, port),
             "console@127.0.0.1", "console"],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        self._out = bytearray()
        self._eof = False
        self._cond = threading.Condition()
        self._thread = threading.Thread(target=self._pump, daemon=True)
        self._thread.start()

    def _pump(self) -> None:
        stdout = self.proc.stdout
        assert stdout is not None
        fd = stdout.fileno()
        while True:
            chunk = os.read(fd, 4096)
            if not chunk:
                break
            with self._cond:
                self._out.extend(chunk)
                self._cond.notify_all()
        with self._cond:
            self._eof = True
            self._cond.notify_all()

    def output(self) -> bytes:
        with self._cond:
            return bytes(self._out)

    def wait_for(self, expected: bytes, timeout: float = 15) -> bytes:
        deadline = time.time() + timeout
        with self._cond:
            while expected not in self._out:
                if self._eof:
                    raise AssertionError(
                        f"console stream ended before {expected!r}; got "
                        f"{bytes(self._out)!r}")
                remaining = deadline - time.time()
                if remaining <= 0:
                    raise AssertionError(
                        f"timeout waiting for {expected!r} on the console "
                        f"stream; got {bytes(self._out)!r}")
                self._cond.wait(min(remaining, 0.2))
            return bytes(self._out)

    def send(self, data: bytes) -> None:
        assert self.proc.stdin is not None
        self.proc.stdin.write(data)
        self.proc.stdin.flush()

    def end(self, timeout: float = 30):
        rc = self.proc.wait(timeout=timeout)
        self._thread.join(timeout=5)
        err = self.proc.stderr.read() if self.proc.stderr is not None else b""
        self._close_pipes()
        return rc, self.output(), err

    def abort(self) -> None:
        if self.proc.poll() is None:
            self.proc.kill()
        try:
            self.proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            pass
        self._thread.join(timeout=5)
        self._close_pipes()

    def _close_pipes(self) -> None:
        for pipe in (self.proc.stdin, self.proc.stdout, self.proc.stderr):
            if pipe is not None:
                try:
                    pipe.close()
                except OSError:
                    pass


@pytest.fixture
def conc_qemu(images, request):
    """A fresh flash image with shortened power-sequence timings (QEMU-12)."""
    flash = RUN_DIR / f"flash-{request.node.name}.bin"
    make_flash_image(images, "conc", flash)
    dev = QemuDevice(flash, flash.stem)
    try:
        dev.boot()
    except BaseException:
        dev.stop()
        raise
    yield dev
    dev.stop()


def _wait_after_reboot(device: QemuDevice) -> None:
    """Wait for the next boot, falling back to a power cycle on the QEMU
    soft-reset crash/stall exactly as the harness does."""
    try:
        device.wait_for(r"boot complete", timeout=60, watch_crash=True)
    except (pytest.fail.Exception, QemuCrash):
        device.power_cycle()


# --- QEMU-12: concurrent sessions ---------------------------------------------


def test_concurrent_sessions(qemu, client_key):  # noqa: ARG001
    """QEMU-12: an active console bridge session stays up while a second SSH
    connection runs status, fan and bootsel; the commands succeed, status
    reports sessions: 2 and console_session: active, and the bridge stream
    stays byte-exact. Covers REQ-003-05, REQ-005-05, REQ-008-02."""
    replay = b"pi output before console\r\n[  OK  ] boot\x1b[2Jtail"
    live = b"live bytes while commands run\r\n"
    feed_stub(client_key, qemu.port, replay)

    console = ConsoleSession(client_key, qemu.port)
    try:
        qemu.wait_for(r"console session started", timeout=30)
        console.wait_for(replay)

        status = ssh_run(client_key, qemu.port, "status")
        assert status.returncode == 0, status.stderr
        assert "sessions: 2" in status.stdout, status.stdout
        assert "console_session: active" in status.stdout, status.stdout

        fan = ssh_run(client_key, qemu.port, "fan")
        assert fan.returncode == 0, fan.stderr
        assert "fan_mode:" in fan.stdout, fan.stdout

        assert ssh_run(client_key, qemu.port, "bootsel recovery").stdout.strip() == \
            "bootsel: recovery"
        assert ssh_run(client_key, qemu.port, "bootsel normal").stdout.strip() == \
            "bootsel: normal"
        assert ssh_run(client_key, qemu.port, "bootsel").stdout.strip() == \
            "bootsel: normal"
        assert console.proc.poll() is None, \
            "console session ended while commands ran"

        feed_stub(client_key, qemu.port, live)
        console.wait_for(live)
        assert console.output() == replay + live, \
            "bridge stream is not byte-exact with parallel commands"

        console.send(b"\x1d")
        rc, out, err = console.end(timeout=30)
        assert rc == 0, err.decode(errors="replace")
        assert out == replay + live
        qemu.wait_for(r"bridge closed \(escape\)", timeout=30)
    finally:
        console.abort()


def test_bridge_survives_sequence(conc_qemu, client_key):  # noqa: ARG001
    """QEMU-12: the bridge survives restart and recovery sequences in the
    command slot (shortened QEMU timings) and keeps forwarding bytes.
    Covers REQ-003-05, REQ-007-04, REQ-008-02."""
    dev = conc_qemu
    before = b"before sequence\r\n"
    after_restart = b"after restart\r\n"
    after_recovery = b"after recovery\r\n"
    feed_stub(client_key, dev.port, before)

    console = ConsoleSession(client_key, dev.port)
    try:
        dev.wait_for(r"console session started", timeout=30)
        console.wait_for(before)

        mark = dev.log_mark()
        restart = ssh_run(client_key, dev.port, "restart")
        assert restart.returncode == 0, restart.stderr
        assert "restart sequence completed" in restart.stdout, restart.stdout
        assert console.proc.poll() is None, "bridge ended during restart"
        assert "bridge closed" not in dev.log_since(mark)
        feed_stub(client_key, dev.port, after_restart)
        console.wait_for(after_restart)

        mark = dev.log_mark()
        recovery = ssh_run(client_key, dev.port, "recovery")
        assert recovery.returncode == 0, recovery.stderr
        assert "recovery sequence completed" in recovery.stdout, recovery.stdout
        assert console.proc.poll() is None, "bridge ended during recovery"
        assert "bridge closed" not in dev.log_since(mark)
        feed_stub(client_key, dev.port, after_recovery)
        console.wait_for(after_recovery)

        assert console.output() == before + after_restart + after_recovery, \
            "bridge stream changed across the power sequences"
        status = ssh_run(client_key, dev.port, "status")
        assert status.returncode == 0, status.stderr
        assert "sessions: 2" in status.stdout, status.stdout
        assert "console_session: active" in status.stdout, status.stdout

        console.send(b"\x1d")
        rc, out, err = console.end(timeout=30)
        assert rc == 0, err.decode(errors="replace")
        assert out == before + after_restart + after_recovery
        dev.wait_for(r"bridge closed \(escape\)", timeout=30)
    finally:
        console.abort()


def test_command_waits_behind_sequence(conc_qemu, client_key):  # noqa: ARG001
    """QEMU-12: a command arriving while a power sequence holds the command
    slot waits (queued) and then succeeds. Covers REQ-003-05, REQ-007-04."""
    dev = conc_qemu
    restart = subprocess.Popen(
        ["ssh", *ssh_args(client_key, dev.port), "console@127.0.0.1", "restart"],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
    )
    try:
        dev.wait_for(r"pwr press", timeout=30)
        mark = dev.log_mark()

        status = ssh_run(client_key, dev.port, "status")
        assert status.returncode == 0, status.stderr
        assert "sessions: 1" in status.stdout, status.stdout
        assert "console_session: none" in status.stdout, status.stdout

        out, err = restart.communicate(timeout=30)
        assert restart.returncode == 0, err
        assert "restart sequence completed" in out, out

        log = dev.log_since(mark)
        queued = log.find("command queued (command slot busy)")
        finished = log.find("sequence finished")
        closed = log.find("session closed (exec)")
        assert queued != -1, log
        assert finished != -1, log
        assert closed != -1, log
        assert queued < finished < closed, \
            "the waiting command did not run after the sequence ended"
    finally:
        if restart.poll() is None:
            restart.kill()
            restart.communicate()


def test_scp_wait_reboot(qemu, images, client_key):  # noqa: ARG001
    """QEMU-12: a second scp waiting while the first commits ends with the
    reboot; the parallel console bridge session is also ended by the reboot.
    Covers REQ-003-05, REQ-006-06."""
    v2_app, _ = images["v2"]
    scp_cmd = [
        "scp", "-O", "-P", str(qemu.port), "-i", str(client_key),
        "-o", "UserKnownHostsFile=/dev/null",
        "-o", "StrictHostKeyChecking=no",
        "-o", "LogLevel=ERROR",
        str(v2_app), "console@127.0.0.1:/firmware.bin",
    ]

    console = ConsoleSession(client_key, qemu.port)
    first = None
    second = None
    try:
        qemu.wait_for(r"console session started", timeout=30)
        mark = qemu.log_mark()

        first = subprocess.Popen(scp_cmd, stdout=subprocess.DEVNULL,
                                 stderr=subprocess.PIPE, text=True)
        qemu.wait_for(r"scp receiving firmware\.bin", timeout=60)
        second = subprocess.Popen(scp_cmd, stdout=subprocess.DEVNULL,
                                  stderr=subprocess.PIPE, text=True)
        qemu.wait_for(r"command queued \(command slot busy\)", timeout=30)
        qemu.wait_for(r"update committed; the session closes, then the device reboots",
                      timeout=180)
        qemu.wait_for(r"reboot requested; restarting", timeout=60, watch_crash=True)
        log = qemu.log_since(mark)

        rc, _out, err = console.end(timeout=30)
        assert rc != 0, f"bridge client kept an exit status: {err!r}"
        _out1, err1 = first.communicate(timeout=60)
        assert first.returncode == 0 or OTA_REBOOT_MARK in err1, err1
        _out2, err2 = second.communicate(timeout=60)
        assert second.returncode != 0, f"waiting scp unexpectedly succeeded: {err2}"

        assert "bridge closed (disconnect)" in log, log
        assert len(re.findall(r"session closed \(reboot\)", log)) == 2, log

        _wait_after_reboot(qemu)
        status = ssh_run(client_key, qemu.port, "status")
        assert status.returncode == 0, status.stderr
        assert re.search(r"^version: v2-test$", status.stdout, re.M), status.stdout
        assert "ota_slot: app1" in status.stdout, status.stdout
    finally:
        console.abort()
        for proc in (first, second):
            if proc is not None and proc.poll() is None:
                proc.kill()
                proc.communicate()


def test_reboot_ends_bridge(qemu, client_key):  # noqa: ARG001
    """QEMU-12: reboot in the command slot ends the bridge session without an
    exit status and restarts the device. Covers REQ-003-05, REQ-005-07."""
    payload = b"bridge before reboot\r\n"
    feed_stub(client_key, qemu.port, payload)
    console = ConsoleSession(client_key, qemu.port)
    try:
        qemu.wait_for(r"console session started", timeout=30)
        console.wait_for(payload)

        mark = qemu.log_mark()
        result = ssh_run(client_key, qemu.port, "reboot")
        assert result.returncode == 0, result.stderr
        qemu.wait_for(r"reboot requested; restarting", timeout=60, watch_crash=True)

        rc, out, err = console.end(timeout=30)
        assert rc != 0, f"bridge client kept an exit status: {err!r}"
        assert out == payload, out

        log = qemu.log_since(mark)
        assert "session closed (exec)" in log, log
        assert "bridge closed (disconnect)" in log, log
        assert "session closed (reboot)" in log, log

        _wait_after_reboot(qemu)
        status = ssh_run(client_key, qemu.port, "status")
        assert status.returncode == 0, status.stderr
    finally:
        console.abort()


# --- QEMU-13: console slot contention -----------------------------------------


def test_console_slot_contention(qemu, client_key):  # noqa: ARG001
    """QEMU-13: a second console request while a bridge is active is refused
    actively (exit status 1, message naming console kill) and the active
    bridge keeps working; status reports console_session and sessions
    correctly (none/1 vs active/2). Covers REQ-003-05, REQ-008-02, REQ-005-05."""
    status = ssh_run(client_key, qemu.port, "status")
    assert status.returncode == 0, status.stderr
    assert "sessions: 1" in status.stdout, status.stdout
    assert "console_session: none" in status.stdout, status.stdout

    replay = b"bridge payload before contention\r\n"
    live = b"live after the refused request\r\n"
    feed_stub(client_key, qemu.port, replay)
    console = ConsoleSession(client_key, qemu.port)
    try:
        qemu.wait_for(r"console session started", timeout=30)
        console.wait_for(replay)

        refused = ssh_run(client_key, qemu.port, "console", timeout=30)
        assert refused.returncode == 1, (refused.returncode, refused.stderr)
        assert CONSOLE_REFUSED in refused.stderr, refused.stderr
        qemu.wait_for(r"console session refused: console slot busy", timeout=10)

        feed_stub(client_key, qemu.port, live)
        console.wait_for(live)
        assert console.proc.poll() is None, "active bridge ended on refusal"

        status = ssh_run(client_key, qemu.port, "status")
        assert status.returncode == 0, status.stderr
        assert "sessions: 2" in status.stdout, status.stdout
        assert "console_session: active" in status.stdout, status.stdout
        assert console.output() == replay + live

        console.send(b"\x1d")
        rc, out, err = console.end(timeout=30)
        assert rc == 0, err.decode(errors="replace")
        assert out == replay + live
        qemu.wait_for(r"bridge closed \(escape\)", timeout=30)

        status = ssh_run(client_key, qemu.port, "status")
        assert status.returncode == 0, status.stderr
        assert "sessions: 1" in status.stdout, status.stdout
        assert "console_session: none" in status.stdout, status.stdout
    finally:
        console.abort()


def test_console_kill_frees_slot(qemu, client_key):  # noqa: ARG001
    """QEMU-13: console kill ends the active session and frees the slot; a new
    console connects afterwards. Covers REQ-003-05, REQ-008-04, REQ-005-02."""
    payload = b"bridge to be killed\r\n"
    feed_stub(client_key, qemu.port, payload)
    console = ConsoleSession(client_key, qemu.port)
    try:
        qemu.wait_for(r"console session started", timeout=30)
        console.wait_for(payload)

        killed = ssh_run(client_key, qemu.port, "console kill")
        assert killed.returncode == 0, killed.stderr
        assert killed.stdout.strip() == "console session terminated", killed.stdout

        rc, out, err = console.end(timeout=30)
        assert rc == 0, err.decode(errors="replace")
        assert out == payload
        qemu.wait_for(r"bridge closed \(killed\)", timeout=30)
        qemu.wait_for(r"session closed \(console\), free heap: \d+", timeout=30)

        status = ssh_run(client_key, qemu.port, "status")
        assert status.returncode == 0, status.stderr
        assert "sessions: 1" in status.stdout, status.stdout
        assert "console_session: none" in status.stdout, status.stdout
    finally:
        console.abort()

    # The freed console slot accepts a new bridge session.
    next_payload = b"new console after kill\r\n"
    feed_stub(client_key, qemu.port, next_payload)
    console2 = ConsoleSession(client_key, qemu.port)
    try:
        qemu.wait_for(r"console session started", timeout=30)
        console2.wait_for(next_payload)
        console2.send(b"\x1d")
        rc2, out2, err2 = console2.end(timeout=30)
        assert rc2 == 0, err2.decode(errors="replace")
        # The history ring keeps the earlier bytes, so the replay of the new
        # console holds both payloads in order.
        assert out2 == payload + next_payload
        qemu.wait_for(r"bridge closed \(escape\)", timeout=30)
    finally:
        console2.abort()


def test_console_kill_without_active_bridge(qemu, client_key):  # noqa: ARG001
    """QEMU-13: console kill with no active bridge exits 0 and reports that
    none was active. Covers REQ-003-05, REQ-005-02."""
    result = ssh_run(client_key, qemu.port, "console kill")
    assert result.returncode == 0, result.stderr
    assert result.stdout.strip() == "no active console session", result.stdout

    status = ssh_run(client_key, qemu.port, "status")
    assert status.returncode == 0, status.stderr
    assert "sessions: 1" in status.stdout, status.stdout
    assert "console_session: none" in status.stdout, status.stdout
