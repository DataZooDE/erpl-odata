#include "catch.hpp"

#include "charset_converter.hpp"
#include "duckdb.hpp"
#include "duckdb_compat.hpp"
#include "duckdb_compat/filter.hpp"
#include "duckdb/common/types/time.hpp"
#include "odata_client.hpp"
#include "odata_predicate_pushdown_helper.hpp"
#include "odata_test_server.hpp"
#include "odata_url_helpers.hpp"
#include "test_database.hpp"
#include "test_extension_load_sql.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include <zlib.h>

#include <atomic>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

using duckdb::Value;
using erpl_web::ODataClientFactory;
using erpl_web::ODataEntitySetClient;
using erpl_web::ODataPredicatePushdownHelper;
using erpl_web::ODataUrlCodec;
using erpl_web::ODataVersion;
using erpl_web::test_support::CannedResponse;
using erpl_web::test_support::MakeV2Page;
using erpl_web::test_support::MakeV4Page;
using erpl_web::test_support::ODataTestServer;
using erpl_web::test_support::RecordedRequest;
using erpl_web::test_support::TestDatabase;

namespace {

const char *const V4_METADATA = R"(<?xml version="1.0" encoding="utf-8"?>
<edmx:Edmx Version="4.0" xmlns:edmx="http://docs.oasis-open.org/odata/ns/edmx">
<edmx:DataServices><Schema Namespace="Test" xmlns="http://docs.oasis-open.org/odata/ns/edm">
<EntityType Name="Item">
  <Key><PropertyRef Name="Id"/></Key>
  <Property Name="Id" Type="Edm.Int32" Nullable="false"/>
  <Property Name="Name" Type="Edm.String"/>
  <Property Name="Amount" Type="Edm.Double"/>
  <Property Name="Active" Type="Edm.Boolean"/>
  <Property Name="BigId" Type="Edm.Int64"/>
</EntityType>
<EntityContainer Name="Container">
  <EntitySet Name="Items" EntityType="Test.Item"/>
</EntityContainer>
</Schema></edmx:DataServices></edmx:Edmx>)";

const char *const V2_METADATA = R"(<?xml version="1.0" encoding="utf-8"?>
<edmx:Edmx Version="1.0" xmlns:edmx="http://schemas.microsoft.com/ado/2007/06/edmx"
           xmlns:m="http://schemas.microsoft.com/ado/2007/08/dataservices/metadata">
<edmx:DataServices m:DataServiceVersion="2.0">
<Schema Namespace="Test" xmlns="http://schemas.microsoft.com/ado/2008/09/edm">
<EntityType Name="Item">
  <Key><PropertyRef Name="Id"/></Key>
  <Property Name="Id" Type="Edm.Int32" Nullable="false"/>
  <Property Name="Name" Type="Edm.String"/>
  <Property Name="Amount" Type="Edm.Double"/>
  <Property Name="Active" Type="Edm.Boolean"/>
  <Property Name="BigId" Type="Edm.Int64"/>
</EntityType>
<EntityContainer Name="Container" m:IsDefaultEntityContainer="true">
  <EntitySet Name="Items" EntityType="Test.Item"/>
</EntityContainer>
</Schema></edmx:DataServices></edmx:Edmx>)";

std::string GzipCompress(const std::string &input) {
    z_stream zs{};
    if (deflateInit2(&zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
        return {};
    }
    zs.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(input.data()));
    zs.avail_in = static_cast<uInt>(input.size());
    std::string out;
    char buf[4096];
    int ret = Z_OK;
    do {
        zs.next_out = reinterpret_cast<Bytef *>(buf);
        zs.avail_out = sizeof(buf);
        ret = deflate(&zs, Z_FINISH);
        if (out.size() < zs.total_out) {
            out.append(buf, zs.total_out - out.size());
        }
    } while (ret == Z_OK);
    deflateEnd(&zs);
    return (ret == Z_STREAM_END) ? out : std::string();
}

