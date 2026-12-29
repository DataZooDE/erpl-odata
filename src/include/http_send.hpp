#pragma once

// Every request of this extension goes out through HttpSender (or, for tokens, through oauth_tokens.hpp), over datazoo-http.

#include "erpl_odata_banner.hpp"
#include "http_types.hpp"

#include <chrono>
#include <mutex>

namespace erpl_odata
{

// The running query on this thread: it can stop a request, decides whether one is allowed at all, and has DuckDB's HTTP log.
//
// Open one in every callback of DuckDB that can send (InQuery below), never keep it longer. They nest: the end of an inner one,
// also by an exception, brings back the outer one. Without one a request is refused, so that a forgotten callback cannot skip the
// check of enable_external_access.
class QueryScope
{
public:
    explicit QueryScope(duckdb::ClientContext &context);
    // Of a catalog call; without a context the outer scope stays.
    explicit QueryScope(duckdb::CatalogTransaction &transaction);
    ~QueryScope();
    QueryScope(const QueryScope &) = delete;
    QueryScope &operator=(const QueryScope &) = delete;

    // Null outside of any.
    static duckdb::ClientContext *Current();

#ifdef ERPL_ODATA_TEST_SEAMS
    // For tests that call a client class directly.
    static void AllowRequestsWithoutQueryForTest(bool allow);
#endif

private:
    duckdb::ClientContext *outer;
    bool outer_skipped_secrets = false;
};

// While it lives, this thread's requests put back what the query has changed at a service. They are sent even if the query was
// cancelled, but each only for ten seconds.
class CleanUpScope
{
public:
    CleanUpScope();
    ~CleanUpScope();
    CleanUpScope(const CleanUpScope &) = delete;
    CleanUpScope &operator=(const CleanUpScope &) = delete;

private:
    const bool outer;
};

// In a handler: ends it with DuckDB's own error instead of `e` if the query was cancelled, whatever somebody made of that on the way.
void CheckCancelled(const std::exception &e);

namespace detail
{
template <class T>
constexpr bool HasContext = std::is_same_v<T, duckdb::ClientContext &> || std::is_same_v<T, duckdb::ExecutionContext &> ||
                            std::is_same_v<T, duckdb::ExpressionState &>;

template <class T>
void TakeContext(duckdb::ClientContext *&context, T &arg)
{
    if constexpr (std::is_same_v<T, duckdb::ClientContext>) {
        context = &arg;
    } else if constexpr (std::is_same_v<T, duckdb::ExecutionContext>) {
        context = &arg.client;
    } else if constexpr (std::is_same_v<T, duckdb::ExpressionState>) {
        context = &arg.GetContext();
    }
}

template <class SIGNATURE, SIGNATURE *FN> struct InQueryCall;
template <class RETURN, class... ARGS, RETURN (*FN)(ARGS...)>
struct InQueryCall<RETURN(ARGS...), FN> {
    static RETURN Call(ARGS... args) {
        static_assert((HasContext<ARGS> || ...), "a callback without a context cannot open a QueryScope");
        duckdb::ClientContext *context = nullptr;
        (TakeContext(context, args), ...);
        QueryScope scope(*context);
        try {
            return FN(std::forward<ARGS>(args)...);
        } catch (const std::exception &e) {
            CheckCancelled(e);
            throw;
        }
    }
};
} // namespace detail

// The callback of a registered function, in a QueryScope of the context it gets: InQuery<&Scan>.
template <auto FN>
constexpr auto InQuery = &detail::InQueryCall<std::remove_pointer_t<decltype(FN)>, FN>::Call;

// The same, and an error of it ends with where to report a problem.
#define ERPL_CALLBACK(FN) DATAZOO_GUARD(ERPL_ODATA_BANNER, (::erpl_odata::detail::InQueryCall<decltype(FN), &FN>::Call))

struct HttpParams {
    uint64_t timeout = 30000;  // ms, for connecting and for each wait on the line
    bool user_timeout = false; // the user has named it: a pause that the site asks for may not take longer either
    uint64_t deadline = 0;     // ms, for the request with everything it takes; 0: none
    bool url_encode = true;    // encode the path and rebuild the query; false: the URL is sent as it is
};

class HttpSender
{
public:
    HttpSender() = default;
    explicit HttpSender(const HttpParams &http_params) : http_params(http_params) { }

