// GitHub #250: the #169 fallback that recovers a delta token from DeltaLinksOf<EntitySet> only ever
// ran for a single-page initial load. It is gated on `preference_applied && !has_more_pages`, but
// preference_applied is only set for the "initial_load" request - the first page - and the last page
// of a multi-page extraction is a "next_page" request, so the flag is never set on the one page where
// !has_more_pages finally holds. Every multi-page extraction from such a service then silently
// re-extracted everything on the next read.

#include "catch.hpp"
#include "test_extension_load_sql.hpp"
#include "duckdb_compat.hpp"
#include "duckdb.hpp"

#include "odata_test_server.hpp"
#include "odp_test_db.hpp"

#include <string>

using erpl_web::test_support::CannedResponse;
using erpl_web::test_support::ODataTestServer;
using erpl_web::test_support::RecordedRequest;

namespace {

const std::string SERVICE = "/sap/opu/odata/sap/Z_TEST_SRV";
const std::string ENTITY_SET = "FactsOf0D_NW_C01";

std::string Rows(int first, int count)
{
    std::string rows;
    for (int i = first; i < first + count; i++) {
        rows += std::string(rows.empty() ? "" : ",") + R"({"D_NW_DIV":")" + std::to_string(i) +
                R"(","ODQ_CHANGEMODE":"C"})";
    }
    return rows;
}

// An initial load that spans two pages, from a service that never puts __delta in a body but does
// populate DeltaLinksOf<EntitySet> (the shape #169 describes).
void ServeTwoPageExtractionWithoutBodyDelta(ODataTestServer &server)
{
    const std::string entity_path = SERVICE + "/" + ENTITY_SET;
    server.ServeMetadataFixture(SERVICE + "/$metadata", "edm_sap_odp_bw_fact.xml");
    server.ServeMetadataFixture(entity_path + "/$metadata", "edm_sap_odp_bw_fact.xml");

    // A request carrying the token is the follow-up read; it reports no changes.
    server.OnMatch(
        [entity_path](const RecordedRequest &request) {
            return request.path == entity_path && request.query.find("deltatoken") != std::string::npos;
        },
        CannedResponse::Json(R"({"d":{"results":[]}})"));

    // Page 2: the last page. No __next, and no __delta.
    server.OnMatch(
        [entity_path](const RecordedRequest &request) {
            return request.path == entity_path && request.query.find("$skiptoken=2") != std::string::npos;
        },
        CannedResponse::Json(R"({"d":{"results":[)" + Rows(2, 2) + R"(]}})"));

    // Page 1: change tracking confirmed, a next link, and no __delta.
    server.OnPath(entity_path,
                  CannedResponse::Json(R"({"d":{"results":[)" + Rows(0, 2) + R"(],"__next":")" +
                                       server.Url(entity_path) + R"(?$format=json&$skiptoken=2"}})")
                      .WithHeader("Preference-Applied", "odata.track-changes"));

    server.OnPath(SERVICE + "/DeltaLinksOf" + ENTITY_SET,
                  CannedResponse::Json(R"({"d":{"results":[{"DeltaToken":"D_RECOVERED_MULTI",)"
                                       R"("IsInitialLoad":"True"}]}})"));
}

}  // namespace

TEST_CASE("a multi-page initial load recovers its delta token from DeltaLinksOf",
          "[odp_delta_links][multipage]") {
    ODataTestServer server;
    ServeTwoPageExtractionWithoutBodyDelta(server);

    odp_test::TempDatabase database("odp_250_multipage");
    auto &con = database.Conn();
    REQUIRE_FALSE(con.Query(ErplOdataLoadSql())->HasError());
    const std::string url = server.Url(SERVICE + "/" + ENTITY_SET);

    auto read = con.Query("SELECT COUNT(*) FROM odp_odata_read('" + url + "')");
    INFO((read->HasError() ? read->GetError() : std::string()));
    REQUIRE_FALSE(read->HasError());
    REQUIRE(duckdb_compat::ResultValue(*read, 0, 0).GetValue<int64_t>() == 4);

    auto state = con.Query("SELECT delta_token FROM erpl_web.odp_subscriptions");
    REQUIRE_FALSE(state->HasError());
    REQUIRE(state->RowCount() == 1);
    INFO("stored delta token: '" << duckdb_compat::ResultValue(*state, 0, 0).ToString() << "'");
    CHECK(duckdb_compat::ResultValue(*state, 0, 0).ToString() == "D_RECOVERED_MULTI");
}