std::string TranslateOneQ2(duckdb::unique_ptr<duckdb::TableFilter> filter,
                           ODataVersion version,
                           const std::string &col = "Col") {
    ODataPredicatePushdownHelper helper({col});
    helper.SetODataVersion(version);
    duckdb::TableFilterSet set;
    duckdb_compat::SetFilter(set, 0, std::move(filter));
    helper.ConsumeFilters(&set);
    auto clause = helper.FilterClause();
    if (clause.empty()) {
        return "";
    }
    return ODataUrlCodec::decodeQueryValue(clause.substr(8));
}

} // namespace

// ---------------------------------------------------------------------------
// 1. $metadata-first bind & odata_describe (V2 and V4)
// ---------------------------------------------------------------------------

TEST_CASE("Q2: $metadata-first bind avoids unbounded probe for V4 and V2", "[q2_odata]") {
    for (const bool is_v2 : {false, true}) {
        INFO((is_v2 ? "V2" : "V4"));
        ODataTestServer server;
        const std::string prefix = is_v2 ? "/meta_v2" : "/meta_v4";
        const std::string context = server.Url(prefix + "/$metadata") + "#Items";
        server.ServeMetadata(prefix + "/$metadata", is_v2 ? V2_METADATA : V4_METADATA);

        const std::vector<std::string> rows = {
            R"({"Id":1,"Name":"Alpha","Amount":1.5,"Active":true,"BigId":100})",
            R"({"Id":2,"Name":"Beta","Amount":2.5,"Active":false,"BigId":200})",
            R"({"Id":3,"Name":"Gamma","Amount":3.5,"Active":true,"BigId":300})"
        };
        server.OnPath(prefix + "/Items",
                      CannedResponse::Json(is_v2 ? MakeV2Page(rows) : MakeV4Page(context, rows)));

        TestDatabase db;
        auto &con = db.Con();
        REQUIRE_FALSE(con.Query(ErplOdataLoadSql())->HasError());

        auto res = con.Query("SELECT Id, Name FROM odata_read('" + server.Url(prefix + "/Items") + "') LIMIT 2");
        INFO((res->HasError() ? res->GetError() : std::string()));
        REQUIRE_FALSE(res->HasError());
        REQUIRE(res->RowCount() == 2);

        const auto meta_reqs = server.RequestsFor(prefix + "/$metadata");
        const auto data_reqs = server.RequestsFor(prefix + "/Items");
        REQUIRE(meta_reqs.size() == 1);
        // Exactly ONE data GET, already carrying $select AND $top=2 (no unbounded bind-time probe!).
        REQUIRE(data_reqs.size() == 1);
        REQUIRE(data_reqs[0].DecodedQueryParam("$select") == "Id,Name");
        REQUIRE(data_reqs[0].DecodedQueryParam("$top") == "2");
    }
}

TEST_CASE("Q2: odata_describe reads $metadata without fetching entity rows (V2 and V4)", "[q2_odata]") {
    for (const bool is_v2 : {false, true}) {
        INFO((is_v2 ? "V2" : "V4"));
        ODataTestServer server;
        const std::string prefix = is_v2 ? "/desc_v2" : "/desc_v4";
        server.ServeMetadata(prefix + "/$metadata", is_v2 ? V2_METADATA : V4_METADATA);
        server.OnPath(prefix + "/Items", CannedResponse::Json(R"({"error":"should not be fetched"})", 500));

        TestDatabase db;
        auto &con = db.Con();
        REQUIRE_FALSE(con.Query(ErplOdataLoadSql())->HasError());

        auto res = con.Query("SELECT resource_type, entity_set_name, len(properties) FROM odata_describe('" +
                             server.Url(prefix + "/Items") + "')");
        INFO((res->HasError() ? res->GetError() : std::string()));
        REQUIRE_FALSE(res->HasError());
        REQUIRE(res->RowCount() == 1);
        REQUIRE(duckdb_compat::ResultValue(*res, 0, 0).GetValue<std::string>() == "entity_set");
        REQUIRE(duckdb_compat::ResultValue(*res, 1, 0).GetValue<std::string>() == "Items");
        REQUIRE(duckdb_compat::ResultValue(*res, 2, 0).GetValue<int64_t>() == 5);
        REQUIRE(server.RequestsFor(prefix + "/Items").empty());
    }
}

// ---------------------------------------------------------------------------
// 2. CloneForScan (#75) prepared re-execution & self-join on V2/V4 streaming path
// ---------------------------------------------------------------------------

