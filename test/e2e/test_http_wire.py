#!/usr/bin/env python3
"""What the http_* functions put on the wire and what they report, byte by byte, against a server on the loopback
interface. See support.py.

    make test_e2e                 # after `make release`
"""

import base64
import time
import unittest

from support import CliTest, answer


def post(url, more=""):
    return f"SELECT status FROM http_post('{url}', '{{}}', 'application/json'{more});"


class Requests(CliTest):
    def test_a_get(self):
        site = self.site()
        self.assertEqual(self.value(f"SELECT method, status, url, content_type, content FROM http_get('{site.url}/x');"),
                         f"GET|200|{site.url}/x|application/json|{{\"a\":1}}")
        request, = site.requests
        self.assertEqual(request.line, "GET /x HTTP/1.1")
        self.assertEqual(request.header("Host"), f"127.0.0.1:{site.port}")
        self.assertEqual(request.header("Accept"), "application/json")
        self.assertIsNone(request.header("Authorization"))
        self.assertEqual(request.body, b"")

    def test_writes_carry_body_and_content_type_once(self):
        site = self.site()
        for method in ("post", "put", "patch", "delete"):
            self.value(f"SELECT status FROM http_{method}('{site.url}/x', 'a=1', 'text/csv');")
            self.assertEqual(site.requests[-1].method, method.upper())
            self.assertEqual(site.requests[-1].body, b"a=1")
            self.assertEqual(site.requests[-1].header("Content-Type"), "text/csv")
            self.assertEqual(site.requests[-1].header("Content-Length"), "3")
        self.value(f"SELECT status FROM http_post('{site.url}/x', '{{\"b\":2}}'::JSON);")
        self.assertEqual(site.requests[-1].body, b'{"b":2}')
        self.assertEqual(site.requests[-1].header("Content-Type"), "application/json")

    def test_head_has_no_body(self):
        site = self.site(lambda request: b"HTTP/1.1 200 OK\r\nX-Total: 7\r\nContent-Length: 1000\r\n\r\n")
        self.assertEqual(self.value(f"SELECT status, headers['X-Total'], content FROM http_head('{site.url}/x');"), "200|7|")

    def test_encoded_urls(self):
        site = self.site()
        cases = {
            "/x": "/x",
            "/a b/ü,;''x%20y": "/a%20b/%C3%BC%2C%3B%27x%20y",
            "/a%2Fb%2C": "/a%2Fb%2C",
            "/x?q=a b+c%20d%2B": "/x?q=a+b+c+d%2B",
            "/x?$filter=x eq ''1,2''/z&k&=v&e=": "/x?$filter=x+eq+'1,2'/z&k&e=",
            "/x?a=1&a=2&b=ü&c=%C3%BC": "/x?a=1&a=2&b=%C3%BC&c=%C3%BC",
            "/x?a=b=c&d=e:f@g/h?i&j=[k]{l}|m": None,
            "/x?": None,
            "/x?a=%zz&b=%": None,
            "/x#part": None,
        }
        measured = {
            "/x?a=b=c&d=e:f@g/h?i&j=[k]{l}|m": "/x?a=b%3Dc&d=e:f@g/h?i&j=%5Bk%5D%7Bl%7D%7Cm",
            "/x?": "/x",
            "/x?a=%zz&b=%": "/x?a=%25zz&b=%25",
            "/x#part": "/x",
        }
        for url, expected in cases.items():
            with self.subTest(url=url):
                self.value(f"SELECT status FROM http_get('{site.url}{url}');")
                self.assertEqual(site.targets()[-1], expected or measured[url])

    def test_url_encode_false_sends_the_url_as_it_is(self):
        site = self.site()
        for target in ("/a/%2C?q=a%20b+c&e=", "/x?a=[k]{l}|m,;&&=v"):
            self.value(f"SELECT status FROM http_get('{site.url}{target}', url_encode := false);")
            self.assertEqual(site.targets()[-1], target)

    def test_a_login_in_the_url_is_not_used(self):
        site = self.site()
        self.value(f"SELECT status FROM http_get('{site.url.replace('//', '//user:secret@')}/x');")
        self.assertIsNone(site.requests[0].header("Authorization"))

    def test_given_headers(self):
        site = self.site()
        self.value(f"SELECT status FROM http_get('{site.url}/x', headers := MAP{{'User-Agent': 'me', 'Host': 'other.example', "
                   "'Accept-Encoding': 'identity', 'X-Own': 'a b', 'Accept': 'text/plain'}, accept := 'ignored/x');")
        request, = site.requests
        self.assertEqual(request.header("User-Agent"), "me")
        self.assertEqual(request.header("Host"), "other.example")
        self.assertEqual(request.header("Accept-Encoding"), "identity")
        self.assertEqual(request.header("X-Own"), "a b")
        self.assertEqual(request.header("Accept"), "text/plain")

    def test_connection_and_length_headers_do_no_harm(self):
        site = self.site()
        self.value(f"SELECT status FROM http_get('{site.url}/x', headers := MAP{{'Connection': 'close'}});")
        self.assertEqual(site.requests[0].line, "GET /x HTTP/1.1")

    def test_a_content_type_header_wins_over_the_argument(self):
        site = self.site()
        self.value(post(site.url + "/x", ", headers := MAP{'content-type': 'text/xml'}"))
        self.assertEqual(site.requests[0].header("Content-Type"), "text/xml")

    def test_logins(self):
        site = self.site()
        basic = "Basic " + base64.b64encode(b"me:pa:ss").decode()
        for arguments, expected in {
            "auth := 'me:pa:ss'": basic,
            "auth := 'me:pa:ss', auth_type := 'BASIC'": basic,
            "auth := 'tok', auth_type := 'BEARER'": "Bearer tok",
            "auth := 'me:pa:ss', headers := MAP{'Authorization': 'Own x'}": "Own x",
            "headers := MAP{'authorization': 'Own x'}": "Own x",
        }.items():
            with self.subTest(arguments=arguments):
                self.value(f"SELECT status FROM http_get('{site.url}/x', {arguments});")
                self.assertEqual(site.requests[-1].header("Authorization"), expected)

    def test_logins_of_secrets(self):
        site = self.site()
        self.run_sql(f"CREATE TEMPORARY SECRET b (TYPE http_basic, username 'u', password 'p', SCOPE '{site.url}/b');"
                   f"CREATE TEMPORARY SECRET t (TYPE http_bearer, token 'tok', SCOPE '{site.url}/t');"
                   + "".join(f"SELECT status FROM http_get('{site.url}/{place}/x');" for place in "btn"))
        logins = {r.path: r.header("Authorization") for r in site.requests}
        self.assertEqual(logins, {"/b/x": "Basic dTpw", "/t/x": "Bearer tok", "/n/x": None})

    def test_proxies_have_no_effect(self):
        site = self.site()
        nowhere = "http://127.0.0.1:1"
        self.value(f"SELECT status FROM http_get('{site.url}/x');",
                   environment={"http_proxy": nowhere, "HTTP_PROXY": nowhere, "ALL_PROXY": nowhere})
        self.value(f"SET http_proxy = '127.0.0.1:1'; SELECT status FROM http_get('{site.url}/x');")
        self.assertEqual(site.targets(), ["/x", "/x"])

    def test_a_large_body_arrives_whole(self):
        site = self.site()
        self.value(f"SELECT status FROM http_post('{site.url}/x', repeat('y', 3000000), 'text/plain');")
        self.assertEqual(len(site.requests[0].body), 3000000)


