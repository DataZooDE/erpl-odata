#include "catch.hpp"

#include "duckdb_compat.hpp"
#include "http_send.hpp"
#include "oauth_tokens.hpp"
#include "odata_client.hpp"
#include "odata_test_server.hpp"
#include "test_database.hpp"
#include "test_extension_load_sql.hpp"

#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using erpl_odata::NormalizeAllowedOrigin;
using erpl_odata::QueryScope;
using erpl_web::HttpAuthParams;
using erpl_web::HttpSender;
using erpl_web::HttpParams;
using erpl_web::HttpUrl;
using erpl_web::ODataEntitySetClient;
using erpl_web::ODataEntitySetResponse;
using erpl_web::ODataVersion;
using erpl_web::HttpMethod;
using erpl_web::HttpResponse;
using erpl_web::test_support::CannedResponse;
using erpl_web::test_support::ODataTestServer;
using erpl_web::test_support::RecordedRequest;
using erpl_web::test_support::TestDatabase;

namespace {

const std::string REFUSED = "enable_external_access is false in this session";

std::string ErrorOf(duckdb::Connection &con, const std::string &sql) {
    try {
        auto result = con.Query(sql);
        for (duckdb::QueryResult *one = result.get(); one; one = one->next.get()) {
            if (one->HasError()) {
                return one->GetError();
            }
        }
        return "";
    } catch (const std::exception &e) {
        return e.what();
    }
}

struct Shipped {
    Shipped() { QueryScope::AllowRequestsWithoutQueryForTest(false); }
    ~Shipped() { QueryScope::AllowRequestsWithoutQueryForTest(true); }
};

std::string CheckNormalize(const std::string &raw, bool should_succeed) {
    std::string error;
    const auto out = NormalizeAllowedOrigin(raw, error);
    if (should_succeed) {
        INFO("expected valid origin: '" << raw << "', got error: " << error);
        REQUIRE_FALSE(out.empty());
        REQUIRE(error.empty());
    } else {
        INFO("expected invalid origin: '" << raw << "', got normalized: '" << out << "'");
        REQUIRE(out.empty());
        REQUIRE_FALSE(error.empty());
    }
    return out;
}

std::filesystem::path UniqueTempDir(const std::string &tag) {
    static std::atomic<int> counter {0};
    auto dir = std::filesystem::temp_directory_path() / ("erpl_origins_" + tag + "_" + std::to_string(++counter));
    std::filesystem::create_directories(dir);
    return dir;
}

struct ScopedDir {
    explicit ScopedDir(const std::string &tag) : path(UniqueTempDir(tag)) {}
    ~ScopedDir() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
    std::string Str() const { return path.generic_string(); }
    std::filesystem::path path;
};

} // namespace

TEST_CASE("origin normalization accepts exact http(s) origins and canonicalizes them", "[allowed_origins]") {
    CHECK(CheckNormalize("https://sap.example.com", true) == "https://sap.example.com");
    CHECK(CheckNormalize("HTTPS://SAP.Example.COM:443", true) == "https://sap.example.com");
    CHECK(CheckNormalize("http://sap.example.com", true) == "http://sap.example.com");
    CHECK(CheckNormalize("HTTP://SAP.Example.COM:80", true) == "http://sap.example.com");
    CHECK(CheckNormalize("https://sap.example.com:8443", true) == "https://sap.example.com:8443");
    CHECK(CheckNormalize("http://127.0.0.1:50000", true) == "http://127.0.0.1:50000");
    CHECK(CheckNormalize("http://[::1]:8080", true) == "http://[::1]:8080");
    CHECK(CheckNormalize("http://[0:0:0:0:0:0:0:1]:8080", true) == "http://[::1]:8080");
    CHECK(CheckNormalize("https://[2001:DB8::1]:443", true) == "https://[2001:db8::1]");
    CHECK(CheckNormalize("http://[2001:DB8::1]:80", true) == "http://[2001:db8::1]");
    CHECK(CheckNormalize("https://sap.example.com:80", true) == "https://sap.example.com:80");
    CHECK(CheckNormalize("http://sap.example.com:443", true) == "http://sap.example.com:443");
    CHECK(CheckNormalize("https://sap_gw.example.com:8443", true) == "https://sap_gw.example.com:8443");
}

TEST_CASE("origin normalization rejects wildcards, userinfo, paths, queries, whitespace, and malformed entries",
          "[allowed_origins]") {
    const std::vector<std::string> bad = {
        "",
        "*",
        "https://*",
        "https://*.example.com",
        "https://sap.*.example.com",
        "https://user@sap.example.com",
        "https://user:pass@sap.example.com",
        "https://@sap.example.com",
        "https://sap.example.com/",
        "https://sap.example.com/sap/opu/odata",
        "https://sap.example.com?a=1",
        "https://sap.example.com#frag",
        " https://sap.example.com",
        "https://sap.example.com ",
        "https://sap.example.com\r\n",
        "https://sap.example.com\t",
        "https://sap .example.com",
        "https://sap.example.com\\evil",
        "ftp://sap.example.com",
        "file:///etc/passwd",
        "sap.example.com",
        "https://",
        "https://:443",
        "https://sap.example.com:",
        "https://sap.example.com:0",
        "https://sap.example.com:080",
        "https://sap.example.com:0443",
        "https://sap.example.com:65536",
        "https://sap.example.com:abc",
        "http://[]",
        "http://[:::1]",
        "http://[1.2.3.4]",
        "http://[::1%eth0]:8080",
        "https://sap.example.com,https://other.example.com",
        "https://sap.example.com;https://other.example.com",
        "https://.example.com",
        "https://sap..example.com",
        "https://sap.example.com:443/extra",
        "https://sap.example.com%40evil.test",
    };
    for (const auto &entry : bad) {
        CheckNormalize(entry, false);
    }
}

