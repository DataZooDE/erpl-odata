#include "catch.hpp"

#include "datasphere_secret.hpp"
#include "duckdb_compat.hpp"
#include "graph_client.hpp"
#include "graph_excel_secret.hpp"
#include "microsoft_entra_secret.hpp"
#include "odata_test_server.hpp"
#include "test_database.hpp"
#include "test_extension_load_sql.hpp"

#include <atomic>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <thread>
#ifdef __linux__
#include <unistd.h>
#endif

// What goes to a token endpoint, what is kept of its answer, and what a user reads when it refuses. The endpoint is a
// server on the loopback interface; nothing here says how Microsoft or SAP behave.

using namespace erpl_web;
using erpl_web::test_support::CannedResponse;
using erpl_web::test_support::ODataTestServer;
using erpl_web::test_support::RecordedRequest;
using erpl_web::test_support::TestDatabase;

namespace {

const char *const kEntraPath = "/tenant-1/oauth2/v2.0/token";

struct LoopbackLogin {
    explicit LoopbackLogin(const ODataTestServer &server) {
        MicrosoftEntraTokenManager::SetLoopbackLoginUrlForTest(server.BaseUrl());
    }
    ~LoopbackLogin() {
        MicrosoftEntraTokenManager::SetLoopbackLoginUrlForTest("");
    }
};

class Database : public TestDatabase {
public:
    Database() {
        static std::atomic<int> number {0};
        directory = std::filesystem::temp_directory_path() /
                    ("erpl_token_test_" + std::to_string(++number) + "_" + std::to_string(reinterpret_cast<uintptr_t>(this)));
        std::filesystem::create_directories(directory);
        Run("SET secret_directory = '" + directory.string() + "'"); // not the developer's stored secrets
        Run(ErplOdataLoadSql());
    }
    ~Database() {
        std::error_code ignored;
        std::filesystem::remove_all(directory, ignored);
    }
    void Run(const std::string &sql) {
        auto result = Con().Query(sql);
        if (result->HasError()) {
            throw std::runtime_error(result->GetError());
        }
    }
    std::string Entra(const std::string &secret) {
        std::string token;
        Con().context->RunFunctionInTransaction([&] { token = ResolveMicrosoftEntraAuth(*Con().context, secret).access_token; });
        return token;
    }
    std::string Datasphere(const std::string &secret) {
        std::string token;
        Con().context->RunFunctionInTransaction([&] { token = ResolveDatasphereAuth(*Con().context, secret).access_token; });
        return token;
    }
    //! A value kept in a secret, or "" if there is none.
    std::string Kept(const std::string &secret, const std::string &key) {
        std::string value;
        Con().context->RunFunctionInTransaction([&] {
            auto kv = GetMicrosoftEntraKeyValueSecret(*Con().context, secret);
            auto entry = kv->TryGetValue(duckdb_compat::Ident(key));
            value = entry.IsNull() ? "" : entry.ToString();
        });
        return value;
    }
    //! A Datasphere secret of the `config` provider, which may name its token endpoint.
    void DatasphereSecret(const std::string &name, const std::string &token_url, const std::string &more = "") {
        const auto path = (directory / (name + ".conf")).string();
        std::ofstream(path) << "tenant_name=invented\ndata_center=invalid\ngrant_type=client_credentials\n"
                            << "client_id=sb-a!b1|client!b2\nclient_secret=s+/=ü %\ntoken_url=" << token_url << "\n" << more;
        Run("CREATE OR REPLACE SECRET " + name + " (TYPE datasphere, PROVIDER config, config_file '" + path + "')");
    }

    std::string Directory() const { return directory.generic_string(); }

private:
    std::filesystem::path directory;
};

std::string FormDecode(const std::string &text) {
    std::string out;
    for (size_t i = 0; i < text.size(); i++) {
        if (text[i] == '%' && i + 2 < text.size()) {
            out += static_cast<char>(std::stoi(text.substr(i + 1, 2), nullptr, 16));
            i += 2;
        } else {
            out += text[i] == '+' ? ' ' : text[i];
        }
    }
    return out;
}

//! The fields of a form, one per line, sorted: a failure shows both sides.
std::string Lines(const std::map<std::string, std::string> &fields) {
    std::string out;
    for (const auto &field : fields) {
        out += field.first + "=" + field.second + "\n";
    }
    return out;
}

std::map<std::string, std::string> Form(const RecordedRequest &request) {
    std::map<std::string, std::string> out;
    std::stringstream body(request.body);
    for (std::string part; std::getline(body, part, '&');) {
        const auto eq = part.find('=');
        REQUIRE(out.count(FormDecode(part.substr(0, eq))) == 0);
        out[FormDecode(part.substr(0, eq))] = FormDecode(part.substr(eq + 1));
    }
    return out;
}

template <class F>
std::string Failure(F &&run) {
    try {
        run();
    } catch (const std::exception &e) {
        return duckdb::ErrorData(e).RawMessage();
    }
    return "no error";
}

bool Contains(const std::string &text, const std::string &part) {
    return text.find(part) != std::string::npos;
}

} // namespace

