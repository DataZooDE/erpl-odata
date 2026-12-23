#include "catch.hpp"

#include "duckdb_compat.hpp"
#include "graph_client.hpp"
#include "http_send.hpp"
#include "odata_test_server.hpp"
#include "test_database.hpp"
#include "test_extension_load_sql.hpp"

#include <atomic>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>
#include <thread>

// SET enable_external_access = false: nothing of this extension sends a request. And the check must see the setting of the database
// that asks, on whichever thread.

using erpl_odata::QueryScope;
using erpl_web::GraphClient;
using erpl_web::test_support::CannedResponse;
using erpl_web::test_support::ODataTestServer;
using erpl_web::test_support::TestDatabase;

namespace {

const std::string REFUSED = "cannot be reached: enable_external_access is false in this session";

// As in a shipped build: a request outside of a QueryScope is an error.
struct Shipped {
    Shipped() { QueryScope::AllowRequestsWithoutQueryForTest(false); }
    ~Shipped() { QueryScope::AllowRequestsWithoutQueryForTest(true); }
};

struct GraphAt {
    explicit GraphAt(const std::string &url) { GraphClient::SetLoopbackBaseUrlForTest(url); }
    ~GraphAt() { GraphClient::SetLoopbackBaseUrlForTest(""); }
};

std::string ErrorOf(duckdb::Connection &con, const std::string &sql) {
    try {
        auto result = con.Query(sql);
        for (duckdb::QueryResult *one = result.get(); one; one = one->next.get()) { // one per statement
            if (one->HasError()) {
                return one->GetError();
            }
        }
        return "";
    } catch (const std::exception &e) {
        return e.what();
    }
}

struct Files {
    explicit Files(const ODataTestServer &server)
        : directory(std::filesystem::temp_directory_path() / ("erpl_access_" + std::to_string(server.Port()))) {
        std::filesystem::create_directories(directory / "secrets");
        std::ofstream(directory / "share.json")
            << R"({"shareCredentialsVersion":1,"endpoint":")" << server.Url("/share") << R"(","bearerToken":"invented"})";
        std::ofstream(directory / "datasphere.conf")
            << "tenant_name=invented\ndata_center=invalid\nclient_id=c\nclient_secret=s\naccess_token=t\nexpires_at=4102444800\n";
    }
    ~Files() {
        std::error_code ignored;
        std::filesystem::remove_all(directory, ignored);
    }
    std::string Path(const std::string &name) const { return (directory / name).generic_string(); }
    const std::filesystem::path directory;
};

void Prepare(duckdb::Connection &con, const Files &files, const ODataTestServer &server) {
    const std::string entra = "TENANT_ID 'invented', CLIENT_ID 'c', CLIENT_SECRET 's', ACCESS_TOKEN 't', EXPIRES_AT '4102444800'";
    for (const std::string &sql : std::vector<std::string> {"SET secret_directory = '" + files.Path("secrets") + "'", ErplOdataLoadSql(),
                            "CREATE SECRET graph (TYPE microsoft_graph, PROVIDER config, " + entra + ")",
                            "CREATE SECRET bc (TYPE business_central, PROVIDER config, ENVIRONMENT '" + server.BaseUrl() + "', " + entra + ")",
                            "CREATE SECRET crm (TYPE dataverse, PROVIDER config, ENVIRONMENT_URL '" + server.BaseUrl() + "', " + entra + ")",
                            "CREATE SECRET sac (TYPE sac, PROVIDER access_token, ACCESS_TOKEN 't', TENANT_NAME 'invented', REGION 'invalid')",
                            "CREATE SECRET ds_new (TYPE datasphere, PROVIDER oauth2, TENANT_NAME 'invented', DATA_CENTER 'invalid', "
                            "CLIENT_ID 'c', CLIENT_SECRET 's', GRANT_TYPE 'client_credentials')",
                            "CREATE SECRET ds (TYPE datasphere, PROVIDER config, CONFIG_FILE '" + files.Path("datasphere.conf") + "')"}) {
        REQUIRE(ErrorOf(con, sql) == "");
    }
}

} // namespace

