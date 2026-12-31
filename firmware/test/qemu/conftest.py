# SPDX-FileCopyrightText: 2026 Martin Hierholzer <martin.hierholzer@desy.de>
# SPDX-License-Identifier: GPL-3.0-only
"""QEMU smoke-test harness (SPEC-012, REQ-012).

Plain pytest + subprocess harness over `idf.py qemu` - the fallback documented
in REQ-012-01: the multi-image setup (v1/v2/v2r/nohist), the per-test flash
images and the OpenCores NIC host forwarding fall outside the single-app
workflow pytest-embedded-qemu provides.

Prerequisites (SPEC-012):
  - ESP-IDF 5.x environment: export IDF_PATH=/path/to/esp-idf
    (and IDF_TOOLS_PATH if the tools live outside ~/.espressif)
  - qemu-xtensa: python $IDF_PATH/tools/idf_tools.py install qemu-xtensa

The ephemeral client keypair lives in test/qemu/run/ (gitignored); it is
generated once and reused so the images stay build-cached across sessions
(no private key is ever committed, SPEC-001-08).
"""

import os
import re
import shlex
import shutil
import signal
import socket
import subprocess
import threading
import time
from pathlib import Path

import pytest

FIRMWARE_DIR = Path(__file__).resolve().parents[2]
QEMU_DIR = Path(__file__).resolve().parent
RUN_DIR = QEMU_DIR / "run"
BUILD_DIR = QEMU_DIR / "build"

SSH_USER = "console"
BOOT_TIMEOUT_S = 60
COMMAND_TIMEOUT_S = 60
# A power-cycle fallback boots before wait_after_restart() re-waits for the
# expected line. The boot is already complete, so every boot-time pattern has
# been printed; an absent one (a false rollback) is reported as
# FallbackBootMissed after this bounded settle window instead of the full
# restart timeout.
FALLBACK_SETTLE_TIMEOUT_S = 10

# CTest selects each QEMU test case individually and runs the qemu-images
# fixture setup test first, which builds the images, key and base flash image.
# The individual test processes must not rebuild or rewrite those shared
# artefacts; without the variable (direct pytest runs) they are built on demand.
PREBUILT = os.environ.get("QEMU_USE_PREBUILT") == "1"

# Espressif QEMU's default ESP32 eFuse image (same bytes idf.py qemu uses).
QEMU_ESP32_EFUSE = bytes.fromhex(
    "0000000000000000000000000080000000000000000010000000000000000000"
    "0000000000000000000000000000000000000000000000000000000000000000"
    "0000000000000000000000000000000000000000000000000000000000000000"
    "00000000000000000000000000000000000000000000000000000000"
)

# Espressif's QEMU esp32 machine does not fully reset the emulated
# interrupt/timer state across a software reset, so the boot after
# esp_restart() can crash in ESP-IDF startup (Guru Meditation) before
# app_main; every further software-reset boot then crashes as well, until
# the board is power-cycled (a fresh QEMU process).
CRASH_RE = re.compile(r"Guru Meditation Error")
# Reset cause line printed by the ROM on every boot; a firmware restart shows
# SW_CPU_RESET, a harness power cycle shows POWERON_RESET.
RESET_RE = re.compile(r"rst:0x[0-9a-f]+ \((SW_CPU_RESET|POWERON_RESET)\)")


class QemuCrash(Exception):
    """The emulated board panicked (Guru Meditation) where a healthy boot
    was expected."""


class FallbackBootMissed(pytest.fail.Exception):
    """The power-cycle fallback boot completed without the expected line.

    Raised only after the emulator fallback ran. test_rollback catches this
    for the known false rollback; every other caller fails the test with the
    fallback boot log."""

    def __init__(self, pattern: str, log: str):
        self.pattern = pattern
        self.log = log
        super().__init__(
            f"expected {pattern!r} missing after power-cycle fallback; "
            f"fallback boot log:\n{log}")


def _free_port(bind_addr: str = "127.0.0.1") -> int:
    """A host port that is free right now (QEMU user-mode forwarding)."""
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.bind((bind_addr, 0))
        return sock.getsockname()[1]


