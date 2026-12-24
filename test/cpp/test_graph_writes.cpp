#include "catch.hpp"

#include "office_test_site.hpp"

#include <algorithm>
#include <cstdio>
#include <thread>
#ifdef __linux__
#include <unistd.h>
#endif

// Writing to an attached SharePoint list and an attached workbook, against a server on the loopback interface.

using namespace erpl_web::test_support;

namespace {

const std::string kSite = "/v1.0/sites/h,1,2";
const std::string kItemsWithFields = R"({"value":[{"id":"7","fields":{"Title":"one","Amount":1}},{"id":"8","fields":{"Title":"two","Amount":2}}]})";

void ServeList(Office &office, int delay = 0) {
    office.server.OnPath(kSite, CannedResponse::Json(R"({"id":"h,1,2"})"));
    office.server.OnPath(kSite + "/lists", CannedResponse::Json(R"({"value":[{"id":"11111111-2222-3333-4444-555555555555","displayName":"Orders"}]})").DelayedBy(delay));
    office.server.OnMatch([](const RecordedRequest &r) { return Contains(r.path, "/columns") && Contains(r.path, "/lists/"); },
                          CannedResponse::Json(R"({"value":[{"name":"Title","text":{}},{"name":"Amount","number":{}}]})"));
}

void ServeItems(Office &office) {
    office.server.OnMatch([](const RecordedRequest &r) { return r.method == "GET" && r.path == kItems; }, CannedResponse::Json(kItemsWithFields));
}

void ServeWorkbook(Office &office, int delay = 0) {
    office.server.OnPath(kWorkbook + "/tables", CannedResponse::Json(R"({"value":[{"name":"T"}]})").DelayedBy(delay));
    office.server.OnPath(kWorkbook + "/tables/T/columns", CannedResponse::Json(R"({"value":[{"name":"Name","index":0}]})"));
    office.server.OnPath(kWorkbook + "/createSession", CannedResponse::Json(R"({"id":"session-1"})"));
    office.server.OnPath(kWorkbook + "/closeSession", CannedResponse::Json("{}"));
}

const char *const kAttachList = "ATTACH 'h,1,2' AS sp (TYPE sharepoint_lists, SECRET 'g')";
const char *const kAttachWorkbook = "ATTACH 'round5-test.xlsx' AS wb (TYPE excel_workbook, SECRET 'g')";

std::vector<RecordedRequest> Sent(Office &office, const std::string &method) {
    auto all = office.server.Requests();
    all.erase(std::remove_if(all.begin(), all.end(), [&](const RecordedRequest &r) { return r.method != method; }), all.end());
    return all;
}

#ifdef __linux__
// What is written to the standard error output, which nobody sees until this ends.
class StandardError {
public:
    StandardError() : file(std::tmpfile()), before(dup(2)) { dup2(fileno(file), 2); }
    ~StandardError() { Text(); }

    std::string Text() {
        if (before >= 0) {
            std::fflush(stderr);
            dup2(before, 2);
            close(before);
            before = -1;
            std::rewind(file);
            for (int c; (c = std::fgetc(file)) != EOF;) {
                text += static_cast<char>(c);
            }
            std::fclose(file);
        }
        return text;
    }

private:
    std::FILE *file;
    int before;
    std::string text;
};
#endif

} // namespace

