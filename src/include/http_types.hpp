#pragma once

// Requests, answers and URLs as values. No sockets: http_send.hpp sends them.

// Windows headers define min/max macros that conflict with C++ std:: functions
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#endif

#include <algorithm>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "duckdb.hpp"
#include "odata_version.hpp"

using namespace duckdb;

// Not in erpl_web: datazoo-http still has classes of these names there for other extensions. Two different classes of one name in
// one binary would be undefined behaviour.
namespace erpl_odata
{

using erpl_web::ODataVersion;

template <typename T>
std::basic_string<T> ToLower(const std::basic_string<T>& s)
{
    std::basic_string<T> s2;
    s2.reserve(s.size()); // Pre-allocate for efficiency
    std::transform(s.begin(), s.end(), std::back_inserter(s2),
        [](const T v){ return static_cast<T>(std::tolower(static_cast<unsigned char>(v))); });
    return s2;
}

// Headers in the order they were added. Names are found in any case. One value per name: the first one counts, as with emplace()
// of a std::map; operator[] replaces it.
class HeaderMap
{
public:
    using Entry = std::pair<std::string, std::string>;
    using iterator = std::vector<Entry>::iterator;
    using const_iterator = std::vector<Entry>::const_iterator;

    iterator begin() { return entries.begin(); }
    iterator end() { return entries.end(); }
    const_iterator begin() const { return entries.begin(); }
    const_iterator end() const { return entries.end(); }
    size_t size() const { return entries.size(); }
    bool empty() const { return entries.empty(); }

    iterator find(const std::string &name);
    const_iterator find(const std::string &name) const;
    size_t count(const std::string &name) const { return find(name) == end() ? 0 : 1; }
    const std::string &at(const std::string &name) const; // throws std::out_of_range

    std::pair<iterator, bool> emplace(const std::string &name, const std::string &value);
    std::string &operator[](const std::string &name);
    iterator erase(const_iterator it) { return entries.erase(it); }

private:
    std::vector<Entry> entries;
};

// Whether a header carries caller identity: its value must not be traced and must not survive a redirect to another origin.
bool IsCredentialHeaderName(const std::string &name);
// The value as it may be traced. "Bearer " and "Basic " stay, so that the kind of login is visible.
std::string RedactHeaderValue(const std::string &name, const std::string &value);
// The values of credential fields in form-encoded and JSON bodies become ***.
std::string RedactBody(const std::string &body);
// ----------------------------------------------------------------------

class HttpUrl {
public:
    HttpUrl(const std::string& url);
    void ParseUrl(const std::string& url);
    std::string ToSchemeHostAndPort() const;
    std::string ToPathQuery() const;
    std::string ToPathQueryFragment() const;
    std::string ToString() const;
    operator std::string() const;
    bool Equals(const HttpUrl& other) const;

    void Scheme(const std::string& value);
    void Host(const std::string& value);
    void Port(const std::string& value);
    void Path(const std::string& value);
    void Query(const std::string& value);
    void Fragment(const std::string& value);
    void Username(const std::string& value);
    void Password(const std::string& value);

    std::string Scheme() const;
    std::string Host() const;
    std::string Port() const;
    std::string Path() const;
    std::string Query() const;
    std::string Fragment() const;
    std::string Username() const;
    std::string Password() const;

    HttpUrl PopPath();

    static HttpUrl MergeWithBaseUrlIfRelative(const HttpUrl& base_url, const std::string& relative_url);
    static std::filesystem::path MergePaths(const std::filesystem::path& base_path, const std::filesystem::path& relative_path);
    static std::string ToLower(const std::string& str);

    bool IsSameOrigin(const HttpUrl& other) const;

    // True when the URL carried a userinfo component (even an empty `@` authority prefix).
    bool HasUserinfo() const;

    // True when this URL can be put in a request line as-is.
    //
    // HttpUrl's parser matches CR and LF inside the path and query, so a URL carrying either
    // would split the request line into two -- the second half being whatever the sender
    // chose, including headers. A raw space ends the target just as effectively.
    //
    // This is the sendability half of the redirect decision. IsSameOrigin is the other half
    // and answers a different question: whether credentials may survive the hop. A Location
    // header can keep the host, pass the origin check, and still be unsendable.
    bool IsWireSafeTarget() const;

private:
    std::string scheme;
    std::string host;
    std::string port;
    std::string path;
    std::string query;
    std::string fragment;
    std::string username;
    std::string password;
    bool has_userinfo = false;
};

// Helper function to check for HTTP redirect status codes
inline bool IsRedirectStatus(int status) {
    return status == 301 || status == 302 || status == 303 ||
           status == 307 || status == 308;
}

// ----------------------------------------------------------------------

// A login whose token can be replaced when a server refuses it. Thread-safe; asked on the thread of the query.
class TokenSource
{
public:
    virtual ~TokenSource() = default;
    // The token that is in HttpAuthParams::bearer_token.
    virtual const std::string &First() const = 0;
    // The token to use. `rejected`: the one that was refused with 401, or empty; the same one again if there is no better.
    virtual std::string Token(const std::string &rejected) = 0;
    // The request ended with 401 or 403: the next statement starts with a new token. A right that was granted since is only in that.
    virtual void Refused() = 0;
};

enum class HttpAuthType {
    NONE,
    BASIC,
    BEARER
};

class HttpAuthParams
{
public:
    static std::shared_ptr<HttpAuthParams> FromDuckDbSecrets(duckdb::ClientContext &context, const std::string &url);
    static std::shared_ptr<HttpAuthParams> FromDuckDbSecrets(duckdb::ClientContext &context, const HttpUrl &url);
    HttpAuthParams() = default;