TEST_CASE("Q2: $metadata-first streaming preserves CloneForScan re-execution and self-join", "[q2_odata]") {
    for (const bool is_v2 : {false, true}) {
        INFO((is_v2 ? "V2" : "V4"));
        ODataTestServer server;
        const std::string prefix = is_v2 ? "/clone_v2" : "/clone_v4";
        const std::string context = server.Url(prefix + "/$metadata") + "#Items";
        const std::string entity_url = server.Url(prefix + "/Items");
        server.ServeMetadata(prefix + "/$metadata", is_v2 ? V2_METADATA : V4_METADATA);

        const std::vector<std::string> p1 = {R"({"Id":1,"Name":"A"})", R"({"Id":2,"Name":"B"})"};
        const std::vector<std::string> p2 = {R"({"Id":3,"Name":"C"})", R"({"Id":4,"Name":"D"})"};
        server.OnMatch([prefix](const RecordedRequest &r) {
            return r.path == prefix + "/Items" && r.QueryParam("$skiptoken") == "2";
        }, CannedResponse::Json(is_v2 ? MakeV2Page(p2) : MakeV4Page(context, p2)));
        server.OnPath(prefix + "/Items",
                      CannedResponse::Json(is_v2 ? MakeV2Page(p1, entity_url + "?$format=json&$skiptoken=2")
                                                 : MakeV4Page(context, p1, entity_url + "?$format=json&$skiptoken=2")));

        TestDatabase db;
        auto &con = db.Con();
        REQUIRE_FALSE(con.Query(ErplOdataLoadSql())->HasError());

        REQUIRE_FALSE(con.Query("PREPARE p AS SELECT COUNT(Id) FROM odata_read('" + entity_url + "')")->HasError());
        for (int i = 0; i < 3; ++i) {
            auto r = con.Query("EXECUTE p");
            REQUIRE_FALSE(r->HasError());
            REQUIRE(duckdb_compat::ResultValue(*r, 0, 0).GetValue<int64_t>() == 4);
        }

        auto sj = con.Query("SELECT COUNT(*) FROM odata_read('" + entity_url + "') a "
                            "JOIN odata_read('" + entity_url + "') b ON a.Id = b.Id");
        INFO((sj->HasError() ? sj->GetError() : std::string()));
        REQUIRE_FALSE(sj->HasError());
        REQUIRE(duckdb_compat::ResultValue(*sj, 0, 0).GetValue<int64_t>() == 4);
    }
}

// ---------------------------------------------------------------------------
// 3. LIMIT -> $top safety matrix (V2 and V4)
// ---------------------------------------------------------------------------

TEST_CASE("Q2: LIMIT -> $top safety matrix", "[q2_odata]") {
    struct Case {
        const char *name;
        const char *sql_suffix;
        bool expect_top;
        const char *expected_top;
    };
    const std::vector<Case> cases = {
        {"plain limit", " LIMIT 2", true, "2"},
        {"pushed filter + limit", " WHERE Id > 1 LIMIT 2", true, "2"},
        {"distinct + limit (NO push)", " GROUP BY Id, Name LIMIT 2", false, ""},
        {"order by + limit (NO TopN push)", " ORDER BY Id LIMIT 2", false, ""},
        {"residual local filter + limit (NO push)", " WHERE length(Name) > 3 LIMIT 2", false, ""},
        {"offset + limit (NO push)", " LIMIT 2 OFFSET 1", false, ""},
    };

    for (const bool is_v2 : {false, true}) {
        for (const auto &tc : cases) {
            INFO((is_v2 ? "V2 " : "V4 ") << tc.name);
            ODataTestServer server;
            const std::string prefix = std::string(is_v2 ? "/lim_v2" : "/lim_v4");
            const std::string context = server.Url(prefix + "/$metadata") + "#Items";
            server.ServeMetadata(prefix + "/$metadata", is_v2 ? V2_METADATA : V4_METADATA);

            const std::vector<std::string> all = {
                R"({"Id":1,"Name":"Alpha","Amount":1.0,"Active":true,"BigId":1})",
                R"({"Id":2,"Name":"Be","Amount":2.0,"Active":false,"BigId":2})",
                R"({"Id":3,"Name":"Gamma","Amount":3.0,"Active":true,"BigId":3})",
            };
            server.OnPath(prefix + "/Items",
                          CannedResponse::Json(is_v2 ? MakeV2Page(all) : MakeV4Page(context, all)));

            TestDatabase db;
            auto &con = db.Con();
            REQUIRE_FALSE(con.Query(ErplOdataLoadSql())->HasError());

            std::string sql = std::string("SELECT Id, Name FROM odata_read('") + server.Url(prefix + "/Items") + "')" + tc.sql_suffix;
            if (std::string(tc.name) == "distinct + limit (NO push)") {
                sql = std::string("SELECT DISTINCT Id, Name FROM odata_read('") + server.Url(prefix + "/Items") + "') LIMIT 2";
            }
            auto res = con.Query(sql);
            INFO((res->HasError() ? res->GetError() : std::string()));
            REQUIRE_FALSE(res->HasError());

            const auto reqs = server.RequestsFor(prefix + "/Items");
            REQUIRE_FALSE(reqs.empty());
            if (tc.expect_top) {
                REQUIRE(reqs.back().DecodedQueryParam("$top") == tc.expected_top);
            } else {
                REQUIRE_FALSE(reqs.back().HasQueryParam("$top"));
                REQUIRE_FALSE(reqs.back().HasQueryParam("$skip"));
            }
        }
    }
}