def non_loopback_ipv4() -> str | None:
    """A local non-loopback IPv4 address, or None when the host has none.

    QEMU user-mode networking translates loopback hostfwd connections to its
    virtual host address (10.0.2.2). A hostfwd bound to a non-loopback local
    address reaches the guest with that address as its source, which lets a
    test exercise the firmware's per-source admission buckets."""
    for target in (("192.0.2.1", 9), ("8.8.8.8", 53)):
        try:
            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
                sock.connect(target)
                address = sock.getsockname()[0]
        except OSError:
            continue
        if not address.startswith("127.") and address != "0.0.0.0":
            return address
    return None


def _idf_path() -> Path:
    idf = os.environ.get("IDF_PATH")
    if not idf:
        pytest.fail("IDF_PATH is not set; source the ESP-IDF export script first")
    return Path(idf)


def idf_env() -> dict:
    env = os.environ.copy()
    env["IDF_PATH"] = str(_idf_path())
    # The Espressif QEMU build links against libslirp; when the system lacks
    # it, a locally extracted copy (qemu-libs under the tools path, e.g. from
    # `apt-get download libslirp0` + `dpkg-deb -x`) is injected here.
    tools_path = Path(os.environ.get("IDF_TOOLS_PATH", Path.home() / ".espressif"))
    slirp = tools_path / "qemu-libs" / "usr" / "lib" / "x86_64-linux-gnu"
    if slirp.is_dir():
        existing = env.get("LD_LIBRARY_PATH", "")
        env["LD_LIBRARY_PATH"] = f"{slirp}:{existing}" if existing else str(slirp)
    return env


def run_idf(args: list[str], cwd: Path, timeout: int = 1800) -> subprocess.CompletedProcess:
    """Run idf.py inside the ESP-IDF environment."""
    export = _idf_path() / "export.sh"
    cmd = f"source {shlex.quote(str(export))} >/dev/null 2>&1 && idf.py {shlex.join(args)}"
    return subprocess.run(["bash", "-c", cmd], cwd=cwd, env=idf_env(),
                          capture_output=True, text=True, timeout=timeout)


# --- Images ------------------------------------------------------------------


@pytest.fixture(scope="session")
def client_key() -> Path:
    """The ephemeral Ed25519 client keypair (generated once, gitignored)."""
    RUN_DIR.mkdir(parents=True, exist_ok=True)
    key = RUN_DIR / "id_ed25519"
    if PREBUILT:
        if not key.exists():
            pytest.fail("prebuilt QEMU client key missing; run the qemu-images setup test first")
        return key
    if not key.exists():
        subprocess.run(["ssh-keygen", "-t", "ed25519", "-N", "", "-C",
                        "qemu-test@esp32serialconsole", "-f", str(key), "-q"],
                       check=True)
    return key


@pytest.fixture(scope="session")
def seed_key_line(client_key: Path) -> str:
    return (client_key.with_suffix(".pub")).read_text().strip()


