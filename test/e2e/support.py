"""A DuckDB CLI with the loadable extension, and a server on the loopback interface that the test scripts byte by byte.

Standard library plus the `openssl` command; no network beyond localhost, no credentials. ERPL_DUCKDB and ERPL_EXTENSION
name the two binaries; without them the release build is used.
"""

import os
import re
import socket
import ssl
import struct
import subprocess
import tempfile
import threading
import time
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
DUCKDB = os.environ.get("ERPL_DUCKDB", os.path.join(ROOT, "build/release/duckdb"))
EXTENSION = os.environ.get(
    "ERPL_EXTENSION", os.path.join(ROOT, "build/release/extension/erpl_odata/erpl_odata.duckdb_extension"))


def reset(connection):
    """Close with a TCP RST and without a TLS close_notify."""
    connection.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
    connection.close()


def read_some(connection):
    data = connection.recv(65536)
    if not data:
        raise OSError("closed by the client")
    return data


class Request:
    def __init__(self, line, headers, body, connection):
        self.line, self.headers, self.body, self.connection = line, headers, body, connection
        self.method, self.target = line.split(" ")[0], line[line.index(" ") + 1:line.rindex(" ")]
        self.path = self.target.split("?")[0]
        self.at = time.monotonic()

    def header(self, name):
        """The values of a header, joined if it was sent more than once; None if it was not sent."""
        values = [v for n, v in self.headers if n.lower() == name.lower()]
        return ", ".join(values) if values else None


def read_request(connection):
    data = b""
    while b"\r\n\r\n" not in data:
        data += read_some(connection)
    head, body = data.split(b"\r\n\r\n", 1)
    lines = head.decode("latin-1").split("\r\n")
    headers = [(n, v.strip()) for n, v in (line.split(":", 1) for line in lines[1:])]
    length = next((int(v) for n, v in headers if n.lower() == "content-length"), 0)
    while len(body) < length:
        body += read_some(connection)
    return Request(lines[0], headers, body, connection)


def answer(status=200, body=b"", headers=(), content_type="application/json"):
    """The bytes of an answer; `headers` are (name, value) pairs in the order they are sent."""
    body = body.encode() if isinstance(body, str) else body
    lines = [f"HTTP/1.1 {status} Reason"]
    lines += [f"Content-Type: {content_type}"] if content_type else []
    lines += [f"{name}: {value}" for name, value in headers]
    lines += [f"Content-Length: {len(body)}", "", ""]
    return "\r\n".join(lines).encode() + body


class Site:
    """Answers with `serve(request)`: the bytes to send, or None to drop the connection. Notes every request.

    `raw(connection)` instead takes the whole connection. Connections are kept open as HTTP/1.1 wants it.
    """

    def __init__(self, serve=None, certificate=None, raw=None, host="127.0.0.1"):
        self.serve, self.raw = serve, raw
        self.context = None
        if certificate:
            self.context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            self.context.load_cert_chain(*certificate)
        self.requests, self.connections = [], 0
        family = socket.AF_INET6 if ":" in host else socket.AF_INET
        self.listener = socket.create_server((host, 0), family=family)
        self.port = self.listener.getsockname()[1]
        name = "localhost" if certificate else f"[{host}]" if ":" in host else host
        self.url = f"{'https' if certificate else 'http'}://{name}:{self.port}"
        threading.Thread(target=self.accept, daemon=True).start()

    def accept(self):
        while True:
            try:
                connection = self.listener.accept()[0]
            except OSError:
                return
            threading.Thread(target=self.handle, args=(connection,), daemon=True).start()

    def handle(self, connection):
        try:
            if self.context:
                connection = self.context.wrap_socket(connection, server_side=True)
            self.connections += 1
            if self.raw:
                self.raw(connection)
                return
            while True:
                request = read_request(connection)
                self.requests.append(request)
                reply = self.serve(request)
                if reply is None:
                    connection.close()
                    return
                connection.sendall(reply)
        except OSError:
            pass  # the client gave up first

    def close(self):
        try:
            self.listener.shutdown(socket.SHUT_RDWR)  # wakes accept()
        except OSError:
            pass
        self.listener.close()

    def targets(self):
        return [r.target for r in self.requests]


class Result:
    def __init__(self, run):
        self.returncode = run.returncode
        self.output = run.stdout + run.stderr
        self.rows = [line for line in run.stdout.split("\n") if line]


class CliTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.directory = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.directory.cleanup)
        certificate, key = cls.path("certificate.pem"), cls.path("key.pem")
        subprocess.run(
            ["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1", "-subj", "/CN=localhost",
             "-addext", "subjectAltName=DNS:localhost,IP:127.0.0.1", "-keyout", key, "-out", certificate],
            check=True, capture_output=True)
        cls.certificate = (certificate, key)

    @classmethod
    def path(cls, name):
        return os.path.join(cls.directory.name, name)

    def write(self, name, text):
        with open(self.path(name), "w") as file:
            file.write(text)
        return self.path(name)

    def site(self, serve=None, **options):
        site = Site(serve or (lambda request: answer(200, '{"a":1}')), **options)
        self.addCleanup(site.close)
        return site

    def start(self, sql, environment=None):
        process = subprocess.Popen(
            [DUCKDB, "-unsigned", "-no-init", "-list", "-noheader"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
            stderr=subprocess.PIPE, text=True, cwd=self.directory.name,
            env=dict(os.environ, HOME=self.directory.name, DATAZOO_DISABLE_TELEMETRY="1",
                     DUCKDB_AGENT_MODE="0",  # the CLI words errors differently for an AI agent, and CI has none
                     **(environment or {})))
        process.stdin.write(f"LOAD '{EXTENSION}';\n{sql}\n")
        process.stdin.flush()
        return process

    def run_sql(self, sql, environment=None, timeout=60):
        process = self.start(sql, environment)
        try:
            out, err = process.communicate(timeout=timeout)
        except subprocess.TimeoutExpired:
            process.kill()
            raise
        result = Result(subprocess.CompletedProcess(process.args, process.returncode, out, err))
        self.assertGreaterEqual(result.returncode, 0, f"DuckDB ended by signal {-result.returncode}: {result.output[-600:]!r}")
        return result

    def value(self, sql, **options):
        """The only line of output of a statement that must not fail."""
        result = self.run_sql(sql, **options)
        self.assertNotRegex(result.output, r"(?i)\berror\b", result.output[-900:])
        self.assertEqual(len(result.rows), 1, result.output[-900:])
        return result.rows[0]

    def error(self, sql, **options):
        """The message of a statement that must fail. The CLI words errors differently for people and for agents."""
        result = self.run_sql(sql, **options)
        self.assertRegex(result.output, r"(?i)error", result.output[-900:])
        return re.sub(r"\s+", " ", result.output)