// ---------------------------------------------------------------------------
// 4. filter_prune = true omits filter-only columns from $select
// ---------------------------------------------------------------------------

TEST_CASE("Q2: filter_prune omits filter-only column from $select", "[q2_odata]") {
    ODataTestServer server;
    const std::string context = server.Url("/fp/$metadata") + "#Items";
    server.ServeMetadata("/fp/$metadata", V4_METADATA);
    server.OnMatch([](const RecordedRequest &r) {
        return r.path == "/fp/Items" && r.DecodedQueryParam("$filter") == "(Id eq 2)";
    }, CannedResponse::Json(MakeV4Page(context, {R"({"Name":"Beta"})"})));
    server.OnPath("/fp/Items", CannedResponse::Json(MakeV4Page(context, {R"({"Id":2,"Name":"Beta"})"})));

    TestDatabase db;
    auto &con = db.Con();
    REQUIRE_FALSE(con.Query(ErplOdataLoadSql())->HasError());

    auto res = con.Query("SELECT Name FROM odata_read('" + server.Url("/fp/Items") + "') WHERE Id = 2");
    INFO((res->HasError() ? res->GetError() : std::string()));
    REQUIRE_FALSE(res->HasError());
    REQUIRE(res->RowCount() == 1);
    REQUIRE(duckdb_compat::ResultValue(*res, 0, 0).GetValue<std::string>() == "Beta");

    const auto reqs = server.RequestsFor("/fp/Items");
    REQUIRE(reqs.size() == 1);
    REQUIRE(reqs[0].DecodedQueryParam("$select") == "Name");
    REQUIRE(reqs[0].DecodedQueryParam("$filter") == "Id eq 2");
}

// ---------------------------------------------------------------------------
// 5. V2 TIME literal formatting (time'PT...S')
// ---------------------------------------------------------------------------

TEST_CASE("Q2: V2 TIME literal formats as time'PThHmMsS'", "[q2_odata]") {
    auto t1 = Value::TIME(duckdb::Time::FromTime(3, 4, 5, 0));
    auto eq1 = duckdb::make_uniq<duckdb_compat::ConstantFilter>(duckdb::ExpressionType::COMPARE_EQUAL, t1);
    REQUIRE(TranslateOneQ2(std::move(eq1), ODataVersion::V2, "StartTime") == "StartTime eq time'PT3H4M5S'");

    auto t2 = Value::TIME(duckdb::Time::FromTime(12, 30, 15, 500000));
    auto eq2 = duckdb::make_uniq<duckdb_compat::ConstantFilter>(duckdb::ExpressionType::COMPARE_EQUAL, t2);
    REQUIRE(TranslateOneQ2(std::move(eq2), ODataVersion::V2, "StartTime") == "StartTime eq time'PT12H30M15.5S'");
}

// ---------------------------------------------------------------------------
// 6. Zero cpptrace on HTTP 400 error responses
// ---------------------------------------------------------------------------

