#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "catch.hpp"

#include "charset_converter.hpp"
#include "datazoo/http/exchange.hpp"
#include "datazoo/http/httplib_transport.hpp"
#include "duckdb.hpp"
#include "duckdb_compat.hpp"
#include "duckdb_compat/filter.hpp"
#include "duckdb/common/types/time.hpp"
#include "duckdb/planner/filter/bloom_filter.hpp"
#include "duckdb/planner/filter/conjunction_filter.hpp"
#include "duckdb/planner/filter/optional_filter.hpp"
#include "odata_client.hpp"
#include "odata_predicate_pushdown_helper.hpp"
#include "odata_test_server.hpp"
#include "odata_url_helpers.hpp"
#include "test_database.hpp"
#include "test_extension_load_sql.hpp"

#include <zlib.h>

#include <atomic>
#include <cerrno>
#include <cstdint>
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
    // Use a private ConnectionPool + Exchange + HttplibTransport so earlier tests' pooled
    // connections never affect reuse deterministically.
    datazoo::http::TransportConfig cfg;
    cfg.connect_timeout = std::chrono::milliseconds(5000);
    cfg.read_timeout = std::chrono::milliseconds(5000);
    datazoo::http::HttplibTransport transport(cfg);
    datazoo::http::ConnectionPool pool;
    datazoo::http::SharedGovernor governor;

    // Cross-platform loopback socket helpers (Linux MSG_NOSIGNAL, macOS SO_NOSIGPIPE, Windows Winsock2).
#ifdef _WIN32
    using SocketHandle = SOCKET;
    constexpr SocketHandle kInvalidSocket = INVALID_SOCKET;
    struct WinsockScope {
        bool ok = false;
        WinsockScope() {
            WSADATA wsa{};
            ok = (WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
        }
        ~WinsockScope() {
            if (ok) {
                WSACleanup();
            }
        }
    } winsock;
    REQUIRE(winsock.ok);
    auto close_socket = [](SocketHandle fd) { ::closesocket(fd); };
    auto is_interrupted = []() { return WSAGetLastError() == WSAEINTR; };
    auto disable_sigpipe = [](SocketHandle) {};
    constexpr int kSendFlags = 0;
#else
    using SocketHandle = int;
    constexpr SocketHandle kInvalidSocket = -1;
    auto close_socket = [](SocketHandle fd) { ::close(fd); };
    auto is_interrupted = []() { return errno == EINTR; };
    auto disable_sigpipe = [](SocketHandle fd) {
#ifdef SO_NOSIGPIPE
        int on = 1;
        ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#else
        (void)fd;
#endif
    };
#ifdef MSG_NOSIGNAL
    constexpr int kSendFlags = MSG_NOSIGNAL;
#else
    constexpr int kSendFlags = 0;
#endif
#endif

    auto read_full_headers = [&](SocketHandle fd, std::string &out) -> bool {
        out.clear();
        char buf[4096];
        while (out.find("\r\n\r\n") == std::string::npos) {
#ifdef _WIN32
            const int n = ::recv(fd, buf, static_cast<int>(sizeof(buf)), 0);
#else
            const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
#endif
            if (n < 0) {
                if (is_interrupted()) {
                    continue;
                }
                return false;
            }
            if (n == 0) {
                return false;
            }
            out.append(buf, static_cast<size_t>(n));
        }
        return true;
    };
    auto send_all = [&](SocketHandle fd, const std::string &data) -> bool {
        size_t sent = 0;
        while (sent < data.size()) {
#ifdef _WIN32
            const int n = ::send(fd, data.data() + sent, static_cast<int>(data.size() - sent), kSendFlags);
#else
            const ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, kSendFlags);
#endif
            if (n < 0) {
                if (is_interrupted()) {
                    continue;
                }
                return false;
            }
            if (n == 0) {
                return false;
            }
            sent += static_cast<size_t>(n);
        }
        return true;
    };

    const SocketHandle srv = ::socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(srv != kInvalidSocket);
    int yes = 1;
    ::setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char *>(&yes), sizeof(yes));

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
    std::atomic<int> accept_count{0};

    std::thread server_thread([&]() {
        const SocketHandle c1 = ::accept(srv, nullptr, nullptr);
        if (c1 != kInvalidSocket) {
            disable_sigpipe(c1);
            accept_count.fetch_add(1);
            std::string req1;
            if (read_full_headers(c1, req1)) {
                if (req1.find("gzip") != std::string::npos) {
                    saw_gzip_header.store(true);
                }
                std::string resp =
                    "HTTP/1.1 200 OK\r\n"
                    "Content-Type: application/json\r\n"
                    "Content-Encoding: gzip\r\n"
                    "Connection: keep-alive\r\n"
                    "Content-Length: " + std::to_string(gz_body.size()) + "\r\n\r\n" + gz_body;
                if (send_all(c1, resp)) {
                    served_ok.fetch_add(1);
                    std::string req2;
                    if (read_full_headers(c1, req2)) {
                        // Drop reused connection without replying so Exchange retries on c2.
                        saw_stale_close.store(true);
                    }
                }
            }
            close_socket(c1);
        }

        const SocketHandle c2 = ::accept(srv, nullptr, nullptr);
        if (c2 != kInvalidSocket) {
            disable_sigpipe(c2);
            accept_count.fetch_add(1);
            std::string req_retry;
            if (read_full_headers(c2, req_retry)) {
                std::string resp =
                    "HTTP/1.1 200 OK\r\n"
                    "Content-Type: application/json\r\n"
                    "Content-Encoding: gzip\r\n"
                    "Connection: close\r\n"
                    "Content-Length: " + std::to_string(gz_body.size()) + "\r\n\r\n" + gz_body;
                if (send_all(c2, resp)) {
                    served_ok.fetch_add(1);
                }
            }
            close_socket(c2);
        }
        close_socket(srv);
    });

    const auto url = datazoo::http::ParseUrl("http://127.0.0.1:" + std::to_string(port) + "/gz/Items");
    datazoo::http::Policy policy;
    policy.max_retries = 2;
    datazoo::http::ExchangeParts parts{transport, pool, governor, datazoo::http::Clock::System()};

    auto r1 = datazoo::http::Exchange(parts, datazoo::http::Request::Make("GET", url), {}, policy, nullptr).Run();
    REQUIRE(r1.attempt.Answered());
    REQUIRE(r1.attempt.response.status == 200);
    REQUIRE(r1.attempt.response.body == plain_body);

    auto r2 = datazoo::http::Exchange(parts, datazoo::http::Request::Make("GET", url), {}, policy, nullptr).Run();
    REQUIRE(r2.attempt.Answered());
    REQUIRE(r2.attempt.response.status == 200);
    REQUIRE(r2.attempt.response.body == plain_body);

    server_thread.join();
    REQUIRE(saw_gzip_header.load());
    REQUIRE(saw_stale_close.load());
    REQUIRE(accept_count.load() == 2);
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

