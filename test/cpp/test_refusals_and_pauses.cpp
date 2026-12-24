#include "catch.hpp"

#include "office_test_site.hpp"

#include <atomic>
#include <chrono>
#include <thread>

// What happens to a query, and to the ones after it, when a site refuses the login or asks for a pause. The site is a server on the
// loopback interface; nothing here says how Microsoft behaves.

using namespace erpl_web::test_support;

namespace {

const char *const kUsers = "SELECT * FROM graph_users(secret := 'g')";
const auto kForUsers = [](const RecordedRequest &r) { return Contains(r.path, "/users"); };

} // namespace

TEST_CASE("a write goes on with a new token when the old one ends", "[refusals][tokens]") {
    Office office;
    auto old_ones = std::make_shared<std::atomic<int>>(0);
    office.server.OnMatch(
        [=](const RecordedRequest &r) {
            return r.path == kItems && (r.Header("Authorization") == "Bearer at-2" || (r.Header("Authorization") == "Bearer at-1" && ++*old_ones <= 2));
        },
        CannedResponse::Json(R"({"id":"1"})", 201));
    office.server.OnPath(kItems, CannedResponse::Json(R"({"error":{"code":"InvalidAuthenticationToken"}})", 401));
    CHECK(office.Run("COPY (SELECT 'r' || i AS \"Title\" FROM range(5) t(i)) TO 'h,1,2' (FORMAT graph_sharepoint_list, "
                     "list '11111111-2222-3333-4444-555555555555', site 'h,1,2', secret 'g')") == "ok");
    CHECK(office.server.RequestsFor(kItems).size() == 6); // five rows, one of them twice
    CHECK(office.Tokens() == 2);
}

TEST_CASE("a token that was refused does not stay", "[refusals][tokens]") {
    Office office;
    int status = 0;
    size_t in_the_first = 0;
    SECTION("because it counts no more") {
        status = 401;
        in_the_first = 2;
    }
    SECTION("because the user may not do that yet") { // a right that is granted now is only in the next token
        status = 403;
        in_the_first = 1;
    }
    office.server.OnMatchSequence(kForUsers, {CannedResponse::Error(status), CannedResponse::Error(status == 401 ? 401 : 200, R"({"value":[]})"),
                                              CannedResponse::Json(R"({"value":[]})")});
    CHECK(Contains(office.Run(kUsers), "HTTP " + std::to_string(status)));
    CHECK(office.Tokens() == in_the_first);
    CHECK(office.Run(kUsers) == "ok");
    CHECK(office.Tokens() == in_the_first + 1);
    CHECK(office.Run(kUsers) == "ok");
    CHECK(office.Tokens() == in_the_first + 1);
}

TEST_CASE("an attached catalog asks for a new token after a 403, too", "[refusals][tokens]") {
    Office office;
    office.server.OnPath(kWorkbook + "/tables", CannedResponse::Json(R"({"value":[{"name":"T"}]})"));
    office.server.OnPath(kWorkbook + "/tables/T/columns", CannedResponse::Json(R"({"value":[{"name":"Name","index":0}]})"));
    office.server.OnPathSequence(kWorkbook + "/tables/T/rows", {CannedResponse::Error(403), CannedResponse::Json(R"({"value":[{"index":0,"values":[["one"]]}]})")});
    REQUIRE(office.Run("ATTACH 'round5-test.xlsx' AS wb (TYPE excel_workbook, SECRET 'g')") == "ok");
    CHECK(Contains(office.Run("SELECT * FROM wb.T"), "HTTP 403"));
    CHECK(office.Run("SELECT * FROM wb.T") == "ok");
    CHECK(office.Tokens() == 2);
    CHECK(office.server.Requests().back().Header("Authorization") == "Bearer at-2");
}

TEST_CASE("CREATE OR REPLACE SECRET starts with a new token", "[refusals][tokens]") {
    Office office;
    office.server.OnMatch(kForUsers, CannedResponse::Json(R"({"value":[]})"));
    CHECK(office.Run(kUsers) == "ok");
    CHECK(office.Run(kUsers) == "ok");
    CHECK(office.Tokens() == 1);
    office.CreateSecret();
    CHECK(office.Run(kUsers) == "ok");
    CHECK(office.Tokens() == 2);
}

TEST_CASE("a failure without Retry-After concerns one request only", "[refusals][throttle]") {
    Office office;
    const auto status = GENERATE(503, 504, 502, 408);
    office.server.OnPath("/bad", CannedResponse::Error(status));
    office.server.OnPath("/good", CannedResponse::Json("{}"));
    const auto read = [&](const std::string &path) { return "SELECT status FROM http_get('" + office.server.Url(path) + "')"; };
    const auto text = office.Run(read("/bad"));
    CHECK((status == 502 ? text == "ok" : Contains(text, "Request returned HTTP " + std::to_string(status))));
    CHECK(office.server.RequestsFor("/bad").size() == 3);
    office.Run(read("/bad"));
    CHECK(office.took < 1500);
    CHECK(office.Run(read("/good")) == "ok");
    CHECK(office.took < 400);
}

TEST_CASE("a write is not repeated after 408", "[refusals]") {
    Office office;
    office.server.OnPath("/bad", CannedResponse::Error(408));
    CHECK(Contains(office.Run("SELECT status FROM http_post('" + office.server.Url("/bad") + "', '{}', 'application/json')"), "HTTP 408"));
    CHECK(office.server.RequestsFor("/bad").size() == 1);
}

TEST_CASE("a pause of the site is not waited for beyond the time-out of the user", "[refusals][throttle]") {
    Office office;
    office.server.OnPath("/busy", CannedResponse::Error(GENERATE(429, 503)).WithHeader("Retry-After", "20"));
    office.server.OnPath("/other", CannedResponse::Json("{}"));
    const auto read = [&](const std::string &path) {
        return "SELECT status FROM http_get('" + office.server.Url(path) + "', timeout := 1000)";
    };
    CHECK(Contains(office.Run(read("/busy")), "Request returned HTTP "));
    CHECK(office.took < 900);
    const auto text = office.Run(read("/other"));
    CHECK(Contains(text, "127.0.0.1 asked for a pause of "));
    CHECK(Contains(text, ", which is longer than the 1 s allowed"));
    CHECK(office.took < 900);
    CHECK(office.server.RequestsFor("/other").empty());
}

TEST_CASE("Ctrl-C during a pause still closes the workbook session at once", "[refusals][throttle][cancel]") {
    Office office;
    office.server.OnPath(kWorkbook + "/createSession", CannedResponse::Json(R"({"id":"session-1"})"));
    office.server.OnPath(kWorkbook + "/tables/T/rows/add", CannedResponse::Error(429).WithHeader("Retry-After", "20"));
    office.server.OnPath(kWorkbook + "/closeSession", CannedResponse::Json(R"({})"));
    std::string error;
    std::thread query([&] { error = office.Run("COPY (SELECT 'x' AS Name) TO 'round5-test.xlsx' (FORMAT graph_excel_table, table 'T', secret 'g')"); });
    CHECK(office.server.WaitForRequests(1, kWorkbook + "/tables/T/rows/add"));
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    office.Con().Interrupt();
    query.join();
    INFO(error);
    CHECK(office.took < 5000);
    CHECK(office.server.RequestsFor(kWorkbook + "/closeSession").size() == 1);
}
