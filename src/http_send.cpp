#include "http_wire.hpp"
#include "sap_sessions.hpp"

#include "erpl_odata_banner.hpp"
#include "odata_url_helpers.hpp"
#include "tracing.hpp"

#include "datazoo/http/httplib_transport.hpp"
#include "datazoo/http_duckdb/query.hpp"
#include "datazoo/oauth2/provider.hpp"
#include "duckdb_compat.hpp"
#include "duckdb_compat/logging.hpp"

#include "duckdb/common/error_data.hpp"
#include "duckdb/common/exception/http_exception.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/main/secret/secret_manager.hpp"
#include "duckdb/storage/object_cache.hpp"

#include <openssl/bio.h>
#include <openssl/err.h>

#include <atomic>
#include <cstdlib>
#include <map>
#include <mutex>
#include <thread>
#include <unordered_map>
#ifndef _WIN32
#include <arpa/inet.h>
#include <pthread.h>
#else
#include <ws2tcpip.h>
#endif

namespace erpl_odata
{

namespace
{
constexpr int MAX_REDIRECTS = 10;
constexpr std::chrono::minutes TRANSPORT_AGE {5}; // a changed system trust store is noticed then
constexpr size_t MAX_TRANSPORTS = 16;
constexpr size_t MAX_ANSWER_BYTES = size_t(4) << 30; // the longest string of DuckDB
constexpr std::chrono::seconds CLEAN_UP_TIME {10};
constexpr uint32_t REQUESTS_AT_A_TIME = 1000;        // of one login to one site: no limit until it throttles

thread_local duckdb::ClientContext *current_query = nullptr;
thread_local bool current_query_skipped_persistent_secrets = false;
thread_local bool cleaning_up = false;
std::atomic<bool> without_query {false}; // tests only

std::chrono::milliseconds Milliseconds(uint64_t value)
{
    constexpr uint64_t DAY = 24ULL * 60 * 60 * 1000;
    return std::chrono::milliseconds(std::min(std::max<uint64_t>(value, 1), DAY));
}

std::mutex tls_lock;

TlsSettings &Tls()
{
    static TlsSettings settings;
    return settings;
}

// What the requests of this process share: transports with their open connections, the governors, and the sessions in SAP systems.
class Wire
{
public:
    // Never destroyed: OpenSSL may be gone before static destructors run. A forked child gets its own, because it must neither use
    // the parent's connections nor wait for a lock that another thread held at that moment.
    static Wire &Get()
    {
        static std::atomic<Wire *> wire {nullptr};
        static std::once_flag once;
        std::call_once(once, [] {
            wire = new Wire();
#ifndef _WIN32
            pthread_atfork(nullptr, nullptr, [] { wire = new Wire(); });
#endif
        });
        return *wire.load();
    }

    http::Governors governors {REQUESTS_AT_A_TIME};
    SapSessions sap_sessions;