// ---------------------------------------------------------------------------
// 10. Review regression tests (Claude + Codex round 1)
// ---------------------------------------------------------------------------

TEST_CASE("Q2: empty first page with next link continues pagination (V4 and V2, plain and prepared)", "[q2_odata]") {
    for (const bool is_v2 : {false, true}) {
        INFO((is_v2 ? "V2" : "V4"));
        ODataTestServer server;
        const std::string prefix = is_v2 ? "/empty1_v2" : "/empty1_v4";
        const std::string context = server.Url(prefix + "/$metadata") + "#Items";
        const std::string entity_url = server.Url(prefix + "/Items");
        server.ServeMetadata(prefix + "/$metadata", is_v2 ? V2_METADATA : V4_METADATA);

        const std::vector<std::string> p2 = {R"({"Id":10,"Name":"Ten"})", R"({"Id":20,"Name":"Twenty"})"};
        server.OnMatch([prefix](const RecordedRequest &r) {
            return r.path == prefix + "/Items" && r.QueryParam("$skiptoken") == "2";
        }, CannedResponse::Json(is_v2 ? MakeV2Page(p2) : MakeV4Page(context, p2)));
        server.OnPath(prefix + "/Items",
                      CannedResponse::Json(is_v2 ? MakeV2Page({}, entity_url + "?$format=json&$skiptoken=2")
                                                 : MakeV4Page(context, {}, entity_url + "?$format=json&$skiptoken=2")));

        TestDatabase db;
        auto &con = db.Con();
        REQUIRE_FALSE(con.Query(ErplOdataLoadSql())->HasError());

        auto plain = con.Query("SELECT Id, Name FROM odata_read('" + entity_url + "') ORDER BY Id");
        INFO((plain->HasError() ? plain->GetError() : std::string()));
        REQUIRE_FALSE(plain->HasError());
        REQUIRE(plain->RowCount() == 2);
        REQUIRE(duckdb_compat::ResultValue(*plain, 0, 0).GetValue<int32_t>() == 10);
        REQUIRE(duckdb_compat::ResultValue(*plain, 0, 1).GetValue<int32_t>() == 20);

        REQUIRE_FALSE(con.Query("PREPARE ep AS SELECT COUNT(Id) FROM odata_read('" + entity_url + "')")->HasError());
        for (int i = 0; i < 2; ++i) {
            auto r = con.Query("EXECUTE ep");
            REQUIRE_FALSE(r->HasError());
            REQUIRE(duckdb_compat::ResultValue(*r, 0, 0).GetValue<int64_t>() == 2);
        }
    }
}