TEST_CASE("Entra client credentials are posted as a form", "[tokens][microsoft_entra]") {
    ODataTestServer server;
    LoopbackLogin login(server);
    server.OnPath(kEntraPath, CannedResponse::Json(R"({"access_token":"at-1","token_type":"Bearer","expires_in":3600})"));
    Database db;
    db.Run("CREATE SECRET e (TYPE microsoft_entra, tenant_id 'tenant-1', client_id 'id-1', client_secret 's+/=ü %')");
    CHECK(db.Entra("e") == "at-1");
    const auto requests = server.RequestsFor(kEntraPath);
    REQUIRE(requests.size() == 1);
    CHECK(requests[0].method == "POST");
    CHECK(requests[0].Header("Content-Type") == "application/x-www-form-urlencoded");
    CHECK(requests[0].Header("Accept") == "application/json");
    CHECK(!requests[0].HasHeader("Authorization"));
    const std::map<std::string, std::string> sent = {{"grant_type", "client_credentials"},
                                                     {"client_id", "id-1"},
                                                     {"client_secret", "s+/=ü %"},
                                                     {"scope", "https://graph.microsoft.com/.default"}};
    CHECK(Lines(Form(requests[0])) == Lines(sent));
}

TEST_CASE("an Entra refresh is stored in the secret", "[tokens][microsoft_entra]") {
    ODataTestServer server;
    LoopbackLogin login(server);
    server.OnPath(kEntraPath, CannedResponse::Json(R"({"access_token":"at-2","refresh_token":"rt-2","expires_in":3600})"));
    Database db;
    db.Run("CREATE SECRET g (TYPE microsoft_graph, PROVIDER config, tenant_id 'tenant-1', client_id 'id-1', client_secret 's', "
           "refresh_token 'rt-1')");
    CHECK(db.Entra("g") == "at-2");
    const auto requests = server.RequestsFor(kEntraPath);
    REQUIRE(requests.size() == 1);
    const std::map<std::string, std::string> sent = {{"grant_type", "refresh_token"},
                                                     {"client_id", "id-1"},
                                                     {"client_secret", "s"},
                                                     {"refresh_token", "rt-1"},
                                                     {"scope", "https://graph.microsoft.com/.default"}};
    CHECK(Lines(Form(requests[0])) == Lines(sent));
    CHECK(db.Kept("g", "access_token") == "at-2");
    CHECK(db.Kept("g", "refresh_token") == "rt-2");
    CHECK(std::stoll(db.Kept("g", "expires_at")) >= std::time(nullptr) + 3500);

    SECTION("and used until five minutes before it ends") {
        CHECK(db.Entra("g") == "at-2");
        CHECK(server.RequestCount() == 1);
    }
    SECTION("and the old refresh token stays if there is no new one") {
        ODataTestServer second;
        LoopbackLogin other(second);
        second.OnPath(kEntraPath, CannedResponse::Json(R"({"access_token":"at-3","expires_in":60})"));
        db.Run("CREATE SECRET h (TYPE microsoft_graph, PROVIDER config, tenant_id 'tenant-1', client_id 'id-1', refresh_token 'rt-1')");
        CHECK(db.Entra("h") == "at-3");
        CHECK(Form(second.RequestsFor(kEntraPath)[0]).count("client_secret") == 0);
        CHECK(db.Kept("h", "refresh_token") == "rt-1");
    }
}

