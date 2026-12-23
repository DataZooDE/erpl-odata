#!/usr/bin/env python3
"""How http_* requests are repeated, waited for, decoded and logged, against a server on the loopback
interface. See support.py.

    make test_e2e                 # after `make release`
"""

import gzip
import unittest

from support import CliTest, answer


def post(url):
    return f"SELECT status FROM http_post('{url}', '{{}}', 'application/json');"


class Transport(CliTest):
    def test_a_write_that_may_have_arrived_is_not_repeated(self):
        for method in ("post", "put", "patch", "delete"):
            for reply in (None, 408, 418, 503, 504):
                with self.subTest(method=method, reply=reply):
                    site = self.site(lambda request: answer(reply) if reply else None)
                    self.error(f"SELECT status FROM http_{method}('{site.url}/x', '{{}}', 'application/json');")
                    self.assertEqual(len(site.requests), 1)

    def test_a_write_that_was_refused_for_now_is_repeated(self):
        site = self.site(lambda request: answer(429 if len(site.requests) < 3 else 201))
        self.assertEqual(self.value(post(site.url + "/x")), "201")
        self.assertEqual(len(site.requests), 3)

    def test_a_read_is_repeated_after_408_but_not_after_418(self):
        for status, times in ((408, 3), (418, 1)):
            site = self.site(lambda request: answer(status))
            self.error(f"SELECT status FROM http_get('{site.url}/x');")
            self.assertEqual(len(site.requests), times)

    def test_a_502_is_repeated_for_a_read(self):
        site = self.site(lambda request: answer(502 if len(site.requests) < 3 else 200))
        self.assertEqual(self.value(f"SELECT status FROM http_get('{site.url}/x');"), "200")

    def test_a_502_for_metadata_is_repeated_by_one_loop(self):
        site = self.site(lambda request: answer(502))
        self.error(f"FROM odata_read('{site.url}/svc/Things');")
        targets = site.targets()
        self.assertTrue(all(targets.count(t) == 3 for t in targets), targets)

    def test_retry_after_is_waited_for(self):
        site = self.site(lambda request: answer(503, headers=[("Retry-After", "1")]) if len(site.requests) < 2 else answer(200))
        self.value(f"SELECT status FROM http_get('{site.url}/x');")
        self.assertGreater(site.requests[1].at - site.requests[0].at, 0.95)

    def test_retry_after_does_not_change_the_error(self):
        site = self.site(lambda request: answer(429, headers=[("Retry-After", "1")]))
        self.assertIn(f"Request returned HTTP 429 for HTTP GET to '{site.url}/x'",
                      self.error(f"SELECT status FROM http_get('{site.url}/x');"))
        self.assertEqual(len(site.requests), 3)

    def test_gzip(self):
        site = self.site(lambda request: answer(200, gzip.compress(b'{"a":1}'), headers=[("Content-Encoding", "gzip")]))
        self.assertEqual(self.value(f"SELECT content, headers['Content-Encoding'] FROM http_get('{site.url}/x');"), '{"a":1}|NULL')
        self.assertEqual(site.requests[0].header("Accept-Encoding"), "gzip")

    def test_charsets(self):
        types = {"/a": "text/plain; charset=ISO-8859-15", "/b": "text/plain; charset=iso-8859-1", "/c": 'text/plain; Charset="iso-8859-15"'}
        site = self.site(lambda request: answer(200, b"\xe4\xa4", content_type=types[request.path]))
        self.assertEqual([self.value(f"SELECT content FROM http_get('{site.url}{p}');") for p in types], ["ä€", "ä¤", "ä€"])

    def test_headers_come_in_the_order_of_the_answer(self):
        site = self.site(lambda request: answer(200, "{}", headers=[
            ("Zeta", "1"), ("Set-Cookie", "a=1"), ("Alpha", "2"), ("Set-Cookie", "b=2"), ("Mid", "3")]))
        self.assertEqual(self.value(f"SELECT headers FROM http_get('{site.url}/x');"),
                         "{Content-Type=application/json, Zeta=1, Set-Cookie='a=1', Alpha=2, Mid=3, Content-Length=2}")

    def test_the_user_agent_names_the_extension(self):
        site = self.site()
        self.value(f"SELECT status FROM http_get('{site.url}/x');")
        self.assertRegex(site.requests[0].header("User-Agent"), r"^erpl-odata/\S+$")

    def test_a_connection_serves_several_reads(self):
        site = self.site()
        self.run_sql(f"SELECT status FROM http_get('{site.url}/x');" * 3)
        self.assertEqual((site.connections, len(site.requests)), (1, 3))

    def test_a_prepared_read_starts_at_its_url_each_time(self):
        site = self.site(lambda request: answer(302, headers=[("Location", "/final")]) if request.path == "/x" else answer())
        self.run_sql(f"PREPARE g AS SELECT status FROM http_get('{site.url}/x'); EXECUTE g; EXECUTE g;")
        self.assertEqual(site.targets(), ["/x", "/final"] * 2)

    def test_a_raw_space_names_the_reason(self):
        site = self.site()
        self.assertRegex(self.error(f"SELECT status FROM http_get('{site.url}/a b', url_encode := false);"),
                         "(?i)space")
        self.assertEqual(site.requests, [])

    def test_no_login_in_the_trace(self):
        site = self.site()
        text = self.run_sql(
            "SET erpl_trace_enabled = true; SET erpl_trace_level = 'TRACE';\n"
            f"SELECT status FROM http_get('{site.url}/x', headers := MAP{{'Authorization': 'Bearer hidden-token', "
            "'X-Api-Key': 'hidden-key', 'X-Seen': 'seen-value'});").output
        self.assertIn("seen-value", text)
        self.assertNotIn("hidden-token", text)
        self.assertNotIn("hidden-key", text)

    def test_the_duckdb_log_has_an_entry_per_try(self):
        site = self.site(lambda request: answer(503 if len(site.requests) < 2 else 200))
        result = self.run_sql(
            "CALL enable_logging('HTTP', storage = 'memory');\n"
            f"SELECT status FROM http_get('{site.url}/x?key=hidden', auth := 'a:hidden');\n"
            "SELECT request.type, request.url, response.status FROM duckdb_logs_parsed('HTTP') ORDER BY ALL;")
        self.assertIn(f"GET|{site.url}/x?key=redacted|OK_200", "\n".join(result.rows))
        self.assertNotIn("hidden", result.output)
        self.assertEqual(sum(site.url in row for row in result.rows), 2, result.output)


if __name__ == "__main__":
    unittest.main(verbosity=2)