TEST_CASE("erpl_odata_allowed_origins defaults empty, validates SET input, and obeys lock_configuration",
          "[allowed_origins]") {
    TestDatabase db;
    auto &con = db.Con();
    REQUIRE(ErrorOf(con, ErplOdataLoadSql()) == "");

    // Default is empty list.
    auto res = con.Query("SELECT len(current_setting('erpl_odata_allowed_origins'))");
    REQUIRE_FALSE(res->HasError());
    auto res_chunk = res->Fetch();
    REQUIRE(res_chunk != nullptr);
    CHECK(res_chunk->GetValue(0, 0).GetValue<int64_t>() == 0);

    // Invalid entries fail at SET time.
    CHECK(ErrorOf(con, "SET erpl_odata_allowed_origins = ['*']") != "");
    CHECK(ErrorOf(con, "SET erpl_odata_allowed_origins = ['https://*.example.com']") != "");
    CHECK(ErrorOf(con, "SET erpl_odata_allowed_origins = ['https://user@sap.example.com']") != "");
    CHECK(ErrorOf(con, "SET erpl_odata_allowed_origins = ['https://sap.example.com/']") != "");
    CHECK(ErrorOf(con, "SET erpl_odata_allowed_origins = ['https://sap.example.com/svc']") != "");
    CHECK(ErrorOf(con, "SET erpl_odata_allowed_origins = ['https://sap.example.com?x=1']") != "");
    CHECK(ErrorOf(con, "SET erpl_odata_allowed_origins = ['https://sap.example.com#h']") != "");
    CHECK(ErrorOf(con, "SET erpl_odata_allowed_origins = [' https://sap.example.com']") != "");
    CHECK(ErrorOf(con, "SET erpl_odata_allowed_origins = ['https://sap.example.com:0443']") != "");
    CHECK(ErrorOf(con, "SET erpl_odata_allowed_origins = NULL") != "");
    CHECK(ErrorOf(con, "SET erpl_odata_allowed_origins = [NULL]") != "");
    CHECK(ErrorOf(con, "SET SESSION erpl_odata_allowed_origins = ['https://sap.example.com']") != "");

    // Valid setting is canonicalized.
    REQUIRE(ErrorOf(con, "SET erpl_odata_allowed_origins = ['HTTPS://SAP.Example.COM:443', 'http://[0:0:0:0:0:0:0:1]:8080']") == "");
    auto canon = con.Query("SELECT current_setting('erpl_odata_allowed_origins')::VARCHAR");
    REQUIRE_FALSE(canon->HasError());
    auto canon_chunk = canon->Fetch();
    REQUIRE(canon_chunk != nullptr);
    CHECK(canon_chunk->GetValue(0, 0).ToString() == "['https://sap.example.com', 'http://[::1]:8080']");

    // Clearing with empty list works before locking.
    REQUIRE(ErrorOf(con, "SET erpl_odata_allowed_origins = []") == "");
    REQUIRE(ErrorOf(con, "SET erpl_odata_allowed_origins = ['https://sap.example.com']") == "");

    // Locking configuration prevents modifying or resetting the allowlist.
    REQUIRE(ErrorOf(con, "SET lock_configuration = true") == "");
    CHECK(ErrorOf(con, "SET erpl_odata_allowed_origins = ['https://other.example.com']") != "");
    CHECK(ErrorOf(con, "SET erpl_odata_allowed_origins = []") != "");
    CHECK(ErrorOf(con, "RESET erpl_odata_allowed_origins") != "");
}

