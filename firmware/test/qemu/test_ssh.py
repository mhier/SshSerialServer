# SPDX-FileCopyrightText: 2026 Martin Hierholzer <martin.hierholzer@desy.de>
# SPDX-License-Identifier: GPL-3.0-only
"""QEMU-03 (SSH auth with a real client) and QEMU-04 (key commands) -
SPEC-012."""

import re
import subprocess
from pathlib import Path

from conftest import ssh_run  # noqa: F401


def fingerprint_of(key: Path) -> str:
    """SHA256 fingerprint of a keypair's public key (the keyring identity)."""
    out = subprocess.run(["ssh-keygen", "-lf", str(key.with_suffix(".pub"))],
                         capture_output=True, text=True, check=True).stdout
    return out.split()[1]


def test_ssh_auth(qemu, client_key):  # noqa: ARG001
    """QEMU-03: host ssh with the bootstrap key -> help, status, fan; wrong
    key rejected; password/keyboard-interactive refused; every former menu
    action answered by its exec command; exit statuses; hostkey
    fp/regen round trip. Covers REQ-003-03/04/06, REQ-005."""
    # Valid key: the basic commands answer.
    for cmd in ("help", "status", "fan"):
        result = ssh_run(client_key, qemu.port, cmd)
        assert result.returncode == 0, f"{cmd} failed: {result.stderr}"
    status_out = ssh_run(client_key, qemu.port, "status").stdout
    assert "net_backend: qemu_eth" in status_out, status_out
    assert "eth_link:" in status_out, status_out
    assert "rssi:" not in status_out, status_out
    assert "wifi_retry:" not in status_out, status_out
    help_out = ssh_run(client_key, qemu.port, "help").stdout
    assert "ESP32 Serial Console" in help_out
    assert "scp -P" in help_out, "the scp line is part of the help text"
    assert "ssh without a command" in help_out, "the interactive console hint is part of the help text"

    # The pty-req must be accepted (REQ-003-04): the interactive console relies
    # on the client keeping its local terminal in raw mode.
    pty_help = ssh_run(client_key, qemu.port, "help", extra_opts=["-tt"])
    assert pty_help.returncode == 0, pty_help.stderr
    assert "PTY allocation request failed" not in pty_help.stderr, pty_help.stderr

    # Subsystem requests (e.g. SFTP) are answered with failure and the
    # connection closes cleanly without disturbing the server (REQ-003-04).
    subsystem = ssh_run(client_key, qemu.port, "sftp", extra_opts=["-s"])
    assert subsystem.returncode != 0, "subsystem request must be refused"
    assert "subsystem request failed" in subsystem.stderr, subsystem.stderr
    assert ssh_run(client_key, qemu.port, "status").returncode == 0

    # A wrong key is rejected.
    wrong = client_key.with_name("wrong_key")
    if not wrong.exists():
        subprocess.run(["ssh-keygen", "-t", "ed25519", "-N", "", "-f", str(wrong), "-q"],
                       check=True)
    result = ssh_run(wrong, qemu.port, "status")
    assert result.returncode != 0, "wrong key accepted"

    # Password / keyboard-interactive auth is refused.
    result = ssh_run(client_key, qemu.port, "status",
                     extra_opts=["-o", "PreferredAuthentications=password"])
    assert result.returncode != 0, "password auth accepted"
    result = ssh_run(client_key, qemu.port, "status",
                     extra_opts=["-o", "PreferredAuthentications=keyboard-interactive"])
    assert result.returncode != 0, "keyboard-interactive auth accepted"

    # Every former menu action is answered by its exec command (REQ-005-03).
    # (console/restart/recovery are covered by their own tests; here the
    # remaining actions plus the exit statuses.)
    assert ssh_run(client_key, qemu.port, "exit").returncode == 0
    assert ssh_run(client_key, qemu.port, "quit").returncode == 0
    assert ssh_run(client_key, qemu.port, "?").returncode == 0
    unknown = ssh_run(client_key, qemu.port, "frobnicate")
    assert unknown.returncode != 0, "unknown command must exit non-zero"

    # hostkey fp / regen round trip.
    fp1 = ssh_run(client_key, qemu.port, "hostkey fp").stdout.strip()
    assert re.match(r"SHA256:[A-Za-z0-9+/]+$", fp1), fp1
    assert ssh_run(client_key, qemu.port, "hostkey regen").returncode == 0
    fp2 = ssh_run(client_key, qemu.port, "hostkey fp").stdout.strip()
    assert fp1 != fp2, "hostkey regen did not rotate the key"


