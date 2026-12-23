#include "catch.hpp"

#include "graph_client.hpp"
#include "odata_test_server.hpp"
#include "test_database.hpp"
#include "test_extension_load_sql.hpp"

using namespace erpl_web;
using namespace erpl_web::test_support;

// DuckDB plans an index as if every scan were its own: it writes into the scan's bind data. A catalog that does not stop it before
// has its memory overwritten.
TEST_CASE("an index or a key on an attached table is refused", "[catalog_index_ddl][graph]") {
    ODataTestServer server;
    struct Loopback {
        explicit Loopback(const std::string &url) { GraphClient::SetLoopbackBaseUrlForTest(url); }
        ~Loopback() { GraphClient::SetLoopbackBaseUrlForTest(""); }
    } graph(server.Url("/v1.0"));
    TestDatabase database;
    auto &con = database.Con();
    REQUIRE_FALSE(con.Query(ErplOdataLoadSql())->HasError());

    const std::string token = "TENANT_ID 't', CLIENT_ID 'c', CLIENT_SECRET 'hidden-1', ACCESS_TOKEN 'at', EXPIRES_AT '4102444800'";
    std::string attach, table, column, catalog;
    SECTION("OData") {
        server.ServeMetadata("/svc/$metadata", ReadFixture("edm_business_central_min.xml"));
        server.OnPath("/svc", CannedResponse::Json(R"({"@odata.context":")" + server.Url("/svc/$metadata") +
                                                   R"(","value":[{"name":"customers","kind":"EntitySet","url":"customers"}]})"));
        attach = "ATTACH '" + server.Url("/svc") + "' AS a (TYPE odata)";
        table = "a.customers";
        column = "id";
        catalog = "OData";
    }
    SECTION("Business Central") {
        server.OnMatch([](const RecordedRequest &r) { return r.path.find("$metadata") != std::string::npos; },
                       CannedResponse::Xml(ReadFixture("edm_business_central_min.xml")));
        attach = "ATTACH 'bc' AS a (TYPE business_central, COMPANY '11111111-2222-3333-4444-555555555555')";
        table = "a.customers";
        column = "id";
        catalog = "Business Central";
    }
    SECTION("Excel") {
        const std::string tables = "/v1.0/me/drive/root:/book.xlsx:/workbook/tables";
        server.OnPath(tables, CannedResponse::Json(R"({"value":[{"name":"Sales"}]})"));
        server.OnPath(tables + "/Sales/columns", CannedResponse::Json(R"({"value":[{"name":"Name","index":0}]})"));
        attach = "ATTACH 'book.xlsx' AS a (TYPE excel_workbook, SECRET 'graph')";
        table = "a.Sales";
        column = "Name";
        catalog = "Excel workbook";
    }
    SECTION("SharePoint") {
        const std::string lists = "/v1.0/sites/site-1/lists";
        server.OnPath(lists, CannedResponse::Json(R"({"value":[{"id":"list-1","displayName":"Tasks"}]})"));
        server.OnPath(lists + "/list-1/columns", CannedResponse::Json(R"({"value":[{"name":"Title","text":{}}]})"));
        server.OnMatch([](const RecordedRequest &r) { return r.path == "/v1.0/sites"; },
                       CannedResponse::Json(R"({"value":[{"id":"site-1","name":"Team","displayName":"Team"}]})"));
        server.OnMatch([](const RecordedRequest &r) { return r.path == "/v1.0/sites/site-1" || r.path == "/v1.0/sites/Team"; },
                       CannedResponse::Json(R"({"id":"site-1","name":"Team","displayName":"Team"})"));
        attach = "ATTACH 'Team' AS a (TYPE sharepoint_lists, SECRET 'graph')";
        table = "a.Tasks";
        column = "Title";
        catalog = "SharePoint";
    }
    for (const std::string &sql : std::vector<std::string> {
             "CREATE SECRET graph (TYPE microsoft_graph, PROVIDER config, " + token + ")",
             "CREATE SECRET bc (TYPE business_central, PROVIDER config, ENVIRONMENT '" + server.BaseUrl() + "', " + token + ")", attach}) {
        auto result = con.Query(sql);
        INFO(sql << ": " << (result->HasError() ? result->GetError() : std::string()));
        REQUIRE_FALSE(result->HasError());
    }
    const auto error = [&](const std::string &sql) {
        auto result = con.Query(sql);
        return result->HasError() ? result->GetError() : std::string("no error");
    };
    const auto index = error("CREATE INDEX i ON " + table + " (" + column + ")");
    INFO(index); // DuckDB itself refuses if the scan does not name its table
    CHECK((index == "Binder Error: can only create an index on a base table" ||
           index == "Not implemented Error: CREATE INDEX is not supported on " + catalog + " catalogs"));
    const auto message = "Not implemented Error: ALTER TABLE ... ADD PRIMARY KEY or UNIQUE is not supported on " + catalog + " catalogs";
    CHECK(error("ALTER TABLE " + table + " ADD PRIMARY KEY (" + column + ")") == message);
    const auto unique = error("ALTER TABLE " + table + " ADD UNIQUE (" + column + ")");
    INFO(unique); // DuckDB 1.5 does not know this statement
    CHECK((unique == message || unique == "Not implemented Error: No support for that ALTER TABLE option yet!"));
}