namespace duckdb { class BFTableFilter; class LegacyBFTableFilter; }
namespace {
using Q2BloomFilter = std::conditional_t<duckdb_compat::NEW_TABLE_FILTERS,
                                         duckdb::LegacyBFTableFilter, duckdb::BFTableFilter>;
template <class F = Q2BloomFilter>
auto MakeQ2Bloom(int)
    -> decltype(F(std::declval<duckdb::shared_ptr<const duckdb::BloomFilter>>(), false, std::string(),
                  duckdb::LogicalType()),
                duckdb::unique_ptr<F>()) {
    return duckdb::make_uniq<F>(duckdb::make_shared_ptr<duckdb::BloomFilter>(), false, "Col",
                                duckdb::LogicalType(duckdb::LogicalTypeId::INTEGER));
}
template <class F = Q2BloomFilter>
duckdb::unique_ptr<F> MakeQ2Bloom(long) {
    static duckdb::BloomFilter bloom;
    return duckdb::make_uniq<F>(bloom, false, "Col", duckdb::LogicalType(duckdb::LogicalTypeId::INTEGER));
}
} // namespace

TEST_CASE("Q2: CanPushAllFilters rejects ConjunctionAndFilter with omitted optional child", "[q2_odata]") {
    ODataPredicatePushdownHelper helper({"Col"});
    helper.SetODataVersion(ODataVersion::V4);

    auto conj = duckdb::make_uniq<duckdb_compat::ConjunctionAndFilter>();
    conj->child_filters.push_back(
        duckdb::make_uniq<duckdb_compat::ConstantFilter>(duckdb::ExpressionType::COMPARE_EQUAL, Value::INTEGER(1)));
    conj->child_filters.push_back(
        duckdb::make_uniq<duckdb_compat::OptionalFilter>(MakeQ2Bloom(0)));

    duckdb::TableFilterSet set;
    duckdb_compat::SetFilter(set, 0, std::move(conj));
    REQUIRE_FALSE(helper.CanPushAllFilters(&set));
}

TEST_CASE("Q2: service-root odata_describe sends only one request on HTTP 401", "[q2_odata]") {
    ODataTestServer server;
    server.OnPath("/authsvc.svc/$metadata", CannedResponse::Json(R"({"error":"unauthorized"})", 401));
    server.OnPath("/authsvc.svc/", CannedResponse::Json(R"({"error":"unauthorized"})", 401));

    TestDatabase db;
    auto &con = db.Con();
    REQUIRE_FALSE(con.Query(ErplOdataLoadSql())->HasError());

    auto res = con.Query("SELECT * FROM odata_describe('" + server.Url("/authsvc.svc/") + "')");
    REQUIRE(res->HasError());
    const auto total_reqs = server.RequestsFor("/authsvc.svc/$metadata").size() +
                            server.RequestsFor("/authsvc.svc/").size();
    REQUIRE(total_reqs == 1);
}

TEST_CASE("Q2: Edm.Int32 out-of-range integer fails strict_typing instead of wrapping", "[q2_odata]") {
    ODataTestServer server;
    const std::string context = server.Url("/i32/$metadata") + "#Items";
    server.ServeMetadata("/i32/$metadata", V4_METADATA);
    server.OnPath("/i32/Items",
                  CannedResponse::Json(MakeV4Page(context, {R"({"Id":2147483648,"Name":"TooBig"})"})));

    TestDatabase db;
    auto &con = db.Con();
    REQUIRE_FALSE(con.Query(ErplOdataLoadSql())->HasError());

    auto res = con.Query("SELECT Id FROM odata_read('" + server.Url("/i32/Items") + "', strict_typing := true)");
    REQUIRE(res->HasError());
}