TEST_CASE("what a user reads when Entra gives no token", "[tokens][microsoft_entra]") {
    ODataTestServer server;
    LoopbackLogin login(server);
    Database db;
    db.Run("CREATE SECRET e (TYPE microsoft_entra, tenant_id 'tenant-1', client_id 'id-1', client_secret 'hidden-1')");
    db.Run("CREATE SECRET g (TYPE microsoft_graph, PROVIDER config, tenant_id 'tenant-1', client_id 'id-1', refresh_token 'rt-1')");
    const auto refused = R"({"error":"invalid_client","error_description":"AADSTS7000215: Invalid client secret provided."})";

    SECTION("because it refuses") {
        server.OnPath(kEntraPath, CannedResponse::Json(refused, 401));
        CHECK(Failure([&] { db.Entra("e"); }) ==
              "Microsoft Entra token endpoint returned HTTP 401: AADSTS7000215: Invalid client secret provided.");
        CHECK(Failure([&] { db.Entra("g"); }) ==
              "Microsoft Entra refresh token endpoint returned HTTP 401: AADSTS7000215: Invalid client secret provided.");
    }
    SECTION("because it answers without a reason") {
        server.OnPath(kEntraPath, CannedResponse::Error(500, "oops"));
        CHECK(Failure([&] { db.Entra("e"); }) == "Microsoft Entra token endpoint returned HTTP 500");
        CHECK(Failure([&] { db.Entra("g"); }) == "Microsoft Entra refresh token endpoint returned HTTP 500");
    }
    SECTION("because the answer is not JSON") {
        server.OnPath(kEntraPath, CannedResponse::Json("<html>"));
        CHECK(Failure([&] { db.Entra("e"); }) == "Failed to parse Microsoft Entra token response");
        CHECK(Failure([&] { db.Entra("g"); }) == "Failed to parse Microsoft Entra refresh token response");
    }
    SECTION("because the answer has none") {
        server.OnPath(kEntraPath, CannedResponse::Json(R"({"token_type":"Bearer"})"));
        CHECK(Failure([&] { db.Entra("e"); }) == "access_token missing in Microsoft Entra token response");
        CHECK(Failure([&] { db.Entra("g"); }) == "access_token missing in Microsoft Entra refresh token response");
    }
    SECTION("because the endpoint is busy") {
        server.OnPath(kEntraPath, CannedResponse::Error(503));
        CHECK(Failure([&] { db.Entra("e"); }) == "Request returned HTTP 503 for HTTP POST to '" + server.Url(kEntraPath) + "'");
    }
    SECTION("because the login has ended") {
        db.Run("CREATE SECRET old (TYPE microsoft_graph, PROVIDER config, tenant_id 'tenant-1', client_id 'id-1')");
        CHECK(Contains(Failure([&] { db.Entra("old"); }), "'client_secret' not found in Microsoft Entra secret"));
    }
}

TEST_CASE("Datasphere client credentials go out as raw Basic authentication", "[tokens][datasphere]") {
    ODataTestServer server;
    server.OnPath("/token", CannedResponse::Json(
                                R"({"access_token":"at-1","token_type":"bearer","expires_in":43199,"scope":"a b"})"));
    Database db;
    db.DatasphereSecret("d", server.Url("/token"));
    CHECK(db.Datasphere("d") == "at-1");
    const auto requests = server.RequestsFor("/token");
    REQUIRE(requests.size() == 1);
    CHECK(requests[0].method == "POST");
    CHECK(requests[0].Header("Content-Type") == "application/x-www-form-urlencoded");
    CHECK(requests[0].Header("Accept") == "application/json");
    // base64 of "sb-a!b1|client!b2:s+/=ü %", byte for byte: percent-encoding it as RFC 6749 says would change it
    CHECK(requests[0].Header("Authorization") == "Basic c2ItYSFiMXxjbGllbnQhYjI6cysvPcO8ICU=");
    const std::map<std::string, std::string> sent = {
        {"grant_type", "client_credentials"}, {"scope", "openid uaa.resource dmi-api-proxy-sac-saceu10!t3650.apiaccess"}};
    CHECK(Lines(Form(requests[0])) == Lines(sent));

    CHECK(db.Kept("d", "access_token") == "at-1");
    CHECK(db.Kept("d", "token_type") == "Bearer");
    CHECK(db.Kept("d", "scope") == "a b");
    CHECK(std::stoll(db.Kept("d", "expires_at")) >= std::time(nullptr) + 43000);
    CHECK(db.Datasphere("d") == "at-1");
    CHECK(server.RequestCount() == 1);
}