TEST_CASE("erpl_odata_allowed_origins allows exact origin under enable_external_access = false and refuses mismatches",
          "[allowed_origins]") {
    ODataTestServer allowed;
    ODataTestServer other;
    allowed.OnPath("/ok", CannedResponse::Json(R"({"ok":true})"));
    other.OnPath("/nope", CannedResponse::Json(R"({"ok":false})"));

    ScopedDir secrets("mismatch");
    const Shipped shipped;

    // Empty allowlist refuses allowed server too.
    {
        TestDatabase empty_db;
        auto &econ = empty_db.Con();
        REQUIRE(ErrorOf(econ, "SET secret_directory = '" + secrets.Str() + "'") == "");
        REQUIRE(ErrorOf(econ, ErplOdataLoadSql()) == "");
        REQUIRE(ErrorOf(econ, "SET enable_external_access = false") == "");
        CHECK(ErrorOf(econ, "SELECT * FROM http_get('" + allowed.Url("/ok") + "')").find(REFUSED) != std::string::npos);
        CHECK(allowed.RequestCount() == 0);
        // Cannot reopen/add origins after enable_external_access = false (even before lock_configuration).
        const auto reopen_err = ErrorOf(econ, "SET erpl_odata_allowed_origins = ['" + allowed.BaseUrl() + "']");
        INFO(reopen_err);
        CHECK_FALSE(reopen_err.empty());
        CHECK(ErrorOf(econ, "SELECT * FROM http_get('" + allowed.Url("/ok") + "')").find(REFUSED) != std::string::npos);
        CHECK(allowed.RequestCount() == 0);
    }

    // Configure allowlist BEFORE disabling external access (mixed case scheme to verify canonicalization).
    TestDatabase db;
    auto &con = db.Con();
    REQUIRE(ErrorOf(con, "SET secret_directory = '" + secrets.Str() + "'") == "");
    REQUIRE(ErrorOf(con, ErplOdataLoadSql()) == "");
    const std::string allowed_origin = "HTTP://127.0.0.1:" + std::to_string(allowed.Port());
    REQUIRE(ErrorOf(con, "SET erpl_odata_allowed_origins = ['" + allowed_origin + "']") == "");
    REQUIRE(ErrorOf(con, "SET enable_external_access = false") == "");

    // Exact match succeeds.
    REQUIRE(ErrorOf(con, "SELECT * FROM http_get('" + allowed.Url("/ok") + "')") == "");
    CHECK(allowed.RequestCount() == 1);

    // Caller-supplied Host header override is refused even for an allowed origin.
    const auto host_err = ErrorOf(con, "SELECT * FROM http_get('" + allowed.Url("/ok") +
                                           "', headers := MAP{'Host': 'internal-other.local'})");
    INFO(host_err);
    CHECK(host_err.find(REFUSED) != std::string::npos);
    CHECK(allowed.RequestCount() == 1);

    // Wrong port (other server on 127.0.0.1:<other_port>) refused.
    CHECK(ErrorOf(con, "SELECT * FROM http_get('" + other.Url("/nope") + "')").find(REFUSED) != std::string::npos);
    CHECK(other.RequestCount() == 0);

    // Wrong scheme (https vs http) refused.
    CHECK(ErrorOf(con, "SELECT * FROM http_get('https://127.0.0.1:" + std::to_string(allowed.Port()) + "/ok')").find(REFUSED) !=
          std::string::npos);

    // Wrong host / prefix trick refused.
    CHECK(ErrorOf(con, "SELECT * FROM http_get('http://127.0.0.1.evil.test:" + std::to_string(allowed.Port()) + "/ok')").find(REFUSED) !=
          std::string::npos);
    CHECK(ErrorOf(con, "SELECT * FROM http_get('http://localhost:" + std::to_string(allowed.Port()) + "/ok')").find(REFUSED) !=
          std::string::npos);

    // Userinfo tricks refused even on allowed host+port.
    CHECK(ErrorOf(con, "SELECT * FROM http_get('http://user@127.0.0.1:" + std::to_string(allowed.Port()) + "/ok')") != "");
    CHECK(ErrorOf(con, "SELECT * FROM http_get('http://@127.0.0.1:" + std::to_string(allowed.Port()) + "/ok')") != "");
    CHECK(allowed.RequestCount() == 1);

    // Cannot widen allowlist after enable_external_access = false, even without lock_configuration.
    CHECK_FALSE(ErrorOf(con, "SET erpl_odata_allowed_origins = ['" + other.BaseUrl() + "']").empty());
    // Clearing to [] (strictly narrowing) is still allowed before lock_configuration, and blocks allowed.
    REQUIRE(ErrorOf(con, "SET erpl_odata_allowed_origins = []") == "");
    CHECK(ErrorOf(con, "SELECT * FROM http_get('" + allowed.Url("/ok") + "')").find(REFUSED) != std::string::npos);
    CHECK(allowed.RequestCount() == 1);
}

TEST_CASE("cross-origin redirect is refused while same-origin redirect is allowed", "[allowed_origins]") {
    ODataTestServer allowed;
    ODataTestServer evil;
    allowed.OnPath("/redir-evil", CannedResponse::Error(302).WithHeader("Location", evil.Url("/stolen")));
    allowed.OnPath("/redir-userinfo",
                   CannedResponse::Error(302).WithHeader("Location", "http://user@127.0.0.1:" + std::to_string(allowed.Port()) + "/final"));
    allowed.OnPath("/redir-ok", CannedResponse::Error(302).WithHeader("Location", "/final"));
    allowed.OnPath("/final", CannedResponse::Json(R"({"final":true})"));
    evil.OnPath("/stolen", CannedResponse::Json(R"({"evil":true})"));

    ScopedDir secrets("redir");
    const Shipped shipped;
    TestDatabase db;
    auto &con = db.Con();
    REQUIRE(ErrorOf(con, "SET secret_directory = '" + secrets.Str() + "'") == "");
    REQUIRE(ErrorOf(con, ErplOdataLoadSql()) == "");
    REQUIRE(ErrorOf(con, "SET erpl_odata_allowed_origins = ['" + allowed.BaseUrl() + "']") == "");
    REQUIRE(ErrorOf(con, "SET enable_external_access = false") == "");

    // Same-origin relative redirect succeeds.
    REQUIRE(ErrorOf(con, "SELECT * FROM http_get('" + allowed.Url("/redir-ok") + "')") == "");
    CHECK(allowed.RequestCount() == 2);

    // Cross-origin redirect refused with zero requests to evil server.
    const auto err = ErrorOf(con, "SELECT * FROM http_get('" + allowed.Url("/redir-evil") + "')");
    INFO(err);
    CHECK(err.find(REFUSED) != std::string::npos);
    CHECK(evil.RequestCount() == 0);

    // Redirect introducing userinfo on the allowed origin refused.
    const auto ui_err = ErrorOf(con, "SELECT * FROM http_get('" + allowed.Url("/redir-userinfo") + "')");
    INFO(ui_err);
    CHECK_FALSE(ui_err.empty());
    CHECK(allowed.RequestCount() == 4); // only /redir-ok, /final, /redir-evil, /redir-userinfo
}