TEST_CASE("Q2: trailing-slash entity set in odata_describe reports entity_set, not service", "[q2_odata]") {
    ODataTestServer server;
    server.ServeMetadata("/ts/$metadata", V4_METADATA);

    TestDatabase db;
    auto &con = db.Con();
    REQUIRE_FALSE(con.Query(ErplOdataLoadSql())->HasError());

    auto res = con.Query("SELECT resource_type, entity_set_name FROM odata_describe('" +
                         server.Url("/ts/Items/") + "')");
    INFO((res->HasError() ? res->GetError() : std::string()));
    REQUIRE_FALSE(res->HasError());
    REQUIRE(res->RowCount() == 1);
    REQUIRE(duckdb_compat::ResultValue(*res, 0, 0).GetValue<std::string>() == "entity_set");
    REQUIRE(duckdb_compat::ResultValue(*res, 1, 0).GetValue<std::string>() == "Items");
}

TEST_CASE("Q2: navigation path Orders(1)/Items does not falsely bind unrelated Items set", "[q2_odata]") {
    ODataTestServer server;
    const std::string context = server.Url("/nav/$metadata") + "#NavItems";
    server.ServeMetadata("/nav/$metadata", V4_METADATA);
    server.OnPath("/nav/Orders(1)/Items",
                  CannedResponse::Json(MakeV4Page(context, {R"({"NavCol":"ok"})"})));

    TestDatabase db;
    auto &con = db.Con();
    REQUIRE_FALSE(con.Query(ErplOdataLoadSql())->HasError());

    auto res = con.Query("SELECT NavCol FROM odata_read('" + server.Url("/nav/Orders(1)/Items") + "')");
    INFO((res->HasError() ? res->GetError() : std::string()));
    REQUIRE_FALSE(res->HasError());
    REQUIRE(res->RowCount() == 1);
    REQUIRE(duckdb_compat::ResultValue(*res, 0, 0).GetValue<std::string>() == "ok");
}

TEST_CASE("Q2: V2 direct d-array fallback extracts schema when $metadata unavailable", "[q2_odata]") {
    ODataTestServer server;
    server.OnPath("/v2arr/$metadata", CannedResponse::Json("not found", 404));
    server.OnPath("/v2arr/Rows",
                  CannedResponse::Json(R"({"d":[{"Code":"A","Val":"1"},{"Code":"B","Val":"2"}]})"));

    TestDatabase db;
    auto &con = db.Con();
    REQUIRE_FALSE(con.Query(ErplOdataLoadSql())->HasError());

    auto res = con.Query("SELECT Code, Val FROM odata_read('" + server.Url("/v2arr/Rows") + "') ORDER BY Code");
    INFO((res->HasError() ? res->GetError() : std::string()));
    REQUIRE_FALSE(res->HasError());
    REQUIRE(res->RowCount() == 2);
    REQUIRE(duckdb_compat::ResultValue(*res, 0, 0).GetValue<std::string>() == "A");
}

TEST_CASE("Q2: LIMIT above INT32_MAX does not push $top", "[q2_odata]") {
    ODataTestServer server;
    const std::string context = server.Url("/biglim/$metadata") + "#Items";
    server.ServeMetadata("/biglim/$metadata", V4_METADATA);
    server.OnPath("/biglim/Items", CannedResponse::Json(MakeV4Page(context, {R"({"Id":1,"Name":"One"})"})));

    TestDatabase db;
    auto &con = db.Con();
    REQUIRE_FALSE(con.Query(ErplOdataLoadSql())->HasError());

    auto res = con.Query("SELECT Id FROM odata_read('" + server.Url("/biglim/Items") + "') LIMIT 9999999999");
    INFO((res->HasError() ? res->GetError() : std::string()));
    REQUIRE_FALSE(res->HasError());
    const auto reqs = server.RequestsFor("/biglim/Items");
    REQUIRE(reqs.size() == 1);
    REQUIRE_FALSE(reqs[0].HasQueryParam("$top"));
}

