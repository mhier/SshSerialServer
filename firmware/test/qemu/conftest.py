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


def _free_port() -> int:
    """A host port that is free right now (QEMU user-mode forwarding)."""
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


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
    # A fresh known_hosts per session: fresh flash images regenerate the host
    # key, and stale entries would break StrictHostKeyChecking=accept-new.
    kh = RUN_DIR / "known_hosts"
    if kh.exists():
        kh.unlink()
    key = RUN_DIR / "id_ed25519"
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
    fragment.write_text("\n".join(lines) + "\n")

    defaults = ";".join([
        str(FIRMWARE_DIR / "sdkconfig.defaults"),
        str(FIRMWARE_DIR / "sdkconfig.defaults.qemu"),
        str(fragment),
    ])
    args = [
        "-B", str(build),
        f"-DSDKCONFIG_DEFAULTS={defaults}",
        f"-DSDKCONFIG={build / 'sdkconfig'}",
    ]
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
    test), nohist (history disabled). Returns {name: (app_bin, build_dir)}."""
    def build(name: str, version_override: str = "",
              extra_configs: list[str] | None = None) -> tuple[Path, Path]:
        app = _build_image(name, seed_key_line, version_override, extra_configs)
        return app, app.parent

    return {
        "v1": build("v1"),
        "v2": build("v2", version_override="v2-test"),
        "v2r": build("v2r", extra_configs=["CONFIG_APP_MARK_VALID_DISABLE=y"]),
        "nohist": build("nohist", extra_configs=["CONFIG_APP_RPI_HISTORY_ENABLE=n"]),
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
    """The base v1 flash image (copied per test unless persistence is
    checked)."""
    RUN_DIR.mkdir(parents=True, exist_ok=True)
    return make_flash_image(images, "v1", RUN_DIR / "flash-v1-base.bin")


# --- QEMU device -------------------------------------------------------------


class QemuDevice:
    """One `idf.py qemu` instance with UART0 on pipes and an SSH forward."""

    def __init__(self, flash_file: Path, name: str):
        RUN_DIR.mkdir(parents=True, exist_ok=True)
        self.name = name
        self.port = _free_port()
        self.log_path = RUN_DIR / f"qemu-{name}.log"
        self._log = self.log_path.open("w")
        export = _idf_path() / "export.sh"
        cmd = (
            f"source '{export}' >/dev/null 2>&1 && "
            f"idf.py -B '{BUILD_DIR / 'v1'}' qemu "
            f"--flash-file '{flash_file}' "
            f"--qemu-extra-args '-nic user,model=open_eth,"
            f"hostfwd=tcp::{{port}}-:22'"
        ).format(port=self.port)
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

    def _readline(self, timeout: float) -> str | None:
        deadline = time.time() + timeout
        while time.time() < deadline:
            if self._proc.poll() is not None:
                return None
            line = self._proc.stdout.readline()
            if line:
                self._log.write(line)
                self._log.flush()
                return line
            time.sleep(0.05)
        return None

    def wait_for(self, pattern: str, timeout: float = BOOT_TIMEOUT_S) -> str:
        rx = re.compile(pattern)
        deadline = time.time() + timeout
        while time.time() < deadline:
            line = self._readline(max(0.5, deadline - time.time()))
            if line is None:
                pytest.fail(f"QEMU {self.name} exited while waiting for {pattern!r}")
            if rx.search(line):
                return line
        pytest.fail(f"timeout waiting for {pattern!r} on QEMU {self.name}")

    def boot(self) -> None:
        """Wait until the firmware is up and the emulated Ethernet has an IP
        (SSH is only reachable from the host after DHCP)."""
        self.wait_for(r"boot complete")
        self.wait_for(r"netif: ethernet IP: \d+\.\d+\.\d+\.\d+")

    def stop(self) -> None:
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
        self._log.close()

    def send_ctrl_close(self) -> None:
        """Send Ctrl-] (the bridge escape) on the QEMU stdin... not used for
        the SSH bridge; kept for completeness."""
        if self._proc.stdin:
            self._proc.stdin.write("\x1d")
            self._proc.stdin.flush()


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


def known_hosts_path() -> Path:
    RUN_DIR.mkdir(parents=True, exist_ok=True)
    return RUN_DIR / "known_hosts"


def ssh_args(client_key: Path, port: int) -> list[str]:
    return [
        "-p", str(port),
        "-i", str(client_key),
        "-o", f"UserKnownHostsFile={known_hosts_path()}",
        "-o", "StrictHostKeyChecking=accept-new",
        "-o", "ConnectTimeout=10",
        "-o", "LogLevel=ERROR",
    ]


def ssh_run(client_key: Path, port: int, command: str,
            timeout: int = COMMAND_TIMEOUT_S,
            extra_opts: list[str] | None = None) -> subprocess.CompletedProcess:
    opts = ssh_args(client_key, port)
    if extra_opts:
        opts = extra_opts + opts
    return subprocess.run(
        ["ssh", *opts, f"{SSH_USER}@127.0.0.1", command],
        capture_output=True, text=True, timeout=timeout,
    )


def scp_put(client_key: Path, port: int, local: Path, dest: str = "/firmware.bin",
            timeout: int = 300) -> subprocess.CompletedProcess:
    return subprocess.run(
        ["scp", "-O", "-P", str(port), "-i", str(client_key),
         "-o", f"UserKnownHostsFile={known_hosts_path()}",
         "-o", "StrictHostKeyChecking=accept-new",
         "-o", "ConnectTimeout=10", "-o", "LogLevel=ERROR",
         str(local), f"{SSH_USER}@127.0.0.1:{dest}"],
        capture_output=True, text=True, timeout=timeout,
    )