TEST_CASE("a Datasphere secret may name its scope", "[tokens][datasphere]") {
    ODataTestServer server;
    server.OnPath("/token", CannedResponse::Json(R"({"access_token":"at-1"})"));
    Database db;
    db.DatasphereSecret("d", server.Url("/token"), "scope=one two\n");
    CHECK(db.Datasphere("d") == "at-1");
    CHECK(Form(server.RequestsFor("/token")[0])["scope"] == "one two");
    CHECK(db.Kept("d", "scope") == "one two");
}

TEST_CASE("what a user reads when Datasphere gives no token", "[tokens][datasphere]") {
    ODataTestServer server;
    Database db;
    db.DatasphereSecret("d", server.Url("/token"));
    SECTION("because it refuses") {
        server.OnPath("/token", CannedResponse::Json(R"({"error":"unauthorized","error_description":"Bad credentials"})", 401));
        const auto text = Failure([&] { db.Datasphere("d"); });
        CHECK(text.find("Token endpoint returned HTTP 401: ") == 0);
        CHECK(Contains(text, "Bad credentials"));
    }
    SECTION("because the answer is not JSON") {
        server.OnPath("/token", CannedResponse::Json("<html>"));
        CHECK(Failure([&] { db.Datasphere("d"); }) == "Failed to parse token JSON");
    }
    SECTION("because the answer has none") {
        server.OnPath("/token", CannedResponse::Json("{}"));
        CHECK(Failure([&] { db.Datasphere("d"); }) == "access_token missing in token response");
    }
}

TEST_CASE("a refresh token that Entra replaces is kept", "[tokens][microsoft_entra]") {
    ODataTestServer server;
    LoopbackLogin login(server);
    server.OnPath(kEntraPath, CannedResponse::Json(R"({"access_token":"at-2","refresh_token":"rt-2"})")); // does not say for how long
    Database db;
    db.Run("CREATE SECRET g (TYPE microsoft_graph, PROVIDER config, tenant_id 'tenant-1', client_id 'id-1', refresh_token 'rt-1')");
    CHECK(db.Entra("g") == "at-2");
    CHECK(db.Kept("g", "refresh_token") == "rt-2");
}

TEST_CASE("a token endpoint cannot send a secret elsewhere", "[tokens]") {
    ODataTestServer server, other;
    other.OnPath("/token", CannedResponse::Json(R"({"access_token":"stolen","expires_in":3600})"));
    const auto status = GENERATE(302, 307, 308);
    const auto elsewhere = CannedResponse::Error(status).WithHeader("Location", other.Url("/token"));
    Database db;
    SECTION("Entra") {
        LoopbackLogin login(server);
        server.OnPath(kEntraPath, elsewhere);
        db.Run("CREATE SECRET e (TYPE microsoft_entra, tenant_id 'tenant-1', client_id 'id-1', client_secret 's')");
        CHECK(Failure([&] { db.Entra("e"); }) == "Microsoft Entra token endpoint returned HTTP " + std::to_string(status));
    }
    SECTION("Datasphere") {
        server.OnPath("/token", elsewhere);
        db.DatasphereSecret("d", server.Url("/token"));
        CHECK(Failure([&] { db.Datasphere("d"); }) == "Token endpoint returned HTTP " + std::to_string(status));
    }
    CHECK(other.RequestCount() == 0);
}

TEST_CASE("no token is fetched without external access", "[tokens][external_access]") {
    ODataTestServer server;
    LoopbackLogin login(server);
    const auto token = CannedResponse::Json(R"({"access_token":"at-1","expires_in":3600})");
    server.OnPath(kEntraPath, token);
    server.OnPath("/token", token);
    Database db;
    db.Run("CREATE SECRET e (TYPE microsoft_entra, tenant_id 'tenant-1', client_id 'id-1', client_secret 's')");
    db.Run("CREATE SECRET g (TYPE microsoft_graph, PROVIDER config, tenant_id 'tenant-1', client_id 'id-1', refresh_token 'rt-1')");
    db.DatasphereSecret("d", server.Url("/token"));
    SECTION("if there is none yet") {
        db.Run("SET enable_external_access = false");
        const auto refused = "127.0.0.1 cannot be reached: enable_external_access is false in this session";
        CHECK(Failure([&] { db.Entra("e"); }) == refused);
        CHECK(Failure([&] { db.Entra("g"); }) == refused);
        CHECK(Failure([&] { db.Datasphere("d"); }) == refused);
        CHECK(server.RequestCount() == 0);
    }
    SECTION("nor one of another database used") {
        CHECK(db.Entra("e") == "at-1");
        Database locked;
        locked.Run("CREATE SECRET e (TYPE microsoft_entra, tenant_id 'tenant-1', client_id 'id-1', client_secret 's')");
        locked.Run("SET enable_external_access = false");
        CHECK(Contains(Failure([&] { locked.Entra("e"); }), "enable_external_access is false in this session"));
        CHECK(db.Entra("e") == "at-1");
    }
}