    // A pool of its own for each: a connection keeps the time-outs it was opened with.
    void TransportOf(const http::TransportConfig &config, Way &way)
    {
        const auto key = std::to_string(config.connect_timeout.count()) + "|" + std::to_string(config.verify_server) + "|" + config.ca_pem;
        const auto now = std::chrono::steady_clock::now();
        std::lock_guard<std::mutex> guard(lock);
        auto oldest = transports.end();
        for (auto it = transports.begin(); it != transports.end();) {
            if (now - it->second.made > TRANSPORT_AGE) {
                it = transports.erase(it);
                continue;
            }
            if (oldest == transports.end() || it->second.made < oldest->second.made) {
                oldest = it;
            }
            ++it;
        }
        auto found = transports.find(key);
        if (found == transports.end()) {
            Entry entry {std::make_shared<http::HttplibTransport>(config), std::make_shared<http::ConnectionPool>(), now};
            if (transports.size() >= MAX_TRANSPORTS) {
                transports.erase(oldest);
            }
            found = transports.emplace(key, std::move(entry)).first;
        }
        way.transport = found->second.transport;
        way.pool = found->second.pool;
    }

private:
    struct Entry {
        std::shared_ptr<http::Transport> transport;
        std::shared_ptr<http::ConnectionPool> pool;
        http::TimePoint made;
    };
    std::mutex lock;
    std::map<std::string, Entry> transports;
};

// The certificates to trust, or empty for the system's. Opened by OpenSSL, so that a path means what it always meant.
std::string TrustedCertificates(std::string path)
{
#ifndef _WIN32
    if (path.empty()) {
        const auto *from_environment = std::getenv("SSL_CERT_FILE");
        path = from_environment ? from_environment : "";
    }
#endif
    if (path.empty()) {
        return {};
    }
    ERPL_TRACE_DEBUG("HTTP_TLS", "Using CA bundle: " + path);
    std::string pem;
    std::unique_ptr<BIO, decltype(&BIO_free)> file(BIO_new_file(path.c_str(), "rb"), BIO_free);
    char buffer[16384];
    for (int n; file && (n = BIO_read(file.get(), buffer, sizeof(buffer))) > 0;) {
        pem.append(buffer, static_cast<size_t>(n));
    }
    ERR_clear_error();
    if (pem.empty()) {
        throw std::invalid_argument("the CA file cannot be read");
    }
    return pem;
}

std::string RequestIdentity(const std::string &login)
{
    datazoo::oauth2::LoginParts parts;
    parts.provider = "request";
    parts.login = login;
    return LoginIdentity(parts);
}

// Whom a request is for: a hash of every header that carries a login, or empty.
std::string LoginOf(const HttpRequest &request)
{
    std::string login;
    for (const auto &header : request.headers) {
        if (IsCredentialHeaderName(header.first)) {
            login += ToLower(header.first) + ":" + header.second + "\n";
        }
    }
    return login.empty() ? login : RequestIdentity(login);
}

// The login of one request, for its origin only.
class RequestLogin : public http::Authenticator
{
public:
    RequestLogin(http::Origin origin, std::string value, std::shared_ptr<TokenSource> tokens)
        : origin(std::move(origin)), value(std::move(value)), tokens(std::move(tokens)) { }
    const http::Origin &For() const override { return origin; }
    std::string Authorization(const std::string &rejected, const http::Canceller &) override
    {
        return tokens ? BEARER + tokens->Token(rejected.empty() ? rejected : rejected.substr(BEARER.size())) : value;
    }
    std::string Identity() const override { return RequestIdentity(value); }
    static inline const std::string BEARER = "Bearer ";

private:
    http::Origin origin;
    std::string value;
    std::shared_ptr<TokenSource> tokens;
};

// What an answer means for a repeat and for the other requests of the login.
http::Judgement Judge(const http::Attempt &answered)
{
    switch (answered.response.status) {
    case 401:
        return {http::Verdict::REFUSED, false}; // so that a write, too, goes on with a new token
    case 408:
        return {http::Verdict::FAILED, false};
    case 503: // a service that is down says 503 as well: only one that names a time asks everybody to wait
        return {http::Verdict::FAILED, !answered.response.Header("retry-after").empty()};
    default:
        return http::JudgeByStatus(answered);
    }
}

const char *const REQUEST_SENT = "request_sent"; // in the extra info of an exception

std::unordered_map<std::string, std::string> SentInfo(const http::Attempt &attempt)
{
    return {{REQUEST_SENT, attempt.sent == http::Sent::NO ? "no" : "maybe"}};
}

// How a request ended without an answer, in our own words. Empty: only the library has some.
std::string KindOfFailure(const http::Attempt &a)
{
    const auto starts = [&](const char *text) { return duckdb::StringUtil::StartsWith(a.error, text); };
    switch (a.failure) {
    case http::Failure::RESOLVE:
    case http::Failure::CONNECT:
        return duckdb::StringUtil::EndsWith(a.error, "no answer in time") ? "Connection timed out error"
                                                                          : "Could not establish connection error";
    case http::Failure::TLS:
        return starts("the certificate is not for ") ? "SSL server hostname verification failed error"
               : starts("the certificate of ")       ? "SSL server verification failed error"
                                                     : "SSL connection failed error";
    case http::Failure::SEND:
        return "Failed to write connection error";
    case http::Failure::RECEIVE:
        return "Failed to read connection error";
    case http::Failure::DEADLINE:
        return "HTTP request timed out";
    default:
        return "";
    }
}

int HexDigit(char c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

void AppendPercent(std::string &out, char c)
{
    static const char digits[] = "0123456789ABCDEF";
    const auto byte = static_cast<unsigned char>(c);
    out += '%';
    out += digits[byte >> 4];
    out += digits[byte & 15];
}

std::string SqlText(const std::string &text)
{
    return "'" + duckdb::StringUtil::Replace(text, "'", "''") + "'";
}

// A statement that sends the same request, to isolate a problem, and what it consists of. Without secrets.
void TraceRequest(const HttpRequest &request, const std::string &target, bool url_encode)
{
    if (!erpl_web::ErplTracer::Instance().IsEnabled()) {
        return;
    }
    std::string headers;
    for (const auto &header : request.headers) {
        headers += (headers.empty() ? "" : ", ") + SqlText(header.first) + ": " + SqlText(RedactHeaderValue(header.first, header.second));
    }
    const auto body = RedactBody(request.content);
    const bool read = request.method == HttpMethod::GET || request.method == HttpMethod::HEAD;
    ERPL_TRACE_INFO("HTTP_REQUEST_REPRO",
                    "Reproduce with: SELECT * FROM http_" + duckdb::StringUtil::Lower(request.method.ToString()) + "(" +
                        SqlText(request.url.ToSchemeHostAndPort() + request.url.ToPathQuery()) +
                        (read ? "" : ", " + SqlText(body) + ", " + SqlText(request.content_type)) + ", headers := MAP{" + headers +
                        "}, url_encode := " + (url_encode ? "true" : "false") + ");");
    ERPL_TRACE_INFO("HTTP_REQUEST", "Executing " + request.method.ToString() + " request to: " + target);
    ERPL_TRACE_DEBUG("HTTP_REQUEST", "Request headers:");
    for (const auto &header : request.headers) {
        ERPL_TRACE_DEBUG("HTTP_REQUEST", "  " + header.first + ": " + RedactHeaderValue(header.first, header.second));
    }
    if (!request.content.empty()) {
        ERPL_TRACE_DEBUG("HTTP_REQUEST", "Request content (" + std::to_string(request.content.size()) + " bytes): " + body);
        ERPL_TRACE_DEBUG("HTTP_REQUEST", "Content-Type: " + request.content_type);
    }
}

void TraceResponse(const HttpResponse &response)
{
    if (!erpl_web::ErplTracer::Instance().IsEnabled()) {
        return;
    }
    ERPL_TRACE_INFO("HTTP_RESPONSE", "Response status: " + std::to_string(response.code));
    ERPL_TRACE_DEBUG("HTTP_RESPONSE", "Response headers:");
    for (const auto &header : response.headers) {
        ERPL_TRACE_DEBUG("HTTP_RESPONSE", "  " + header.first + ": " + RedactHeaderValue(header.first, header.second));
    }
    ERPL_TRACE_DEBUG("HTTP_RESPONSE", "Response body (" + std::to_string(response.content.size()) + " bytes)");
    // Cut before it is redacted: only what is traced needs that.
    constexpr size_t MAX_TRACED_BODY_CHARS = 1000;
    if (!response.content.empty()) {
        const bool truncated = response.content.size() > MAX_TRACED_BODY_CHARS;
        ERPL_TRACE_DEBUG("HTTP_RESPONSE", std::string("Response body") + (truncated ? " (truncated)" : "") + ": " +
                                              RedactBody(response.content.substr(0, MAX_TRACED_BODY_CHARS)) + (truncated ? "..." : ""));
    }
}

http::Request ToWire(const HttpRequest &request, const http::Url &url, std::string &authorization)
{
    auto out = http::Request::Make(request.method.ToString(), url);
    const bool read = request.method == HttpMethod::GET || request.method == HttpMethod::HEAD;
    for (const auto &header : request.headers) {
        const auto name = ToLower(header.first);
        if (name == "authorization") {
            authorization = header.second;
        } else if (name == "host") {
            out.host = header.second;
        } else if (name != "connection" && name != "content-length" && name != "transfer-encoding" && name != "content-type") {
            out.headers.push_back(header); // the others belong to the transport, and the content type has a field of its own
        }
    }
    if (request.headers.count("Accept") == 0) {
        out.headers.emplace_back("Accept", "*/*");
    }
    if (!read) {
        out.body = request.content;
        out.content_type = request.content_type;
    }
    if (request.only_reads) {
        out.repeat = http::Repeat::SAFE;
    }
    out.max_body_bytes = MAX_ANSWER_BYTES;
    return out;
}

std::unique_ptr<HttpResponse> FromWire(const HttpRequest &request, http::Response &response)
{
    auto out = std::make_unique<HttpResponse>(request.method, request.url, response.status, std::string(), std::move(response.body));
    for (size_t i = 0; i < response.headers.size(); i++) {
        out->headers.emplace(response.names[i], response.headers[i].second);
    }
    const auto content_type = out->headers.find("Content-Type");
    if (content_type != out->headers.end()) {
        out->content_type = content_type->second;
    }
    return out;
}

// The next request of a redirect. False: the answer has no address to go to.
bool FollowRedirect(HttpRequest &request, const HttpResponse &response)
{
    const auto location = response.headers.find("Location");
    if (location == response.headers.end()) {
        return false;
    }
    const auto next = HttpUrl::MergeWithBaseUrlIfRelative(request.url, location->second);
    // Can it be sent? A target with a line break would end the request line and begin a header. Refused, not repaired: what an
    // address means that cannot be sent as it is, nobody can tell.
    if (!next.IsWireSafeTarget()) {
        throw duckdb::IOException("Refusing to follow a redirect to a URL that cannot be sent intact: '%s'. The Location header "
                                  "contained a control character or a raw space.",
                                  erpl_web::SummariseUrlForMessage(next.ToString()));
    }
    // May the login go along? Only to the same scheme, host and port.
    if (!request.url.IsSameOrigin(next)) {
        for (auto it = request.headers.begin(); it != request.headers.end();) {
            it = IsCredentialHeaderName(it->first) || ToLower(it->first) == "host" ? request.headers.erase(it) : it + 1;
        }
        ERPL_TRACE_DEBUG("HTTP_CLIENT", "Cross-origin redirect - removed sensitive headers");
    }
    ERPL_TRACE_DEBUG("HTTP_CLIENT", "Following redirect to: " + next.ToString());
    request.url = next;
    if (response.code <= 303 && request.method != HttpMethod::GET && request.method != HttpMethod::HEAD) {
        request.method = HttpMethod::GET; // 307 and 308 keep the method
        request.content.clear();
        request.content_type.clear();
    }
    return true;
}
} // namespace

// ----------------------------------------------------------------------

QueryScope::QueryScope(duckdb::ClientContext &context)
    : outer(current_query), outer_skipped_secrets(current_query_skipped_persistent_secrets)
{
    if (outer != &context) {
        current_query_skipped_persistent_secrets = false;
    }
    current_query = &context;
}

QueryScope::QueryScope(duckdb::CatalogTransaction &transaction)
    : outer(current_query), outer_skipped_secrets(current_query_skipped_persistent_secrets)
{
    if (transaction.context) {
        if (outer != transaction.context.get()) {
            current_query_skipped_persistent_secrets = false;
        }
        current_query = transaction.context.get();
    }
}

QueryScope::~QueryScope()
{
    current_query = outer;
    current_query_skipped_persistent_secrets = outer_skipped_secrets;
}

CleanUpScope::CleanUpScope() : outer(cleaning_up)
{
    cleaning_up = true;
}

CleanUpScope::~CleanUpScope()
{
    cleaning_up = outer;
}

duckdb::ClientContext *QueryScope::Current()
{
    return current_query;
}

#ifdef ERPL_ODATA_TEST_SEAMS
void QueryScope::AllowRequestsWithoutQueryForTest(bool allow)
{
    without_query = allow;
}
#endif

void SleepInQuery(std::chrono::milliseconds time)
{
    const auto end = std::chrono::steady_clock::now() + time;
    for (auto now = std::chrono::steady_clock::now(); now < end; now = std::chrono::steady_clock::now()) {
        if (current_query) {
            http::QueryCanceller(*current_query).Check();
        }
        std::this_thread::sleep_for(std::min<std::chrono::steady_clock::duration>(end - now, std::chrono::milliseconds(10)));
    }
}

std::unique_lock<std::mutex> LockInQuery(std::mutex &mutex)
{
    std::unique_lock<std::mutex> lock(mutex, std::try_to_lock);
    while (!lock.owns_lock()) {
        SleepInQuery(std::chrono::milliseconds(2));
        lock.try_lock();
    }
    return lock;
}

std::string ReasonOf(const std::exception &e)
{
    return duckdb::ErrorData(e).RawMessage();
}

bool MayHaveWritten(const std::exception &e)
{
    const auto info = duckdb::ErrorData(e).ExtraInfo();
    const auto sent = info.find(REQUEST_SENT);
    const auto status = info.find("status_code");
    return (sent != info.end() && sent->second == "maybe") || (status != info.end() && status->second[0] == '5');
}

void CheckCancelled(const std::exception &e)
{
    if (duckdb::ErrorData(e).Type() == duckdb::ExceptionType::INTERRUPT) {
        throw;
    }
    if (current_query) {
        http::QueryCanceller(*current_query).Check();
    }
}

// ----------------------------------------------------------------------

TlsSettings TlsSettings::Get()
{
    std::lock_guard<std::mutex> guard(tls_lock);
    return Tls();
}

void TlsSettings::SetCaCertFile(const std::string &path)
{
    {
        std::lock_guard<std::mutex> guard(tls_lock);
        Tls().ca_cert_file = path;
    }
    ERPL_TRACE_INFO("HTTP_TLS", path.empty() ? std::string("Trusted CA bundle cleared, falling back to the platform trust store")
                                             : "Trusted CA bundle set to: " + path);
}

void TlsSettings::SetVerifyServer(bool verify)
{
    {
        std::lock_guard<std::mutex> guard(tls_lock);
        if (Tls().verify_server == verify) {
            return;
        }
        Tls().verify_server = verify;
    }
    if (verify) {
        ERPL_TRACE_INFO("HTTP_TLS", "TLS server certificate verification ENABLED (secure default restored)");
    } else {
        ERPL_TRACE_WARN("HTTP_TLS",
                        "*** INSECURE *** TLS server certificate verification has been DISABLED for all HTTPS "
                        "requests. Every OAuth2 token, credential and data payload sent from this session can be "
                        "read and modified by an on-path attacker. Prefer setting a trusted CA bundle instead.");
    }
}

// ----------------------------------------------------------------------

std::string NormalizeAllowedOrigin(const std::string &raw, std::string &error)
{
    error.clear();
    if (raw.empty()) {
        error = "origin cannot be empty";
        return {};
    }
    for (unsigned char c : raw) {
        if (c <= 0x20 || c == 0x7f) {
            error = "origin must not contain whitespace or control characters";
            return {};
        }
    }
    const auto scheme_end = raw.find("://");
    if (scheme_end == std::string::npos) {
        error = "origin must use http:// or https://";
        return {};
    }
    const auto scheme = ToLower(raw.substr(0, scheme_end));
    if (scheme != "http" && scheme != "https") {
        error = "origin scheme must be http or https";
        return {};
    }
    const auto authority = raw.substr(scheme_end + 3);
    if (authority.empty()) {
        error = "origin has no host";
        return {};
    }
    for (char c : authority) {
        if (c == '/' || c == '?' || c == '#' || c == '@' || c == '*' || c == '\\' || c == ',' || c == ';') {
            error = "origin must be exactly scheme://host[:port] with no userinfo, wildcard, path, query, or fragment";
            return {};
        }
    }

    std::string host;
    std::string port_str;
    bool has_port = false;
    if (authority[0] == '[') {
        const auto close = authority.find(']');
        if (close == std::string::npos || close == 1) {
            error = "invalid IPv6 host in origin";
            return {};
        }
        const auto inner = authority.substr(1, close - 1);
        if (inner.find('%') != std::string::npos) {
            error = "IPv6 zone identifiers are not allowed in origins";
            return {};
        }
        unsigned char addr[16];
        if (inet_pton(AF_INET6, inner.c_str(), addr) != 1) {
            error = "invalid IPv6 address in origin";
            return {};
        }
        char canonical_ip[INET6_ADDRSTRLEN];
        if (!inet_ntop(AF_INET6, addr, canonical_ip, sizeof(canonical_ip))) {
            error = "failed to canonicalize IPv6 address in origin";
            return {};
        }
        host = std::string("[") + ToLower(std::string(canonical_ip)) + "]";
        if (close + 1 < authority.size()) {
            if (authority[close + 1] != ':') {
                error = "invalid characters after IPv6 host in origin";
                return {};
            }
            has_port = true;
            port_str = authority.substr(close + 2);
        }
    } else {
        const auto colon = authority.find(':');
        has_port = (colon != std::string::npos);
        host = ToLower(authority.substr(0, colon));
        port_str = has_port ? authority.substr(colon + 1) : std::string();
        if (host.empty()) {
            error = "origin has no host";
            return {};
        }
        if (host.front() == '.' || host.back() == '.' || host.find("..") != std::string::npos) {
            error = "invalid host in origin";
            return {};
        }
        for (char c : host) {
            if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_')) {
                error = "host contains an invalid character";
                return {};
            }
        }
    }