    std::optional<std::tuple<std::string, std::string>> basic_credentials = std::nullopt;
    std::optional<std::string> bearer_token = std::nullopt;
    std::shared_ptr<TokenSource> tokens; // null: the bearer token is all there is

    HttpAuthType AuthType() const;
    std::optional<std::string> BasicCredentialsBase64() const;

    std::string ToString() const;

    // Public method for Base64 encoding
    static std::string Base64Encode(const std::string &str);
private:

    std::string CredsToStars(const std::string &creds) const;
};

// ----------------------------------------------------------------------

class HttpMethod
{
public:
    enum Variants : uint8_t
    {
        UNDEFINED,
        GET,
        POST,
        PUT,
        _DELETE,
        PATCH,
        HEAD,
        OPTIONS,
        TRACE,
        CONNECT
    };

    HttpMethod() = default;
    constexpr HttpMethod(Variants ret_type) : variant(ret_type) { }
    constexpr bool operator==(HttpMethod a) const { return variant == a.variant; }
    constexpr bool operator!=(HttpMethod a) const { return variant != a.variant; }

    constexpr bool IsUndefined() const { return variant == UNDEFINED; }

    static HttpMethod FromString(const std::string &method);
    std::string ToString() const;

private:
    Variants variant;
};

// ----------------------------------------------------------------------

class HttpRequest
{
public:
    HttpRequest(HttpMethod method, const std::string &url, std::string content_type, std::string content);
    HttpRequest(HttpMethod method, const std::string &url);

    void HeadersFromMapArg(duckdb::Value &header_map);
    void HeadersFromMapArg(const duckdb::Value &header_map);

    void AuthHeadersFromParams(const HttpAuthParams &auth_params);

    // OData version support
    void SetODataVersion(ODataVersion version);
    ODataVersion GetODataVersion() const;
    void AddODataVersionHeaders();

public:
    HttpMethod method;
    HttpUrl url;

    HeaderMap headers;
    std::string content_type;
    std::string content;

    // The request only asks, whatever its method: it may be sent again after a broken connection.
    bool only_reads = false;
    // From HttpAuthParams. Counts only while `headers` still has that login.
    std::shared_ptr<TokenSource> tokens;

private:
    ODataVersion odata_version = ODataVersion::V4; // Default to v4 for backward compatibility
};

// ----------------------------------------------------------------------

class HttpResponse
{
public:
    HttpResponse(HttpMethod method, HttpUrl url, int code, std::string content_type, std::string content);
    HttpResponse(HttpMethod method, HttpUrl url, int code);

    static duckdb::LogicalType DuckDbResponseType();
    static std::vector<std::string> DuckDbResponseNames();
    static duckdb::LogicalType DuckDbHeaderType();
    duckdb::Value ToValue() const;
    std::vector<duckdb::Value> ToRow() const;

    int Code() const;
    std::string ContentType() const;
    std::string Content() const;
    const std::string &RawBytes() const { return content; }
    //! Converts content to UTF-8 in place when a non-UTF-8 single-byte charset is declared,
    //! and moves the resulting string out without copying.
    std::string TakeUtf8Content();
    void ReleaseContent() {
        std::string empty;
        content.swap(empty);
    }

public:
    HttpMethod method;
    HttpUrl url;

    int code;
    HeaderMap headers;
    std::string content_type;
    std::string content;

private:
    duckdb::Value CreateHeaderMap() const;
    static std::string Base64Encode(const std::string &input);
};

} // namespace erpl_odata

namespace erpl_web
{
using erpl_odata::HeaderMap;
using erpl_odata::HttpAuthParams;
using erpl_odata::HttpAuthType;
using erpl_odata::HttpMethod;
using erpl_odata::HttpRequest;
using erpl_odata::HttpResponse;
using erpl_odata::HttpUrl;
using erpl_odata::IsRedirectStatus;
using erpl_odata::TokenSource;
using erpl_odata::ToLower;
} // namespace erpl_web
