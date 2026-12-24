#include "catch.hpp"

#include "graph_client.hpp"
#include "test_database.hpp"
#include "test_extension_load_sql.hpp"

#include "../../datazoo-http/test/transport/site.hpp"

#include <csignal>
#include <filesystem>
#include <fstream>

// A server that resets the TLS connection while a large write arrives. OpenSSL then writes into a dead socket, which raises SIGPIPE;
// DuckDB does not handle that signal, so it would end the whole process.

using erpl_web::GraphClient;

namespace {
#ifndef _WIN32
std::atomic<int> signals {0};

struct CountSignals {
    CountSignals() {
        signals = 0;
        struct sigaction count = {};
        count.sa_handler = [](int) { signals++; };
        sigaction(SIGPIPE, &count, &before);
    }
    ~CountSignals() {
        sigaction(SIGPIPE, &before, nullptr);
    }
    struct sigaction before;
};
#endif

struct BaseUrl {
    explicit BaseUrl(const std::string &url) {
        GraphClient::SetLoopbackBaseUrlForTest(url);
    }
    ~BaseUrl() {
        GraphClient::SetLoopbackBaseUrlForTest("");
    }
};
} // namespace

TEST_CASE("A broken TLS connection during a Graph write is an error", "[graph][tls]") {
    const site::Authority authority("test authority");
    const auto certificate = authority.Issue("localhost", "IP:127.0.0.1");
    site::Options options;
    options.tls = &certificate;
    site::Site server(options, [](site::Peer &peer) {
        site::Asked asked;
        peer.Next(asked, false);
        peer.Reset();
    });
    const auto ca_file = std::filesystem::temp_directory_path() / ("erpl_graph_ca_" + std::to_string(server.port) + ".pem");
    std::ofstream(ca_file) << authority.Cert();

    erpl_web::test_support::TestDatabase database;
    database.Con().Query(ErplOdataLoadSql());
    REQUIRE_FALSE(database.Con().Query("SET erpl_ca_cert_file = '" + ca_file.generic_string() + "'")->HasError());
    BaseUrl base(server.Url("/v1.0", "127.0.0.1"));
#ifndef _WIN32
    CountSignals count;
#endif
    GraphClient client(nullptr, "GRAPH_TEST");
    const std::string body(3000000, 'x');
    for (int run = 0; run < 10; run++) {
        CHECK_THROWS_WITH(client.Post(GraphClient::BaseUrl() + "/x", body), Catch::Contains("connection error for HTTP POST to"));
    }
#ifndef _WIN32
    CHECK(signals == 0);
#endif
    CHECK(server.connections == 10); // a write that may have arrived is not sent again
    REQUIRE_FALSE(database.Con().Query("RESET erpl_ca_cert_file")->HasError());
    std::filesystem::remove(ca_file);
}