TEST_CASE("Q2: error URL redacts credential query params and ThrowIfNoResponse omits cpptrace", "[q2_odata]") {
    const auto redacted = erpl_web::RedactUrlQueryForMessage(
        "https://host/svc/Items?api_key=MYSECRET&token=TOK123&ok=1");
    REQUIRE(redacted.find("MYSECRET") == std::string::npos);
    REQUIRE(redacted.find("TOK123") == std::string::npos);
    REQUIRE(redacted.find("ok=1") != std::string::npos);

    std::string err;
    try {
        erpl_web::ThrowIfNoResponse(nullptr, "https://host/svc/Items?access_token=S3CR3T");
    } catch (const std::exception &e) {
        err = e.what();
    }
    REQUIRE(err.find("S3CR3T") == std::string::npos);
    REQUIRE(err.find("#0 ") == std::string::npos);
    REQUIRE(err.find("Stack trace") == std::string::npos);
}

// ---------------------------------------------------------------------------
// 11. Round-2 review regression tests (Claude + Codex round 2)
// ---------------------------------------------------------------------------

TEST_CASE("Q2: OR(AND(required, optional_bloom), required) keeps both required predicates and withholds $top", "[q2_odata]") {
    auto and_branch = duckdb::make_uniq<duckdb_compat::ConjunctionAndFilter>();
    and_branch->child_filters.push_back(
        duckdb::make_uniq<duckdb_compat::ConstantFilter>(duckdb::ExpressionType::COMPARE_EQUAL, Value::INTEGER(1)));
    and_branch->child_filters.push_back(
        duckdb::make_uniq<duckdb_compat::OptionalFilter>(MakeQ2Bloom(0)));

    auto or_filter = duckdb::make_uniq<duckdb_compat::ConjunctionOrFilter>();
    or_filter->child_filters.push_back(std::move(and_branch));
    or_filter->child_filters.push_back(
        duckdb::make_uniq<duckdb_compat::ConstantFilter>(duckdb::ExpressionType::COMPARE_EQUAL, Value::INTEGER(2)));

    ODataPredicatePushdownHelper helper({"Col"});
    helper.SetODataVersion(ODataVersion::V4);
    duckdb::TableFilterSet set;
    duckdb_compat::SetFilter(set, 0, std::move(or_filter));

    REQUIRE_FALSE(helper.CanPushAllFilters(&set));
    helper.ConsumeFilters(&set);
    const auto clause = helper.FilterClause();
    REQUIRE_FALSE(clause.empty());
    const auto decoded = ODataUrlCodec::decodeQueryValue(clause.substr(8));
    REQUIRE(decoded.find("Col eq 1") != std::string::npos);
    REQUIRE(decoded.find("Col eq 2") != std::string::npos);
    REQUIRE(decoded.find(" or ") != std::string::npos);
}

TEST_CASE("Q2: non-.svc trailing-slash service root probes <url>/$metadata first and fails immediately on 401/403", "[q2_odata]") {
    {
        ODataTestServer server;
        server.ServeMetadata("/nsvc/ZSRV/$metadata", V4_METADATA);
        server.OnPath("/nsvc/$metadata", CannedResponse::Json(R"({"error":"wrong parent"})", 500));

        TestDatabase db;
        auto &con = db.Con();
        REQUIRE_FALSE(con.Query(ErplOdataLoadSql())->HasError());

        auto res = con.Query("SELECT resource_type FROM odata_describe('" + server.Url("/nsvc/ZSRV/") + "')");
        INFO((res->HasError() ? res->GetError() : std::string()));
        REQUIRE_FALSE(res->HasError());
        REQUIRE(res->RowCount() == 1);
        REQUIRE(duckdb_compat::ResultValue(*res, 0, 0).GetValue<std::string>() == "service");
        REQUIRE(server.RequestsFor("/nsvc/ZSRV/$metadata").size() == 1);
        REQUIRE(server.RequestsFor("/nsvc/$metadata").empty());
    }

    for (const int status : {401, 403}) {
        INFO("HTTP " << status);
        ODataTestServer server;
        const std::string prefix = "/nsvc" + std::to_string(status);
        server.OnPath(prefix + "/ZSRV/$metadata", CannedResponse::Json(R"({"error":"denied"})", status));
        server.OnPath(prefix + "/$metadata", CannedResponse::Json(R"({"error":"should not hit parent"})", 500));

        TestDatabase db;
        auto &con = db.Con();
        REQUIRE_FALSE(con.Query(ErplOdataLoadSql())->HasError());

        auto res = con.Query("SELECT * FROM odata_describe('" + server.Url(prefix + "/ZSRV/") + "')");
        REQUIRE(res->HasError());
        REQUIRE(server.RequestsFor(prefix + "/ZSRV/$metadata").size() == 1);
        REQUIRE(server.RequestsFor(prefix + "/$metadata").empty());
    }
}