TEST_CASE("Q2: HTTP 400 response error message omits cpptrace stack trace", "[q2_odata]") {
    ODataTestServer server;
    server.OnPath("/err/Items", CannedResponse::Json(R"({"error":{"code":"400","message":"Bad filter"}})", 400));

    erpl_odata::HttpParams params;
    params.url_encode = false;
    auto http = std::make_shared<erpl_odata::HttpSender>(params);
    ODataEntitySetClient client(http, erpl_odata::HttpUrl(server.Url("/err/Items")));
    client.SetODataVersionDirectly(ODataVersion::V4);

    std::string err_msg;
    try {
        (void)client.Get();
    } catch (const std::exception &e) {
        err_msg = e.what();
    }
    REQUIRE(err_msg.find("HTTP 400") != std::string::npos);
    REQUIRE(err_msg.find("Bad filter") != std::string::npos);
    REQUIRE(err_msg.find("#0 ") == std::string::npos);
    REQUIRE(err_msg.find("Stack trace") == std::string::npos);
}

// ---------------------------------------------------------------------------
// 7. CharsetConverter direct single-byte & UTF-8 zero-copy behavior
// ---------------------------------------------------------------------------

TEST_CASE("Q2: CharsetConverter converts single-byte encodings directly to UTF-8", "[q2_odata]") {
    erpl_odata::CharsetConverter utf8("application/json; charset=utf-8");
    REQUIRE_FALSE(utf8.needsConversion());
    std::string sample = u8"Hello, \u00e4\u00f6\u00fc\u20ac!";
    REQUIRE(utf8.convert(sample) == sample);

    erpl_odata::CharsetConverter latin1("text/plain; charset=iso-8859-1");
    REQUIRE(latin1.needsConversion());
    REQUIRE(latin1.convert("caf\xE9") == u8"caf\u00e9");

    erpl_odata::CharsetConverter latin9("text/plain; charset=iso-8859-15");
    REQUIRE(latin9.convert("\xA4") == u8"\u20ac");

    erpl_odata::CharsetConverter cp1252("text/plain; charset=windows-1252");
    REQUIRE(cp1252.convert("\x80\x96") == u8"\u20ac\u2013");
}

// ---------------------------------------------------------------------------
// 8. gzip decompression + keep-alive reuse + stale-socket retry
// ---------------------------------------------------------------------------