def _build_image(name: str, seed_key_line: str, version_override: str = "",
                 extra_configs: list[str] | None = None) -> Path:
    """Build one test image and return the path to its flashable binary."""
    build = BUILD_DIR / name
    build.mkdir(parents=True, exist_ok=True)
    fragment = RUN_DIR / f"sdkconfig.{name}.fragment"
    lines = ["CONFIG_APP_QEMU_TEST=y", f'CONFIG_APP_SSH_ROOT_KEY="{seed_key_line}"']
    lines += extra_configs or []
    content = "\n".join(lines) + "\n"
    fragment.write_text(content)

    defaults_paths = [
        FIRMWARE_DIR / "sdkconfig.defaults",
        FIRMWARE_DIR / "sdkconfig.defaults.qemu",
        fragment,
    ]
    # kconfgen loads the defaults files but lets an existing sdkconfig win
    # over them, so an incremental build silently ignores a changed fragment
    # or changed defaults file. When either differs from the previous run,
    # drop the sdkconfig: it is regenerated from the defaults and the build
    # recompiles the parts the configuration affects.
    stamp = content + "\n---\n" + "\n---\n".join(path.read_text() for path in defaults_paths)
    marker = build / "sdkconfig.fragment"
    if not marker.exists() or marker.read_text() != stamp:
        sdkconfig = build / "sdkconfig"
        if sdkconfig.exists():
            sdkconfig.unlink()
        marker.write_text(stamp)

    defaults = ";".join(str(path) for path in defaults_paths)
    # The project requires the "Unix Makefiles" generator and keeps its
    # installed dependencies in the build directory (SPEC-001-10); an image
    # build shares the directory of the build that runs this suite.
    args = [
        "-B", str(build),
        "-G", "Unix Makefiles",
        f"-DSDKCONFIG_DEFAULTS={defaults}",
        f"-DSDKCONFIG={build / 'sdkconfig'}",
    ]
    deps_dir = os.environ.get("FW_DEPS_DIR")
    if deps_dir:
        args.append(f"-DFW_DEPS_DIR={deps_dir}")
    if version_override:
        args.append(f"-DFW_VERSION_OVERRIDE={version_override}")
    args.append("build")

    result = run_idf(args, FIRMWARE_DIR)
    if result.returncode != 0:
        pytest.fail(f"image {name} build failed (rc {result.returncode}):\n"
                    f"{result.stdout[-3000:]}\n{result.stderr[-3000:]}")
    bin_path = build / "esp32serialconsole.bin"
    assert bin_path.exists(), f"{bin_path} missing after build"
    return bin_path


@pytest.fixture(scope="session")
def images(client_key: Path, seed_key_line: str) -> dict[str, Path]:
    """All test images: v1 (default), v2 (distinct version), v2r (rollback
    test), nohist (history disabled), conc (shortened power-sequence timings
    for the concurrent-session cases) and handshake (shortened absolute
    handshake deadline). Returns {name: (app_bin, build_dir)}."""
    if PREBUILT:
        result: dict[str, tuple[Path, Path]] = {}
        for name in ("v1", "v1norollback", "v2", "v2r", "nohist", "conc",
                     "handshake"):
            app = BUILD_DIR / name / "esp32serialconsole.bin"
            if not app.exists():
                pytest.fail(f"prebuilt QEMU image {name} missing; "
                            "run the qemu-images setup test first")
            result[name] = (app, app.parent)
        return result

    def build(name: str, version_override: str = "",
              extra_configs: list[str] | None = None) -> tuple[Path, Path]:
        app = _build_image(name, seed_key_line, version_override, extra_configs)
        return app, app.parent

    return {
        "v1": build("v1"),
        # Rollback off for the base flash of the fixture-based tests: the
        # QEMU soft-reset crash can make the post-update boot crash before
        # it marks itself valid, and a rollback-enabled bootloader then
        # correctly rolls back to the old slot - a false rollback that would
        # break the update assertions. The rollback state machine itself is
        # covered by test_rollback (v1/v2r images).
        "v1norollback": build("v1norollback",
                              extra_configs=["CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=n"]),
        "v2": build("v2", version_override="v2-test"),
        "v2r": build("v2r", extra_configs=["CONFIG_APP_MARK_VALID_DISABLE=y"]),
        "nohist": build("nohist", extra_configs=["CONFIG_APP_RPI_HISTORY_ENABLE=n"]),
        # Shortened power-sequence timings (REQ-007-04, SPEC-012 QEMU-12):
        # restart/recovery still hold the command slot for seconds, short
        # enough for the concurrent-session cases.
        "conc": build("conc", extra_configs=[
            "CONFIG_APP_PWR_HARD_OFF_HOLD_MS=1000",
            "CONFIG_APP_PWR_OFF_WAIT_MS=1000",
            "CONFIG_APP_PWR_HOLD_MS=400",
            "CONFIG_APP_PWR_SETTLE_MS=500",
            "CONFIG_APP_BOOT_SEL_HOLD_MS=500",
        ]),
        "handshake": build("handshake", extra_configs=[
            "CONFIG_APP_SSH_HANDSHAKE_TIMEOUT_MS=5000",
        ]),
    }


