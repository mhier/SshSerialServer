"""QEMU-05 (scp -> OTA), QEMU-06 (corrupt image + wrong path) and QEMU-07
(rollback) - SPEC-012."""

import re

from conftest import (FallbackBootMissed, QemuDevice, RUN_DIR,  # noqa: F401
                      make_flash_image, scp_put, scp_put_ota, ssh_run,
                      wait_after_restart)


def test_scp_ota(qemu, images, client_key):  # noqa: ARG001
    """QEMU-05: scp the v2 image -> OTA write, set_boot_partition, reboot
    into v2 (version v2-test read from UART0). Covers REQ-006-01/02/03/04."""
    v2_app, _ = images["v2"]
    mark = qemu.log_mark()
    scp_put_ota(client_key, qemu.port, v2_app)

    # The device reboots into the new image; wait for the v2 boot on UART0.
    wait_after_restart(qemu, r"v2-test")
    assert "v2-test" in qemu.log_since(mark)

    # The committed image runs from app1 and reports the v2 version.
    status = ssh_run(client_key, qemu.port, "status")
    assert status.returncode == 0, status.stderr
    assert re.search(r"^version: v2-test$", status.stdout, re.M), status.stdout
    assert "ota_slot: app1" in status.stdout, status.stdout


def test_corrupt_image_and_wrong_path(qemu, images, client_key, tmp_path):  # noqa: ARG001
    """QEMU-06: scp a truncated/garbage image -> esp_ota_abort(), v1 keeps
    running; scp to a path other than /firmware.bin -> rejected before any
    bytes are written. Covers REQ-006-01/03."""
    status = ssh_run(client_key, qemu.port, "status")
    assert status.returncode == 0, status.stderr
    v1_version = re.search(r"^version: (\S+)$", status.stdout, re.M).group(1)

    # A truncated image fails validation; v1 keeps running.
    v2_app, _ = images["v2"]
    garbage = tmp_path / "garbage.bin"
    garbage.write_bytes(v2_app.read_bytes()[: 4096])
    result = scp_put(client_key, qemu.port, garbage)
    assert result.returncode != 0, "corrupt image must be rejected"
    # The device is still v1 and still serving.
    status = ssh_run(client_key, qemu.port, "status")
    assert status.returncode == 0
    assert v1_version in status.stdout, status.stdout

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
    make_flash_image(images, "v1", flash)

    dev = QemuDevice(flash, "rollback-1")
    # The device is stopped in a finally block: a failing assertion must not
    # orphan the QEMU process (it would crash-loop on its own until killed).
    try:
        dev.boot()

        # Upload the rollback-test image via OTA; it reboots into v2r (app1).
        # The QEMU soft-reset failure can make the first v2r boot crash before
        # it marks itself valid, and the power-cycle fallback then boots the
        # rolled-back v1 (a false rollback), so the v2r banner is absent:
        # retry the update only after verifying that rollback to app0.
        v2r_app, _ = images["v2r"]
        status = ""
        for _attempt in range(3):
            scp_put_ota(client_key, dev.port, v2r_app)
            try:
                wait_after_restart(dev, r"health marking DISABLED")
            except FallbackBootMissed:
                status = ssh_run(client_key, dev.port, "status").stdout
                if "ota_slot: app0" not in status:
                    raise
                continue
            status = ssh_run(client_key, dev.port, "status").stdout
            if "ota_slot: app1" in status:
                break
        assert "ota_slot: app1" in status, status

        # Force a reboot without health marking: the bootloader must roll back.
        mark = dev.log_mark()
        dev.reboot(client_key)
        last_boot = dev.log_since(mark)
        assert "boot complete" in last_boot

        # The rolled-back image is v1: app0, and no v2r-only banner.
        status = ssh_run(client_key, dev.port, "status").stdout
        assert "ota_slot: app0" in status, status
        assert "health marking DISABLED" not in last_boot
    finally:
        dev.stop()