class Answers(CliTest):
    def test_statuses_are_rows(self):
        site = self.site(lambda request: answer(int(request.path[1:]), "no"))
        for status in (201, 304, 400, 401, 403, 404, 409, 500):
            self.assertEqual(self.value(f"SELECT status, content FROM http_get('{site.url}/{status}');"),
                             f"{status}|" + ("" if status == 304 else "no"))
        self.assertEqual(len(site.requests), 8)

    def test_statuses_that_end_in_an_error(self):
        site = self.site(lambda request: answer(int(request.path[1:]), "no"))
        for status in (408, 418, 429, 503, 504):
            self.assertIn(f"Request returned HTTP {status} for HTTP GET to '{site.url}/{status}'",
                          self.error(f"SELECT status FROM http_get('{site.url}/{status}');"))

    def test_502_is_a_row(self):
        site = self.site(lambda request: answer(502, "no"))
        self.assertEqual(self.value(f"SELECT status, content FROM http_get('{site.url}/x');"), "502|no")

    def test_a_read_is_tried_three_times(self):
        site = self.site(lambda request: answer(503 if len(site.requests) < 3 else 200))
        self.assertEqual(self.value(f"SELECT status FROM http_get('{site.url}/x');"), "200")
        self.assertEqual(len(site.requests), 3)
        site = self.site(lambda request: answer(503))
        self.error(f"SELECT status FROM http_get('{site.url}/x');")
        self.assertEqual(len(site.requests), 3)

    def test_header_names_keep_their_spelling_and_the_first_of_repeated_ones_counts(self):
        site = self.site(lambda request: answer(200, "{}", headers=[
            ("X-Mixed-Case", "1"), ("Set-Cookie", "a=1; Path=/"), ("set-cookie", "b=2"), ("X-Dup", "one"), ("X-Dup", "two")]))
        self.assertEqual(
            self.value("SELECT headers['X-Mixed-Case'], headers['x-mixed-case'], headers['Set-Cookie'], headers['set-cookie'], "
                       "headers['X-Dup'], headers['Content-Type'], cardinality(headers), "
                       "len(list_filter(map_keys(headers), lambda k: lower(k) = 'set-cookie')) "
                       f"FROM http_get('{site.url}/x');"),
            "1|NULL|a=1; Path=/|NULL|one|application/json|5|1")

    def test_a_row_of_a_real_answer(self):
        site = self.site(lambda request: answer(200, "a\nb", content_type="text/plain; charset=utf-8"))
        self.assertEqual(self.value("SELECT content_type, replace(content, chr(10), '/') FROM "
                                    f"http_get('{site.url}/x');"), "text/plain; charset=utf-8|a/b")

    def test_charsets(self):
        texts = {"/utf": ("text/plain; charset=UTF-8", "ä€"), "/none": ("text/plain", "ä€"),
                 "/latin": ("text/plain; charset=ISO-8859-1", "ä"), "/win": ("text/plain; charset=windows-1252", "ä€")}
        codecs = {"/latin": "latin-1", "/win": "cp1252"}
        site = self.site(lambda request: answer(200, texts[request.path][1].encode(codecs.get(request.path, "utf-8")),
                                                content_type=texts[request.path][0]))
        for path, (_, text) in texts.items():
            with self.subTest(path=path):
                self.assertEqual(self.value(f"SELECT content FROM http_get('{site.url}{path}');"), text)

    def test_binary_answers(self):
        site = self.site(lambda request: answer(200, b"\x00\x01\xff", content_type="application/octet-stream"))
        self.assertEqual(self.value(f"SELECT content FROM http_get('{site.url}/x');"),
                         "BINARY_CONTENT_BASE64:" + base64.b64encode(b"\x00\x01\xff").decode())

    def test_no_connection(self):
        site = self.site()
        site.close()
        self.assertIn(f"Could not establish connection error for HTTP GET to '{site.url}/x'",
                      self.error(f"SELECT status FROM http_get('{site.url}/x');"))

    def test_ipv6(self):
        try:
            site = self.site(host="::1")
            secure = self.site(host="::1", certificate=self.certificate)
        except OSError:
            self.skipTest("this computer has no IPv6")
        self.assertEqual(self.value(f"SELECT status, url FROM http_get('{site.url}/x');"), f"200|{site.url}/x")
        self.assertEqual(site.requests[0].header("Host"), f"[::1]:{site.port}")
        # the certificate is for localhost only: that is the reason, not the address
        self.assertIn("SSL server hostname verification failed error",
                      self.error(f"SET erpl_ca_cert_file = '{self.certificate[0]}'; "
                                 f"SELECT status FROM http_get('https://[::1]:{secure.port}/x');"))

    def test_a_dropped_connection(self):
        site = self.site(lambda request: None)
        self.assertIn(f"Failed to read connection error for HTTP GET to '{site.url}/x'",
                      self.error(f"SELECT status FROM http_get('{site.url}/x');"))
        self.assertEqual(len(site.requests), 3)

    def test_a_timeout(self):
        site = self.site(lambda request: time.sleep(2))
        start = time.monotonic()
        self.assertIn(f"Failed to read connection error for HTTP GET to '{site.url}/x'",
                      self.error(f"SELECT status FROM http_get('{site.url}/x', timeout := 200);"))
        self.assertEqual(len(site.requests), 3)
        self.assertLess(time.monotonic() - start, 1.9)

    def test_an_untrusted_certificate(self):
        site = self.site(certificate=self.certificate)
        self.assertIn(f"SSL server verification failed error for HTTP GET to '{site.url}/x'",
                      self.error(f"SELECT status FROM http_get('{site.url}/x');"))
        self.assertEqual(site.requests, [])

    def test_certificates_that_are_accepted(self):
        site = self.site(certificate=self.certificate)
        get = f"SELECT status FROM http_get('{site.url}/x');"
        self.assertEqual(self.value(f"SET erpl_ca_cert_file = '{self.certificate[0]}'; {get}"), "200")
        self.assertEqual(self.value(f"SET erpl_unsafe_disable_server_cert_verification = 'I_UNDERSTAND_THIS_IS_INSECURE'; {get}"), "200")
        self.assertEqual(self.value(get, environment={"SSL_CERT_FILE": self.certificate[0]}), "200")


