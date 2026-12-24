#!/usr/bin/env python3
"""A server that drops a TLS connection must not end DuckDB.

OpenSSL writes without MSG_NOSIGNAL, so writing to a connection the server has reset raises SIGPIPE, which the DuckDB
CLI does not ignore: the process used to die without a word. Each case runs a DuckDB CLI with the loadable extension
against a TLS server on the loopback interface that resets every connection at one point of the exchange, and asserts
a readable error and a CLI that still answers the next statement. See support.py. POSIX only.

    make test_e2e                 # after `make release`
"""

import json
import os
import re
import unittest

from support import CliTest, read_request, read_some, reset

# Far more than the socket buffers hold, so the client is still writing when the reset arrives.
LARGE = 3_000_000


def after_handshake(connection):
    reset(connection)


def while_sending(connection):
    read_some(connection)
    reset(connection)


def while_awaited(connection):
    read_request(connection)
    reset(connection)


def mid_answer(connection):
    read_request(connection)
    connection.sendall(b"HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: 5000\r\n\r\n{\"value\":[")
    reset(connection)


@unittest.skipIf(os.name == "nt", "Windows has no SIGPIPE")
class BrokenTls(CliTest):
    def check(self, behaviour, statement, method, setup=lambda url: "", said=None):
        """Run `statement` (URL stands for the server) in a CLI and expect an error about `method`."""
        site = self.site(raw=behaviour, certificate=self.certificate)
        output = self.run_sql(
            f"SET erpl_ca_cert_file = '{self.certificate[0]}';\n{setup(site.url)}\n{statement.replace('URL', site.url)}\n"
            "SELECT 'still' || ' here';").output
        self.assertGreater(site.connections, 0, f"the server was never reached: {output[-600:]}")
        self.assertRegex(output, said or rf"[A-Za-z ]+ error for HTTP {method} to '{re.escape(site.url)}/", output[-600:])
        self.assertIn("still here", output)

    def post(self, behaviour):
        self.check(behaviour, f"SELECT status FROM http_post('URL/x', repeat('y', {LARGE}), 'text/plain');", "POST")

    def test_post_reset_right_after_the_handshake(self):
        self.post(after_handshake)

    def test_post_reset_while_the_body_is_sent(self):
        self.post(while_sending)

    def test_post_reset_while_the_answer_is_awaited(self):
        self.post(while_awaited)

    def test_post_reset_in_the_middle_of_the_answer(self):
        self.post(mid_answer)

    def test_other_writes_reset_while_the_body_is_sent(self):
        for method in ("put", "patch", "delete"):
            with self.subTest(method=method):
                self.check(while_sending, f"SELECT status FROM http_{method}('URL/x', repeat('y', {LARGE}), 'text/plain');",
                           method.upper())

    def test_get_reset_right_after_the_handshake(self):
        self.check(after_handshake, "SELECT status FROM http_get('URL/x');", "GET")

    def test_odata_read_reset_while_the_answer_is_awaited(self):
        self.check(while_awaited, "FROM odata_read('URL/svc/Things');", "GET")

    def test_token_request_reset_while_it_is_sent(self):
        # A token request whose address and body a secret can set: the `config` provider reads them from a file. The
        # large scope is part of the body. The token is asked for before any other request, so the invented tenant is
        # never contacted.
        def secret(url):
            path = self.write("secret.conf", "grant_type=client_credentials\nclient_id=invented\nclient_secret=invented\n"
                              "tenant_name=invented\ndata_center=invalid\n"
                              f"token_url={url}/token\nscope={'y' * LARGE}\n")
            return f"CREATE SECRET broken (TYPE datasphere, PROVIDER config, config_file '{path}');"

        self.check(while_sending, "FROM datasphere_show_spaces(secret := 'broken');", "POST", setup=secret)

    def profile(self, url, token="invented"):
        return self.write("share.json", json.dumps(
            {"shareCredentialsVersion": 1, "endpoint": url + "/delta-sharing", "bearerToken": token}))

    def test_delta_sharing_list_reset(self):
        for behaviour in (after_handshake, while_awaited, mid_answer):
            with self.subTest(behaviour=behaviour.__name__):
                self.check(behaviour, f"FROM delta_share_show_shares('{self.path('share.json')}');", "GET",
                           setup=lambda url: self.profile(url) and "")

    def test_delta_sharing_reset_while_the_request_is_sent(self):
        # the requests of this protocol are small, but its bearer token may have any length
        self.check(while_sending, f"FROM delta_share_show_shares('{self.path('share.json')}');", "GET",
                   setup=lambda url: self.profile(url, "y" * LARGE) and "")


if __name__ == "__main__":
    unittest.main(verbosity=2)