TEST_CASE("without external access no function sends a request", "[external_access]") {
    ODataTestServer server;
    const GraphAt graph(server.Url("/v1.0"));
    const Files files(server);
    const Shipped shipped;
    TestDatabase database;
    auto &con = database.Con();
    std::set<std::string> before;
    const auto functions = [&] {
        std::set<std::string> names;
        auto rows = con.Query("SELECT DISTINCT function_name FROM duckdb_functions()");
        REQUIRE_FALSE(rows->HasError());
        while (auto chunk = rows->Fetch()) {
            for (duckdb::idx_t i = 0; i < chunk->size(); i++) {
                names.insert(chunk->GetValue(0, i).ToString());
            }
        }
        return names;
    };
    REQUIRE(ErrorOf(con, "SET secret_directory = '" + files.Path("secrets") + "'") == "");
    before = functions();
    Prepare(con, files, server);
    const auto after = functions();
    for (const std::string &sql : std::vector<std::string> {
             "ATTACH '" + files.Path("state.db") + "' AS state", "USE state", // for odp_odata_read
                            "SET allowed_directories = ['" + files.Path("") + "']", "SET enable_external_access = false"}) {
        REQUIRE(ErrorOf(con, sql) == "");
    }

    const auto url = "'" + server.Url("/svc/Things") + "'";
    const auto service = "'" + server.Url("/svc/") + "'";
    const auto share = "'" + files.Path("share.json") + "'";
    // Name, and the statement if it is not SELECT * FROM name(arguments).
    const std::vector<std::pair<std::string, std::string>> calls = {
        {"bc_describe", "'E', secret := 'bc', company := 'c'"},
        {"bc_read", "'E', secret := 'bc', company := 'c'"},
        {"bc_show_companies", "secret := 'bc'"},
        {"bc_show_entities", "secret := 'bc'"},
        {"crm_describe", "'e', secret := 'crm'"},
        {"crm_read", "'e', secret := 'crm'"},
        {"crm_show_entities", "secret := 'crm'"},
        {"datasphere_describe_asset", "'S', 'A', secret := 'ds'"},
        {"datasphere_describe_space", "'S', secret := 'ds_new'"}, // asks for a token only
        {"datasphere_read_analytical", "'S', 'A', secret := 'ds'"},
        {"datasphere_read_relational", "'S', 'A', secret := 'ds'"},
        {"datasphere_show_assets", "'S', secret := 'ds'"},
        {"datasphere_show_assets", "secret := 'ds'"},
        {"datasphere_show_spaces", "secret := 'ds'"},
        {"delta_share_scan", share + ", 'a', 'b', 'c'"},
        {"delta_share_show_schemas", share + ", 'a'"},
        {"delta_share_show_shares", share},
        {"delta_share_show_tables", share + ", 'a', 'b'"},
        {"graph_calendar_events", "secret := 'graph'"},
        {"graph_calendars", "secret := 'graph'"},
        {"graph_channel_messages", "'t', 'c', secret := 'graph'"},
        {"graph_contacts", "secret := 'graph'"},
        {"graph_describe_list", "'s', 'l', secret := 'graph'"},
        {"graph_devices", "secret := 'graph'"},
        {"graph_excel_add_rows", "'a.xlsx', 'T', data := '[[1]]', secret := 'graph'"},
        {"graph_excel_delete_rows", "'a.xlsx', 'T', 0, 'x', secret := 'graph'"},
        {"graph_excel_delete_rows", "'a.xlsx', 'T', 'C', 'x', secret := 'graph'"},
        {"graph_excel_range", "'a.xlsx', 'S', secret := 'graph'"},
        {"graph_excel_read", "'a.xlsx', 'T', secret := 'graph'"},
        {"graph_excel_tables", "'a.xlsx', secret := 'graph'"},
        {"graph_excel_worksheets", "'a.xlsx', secret := 'graph'"},
        {"graph_groups", "secret := 'graph'"},
        {"graph_my_teams", "secret := 'graph'"},
        {"graph_outlook_emails", "secret := 'graph'"},
        {"graph_outlook_mail_folders", "secret := 'graph'"},
        {"graph_planner_buckets", "'p', secret := 'graph'"},
        {"graph_planner_create_task", "'p', 't', secret := 'graph'"},
        {"graph_planner_plans", "'g', secret := 'graph'"},
        {"graph_planner_tasks", "'p', secret := 'graph'"},
        {"graph_sharepoint_create_item", "'s', 'l', '{\"Title\":\"x\"}', secret := 'graph'"},
        {"graph_sharepoint_list_read", "'s', 'l', secret := 'graph'"},
        {"graph_show_drives", "'s', secret := 'graph'"},
        {"graph_show_files", "secret := 'graph'"},
        {"graph_show_lists", "'s', secret := 'graph'"},
        {"graph_show_sites", "secret := 'graph'"},
        {"graph_signin_logs", "secret := 'graph'"},
        {"graph_teams_channels", "'t', secret := 'graph'"},
        {"graph_teams_members", "'t', secret := 'graph'"},
        {"graph_users", "secret := 'graph'"},
        {"http_delete", url + ", '{}'"},
        {"http_get", url},
        {"http_head", url},
        {"http_patch", url + ", '{}'"},
        {"http_post", url + ", '{}'"},
        {"http_put", url + ", '{}'"},
        {"odata_attach", service},
        {"odata_describe", service},
        {"odata_read", url},
        {"odata_sap_show", "'" + server.BaseUrl() + "'"},
        {"odp_odata_read", "'" + server.Url("/sap/opu/odata/sap/X_SRV/FactsOfX") + "'"},
        {"odp_odata_show", "'" + server.BaseUrl() + "'"},
        {"sac_read_analytical", "'m', secret := 'sac'"},
        {"sac_read_planning_data", "'m', secret := 'sac'"},
        {"sac_read_story_data", "'s', secret := 'sac'"},
    };
    // Scalar functions, and what sends nothing.
    std::set<std::string> covered = {"graph_sharepoint_delete_item", "graph_sharepoint_update_item", "erpl_trace_directory",
                                     "erpl_trace_enable",            "erpl_trace_level",             "erpl_trace_status",
                                     "odp_odata_list_subscriptions", "odp_odata_remove_subscription",
                                     // not implemented:
                                     "sac_describe_model", "sac_describe_story", "sac_show_models", "sac_show_stories"};
    std::vector<std::string> statements = {
        "SELECT graph_sharepoint_delete_item('s', 'l', '1', 'graph')",
        "SELECT graph_sharepoint_update_item('s', 'l', '1', '{\"Title\":\"x\"}', 'graph')",
        "ATTACH " + service + " AS a1 (TYPE odata); SELECT * FROM a1.Things",
        "ATTACH 'a.xlsx' AS a2 (TYPE excel_workbook, SECRET 'graph'); SELECT * FROM a2.Things",
        "ATTACH 'Finance' AS a3 (TYPE sharepoint_lists, SECRET 'graph')",
        "ATTACH 'bc' AS a4 (TYPE business_central, COMPANY 'Invented')",
        "COPY (SELECT 'x' AS Name) TO '" + files.Path("a.xlsx") + "' (FORMAT graph_excel_table, table 'T', secret 'graph')",
        "COPY (SELECT 'x' AS Title) TO '" + files.Path("s") + "' (FORMAT graph_sharepoint_list, list 'l', secret 'graph')",
        "CREATE SECRET login (TYPE microsoft_graph, PROVIDER authorization_code, TENANT_ID 'invented', CLIENT_ID 'c')",
    };
    for (const auto &call : calls) {
        covered.insert(call.first);
        statements.push_back("SELECT * FROM " + call.first + "(" + call.second + ")");
    }
    for (const auto &name : after) {
        if (before.count(name) == 0) {
            INFO("not covered by this test: " << name);
            CHECK(covered.count(name) == 1);
        }
    }
    for (const auto &sql : statements) {
        const auto error = ErrorOf(con, sql);
        INFO(sql << "\n" << error);
        // DuckDB 1.5 wants httpfs for a path that starts with http, before this extension is asked.
        const bool refused_by_duckdb = sql.find("ATTACH 'http") == 0 && error.find("requires extension 'httpfs'") != std::string::npos;
        CHECK((refused_by_duckdb || error.find(REFUSED) != std::string::npos));
    }
    CHECK(server.RequestCount() == 0);
}

