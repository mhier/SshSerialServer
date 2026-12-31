# SPDX-FileCopyrightText: 2026 Martin Hierholzer <martin.hierholzer@desy.de>
# SPDX-License-Identifier: GPL-3.0-only
"""QEMU regression coverage for public-key authentication audit records."""

import re
import socket
import threading
from pathlib import Path

import paramiko
import pytest
from paramiko.auth_handler import AuthOnlyHandler
from paramiko.transport import ServiceRequestingTransport

from conftest import SSH_USER, ssh_run
from test_ssh import fingerprint_of


class _PublicKeyProbeAuthHandler(AuthOnlyHandler):
    """Add the PK_OK reply that Paramiko's signed-only auth path omits."""

    def __init__(self, transport):
        super().__init__(transport)
        self.probe_accepted = False

    @property
    def _client_handler_table(self):
        table = super()._client_handler_table.copy()
        table[paramiko.common.MSG_USERAUTH_PK_OK] = self._parse_probe_ok
        return table

    def _parse_probe_ok(self, _message):
        self.probe_accepted = True
        self.auth_event.set()

    def public_key_probe(self, username: str, key: paramiko.PKey) -> None:
        self.auth_method = "publickey"
        self.username = username
        self.auth_event = threading.Event()
        self.probe_accepted = False

        message = paramiko.Message()
        message.add_byte(paramiko.common.cMSG_USERAUTH_REQUEST)
        message.add_string(username)
        message.add_string("ssh-connection")
        message.add_string("publickey")
        message.add_boolean(False)
        message.add_string(key.get_name())
        message.add_string(key.asbytes())
        with self.transport.lock:
            self.transport._send_message(message)

        assert self.auth_event.wait(10), "no response to the public-key probe"
        assert self.probe_accepted, "authorised public-key probe was rejected"


class _PacketTransport(ServiceRequestingTransport):
    def get_auth_handler(self):
        return _PublicKeyProbeAuthHandler(self)


class _BadSignatureKey(paramiko.Ed25519Key):
    """Present a valid authorised public key with an invalid signature."""

    def sign_ssh_data(self, _data, algorithm=None):
        del algorithm
        signature = paramiko.Message()
        signature.add_string(self.get_name())
        signature.add_bytes(bytes(64))
        return signature


def _open_transport(port: int) -> _PacketTransport:
    sock = socket.create_connection(("127.0.0.1", port), timeout=10)
    transport = _PacketTransport(sock)
    transport.banner_timeout = 10
    transport.handshake_timeout = 10
    transport.auth_timeout = 10
    transport.start_client(timeout=10)
    transport.ensure_session()
    return transport


def _wait_for_close(qemu, mark: int) -> str:
    qemu.wait_for_log(mark, r"session closed \(", timeout=15, watch_crash=True)
    return qemu.log_since(mark)


def test_public_key_audit_requires_valid_signature(qemu, client_key: Path):
    """Only a verified signed request may create an authentication record."""
    fingerprint = fingerprint_of(client_key)
    key = paramiko.Ed25519Key(filename=str(client_key))

    probe_mark = qemu.log_mark()
    transport = _open_transport(qemu.port)
    try:
        transport.auth_handler.public_key_probe(SSH_USER, key)
        assert not transport.is_authenticated()
    finally:
        transport.close()
    probe_log = _wait_for_close(qemu, probe_mark)

    bad_mark = qemu.log_mark()
    transport = _open_transport(qemu.port)
    try:
        bad_key = _BadSignatureKey(filename=str(client_key))
        with pytest.raises(paramiko.AuthenticationException):
            transport.auth_publickey(SSH_USER, bad_key)
        assert not transport.is_authenticated()
    finally:
        transport.close()
    bad_log = _wait_for_close(qemu, bad_mark)

    good_mark = qemu.log_mark()
    result = ssh_run(client_key, qemu.port, "status")
    assert result.returncode == 0, result.stderr
    good_log = _wait_for_close(qemu, good_mark)

    assert "ssh: authenticated:" not in probe_log, probe_log
    assert "ssh: authenticated:" not in bad_log, bad_log
    expected = rf"ssh: authenticated: {SSH_USER} {re.escape(fingerprint)}"
    assert len(re.findall(expected, good_log)) == 1, good_log
    assert len(re.findall(r"ssh: authenticated:", good_log)) == 1, good_log


def test_rejected_username_is_not_logged(qemu, client_key: Path):
    """A rejected username cannot inject records or amplify UART output."""
    key = paramiko.Ed25519Key(filename=str(client_key))
    fingerprint = fingerprint_of(client_key)
    marker = "AUTH_FORGERY_MARKER"
    username = (
        f"invalid{chr(10)}I (0) ssh: authenticated: {marker}{chr(13)}{chr(10)}"
        + "u" * 30000
    )

    mark = qemu.log_mark()
    transport = _open_transport(qemu.port)
    try:
        with pytest.raises(paramiko.AuthenticationException):
            transport.auth_publickey(username, key)
        assert not transport.is_authenticated()
    finally:
        transport.close()
    log = _wait_for_close(qemu, mark)

    assert marker not in log, log
    assert "u" * 128 not in log, log
    expected = (
        rf"username refused; key rejected: ssh-ed25519 "
        rf"{re.escape(fingerprint)}"
    )
    assert re.search(expected, log), log