def test_exec_command_length_boundaries(qemu, client_key):  # noqa: ARG001
    """Exec storage preserves cap-sized commands and rejects longer input.

    The QEMU images use the default CONFIG_APP_SSH_CMD_MAX_LEN of 1024.
    Covers REQ-005-07 through the real SSH request and SessionCtx path.
    """
    max_len = 1024
    for length in (max_len - 1, max_len):
        command = "help".ljust(length)
        result = ssh_run(client_key, qemu.port, command)
        assert result.returncode == 0, f"{length}-byte command failed: {result.stderr}"
        assert "ESP32 Serial Console" in result.stdout

    for length in (max_len + 1, 4 * max_len):
        command = "help".ljust(length)
        result = ssh_run(client_key, qemu.port, command)
        assert result.returncode != 0, f"{length}-byte command was accepted"
        assert "command too long" in result.stderr, result.stderr

    # A padded bare console/serial verb over the cap must be rejected by the
    # parser, not classified as the bridge and opened.
    for verb in ("console", "serial"):
        for length in (max_len + 1, 4 * max_len):
            command = verb.ljust(length)
            result = ssh_run(client_key, qemu.port, command)
            assert result.returncode != 0, \
                f"{length}-byte padded {verb} command was accepted"
            assert "command too long" in result.stderr, result.stderr


def test_key_commands(qemu, client_key, tmp_path):  # noqa: ARG001
    """QEMU-04: log in with the only key -> key remove <own> and key clear
    yes are refused; add an Ed25519 key -> log in with it -> remove the
    previously used key (allowed) -> the original key is rejected afterwards.
    Covers REQ-004-05/06."""
    # The only key is the session key: both removals are refused.
    own_fp = fingerprint_of(client_key)
    result = ssh_run(client_key, qemu.port, "key list")
    assert own_fp in result.stdout

    refused = ssh_run(client_key, qemu.port, f"key remove {own_fp}")
    assert refused.returncode != 0, "removing the session's own key must be refused"
    refused = ssh_run(client_key, qemu.port, "key clear yes")
    assert refused.returncode != 0 or "session key kept" in refused.stdout, \
        "key clear must keep the session key"

    # Add a second key and log in with it.
    extra = tmp_path / "key2"
    subprocess.run(["ssh-keygen", "-t", "ed25519", "-N", "", "-C", "key2@test",
                    "-f", str(extra), "-q"], check=True)
    line = extra.with_suffix(".pub").read_text().strip()
    added = ssh_run(client_key, qemu.port, f"key add '{line}'")
    assert added.returncode == 0, added.stderr
    assert "added #" in added.stdout

    # From the second key's session, the first key can be removed.
    removed = ssh_run(extra, qemu.port, f"key remove {own_fp}")
    assert removed.returncode == 0, removed.stderr

    # The original key is rejected afterwards; the second key still works.
    assert ssh_run(client_key, qemu.port, "status").returncode != 0
    assert ssh_run(extra, qemu.port, "status").returncode == 0


def test_key_list_sparse_slots(qemu, client_key, tmp_path):  # noqa: ARG001
    """QEMU-04: physical slot holes do not hide keys or renumber their stable
    indices in key list, key remove or key clear output. Every surviving key
    authenticates and sees the complete list. Covers REQ-004-01/05/06."""
    keys = {0: client_key}
    fingerprints = {0: fingerprint_of(client_key)}
    for index, name in enumerate(("key_b", "key_c", "key_d"), start=1):
        key = tmp_path / name
        subprocess.run(["ssh-keygen", "-t", "ed25519", "-N", "", "-C", f"{name}@test",
                        "-f", str(key), "-q"], check=True)
        line = key.with_suffix(".pub").read_text().strip()
        added = ssh_run(client_key, qemu.port, f"key add '{line}'")
        assert added.returncode == 0, added.stderr
        match = re.search(r"added #(\d+)", added.stdout)
        assert match and int(match.group(1)) == index, added.stdout
        keys[index] = key
        fingerprints[index] = fingerprint_of(key)

    def list_entries(key: Path, command: str = "key list") -> dict[str, int]:
        result = ssh_run(key, qemu.port, command)
        assert result.returncode == 0, result.stderr
        return {fingerprint: int(index) for index, fingerprint in
                re.findall(r"(?m)^(\d+)\s+.* (SHA256:\S+)$", result.stdout)}

    # Remove slot 1, leaving a middle hole between slots 0 and 2.
    expected = {fingerprints[index]: index for index in (0, 2, 3)}
    assert list_entries(client_key, "key remove 1") == expected
    for index in (0, 2, 3):
        assert list_entries(keys[index]) == expected

    # Remove slot 0 from another key's session, leaving a leading hole.
    expected = {fingerprints[index]: index for index in (2, 3)}
    assert list_entries(keys[2], "key remove 0") == expected
    for index in (2, 3):
        assert list_entries(keys[index]) == expected

    # Clearing down to slot 3 must still print that key at its stable index.
    expected = {fingerprints[3]: 3}
    assert list_entries(keys[3], "key clear yes") == expected
    assert list_entries(keys[3]) == expected
