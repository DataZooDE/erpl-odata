#include "catch.hpp"

#include "odata_test_server.hpp"
#include "test_database.hpp"
#include "test_extension_load_sql.hpp"

#include <chrono>
#include <thread>

using erpl_web::test_support::CannedResponse;
using erpl_web::test_support::ODataTestServer;
using erpl_web::test_support::TestDatabase;

TEST_CASE("Ctrl-C ends a read at once", "[cancel]") {
    ODataTestServer server;
    std::string path = "/x", read = "http_get";
    SECTION("while it waits as long as the server asked for") {
        server.OnPath("/x", CannedResponse::Error(429).WithHeader("Retry-After", "30"));
    }
    SECTION("while the server is silent") {
        server.OnPath("/x", CannedResponse::Json("{}").DelayedBy(4000));
    }
    SECTION("while metadata is asked for again") {
        server.OnMatch([](const erpl_web::test_support::RecordedRequest &) { return true; },
                       CannedResponse::Error(503).WithHeader("Retry-After", "30"));
        path = "/svc/Things";
        read = "odata_read";
    }
    TestDatabase database;
    auto &con = database.Con();
    REQUIRE_FALSE(con.Query(ErplOdataLoadSql())->HasError());
    std::string error;
    std::thread query([&] {
        auto result = con.Query("SELECT * FROM " + read + "('" + server.Url(path) + "')");
        error = result->HasError() ? result->GetError() : "no error";
    });
    while (server.RequestCount() == 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    const auto pressed = std::chrono::steady_clock::now();
    con.Interrupt();
    query.join();
    CHECK(std::chrono::steady_clock::now() - pressed < std::chrono::milliseconds(1500));
    CHECK(error.find("Interrupted") != std::string::npos);
    CHECK(server.RequestCount() == 1);
}

TEST_CASE("a login that is told to wait holds up no other one", "[cancel][throttle]") {
    ODataTestServer server;
    std::string header;
    SECTION("Authorization") { header = "Authorization"; }
    SECTION("an API key") { header = "X-Api-Key"; }
    const auto busy = [&](const erpl_web::test_support::RecordedRequest &r) { return r.Header(header) == "first"; };
    server.OnMatch(busy, CannedResponse::Error(429).WithHeader("Retry-After", "3"));
    server.OnMatch([&](const erpl_web::test_support::RecordedRequest &r) { return !busy(r); }, CannedResponse::Json("{}"));
    TestDatabase database;
    auto &con = database.Con();
    REQUIRE_FALSE(con.Query(ErplOdataLoadSql())->HasError());
    duckdb::Connection other(*con.context->db);
    const auto read = [&](const std::string &login) {
        return "SELECT status FROM http_get('" + server.Url("/x") + "', headers := MAP{'" + header + "': '" + login + "'})";
    };
    std::thread query([&] { con.Query(read("first")); });
    while (server.RequestCount() == 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    const auto start = std::chrono::steady_clock::now();
    const auto result = other.Query(read("second"));
    const auto took = std::chrono::steady_clock::now() - start;
    con.Interrupt();
    query.join();
    INFO((result->HasError() ? result->GetError() : std::string()));
    CHECK_FALSE(result->HasError());
    CHECK(std::chrono::duration_cast<std::chrono::milliseconds>(took).count() < 1000);
}