TEST_CASE("each database keeps its own external access", "[external_access][threads]") {
    ODataTestServer server;
    server.ServeMetadataFixture("/svc/$metadata", "edm_trippin.xml");
    const auto context = server.Url("/svc/$metadata") + "#Airlines";
    server.OnMatch([](const erpl_web::test_support::RecordedRequest &r) { return r.path == "/svc/Airlines" && !r.HasQueryParam("$skiptoken"); },
                   CannedResponse::Json(R"({"@odata.context":")" + context + R"(","value":[{"AirlineCode":"AA","Name":"A"}],"@odata.nextLink":")" +
                                        server.Url("/svc/Airlines?$format=json&$skiptoken=2") + R"("})"));
    server.OnPath("/svc/Airlines", CannedResponse::Json(R"({"@odata.context":")" + context + R"(","value":[{"AirlineCode":"FM","Name":"B"}]})"));
    const Shipped shipped;
    TestDatabase open, locked;
    REQUIRE(ErrorOf(open.Con(), ErplOdataLoadSql()) == "");
    REQUIRE(ErrorOf(locked.Con(), ErplOdataLoadSql()) == "");
    REQUIRE(ErrorOf(locked.Con(), "FROM duckdb_secrets()") == ""); // DuckDB itself reads the stored ones only now
    REQUIRE(ErrorOf(locked.Con(), "SET enable_external_access = false") == "");

    // Two scans in one statement, so that they also nest and run on worker threads.
    const auto read = "odata_read('" + server.Url("/svc/Airlines") + "')";
    const auto sql = "SELECT CASE WHEN count(*) <> 4 THEN error('wrong') END FROM " + read + " a, " + read + " b";
    std::atomic<int> wrong {0};
    std::mutex lock;
    std::string first;
    const auto run = [&](TestDatabase &database, bool allowed) {
        duckdb::Connection con(*database.Con().context->db);
        for (int i = 0; i < 15; i++) {
            const auto error = ErrorOf(con, sql);
            if (allowed ? !error.empty() : error.find(REFUSED) == std::string::npos) {
                std::lock_guard<std::mutex> guard(lock);
                first = wrong++ == 0 ? error : first;
            }
        }
    };
    std::vector<std::thread> threads;
    for (int i = 0; i < 2; i++) {
        threads.emplace_back(run, std::ref(open), true);
        threads.emplace_back(run, std::ref(locked), false);
    }
    for (auto &thread : threads) {
        thread.join();
    }
    INFO(first);
    CHECK(wrong == 0);
    CHECK(QueryScope::Current() == nullptr);
}

TEST_CASE("a query scope gives back the outer one", "[external_access]") {
    TestDatabase one, two;
    auto &outer = *one.Con().context, &inner = *two.Con().context;
    CHECK(QueryScope::Current() == nullptr);
    {
        QueryScope first(outer);
        CHECK_THROWS([&] {
            QueryScope second(inner);
            CHECK(QueryScope::Current() == &inner);
            throw std::runtime_error("stop");
        }());
        CHECK(QueryScope::Current() == &outer);
        std::thread([] { CHECK(QueryScope::Current() == nullptr); }).join();
    }
    CHECK(QueryScope::Current() == nullptr);
}
