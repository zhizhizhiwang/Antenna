"""Check the generated LAN certificate against strict TLS clients."""
import ipaddress
from pathlib import Path
import socket
import ssl
import tempfile
import threading
import unittest
from unittest.mock import patch

import local_setup


class LocalCertificates(unittest.TestCase):
    def test_address_change_keeps_the_ca_and_verifies_the_new_ip(self):
        with tempfile.TemporaryDirectory() as temp, patch.object(local_setup, "RUN", Path(temp)):
            root = Path(temp)
            local_setup.issue_certificates(ipaddress.IPv4Address("192.0.2.1"))
            original = (root / "ca.pem").read_bytes()
            local_setup.issue_certificates(ipaddress.IPv4Address("192.0.2.2"))
            self.assertEqual(original, (root / "ca.pem").read_bytes())

            server = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            server.load_cert_chain(root / "server.pem", root / "server-key.pem")
            client = ssl.create_default_context(cafile=str(root / "ca.pem"))
            client.verify_flags |= ssl.VERIFY_X509_STRICT
            peer, local = socket.socketpair()
            peer.settimeout(4)
            local.settimeout(4)
            errors = []

            def serve():
                try:
                    with server.wrap_socket(peer, server_side=True) as stream:
                        stream.sendall(b"ok")
                except Exception as error:
                    errors.append(error)

            worker = threading.Thread(target=serve)
            worker.start()
            try:
                with client.wrap_socket(local, server_hostname="192.0.2.2") as stream:
                    self.assertEqual(stream.recv(2), b"ok")
            finally:
                worker.join(5)
            self.assertFalse(worker.is_alive())
            self.assertEqual(errors, [])


if __name__ == "__main__":
    unittest.main()