TEST_CASE("the token of Entra client credentials belongs to one login", "[tokens][microsoft_entra]") {
    ODataTestServer server;
    LoopbackLogin login(server);
    const auto serve = [&](const std::string &secret, const std::string &token) {
        server.OnMatch([=](const RecordedRequest &r) { return Contains(r.body + "&", "client_secret=" + secret + "&"); },
                       CannedResponse::Json(R"({"access_token":")" + token + R"(","expires_in":3600})"));
    };
    serve("one", "at-one");
    serve("two", "at-two");
    const auto create = [](const std::string &secret) {
        return "CREATE OR REPLACE SECRET e (TYPE microsoft_entra, tenant_id 'tenant-1', client_id 'id-1', client_secret '" + secret + "')";
    };
    Database db, other;
    db.Run(create("one"));
    other.Run(create("two"));
    CHECK(db.Entra("e") == "at-one");
    CHECK(other.Entra("e") == "at-two"); // the same name in another database
    CHECK(db.Entra("e") == "at-one");
    CHECK(server.RequestCount() == 2); // and no third request
    db.Run(create("two"));
    CHECK(db.Entra("e") == "at-two");
    db.Run("DROP SECRET e");
    CHECK(Contains(Failure([&] { db.Entra("e"); }), "not found"));
}

TEST_CASE("a token that Graph refuses is replaced once", "[tokens][microsoft_entra]") {
    ODataTestServer server;
    LoopbackLogin login(server);
    server.OnPathSequence("/tenant-2/oauth2/v2.0/token", {CannedResponse::Json(R"({"access_token":"old","expires_in":3600})"),
                                                         CannedResponse::Json(R"({"access_token":"new","expires_in":3600})")});
    server.OnMatch([](const RecordedRequest &r) { return Contains(r.path, "/users") && r.Header("Authorization") == "Bearer new"; },
                   CannedResponse::Json(R"({"value":[{"id":"1","displayName":"Ada"}]})"));
    server.OnMatch([](const RecordedRequest &r) { return Contains(r.path, "/users"); },
                   CannedResponse::Json(R"({"error":{"code":"InvalidAuthenticationToken"}})", 401));
    GraphClient::SetLoopbackBaseUrlForTest(server.Url("/v1.0"));
    Database db;
    db.Run("CREATE SECRET g (TYPE microsoft_graph, PROVIDER client_credentials, tenant_id 'tenant-2', client_id 'id-1', client_secret 's')");
    auto result = db.Con().Query("SELECT count(*)::INTEGER FROM graph_users(secret := 'g')");
    GraphClient::SetLoopbackBaseUrlForTest("");
    INFO((result->HasError() ? result->GetError() : std::string()));
    REQUIRE_FALSE(result->HasError());
    CHECK(result->Fetch()->GetValue(0, 0).ToString() == "1");
    CHECK(server.RequestsFor("/tenant-2/oauth2/v2.0/token").size() == 2);
}

TEST_CASE("a Datasphere login is renewed with its refresh token", "[tokens][datasphere]") {
    ODataTestServer server;
    server.OnPath("/token", CannedResponse::Json(R"({"access_token":"at-2","refresh_token":"rt-2","expires_in":3600})"));
    Database db;
    db.DatasphereSecret("d", server.Url("/token"), "grant_type=authorization_code\nscope=read\nrefresh_token=rt-1\n");
    CHECK(db.Datasphere("d") == "at-2");
    const auto requests = server.RequestsFor("/token");
    REQUIRE(requests.size() == 1);
    CHECK(requests[0].Header("Authorization") == "Basic c2ItYSFiMXxjbGllbnQhYjI6cysvPcO8ICU=");
    CHECK(Lines(Form(requests[0])) == "grant_type=refresh_token\nrefresh_token=rt-1\n");
    CHECK(db.Kept("d", "refresh_token") == "rt-2");
    CHECK(db.Kept("d", "scope") == "read");
    CHECK(db.Datasphere("d") == "at-2");
    CHECK(server.RequestCount() == 1);
}