def make_flash_image(images: dict, name: str, out: Path) -> Path:
    """Merge bootloader + partition table + app into a full 4 MB flash image
    (esptool.py merge_bin, SPEC-012 helper). QEMU's mtd drive requires a
    flash-sized image; the erased NVS/otadata partitions initialise on first
    boot (the app's NVS erase+retry handles the blank NVS)."""
    app, build = images[name]
    bootloader = build / "bootloader" / "bootloader.bin"
    partitions = build / "partition_table" / "partition-table.bin"
    assert bootloader.exists() and partitions.exists()
    # ESP32 (classic) boot layout: the bootloader goes at 0x1000 (the first
    # 4 KiB stay erased), the partition table at 0x8000, the first app at
    # 0x10000 - exactly what esptool write_flash uses for this target.
    cmd = (
        f"source '{_idf_path() / 'export.sh'}' >/dev/null 2>&1 && "
        f"esptool.py --chip esp32 merge_bin --fill-flash-size 4MB -o '{out}' "
        f"0x1000 '{bootloader}' 0x8000 '{partitions}' 0x10000 '{app}'"
    )
    proc = subprocess.run(["bash", "-c", cmd], cwd=FIRMWARE_DIR, env=idf_env(),
                          capture_output=True, text=True, timeout=120)
    if proc.returncode != 0:
        pytest.fail(f"merge_bin failed for {name} (rc {proc.returncode}):\n"
                    f"{proc.stdout[-2000:]}\n{proc.stderr[-2000:]}")
    return out


@pytest.fixture(scope="session")
def flash_base(images: dict) -> Path:
    """The base flash image for the fixture-based tests: the rollback-off
    variant (see the images fixture); copied per test unless persistence is
    checked."""
    RUN_DIR.mkdir(parents=True, exist_ok=True)
    flash = RUN_DIR / "flash-v1-base.bin"
    if PREBUILT:
        if not flash.exists():
            pytest.fail("prebuilt base flash image missing; "
                        "run the qemu-images setup test first")
        return flash
    return make_flash_image(images, "v1norollback", flash)


# --- QEMU device -------------------------------------------------------------