    const int default_port = (scheme == "https") ? 443 : 80;
    int port = default_port;
    if (has_port) {
        if (port_str.empty() || port_str.size() > 5 || port_str[0] == '0' ||
            port_str.find_first_not_of("0123456789") != std::string::npos) {
            error = "port must be a decimal number from 1 to 65535 without leading zeros";
            return {};
        }
        port = std::stoi(port_str);
        if (port < 1 || port > 65535) {
            error = "port must be a number from 1 to 65535";
            return {};
        }
    }

    std::string normalized = scheme + "://" + host;
    if (port != default_port) {
        normalized += ":" + std::to_string(port);
    }
    try {
        (void)http::ParseUrl(normalized);
    } catch (const std::invalid_argument &e) {
        error = e.what();
        return {};
    }
    return normalized;
}

bool ExternalAccessDisabled(duckdb::ClientContext &context)
{
    duckdb::Value value;
    return duckdb_compat::TryGetContextSetting(context, "enable_external_access", value) && !value.IsNull() &&
           !value.GetValue<bool>();
}

namespace {
class PersistentSecretsUnavailableEntry : public duckdb::ObjectCacheEntry {
public:
    static std::string ObjectType() { return "erpl_odata_persistent_secrets_unavailable"; }
    std::string GetObjectType() override { return ObjectType(); }
    virtual duckdb::optional_idx GetEstimatedCacheMemory() const { return duckdb::optional_idx(); }
};
} // namespace

bool PersistentSecretsMarkedUnavailable(duckdb::ClientContext &context)
{
    auto &db = duckdb::DatabaseInstance::GetDatabase(context);
    return db.GetObjectCache().Get<PersistentSecretsUnavailableEntry>(PersistentSecretsUnavailableEntry::ObjectType()) !=
           nullptr;
}

bool IsDisabledPersistentSecretError(duckdb::ClientContext &context, const duckdb::PermissionException &e)
{
    if (!ExternalAccessDisabled(context)) {
        return false;
    }
    const auto msg = ReasonOf(e);
    const bool is_fs_denied = msg.find("file system operations are disabled") != std::string::npos ||
                              msg.find("Cannot access file") != std::string::npos ||
                              msg.find("Cannot access directory") != std::string::npos;
    if (!is_fs_denied) {
        return false;
    }
    if (msg.find(".duckdb_secret") != std::string::npos) {
        return true;
    }
    const auto secret_path = duckdb::SecretManager::Get(context).PersistentSecretPath();
    if (secret_path.empty()) {
        return false;
    }
    const auto expanded_secret_path = duckdb::FileSystem::ExpandPath(secret_path, nullptr);
    return msg.find(secret_path) != std::string::npos ||
           (!expanded_secret_path.empty() && msg.find(expanded_secret_path) != std::string::npos);
}

void NotePersistentSecretsSkipped(duckdb::ClientContext &context, const std::string &cause)
{
    auto &db = duckdb::DatabaseInstance::GetDatabase(context);
    db.GetObjectCache().GetOrCreate<PersistentSecretsUnavailableEntry>(PersistentSecretsUnavailableEntry::ObjectType());
    current_query_skipped_persistent_secrets = true;
    const std::string message =
        "erpl_odata: persistent secrets could not be read while enable_external_access is false; "
        "continuing without automatic HTTP authentication. To use automatic HTTP secrets, set "
        "allow_persistent_secrets = false before creating temporary secrets, or add secret_directory "
        "to allowed_directories before disabling external access. Cause: " +
        cause;
    DUCKDB_LOG_WARNING(context, message);
    ERPL_TRACE_WARN("HTTP_AUTH", message);
}

std::string PersistentSecretsSkippedHint()
{
    if (!current_query_skipped_persistent_secrets) {
        return {};
    }
    return " Note: persistent secrets could not be read while enable_external_access is false, so this "
           "request was sent without automatic HTTP authentication. Set allow_persistent_secrets = false "
           "before creating temporary secrets, or add secret_directory to allowed_directories before "
           "disabling external access.";
}

void RequireAccessTo(const http::Origin &origin)
{
    if (current_query) {
        if (!ExternalAccessDisabled(*current_query)) {
            return;
        }
        std::string req_error;
        const auto canonical_request = NormalizeAllowedOrigin(origin.Base(), req_error);
        duckdb::Value allowed_value;
        bool has_allowlist = false;
        if (duckdb_compat::TryGetContextSetting(*current_query, "erpl_odata_allowed_origins", allowed_value) &&
            !allowed_value.IsNull() && allowed_value.type().id() == duckdb::LogicalTypeId::LIST) {
            const auto &entries = duckdb::ListValue::GetChildren(allowed_value);
            has_allowlist = !entries.empty();
            if (!canonical_request.empty()) {
                for (const auto &entry : entries) {
                    if (entry.IsNull() || entry.type().id() != duckdb::LogicalTypeId::VARCHAR) {
                        continue; // fail closed on malformed entry
                    }
                    std::string entry_error;
                    const auto canonical_entry = NormalizeAllowedOrigin(entry.GetValue<std::string>(), entry_error);
                    if (!canonical_entry.empty() && canonical_entry == canonical_request) {
                        return;
                    }
                }
            }
        }
        if (has_allowlist) {
            throw duckdb::PermissionException(
                "%s cannot be reached: enable_external_access is false in this session (origin '%s' is not in erpl_odata_allowed_origins)",
                origin.host, canonical_request.empty() ? origin.Base() : canonical_request);
        }
        http::RequireExternalAccess(*current_query, origin.host + " cannot be reached");
    } else if (!without_query) {
        throw duckdb::IOException("%s was not asked: the request does not belong to a query. This is a bug in erpl_odata", origin.host);
    }
}

Way OpenWay(const http::Origin &origin, const std::string &login, const HttpParams &params, const std::string &asked)
{
    RequireAccessTo(origin);
    Way way;
    http::TransportConfig config;
    config.connect_timeout = Milliseconds(params.timeout);
    config.read_timeout = config.connect_timeout;
    config.user_agent = std::string("erpl-odata/") + ERPL_ODATA_BANNER.version;
    try {
        if (origin.Secure()) {
            const auto tls = TlsSettings::Get();
            config.verify_server = tls.verify_server;
            config.ca_pem = TrustedCertificates(tls.ca_cert_file);
            if (!tls.verify_server) {
                ERPL_TRACE_WARN("HTTP_TLS", "*** INSECURE *** Sending request to " + origin.Base() +
                                                " with TLS server certificate verification DISABLED - this connection is not "
                                                "authenticated and can be intercepted.");
            }
        }
        Wire::Get().TransportOf(config, way);
    } catch (const std::invalid_argument &) {
        throw duckdb::IOException("SSL certificate loading failed error for %s", asked);
    }
    way.governor = &Wire::Get().governors.Of(origin, login);
    way.policy.max_retries = 2;
    way.policy.first_delay = std::chrono::milliseconds(100);
    way.policy.judge = Judge;
    way.policy.at_once = cleaning_up;
    if (params.user_timeout) {
        way.policy.longest_wait = config.read_timeout;
    }
    way.canceller = QueryStops();
    if (current_query) {
        auto &context = *current_query;
        way.policy.observe = [&context](const http::Request &request, const http::Attempt &attempt) {
            http::LogAttempt(duckdb::Logger::Get(context), nullptr, request, attempt);
        };
    }
    if (params.deadline > 0) {
        way.canceller.deadline = std::chrono::steady_clock::now() + Milliseconds(params.deadline);
    }
    return way;
}

bool IsBusyStatus(int status)
{
    return status == 408 || status == 418 || status == 429 || status == 503 || status == 504;
}

std::string NoAnswer(const http::Attempt &attempt, const std::string &asked)
{
    const auto kind = KindOfFailure(attempt);
    return kind.empty() ? attempt.error + " for " + asked : kind + " for " + asked + ": " + attempt.error;
}

http::Canceller QueryStops()
{
    if (cleaning_up) {
        http::Canceller only_time;
        only_time.deadline = std::chrono::steady_clock::now() + CLEAN_UP_TIME;
        return only_time;
    }
    return current_query ? http::QueryCanceller(*current_query).Get() : http::Canceller();
}

void ThrowCancelled()
{
    if (current_query) {
        http::QueryCanceller(*current_query).Check();
    }
    throw duckdb::InterruptException();
}

std::string EncodeQueryPart(const std::string &text, bool space_as_plus)
{
    std::string out;
    for (const char c : text) {
        if (c == ' ') {
            out += space_as_plus ? "+" : "%20";
        } else if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c == '+' && !space_as_plus) ||
                   (c != '\0' && std::string("-._~!$'()*,;:@/?").find(c) != std::string::npos)) {
            out += c;
        } else {
            AppendPercent(out, c);
        }
    }
    return out;
}