TEST_CASE("cross-origin nextLink, __next, and odata.nextLink are refused", "[allowed_origins]") {
    ODataTestServer allowed;
    ODataTestServer evil;
    allowed.ServeMetadataFixture("/svc/$metadata", "edm_trippin.xml");
    const auto ctx = allowed.Url("/svc/$metadata") + "#Airlines";

    allowed.OnMatch([](const RecordedRequest &r) { return r.path == "/svc/NextV4"; },
                    CannedResponse::Json(R"({"@odata.context":")" + ctx +
                                         R"(","value":[{"AirlineCode":"AA","Name":"A"}],"@odata.nextLink":")" +
                                         evil.Url("/svc/Airlines?$skiptoken=2") + R"("})"));
    allowed.OnMatch([](const RecordedRequest &r) { return r.path == "/svc/NextV3"; },
                    CannedResponse::Json(R"({"value":[{"AirlineCode":"AA","Name":"A"}],"odata.nextLink":")" +
                                         evil.Url("/svc/Airlines?$skiptoken=2") + R"("})"));
    allowed.OnMatch([](const RecordedRequest &r) { return r.path == "/svc/NextV2"; },
                    CannedResponse::Json(R"({"d":{"results":[{"AirlineCode":"AA","Name":"A"}],"__next":")" +
                                         evil.Url("/svc/Airlines?$skiptoken=2") + R"("}})"));
    allowed.OnMatch([](const RecordedRequest &r) { return r.path == "/svc/NextOk" && !r.HasQueryParam("$skiptoken"); },
                    CannedResponse::Json(R"({"@odata.context":")" + ctx +
                                         R"(","value":[{"AirlineCode":"AA","Name":"A"}],"@odata.nextLink":")" +
                                         allowed.Url("/svc/NextOk?$skiptoken=2") + R"("})"));
    allowed.OnPath("/svc/NextOk", CannedResponse::Json(R"({"@odata.context":")" + ctx +
                                                       R"(","value":[{"AirlineCode":"FM","Name":"B"}]})"));
    evil.OnPath("/svc/Airlines", CannedResponse::Json(R"({"value":[{"AirlineCode":"EV","Name":"Evil"}]})"));

    ScopedDir secrets("nextlink");
    const Shipped shipped;
    TestDatabase db;
    auto &con = db.Con();
    REQUIRE(ErrorOf(con, "SET secret_directory = '" + secrets.Str() + "'") == "");
    REQUIRE(ErrorOf(con, ErplOdataLoadSql()) == "");
    REQUIRE(ErrorOf(con, "SET erpl_odata_allowed_origins = ['" + allowed.BaseUrl() + "']") == "");
    REQUIRE(ErrorOf(con, "SET enable_external_access = false") == "");

    // Same-origin nextLink succeeds.
    auto ok = con.Query("SELECT count(*) FROM odata_read('" + allowed.Url("/svc/NextOk") + "')");
    REQUIRE_FALSE(ok->HasError());
    auto ok_chunk = ok->Fetch();
    REQUIRE(ok_chunk != nullptr);
    CHECK(ok_chunk->GetValue(0, 0).GetValue<int64_t>() == 2);

    // Cross-origin @odata.nextLink, odata.nextLink, __next all refused without contacting evil.
    for (const auto &path : {"/svc/NextV4", "/svc/NextV3", "/svc/NextV2"}) {
        const auto err = ErrorOf(con, "SELECT * FROM odata_read('" + allowed.Url(path) + "')");
        INFO(path << ": " << err);
        CHECK(err.find(REFUSED) != std::string::npos);
        CHECK(evil.RequestCount() == 0);
    }
}

