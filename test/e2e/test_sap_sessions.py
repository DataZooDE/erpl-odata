#!/usr/bin/env python3
"""One login keeps one session of an SAP system, against a server on the loopback interface that counts them. See support.py.

SAP opens a session for every request that has a login and no session cookie. Each lives for 30 minutes, and at 100 of them
(A4H trial) the user can no longer work there.
"""

import json
import unittest

from support import CliTest, answer

METADATA = """<?xml version="1.0"?>
<edmx:Edmx Version="1.0" xmlns:edmx="http://schemas.microsoft.com/ado/2007/06/edmx">
<edmx:DataServices m:DataServiceVersion="2.0" xmlns:m="http://schemas.microsoft.com/ado/2007/08/dataservices/metadata">
<Schema Namespace="Z" xmlns="http://schemas.microsoft.com/ado/2008/09/edm">
<EntityType Name="Item"><Key><PropertyRef Name="Id"/></Key><Property Name="Id" Type="Edm.Int32" Nullable="false"/></EntityType>
<EntityContainer Name="C" m:IsDefaultEntityContainer="true"><EntitySet Name="Items" EntityType="Z.Item"/></EntityContainer>
</Schema></edmx:DataServices></edmx:Edmx>"""
PAGES = 5


class SapSessions(CliTest):
    def setUp(self):
        self.opened = 0
        self.alive = {}  # session id -> login

    def cookies(self, request):
        return dict(c.strip().split("=", 1) for c in (request.header("Cookie") or "").split(";") if "=" in c)

    def sap(self, status=200, headers=(), body=lambda request: ("application/json", '{"a":1}')):
        """A system that opens a session unless the request belongs to one of the same login."""
        def serve(request):
            login = request.header("Authorization")
            more = [("Set-Cookie", "sap-usercontext=sap-client=001; path=/")]
            if login and self.alive.get(self.cookies(request).get("SAP_SESSIONID_A4H_001")) != login:
                self.opened += 1
                name = f"id{self.opened}%3d"
                self.alive[name] = login
                more.append(("Set-Cookie", f"SAP_SESSIONID_A4H_001={name}; path=/; HttpOnly"))
            content_type, text = body(request)
            return answer(status, text, more + list(headers), content_type)
        return self.site(serve)

    def get(self, site, path="/x", more=", auth := 'a:b'"):
        return f"SELECT status FROM http_get('{site.url}{path}'{more});"

    def test_a_read_of_many_pages_opens_one_session(self):
        def body(request):
            if request.path.endswith("$metadata"):
                return "application/xml", METADATA
            page = int(request.target.split("skiptoken=")[1].split("&")[0]) if "skiptoken=" in request.target else 0
            d = {"results": [{"Id": page}]}
            if page + 1 < PAGES:
                d["__next"] = f"http://{request.header('Host')}/s/Items?$skiptoken={page + 1}"
            return "application/json", json.dumps({"d": d})
        site = self.sap(body=body)
        result = self.run_sql(f"CREATE TEMPORARY SECRET s (TYPE http_basic, username 'u', password 'p', SCOPE '{site.url}');"
                              f"SELECT count(*), sum(Id) FROM odata_read('{site.url}/s/Items');")
        self.assertEqual(result.rows[-1], "5|10", result.output)
        self.assertGreater(len(site.requests), PAGES)
        self.assertEqual(self.opened, 1, site.targets())

    def test_a_session_belongs_to_one_login_and_one_site(self):
        site, other = self.sap(), self.sap()
        self.run_sql(self.get(site) + self.get(site, more=", auth := 'c:d'") + self.get(other) + self.get(site, more="") + self.get(site))
        sent = [self.cookies(r).get("SAP_SESSIONID_A4H_001") for r in site.requests]
        self.assertEqual(sent, [None, None, None, "id1%3d"])
        self.assertIsNone(other.requests[0].header("Cookie"))

    def test_a_session_keeps_its_client_and_language(self):
        site = self.sap()
        self.run_sql(self.get(site, "/x?sap-language=DE") + self.get(site, "/x?sap-language=EN") + self.get(site, "/x?sap-client=100")
                     + self.get(site, more=", auth := 'a:b', headers := MAP{'Accept-Language': 'fr'}") + self.get(site, "/y?SAP-LANGUAGE=DE&a=1"))
        self.assertEqual([r.header("Cookie") for r in site.requests], [None] * 4 + ["SAP_SESSIONID_A4H_001=id1%3d"])

    def test_no_other_cookie_is_kept(self):
        site = self.site(lambda request: answer(200, "{}", [("Set-Cookie", "sid=1; path=/"), ("Set-Cookie", "sap-contextid=2"),
                                                            ("Set-Cookie", "MYSAPSSO2=3"), ("Set-Cookie", "XSAP_SESSIONID_=4"),
                                                            ("Set-Cookie", "SAP_SESSIONID_A4H_001"), ("Set-Cookie", "SAP_SESSIONID_B=a\tb")]))
        self.run_sql(self.get(site) * 2)
        self.assertEqual([r.header("Cookie") for r in site.requests], [None, None])

    def test_a_cookie_of_the_user_is_sent_alone(self):
        site = self.sap()
        self.run_sql(self.get(site, more=", auth := 'a:b', headers := MAP{'Cookie': 'c=1'}") * 2)
        self.assertEqual([r.header("Cookie") for r in site.requests], ["c=1", "c=1"])

    def test_a_session_that_has_ended_is_replaced(self):
        site = self.sap()
        serve = site.serve
        def forgetful(request):
            if request.path == "/restart":
                self.alive.clear()
            return serve(request)
        site.serve = forgetful
        self.run_sql(self.get(site) + self.get(site, "/restart") + self.get(site))
        self.assertEqual([r.header("Cookie") for r in site.requests],
                         [None, "SAP_SESSIONID_A4H_001=id1%3d", "SAP_SESSIONID_A4H_001=id2%3d"])

    def test_a_session_that_is_deleted_or_refused_is_forgotten(self):
        for end in (lambda request: answer(200, "{}", [("Set-Cookie", "SAP_SESSIONID_A4H_001=; expires=Thu, 01-Jan-1970 00:00:00 GMT")]),
                    lambda request: answer(200, "{}", [("Set-Cookie", "SAP_SESSIONID_A4H_001=x; Max-Age=0; path=/")]),
                    lambda request: answer(401, "{}")):
            site = self.sap()
            serve = site.serve
            site.serve = lambda request: end(request) if request.path == "/end" else serve(request)
            self.run_sql(self.get(site) + self.get(site, "/end") + self.get(site))
            self.assertIsNotNone(site.requests[1].header("Cookie"))
            self.assertIsNone(site.requests[2].header("Cookie"))

    def test_a_redirect_to_another_site_does_not_take_it_along(self):
        target = self.site()
        site = self.sap()
        serve = site.serve
        site.serve = lambda request: answer(302, headers=[("Location", target.url + "/other")]) if request.path == "/away" else serve(request)
        self.run_sql(self.get(site) + self.get(site, "/away"))
        self.assertIsNotNone(site.requests[1].header("Cookie"))
        self.assertIsNone(target.requests[0].header("Cookie"))

    def test_the_log_does_not_show_it(self):
        site = self.sap()
        out = self.run_sql("CALL enable_logging('HTTP');" + self.get(site) * 2 + "SELECT * FROM duckdb_logs;").output
        self.assertIn("/x", out)
        self.assertNotIn("id1%3d", out)


if __name__ == "__main__":
    unittest.main(verbosity=2)