std::string EncodePathPart(const std::string &text)
{
    std::string out;
    for (const char c : text) {
        if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c != '\0' && std::string("-._~!$'()*,;:@").find(c) != std::string::npos)) {
            out += c;
        } else {
            AppendPercent(out, c);
        }
    }
    return out;
}

std::string DecodeQueryPart(const std::string &text, bool plus_as_space)
{
    std::string out;
    for (size_t i = 0; i < text.size(); i++) {
        if (text[i] == '%' && i + 2 < text.size() && HexDigit(text[i + 1]) >= 0 && HexDigit(text[i + 2]) >= 0) {
            out += static_cast<char>(HexDigit(text[i + 1]) * 16 + HexDigit(text[i + 2]));
            i += 2;
        } else {
            out += text[i] == '+' && plus_as_space ? ' ' : text[i];
        }
    }
    return out;
}

std::string EncodeTarget(const std::string &path_and_query)
{
    const auto question = path_and_query.find('?');
    std::string out;
    for (const char c : path_and_query.substr(0, question)) {
        if (static_cast<unsigned char>(c) >= 0x80 || c == ' ' || c == '\r' || c == '\n' || c == '\'' || c == ',' || c == ';') {
            AppendPercent(out, c);
        } else {
            out += c;
        }
    }
    if (question == std::string::npos) {
        return out;
    }
    char separator = '?';
    for (auto &pair : duckdb::StringUtil::Split(path_and_query.substr(question + 1), '&')) {
        pair.erase(0, pair.find_first_not_of(" \t"));
        pair.erase(pair.find_last_not_of(" \t") + 1);
        const auto equals = pair.find('=');
        if (pair.empty() || equals == 0) {
            continue; // without a name
        }
        out += separator + EncodeQueryPart(DecodeQueryPart(pair.substr(0, equals), true), true);
        if (equals != std::string::npos) {
            out += "=" + EncodeQueryPart(DecodeQueryPart(pair.substr(equals + 1), true), true);
        }
        separator = '&';
    }
    return out;
}