class QemuDevice:
    """One `idf.py qemu` instance with UART0 on pipes and an SSH forward."""

    def __init__(self, flash_file: Path, name: str,
                 extra_source: str | None = None):
        self.flash_file = flash_file
        self.name = name
        self.extra_source = extra_source
        self.extra_source_port: int | None = None
        self.log_path = RUN_DIR / f"qemu-{name}.log"
        self._log = None
        self._lines: list[str] = []
        self._cursor = 0
        self._base = 0
        self._start()

    def _start(self) -> None:
        """Start QEMU on the flash image and pump its UART0 output.

        Launching qemu-system-xtensa directly (instead of `idf.py qemu`)
        avoids an implicit make in the shared v1 build directory, so CTest
        can run several QEMU tests in parallel."""
        RUN_DIR.mkdir(parents=True, exist_ok=True)
        self.port = _free_port()
        self.extra_source_port = None
        extra_forward = ""
        if self.extra_source is not None:
            self.extra_source_port = _free_port(self.extra_source)
            extra_forward = (
                f",hostfwd=tcp:{self.extra_source}:{self.extra_source_port}-:22")
        # Append: after a power cycle the log keeps the earlier boots.
        self._log = self.log_path.open("a" if self.log_path.exists() else "w")
        # Per-device eFuse copy, so parallel QEMU instances never share it.
        efuse = RUN_DIR / f"qemu-efuse-{self.name}.bin"
        efuse.write_bytes(QEMU_ESP32_EFUSE)
        export = _idf_path() / "export.sh"
        cmd = (
            f"source {shlex.quote(str(export))} >/dev/null 2>&1 && "
            f"exec qemu-system-xtensa -M esp32 -m 4M "
            f"-drive file={shlex.quote(str(self.flash_file))},if=mtd,format=raw "
            f"-drive file={shlex.quote(str(efuse))},if=none,format=raw,id=efuse "
            f"-global driver=nvram.esp32.efuse,property=drive,value=efuse "
            f"-global driver=timer.esp32.timg,property=wdt_disable,value=true "
            f"-nographic -serial mon:stdio "
            f"-nic user,model=open_eth,hostfwd=tcp::{self.port}-:22"
            f"{extra_forward}"
        )
        self._proc = subprocess.Popen(
            ["bash", "-c", cmd],
            cwd=FIRMWARE_DIR,
            env=idf_env(),
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            stdin=subprocess.PIPE,
            text=True,
            bufsize=1,
            start_new_session=True,
        )
        self._base += len(self._lines)
        self._lines = []
        self._cursor = 0
        self._eof = False
        self._cond = threading.Condition()
        self._pump_thread = threading.Thread(target=self._pump, daemon=True)
        self._pump_thread.start()

    def _pump(self) -> None:
        """Drain UART0 continuously into the log file and the line buffer.

        Output produced while a test is busy (session logs, restart banners)
        would otherwise sit unread in the pipe and never reach the log."""
        stdout = self._proc.stdout
        assert stdout is not None
        for line in stdout:
            with self._cond:
                self._lines.append(line)
                self._log.write(line)
                self._log.flush()
                self._cond.notify_all()
        with self._cond:
            self._eof = True
            self._cond.notify_all()

    def wait_for(self, pattern: str, timeout: float = BOOT_TIMEOUT_S,
                 watch_crash: bool = False) -> str:
        """Wait for the next (not yet consumed) line matching pattern.

        With watch_crash set, a Guru Meditation panic raises QemuCrash
        instead of being scanned past: the crash loops until the board is
        power-cycled, so waiting out the timeout only wastes time."""
        rx = re.compile(pattern)
        deadline = time.time() + timeout
        with self._cond:
            while True:
                while self._cursor < len(self._lines):
                    line = self._lines[self._cursor]
                    self._cursor += 1
                    if rx.search(line):
                        return line
                    if watch_crash and CRASH_RE.search(line):
                        raise QemuCrash(
                            f"QEMU {self.name} panicked while waiting for "
                            f"{pattern!r}: {line.strip()}")
                if self._eof:
                    pytest.fail(
                        f"QEMU {self.name} exited while waiting for {pattern!r}")
                remaining = deadline - time.time()
                if remaining <= 0:
                    pytest.fail(
                        f"timeout waiting for {pattern!r} on QEMU {self.name}")
                self._cond.wait(min(remaining, 0.5))

    def log_mark(self) -> int:
        """Mark the current position in the UART0 line stream.

        The log file is appended across runs and restarts, so a test that
        counts lines must only look at its own output."""
        with self._cond:
            return self._base + len(self._lines)

    def log_since(self, mark: int) -> str:
        """The UART0 output received after `log_mark` returned `mark`.

        A power cycle starts a fresh line buffer, so a mark taken before it
        yields the output of the new boot."""
        with self._cond:
            start = max(0, mark - self._base)
            return "".join(self._lines[start:])

    def wait_for_log(self, mark: int, pattern: str, count: int = 1,
                     timeout: float = BOOT_TIMEOUT_S,
                     watch_crash: bool = False) -> list[str]:
        """Wait until `pattern` matched at least `count` lines after `mark`."""
        rx = re.compile(pattern)
        deadline = time.time() + timeout
        with self._cond:
            while True:
                start = max(0, mark - self._base)
                matches: list[str] = []
                for line in self._lines[start:]:
                    if rx.search(line):
                        matches.append(line)
                    elif watch_crash and CRASH_RE.search(line):
                        raise QemuCrash(
                            f"QEMU {self.name} panicked while waiting for "
                            f"{pattern!r}: {line.strip()}")
                if len(matches) >= count:
                    return matches
                if self._eof:
                    pytest.fail(
                        f"QEMU {self.name} exited while waiting for "
                        f"{pattern!r} after log mark")
                remaining = deadline - time.time()
                if remaining <= 0:
                    pytest.fail(
                        f"timeout waiting for {pattern!r} (count {count}) "
                        f"on QEMU {self.name}")
                self._cond.wait(min(remaining, 0.5))

    def boot(self, timeout: float = BOOT_TIMEOUT_S) -> None:
        """Wait until the firmware is up and the emulated Ethernet has an IP
        (SSH is only reachable from the host after DHCP)."""
        self.wait_for(r"boot complete", timeout=timeout)
        self.wait_for(r"netif: ethernet IP: \d+\.\d+\.\d+\.\d+",
                      timeout=timeout)

    def power_cycle(self, timeout: float = BOOT_TIMEOUT_S) -> None:
        """Restart the QEMU process on the same flash image and wait for the
        boot. The flash file holds the persisted state, so this is a power
        cycle of the emulated board."""
        self._stop_process()
        self._start()
        self.boot(timeout=timeout)

    def reboot(self, client_key: Path) -> None:
        """Request a restart over SSH and wait for the next boot.

        The device's own reboot marker is waited for first: an earlier boot
        may have left an unconsumed "boot complete" line in the buffer, and
        matching that stale line would return before this reboot happened.
        The marker can only be printed after the command was dispatched, so
        a firmware that never restarts fails the wait instead of being
        papered over by a power cycle.

        Espressif's QEMU esp32 machine intermittently stalls the second-stage
        bootloader after a software reset (the partition table is printed,
        then nothing), and the boot after a software reset can crash in
        ESP-IDF startup (Guru Meditation, CRASH_RE). Only such an unfinished
        software-reset boot falls back to a power cycle; see
        wait_boot_after_restart()."""
        try:
            ssh_run(client_key, self.port, "reboot", timeout=30)
        except subprocess.TimeoutExpired:
            pass  # the reset drops the connection; the marker proves dispatch
        self.wait_for(r"reboot requested; restarting", timeout=60,
                      watch_crash=True)
        self.wait_boot_after_restart()

    def _emulated_reset_unfinished(self) -> bool:
        """True when the current boot started from a firmware software reset
        and never reached "boot complete".

        Only this emulator failure (the ESP32 machine does not fully reset
        its timer and interrupt state, SPEC-012) justifies the power-cycle
        fallback. A boot that completed, or a device that never software-
        reset, is a firmware defect the test has to report."""
        with self._cond:
            reset_index = -1
            soft_reset = False
            complete_index = -1
            for index, line in enumerate(self._lines):
                match = RESET_RE.search(line)
                if match:
                    reset_index = index
                    soft_reset = match.group(1) == "SW_CPU_RESET"
                elif "boot complete" in line:
                    complete_index = index
            return soft_reset and reset_index > complete_index

    def wait_boot_after_restart(self, timeout: float = 60) -> None:
        """Wait for the boot that follows a firmware software reset.

        Falls back to a power cycle only when the emulated software-reset
        boot stalls or crashes, and the fallback boot has to reach "boot
        complete" as well; a missing restart is never masked."""
        try:
            self.wait_for(r"boot complete", timeout=timeout, watch_crash=True)
        except (pytest.fail.Exception, QemuCrash):
            if not self._emulated_reset_unfinished():
                raise
            self.power_cycle(timeout=timeout)

    def _stop_process(self) -> None:
        """Stop QEMU including the whole process group (idf.py -> qemu)."""
        proc = self._proc
        if proc.poll() is None:
            try:
                os.killpg(os.getpgid(proc.pid), signal.SIGTERM)
            except ProcessLookupError:
                pass
            try:
                proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                os.killpg(os.getpgid(proc.pid), signal.SIGKILL)
                proc.wait(timeout=5)
        if proc.stdin is not None:
            proc.stdin.close()
        self._pump_thread.join(timeout=5)
        self._log.close()

    def stop(self) -> None:
        """Stop QEMU."""
        self._stop_process()

    def send_ctrl_close(self) -> None:
        """Send Ctrl-] (the bridge escape) on the QEMU stdin... not used for
        the SSH bridge; kept for completeness."""
        if self._proc.stdin:
            self._proc.stdin.write("\x1d")
            self._proc.stdin.flush()


