#include "catch.hpp"

#include "http_types.hpp"
#include "odata_test_server.hpp"
#include "test_database.hpp"
#include "test_extension_load_sql.hpp"

#include <chrono>
#include <thread>

// What a user reads when a request cannot be sent or is not answered.

using namespace erpl_web;
using erpl_web::test_support::CannedResponse;
using erpl_web::test_support::ODataTestServer;
using erpl_web::test_support::RecordedRequest;
using erpl_web::test_support::TestDatabase;

namespace {

class Database : public TestDatabase {
public:
    Database() { REQUIRE_FALSE(Con().Query(ErplOdataLoadSql())->HasError()); }
    std::string Error(const std::string &sql) {
        auto result = Con().Query(sql);
        return result->HasError() ? result->GetError() : "no error";
    }
};

} // namespace

TEST_CASE("the reason why there is no answer is part of the error", "[texts]") {
    Database db;
    ODataTestServer server;
    const auto free_port = ODataTestServer().Port();
    const auto nobody = "http://127.0.0.1:" + std::to_string(free_port) + "/x";
    CHECK_THAT(db.Error("SELECT status FROM http_get('" + nobody + "')"),
               Catch::Contains("Could not establish connection error for HTTP GET to '" + nobody + "': ") && Catch::Contains("cannot connect to 127.0.0.1:"));
    server.OnPath("/cut", CannedResponse::Json(R"({"a":1})").TruncatedAfter(3));
    CHECK_THAT(db.Error("SELECT status FROM http_get('" + server.Url("/cut") + "')"),
               Catch::Contains("Failed to read connection error for HTTP GET to '" + server.Url("/cut") + "': "));
    // not DuckDB's JSON of an exception inside another one
    const auto text = db.Error("SELECT * FROM odata_read('" + nobody + "')");
    CHECK_THAT(text, Catch::Contains("Could not establish connection error") && !Catch::Contains("exception_message"));
}

TEST_CASE("an IPv6 address is an address", "[texts]") {
    const HttpUrl url("https://[2001:db8::1]:8443/a?b=c");
    CHECK(url.Host() == "[2001:db8::1]");
    CHECK(url.Port() == "8443");
    CHECK(url.ToString() == "https://[2001:db8::1]:8443/a?b=c");
    CHECK(HttpUrl("http://[::1]/x").Host() == "[::1]");
    CHECK(HttpUrl("http://[::1]/x").Port() == "");
    CHECK(HttpUrl("http://u:p@[::1]:80/x").Username() == "u");
    CHECK(HttpUrl("http://u:p@[::1]:80/x").Host() == "[::1]");
}

TEST_CASE("an address that is sent as it is may not have a space", "[texts]") {
    Database db;
    ODataTestServer server;
    server.OnPath("/a b", CannedResponse::Json("{}"));
    CHECK(db.Error("SELECT status FROM http_get('" + server.Url("/a b") + "')") == "no error");
    CHECK(db.Error("SELECT status FROM http_get('" + server.Url("/a%20b") + "', url_encode := false)") == "no error");
    CHECK_THAT(db.Error("SELECT status FROM http_get('" + server.Url("/a b") + "', url_encode := false)"),
               Catch::Contains("it has a space, and the address is sent as it is: write %20 instead"));
    CHECK(server.RequestCount() == 2);
}

TEST_CASE("Ctrl-C while odata_read looks at the columns is an interruption", "[texts][cancel]") {
    Database db;
    ODataTestServer server;
    server.OnMatch([](const RecordedRequest &) { return true; }, CannedResponse::Json("{}").DelayedBy(2000));
    std::string sql;
    SECTION("odata_read") { sql = "SELECT * FROM odata_read('" + server.Url("/svc/Things") + "')"; }
    SECTION("odata_describe") { sql = "SELECT * FROM odata_describe('" + server.Url("/svc/") + "')"; }
    SECTION("a table of an attached service") {
        CHECK(db.Error("ATTACH '" + server.Url("/svc/") + "' AS o (TYPE odata)") == "no error");
        sql = "SELECT * FROM o.Things";
    }
    server.ClearRequests();
    std::string text;
    std::thread query([&] { text = db.Error(sql); });
    CHECK(server.WaitForRequests());
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    db.Con().Interrupt();
    query.join();
    INFO(text);
    CHECK(text.find("INTERRUPT Error: Interrupted!") == 0);
}

TEST_CASE("the reason why a table has no columns comes first", "[texts]") {
    Database db;
    ODataTestServer server;
    server.OnPath("/svc/Things", CannedResponse::Json(R"({"value":[]})"));
    const auto read = "SELECT * FROM odata_read('" + server.Url("/svc/Things") + "')";
    server.ServeMetadataFixture("/svc/$metadata", "edm_trippin.xml");
    const auto text = db.Error(read);
    CHECK_THAT(text, Catch::Contains("': the $metadata of the service names no entity set 'Things'"));
    CHECK_THAT(text, !Catch::Contains("could not be read"));
}
