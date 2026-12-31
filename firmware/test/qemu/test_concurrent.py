# SPDX-FileCopyrightText: 2026 Martin Hierholzer <martin.hierholzer@desy.de>
# SPDX-License-Identifier: GPL-3.0-only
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
import signal
import socket
import subprocess
import threading
import time
from pathlib import Path

import paramiko
import pytest

from conftest import (OTA_REBOOT_MARK, QemuDevice, RUN_DIR,  # noqa: F401
                      make_flash_image, non_loopback_ipv4, ssh_args, ssh_run)

FEED_CHUNK_BYTES = 240
CONSOLE_REFUSED = "console session already active; use 'console kill' to terminate it"
HOST_KEY_RE = re.compile(r"Server host key: \S+ (SHA256:[A-Za-z0-9+/=]+)")
# RFC 4253 SSH_MSG_IGNORE with an empty string and six zero padding bytes.
SSH_MSG_IGNORE_PACKET = bytes.fromhex("0000000c060200000000000000000000")


# QEMU test images override the production 1 s source connection window to
# 5 s (sdkconfig.defaults.qemu) for CPU-load stability. Derive the pause from
# the configured value so the test follows the image it runs against.
def _qemu_source_window_s() -> float:
    path = Path(__file__).resolve().parents[2] / "sdkconfig.defaults.qemu"
    match = re.search(r"^CONFIG_APP_SSH_SOURCE_CONNECTION_WINDOW_MS=(\d+)$",
                      path.read_text(encoding="utf-8"), re.MULTILINE)
    assert match, f"source connection window missing from {path}"
    return int(match.group(1)) / 1000.0


RATE_WINDOW_S = _qemu_source_window_s()
RATE_BURST_ATTEMPTS = 3
RATE_WINDOW_PAUSE_S = RATE_WINDOW_S + 0.2


def fingerprint_of(key: Path) -> str:
    """SHA256 fingerprint of a keypair's public key (the keyring identity)."""
    out = subprocess.run(["ssh-keygen", "-lf", str(key.with_suffix(".pub"))],
                         capture_output=True, text=True, check=True).stdout
    return out.split()[1]


def make_key(tmp_path: Path, name: str) -> Path:
    key = tmp_path / name
    subprocess.run(["ssh-keygen", "-t", "ed25519", "-N", "", "-C",
                    f"{name}@test", "-f", str(key), "-q"], check=True)
    return key


def scp_cmd(client_key: Path, port: int, local: Path) -> list[str]:
    return [
        "scp", "-O", "-P", str(port), "-i", str(client_key),
        "-o", "UserKnownHostsFile=/dev/null",
        "-o", "StrictHostKeyChecking=no",
        "-o", "LogLevel=ERROR",
        str(local), "console@127.0.0.1:/firmware.bin",
    ]


def host_key_from_ssh(stderr: str) -> str:
    match = HOST_KEY_RE.search(stderr)
    assert match, f"no server host key in ssh output:\n{stderr}"
    return match.group(1)


class SshProxy:
    """Local one-connection TCP proxy in front of the device SSH port.

    `gate` holds back all traffic in both directions until set, so a connection
    can be accepted by the device while its handshake has not started yet.
    `stall_downstream` drops device-to-client bytes while still draining the
    device socket, so a finished command session stays in the server's closing
    drain (the client never receives the channel close)."""

    def __init__(self, target_port: int):
        self.target_port = target_port
        self.gate = threading.Event()
        self.gate.set()
        self.stall_downstream = threading.Event()
        self.connected = threading.Event()
        self._stop = threading.Event()
        self._listen = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self._listen.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self._listen.bind(("127.0.0.1", 0))
        self._listen.listen(1)
        self._listen.settimeout(0.2)
        self.port = self._listen.getsockname()[1]
        self._client = None
        self._device = None
        self._threads: list[threading.Thread] = []
        self._thread = threading.Thread(target=self._accept, daemon=True)
        self._thread.start()

    def _accept(self) -> None:
        while not self._stop.is_set():
            try:
                client, _ = self._listen.accept()
            except socket.timeout:
                continue
            except OSError:
                return
            self._client = client
            try:
                device = socket.create_connection(
                    ("127.0.0.1", self.target_port), timeout=10)
            except OSError:
                client.close()
                return
            device.settimeout(0.2)
            client.settimeout(0.2)
            self._device = device
            self.connected.set()
            up = threading.Thread(target=self._pump, args=(client, device, False),
                                  daemon=True)
            down = threading.Thread(target=self._pump, args=(device, client, True),
                                    daemon=True)
            self._threads = [up, down]
            up.start()
            down.start()
            return

    def _pump(self, src: socket.socket, dst: socket.socket, downstream: bool) -> None:
        while not self._stop.is_set():
            if not self.gate.is_set():
                self.gate.wait(0.05)
                continue
            try:
                data = src.recv(4096)
            except socket.timeout:
                continue
            except OSError:
                break
            if not data:
                try:
                    dst.shutdown(socket.SHUT_WR)
                except OSError:
                    pass
                break
            if downstream and self.stall_downstream.is_set():
                continue
            try:
                dst.sendall(data)
            except OSError:
                break

    def close(self) -> None:
        self._stop.set()
        self.gate.set()
        for sock in (self._listen, self._client, self._device):
            if sock is not None:
                try:
                    sock.close()
                except OSError:
                    pass
        for thread in [self._thread, *self._threads]:
            thread.join(timeout=5)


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


@pytest.fixture
def handshake_qemu(images, request):
    """A fresh flash image with a short absolute handshake deadline."""
    flash = RUN_DIR / f"flash-{request.node.name}.bin"
    make_flash_image(images, "handshake", flash)
    dev = QemuDevice(flash, flash.stem)
    try:
        dev.boot()
    except BaseException:
        dev.stop()
        raise
    yield dev
    dev.stop()