TEST_CASE("cross-origin $metadata from @odata.context is refused and not swallowed", "[allowed_origins]") {
    ODataTestServer allowed;
    ODataTestServer evil;
    evil.ServeMetadataFixture("/evil/$metadata", "edm_northwind.xml");

    const Shipped shipped;
    TestDatabase db;
    auto &con = db.Con();
    REQUIRE(ErrorOf(con, ErplOdataLoadSql()) == "");
    REQUIRE(ErrorOf(con, "SET erpl_odata_allowed_origins = ['" + allowed.BaseUrl() + "']") == "");
    REQUIRE(ErrorOf(con, "SET enable_external_access = false") == "");

    QueryScope scope(*con.context);
    HttpParams params;
    auto http_client = std::make_shared<HttpSender>(params);
    auto auth = std::make_shared<HttpAuthParams>();
    auto client = std::make_shared<ODataEntitySetClient>(http_client, HttpUrl(allowed.Url("/svc/Products")), auth);

    const std::string foreign_context = evil.Url("/evil/$metadata") + "#Products";
    const std::string body = R"({"@odata.context":")" + foreign_context +
                             R"(","value":[{"ProductID":1,"ProductName":"Chai"}]})";
    client->AdoptResponse(std::make_shared<ODataEntitySetResponse>(
        std::make_unique<HttpResponse>(HttpMethod::GET, HttpUrl(allowed.Url("/svc/Products")), 200,
                                       "application/json", body),
        ODataVersion::V4));

    // DetectODataVersion previously swallowed all std::exception; PermissionException must propagate!
    CHECK_THROWS_WITH(client->DetectODataVersion(), Catch::Contains(REFUSED));
    CHECK(evil.RequestCount() == 0);

    CHECK_THROWS_WITH(client->GetMetadata(), Catch::Contains(REFUSED));
    CHECK(evil.RequestCount() == 0);
}

TEST_CASE("OAuth token endpoint origin is checked with exact scheme, host, and port", "[allowed_origins]") {
    ODataTestServer allowed;
    ODataTestServer evil;
    allowed.OnPath("/oauth/token", CannedResponse::Json(R"({"access_token":"tok-ok","token_type":"Bearer","expires_in":3600})"));
    evil.OnPath("/oauth/token", CannedResponse::Json(R"({"access_token":"tok-evil","token_type":"Bearer","expires_in":3600})"));

    const Shipped shipped;
    TestDatabase db;
    auto &con = db.Con();
    REQUIRE(ErrorOf(con, ErplOdataLoadSql()) == "");
    REQUIRE(ErrorOf(con, "SET erpl_odata_allowed_origins = ['" + allowed.BaseUrl() + "']") == "");
    REQUIRE(ErrorOf(con, "SET enable_external_access = false") == "");

    auto make_site = [](const std::string &token_url) {
        erpl_odata::TokenSite site;
        site.provider.name = "test";
        site.provider.token_url = token_url;
        site.provider.authorization_url = token_url;
        site.client.id = "cid";
        site.client.secret = "csecret";
        site.endpoint = "test";
        site.not_json = "not json";
        site.no_token = "no token";
        return site;
    };

    QueryScope scope(*con.context);
    // Disallowed port on same host refused before sending.
    const auto evil_site = make_site(evil.Url("/oauth/token"));
    CHECK_THROWS_WITH(erpl_odata::FetchWithCredentials(evil_site), Catch::Contains(REFUSED));
    CHECK_THROWS_WITH(erpl_odata::TokenWithCredentials(evil_site, ""), Catch::Contains(REFUSED));
    CHECK(evil.RequestCount() == 0);

    // Disallowed scheme on same host+port refused.
    const auto wrong_scheme = make_site("https://127.0.0.1:" + std::to_string(allowed.Port()) + "/oauth/token");
    CHECK_THROWS_WITH(erpl_odata::TokenWithCredentials(wrong_scheme, ""), Catch::Contains(REFUSED));
    CHECK(allowed.RequestCount() == 0);

    // Allowed exact origin succeeds.
    const auto ok_site = make_site(allowed.Url("/oauth/token"));
    CHECK(erpl_odata::TokenWithCredentials(ok_site, "") == "tok-ok");
    CHECK(allowed.RequestCount() == 1);
}