TEST_CASE("Q2: transport requests gzip, decodes gzip body, and retries once on stale keep-alive socket", "[q2_odata]") {
    const int srv = ::socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(srv >= 0);
    int yes = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    REQUIRE(::bind(srv, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0);
    REQUIRE(::listen(srv, 4) == 0);
    socklen_t alen = sizeof(addr);
    REQUIRE(::getsockname(srv, reinterpret_cast<sockaddr *>(&addr), &alen) == 0);
    const int port = ntohs(addr.sin_port);

    const std::string plain_body = R"({"value":[{"Id":7,"Name":"ZipOk"}]})";
    const std::string gz_body = GzipCompress(plain_body);
    REQUIRE_FALSE(gz_body.empty());

    std::atomic<bool> saw_gzip_header{false};
    std::atomic<bool> saw_stale_close{false};
    std::atomic<int> served_ok{0};
    std::atomic<ssize_t> n2_val{-999};

    std::thread server_thread([&]() {
        // Conn 1: serve request #1 with gzip and keep connection alive, then close after reading
        // request #2 header so the client hits a stale socket and retries on Conn 2!
        const int c1 = ::accept(srv, nullptr, nullptr);
        if (c1 >= 0) {
            char buf[4096];
            const ssize_t n1 = ::recv(c1, buf, sizeof(buf), 0);
            if (n1 > 0) {
                std::string req1(buf, static_cast<size_t>(n1));
                if (req1.find("gzip") != std::string::npos) {
                    saw_gzip_header.store(true);
                }
                std::string resp =
                    "HTTP/1.1 200 OK\r\n"
                    "Content-Type: application/json\r\n"
                    "Content-Encoding: gzip\r\n"
                    "Connection: keep-alive\r\n"
                    "Content-Length: " + std::to_string(gz_body.size()) + "\r\n\r\n" + gz_body;
                (void)::send(c1, resp.data(), resp.size(), 0);
                served_ok.fetch_add(1);

                // Read second request on reused socket, then close abruptly without responding.
                const ssize_t n2 = ::recv(c1, buf, sizeof(buf), 0);
                n2_val.store(n2);
                if (n2 > 0) {
                    saw_stale_close.store(true);
                }
            }
            ::close(c1);
        }

        // Conn 2: retry lands here and succeeds.
        const int c2 = ::accept(srv, nullptr, nullptr);
        if (c2 >= 0) {
            char buf[4096];
            const ssize_t n = ::recv(c2, buf, sizeof(buf), 0);
            if (n > 0) {
                std::string resp =
                    "HTTP/1.1 200 OK\r\n"
                    "Content-Type: application/json\r\n"
                    "Content-Encoding: gzip\r\n"
                    "Connection: close\r\n"
                    "Content-Length: " + std::to_string(gz_body.size()) + "\r\n\r\n" + gz_body;
                (void)::send(c2, resp.data(), resp.size(), 0);
                served_ok.fetch_add(1);
            }
            ::close(c2);
        }
        ::close(srv);
    });

    TestDatabase db;
    auto &con = db.Con();
    REQUIRE_FALSE(con.Query(ErplOdataLoadSql())->HasError());
    const std::string url = "http://127.0.0.1:" + std::to_string(port) + "/gz/Items";

    auto r1 = con.Query("SELECT content FROM http_get('" + url + "')");
    INFO((r1->HasError() ? r1->GetError() : std::string()));
    REQUIRE_FALSE(r1->HasError());
    REQUIRE(duckdb_compat::ResultValue(*r1, 0, 0).GetValue<std::string>() == plain_body);

    auto r2 = con.Query("SELECT content FROM http_get('" + url + "')");
    INFO((r2->HasError() ? r2->GetError() : std::string()));
    REQUIRE_FALSE(r2->HasError());
    REQUIRE(duckdb_compat::ResultValue(*r2, 0, 0).GetValue<std::string>() == plain_body);

    server_thread.join();
    INFO("n2=" << n2_val.load());
    REQUIRE(saw_gzip_header.load());
    REQUIRE(saw_stale_close.load());
    REQUIRE(served_ok.load() == 2);
}

// ---------------------------------------------------------------------------
// 9. Multi-chunk (> 2048 rows) direct JSON vector streaming
// ---------------------------------------------------------------------------

TEST_CASE("Q2: direct JSON streaming emits > 2048 rows accurately across chunks", "[q2_odata]") {
    ODataTestServer server;
    const std::string context = server.Url("/stream/$metadata") + "#Items";
    server.ServeMetadata("/stream/$metadata", V4_METADATA);

    std::vector<std::string> rows;
    rows.reserve(2500);
    for (int i = 0; i < 2500; ++i) {
        rows.push_back(R"({"Id":)" + std::to_string(i) +
                       R"(,"Name":"Row)" + std::to_string(i) +
                       R"(","Amount":)" + std::to_string(i * 0.5) +
                       R"(,"Active":)" + ((i % 2 == 0) ? "true" : "false") +
                       R"(,"BigId":)" + std::to_string(static_cast<int64_t>(i) * 1000000LL) + "}");
    }
    server.OnPath("/stream/Items", CannedResponse::Json(MakeV4Page(context, rows)));

    TestDatabase db;
    auto &con = db.Con();
    REQUIRE_FALSE(con.Query(ErplOdataLoadSql())->HasError());

    auto res = con.Query("SELECT COUNT(*), SUM(Id), SUM(BigId), MIN(Name), MAX(Name) FROM odata_read('" +
                         server.Url("/stream/Items") + "')");
    INFO((res->HasError() ? res->GetError() : std::string()));
    REQUIRE_FALSE(res->HasError());
    REQUIRE(duckdb_compat::ResultValue(*res, 0, 0).GetValue<int64_t>() == 2500);
    REQUIRE(duckdb_compat::ResultValue(*res, 1, 0).GetValue<int64_t>() == 2499LL * 2500LL / 2);
    REQUIRE(duckdb_compat::ResultValue(*res, 2, 0).GetValue<int64_t>() == 2499LL * 2500LL / 2 * 1000000LL);
}