@pytest.fixture
def multi_source_qemu(fresh_flash: Path):
    """A fresh flash image with a second host-side source address."""
    source = non_loopback_ipv4()
    if source is None:
        pytest.skip("no non-loopback IPv4 address for a second QEMU source")
    dev = QemuDevice(fresh_flash, fresh_flash.stem, extra_source=source)
    try:
        dev.boot()
    except BaseException:
        dev.stop()
        raise
    yield dev
    dev.stop()


def _wait_after_reboot(device: QemuDevice) -> None:
    """Wait for the next boot, falling back to a power cycle only on the
    emulated soft-reset crash/stall exactly as the harness does."""
    device.wait_boot_after_restart()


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
    slot waits (queued) and then succeeds; it closes after the sequence ended.
    Covers REQ-003-05, REQ-007-04."""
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
        # The waiting status session only returned after the sequence finished.
        assert "sequence finished" in dev.log_since(mark), \
            "the waiting command ran before the sequence ended"

        out, err = restart.communicate(timeout=30)
        assert restart.returncode == 0, err
        assert "restart sequence completed" in out, out

        # Both exec sessions close only after the sequence ended; the waiting
        # status session has its own close line (two in total in this window).
        closes = dev.wait_for_log(mark, r"session closed \(exec\)", count=2,
                                  timeout=10)
        assert len(closes) == 2, closes
        log = dev.log_since(mark)
        queued = log.find("command queued (command slot busy)")
        finished = log.find("sequence finished")
        assert queued != -1, log
        assert finished != -1, log
        close_positions = [m.start() for m in
                           re.finditer(r"session closed \(exec\)", log)]
        assert len(close_positions) == 2, log
        assert queued < finished < close_positions[0], \
            "the waiting command did not run after the sequence ended"
        assert close_positions[0] > finished and close_positions[1] > finished, log
    finally:
        if restart.poll() is None:
            restart.kill()
            restart.communicate()


def test_waiting_disconnect_releases_entry(conc_qemu, client_key):  # noqa: ARG001
    """QEMU-12: a waiting client that disconnects before admission is released
    without running its command and its entry is freed. Covers REQ-003-05."""
    dev = conc_qemu
    restart = subprocess.Popen(
        ["ssh", *ssh_args(client_key, dev.port), "console@127.0.0.1", "restart"],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
    )
    waiting = None
    try:
        dev.wait_for(r"pwr press", timeout=30)
        mark = dev.log_mark()

        waiting = subprocess.Popen(
            ["ssh", *ssh_args(client_key, dev.port), "console@127.0.0.1",
             "hostkey regen"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        )
        dev.wait_for_log(mark, r"command queued \(command slot busy\)",
                         count=1, timeout=30)
        waiting.kill()
        waiting.communicate(timeout=10)
        dev.wait_for_log(mark, r"session closed \(disconnect\)", count=1,
                         timeout=30)

        out, err = restart.communicate(timeout=30)
        assert restart.returncode == 0, err
        assert "restart sequence completed" in out, out

        log = dev.log_since(mark)
        assert "host key regenerated" not in log, \
            "the waiting command ran although its client disconnected"
        status = ssh_run(client_key, dev.port, "status")
        assert status.returncode == 0, status.stderr
        assert "sessions: 1" in status.stdout, status.stdout
    finally:
        for proc in (restart, waiting):
            if proc is not None and proc.poll() is None:
                proc.kill()
                proc.communicate()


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


def test_forward_output_session_isolation(qemu, client_key):  # noqa: ARG001
    """QEMU-13: output left queued for one console is not forwarded to the
    next console, while continuous history and new live output are preserved.
    Covers REQ-003-05, REQ-008-04/07/08."""
    history_anchor = b"history anchor\r\n"
    stale_tail = b"first live tail\r\n"
    new_live = b"new console live bytes\r\n"
    # Fill Paramiko's minimum 32 KiB receive window, output staging and the
    # forward ring. Both anchors stay in history and the tail anchor stays
    # queued in the forward ring under sustained downstream backpressure.
    live_tail = ((b"p" * 63 + b"\n") * 640 + history_anchor +
                 (b"t" * 63 + b"\n") * 15 + stale_tail)

    client = paramiko.SSHClient()
    client.set_missing_host_key_policy(paramiko.AutoAddPolicy())
    console = None
    try:
        client.connect(
            "127.0.0.1",
            port=qemu.port,
            username="console",
            key_filename=str(client_key),
            look_for_keys=False,
            allow_agent=False,
            timeout=30,
        )
        transport = client.get_transport()
        assert transport is not None
        # Never read stdout: the advertised window stays full once the server
        # fills it, while reader-to-forward-ring production continues.
        channel = transport.open_session(window_size=32 * 1024, timeout=30)
        channel.exec_command("console")
        qemu.wait_for(r"console session started", timeout=30)
        live_mark = qemu.log_mark()
        feed_stub(client_key, qemu.port, live_tail)
        qemu.wait_for_log(live_mark, r"forward ring overflow", timeout=30)
        time.sleep(0.2)  # allow several 10 ms reader polls after the feed

        close_mark = qemu.log_mark()
        channel.send(b"\x1d")
        qemu.wait_for_log(close_mark, r"bridge closed \(escape\)", timeout=30)
        channel.close()
        client.close()

        console = ConsoleSession(client_key, qemu.port)
        qemu.wait_for_log(close_mark, r"console session started", timeout=30)
        feed_stub(client_key, qemu.port, new_live)
        console.wait_for(new_live)
        console.send(b"\x1d")
        rc, out, err = console.end(timeout=30)
        assert rc == 0, err.decode(errors="replace")
        assert out.count(history_anchor) == 1
        assert out.count(stale_tail) == 1, out
        assert out.count(new_live) == 1
        assert out.index(history_anchor) < out.index(stale_tail)
        assert out.endswith(new_live), out
    finally:
        client.close()
        if console is not None:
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


# --- QEMU-04 review gap: lockout rule with a parallel console session --------


def _add_key(client_key, port, tmp_path, name):
    """Add a fresh Ed25519 key from a session authenticated with client_key."""
    key = make_key(tmp_path, name)
    line = key.with_suffix(".pub").read_text().strip()
    added = ssh_run(client_key, port, f"key add '{line}'")
    assert added.returncode == 0, added.stderr
    assert "added #" in added.stdout, added.stdout
    return key, fingerprint_of(key)


def test_key_remove_with_parallel_console(qemu, client_key, tmp_path):  # noqa: ARG001
    """QEMU-04: a command session authenticated with key A removes key B that
    authenticated an active console bridge session, cannot remove its own key
    A, and the bridge session keeps working. Covers REQ-004-06, REQ-003-05."""
    key_b, fp_b = _add_key(client_key, qemu.port, tmp_path, "key_b")
    fp_a = fingerprint_of(client_key)

    replay = b"bridge authenticated with key B\r\n"
    live = b"live after B was removed\r\n"
    feed_stub(client_key, qemu.port, replay)
    console = ConsoleSession(key_b, qemu.port)
    try:
        qemu.wait_for(r"console session started", timeout=30)
        console.wait_for(replay)

        # The executing session's own key is protected.
        own = ssh_run(client_key, qemu.port, f"key remove {fp_a}")
        assert own.returncode != 0, "removing the executing session's own key must be refused"
        # The key of the parallel console session is not protected.
        removed = ssh_run(client_key, qemu.port, f"key remove {fp_b}")
        assert removed.returncode == 0, removed.stderr
        assert "key removed" in removed.stdout, removed.stdout

        # The active bridge session is unaffected and B no longer authenticates.
        assert console.proc.poll() is None, "bridge ended when its key was removed"
        feed_stub(client_key, qemu.port, live)
        console.wait_for(live)
        assert console.output() == replay + live
        assert ssh_run(key_b, qemu.port, "status").returncode != 0, \
            "removed key B still authenticates"

        console.send(b"\x1d")
        rc, out, err = console.end(timeout=30)
        assert rc == 0, err.decode(errors="replace")
        assert out == replay + live
        qemu.wait_for(r"bridge closed \(escape\)", timeout=30)
    finally:
        console.abort()


def test_key_clear_with_parallel_console(qemu, client_key, tmp_path):  # noqa: ARG001
    """QEMU-04: key clear yes from key A's session removes key B that
    authenticated an active console bridge session and keeps A; the bridge
    session keeps working. Covers REQ-004-06, REQ-003-05."""
    key_b, fp_b = _add_key(client_key, qemu.port, tmp_path, "key_b")
    fp_a = fingerprint_of(client_key)

    replay = b"bridge before key clear\r\n"
    live = b"live after key clear\r\n"
    feed_stub(client_key, qemu.port, replay)
    console = ConsoleSession(key_b, qemu.port)
    try:
        qemu.wait_for(r"console session started", timeout=30)
        console.wait_for(replay)

        cleared = ssh_run(client_key, qemu.port, "key clear yes")
        assert cleared.returncode == 0, cleared.stderr
        assert "cleared 1 key(s), session key kept" in cleared.stdout, cleared.stdout
        listed = ssh_run(client_key, qemu.port, "key list")
        assert listed.returncode == 0, listed.stderr
        assert fp_a in listed.stdout, listed.stdout
        assert fp_b not in listed.stdout, listed.stdout

        assert console.proc.poll() is None, "bridge ended on key clear"
        feed_stub(client_key, qemu.port, live)
        console.wait_for(live)
        assert console.output() == replay + live
        assert ssh_run(key_b, qemu.port, "status").returncode != 0, \
            "cleared key B still authenticates"

        console.send(b"\x1d")
        rc, out, err = console.end(timeout=30)
        assert rc == 0, err.decode(errors="replace")
        assert out == replay + live
        qemu.wait_for(r"bridge closed \(escape\)", timeout=30)
    finally:
        console.abort()


# --- QEMU-12 review gaps: scp waiting, table limit, stalled sessions ----------


def test_scp_wait_after_failed_upload(qemu, images, client_key, tmp_path):  # noqa: ARG001
    """QEMU-12: a second scp waiting behind an upload that fails validation
    proceeds afterwards and commits. Covers REQ-006-06, REQ-003-05."""
    v2_app, _ = images["v2"]
    bad = tmp_path / "bad.bin"
    data = v2_app.read_bytes()
    bad.write_bytes(data[:400000])  # truncated image: validation fails at the end

    mark = qemu.log_mark()
    first = subprocess.Popen(scp_cmd(client_key, qemu.port, bad),
                             stdout=subprocess.DEVNULL, stderr=subprocess.PIPE,
                             text=True)
    second = None
    try:
        qemu.wait_for_log(mark, r"scp receiving firmware\.bin", count=1, timeout=60)
        # Hold the first upload open until the second request is queued.
        first.send_signal(signal.SIGSTOP)
        second = subprocess.Popen(scp_cmd(client_key, qemu.port, v2_app),
                                  stdout=subprocess.DEVNULL, stderr=subprocess.PIPE,
                                  text=True)
        qemu.wait_for_log(mark, r"command queued \(command slot busy\)",
                          count=1, timeout=30)
        first.send_signal(signal.SIGCONT)

        _out1, err1 = first.communicate(timeout=300)
        assert first.returncode != 0, f"invalid image accepted: {err1}"

        qemu.wait_for_log(
            mark, r"update committed; the session closes, then the device reboots",
            count=1, timeout=300)
        qemu.wait_for_log(mark, r"reboot requested; restarting", count=1,
                          timeout=60, watch_crash=True)
        _out2, err2 = second.communicate(timeout=120)
        assert second.returncode == 0 or OTA_REBOOT_MARK in err2, err2

        log = qemu.log_since(mark)
        assert "session closed (scp-failed)" in log, log

        _wait_after_reboot(qemu)
        status = ssh_run(client_key, qemu.port, "status")
        assert status.returncode == 0, status.stderr
        assert re.search(r"^version: v2-test$", status.stdout, re.M), status.stdout
    finally:
        for proc in (first, second):
            if proc is not None and proc.poll() is None:
                proc.kill()
                proc.communicate()


def test_scp_wait_after_aborted_upload(qemu, images, client_key, tmp_path):  # noqa: ARG001
    """QEMU-12: a second scp waiting behind an upload whose client disappears
    proceeds after the abort and commits. Covers REQ-006-06, REQ-003-05."""
    v2_app, _ = images["v2"]
    data = v2_app.read_bytes()
    big = tmp_path / "aborted.bin"
    big.write_bytes(data[:400000])  # valid image start, transfer not yet done

    mark = qemu.log_mark()
    first = subprocess.Popen(scp_cmd(client_key, qemu.port, big),
                             stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    second = None
    try:
        qemu.wait_for_log(mark, r"scp receiving firmware\.bin", count=1, timeout=60)
        # Hold the first upload open until the second request is queued.
        first.send_signal(signal.SIGSTOP)
        second = subprocess.Popen(scp_cmd(client_key, qemu.port, v2_app),
                                  stdout=subprocess.DEVNULL, stderr=subprocess.PIPE,
                                  text=True)
        qemu.wait_for_log(mark, r"command queued \(command slot busy\)",
                          count=1, timeout=30)

        # The first upload is aborted mid-transfer by killing its client.
        first.kill()
        first.wait(timeout=10)
        qemu.wait_for_log(mark, r"session closed \(scp-failed\)", count=1,
                          timeout=60)

        qemu.wait_for_log(
            mark, r"update committed; the session closes, then the device reboots",
            count=1, timeout=300)
        qemu.wait_for_log(mark, r"reboot requested; restarting", count=1,
                          timeout=60, watch_crash=True)
        _out2, err2 = second.communicate(timeout=120)
        assert second.returncode == 0 or OTA_REBOOT_MARK in err2, err2

        _wait_after_reboot(qemu)
        status = ssh_run(client_key, qemu.port, "status")
        assert status.returncode == 0, status.stderr
        assert re.search(r"^version: v2-test$", status.stdout, re.M), status.stdout
    finally:
        for proc in (first, second):
            if proc is not None and proc.poll() is None:
                proc.kill()
                proc.communicate()


def test_connection_table_limit(conc_qemu, client_key):  # noqa: ARG001
    """QEMU-12: the four-entry connection table bounds concurrent, waiting and
    handshaking connections: a console bridge and a running power sequence
    plus two stalled handshakes fill it, a fifth connection is refused and
    logged, both active sessions are unaffected, and closing the stalled
    connections frees their entries. Covers REQ-003-05."""
    dev = conc_qemu
    replay = b"replay before the table is full\r\n"
    live = b"live after the table was full\r\n"
    feed_stub(client_key, dev.port, replay)
    raw: list[socket.socket] = []
    console = ConsoleSession(client_key, dev.port)
    restart = None
    try:
        dev.wait_for(r"console session started", timeout=30)
        console.wait_for(replay)
        restart = subprocess.Popen(
            ["ssh", *ssh_args(client_key, dev.port), "console@127.0.0.1",
             "restart"],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        dev.wait_for(r"pwr press", timeout=30)
        mark = dev.log_mark()

        for _ in range(2):
            raw.append(socket.create_connection(("127.0.0.1", dev.port), timeout=10))
        dev.wait_for_log(mark, r"connection accepted from", count=2, timeout=20)

        refused = ssh_run(client_key, dev.port, "status", timeout=30)
        assert refused.returncode != 0, "connection beyond the table limit was served"
        dev.wait_for_log(mark, r"connection refused \(connection limit\)",
                         count=1, timeout=20)

        # The active command session in the full table still completes.
        out, err = restart.communicate(timeout=30)
        assert restart.returncode == 0, err
        assert "restart sequence completed" in out, out
        assert console.proc.poll() is None, "bridge ended while the table was full"
        dev.wait_for_log(mark, r"session closed \(exec\)", count=1, timeout=20)

        close_mark = dev.log_mark()
        for sock in raw:
            sock.close()
        raw = []
        dev.wait_for_log(close_mark, r"session closed \(", count=2, timeout=20)

        feed_stub(client_key, dev.port, live)
        console.wait_for(live)
        assert console.output() == replay + live

        status = ssh_run(client_key, dev.port, "status")
        assert status.returncode == 0, status.stderr
        assert "sessions: 2" in status.stdout, status.stdout
        assert "console_session: active" in status.stdout, status.stdout

        console.send(b"\x1d")
        rc, out_b, err_b = console.end(timeout=30)
        assert rc == 0, err_b.decode(errors="replace")
        assert out_b == replay + live
    finally:
        if restart is not None and restart.poll() is None:
            restart.kill()
            restart.communicate()
        for sock in raw:
            sock.close()
        console.abort()


def test_stalled_handshake_isolation(qemu, client_key):  # noqa: ARG001
    """QEMU-12: a TCP connection that never completes the SSH handshake does
    not prevent a console bridge and a command session from running; closing
    it releases its entry. Covers REQ-002-06, REQ-003-05."""
    replay = b"replay while a handshake stalls\r\n"
    live = b"live while a handshake stalls\r\n"
    feed_stub(client_key, qemu.port, replay)
    raw = None
    console = ConsoleSession(client_key, qemu.port)
    try:
        qemu.wait_for(r"console session started", timeout=30)
        console.wait_for(replay)
        mark = qemu.log_mark()
        raw = socket.create_connection(("127.0.0.1", qemu.port), timeout=10)
        qemu.wait_for_log(mark, r"connection accepted from", count=1, timeout=20)

        status = ssh_run(client_key, qemu.port, "status")
        assert status.returncode == 0, status.stderr
        assert "sessions: 2" in status.stdout, status.stdout
        assert "console_session: active" in status.stdout, status.stdout

        feed_stub(client_key, qemu.port, live)
        console.wait_for(live)
        assert console.proc.poll() is None
        assert console.output() == replay + live

        close_mark = qemu.log_mark()
        raw.close()
        raw = None
        qemu.wait_for_log(close_mark, r"session closed \(", count=1, timeout=20)

        assert ssh_run(client_key, qemu.port, "status").returncode == 0
        console.send(b"\x1d")
        rc, out, err = console.end(timeout=30)
        assert rc == 0, err.decode(errors="replace")
        assert out == replay + live
    finally:
        if raw is not None:
            raw.close()
        console.abort()


def test_handshake_deadline_with_peer_traffic(handshake_qemu, client_key):  # noqa: ARG001
    """QEMU-12: pre-authentication SSH_MSG_IGNORE traffic cannot extend the
    absolute handshake deadline. Two peers reach the per-source limit and keep
    sending; both expire and a normal command succeeds afterwards."""
    dev = handshake_qemu
    raw: list[socket.socket] = []
    stop_drip = threading.Event()
    drip = None
    try:
        mark = dev.log_mark()
        for _ in range(2):
            sock = socket.create_connection(("127.0.0.1", dev.port), timeout=10)
            sock.settimeout(1)
            sock.sendall(b"SSH-2.0-deadline-test\r\n" + SSH_MSG_IGNORE_PACKET)
            raw.append(sock)
        dev.wait_for_log(mark, r"connection accepted from", count=2, timeout=20)

        def drip_ignore_packets():
            while not stop_drip.wait(0.1):
                for sock in raw:
                    try:
                        sock.sendall(SSH_MSG_IGNORE_PACKET)
                    except OSError:
                        pass

        drip = threading.Thread(target=drip_ignore_packets, daemon=True)
        drip.start()

        refused = ssh_run(client_key, dev.port, "status", timeout=15)
        assert refused.returncode != 0, "per-source handshake cap did not reject a peer"
        dev.wait_for_log(mark, r"connection refused \(source handshake limit\)",
                         count=1, timeout=10)
        dev.wait_for_log(mark, r"session closed \(handshake-deadline\)",
                         count=2, timeout=20)
        assert "handshake-error" not in dev.log_since(mark), dev.log_since(mark)

        stop_drip.set()
        drip.join(timeout=5)
        drip = None
        status = ssh_run(client_key, dev.port, "status", timeout=30)
        assert status.returncode == 0, status.stderr
        assert "sessions: 1" in status.stdout, status.stdout
    finally:
        stop_drip.set()
        if drip is not None:
            drip.join(timeout=5)
        for sock in raw:
            sock.close()


def test_preauth_source_handshake_limit(qemu, client_key):  # noqa: ARG001
    """QEMU-12: one source cannot monopolise pre-authentication entries."""
    dev = qemu
    raw: list[socket.socket] = []
    rejected = None
    try:
        mark = dev.log_mark()
        for _ in range(2):
            raw.append(socket.create_connection(("127.0.0.1", dev.port), timeout=10))
        dev.wait_for_log(mark, r"connection accepted from", count=2, timeout=20)

        rejected = socket.create_connection(("127.0.0.1", dev.port), timeout=10)
        dev.wait_for_log(mark, r"connection refused \(source handshake limit\)",
                         count=1, timeout=20)
    finally:
        if rejected is not None:
            rejected.close()
        for sock in raw:
            sock.close()


def test_preauth_reconnect_rate_limit(qemu, client_key):
    """QEMU-12: immediate reconnect churn is refused until the rate window ends."""
    dev = qemu
    raw: list[socket.socket] = []

    def close_raw() -> None:
        while raw:
            raw.pop().close()

    try:
        # The QEMU image uses the configured source connection window (5 s);
        # a slow host can still stretch the burst past it, so a burst whose
        # probe is admitted is released and retried after the window. Refusal
        # coverage stays mandatory.
        refused = False
        for attempt in range(1, RATE_BURST_ATTEMPTS + 1):
            attempt_mark = dev.log_mark()
            for _ in range(2):
                raw.append(socket.create_connection(("127.0.0.1", dev.port),
                                                    timeout=10))
            dev.wait_for_log(attempt_mark, r"connection accepted from",
                             count=2, timeout=20)

            raw.pop(0).close()
            dev.wait_for_log(attempt_mark, r"session closed \(", count=1,
                             timeout=20)
            for _ in range(2):
                churn_mark = dev.log_mark()
                churn = socket.create_connection(("127.0.0.1", dev.port),
                                                 timeout=10)
                raw.append(churn)
                dev.wait_for_log(churn_mark, r"connection accepted from",
                                 count=1, timeout=20)
                churn.close()
                raw.remove(churn)
                dev.wait_for_log(churn_mark, r"session closed \(", count=1,
                                 timeout=20)

            probe_mark = dev.log_mark()
            raw.append(socket.create_connection(("127.0.0.1", dev.port),
                                                timeout=10))
            event = dev.wait_for_log(
                probe_mark,
                r"connection (?:accepted from|refused \(source connection "
                r"rate limit\))",
                count=1, timeout=20)[0]
            if "connection refused (source connection rate limit)" in event:
                refused = True
                break

            # The probe was admitted because the burst outran the window:
            # release every connection of this attempt and wait the window
            # out before retrying. The admitted probe adds a fifth accepted
            # connection, so all five close.
            close_raw()
            dev.wait_for_log(attempt_mark, r"session closed \(", count=5,
                             timeout=20)
            if attempt < RATE_BURST_ATTEMPTS:
                time.sleep(RATE_WINDOW_PAUSE_S)
        assert refused, (
            f"reconnect churn was not refused within the configured "
            f"{RATE_WINDOW_S:g}-second connection-rate window in "
            f"{RATE_BURST_ATTEMPTS} attempts; the probe was admitted each time")

        # Release the connections the refused attempt left open and let the
        # window expire, so the next normal session is admitted. The refused
        # probe logged no session closed: the four closes are the initial two
        # accepted connections and the two churn connections.
        close_raw()
        dev.wait_for_log(attempt_mark, r"session closed \(", count=4,
                         timeout=20)
        time.sleep(RATE_WINDOW_PAUSE_S)
        status = ssh_run(client_key, dev.port, "status")
        assert status.returncode == 0, status.stderr
    finally:
        close_raw()


def test_source_admission_per_source(multi_source_qemu, client_key):  # noqa: ARG001
    """QEMU-12: per-source handshake and connection-rate limits use separate
    buckets; a flooded source does not block another source address."""
    dev = multi_source_qemu
    assert dev.extra_source is not None
    assert dev.extra_source_port is not None
    alt_host = dev.extra_source
    alt_port = dev.extra_source_port
    main_source = "10.0.2.2"
    main_accepted = rf"connection accepted from {re.escape(main_source)}"
    main_burst_event = (
        rf"connection (?:accepted from {re.escape(main_source)}"
        rf"|refused \(source connection rate limit\) from "
        rf"{re.escape(main_source)})")
    alt_accepted = rf"connection accepted from {re.escape(alt_host)}"
    raw: list[socket.socket] = []

    def close_raw() -> None:
        while raw:
            raw.pop().close()

    try:
        # Rate limit: fill the main source's configured window (5 s in QEMU),
        # confirm the refusal, then show the second source is admitted
        # independently. A slow host can still stretch the burst past it, so
        # a burst whose probe is admitted is released and retried after the
        # window.
        refused = False
        for attempt in range(1, RATE_BURST_ATTEMPTS + 1):
            attempt_mark = dev.log_mark()
            rate_mark = dev.log_mark()
            for _ in range(2):
                raw.append(socket.create_connection(("127.0.0.1", dev.port),
                                                    timeout=10))
            dev.wait_for_log(rate_mark, main_accepted, count=2, timeout=20)

            close_mark = dev.log_mark()
            raw.pop(0).close()
            dev.wait_for_log(close_mark, r"session closed \(", count=1,
                             timeout=20)
            for _ in range(2):
                churn_mark = dev.log_mark()
                churn = socket.create_connection(("127.0.0.1", dev.port),
                                                 timeout=10)
                dev.wait_for_log(churn_mark, main_accepted, count=1,
                                 timeout=20)
                churn.close()
                dev.wait_for_log(churn_mark, r"session closed \(", count=1,
                                 timeout=20)

            probe_mark = dev.log_mark()
            raw.append(socket.create_connection(("127.0.0.1", dev.port),
                                                timeout=10))
            event = dev.wait_for_log(probe_mark, main_burst_event, count=1,
                                     timeout=20)[0]
            if "connection refused (source connection rate limit)" in event:
                refused = True
                break

            # The probe was admitted because the burst outran the window:
            # release every connection of this attempt and wait the window
            # out before retrying. The admitted probe adds a fifth accepted
            # connection, so all five close.
            close_raw()
            dev.wait_for_log(attempt_mark, r"session closed \(", count=5,
                             timeout=20)
            if attempt < RATE_BURST_ATTEMPTS:
                time.sleep(RATE_WINDOW_PAUSE_S)
        assert refused, (
            f"main-source burst was not refused within the configured "
            f"{RATE_WINDOW_S:g}-second connection-rate window in "
            f"{RATE_BURST_ATTEMPTS} attempts; the probe was admitted each time")

        alt_mark = dev.log_mark()
        raw.append(socket.create_connection((alt_host, alt_port), timeout=10))
        dev.wait_for_log(alt_mark, alt_accepted, count=1, timeout=20)

        # Handshake cap: after the rate window ends, the main source reaches
        # its two-entry handshake cap; the second source still completes a
        # command session alongside its earlier handshake entry.
        time.sleep(RATE_WINDOW_PAUSE_S)
        cap_mark = dev.log_mark()
        raw.append(socket.create_connection(("127.0.0.1", dev.port),
                                            timeout=10))
        dev.wait_for_log(cap_mark, main_accepted, count=1, timeout=20)
        raw.append(socket.create_connection(("127.0.0.1", dev.port),
                                            timeout=10))
        dev.wait_for_log(cap_mark,
                         r"connection refused \(source handshake limit\)",
                         count=1, timeout=20)

        status = ssh_run(client_key, alt_port, "status", host=alt_host)
        assert status.returncode == 0, status.stderr
        dev.wait_for_log(cap_mark, alt_accepted, count=1, timeout=20)
    finally:
        close_raw()


def test_stalled_command_session_isolation(qemu, images, client_key, tmp_path):  # noqa: ARG001
    """QEMU-12: a stalled scp upload holds the command slot without ending a
    parallel console bridge session; a command queued behind it and the
    bridge both proceed once the stalled client is killed. Covers REQ-002-06,
    REQ-003-05, REQ-006-06."""
    v2_app, _ = images["v2"]
    big = tmp_path / "stalled.bin"
    big.write_bytes(v2_app.read_bytes()[:400000])
    payload = b"bridge before stalled scp\r\n"
    live = b"bridge after stalled scp\r\n"
    feed_stub(client_key, qemu.port, payload)
    console = ConsoleSession(client_key, qemu.port)
    scp = None
    waiting = None
    try:
        qemu.wait_for(r"console session started", timeout=30)
        console.wait_for(payload)
        mark = qemu.log_mark()
        scp = subprocess.Popen(scp_cmd(client_key, qemu.port, big),
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        qemu.wait_for_log(mark, r"scp receiving firmware\.bin", count=1, timeout=60)
        scp.send_signal(signal.SIGSTOP)

        waiting = subprocess.Popen(
            ["ssh", *ssh_args(client_key, qemu.port), "console@127.0.0.1",
             "status"],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        qemu.wait_for_log(mark, r"command queued \(command slot busy\)",
                          count=1, timeout=30)
        assert console.proc.poll() is None, "bridge ended while the upload stalled"
        assert console.output() == payload
        assert "bridge closed" not in qemu.log_since(mark)

        scp.kill()
        scp.wait(timeout=10)
        scp = None
        qemu.wait_for_log(mark, r"session closed \(scp-failed\)", count=1,
                          timeout=60)

        out, err = waiting.communicate(timeout=30)
        assert waiting.returncode == 0, err
        assert "sessions: 2" in out, out
        feed_stub(client_key, qemu.port, live)
        console.wait_for(live)
        assert console.output() == payload + live

        console.send(b"\x1d")
        rc, out_c, err_c = console.end(timeout=30)
        assert rc == 0, err_c.decode(errors="replace")
        assert out_c == payload + live
    finally:
        if waiting is not None and waiting.poll() is None:
            waiting.kill()
            waiting.communicate()
        if scp is not None and scp.poll() is None:
            scp.kill()
            scp.wait(timeout=10)
        console.abort()


# --- QEMU-12 review gaps: host key regeneration, FIFO, slot timing ------------


def test_hostkey_regen_with_active_bridge(qemu, client_key):  # noqa: ARG001
    """QEMU-12: hostkey regen while a console bridge session runs leaves the
    bridge undisturbed and the next handshake uses the new key consistently.
    Covers REQ-003-02, REQ-003-05."""
    before = b"before host key regen\r\n"
    after = b"after host key regen\r\n"
    feed_stub(client_key, qemu.port, before)
    console = ConsoleSession(client_key, qemu.port)
    try:
        qemu.wait_for(r"console session started", timeout=30)
        console.wait_for(before)
        old_fp = ssh_run(client_key, qemu.port, "hostkey fp").stdout.strip()
        regen = ssh_run(client_key, qemu.port, "hostkey regen")
        assert regen.returncode == 0, regen.stderr
        new_fp = regen.stdout.splitlines()[0].strip()
        assert new_fp.startswith("SHA256:") and new_fp != old_fp

        assert console.proc.poll() is None, "bridge ended on hostkey regen"
        feed_stub(client_key, qemu.port, after)
        console.wait_for(after)
        assert console.output() == before + after

        status = ssh_run(client_key, qemu.port, "status", extra_opts=["-v"])
        assert status.returncode == 0, status.stderr
        assert host_key_from_ssh(status.stderr) == new_fp
        assert ssh_run(client_key, qemu.port, "hostkey fp").stdout.strip() == new_fp

        console.send(b"\x1d")
        rc, out, err = console.end(timeout=30)
        assert rc == 0, err.decode(errors="replace")
        assert out == before + after
    finally:
        console.abort()


def test_hostkey_regen_during_handshake(qemu, client_key):  # noqa: ARG001
    """QEMU-12: a handshake accepted before hostkey regen completes with the
    old host key (never a partial or inconsistent key); a later handshake uses
    the new key. Covers REQ-003-02, REQ-003-05."""
    old_fp = ssh_run(client_key, qemu.port, "hostkey fp").stdout.strip()
    proxy = SshProxy(qemu.port)
    proxy.gate.clear()
    mark = qemu.log_mark()
    client = subprocess.Popen(
        ["ssh", "-v", *ssh_args(client_key, proxy.port),
         "console@127.0.0.1", "status"],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    try:
        assert proxy.connected.wait(timeout=10), "client did not reach the proxy"
        qemu.wait_for_log(mark, r"connection accepted from", count=1, timeout=20)

        regen = ssh_run(client_key, qemu.port, "hostkey regen")
        assert regen.returncode == 0, regen.stderr
        new_fp = regen.stdout.splitlines()[0].strip()
        assert new_fp.startswith("SHA256:") and new_fp != old_fp

        proxy.gate.set()
        out, err = client.communicate(timeout=30)
        assert client.returncode == 0, err
        assert "version:" in out, out
        assert host_key_from_ssh(err) == old_fp, \
            "in-progress handshake used a key other than the one it started with"

        nxt = ssh_run(client_key, qemu.port, "status", extra_opts=["-v"])
        assert nxt.returncode == 0, nxt.stderr
        assert host_key_from_ssh(nxt.stderr) == new_fp
    finally:
        if client.poll() is None:
            client.kill()
            client.communicate()
        proxy.close()


def test_fifo_admission_order(conc_qemu, client_key, tmp_path):  # noqa: ARG001
    """QEMU-12: two commands queued behind a running power sequence are
    admitted and executed in arrival order (FIFO). Covers REQ-003-05."""
    dev = conc_qemu
    extra = make_key(tmp_path, "fifo_key")
    line = extra.with_suffix(".pub").read_text().strip()

    restart = subprocess.Popen(
        ["ssh", *ssh_args(client_key, dev.port), "console@127.0.0.1", "restart"],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    first = None
    second = None
    try:
        dev.wait_for(r"pwr press", timeout=30)
        mark = dev.log_mark()

        first = subprocess.Popen(
            ["ssh", *ssh_args(client_key, dev.port), "console@127.0.0.1",
             "hostkey regen"],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        dev.wait_for_log(mark, r"command queued \(command slot busy\)",
                         count=1, timeout=30)
        second = subprocess.Popen(
            ["ssh", *ssh_args(client_key, dev.port), "console@127.0.0.1",
             f"key add '{line}'"],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        dev.wait_for_log(mark, r"command queued \(command slot busy\)",
                         count=2, timeout=30)

        out, err = restart.communicate(timeout=30)
        assert restart.returncode == 0, err
        assert "restart sequence completed" in out, out
        _out1, err1 = first.communicate(timeout=30)
        assert first.returncode == 0, err1
        _out2, err2 = second.communicate(timeout=30)
        assert second.returncode == 0, err2

        log = dev.log_since(mark)
        queued = [m.start() for m in
                  re.finditer(r"command queued \(command slot busy\)", log)]
        finished = log.find("sequence finished")
        regen_pos = log.find("host key regenerated")
        add_pos = log.find("key added #")
        assert len(queued) >= 2, log
        assert finished != -1 and regen_pos != -1 and add_pos != -1, log
        assert queued[0] < queued[1] < finished, log
        assert finished < regen_pos < add_pos, \
            "the queued commands did not run in arrival order"
        assert fingerprint_of(extra) in \
            ssh_run(client_key, dev.port, "key list").stdout
    finally:
        for proc in (restart, first, second):
            if proc is not None and proc.poll() is None:
                proc.kill()
                proc.communicate()


def test_slot_freed_before_closing_drain(conc_qemu, client_key):  # noqa: ARG001
    """QEMU-12: a queued command is admitted as soon as the running command's
    exit status is sent, not after its 2 s closing drain. Covers REQ-003-05."""
    dev = conc_qemu
    proxy = SshProxy(dev.port)
    restart = None
    queued = None
    try:
        restart = subprocess.Popen(
            ["ssh", *ssh_args(client_key, proxy.port), "console@127.0.0.1",
             "restart"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        dev.wait_for(r"pwr press", timeout=30)
        # The running session's client never receives the channel close, so
        # the server keeps that entry in its closing drain until the deadline.
        proxy.stall_downstream.set()
        mark = dev.log_mark()

        queued = subprocess.Popen(
            ["ssh", *ssh_args(client_key, dev.port), "console@127.0.0.1",
             "status"],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        dev.wait_for_log(mark, r"command queued \(command slot busy\)",
                         count=1, timeout=30)
        dev.wait_for(r"sequence finished", timeout=30)
        started = time.monotonic()
        out, err = queued.communicate(timeout=10)
        elapsed = time.monotonic() - started
        assert queued.returncode == 0, err
        assert "sessions: 1" in out, out
        assert elapsed < 1.5, \
            f"queued command waited {elapsed:.2f} s for the closing drain"
        assert restart.poll() is None, \
            "the draining session was released before the queued command ran"
    finally:
        if queued is not None and queued.poll() is None:
            queued.kill()
            queued.communicate()
        if restart is not None and restart.poll() is None:
            restart.kill()
            restart.wait(timeout=5)
        proxy.close()


def test_queued_restart_not_admitted_during_reboot(qemu, images, client_key):  # noqa: ARG001
    """QEMU-12: a restart command queued behind an upload that commits is not
    admitted while the reboot is pending; it ends with the reboot without
    running. Covers REQ-003-05, REQ-006-04, REQ-006-06."""
    v2_app, _ = images["v2"]
    mark = qemu.log_mark()
    upload = subprocess.Popen(scp_cmd(client_key, qemu.port, v2_app),
                              stdout=subprocess.DEVNULL, stderr=subprocess.PIPE,
                              text=True)
    restart = None
    try:
        qemu.wait_for_log(mark, r"scp receiving firmware\.bin", count=1, timeout=60)
        restart = subprocess.Popen(
            ["ssh", *ssh_args(client_key, qemu.port), "console@127.0.0.1",
             "restart"],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        qemu.wait_for_log(mark, r"command queued \(command slot busy\)",
                          count=1, timeout=30)

        qemu.wait_for_log(
            mark, r"update committed; the session closes, then the device reboots",
            count=1, timeout=300)
        qemu.wait_for_log(mark, r"reboot requested; restarting", count=1,
                          timeout=60, watch_crash=True)

        _out, err = restart.communicate(timeout=120)
        assert restart.returncode != 0, f"queued restart unexpectedly succeeded: {err}"
        _out_up, err_up = upload.communicate(timeout=120)
        assert upload.returncode == 0 or OTA_REBOOT_MARK in err_up, err_up

        log = qemu.log_since(mark)
        assert "session closed (reboot)" in log, log
        assert "pwr press" not in log, "the queued restart was admitted during the reboot"
        assert "sequence finished" not in log, log

        _wait_after_reboot(qemu)
        status = ssh_run(client_key, qemu.port, "status")
        assert status.returncode == 0, status.stderr
        assert re.search(r"^version: v2-test$", status.stdout, re.M), status.stdout
    finally:
        if restart is not None and restart.poll() is None:
            restart.kill()
            restart.communicate()
        if upload.poll() is None:
            upload.kill()
            upload.communicate()