TEST_CASE("stored_secrets does not fail under enable_external_access = false", "[allowed_origins]") {
    ODataTestServer allowed;
    ODataTestServer denied;
    allowed.ServeMetadataFixture("/svc/$metadata", "edm_trippin.xml");
    allowed.OnPath("/svc/Airlines",
                   CannedResponse::Json(R"({"@odata.context":")" + allowed.Url("/svc/$metadata") +
                                        R"(#Airlines","value":[{"AirlineCode":"AA","Name":"A"}]})"));

    // Populate REAL http_basic and http_bearer persistent secrets with matching SCOPE in a temp secret_directory
    // BEFORE locking external access (the exact types ResolveHttpAuthFromSecrets / FromDuckDbSecrets query).
    ScopedDir secrets("stored_secrets");
    {
        TestDatabase setup;
        auto &con = setup.Con();
        REQUIRE(ErrorOf(con, "SET secret_directory = '" + secrets.Str() + "'") == "");
        REQUIRE(ErrorOf(con, ErplOdataLoadSql()) == "");
        REQUIRE(ErrorOf(con, "CREATE PERSISTENT SECRET p_basic (TYPE http_basic, SCOPE '" + allowed.BaseUrl() +
                                 "', USERNAME 'u', PASSWORD 'canary-basic')") == "");
        REQUIRE(ErrorOf(con, "CREATE PERSISTENT SECRET p_bearer (TYPE http_bearer, SCOPE '" + allowed.BaseUrl() +
                                 "', TOKEN 'canary-bearer')") == "");
    }

    // Fresh DB with enable_external_access = false pointing at the non-empty secret_directory.
    const Shipped shipped;
    TestDatabase db;
    auto &con = db.Con();
    REQUIRE(ErrorOf(con, "SET secret_directory = '" + secrets.Str() + "'") == "");
    REQUIRE(ErrorOf(con, ErplOdataLoadSql()) == "");
    REQUIRE(ErrorOf(con, "SET erpl_odata_allowed_origins = ['" + allowed.BaseUrl() + "']") == "");
    REQUIRE(ErrorOf(con, "SET enable_external_access = false") == "");

    // Disallowed origin fails with external-access message, NOT stored_secrets permission error.
    const auto denied_err = ErrorOf(con, "SELECT * FROM odata_read('" + denied.Url("/svc/Airlines") + "')");
    INFO(denied_err);
    CHECK(denied_err.find(REFUSED) != std::string::npos);
    CHECK(denied_err.find("duckdb_secret") == std::string::npos);
    CHECK(denied.RequestCount() == 0);

    // Allowed origin succeeds cleanly without reading stored_secrets or throwing permission error.
    const auto ok_err = ErrorOf(con, "SELECT * FROM odata_read('" + allowed.Url("/svc/Airlines") + "')");
    INFO(ok_err);
    CHECK(ok_err == "");
    // And NO stored credential was leaked to the allowed server!
    REQUIRE(allowed.RequestCount() >= 1);
    for (const auto &req : allowed.Requests()) {
        CHECK_FALSE(req.HasHeader("Authorization"));
    }

    // Also verify http_get (uses web_functions -> ResolveHttpAuthFromSecrets) skips unreadable stored_secrets
    // without leaking credentials or throwing a duckdb_secret error, and emits a DuckDB warning log.
    const size_t before_http_get = allowed.RequestCount();
    REQUIRE(ErrorOf(con, "CALL enable_logging(level := 'warning')") == "");
    REQUIRE(ErrorOf(con, "SELECT * FROM http_get('" + allowed.Url("/svc/Airlines") + "')") == "");
    const auto http_get_reqs = allowed.Requests();
    REQUIRE(http_get_reqs.size() > before_http_get);
    for (size_t i = before_http_get; i < http_get_reqs.size(); i++) {
        CHECK_FALSE(http_get_reqs[i].HasHeader("Authorization"));
    }
    auto logs = con.Query("SELECT message FROM duckdb_logs() WHERE message LIKE '%persistent secrets could not be read%'");
    REQUIRE_FALSE(logs->HasError());
    auto log_chunk = logs->Fetch();
    CHECK((log_chunk != nullptr && log_chunk->size() >= 1));

    // A 401 response after skipping persistent secrets appends the actionable hint.
    allowed.OnPath("/svc/NeedsAuth", CannedResponse::Error(401, "unauthorized"));
    const auto auth401_err = ErrorOf(con, "SELECT * FROM odata_read('" + allowed.Url("/svc/NeedsAuth") + "')");
    INFO(auth401_err);
    CHECK(auth401_err.find("Authentication failed") != std::string::npos);
    CHECK(auth401_err.find("persistent secrets could not be read") != std::string::npos);
    CHECK(auth401_err.find("allow_persistent_secrets = false") != std::string::npos);

    // When SecretManager already materialized and cached persistent secrets BEFORE disabling external access
    // (via FROM duckdb_secrets()), the already-loaded scoped secret authenticates ONLY its matching allowed origin
    // without touching disk, while disallowed origins remain completely blocked.
    const size_t before_init_requests = allowed.RequestCount();
    const size_t before_init_denied = denied.RequestCount();
    TestDatabase initialized_first;
    auto &con2 = initialized_first.Con();
    REQUIRE(ErrorOf(con2, "SET secret_directory = '" + secrets.Str() + "'") == "");
    REQUIRE(ErrorOf(con2, ErplOdataLoadSql()) == "");
    REQUIRE(ErrorOf(con2, "FROM duckdb_secrets()") == "");
    REQUIRE(ErrorOf(con2, "SET erpl_odata_allowed_origins = ['" + allowed.BaseUrl() + "']") == "");
    REQUIRE(ErrorOf(con2, "SET enable_external_access = false") == "");
    const auto ok_err2 = ErrorOf(con2, "SELECT * FROM odata_read('" + allowed.Url("/svc/Airlines") + "')");
    INFO(ok_err2);
    CHECK(ok_err2 == "");
    const auto reqs2 = allowed.Requests();
    REQUIRE(reqs2.size() > before_init_requests);
    bool saw_cached_auth = false;
    for (size_t i = before_init_requests; i < reqs2.size(); i++) {
        if (reqs2[i].HasHeader("Authorization")) {
            saw_cached_auth = true;
        }
    }
    CHECK(saw_cached_auth);
    CHECK(ErrorOf(con2, "SELECT * FROM odata_read('" + denied.Url("/svc/Airlines") + "')").find(REFUSED) !=
          std::string::npos);
    CHECK(denied.RequestCount() == before_init_denied);

    // With allow_persistent_secrets = false, a temporary http_bearer secret still authenticates the allowed origin.
    const size_t before_temp_requests = allowed.RequestCount();
    TestDatabase temp_db;
    auto &con3 = temp_db.Con();
    REQUIRE(ErrorOf(con3, "SET allow_persistent_secrets = false") == "");
    REQUIRE(ErrorOf(con3, ErplOdataLoadSql()) == "");
    REQUIRE(ErrorOf(con3, "CREATE SECRET t_bearer (TYPE http_bearer, SCOPE '" + allowed.BaseUrl() +
                              "', TOKEN 'temp-ok')") == "");
    REQUIRE(ErrorOf(con3, "SET erpl_odata_allowed_origins = ['" + allowed.BaseUrl() + "']") == "");
    REQUIRE(ErrorOf(con3, "SET enable_external_access = false") == "");
    REQUIRE(ErrorOf(con3, "SELECT * FROM odata_read('" + allowed.Url("/svc/Airlines") + "')") == "");
    const auto reqs3 = allowed.Requests();
    REQUIRE(reqs3.size() > before_temp_requests);
    bool saw_temp_bearer = false;
    for (size_t i = before_temp_requests; i < reqs3.size(); i++) {
        if (reqs3[i].Header("Authorization") == "Bearer temp-ok") {
            saw_temp_bearer = true;
        }
    }
    CHECK(saw_temp_bearer);

    // With allow_persistent_secrets = false, a temporary http_basic secret also authenticates the allowed origin.
    const size_t before_temp_basic = allowed.RequestCount();
    TestDatabase temp_basic_db;
    auto &con4 = temp_basic_db.Con();
    REQUIRE(ErrorOf(con4, "SET allow_persistent_secrets = false") == "");
    REQUIRE(ErrorOf(con4, ErplOdataLoadSql()) == "");
    REQUIRE(ErrorOf(con4, "CREATE SECRET t_basic (TYPE http_basic, SCOPE '" + allowed.BaseUrl() +
                              "', USERNAME 'tu', PASSWORD 'tp')") == "");
    REQUIRE(ErrorOf(con4, "SET erpl_odata_allowed_origins = ['" + allowed.BaseUrl() + "']") == "");
    REQUIRE(ErrorOf(con4, "SET enable_external_access = false") == "");
    REQUIRE(ErrorOf(con4, "SELECT * FROM odata_read('" + allowed.Url("/svc/Airlines") + "')") == "");
    const auto reqs4 = allowed.Requests();
    REQUIRE(reqs4.size() > before_temp_basic);
    bool saw_temp_basic = false;
    for (size_t i = before_temp_basic; i < reqs4.size(); i++) {
        if (reqs4[i].Header("Authorization").rfind("Basic ", 0) == 0) {
            saw_temp_basic = true;
        }
    }
    CHECK(saw_temp_basic);

    // Documented workaround: adding secret_directory to allowed_directories BEFORE disabling external access
    // lets DuckDB read the scoped persistent secret and send it ONLY to the allowed origin.
    const size_t before_allow_dir = allowed.RequestCount();
    const size_t before_allow_dir_denied = denied.RequestCount();
    TestDatabase allow_dir_db;
    auto &con5 = allow_dir_db.Con();
    REQUIRE(ErrorOf(con5, "SET secret_directory = '" + secrets.Str() + "'") == "");
    REQUIRE(ErrorOf(con5, "SET allowed_directories = ['" + secrets.Str() + "']") == "");
    REQUIRE(ErrorOf(con5, ErplOdataLoadSql()) == "");
    REQUIRE(ErrorOf(con5, "SET erpl_odata_allowed_origins = ['" + allowed.BaseUrl() + "']") == "");
    REQUIRE(ErrorOf(con5, "SET enable_external_access = false") == "");
    REQUIRE(ErrorOf(con5, "SELECT * FROM odata_read('" + allowed.Url("/svc/Airlines") + "')") == "");
    const auto reqs5 = allowed.Requests();
    REQUIRE(reqs5.size() > before_allow_dir);
    bool saw_persistent_auth = false;
    for (size_t i = before_allow_dir; i < reqs5.size(); i++) {
        if (reqs5[i].HasHeader("Authorization")) {
            saw_persistent_auth = true;
        }
    }
    CHECK(saw_persistent_auth);
    CHECK(ErrorOf(con5, "SELECT * FROM odata_read('" + denied.Url("/svc/Airlines") + "')").find(REFUSED) !=
          std::string::npos);
    CHECK(denied.RequestCount() == before_allow_dir_denied);
}