    // Follows up to 10 redirects; afterwards `request` is the one that was answered. A read is tried up to three times, anything
    // else only again if the server cannot have acted on it. Throws IOException without an answer, HTTPException after 408, 418,
    // 429, 503 and 504; every other status is an answer.
    std::unique_ptr<HttpResponse> SendRequest(HttpRequest &request) const;
    std::unique_ptr<HttpResponse> Get(const std::string &url) const;
    std::unique_ptr<HttpResponse> Head(const std::string &url) const;

private:
    HttpParams http_params;
};

// The path encoded, the query decoded and encoded again: what `url_encode` means. Byte for byte what DuckDB's httplib 0.53.1 did.
std::string EncodeTarget(const std::string &path_and_query);
std::string EncodeQueryPart(const std::string &text, bool space_as_plus);
// One part between two slashes of a path: also what would end it.
std::string EncodePathPart(const std::string &text);
std::string DecodeQueryPart(const std::string &text, bool plus_as_space);

// Waits; ends at once with DuckDB's own error when the query is cancelled.
void SleepInQuery(std::chrono::milliseconds time);
// The same for a lock that its owner keeps during requests.
std::unique_lock<std::mutex> LockInQuery(std::mutex &mutex);

// The message of `e`; what() of an exception of DuckDB is JSON.
std::string ReasonOf(const std::exception &e);
// `e` ended a write request: may it have had an effect all the same? No if it was not sent, or was refused.
bool MayHaveWritten(const std::exception &e);

// Validates and normalizes an exact HTTP(S) origin string for erpl_odata_allowed_origins.
// Accepts only scheme://host[:port] (http/https), with no userinfo, no wildcard, no path/query/fragment
// (including no trailing slash), no whitespace or control characters, and a valid port (1..65535, no
// leading zeros). Scheme and host are lowercased, default ports 80/443 are normalized, and IPv6 literals
// are validated and canonicalized keeping their brackets.
// Returns the canonical origin on success, or an empty string with `error` populated on failure.
std::string NormalizeAllowedOrigin(const std::string &raw, std::string &error);

// True when enable_external_access is explicitly set to false in `context`.
bool ExternalAccessDisabled(duckdb::ClientContext &context);

// Returns true if persistent secret lookup already failed with a disabled-filesystem PermissionException
// on this DatabaseInstance (avoiding DuckDB v1.5.x's half-initialized SecretManager throwing
// "Secret Storage with name 'memory' already registered!" on subsequent calls).
bool PersistentSecretsMarkedUnavailable(duckdb::ClientContext &context);

// True when a DuckDB PermissionException came from persistent-secret filesystem access
// (mentioning .duckdb_secret) while enable_external_access is false, so automatic secret lookups
// can continue without authentication instead of aborting an allowed or origin-checked request.
bool IsDisabledPersistentSecretError(duckdb::ClientContext &context, const duckdb::PermissionException &e);

// Records that persistent secret lookup was skipped during the current query and logs a warning
// through both DuckDB's logger and ERPL tracing.
void NotePersistentSecretsSkipped(duckdb::ClientContext &context, const std::string &cause);

// Returns a user-facing hint (with leading space) when persistent secrets were skipped in the
// current QueryScope, or an empty string otherwise.
std::string PersistentSecretsSkippedHint();

// Process-wide, like DuckDB's settings behind them. Read for every request, so a catalog that is already attached sees a change.
struct TlsSettings {
    std::string ca_cert_file; // PEM, trusted instead of the system's store; empty: SSL_CERT_FILE, then the system's
    bool verify_server = true;

    static TlsSettings Get();
    static void SetCaCertFile(const std::string &path);
    static void SetVerifyServer(bool verify);
};

} // namespace erpl_odata

namespace erpl_web
{
using erpl_odata::CheckCancelled;
using erpl_odata::CleanUpScope;
using erpl_odata::HttpParams;
using erpl_odata::HttpSender;
using erpl_odata::InQuery;
using erpl_odata::LockInQuery;
using erpl_odata::MayHaveWritten;
using erpl_odata::QueryScope;
using erpl_odata::ReasonOf;
using erpl_odata::SleepInQuery;
using erpl_odata::TlsSettings;
} // namespace erpl_web