TEST_CASE("Q2: collection navigation Orders(1)/Items gets $top=1 on probe and /walkup/Me/Items ignores walked-up metadata", "[q2_odata]") {
    {
        ODataTestServer server;
        server.OnPath("/navprobe/Orders(1)/Items/$metadata", CannedResponse::Json("not found", 404));
        server.OnPath("/navprobe/Orders(1)/$metadata", CannedResponse::Json("not found", 404));
        server.OnPath("/navprobe/$metadata", CannedResponse::Json("not found", 404));
        const std::string context = server.Url("/navprobe/$metadata") + "#Items";
        server.OnPath("/navprobe/Orders(1)/Items",
                      CannedResponse::Json(MakeV4Page(context, {R"({"NavCol":"ok"})"})));

        TestDatabase db;
        auto &con = db.Con();
        REQUIRE_FALSE(con.Query(ErplOdataLoadSql())->HasError());

        auto res = con.Query("SELECT NavCol FROM odata_read('" + server.Url("/navprobe/Orders(1)/Items") + "')");
        INFO((res->HasError() ? res->GetError() : std::string()));
        REQUIRE_FALSE(res->HasError());
        REQUIRE(res->RowCount() == 1);
        REQUIRE(duckdb_compat::ResultValue(*res, 0, 0).GetValue<std::string>() == "ok");

        const auto reqs = server.RequestsFor("/navprobe/Orders(1)/Items");
        REQUIRE_FALSE(reqs.empty());
        REQUIRE(reqs[0].DecodedQueryParam("$top") == "1");
    }

    {
        ODataTestServer server;
        server.ServeMetadata("/walkup/$metadata", V4_METADATA);
        server.OnPath("/walkup/Me/$metadata", CannedResponse::Json("not found", 404));
        const std::string context = server.Url("/walkup/$metadata") + "#Me/Items";
        server.OnPath("/walkup/Me/Items",
                      CannedResponse::Json(MakeV4Page(context, {R"({"ProfileKey":"me"})"})));

        TestDatabase db;
        auto &con = db.Con();
        REQUIRE_FALSE(con.Query(ErplOdataLoadSql())->HasError());

        auto res = con.Query("SELECT ProfileKey FROM odata_read('" + server.Url("/walkup/Me/Items") + "')");
        INFO((res->HasError() ? res->GetError() : std::string()));
        REQUIRE_FALSE(res->HasError());
        REQUIRE(res->RowCount() == 1);
        REQUIRE(duckdb_compat::ResultValue(*res, 0, 0).GetValue<std::string>() == "me");
    }
}

TEST_CASE("Q2: RedactUrlQueryForMessage covers hyphenated/extended keys and metadata failure redacts/truncates", "[q2_odata]") {
    const auto r1 = erpl_web::RedactUrlQueryForMessage(
        "https://host/svc/Items?api-key=K1&subscription-key=K2&ok=1");
    REQUIRE(r1.find("K1") == std::string::npos);
    REQUIRE(r1.find("K2") == std::string::npos);
    REQUIRE(r1.find("ok=1") != std::string::npos);

    const auto r2 = erpl_web::RedactUrlQueryForMessage(
        "https://host/svc/Items?access-token=K3&client-secret=K4&ok=1");
    REQUIRE(r2.find("K3") == std::string::npos);
    REQUIRE(r2.find("K4") == std::string::npos);
    REQUIRE(r2.find("ok=1") != std::string::npos);

    const auto r3 = erpl_web::RedactUrlQueryForMessage(
        "https://host/svc/Items?Key=K5&SAS=K6&credential=K7&ok=1");
    REQUIRE(r3.find("K5") == std::string::npos);
    REQUIRE(r3.find("K6") == std::string::npos);
    REQUIRE(r3.find("K7") == std::string::npos);
    REQUIRE(r3.find("ok=1") != std::string::npos);

    ODataTestServer server;
    std::string big_body = R"({"access_token":"SUPERSECRETTOKEN","pad":")" + std::string(5000, 'x') + R"("})";
    server.OnPath("/metaerr/$metadata", CannedResponse::Json(big_body, 500));

    erpl_odata::HttpParams params;
    params.url_encode = false;
    auto http = std::make_shared<erpl_odata::HttpSender>(params);
    ODataEntitySetClient client(http, erpl_odata::HttpUrl(server.Url("/metaerr/Items?subscription-key=SUBSEC99")));

    std::string err_msg;
    try {
        (void)client.GetMetadata();
    } catch (const std::exception &e) {
        err_msg = e.what();
    }
    REQUIRE(err_msg.find("HTTP 500") != std::string::npos);
    REQUIRE(err_msg.find("SUBSEC99") == std::string::npos);
    REQUIRE(err_msg.find("SUPERSECRETTOKEN") == std::string::npos);
    REQUIRE(err_msg.size() < 4000);
}