TEST_CASE("the read after a multi-page initial load is a delta, not a second full extraction",
          "[odp_delta_links][multipage]") {
    ODataTestServer server;
    ServeTwoPageExtractionWithoutBodyDelta(server);

    odp_test::TempDatabase database("odp_250_followup");
    auto &con = database.Conn();
    REQUIRE_FALSE(con.Query(ErplOdataLoadSql())->HasError());
    const std::string url = server.Url(SERVICE + "/" + ENTITY_SET);

    REQUIRE_FALSE(con.Query("SELECT COUNT(*) FROM odp_odata_read('" + url + "')")->HasError());

    server.ClearRequests();
    auto second = con.Query("SELECT COUNT(*) FROM odp_odata_read('" + url + "')");
    INFO((second->HasError() ? second->GetError() : std::string()));
    REQUIRE_FALSE(second->HasError());

    bool sent_token = false;
    for (const auto &request : server.RequestsFor(SERVICE + "/" + ENTITY_SET)) {
        sent_token = sent_token || request.query.find("deltatoken") != std::string::npos;
    }
    INFO("without a recovered token the second read re-extracts everything");
    CHECK(sent_token);
    CHECK(duckdb_compat::ResultValue(*second, 0, 0).GetValue<int64_t>() == 0);
}

// The recovery runs on the LAST page, whose URL is a server-supplied __next link and may point at
// another origin. ExecuteNextPage rightly sends that request without credentials; the DeltaLinksOf
// lookup must not be derived from that URL, or it would send them to the foreign host. It has to go
// to the service the caller pointed at, which is where DeltaLinksOf lives anyway.
TEST_CASE("token recovery after a cross-origin last page does not send credentials to the other origin",
          "[odp_delta_links][multipage][origin]") {
    ODataTestServer service;
    ODataTestServer foreign;
    const std::string entity_path = SERVICE + "/" + ENTITY_SET;

    service.ServeMetadataFixture(SERVICE + "/$metadata", "edm_sap_odp_bw_fact.xml");
    service.ServeMetadataFixture(entity_path + "/$metadata", "edm_sap_odp_bw_fact.xml");
    // Page 1 lives on the service and sends the client to the foreign origin for page 2.
    service.OnPath(entity_path,
                   CannedResponse::Json(R"({"d":{"results":[)" + Rows(0, 2) + R"(],"__next":")" +
                                        foreign.Url(entity_path) + R"(?$format=json&$skiptoken=2"}})")
                       .WithHeader("Preference-Applied", "odata.track-changes"));
    service.OnPath(SERVICE + "/DeltaLinksOf" + ENTITY_SET,
                   CannedResponse::Json(R"({"d":{"results":[{"DeltaToken":"D_FROM_SERVICE",)"
                                        R"("IsInitialLoad":"True"}]}})"));
    // The foreign origin serves the last page, with no __delta.
    foreign.OnPath(entity_path, CannedResponse::Json(R"({"d":{"results":[)" + Rows(2, 2) + R"(]}})"));

    odp_test::TempDatabase database("odp_250_origin");
    auto &con = database.Conn();
    REQUIRE_FALSE(con.Query(ErplOdataLoadSql())->HasError());
    REQUIRE_FALSE(con.Query("CREATE SECRET svc (TYPE http_basic, USERNAME 'u', PASSWORD 'p', SCOPE '" +
                            service.BaseUrl() + "')")
                      ->HasError());

    auto read = con.Query("SELECT COUNT(*) FROM odp_odata_read('" + service.Url(entity_path) + "')");
    INFO((read->HasError() ? read->GetError() : std::string()));
    REQUIRE_FALSE(read->HasError());
    REQUIRE(duckdb_compat::ResultValue(*read, 0, 0).GetValue<int64_t>() == 4);

    for (const auto &request : foreign.Requests()) {
        INFO("the foreign origin received: " << request.method << " " << request.target);
        CHECK_FALSE(request.HasHeader("Authorization"));
        CHECK(request.target.find("DeltaLinksOf") == std::string::npos);
    }

    // The token still comes back: DeltaLinksOf was asked of the service, not of the foreign host.
    auto state = con.Query("SELECT delta_token FROM erpl_web.odp_subscriptions");
    REQUIRE_FALSE(state->HasError());
    REQUIRE(state->RowCount() == 1);
    CHECK(duckdb_compat::ResultValue(*state, 0, 0).ToString() == "D_FROM_SERVICE");
}