def wait_after_restart(device: QemuDevice, pattern: str,
                       timeout: float = 120) -> None:
    """Wait for a line expected after a firmware-initiated restart.

    Falls back to a power cycle only when the emulated software-reset boot
    stalls or crashes (see QemuDevice.reboot); the expected line is then
    awaited again on the fallback boot. On a completed fallback boot the
    re-wait uses at most FALLBACK_SETTLE_TIMEOUT_S: boot-time lines have
    already been printed, so a missing one is still reported as
    FallbackBootMissed with the fallback boot log, but without waiting out
    the full restart timeout. Ordinary callers fail the test instead of the
    power cycle masking the missing line."""
    try:
        device.wait_for(pattern, timeout=timeout, watch_crash=True)
    except (pytest.fail.Exception, QemuCrash):
        if not device._emulated_reset_unfinished():
            raise
        mark = device.log_mark()
        device.power_cycle(timeout=timeout)
        fallback_log = device.log_since(mark)
        rewait_timeout = timeout
        if "boot complete" in fallback_log:
            rewait_timeout = min(timeout, FALLBACK_SETTLE_TIMEOUT_S)
        try:
            device.wait_for_log(mark, pattern, timeout=rewait_timeout,
                                watch_crash=True)
        except pytest.fail.Exception as exc:
            raise FallbackBootMissed(pattern,
                                     device.log_since(mark)) from exc


