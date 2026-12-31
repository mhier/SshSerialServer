# SPDX-FileCopyrightText: 2026 Martin Hierholzer <martin.hierholzer@desy.de>
# SPDX-License-Identifier: GPL-3.0-only
"""QEMU-10 (fan mode + setting, CONFIG_APP_FAN_ENABLE=n build) - SPEC-012."""

from conftest import ssh_run  # noqa: F401


def test_fan_setting_and_persistence(qemu, client_key):  # noqa: ARG001
    """QEMU-10: fresh image: fan reports open/50/default; fan duty 30 ->
    restart -> open/30/nvs; fan 900 -> restart -> closed/900; fan off +
    restart -> the stored mode again; fan duty 0 rejected; fan duty 99
    clamped to 90 with the applied value reported.
    Covers REQ-009-06/07 (with the drive disabled)."""
    # Fresh image: the first-boot default is open loop at 50 percent.
    fan = ssh_run(client_key, qemu.port, "fan").stdout
    assert "fan_mode: open" in fan
    assert "fan_duty_pct: 50" in fan
    assert "fan_setting_duty_pct: 50" in fan
    assert "fan_setting_source: default" in fan
    assert "fan drive disabled in this build" in fan
    status = ssh_run(client_key, qemu.port, "status").stdout
    assert "fan_duty_pct: 50" in status
    assert "fan_setting_duty_pct: 50" in status

    # fan duty 0 is rejected (use fan off).
    assert ssh_run(client_key, qemu.port, "fan duty 0").returncode != 0

    # fan duty 99 is clamped to 90 with the applied value reported.
    clamped = ssh_run(client_key, qemu.port, "fan duty 99")
    assert clamped.returncode == 0
    assert "90" in clamped.stdout, clamped.stdout

    # Set open/30 and restart: the stored setting comes back with source nvs.
    assert ssh_run(client_key, qemu.port, "fan duty 30").returncode == 0
    qemu.reboot(client_key)
    fan = ssh_run(client_key, qemu.port, "fan").stdout
    assert "fan_mode: open" in fan
    assert "fan_duty_pct: 30" in fan
    assert "fan_setting_duty_pct: 30" in fan
    assert "fan_setting_source: nvs" in fan
    status = ssh_run(client_key, qemu.port, "status").stdout
    assert "fan_duty_pct: 30" in status
    assert "fan_setting_duty_pct: 30" in status

    # Closed loop with a setpoint of 900; out-of-range setpoints rejected.
    assert ssh_run(client_key, qemu.port, "fan 900").returncode == 0
    assert ssh_run(client_key, qemu.port, "fan 50").returncode != 0  # below 100
    assert ssh_run(client_key, qemu.port, "fan 9000").returncode != 0  # above 5000
    qemu.reboot(client_key)
    status = ssh_run(client_key, qemu.port, "status").stdout
    assert "fan_mode: closed" in status
    assert "fan_setpoint_rpm: 900" in status
    assert "fan_setting_duty_pct:" not in status
    fan = ssh_run(client_key, qemu.port, "fan").stdout
    assert "fan_mode: closed" in fan
    assert "fan_setpoint_rpm: 900" in fan
    assert "fan_setting_duty_pct:" not in fan

    # fan off is runtime only: after a restart the stored mode runs again.
    assert ssh_run(client_key, qemu.port, "fan off").returncode == 0
    qemu.reboot(client_key)
    status = ssh_run(client_key, qemu.port, "status").stdout
    assert "fan_mode: closed" in status
    assert "fan_setpoint_rpm: 900" in status