// SAP Gateway pages a DELTA by repeating the request's own "!deltatoken" beside "$skiptoken" on "__next".
// Seen on an ABAP 7.5x system: 15000 rows a page, eleven and more pages, the same old token on every link.
// Reading that link as the end of the extraction returned page 1 as if it were everything, without an error, and
// left the old token in place. Only the last page has the new token.
namespace {

void ServeThreePageDelta(ODataTestServer &server, const std::string &skiptoken_name, const std::string &last_link)
{
    const std::string entity_path = SERVICE + "/" + ENTITY_SET;
    const std::string next = server.Url(entity_path) + "?!deltatoken='D_OLD'&$format=json&" + skiptoken_name + "=R_";
    server.ServeMetadataFixture(SERVICE + "/$metadata", "edm_sap_odp_bw_fact.xml");
    server.ServeMetadataFixture(entity_path + "/$metadata", "edm_sap_odp_bw_fact.xml");
    const auto page = [entity_path](const std::string &skip) {
        return [entity_path, skip](const RecordedRequest &request) {
            return request.path == entity_path && request.query.find("skiptoken=" + skip) != std::string::npos;
        };
    };
    server.OnMatch(page("R_3"), CannedResponse::Json(R"({"d":{"results":[)" + Rows(4, 1) + "]," + last_link + "}}"));
    server.OnMatch(page("R_2"), CannedResponse::Json(R"({"d":{"results":[)" + Rows(2, 2) + R"(],"__next":")" + next + R"(3"}})"));
    server.OnMatch(
        [entity_path](const RecordedRequest &request) {
            return request.path == entity_path && request.query.find("deltatoken") != std::string::npos;
        },
        CannedResponse::Json(R"({"d":{"results":[)" + Rows(0, 2) + R"(],"__next":")" + next + R"(2"}})"));
}

void CheckThreePageDelta(const std::string &skiptoken_name, const std::string &last_link)
{
    ODataTestServer server;
    ServeThreePageDelta(server, skiptoken_name, last_link);
    odp_test::TempDatabase database("odp_delta_pages");
    auto &con = database.Conn();
    REQUIRE_FALSE(con.Query(ErplOdataLoadSql())->HasError());
    const std::string url = server.Url(SERVICE + "/" + ENTITY_SET);

    auto read = con.Query("SELECT COUNT(*), COUNT(DISTINCT D_NW_DIV) FROM odp_odata_read('" + url +
                          "', import_delta_token => 'D_OLD')");
    INFO((read->HasError() ? read->GetError() : std::string()));
    REQUIRE_FALSE(read->HasError());
    CHECK(duckdb_compat::ResultValue(*read, 0, 0).GetValue<int64_t>() == 5);
    CHECK(duckdb_compat::ResultValue(*read, 1, 0).GetValue<int64_t>() == 5);

    auto state = con.Query("SELECT delta_token FROM erpl_web.odp_subscriptions");
    REQUIRE_FALSE(state->HasError());
    REQUIRE(state->RowCount() == 1);
    CHECK(duckdb_compat::ResultValue(*state, 0, 0).ToString() == "D_NEW");
}

}  // namespace

TEST_CASE("a delta of several pages is read to its last page", "[odp_delta_links][multipage][delta_pages]") {
    SECTION("the new token arrives on __delta") {
        CheckThreePageDelta("$skiptoken", R"("__delta":"https://sap.example.com/X_SRV/EntityOfX?!deltatoken='D_NEW'")");
    }
    SECTION("the new token arrives on __next (#102)") {
        CheckThreePageDelta("$skiptoken", R"("__next":"https://sap.example.com/X_SRV/EntityOfX?$format=json&!deltatoken='D_NEW'")");
    }
    SECTION("the name of the page mark is percent-encoded") {
        CheckThreePageDelta("%24skiptoken", R"("__delta":"https://sap.example.com/X_SRV/EntityOfX?!deltatoken='D_NEW'")");
    }
}

// The token may move only after the last page. A read that breaks off on page 2 has to say so and to leave the old
// token, or the pages that never arrived are lost.
TEST_CASE("a delta that breaks off on its second page fails and keeps the old token",
          "[odp_delta_links][multipage][delta_pages]") {
    ODataTestServer server;
    const std::string entity_path = SERVICE + "/" + ENTITY_SET;
    server.ServeMetadataFixture(SERVICE + "/$metadata", "edm_sap_odp_bw_fact.xml");
    server.ServeMetadataFixture(entity_path + "/$metadata", "edm_sap_odp_bw_fact.xml");
    server.OnMatch(
        [entity_path](const RecordedRequest &request) {
            return request.path == entity_path && request.query.find("skiptoken=") != std::string::npos;
        },
        CannedResponse::Error(400, R"({"error":{"code":"X","message":{"value":"page is gone"}}})"));
    server.OnMatch(
        [entity_path](const RecordedRequest &request) {
            return request.path == entity_path && request.query.find("deltatoken") != std::string::npos;
        },
        CannedResponse::Json(R"({"d":{"results":[)" + Rows(0, 2) + R"(],"__next":")" + server.Url(entity_path) +
                             R"(?!deltatoken='D_OLD'&$format=json&$skiptoken=R_2"}})"));

    odp_test::TempDatabase database("odp_delta_breaks_off");
    auto &con = database.Conn();
    REQUIRE_FALSE(con.Query(ErplOdataLoadSql())->HasError());
    const std::string url = server.Url(SERVICE + "/" + ENTITY_SET);
    auto read = con.Query("SELECT COUNT(*) FROM odp_odata_read('" + url + "', import_delta_token => 'D_OLD')");
    CHECK(read->HasError());

    auto state = con.Query("SELECT delta_token FROM erpl_web.odp_subscriptions");
    REQUIRE_FALSE(state->HasError());
    REQUIRE(state->RowCount() == 1);
    CHECK(duckdb_compat::ResultValue(*state, 0, 0).ToString() == "D_OLD");
}