TEST_CASE("non-empty allowlist still refuses every outbound HTTP entry point to a disallowed origin",
          "[allowed_origins]") {
    ODataTestServer allowed;
    ODataTestServer denied;
    allowed.OnPath("/ok", CannedResponse::Json(R"({"ok":true})"));

    ScopedDir files("sweep");
    const std::string share_path = (files.path / "share.json").generic_string();
    {
        std::ofstream out(share_path);
        out << R"({"shareCredentialsVersion":1,"endpoint":")" << denied.Url("/share") << R"(","bearerToken":"invented"})";
    }
    const std::string ds_conf = (files.path / "datasphere.conf").generic_string();
    {
        std::ofstream out(ds_conf);
        out << "tenant_name=invented\ndata_center=invalid\nclient_id=c\nclient_secret=s\naccess_token=t\nexpires_at=4102444800\n";
    }

    const Shipped shipped;
    TestDatabase db;
    auto &con = db.Con();
    const std::string entra = "TENANT_ID 'invented', CLIENT_ID 'c', CLIENT_SECRET 's', ACCESS_TOKEN 't', EXPIRES_AT '4102444800'";
    for (const std::string &sql : std::vector<std::string> {
             "SET secret_directory = '" + files.Str() + "'",
             ErplOdataLoadSql(),
             "CREATE SECRET graph (TYPE microsoft_graph, PROVIDER config, " + entra + ")",
             "CREATE SECRET bc (TYPE business_central, PROVIDER config, ENVIRONMENT '" + denied.BaseUrl() + "', " + entra + ")",
             "CREATE SECRET crm (TYPE dataverse, PROVIDER config, ENVIRONMENT_URL '" + denied.BaseUrl() + "', " + entra + ")",
             "CREATE SECRET sac (TYPE sac, PROVIDER access_token, ACCESS_TOKEN 't', TENANT_NAME 'invented', REGION 'invalid')",
             "CREATE SECRET ds (TYPE datasphere, PROVIDER config, CONFIG_FILE '" + ds_conf + "')",
             "ATTACH '" + (files.path / "state.db").generic_string() + "' AS state",
             "USE state",
             "SET allowed_directories = ['" + files.Str() + "']",
             "SET erpl_odata_allowed_origins = ['" + allowed.BaseUrl() + "']",
             "SET enable_external_access = false",
         }) {
        REQUIRE(ErrorOf(con, sql) == "");
    }

    const std::string url = "'" + denied.Url("/svc/Things") + "'";
    const std::string svc = "'" + denied.Url("/svc/") + "'";
    const std::string base = "'" + denied.BaseUrl() + "'";
    const std::vector<std::string> statements = {
        "SELECT * FROM http_get(" + url + ")",
        "SELECT * FROM http_head(" + url + ")",
        "SELECT * FROM http_post(" + url + ", '{}')",
        "SELECT * FROM http_put(" + url + ", '{}')",
        "SELECT * FROM http_patch(" + url + ", '{}')",
        "SELECT * FROM http_delete(" + url + ", '{}')",
        "SELECT * FROM odata_read(" + url + ")",
        "SELECT * FROM odata_describe(" + svc + ")",
        "SELECT * FROM odata_attach(" + svc + ")",
        "SELECT * FROM odata_sap_show(" + base + ")",
        "SELECT * FROM odp_odata_read('" + denied.Url("/sap/opu/odata/sap/X_SRV/FactsOfX") + "')",
        "SELECT * FROM odp_odata_show(" + base + ")",
        "SELECT * FROM bc_show_companies(secret := 'bc')",
        "SELECT * FROM crm_show_entities(secret := 'crm')",
        "SELECT * FROM datasphere_show_spaces(secret := 'ds')",
        "SELECT * FROM sac_read_analytical('m', secret := 'sac')",
        "SELECT * FROM graph_users(secret := 'graph')",
        "SELECT * FROM delta_share_show_shares('" + share_path + "')",
        "ATTACH " + svc + " AS a_denied (TYPE odata); SELECT * FROM a_denied.Things",
    };

    for (const auto &sql : statements) {
        const auto err = ErrorOf(con, sql);
        INFO(sql << "\n" << err);
        const bool refused_by_duckdb = sql.find("ATTACH 'http") == 0 && err.find("requires extension 'httpfs'") != std::string::npos;
        CHECK((refused_by_duckdb || err.find(REFUSED) != std::string::npos));
    }
    CHECK(denied.RequestCount() == 0);

    // Allowed origin still works cleanly.
    REQUIRE(ErrorOf(con, "SELECT * FROM http_get('" + allowed.Url("/ok") + "')") == "");
    CHECK(allowed.RequestCount() == 1);
}