TEST_CASE("Q2: Edm.Int64 non-fast-path decoder preserves values outside INT32 range", "[q2_odata]") {
    static const char *const V4_COMPLEX_INT64_META = R"(<?xml version="1.0" encoding="utf-8"?>
<edmx:Edmx Version="4.0" xmlns:edmx="http://docs.oasis-open.org/odata/ns/edmx">
<edmx:DataServices><Schema Namespace="Test" xmlns="http://docs.oasis-open.org/odata/ns/edm">
<ComplexType Name="Wrap">
  <Property Name="Big" Type="Edm.Int64"/>
</ComplexType>
<EntityType Name="Item">
  <Key><PropertyRef Name="Id"/></Key>
  <Property Name="Id" Type="Edm.Int32" Nullable="false"/>
  <Property Name="Box" Type="Test.Wrap"/>
</EntityType>
<EntityContainer Name="Container">
  <EntitySet Name="Items" EntityType="Test.Item"/>
</EntityContainer>
</Schema></edmx:DataServices></edmx:Edmx>)";

    ODataTestServer server;
    const std::string context = server.Url("/i64/$metadata") + "#Items";
    server.ServeMetadata("/i64/$metadata", V4_COMPLEX_INT64_META);
    server.OnPath("/i64/Items", CannedResponse::Json(MakeV4Page(context, {
        R"({"Id":1,"Box":{"Big":5000000000}})",
        R"({"Id":2,"Box":{"Big":-5000000000}})"
    })));

    TestDatabase db;
    auto &con = db.Con();
    REQUIRE_FALSE(con.Query(ErplOdataLoadSql())->HasError());

    auto res = con.Query("SELECT Box.Big FROM odata_read('" + server.Url("/i64/Items") + "') ORDER BY Id");
    INFO((res->HasError() ? res->GetError() : std::string()));
    REQUIRE_FALSE(res->HasError());
    REQUIRE(res->RowCount() == 2);
    REQUIRE(duckdb_compat::ResultValue(*res, 0, 0).GetValue<int64_t>() == 5000000000LL);
    REQUIRE(duckdb_compat::ResultValue(*res, 0, 1).GetValue<int64_t>() == -5000000000LL);
}

// ---------------------------------------------------------------------------
// 12. Multi-page server-side paging regression tests (V2/V3/V4 + empty last page + Atom)
// ---------------------------------------------------------------------------