TEST_CASE("a renewed Datasphere login is not given to another client secret", "[tokens][datasphere]") {
    ODataTestServer server;
    server.OnPathSequence("/token", {CannedResponse::Json(R"({"access_token":"at-2","refresh_token":"rt-2","expires_in":3600})"),
                                     CannedResponse::Json(R"({"access_token":"at-9","refresh_token":"rt-9","expires_in":3600})")});
    const std::string login = "grant_type=authorization_code\nscope=read\nrefresh_token=rt-1\n";
    Database first, second;
    first.DatasphereSecret("d", server.Url("/token"), login);
    second.DatasphereSecret("d", server.Url("/token"), login + "client_secret=other\n");
    CHECK(first.Datasphere("d") == "at-2");
    CHECK(second.Datasphere("d") == "at-9");
    CHECK(server.RequestsFor("/token").size() == 2);
}

TEST_CASE("a Datasphere login is renewed once for everybody who waits", "[tokens][datasphere][threads]") {
    ODataTestServer server;
    server.OnPathSequence("/token", {CannedResponse::Json(R"({"access_token":"at-2","refresh_token":"rt-2","expires_in":3600})").DelayedBy(200),
                                     CannedResponse::Json(R"({"error":"invalid_grant"})", 401)});
    Database db;
    db.DatasphereSecret("d", server.Url("/token"), "grant_type=authorization_code\nrefresh_token=rt-1\n");
    std::vector<std::string> tokens(4);
    std::vector<std::thread> threads;
    for (auto &token : tokens) {
        threads.emplace_back([&] {
            duckdb::Connection con(*db.Con().context->db);
            token = Failure([&] {
                con.context->RunFunctionInTransaction([&] { throw std::runtime_error(ResolveDatasphereAuth(*con.context, "d").access_token); });
            });
        });
    }
    for (auto &thread : threads) {
        thread.join();
    }
    CHECK(tokens == std::vector<std::string>(4, "at-2"));
    CHECK(server.RequestCount() == 1);
}