TEST_CASE("erpl_odata_allowed_origins is isolated per database", "[allowed_origins]") {
    ODataTestServer server;
    server.OnPath("/ok", CannedResponse::Json(R"({"ok":true})"));

    ScopedDir secrets("iso");
    const Shipped shipped;
    TestDatabase a, b;
    REQUIRE(ErrorOf(a.Con(), "SET secret_directory = '" + secrets.Str() + "'") == "");
    REQUIRE(ErrorOf(b.Con(), "SET secret_directory = '" + secrets.Str() + "'") == "");
    REQUIRE(ErrorOf(a.Con(), ErplOdataLoadSql()) == "");
    REQUIRE(ErrorOf(b.Con(), ErplOdataLoadSql()) == "");
    REQUIRE(ErrorOf(a.Con(), "SET erpl_odata_allowed_origins = ['" + server.BaseUrl() + "']") == "");
    REQUIRE(ErrorOf(a.Con(), "SET enable_external_access = false") == "");
    REQUIRE(ErrorOf(b.Con(), "SET enable_external_access = false") == "");

    REQUIRE(ErrorOf(a.Con(), "SELECT * FROM http_get('" + server.Url("/ok") + "')") == "");
    CHECK(server.RequestCount() == 1);

    const auto b_err = ErrorOf(b.Con(), "SELECT * FROM http_get('" + server.Url("/ok") + "')");
    INFO(b_err);
    CHECK(b_err.find(REFUSED) != std::string::npos);
    CHECK(server.RequestCount() == 1);
}