TEST_CASE("UPDATE changes the fields of a SharePoint list", "[graph][writes]") {
    Office office;
    ServeList(office);
    ServeItems(office);
    office.server.OnMatch([](const RecordedRequest &r) { return r.method == "PATCH"; }, CannedResponse::Json("{}"));
    REQUIRE(office.Run(kAttachList) == "ok");
    SECTION("one row") {
        CHECK(office.Run("UPDATE sp.Orders SET Amount = Amount + 40, \"Title\" = 'new' WHERE \"Title\" = 'two'") == "ok");
        const auto sent = Sent(office, "PATCH");
        REQUIRE(sent.size() == 1);
        CHECK(Contains(sent[0].path, "/items/8"));
        CHECK(Contains(sent[0].body, R"("Title":"new")"));
        CHECK(Contains(sent[0].body, R"("Amount":42)"));
    }
    SECTION("every row, a field emptied") {
        auto result = office.Con().Query("UPDATE sp.Orders SET \"Title\" = NULL, Amount = DEFAULT");
        INFO((result->HasError() ? result->GetError() : std::string()));
        REQUIRE_FALSE(result->HasError());
        CHECK(result->Fetch()->GetValue(0, 0).ToString() == "2");
        const auto sent = Sent(office, "PATCH");
        REQUIRE(sent.size() == 2);
        CHECK(Contains(sent[0].path, "/items/7"));
        CHECK(sent[1].body == R"({"Title":null,"Amount":null})");
    }
    SECTION("but not the id, which belongs to SharePoint") {
        CHECK(Contains(office.Run("UPDATE sp.Orders SET id = '9'"), "The id of an item in a SharePoint list cannot be changed"));
        CHECK(Sent(office, "PATCH").empty());
    }
    CHECK(office.Run("SELECT 42") == "ok"); // the database still works
}

TEST_CASE("RETURNING is refused where nothing can be returned", "[graph][writes]") {
    Office office;
    ServeList(office);
    ServeItems(office);
    ServeWorkbook(office);
    REQUIRE(office.Run(kAttachList) == "ok");
    REQUIRE(office.Run(kAttachWorkbook) == "ok");
    const auto sql = GENERATE("INSERT INTO sp.Orders (\"Title\") VALUES ('x') RETURNING *", "UPDATE sp.Orders SET Amount = 1 RETURNING \"Title\"",
                              "DELETE FROM sp.Orders RETURNING id", "INSERT INTO wb.T VALUES ('x') RETURNING \"Name\"");
    const auto text = office.Run(sql);
    INFO(text);
    CHECK(Contains(text, "Not implemented Error: RETURNING is not supported for "));
    CHECK(Sent(office, "PATCH").empty());
    CHECK(Sent(office, "DELETE").empty());
    CHECK(office.server.RequestsFor(kWorkbook + "/createSession").empty());
}

TEST_CASE("a write that fails says how many rows it has written", "[graph][writes]") {
    Office office;
    ServeList(office);
    ServeItems(office);
    ServeWorkbook(office);
    REQUIRE(office.Run(kAttachList) == "ok");
    REQUIRE(office.Run(kAttachWorkbook) == "ok");
    const std::string copy = "COPY (SELECT 'r' || i AS \"Title\" FROM range(5) t(i)) TO 'h,1,2' (FORMAT graph_sharepoint_list, "
                             "list '11111111-2222-3333-4444-555555555555', site 'h,1,2', secret 'g')";
    const std::string insert = "INSERT INTO sp.Orders (\"Title\") SELECT 'r' || i FROM range(5) t(i)";
    const auto created = CannedResponse::Json(R"({"id":"1"})", 201);
    const auto write = GENERATE(true, false) ? copy : insert;
    SECTION("the service refuses the third") {
        office.server.OnPathSequence(kItems, {created, created, CannedResponse::Error(400, R"({"error":{"code":"invalidRequest"}})")});
        const auto text = office.Run(write);
        INFO(text);
        CHECK(Contains(text, "HTTP 400"));
        CHECK(Contains(text, "\n2 rows were written before that and stay written."));
        CHECK_FALSE(Contains(text, "may"));
    }
    SECTION("the connection breaks at the third") {
        office.server.OnPathSequence(kItems, {created, created, CannedResponse::Json(R"({"id":"1"})", 201).TruncatedAfter(3)});
        const auto text = office.Run(write);
        INFO(text);
        CHECK(Contains(text, "Failed to read connection error"));
        CHECK(Contains(text, "\n2 rows were written before that and stay written. The next one may have been written, too."));
    }
    SECTION("Ctrl-C at the third") {
        auto slow = created;
        office.server.OnPathSequence(kItems, {created, created, slow.DelayedBy(1500)});
        std::string text;
#ifdef __linux__
        StandardError told;
#endif
        std::thread query([&] { text = office.Run(write); });
        CHECK(office.server.WaitForRequests(3, kItems));
        office.Con().Interrupt();
        query.join();
        INFO(text);
        CHECK(Contains(text, "INTERRUPT Error: Interrupted!"));
#ifdef __linux__ // DuckDB has its own error for this, so the user reads it beside that. The third was under way and has got its answer.
        CHECK(told.Text() == "The statement ended early. 3 rows were written before that and stay written.\n");
#endif
    }
}