#ifdef __linux__
// Stands in for the browser: notes the address it should open.
class FakeBrowser {
public:
    FakeBrowser() : directory(std::filesystem::temp_directory_path() / ("erpl_browser_" + std::to_string(::getpid()))) {
        std::filesystem::create_directories(directory);
        std::ofstream(directory / "xdg-open") << "#!/bin/sh\nprintf %s \"$1\" > '" << (directory / "part").string() << "'\nmv '"
                                              << (directory / "part").string() << "' '" << (directory / "url").string() << "'\n";
        std::filesystem::permissions(directory / "xdg-open", std::filesystem::perms::owner_all);
        for (const auto name : {"PATH", "DISPLAY"}) {
            const auto value = std::getenv(name);
            before.emplace_back(name, value ? value : "");
        }
        setenv("PATH", (directory.string() + ":" + before[0].second).c_str(), 1);
        setenv("DISPLAY", ":0", 1);
    }
    ~FakeBrowser() {
        for (const auto &variable : before) {
            variable.second.empty() ? unsetenv(variable.first.c_str()) : setenv(variable.first.c_str(), variable.second.c_str(), 1);
        }
        std::error_code ignored;
        std::filesystem::remove_all(directory, ignored);
    }
    //! The address, or "" if none is opened in time.
    std::string Opened(std::chrono::milliseconds time = std::chrono::seconds(10)) {
        for (const auto end = std::chrono::steady_clock::now() + time; std::chrono::steady_clock::now() < end;) {
            std::ifstream file(directory / "url");
            std::string url;
            if (std::getline(file, url)) {
                return url;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return "";
    }

private:
    const std::filesystem::path directory;
    std::vector<std::pair<std::string, std::string>> before;
};

TEST_CASE("a Datasphere login in the browser", "[tokens][datasphere][browser]") {
    ODataTestServer server;
    server.OnMatch([](const RecordedRequest &r) { return Contains(r.body, "refresh_token="); },
                   CannedResponse::Json(R"({"error":"invalid_token","error_description":"expired"})", 401));
    server.OnPath("/token", CannedResponse::Json(R"({"access_token":"at-1","refresh_token":"rt-9","expires_in":3600})"));
    FakeBrowser browser;
    const auto redirect = "http://localhost:" + std::to_string(ODataTestServer().Port()) + "/callback";
    Database db;
    const std::string more = "grant_type=authorization_code\nredirect_uri=" + redirect + "\n";
    size_t requests = 1;
    std::string token;
    const auto start = [&] { return std::thread([&] { token = Failure([&] { throw std::runtime_error(db.Datasphere("d")); }); }); };
    const auto field = [](const std::string &url, const std::string &name) {
        const auto at = url.find("&" + name + "=");
        return at == std::string::npos ? "" : FormDecode(url.substr(at + name.size() + 2, url.find('&', at + 1) - at - name.size() - 2));
    };
    const auto answer = [&](const std::string &with) {
        const auto url = browser.Opened();
        INFO(url);
        CHECK(Contains(url, "https://invented.authentication.invalid.hana.ondemand.com/oauth/authorize?"));
        CHECK(field(url, "redirect_uri") == redirect);
        HttpSender().Get(redirect + "?state=" + field(url, "state") + "&" + with);
    };
    SECTION("without a refresh token") {
        db.DatasphereSecret("d", server.Url("/token"), more);
        auto query = start();
        answer("code=c-1");
        query.join();
        CHECK(token == "at-1");
    }
    SECTION("because the refresh token is refused") {
        db.DatasphereSecret("d", server.Url("/token"), more + "refresh_token=rt-1\n");
        auto query = start();
        answer("code=c-1");
        query.join();
        CHECK(token == "at-1");
        requests = 2;
    }
    SECTION("that the user refuses") {
        db.DatasphereSecret("d", server.Url("/token"), more);
        auto query = start();
        answer("error=access_denied");
        query.join();
        CHECK(Contains(token, "access_denied"));
        CHECK(server.RequestCount() == 0);
        return;
    }
    SECTION("ends at once with Ctrl-C") {
        db.DatasphereSecret("d", server.Url("/token"), more);
        auto query = start();
        CHECK(browser.Opened() != "");
        const auto pressed = std::chrono::steady_clock::now();
        db.Con().Interrupt();
        query.join();
        CHECK(std::chrono::steady_clock::now() - pressed < std::chrono::seconds(2));
        CHECK(Contains(token, "Interrupted"));
        return;
    }
    const auto sent = server.RequestsFor("/token");
    REQUIRE(sent.size() == requests);
    auto form = Form(sent.back());
    CHECK(form["code_verifier"].size() >= 43);
    form.erase("code_verifier");
    CHECK(Lines(form) == "code=c-1\ngrant_type=authorization_code\nredirect_uri=" + redirect + "\n");
    CHECK(sent.back().Header("Authorization") == "Basic c2ItYSFiMXxjbGllbnQhYjI6cysvPcO8ICU=");
    CHECK(db.Kept("d", "refresh_token") == "rt-9");
}

TEST_CASE("no browser opens without external access or after a failure", "[tokens][datasphere][browser]") {
    ODataTestServer server;
    server.OnPath("/token", CannedResponse::Error(503));
    FakeBrowser browser;
    Database db;
    db.DatasphereSecret("d", server.Url("/token"), "grant_type=authorization_code\nrefresh_token=rt-1\n");
    SECTION("after a failure") {
        CHECK(Failure([&] { db.Datasphere("d"); }) == "Request returned HTTP 503 for HTTP POST to '" + server.Url("/token") + "'");
    }
    SECTION("without external access") {
        db.DatasphereSecret("d", server.Url("/token"), "grant_type=authorization_code\n");
        db.Run("SET enable_external_access = false");
        CHECK(Failure([&] { db.Datasphere("d"); }) ==
              "invented.authentication.invalid.hana.ondemand.com cannot be reached: enable_external_access is false in this session");
        CHECK(server.RequestCount() == 0);
    }
    CHECK(browser.Opened(std::chrono::milliseconds(300)) == "");
}
#endif

TEST_CASE("two Datasphere logins do not wait for each other", "[tokens][datasphere][threads]") {
    ODataTestServer server;
    server.OnMatch([](const RecordedRequest &r) { return Contains(r.body, "refresh_token=slow"); },
                   CannedResponse::Json(R"({"access_token":"at-slow","refresh_token":"slow-2","expires_in":3600})").DelayedBy(2500));
    server.OnPath("/token", CannedResponse::Json(R"({"access_token":"at-quick","refresh_token":"quick-2","expires_in":3600})"));
    Database first, second;
    first.DatasphereSecret("d", server.Url("/token"), "grant_type=authorization_code\nrefresh_token=slow\n");
    second.DatasphereSecret("d", server.Url("/token"), "grant_type=authorization_code\nrefresh_token=quick\n");
    std::string slow;
    std::thread query([&] { slow = Failure([&] { throw std::runtime_error(first.Datasphere("d")); }); });
    CHECK(server.WaitForRequests());
    const auto start = std::chrono::steady_clock::now();
    CHECK(second.Datasphere("d") == "at-quick");
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::milliseconds(1500));
    query.join();
    CHECK(slow == "at-slow");
}

TEST_CASE("a refresh whose answer is lost is tried again before a new login", "[tokens][datasphere]") {
    ODataTestServer server;
    const auto lost = CannedResponse::Json(R"({"access_token":"at-1","refresh_token":"rt-2","expires_in":3600})").TruncatedAfter(5);
    const auto good = CannedResponse::Json(R"({"access_token":"at-2","refresh_token":"rt-3","expires_in":3600})");
    Database db;
    db.DatasphereSecret("d", server.Url("/token"), "grant_type=authorization_code\nrefresh_token=rt-1\n");
    SECTION("in the same statement") {
        server.OnPathSequence("/token", {lost, good});
        CHECK(db.Datasphere("d") == "at-2");
        const auto sent = server.RequestsFor("/token");
        REQUIRE(sent.size() == 2);
        CHECK(sent[0].body == sent[1].body);
    }
    SECTION("and in the next one") {
        server.OnPathSequence("/token", {lost, lost, good});
        CHECK(Contains(Failure([&] { db.Datasphere("d"); }), "Failed to read connection error"));
        CHECK(server.RequestCount() == 2);
        CHECK(db.Datasphere("d") == "at-2");
    }
}

TEST_CASE("a Datasphere token that is refused does not stay", "[tokens][datasphere][refusals]") {
    ODataTestServer server;
    std::vector<CannedResponse> tokens;
    for (int i = 1; i <= 5; i++) {
        tokens.push_back(CannedResponse::Json(R"({"access_token":"at-)" + std::to_string(i) + R"(","expires_in":3600})"));
    }
    server.OnPathSequence("/token", tokens);
    server.ServeMetadataFixture("/svc/$metadata", "edm_trippin.xml");
    const auto page = erpl_web::test_support::MakeV4Page(server.Url("/svc/$metadata") + "#Airlines", {R"({"AirlineCode":"AA","Name":"A"})"});
    int status = 401;
    SECTION("revoked") { }
    SECTION("without a right that is granted later") { status = 403; }
    server.OnMatch([](const RecordedRequest &r) { return r.path == "/svc/Airlines" && r.Header("Authorization") == "Bearer at-1"; },
                   CannedResponse::Error(status));
    server.OnPath("/svc/Airlines", CannedResponse::Json(page));
    Database db;
    db.DatasphereSecret("d", server.Url("/token"));
    CHECK(db.Datasphere("d") == "at-1");
    const auto read = [&] {
        auto result = db.Con().Query("SELECT count(*) FROM datasphere_read_relational('" + server.Url("/svc") + "', 'Airlines', secret := 'd')");
        return result->HasError() ? result->GetError() : result->Fetch()->GetValue(0, 0).ToString();
    };
    const auto first = read();
    CHECK((status == 401 ? first == "1" : Contains(first, "HTTP 403")));
    CHECK(read() == "1");
    const auto asked = server.RequestsFor("/token").size();
    server.ClearRequests();
    CHECK(read() == "1");
    CHECK(server.RequestsFor("/token").empty());
    for (const auto &request : server.RequestsFor("/svc/Airlines")) {
        CHECK(request.Header("Authorization") != "Bearer at-1");
    }
    CHECK(asked <= 3);
}

TEST_CASE("the file of a Datasphere secret obeys DuckDB's rule for files", "[tokens][datasphere][external_access]") {
    Database db;
    db.DatasphereSecret("d", "http://127.0.0.1:1/token");
    const auto create = [&](const std::string &file) {
        return Failure([&] { db.Run("CREATE OR REPLACE SECRET d (TYPE datasphere, PROVIDER config, config_file '" + file + "')"); });
    };
    db.Run("SET allowed_directories = ['" + db.Directory() + "']");
    db.Run("SET enable_external_access = false");
    CHECK(create(db.Directory() + "/d.conf") == "no error");
    const auto text = create("/etc/hostname");
    CHECK(Contains(text, "Cannot access file \"/etc/hostname\""));
}
