#pragma once

// Microsoft's login and Graph on the loopback interface, and a DuckDB with a secret for them. Nothing here says how Microsoft behaves.

#include "catch.hpp"

#include "graph_client.hpp"
#include "microsoft_entra_secret.hpp"
#include "odata_test_server.hpp"
#include "test_database.hpp"
#include "test_extension_load_sql.hpp"

#include <atomic>
#include <chrono>
#include <string>
#include <vector>

namespace erpl_web {
namespace test_support {

inline const char *const kTokens = "/pauses/oauth2/v2.0/token";
inline const char *const kItems = "/v1.0/sites/h,1,2/lists/11111111-2222-3333-4444-555555555555/items";
inline const std::string kWorkbook = "/v1.0/me/drive/root:/round5-test.xlsx:/workbook";

//! Microsoft's login and Graph, on this computer.
class Office {
public:
    ODataTestServer server;
    Office() {
        MicrosoftEntraTokenManager::SetLoopbackLoginUrlForTest(server.BaseUrl());
        GraphClient::SetLoopbackBaseUrlForTest(server.Url("/v1.0"));
        std::vector<CannedResponse> tokens;
        for (int i = 1; i <= 9; i++) {
            tokens.push_back(CannedResponse::Json(R"({"access_token":"at-)" + std::to_string(i) + R"(","expires_in":3600})"));
        }
        server.OnPathSequence(kTokens, tokens);
        REQUIRE_FALSE(Con().Query(ErplOdataLoadSql())->HasError());
        CreateSecret();
    }
    ~Office() {
        GraphClient::SetLoopbackBaseUrlForTest("");
        MicrosoftEntraTokenManager::SetLoopbackLoginUrlForTest("");
    }
    duckdb::Connection &Con() { return db.Con(); }
    //! Another login for each test case, as the tokens of a login outlive the database.
    void CreateSecret() {
        static std::atomic<int> number {0};
        if (id.empty()) {
            id = "pauses-" + std::to_string(++number);
        }
        CHECK(Run("CREATE OR REPLACE SECRET g (TYPE microsoft_graph, PROVIDER client_credentials, tenant_id 'pauses', client_id '" + id +
                  "', client_secret 's')") == "ok");
    }
    std::string Run(const std::string &sql) {
        const auto start = std::chrono::steady_clock::now();
        auto result = Con().Query(sql);
        took = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
        return result->HasError() ? result->GetError() : "ok";
    }
    size_t Tokens() { return server.RequestsFor(kTokens).size(); }
    long long took = 0;

private:
    TestDatabase db;
    std::string id;
};

inline bool Contains(const std::string &text, const std::string &part) {
    return text.find(part) != std::string::npos;
}

} // namespace test_support
} // namespace erpl_web