// ----------------------------------------------------------------------

std::unique_ptr<HttpResponse> HttpSender::SendRequest(HttpRequest &request) const
{
    const auto started = std::chrono::steady_clock::now();
    for (int redirects = 0;; redirects++) {
        const auto url_text = request.url.ToString();
        const auto asked = "HTTP " + request.method.ToString() + " to '" + url_text + "'";
        const auto path_and_query = request.url.ToPathQuery();
        http::Outcome outcome;
        bool renewable = false;
        try {
            http::Url url;
            url.origin = http::ParseUrl(request.url.ToSchemeHostAndPort()).origin;
            if (request.url.HasUserinfo() && current_query && ExternalAccessDisabled(*current_query)) {
                throw duckdb::PermissionException(
                    "%s cannot be reached: enable_external_access is false in this session (URLs with userinfo are not allowed)",
                    url.origin.host);
            }
            if (request.headers.count("Host") > 0 && current_query && ExternalAccessDisabled(*current_query)) {
                throw duckdb::PermissionException(
                    "%s cannot be reached: enable_external_access is false in this session (custom Host header is not allowed)",
                    url.origin.host);
            }
            url.target = http_params.url_encode ? EncodeTarget(path_and_query) : path_and_query;
            if (url.target.find(' ') != std::string::npos) {
                throw std::invalid_argument("it has a space, and the address is sent as it is: write %20 instead");
            }
            TraceRequest(request, path_and_query, http_params.url_encode);
            std::string authorization;
            auto message = ToWire(request, url, authorization);
            const auto login_id = LoginOf(request);
            auto way = OpenWay(url.origin, login_id, http_params, asked);
            const auto session = SapSessions::KeyOf(message, login_id);
            Wire::Get().sap_sessions.AddTo(message, session);
            if (http_params.deadline > 0) {
                way.canceller.deadline = started + Milliseconds(http_params.deadline);
            }
            // The source of tokens counts only as long as the request still has the login that it belongs to.
            renewable = request.tokens && authorization == RequestLogin::BEARER + request.tokens->First();
            RequestLogin login(url.origin, authorization, renewable ? request.tokens : nullptr);
            outcome = http::Exchange(way.Parts(), std::move(message), way.canceller, way.policy, authorization.empty() ? nullptr : &login).Run();
            if (outcome.attempt.Answered()) {
                Wire::Get().sap_sessions.Learn(outcome.attempt.response, session);
            }
        } catch (const std::invalid_argument &e) {
            throw duckdb::InvalidInputException("%s cannot be sent: %s", "HTTP " + request.method.ToString() + " to '" +
                                                                             erpl_web::SummariseUrlForMessage(url_text) + "'",
                                                e.what());
        }
        auto &attempt = outcome.attempt;
        if (attempt.failure == http::Failure::CANCELLED) {
            try {
                ThrowCancelled();
            } catch (const duckdb::InterruptException &e) {
                throw duckdb::Exception(SentInfo(attempt), duckdb::ExceptionType::INTERRUPT, ReasonOf(e));
            }
        }
        if (!attempt.Answered()) {
            ERPL_TRACE_ERROR("HTTP_RESPONSE", "Request failed: " + attempt.error);
            throw duckdb::IOException(SentInfo(attempt), "%s", NoAnswer(attempt, asked));
        }
        if (renewable && (attempt.response.status == 401 || attempt.response.status == 403)) {
            request.tokens->Refused();
        }
        auto response = FromWire(request, attempt.response);
        TraceResponse(*response);
        if (IsRedirectStatus(response->code)) {
            if (redirects < MAX_REDIRECTS && FollowRedirect(request, *response)) {
                continue;
            }
            return response;
        }
        if (IsBusyStatus(response->code)) {
            throw duckdb::HTTPException(response->code, response->content, response->headers, std::string(),
                                        "Request returned HTTP %d for %s", response->code, asked);
        }
        return response;
    }
}

std::unique_ptr<HttpResponse> HttpSender::Get(const std::string &url) const
{
    HttpRequest request(HttpMethod::GET, url);
    return SendRequest(request);
}

std::unique_ptr<HttpResponse> HttpSender::Head(const std::string &url) const
{
    HttpRequest request(HttpMethod::HEAD, url);
    return SendRequest(request);
}

} // namespace erpl_odata
