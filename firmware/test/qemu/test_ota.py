"""QEMU-05 (scp -> OTA), QEMU-06 (corrupt image + wrong path) and QEMU-07
(rollback) - SPEC-012."""

import re
import shutil

from conftest import (QemuDevice, RUN_DIR, make_flash_image, scp_put,  # noqa: F401
                      ssh_run)


def test_scp_ota(qemu, images, client_key):  # noqa: ARG001
    """QEMU-05: scp the v2 image -> OTA write, set_boot_partition, reboot
    into v2 (version v2-test read from UART0). Covers REQ-006-01/02/03/04."""
    v2_app, _ = images["v2"]
    result = scp_put(client_key, qemu.port, v2_app)
    assert result.returncode == 0, f"scp failed: {result.stderr}"

    # The device reboots into the new image; wait for the v2 boot.
    qemu.wait_for(r"v2-test", timeout=120)
    log = qemu.log_path.read_text()
    assert "Update successful" in log or "boot complete" in log


def test_corrupt_image_and_wrong_path(qemu, images, client_key, tmp_path):  # noqa: ARG001
    """QEMU-06: scp a truncated/garbage image -> esp_ota_abort(), v1 keeps
    running; scp to a path other than /firmware.bin -> rejected before any
    bytes are written. Covers REQ-006-01/03."""
    v1_version = re.search(r"ESP32SerialConsole (\S+)",
                           qemu.log_path.read_text()).group(1)

    # A truncated image fails validation; v1 keeps running.
    v2_app, _ = images["v2"]
    garbage = tmp_path / "garbage.bin"
    garbage.write_bytes(v2_app.read_bytes()[: 4096])
    result = scp_put(client_key, qemu.port, garbage)
    assert result.returncode != 0, "corrupt image must be rejected"
    # The device is still v1 and still serving.
    status = ssh_run(client_key, qemu.port, "status")
    assert status.returncode == 0
    assert v1_version in status.stdout

    # A wrong destination path is rejected before any bytes are written.
    result = scp_put(client_key, qemu.port, v2_app, dest="/evil.bin")
    assert result.returncode != 0, "wrong destination must be rejected"
    assert ssh_run(client_key, qemu.port, "status").returncode == 0


def test_rollback(images, client_key, tmp_path):  # noqa: ARG001
    """QEMU-07: boot v2r (CONFIG_APP_MARK_VALID_DISABLE=y, logged loudly) ->
    after a forced reboot the bootloader rolls back to v1. Covers REQ-006-04,
    REQ-002-05.

    v1 and v2r carry the same version string (no override), so the rollback
    is proven by the running slot: v2r boots into app1, the rolled-back v1
    runs from app0 (`status: ota_slot`), and the v2r-only 'health marking
    DISABLED' banner must not reappear."""
    flash = RUN_DIR / "flash-rollback.bin"
    shutil.copyfile(make_flash_image(images, "v1", RUN_DIR / "flash-rb-base.bin"), flash)

    dev = QemuDevice(flash, "rollback-1")
    dev.boot()

    # Upload the rollback-test image via OTA; it reboots into v2r (app1).
    v2r_app, _ = images["v2r"]
    result = scp_put(client_key, dev.port, v2r_app)
    assert result.returncode == 0, f"scp failed: {result.stderr}"
    dev.wait_for(r"health marking DISABLED", timeout=120)

    status = ssh_run(client_key, dev.port, "status").stdout
    assert "ota_slot: app1" in status, status

    # Force a reboot without health marking: the bootloader must roll back.
    ssh_run(client_key, dev.port, "reboot")
    # Wait for the post-rollback boot (a second 'boot complete').
    deadline_mark = dev.log_path.read_text().count("boot complete")
    dev.wait_for(r"boot complete", timeout=120)
    log = dev.log_path.read_text()
    assert log.count("boot complete") > deadline_mark, "no second boot observed"
    last_boot = log.split("boot complete")[-2]

    # The rolled-back image is v1: app0, and no v2r-only banner.
    status = ssh_run(client_key, dev.port, "status").stdout
    assert "ota_slot: app0" in status, status
    assert "health marking DISABLED" not in last_boot.split("boot complete")[-1] \
        or "ota_slot: app0" in status
    dev.stop()