class Redirects(CliTest):
    def test_a_read_follows(self):
        for status in (301, 302, 303, 307, 308):
            site = self.site(lambda request: answer(status, headers=[("Location", "/final?a=1")])
                             if request.path == "/a/b" else answer(200, "there"))
            self.assertEqual(self.value(f"SELECT status, url, content FROM http_get('{site.url}/a/b');"),
                             f"200|{site.url}/final?a=1|there")
            self.assertEqual(site.targets(), ["/a/b", "/final?a=1"])

    def test_a_write_becomes_a_get_unless_the_server_says_otherwise(self):
        for status in (301, 302, 303, 307, 308):
            site = self.site(lambda request: answer(status, headers=[("Location", "/final")])
                             if request.path == "/x" else answer(200, "there"))
            self.value(post(site.url + "/x"))
            last = site.requests[-1]
            self.assertEqual((last.method, last.body), ("POST", b"{}") if status > 303 else ("GET", b""), status)

    def test_a_login_stays_on_its_origin(self):
        target = self.site()
        site = self.site(lambda request: answer(302, headers=[
            ("Location", "/same" if request.path == "/x" else target.url + "/other")]))
        self.value(f"SELECT status FROM http_get('{site.url}/x', auth := 'a:b', headers := "
                   "MAP{'Cookie': 'c=1', 'X-Api-Key': 'k', 'X-CSRF-Token': 't', 'X-Plain': 'p'});")
        self.assertEqual(site.requests[1].header("Authorization"), "Basic YTpi")
        self.assertEqual(site.requests[1].header("Cookie"), "c=1")
        other, = target.requests
        for name in ("Authorization", "Cookie", "X-Api-Key", "X-CSRF-Token"):
            self.assertIsNone(other.header(name), name)
        self.assertEqual(other.header("X-Plain"), "p")

    def test_ten_are_followed(self):
        site = self.site(lambda request: answer(302, headers=[("Location", f"/{int(request.path[1:]) + 1}")]))
        self.assertEqual(self.value(f"SELECT status, url FROM http_get('{site.url}/0');"), f"302|{site.url}/10")
        self.assertEqual(len(site.requests), 11)

    def test_a_target_that_cannot_be_sent_is_refused(self):
        site = self.site(lambda request: answer(302, headers=[("Location", "/a b")]))
        self.assertIn("Refusing to follow a redirect to a URL that cannot be sent intact: "
                      f"'{site.url}/a b'. The Location header contained a control character or a raw space.",
                      self.error(f"SELECT status FROM http_get('{site.url}/x');"))


class PreparedStatements(CliTest):
    def test_a_read_is_sent_per_execution_and_a_write_once(self):
        site = self.site()
        self.run_sql(f"PREPARE g AS SELECT status FROM http_get('{site.url}/g'); EXECUTE g; EXECUTE g;"
                     f"PREPARE p AS {post(site.url + '/p')} EXECUTE p; EXECUTE p;")
        self.assertEqual(site.targets(), ["/g", "/g", "/p"])

if __name__ == "__main__":
    unittest.main(verbosity=2)