@pytest.fixture
def fresh_flash(flash_base: Path, request) -> Path:
    """A per-test copy of the v1 flash image (fresh flash unless the test
    says otherwise)."""
    RUN_DIR.mkdir(parents=True, exist_ok=True)
    flash = RUN_DIR / f"flash-{request.node.name}.bin"
    shutil.copyfile(flash_base, flash)
    return flash


@pytest.fixture
def qemu(fresh_flash: Path):
    device = QemuDevice(fresh_flash, fresh_flash.stem)
    try:
        device.boot()
    except BaseException:
        device.stop()
        raise
    yield device
    device.stop()


# --- SSH/SCP helpers ----------------------------------------------------------


# Every boot of a fresh flash image generates a new host key, so the harness
# does not pin the host identity (the host key itself is covered by `hostkey
# fp` and the persistence test). A shared known_hosts file would instead break
# whenever the kernel hands out a local port that was used before.
_HOST_KEY_OPTS = [
    "-o", "UserKnownHostsFile=/dev/null",
    "-o", "StrictHostKeyChecking=no",
    "-o", "ConnectTimeout=10",
    "-o", "LogLevel=ERROR",
]


def ssh_args(client_key: Path, port: int) -> list[str]:
    return [
        "-p", str(port),
        "-i", str(client_key),
        *_HOST_KEY_OPTS,
    ]


def ssh_run(client_key: Path, port: int, command: str,
            timeout: int = COMMAND_TIMEOUT_S,
            extra_opts: list[str] | None = None,
            host: str = "127.0.0.1") -> subprocess.CompletedProcess:
    opts = ssh_args(client_key, port)
    if extra_opts:
        opts = extra_opts + opts
    return subprocess.run(
        ["ssh", *opts, f"{SSH_USER}@{host}", command],
        capture_output=True, text=True, timeout=timeout,
    )


def scp_put(client_key: Path, port: int, local: Path, dest: str = "/firmware.bin",
            timeout: int = 300) -> subprocess.CompletedProcess:
    return subprocess.run(
        ["scp", "-O", "-P", str(port), "-i", str(client_key),
         *_HOST_KEY_OPTS,
         str(local), f"{SSH_USER}@127.0.0.1:{dest}"],
        capture_output=True, text=True, timeout=timeout,
    )


OTA_REBOOT_MARK = "Update successful; rebooting"


def scp_put_ota(client_key: Path, port: int, local: Path,
                timeout: int = 300) -> None:
    """Upload an OTA image to /firmware.bin, tolerating the reboot drop.

    A committed image reboots the device immediately (REQ-006-04), so the scp
    client sees the channel close after the marker instead of a clean exit.
    """
    result = scp_put(client_key, port, local, timeout=timeout)
    if result.returncode == 0 or OTA_REBOOT_MARK in result.stderr:
        return
    pytest.fail(f"scp failed: {result.stderr}")