TEST_CASE("Q2: multi-page JSON paging follows __next, odata.nextLink (V3 relative), and @odata.nextLink with empty last page", "[q2_odata]") {
    struct PagingMode {
        const char *name;
        const char *prefix;
        bool use_metadata;
        bool v3_minimal;
        bool is_v2;
    };
    const std::vector<PagingMode> modes = {
        {"V2 verbose JSON with $metadata", "/pg_v2", true, false, true},
        {"V3 minimalmetadata JSON (odata.nextLink, no $metadata)", "/pg_v3", false, true, false},
        {"V4 JSON with $metadata", "/pg_v4", true, false, false},
    };

    for (const auto &m : modes) {
        INFO(m.name);
        ODataTestServer server;
        const std::string pfx = m.prefix;
        const std::string base = server.Url(pfx + "/Items");
        const std::string context = server.Url(pfx + "/$metadata") + "#Items";
        if (m.use_metadata) {
            server.ServeMetadata(pfx + "/$metadata", m.is_v2 ? V2_METADATA : V4_METADATA);
        } else {
            server.OnPath(pfx + "/$metadata", CannedResponse::Json("not found", 404));
        }

        auto make_v3_page = [&](const std::vector<std::string> &rows, const std::string &next_link) {
            std::string body = R"({"odata.metadata":")" + context + R"(","value":[)";
            for (size_t i = 0; i < rows.size(); ++i) {
                if (i > 0) body += ",";
                body += rows[i];
            }
            body += "]";
            if (!next_link.empty()) {
                body += R"(,"odata.nextLink":")" + next_link + R"(")";
            }
            body += "}";
            return CannedResponse::Json(body, 200);
        };

        const std::vector<std::string> p1 = {R"({"Id":1,"Name":"A"})", R"({"Id":2,"Name":"B"})"};
        const std::vector<std::string> p2 = {R"({"Id":3,"Name":"C"})", R"({"Id":4,"Name":"D"})"};
        const std::vector<std::string> p3 = {}; // empty last page

        const std::string next1 = m.v3_minimal
            ? (".." + pfx + "/Items?$skiptoken='B'")
            : (base + "?$format=json&$skiptoken='B'");
        const std::string next2 = m.v3_minimal
            ? (".." + pfx + "/Items?$skiptoken='D'")
            : (base + "?$format=json&$skiptoken='D'");

        auto respond = [&](const std::vector<std::string> &rows, const std::string &next) {
            if (m.v3_minimal) {
                auto r = make_v3_page(rows, next);
                r.content_type = "application/json;odata=minimalmetadata;streaming=true;charset=utf-8";
                r.headers["DataServiceVersion"] = "3.0;";
                return r;
            }
            if (m.is_v2) {
                return CannedResponse::Json(MakeV2Page(rows, next));
            }
            return CannedResponse::Json(MakeV4Page(context, rows, next));
        };

        server.OnMatch([pfx](const RecordedRequest &r) {
            return r.path == pfx + "/Items" && r.DecodedQueryParam("$skiptoken") == "'D'";
        }, respond(p3, ""));
        server.OnMatch([pfx](const RecordedRequest &r) {
            return r.path == pfx + "/Items" && r.DecodedQueryParam("$skiptoken") == "'B'";
        }, respond(p2, next2));
        server.OnPath(pfx + "/Items", respond(p1, next1));

        TestDatabase db;
        auto &con = db.Con();
        REQUIRE_FALSE(con.Query(ErplOdataLoadSql())->HasError());

        auto res = con.Query("SELECT COUNT(*), MIN(Id), MAX(Id) FROM odata_read('" + base + "')");
        INFO((res->HasError() ? res->GetError() : std::string()));
        REQUIRE_FALSE(res->HasError());
        REQUIRE(duckdb_compat::ResultValue(*res, 0, 0).GetValue<int64_t>() == 4);
        REQUIRE(duckdb_compat::ResultValue(*res, 1, 0).GetValue<int32_t>() == 1);
        REQUIRE(duckdb_compat::ResultValue(*res, 2, 0).GetValue<int32_t>() == 4);
    }
}

TEST_CASE("Q2: Atom XML OData response fails loudly instead of silently returning page 1", "[q2_odata]") {
    ODataTestServer server;
    server.ServeMetadata("/atom/$metadata", V2_METADATA);
    server.OnPath("/atom/Items", CannedResponse{
        200,
        "application/atom+xml;type=feed;charset=utf-8",
        R"(<?xml version="1.0" encoding="utf-8"?><feed xmlns="http://www.w3.org/2005/Atom"><entry><id>1</id></entry><link rel="next" href="Items?$skiptoken=1"/></feed>)",
        {}
    });

    TestDatabase db;
    auto &con = db.Con();
    REQUIRE_FALSE(con.Query(ErplOdataLoadSql())->HasError());

    auto res = con.Query("SELECT * FROM odata_read('" + server.Url("/atom/Items") + "')");
    REQUIRE(res->HasError());
    REQUIRE(res->GetError().find("Unsupported OData content type") != std::string::npos);
}

TEST_CASE("Q2: ODataServiceClient caches fallback $metadata URL after HTTP 415 on V2 service root", "[q2_odata]") {
    ODataTestServer server;
    server.OnPath("/v2root/", CannedResponse::Json(R"({"error":"Unsupported media type"})", 415));
    server.ServeMetadata("/v2root/$metadata", V2_METADATA);

    erpl_odata::HttpParams params;
    params.url_encode = false;
    auto http = std::make_shared<erpl_odata::HttpSender>(params);
    erpl_web::ODataServiceClient svc(http, erpl_odata::HttpUrl(server.Url("/v2root/")));

    auto edmx = svc.GetMetadata();
    REQUIRE(edmx.GetVersion() == ODataVersion::V2);
    REQUIRE(svc.GetMetadataContextUrl() == server.Url("/v2root/$metadata"));
    REQUIRE(server.RequestsFor("/v2root/").size() == 1);
}