TEST_CASE("a write of many rows at once that fails says what is known", "[graph][writes]") {
    Office office;
    ServeWorkbook(office);
    REQUIRE(office.Run(kAttachWorkbook) == "ok");
    const auto broken = CannedResponse::Json("{}", 201).TruncatedAfter(1);
    SECTION("COPY sends all of them in one request") {
        office.server.OnPath(kWorkbook + "/tables/T/rows/add", broken);
        const auto text = office.Run("COPY (SELECT 'x' AS Name FROM range(3)) TO 'round5-test.xlsx' (FORMAT graph_excel_table, table 'T', secret 'g')");
        INFO(text);
        CHECK(Contains(text, "\nNo rows were written before that. The next 3 may have been written, too."));
    }
    SECTION("INSERT sends as many as DuckDB hands over") {
        office.server.OnPathSequence(kWorkbook + "/tables/T/rows/add", {CannedResponse::Json("{}", 201), broken});
        const auto text = office.Run("INSERT INTO wb.T SELECT 'x' FROM range(3000)");
        INFO(text);
        CHECK(Contains(text, "\n2048 rows were written before that and stay written. The next 952 may have been written, too."));
    }
}

#ifdef __linux__
TEST_CASE("a source that fails later does not hide what is written", "[graph][writes]") {
    Office office;
    ServeWorkbook(office);
    REQUIRE(office.Run(kAttachWorkbook) == "ok");
    office.server.OnPath(kWorkbook + "/tables/T/rows/add", CannedResponse::Json("{}", 201));
    StandardError told;
    CHECK(Contains(office.Run("INSERT INTO wb.T SELECT if(i = 2500, error('bad row'), 'r') FROM range(3000) t(i)"), "bad row"));
    CHECK(told.Text() == "The statement ended early. 2048 rows were written before that and stay written.\n");
}
#endif

TEST_CASE("a DELETE that fails says how many items are gone", "[graph][writes]") {
    Office office;
    ServeList(office);
    ServeItems(office);
    REQUIRE(office.Run(kAttachList) == "ok");
    office.server.OnMatchSequence([](const RecordedRequest &r) { return r.method == "DELETE"; }, {CannedResponse::Error(204), CannedResponse::Error(403)});
    const auto text = office.Run("DELETE FROM sp.Orders");
    INFO(text);
    CHECK(Contains(text, "\n1 row was deleted before that and stays deleted."));
}

TEST_CASE("a query that waits for another one's catalog ends with Ctrl-C", "[graph][writes][cancel][threads]") {
    Office office;
    std::string attach = kAttachList, read = "SELECT * FROM sp.Orders";
    SECTION("SharePoint") {
        ServeList(office, 2500);
        ServeItems(office);
    }
    SECTION("Excel") {
        ServeWorkbook(office, 2500);
        attach = kAttachWorkbook;
        read = "SELECT * FROM wb.T";
        office.server.OnPath(kWorkbook + "/tables/T/rows", CannedResponse::Json(R"({"value":[]})"));
    }
    REQUIRE(office.Run(attach) == "ok");
    office.server.ClearRequests();
    std::string first, second;
    std::thread loads([&] { first = office.Run(read); });
    CHECK(office.server.WaitForRequests());
    duckdb::Connection other(*office.Con().context->db);
    std::thread waits([&] {
        auto result = other.Query(read);
        second = result->HasError() ? result->GetError() : "ok";
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    const auto pressed = std::chrono::steady_clock::now();
    other.Interrupt();
    waits.join();
    CHECK(std::chrono::steady_clock::now() - pressed < std::chrono::milliseconds(700));
    CHECK(Contains(second, "Interrupted"));
    loads.join();
    CHECK(first == "ok");
}
