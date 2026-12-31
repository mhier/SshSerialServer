# SPDX-FileCopyrightText: 2026 Martin Hierholzer <martin.hierholzer@desy.de>
# SPDX-License-Identifier: GPL-3.0-only
"""QEMU-01 (boot smoke) and QEMU-02 (persistence) - SPEC-012."""

import re
import shutil
import subprocess

from conftest import (QemuDevice, RUN_DIR, flash_base,  # noqa: F401
                      make_flash_image, ssh_run)


def test_boot_smoke(qemu, images, client_key):  # noqa: ARG001
    """QEMU-01: fresh image boots: NVS init, LittleFS mount, host-key
    generation + fingerprint on UART0, SSH listening on the emulated
    Ethernet. Covers REQ-002-01/03/04, REQ-003-02, REQ-010-03."""
    log = qemu.log_since(0)
    assert re.search(r"ESP32SerialConsole \S+", log), "version banner missing"
    assert "littlefs: mounted" in log, "LittleFS mount result missing"
    assert re.search(r"host key fingerprint: SHA256:[A-Za-z0-9+/]+", log), \
        "host-key fingerprint missing"
    assert "authorized keys: 1" in log, "seed key not imported"
    assert "free heap after init:" in log, "boot diagnostics incomplete"

    # Warning-only steps 6-7 still run before boot completes, in REQ-002-01
    # order: fan setting load/publish, then UART history reader start.
    fan_pos = log.find("fan setting default:")
    reader_pos = log.find("UART2 history reader started")
    boot_pos = log.find("boot complete")
    assert fan_pos >= 0, "fan setting load marker missing"
    assert reader_pos >= 0, "UART history reader start marker missing"
    assert boot_pos >= 0, "boot complete marker missing"
    assert fan_pos < reader_pos < boot_pos, \
        "warning-only fan/reader init order or boot completion changed"

    # SSH is reachable on the emulated Ethernet.
    result = ssh_run(client_key, qemu.port, "status")
    assert result.returncode == 0, result.stderr
    assert "version:" in result.stdout


def test_persistence(images, client_key, tmp_path, flash_base):  # noqa: ARG001
    """QEMU-02: re-run QEMU on the same flash file: identical host-key
    fingerprint, NVS keys still present, fan setting read back unchanged.
    Covers REQ-002-03, REQ-003-02, REQ-004-04, REQ-009-06."""
    flash = RUN_DIR / "flash-persistence.bin"
    shutil.copyfile(flash_base, flash)

    # First run: set a fan duty and add a key.
    dev = QemuDevice(flash, "persist-1")
    dev.boot()
    fp1 = re.search(r"host key fingerprint: (SHA256:\S+)",
                    dev.log_since(0)).group(1)
    assert ssh_run(client_key, dev.port, "fan duty 30").returncode == 0
    pub2 = (client_key.with_suffix(".pub")).read_text().strip()
    # A second, distinct key line for the add test.
    import subprocess
    extra = tmp_path / "extra_key"
    subprocess.run(["ssh-keygen", "-t", "ed25519", "-N", "", "-C", "persist@test",
                    "-f", str(extra), "-q"], check=True)
    extra_line = extra.with_suffix(".pub").read_text().strip()
    assert ssh_run(client_key, dev.port, f"key add '{extra_line}'").returncode == 0
    dev.stop()

    # Second run on the same flash file.
    dev2 = QemuDevice(flash, "persist-2")
    dev2.boot()
    fp2 = re.search(r"host key fingerprint: (SHA256:\S+)",
                    dev2.log_since(0)).group(1)
    assert fp1 == fp2, "host key fingerprint changed across a re-run"

    status = ssh_run(client_key, dev2.port, "status").stdout
    assert "fan_mode: open" in status
    assert "fan_duty_pct: 30" in status  # live duty reflects the stored setting
    assert "fan_setting_duty_pct: 30" in status
    fan = ssh_run(client_key, dev2.port, "fan").stdout
    assert "fan_duty_pct: 30" in fan
    assert "fan_setting_duty_pct: 30" in fan
    assert "fan_setting_source: nvs" in fan
    keylist = ssh_run(client_key, dev2.port, "key list").stdout
    assert "persist@test" in keylist, "NVS key not persisted"
    dev2.stop()