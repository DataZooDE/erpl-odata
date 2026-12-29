#pragma once
#include "cpptrace/cpptrace.hpp"
#include "odata_url_helpers.hpp"
#include "yyjson.hpp"
#include <chrono>
#include <cstdint>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <type_traits>

#include "charset_converter.hpp"
#include "http_send.hpp"
#include "odata_edm.hpp"
#include "odata_content.hpp"
#include "tracing.hpp"
#include "odp_trace_redaction.hpp"

using namespace duckdb_yyjson;

namespace erpl_web {

// A failed HTTP request is only worth repeating when the failure is transient. Repeating a 4xx
// never helps and actively harms: against SAP systems every retried 401 increments the failed
// logon counter and locks the user after a few attempts.
inline bool ShouldRetryStatus(int32_t status_code)
{
    if (status_code == 429) {
        return true;
    }
    return status_code >= 500 && status_code <= 599;
}

// Extracted from the request paths so the "transport failed, no response at all" branch stays
// reachable in unit tests: the concrete HttpSender offers no virtual seam to inject a
// null-returning stub through.
inline std::string RedactUrlQueryForMessage(const std::string& raw_url)
{
    const auto qpos = raw_url.find('?');
    if (qpos == std::string::npos) {
        return SummariseUrlForMessage(raw_url);
    }
    const auto base = raw_url.substr(0, qpos);
    const auto query = raw_url.substr(qpos + 1);
    std::ostringstream out;
    out << base << "?";
    bool first = true;
    size_t pos = 0;
    while (pos <= query.size()) {
        const auto amp = query.find('&', pos);
        const auto pair = (amp == std::string::npos) ? query.substr(pos) : query.substr(pos, amp - pos);
        if (!pair.empty()) {
            if (!first) out << "&";
            first = false;
            const auto eq = pair.find('=');
            const auto key = (eq == std::string::npos) ? pair : pair.substr(0, eq);
            std::string lower_key;
            lower_key.reserve(key.size());
            for (char ch : key) {
                const char lc = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                lower_key.push_back(lc == '-' ? '_' : lc);
            }
            const bool sensitive =
                lower_key.find("token") != std::string::npos ||
                lower_key.find("secret") != std::string::npos ||
                lower_key.find("password") != std::string::npos ||
                lower_key.find("passwd") != std::string::npos ||
                lower_key.find("api_key") != std::string::npos ||
                lower_key.find("apikey") != std::string::npos ||
                lower_key.find("subscription_key") != std::string::npos ||
                lower_key.find("credential") != std::string::npos ||
                lower_key == "key" ||
                lower_key == "sig" ||
                lower_key == "signature" ||
                lower_key == "sas" ||
                lower_key == "auth" ||
                lower_key == "authorization";
            if (eq == std::string::npos) {
                out << key;
            } else if (sensitive) {
                out << key << "=***";
            } else {
                out << pair;
            }
        }
        if (amp == std::string::npos) break;
        pos = amp + 1;
    }
    return SummariseUrlForMessage(out.str());
}

inline void ThrowIfNoResponse(const HttpResponse* http_response, const std::string& request_url)
{
    if (http_response != nullptr) {
        return;
    }

    std::stringstream ss;
    ss << "No response from OData service at: " << RedactUrlQueryForMessage(request_url) << std::endl;
    ss << "The request failed before any response was received "
       << "(check DNS resolution, network connectivity, proxy and TLS settings).";
    throw std::runtime_error(ss.str());
}

template <typename TContent>
class ODataResponse {
public:
    ODataResponse(std::unique_ptr<HttpResponse> http_response) 
        : http_response(std::move(http_response))
    { }

    std::string ContentType() { 
        return http_response->ContentType(); 
    }

    std::shared_ptr<TContent> Content()
    {
        if (parsed_content != nullptr) {
            ERPL_TRACE_DEBUG("ODATA_RESPONSE", "Returning cached parsed content");
            return parsed_content;
        }

        ERPL_TRACE_DEBUG("ODATA_RESPONSE", "Parsing HTTP response content");
        ERPL_TRACE_DEBUG("ODATA_RESPONSE", "Content type: " + http_response->ContentType());
        ERPL_TRACE_DEBUG("ODATA_RESPONSE", "Content size: " + std::to_string(http_response->RawBytes().length()) + " bytes");

        erpl_odata::CharsetConverter conv(http_response->ContentType());
        if (!conv.needsConversion()) {
            parsed_content = CreateODataContent(http_response->RawBytes(), GetResponseODataVersion());
        } else {
            auto converted = conv.convert(http_response->RawBytes());
            parsed_content = CreateODataContent(converted, GetResponseODataVersion());
        }

        ERPL_TRACE_DEBUG("ODATA_RESPONSE", "Successfully parsed content");
        return parsed_content;
    }

protected:
    std::unique_ptr<HttpResponse> http_response;
    std::shared_ptr<TContent> parsed_content;

    virtual ODataVersion GetResponseODataVersion() const { return ODataVersion::V4; }

private:
    virtual std::shared_ptr<TContent> CreateODataContent(const std::string& content, ODataVersion odata_version) = 0;
};

class ODataEntitySetResponse : public ODataResponse<ODataEntitySetContent> {
public:
    ODataEntitySetResponse(std::unique_ptr<HttpResponse> http_response, ODataVersion odata_version = ODataVersion::V4);
    ODataEntitySetResponse(std::unique_ptr<HttpResponse> http_response,
                           std::shared_ptr<yyjson_doc> parsed_doc,
                           ODataVersion odata_version);
    virtual ~ODataEntitySetResponse() = default; 
        
    std::string MetadataContextUrl();
    std::optional<std::string> NextUrl();

    std::vector<std::vector<duckdb::Value>> ToRows(std::vector<std::string> &column_names, 
                                                   std::vector<duckdb::LogicalType> &column_types);
    
    // Expose raw response content for downstream processing (e.g., expand extraction)
    std::string RawContent() const { return http_response->Content(); }
    //! Zero-copy access to the raw bytes when no charset conversion is needed.
    const std::string &RawBytes() const { return http_response->RawBytes(); }
    void ReleaseRawContent() {
        if (http_response) {
            http_response->ReleaseContent();
        }
    }
    
    ODataVersion GetODataVersion() const { return odata_version; }
protected:
    ODataVersion GetResponseODataVersion() const override { return odata_version; }
private:
    std::shared_ptr<ODataEntitySetContent> CreateODataContent(const std::string& content, ODataVersion odata_version) override;
    
    ODataVersion odata_version;
};

// ----------------------------------------------------------------------

class ODataServiceResponse : public ODataResponse<ODataServiceContent> {
public:
    ODataServiceResponse(std::unique_ptr<HttpResponse> http_response, ODataVersion odata_version = ODataVersion::V4);
    virtual ~ODataServiceResponse() = default;

    std::string MetadataContextUrl();
    std::vector<ODataEntitySetReference> EntitySets();
    
    ODataVersion GetODataVersion() const { return odata_version; }
protected:
    ODataVersion GetResponseODataVersion() const override { return odata_version; }
private:
    std::shared_ptr<ODataServiceContent> CreateODataContent(const std::string& content, ODataVersion odata_version) override;
    
    ODataVersion odata_version;
};

// ----------------------------------------------------------------------

// Built as a named function rather than inline at the throw site so it can be asserted
// without driving 10000 real round trips. The advice has to name max_page_size: telling a
// caller to "ask the service for larger pages" without naming the parameter that does so
// is advice they cannot act on (GitHub #161).
std::string BuildPageLimitExceededMessage(idx_t limit, const std::string& last_url);

// Validate a max_page_size named parameter. Shared by odata_read and odp_odata_read so the
// same user-facing parameter cannot behave differently depending on which reader is asked:
// odp_odata_read used to take a bare GetValue<uint32_t> with no checks, which let
// `Prefer: odata.maxpagesize=0` reach the wire and fail service-side instead of locally
// (GitHub #185).
//
// Throws InvalidInputException - a bad argument is the caller's, not a broken invariant of
// ours, and ExceptionType::INTERNAL would invalidate the whole database instance.
uint32_t ValidateMaxPageSizeParameter(const duckdb::Value& value);

template <typename TResponse>
class ODataClient {
public:    
    ODataClient(std::shared_ptr<HttpSender> http_client, const HttpUrl& url, std::shared_ptr<HttpAuthParams> auth_params)
        : http_client(http_client)
        , url(url) 
        , service_origin_url(url)
        , auth_params(auth_params)
        , odata_version(ODataVersion::UNKNOWN) // Start with unknown version, will be detected from metadata
    {}

    // Re-mint constructor. The two sites that rebuild a client mid-query - CloneForScan and
    // the predicate-pushdown rebuild - construct it from odata_client->Url(), which is the
    // PAGINATION CURSOR: once paging has advanced it holds whatever the last response
    // named. Deriving the trusted origin from that would let a hostile @odata.nextLink
    // become the credentialed origin at the next re-mint, quietly restoring #183 with no
    // visible edit to the guard. Pass the origin explicitly instead (GitHub #189).
    ODataClient(std::shared_ptr<HttpSender> http_client, const HttpUrl& url,
                const HttpUrl& service_origin, std::shared_ptr<HttpAuthParams> auth_params)
        : http_client(http_client)
        , url(url)
        , service_origin_url(service_origin)
        , auth_params(auth_params)
        , odata_version(ODataVersion::UNKNOWN)
    {}

    // The service this client was opened against. Never the pagination cursor.
    const HttpUrl &ServiceOriginUrl() const { return service_origin_url; }

    virtual ~ODataClient() = default;

    // OData version support
    void SetODataVersion(ODataVersion version) { odata_version = version; }
    ODataVersion GetODataVersion() const { return odata_version; }
    
    // Auto-detect OData version from metadata
    void DetectODataVersion();
    
    // Set metadata context URL directly (for Datasphere dual-URL pattern)
    // Records an AUTHORITATIVE context URL - the @odata.context the service itself
    // returned, stored at bind time for Datasphere's dual-URL shape. Distinct from the
    // memoised derivation below, which is only a cache (GitHub #190).
    void SetMetadataContextUrl(const std::string& context_url) {
        metadata_context_url = context_url;
        metadata_context_url_is_authoritative = true;
    }
    
    // Set OData version directly to skip metadata fetching
    void SetODataVersionDirectly(ODataVersion version) { odata_version = version; }

    virtual Edmx GetMetadata()
    {    
        // Always resolve metadata; for Datasphere parameterized reads, use @odata.context (without fragment)
        auto metadata_url = GetMetadataContextUrl();
        auto cached_edmx = EdmCache::GetInstance().Get(metadata_url);
        if (cached_edmx) {
            //std::cout << "Using cached Metadata for: " << metadata_url << std::endl;
            return *cached_edmx;
        }

        auto metadata_response = DoMetadataHttpGet(metadata_url);

        auto content = metadata_response->Content();
        auto edmx = Edmx::FromXml(content);

        // Auto-detect version straight from the EDMX we just parsed instead of calling
        // DetectODataVersion() before caching (which missed EdmCache and fetched $metadata twice).
        if (odata_version == ODataVersion::UNKNOWN) {
            odata_version = edmx.GetVersion();
        }

        EdmCache::GetInstance().Set(metadata_url, edmx);
        return edmx;
    }

    virtual std::shared_ptr<TResponse> Get(bool get_next = false) = 0;
    virtual std::string GetMetadataContextUrl() = 0;
    
    // Virtual method to add input parameters to URL (default implementation does nothing)
    virtual HttpUrl AddInputParametersToUrl(const HttpUrl& url) const { return url; }
    
    // Virtual method to check if input parameters are present (default implementation returns false)
    virtual bool HasInputParameters() const { return false; }

    std::string Url() const { return url.ToString(); }

    // Adopt a page this client did not fetch itself.
    //
    // The bind path probes the URL once to detect the OData version, and that
    // probe response IS the first page. It used to be parsed and buffered while
    // the client was left untouched, so the client had no current_response and
    // Get(true) had nothing to advance from: server-driven paging stopped after
    // page one and every later page was dropped silently. Handing the response
    // to the client keeps the saved round trip and makes the next link on that
    // page reachable. See GitHub #149.
    void AdoptResponse(std::shared_ptr<TResponse> response) {
        current_response = std::move(response);
    }

    std::shared_ptr<HttpSender> GetHttpClient() const { return http_client; }
    std::shared_ptr<HttpAuthParams> AuthParams() const { return auth_params; }

    // Server-driven paging follows whatever @odata.nextLink / __next the service
    // hands back, so the number of requests is bounded by the service and not by
    // us. A service that repeats a link (SAP ODP is known to echo the same
    // $skiptoken on a "!deltatoken" response) would otherwise spin forever.
    // This is the hard stop on how many pages one client will ever fetch, and it
    // is the ONLY definition: ODataEntitySetClient used to redeclare it as
    // 100000, and because the guard lives in that subclass the enforced ceiling
    // was ten times the documented one. See GitHub #161.
    //
    // The repeated-next-link check above catches the common runaway far earlier;
    // this is the backstop for a service that keeps advertising *different*
    // links forever.
    static constexpr idx_t MAX_PAGE_REQUESTS = 10000;

    // OData's way for a client to ask a service for bigger pages
    // (Prefer: odata.maxpagesize=N). Unset means "send no preference at all", which is not
    // the same as sending a default: a Prefer header the caller never asked for can make a
    // service page differently than it otherwise would.
    void SetMaxPageSize(uint32_t max_page_size) { max_page_size_ = max_page_size; }

    // True when the most recent DoMetadataHttpGet walked up parent paths after a 404.
    bool LastMetadataWalkedUp() const { return last_metadata_walked_up_; }

    // Read back so the setting survives the places a client is re-minted mid-query:
    // CloneForScan gives each execution a private cursor, and predicate pushdown rebuilds
    // the client when it changes the URL. Anything not copied at those two sites is
    // silently lost, which is how this was first written.
    std::optional<uint32_t> GetMaxPageSize() const { return max_page_size_; }

protected:
    // No response cache in between: nothing here asks for the same page twice, and a cache once served one user's rows to another.
    std::shared_ptr<HttpSender> http_client;
    // The pagination cursor. Server-driven paging assigns the service-supplied
    // @odata.nextLink / __next to this, so it is NOT a trustworthy identity for the
    // service: after page one it is whatever the last response asked us to fetch.
    HttpUrl url;
    // The service this client was opened against, fixed at construction and never
    // reassigned. Credential decisions compare against THIS, never against `url`
    // (GitHub #183).
    const HttpUrl service_origin_url;
    std::shared_ptr<HttpAuthParams> auth_params;
    std::shared_ptr<TResponse> current_response;
    ODataVersion odata_version;
    std::string metadata_context_url; // For Datasphere dual-URL pattern
    // True when metadata_context_url came from the service's own @odata.context rather
    // than from resolveMetadataUrl(). Only the derived form is a cache that input
    // parameters can invalidate (GitHub #190).
    bool metadata_context_url_is_authoritative = false;
    bool last_metadata_walked_up_ = false;
    idx_t page_requests = 0;          // Pages fetched via a next link on this client
    std::optional<uint32_t> max_page_size_;  // Prefer: odata.maxpagesize=N, when asked for

    std::unique_ptr<HttpResponse> DoHttpGet(const HttpUrl& url) {
        // Create a copy of the URL to modify with input parameters
        HttpUrl modified_url = url;
        
        ERPL_TRACE_DEBUG("ODATA_CLIENT", "DoHttpGet: calling AddInputParametersToUrl");
        
        // Add input parameters to the URL if they exist (virtual method call)
        modified_url = AddInputParametersToUrl(modified_url);

        ERPL_TRACE_DEBUG("ODATA_CLIENT", "DoHttpGet: URL after input parameters: " + modified_url.ToString());
        
        auto http_request = HttpRequest(HttpMethod::GET, modified_url);
        
        // Set OData version and add appropriate headers
        http_request.SetODataVersion(odata_version);
        http_request.AddODataVersionHeaders();

        if (max_page_size_.has_value()) {
            http_request.headers["Prefer"] =
                "odata.maxpagesize=" + std::to_string(max_page_size_.value());
        }
        
        // Last line of defence before the socket for requests built by THIS client.
        // Callers that resolve a service-supplied link check it too.
        //
        // Not every OData request passes through here: ODataClientFactory::ProbeUrl builds
        // its own request for the bind-time probe and carries its own check. An earlier
        // version of this comment claimed universal coverage, which is the overclaim this
        // guard's own commit set out to delete.
        //
        // A request line is written verbatim on this path (url_encode = false), so a CR/LF
        // here becomes an injected header on a credentialed request.
        // The CALLER's URL reaches here, so this checks control characters only - not
        // spaces. Our own predicate pushdown decodes query values and re-emits them
        // unencoded, so a user's "%20" arrives as a literal space; refusing that turned a
        // long-standing mangling into a hard failure on URLs that had always worked.
        // Service-supplied links are held to the stricter IsWireSafeUrl at their own seams.
        if (!HasNoControlCharacters(WireTargetOf(modified_url))) {
            // The URL is echoed only through the sanitizer: it is service-influenced on the
            // paging path, and putting its raw bytes in an exception string puts them into
            // logs and terminals that interpret control characters.
            throw duckdb::IOException(
                "Refusing to request a URL containing control characters: '%s'.",
                SummariseUrlForMessage(WireTargetOf(modified_url)));
        }

        // Credentials go only to the origin this client was pointed at. Server-driven
        // paging follows whatever URL the service puts in @odata.nextLink / __next, so
        // without this check a compromised or hostile endpoint could redirect the client -
        // carrying its bearer token - to a host of its choosing. The ODP path and the
        // redirect handler already do this; the generic path did not.
        if (auth_params != nullptr) {
            if (modified_url.IsSameOrigin(service_origin_url)) {
                http_request.AuthHeadersFromParams(*auth_params);
            } else {
                ERPL_TRACE_WARN("ODATA_CLIENT",
                                "Not sending credentials to '" + modified_url.ToString() +
                                "': it is a different origin from the service this client was "
                                "opened against ('" + service_origin_url.ToString() + "').");
            }
        }

        auto http_response = http_client->SendRequest(http_request);

        ThrowIfNoResponse(http_response.get(), modified_url.ToString());

        if (http_response->Code() != 200) {
            std::stringstream ss;
            ss << "Failed to get OData response from " << RedactUrlQueryForMessage(modified_url.ToString())
               << ": HTTP " << http_response->Code() << std::endl;
            ss << "Content: " << std::endl
               << odp_trace::TruncateBody(erpl_odata::RedactBody(http_response->Content()));
            throw std::runtime_error(ss.str());
        }

        return http_response;
    }

    // Metadata is fetched through the injected client (GitHub #83). No
    // virtual SendRequest is layered on top of that, and none
    // is planned: $metadata is served to the tests over real HTTP by
    // ODataTestServer (test/cpp/include/odata_test_server.hpp) from the
    // committed EDMX fixtures. That covers the fixture use case the issue was
    // filed for while additionally exercising the HTTP client, the header set
    // and the EDMX parse -- all of which an in-process seam would stub out.
    // One rule for a metadata URL, used by the first attempt and by every retry.
    //
    // The merged URL is built from two halves with different provenance, and they get
    // different bars. The SERVICE-supplied half (@odata.context) is held to the strict rule
    // - it has no legitimate reason to carry a raw space, and a space terminates the target
    // in the request line. The MERGED url carries the CALLER's own URL too, where a raw
    // space is our own mangling (GitHub #227); refusing that is the regression already
    // fixed once at the choke point.
    //
    // The two sites used to disagree - the first attempt applied the strict rule to the
    // merged URL while the retry's comment explained why that must not be done. One helper
    // so they cannot drift apart again.
    static void RequireSendableMetadataUrl(const HttpUrl &merged, const std::string &service_supplied) {
        if (!IsWireSafeUrl(service_supplied) || !HasNoControlCharacters(WireTargetOf(merged))) {
            throw duckdb::IOException(
                "The OData service named a metadata URL containing characters that cannot be "
                "sent in a request: '%s'.",
                SummariseUrlForMessage(WireTargetOf(merged)));
        }
    }

    std::unique_ptr<HttpResponse> DoMetadataHttpGet(const std::string& metadata_url_raw)
    {
        last_metadata_walked_up_ = false;
        // Sanitize: strip any query from a $metadata URL (e.g., remove "$format=json")
        std::string sanitized_raw = metadata_url_raw;
        {
            auto meta_pos = sanitized_raw.find("/$metadata");
            if (meta_pos != std::string::npos) {
                auto qpos = sanitized_raw.find('?', meta_pos);
                if (qpos != std::string::npos) {
                    sanitized_raw = sanitized_raw.substr(0, qpos);
                }
            }
        }

        //std::cout << "Fetching Metadata from: " << sanitized_raw << std::endl;
        auto current_svc_url = url;
        auto metadata_request = HttpRequest(HttpMethod::GET, HttpUrl::MergeWithBaseUrlIfRelative(current_svc_url, sanitized_raw));

        // For metadata requests, do NOT add version-specific headers.
        // Some SAP gateways respond 400 to metadata when OData-Version headers are present.

        // Ensure metadata Accept is XML and request is not kept-alive (ICM 400s observed otherwise)
        metadata_request.headers["Accept"] = "application/xml";
        
        // The SERVICE chooses this URL, through @odata.context, so it must clear the same
        // wire-safety bar as a nextLink before it is sent. The check covers everything
        // except the fragment - scheme, host, port, path and query. Checking ToPathQuery()
        // alone left the HOST unchecked, and the host is service-chosen here through
        // @odata.context: HttpUrl's parser accepts CR/LF inside it, and the transport composes the
        // Host header from it. The sanitizer only removes a query after /$metadata, so a
        // hostile PATH survives it. This seam was missed once when the ORIGIN guard was
        // added below, which is why the check lives in the function and not at its caller.
        // The rule itself is in RequireSendableMetadataUrl, shared with the retry.
        RequireSendableMetadataUrl(metadata_request.url, sanitized_raw);

        // The SERVICE chooses this URL, through @odata.context, so it is attacker-controlled
        // input in exactly the way a nextLink is. Credentials go only to the origin this
        // client was opened against; otherwise a service could name any host and be handed
        // the caller's bearer token or basic credential. The generic request path has had
        // this guard since the nextLink case; the metadata path was missed.
        if (auth_params != nullptr) {
            if (metadata_request.url.IsSameOrigin(service_origin_url)) {
                metadata_request.AuthHeadersFromParams(*auth_params);
            } else {
                ERPL_TRACE_WARN("ODATA_CLIENT",
                                "Not sending credentials to '" + metadata_request.url.ToString() +
                                "': the @odata.context names a different origin from the service "
                                "this client was opened against ('" + service_origin_url.ToString() + "').");
            }
        }
        
        // Trace metadata request details
        std::stringstream request_trace;
        request_trace << "OData Metadata HTTP Request:" << std::endl;
        request_trace << "  URL: " << HttpUrl::MergeWithBaseUrlIfRelative(current_svc_url, sanitized_raw).ToString() << std::endl;
        request_trace << "  Method: GET" << std::endl;
        request_trace << "  Headers:";
        for (const auto& header : metadata_request.headers) {
            // Redacted: a DEBUG trace otherwise writes the bearer token or basic
            // credential to disk on every $metadata fetch.
            request_trace << std::endl << "    " << header.first << ": "
                          << odp_trace::RedactHeaderValue(header.first, header.second);
        }
        ERPL_TRACE_DEBUG("ODATA_CLIENT", request_trace.str());
        
        // Use the injected client (bypassing the response cache, as metadata is cached separately
        // in the EdmCache) instead of building a throw-away client per attempt.
        auto metadata_http_client = http_client;
        if (metadata_http_client == nullptr) {
            throw std::runtime_error("No HTTP client available to fetch OData metadata from "
                                     + HttpUrl::MergeWithBaseUrlIfRelative(url, sanitized_raw).ToString());
        }

        constexpr idx_t MAX_METADATA_ATTEMPTS = 3;
        constexpr uint64_t METADATA_RETRY_BASE_WAIT_MS = 200;

        std::unique_ptr<HttpResponse> metadata_response;
        for (idx_t attempt = 1; attempt <= MAX_METADATA_ATTEMPTS; ++attempt) {
            ERPL_TRACE_DEBUG("ODATA_CLIENT", "Metadata request attempt " + std::to_string(attempt) + " of "
                                             + std::to_string(MAX_METADATA_ATTEMPTS));
            metadata_response = metadata_http_client->SendRequest(metadata_request);
            if (metadata_response != nullptr && metadata_response->Code() == 200) {
                // Trace successful metadata response
                std::stringstream response_trace;
                response_trace << "OData Metadata HTTP Success Response:" << std::endl;
                response_trace << "  Status Code: " << metadata_response->Code() << std::endl;
                response_trace << "  Content Type: " << metadata_response->ContentType() << std::endl;
                response_trace << "  Response Headers:";
                for (const auto& header : metadata_response->headers) {
                    response_trace << std::endl << "    " << header.first << ": " << header.second;
                }
                response_trace << std::endl << "  Response Body Size: " << metadata_response->Content().length() << " bytes";
                if (metadata_response->Content().length() > 0) {
                    response_trace << std::endl << "  Response Body Preview (first 4000 chars): " << metadata_response->Content().substr(0, 4000);
                }
                ERPL_TRACE_DEBUG("ODATA_CLIENT", response_trace.str());
                
                return metadata_response;
            }

            // Trace failed metadata response
            if (metadata_response != nullptr) {
                std::stringstream error_trace;
                error_trace << "OData Metadata HTTP Error Response (attempt " + std::to_string(attempt) + "):" << std::endl;
                error_trace << "  Status Code: " << metadata_response->Code() << std::endl;
                error_trace << "  Content Type: " << metadata_response->ContentType() << std::endl;
                error_trace << "  Response Headers:";
                for (const auto& header : metadata_response->headers) {
                    error_trace << std::endl << "    " << header.first << ": " << header.second;
                }
                error_trace << std::endl << "  Response Body (first 4000 chars): " << metadata_response->Content().substr(0, 4000);
                ERPL_TRACE_WARN("ODATA_CLIENT", error_trace.str());
            } else {
                ERPL_TRACE_WARN("ODATA_CLIENT", "Metadata request attempt " + std::to_string(attempt)
                                                + " failed: No response received");
            }

            // Three outcomes, and they are not the same thing:
            //  - transient (429/5xx, or no response at all): repeat the same request after a wait;
            //  - 404: the URL is wrong rather than the service being unwell, so fall back to the
            //    popped, service-root-ward URL below. That is a *different* request, not a repeat;
            //  - any other 4xx (401/403/...): the server answered deliberately. Repeating it cannot
            //    help and does harm - every retried 401 increments the SAP failed-logon counter.
            const bool no_response = (metadata_response == nullptr);
            // A 502 has been repeated already, by the HTTP client.
            const bool is_transient = no_response || (ShouldRetryStatus(metadata_response->Code()) && metadata_response->Code() != 502);
            const bool can_pop_path = !no_response && metadata_response->Code() == 404;

            if (!is_transient && !can_pop_path) {
                ERPL_TRACE_ERROR("ODATA_CLIENT", "Metadata request failed with non-retryable status "
                                                 + std::to_string(metadata_response->Code()) + ", not retrying");
                break;
            }

            if (attempt == MAX_METADATA_ATTEMPTS) {
                break;
            }

            // Back off only when repeating the same request; a 404 fallback targets a different
            // URL, so there is nothing to wait for.
            if (is_transient) {
                SleepInQuery(std::chrono::milliseconds(METADATA_RETRY_BASE_WAIT_MS * attempt));
            }

            // A TRANSIENT failure repeats the same request - exactly what the comment above
            // promises. Popping the path here as well turned a 429 or a 503 into a request
            // for a DIFFERENT, shorter URL, so a momentary blip came back as a wrong-URL
            // failure and the service never got the retry it asked for.
            if (!can_pop_path) {
                continue;  // same metadata_request, resent
            }

            // 404 only: the URL is wrong rather than the service unwell, so fall back one
            // level toward the service-root $metadata.
            last_metadata_walked_up_ = true;
            current_svc_url = current_svc_url.PopPath();
            metadata_request = HttpRequest(HttpMethod::GET, HttpUrl::MergeWithBaseUrlIfRelative(current_svc_url, sanitized_raw));
            // The rebuilt request is what SendRequest receives on later attempts, so it
            // clears the same bar as the first. The SERVICE-supplied half is held to the
            // strict rule; the merged URL carries the CALLER's own URL too, where a raw
            // space is our own mangling (GitHub #227) and refusing it would be the
            // regression fixed once already at the choke point.
            RequireSendableMetadataUrl(metadata_request.url, sanitized_raw);
            // Re-apply essential headers on each retry
            metadata_request.headers["Accept"] = "application/xml";
                ERPL_TRACE_DEBUG("ODATA_CLIENT", "Retrying metadata request with popped URL: " + current_svc_url.ToString());
            
            if (auth_params != nullptr) {
                // Same rule as above: the retry URL is derived from service-supplied input.
                if (metadata_request.url.IsSameOrigin(service_origin_url)) {
                    metadata_request.AuthHeadersFromParams(*auth_params);
                } else {
                    ERPL_TRACE_WARN("ODATA_CLIENT",
                                    "Not sending credentials to '" + metadata_request.url.ToString() +
                                    "': different origin from the service this client was opened "
                                    "against.");
                }
            }   
        }

        // Trace final failure
        std::stringstream final_error;
        final_error << "All metadata request attempts failed. Final attempt details:" << std::endl;
        final_error << "  Final URL: " << HttpUrl::MergeWithBaseUrlIfRelative(url, sanitized_raw).ToString() << std::endl;
        if (metadata_response != nullptr) {
            final_error << "  Final Status Code: " << metadata_response->Code() << std::endl;
            final_error << "  Final Content Type: " << metadata_response->ContentType() << std::endl;
            final_error << "  Final Response Body (first 4000 chars): " << metadata_response->Content().substr(0, 4000);
        } else {
            final_error << "  No response received on final attempt";
        }
        ERPL_TRACE_ERROR("ODATA_CLIENT", final_error.str());
        
        std::stringstream ss;
        ss << "Failed to get OData metadata from "
           << RedactUrlQueryForMessage(HttpUrl::MergeWithBaseUrlIfRelative(url, sanitized_raw).ToString());
        if (metadata_response != nullptr) {
            ss << " (HTTP " << metadata_response->Code() << ")";
            auto body = metadata_response->Content();
            if (!body.empty()) {
                ss << "\nResponse: " << odp_trace::TruncateBody(erpl_odata::RedactBody(body));
            }
        } else {
            ss << ": no response received";
        }
        throw std::runtime_error(ss.str());

        return metadata_response;
    }
};

// -------------------------------------------------------------------------------------------------

class ODataEntitySetClient : public ODataClient<ODataEntitySetResponse> {
public:
    ODataEntitySetClient(std::shared_ptr<HttpSender> http_client, const HttpUrl& url, const Edmx& edmx);
    ODataEntitySetClient(std::shared_ptr<HttpSender> http_client, const HttpUrl& url);
    ODataEntitySetClient(std::shared_ptr<HttpSender> http_client, const HttpUrl& url, const Edmx& edmx, std::shared_ptr<HttpAuthParams> auth_params);
    ODataEntitySetClient(std::shared_ptr<HttpSender> http_client, const HttpUrl& url, std::shared_ptr<HttpAuthParams> auth_params);
    // Re-mint form: carries the trusted service origin explicitly rather than deriving it
    // from `url`, which at that point is the pagination cursor (GitHub #189).
    ODataEntitySetClient(std::shared_ptr<HttpSender> http_client, const HttpUrl& url,
                         const HttpUrl& service_origin, std::shared_ptr<HttpAuthParams> auth_params);

    virtual ~ODataEntitySetClient() = default;

    std::shared_ptr<ODataEntitySetResponse> Get(bool get_next = false) override;
    std::string GetMetadataContextUrl() override;

    std::vector<std::string> GetResultNames();
    std::vector<duckdb::LogicalType> GetResultTypes();
    
    // For Datasphere input parameters: set input parameters that will be included in requests
    void SetInputParameters(const std::map<std::string, std::string>& input_params);
    
    // Override to add input parameters to URL
    HttpUrl AddInputParametersToUrl(const HttpUrl& url) const override;
    
    // Override to check if input parameters are present
    bool HasInputParameters() const override { return !input_parameters.empty(); }
    // Read back so the client re-mint sites can carry them. They survive today only
    // because PrefetchFirstPage re-applies them afterwards, which is an accident of
    // ordering rather than a property of the re-mint (GitHub #186).
    const std::map<std::string, std::string> &GetInputParameters() const { return input_parameters; }

    // Explicitly set the current entity set name from an @odata.context value or fragment
    void SetEntitySetNameFromContextFragment(const std::string &context_or_fragment);
    // Explicitly set the current entity set name directly
    void SetEntitySetName(const std::string &entity_name) { current_entity_name_from_fragment = entity_name; }
    // Read back so CloneForScan can carry it. Both this and the stored metadata context
    // URL are set at bind time for Datasphere's dual-URL shape and are NOT re-derivable
    // from a clone that adopts page one, because the derivation lives inside
    // ODataEntitySetClient::Get() which such a clone never reaches (GitHub #186).
    const std::string &GetEntitySetName() const { return current_entity_name_from_fragment; }
    const std::string &StoredMetadataContextUrl() const { return metadata_context_url; }

    // Public access to entity type information for navigation property filtering
    EntityType GetCurrentEntityType();

private:
    EntitySet GetCurrentEntitySetType();

    // For Datasphere input parameters: storage for input parameters
    std::map<std::string, std::string> input_parameters;
    
    // For Datasphere input parameters: store entity name extracted from metadata context fragment
    std::string current_entity_name_from_fragment;
};

// -------------------------------------------------------------------------------------------------

class ODataServiceClient : public ODataClient<ODataServiceResponse> {
public:
    ODataServiceClient(std::shared_ptr<HttpSender> http_client, const HttpUrl& url);
    ODataServiceClient(std::shared_ptr<HttpSender> http_client, const HttpUrl& url, std::shared_ptr<HttpAuthParams> auth_params);
    
    std::shared_ptr<ODataServiceResponse> Get(bool get_next = false) override;
    std::string GetMetadataContextUrl() override;
    
    // Override GetMetadata to handle V2 services that don't support V4 headers on service root
    Edmx GetMetadata() override;
};

// -------------------------------------------------------------------------------------------------
// Factory for creating specialized OData clients and bind data
// -------------------------------------------------------------------------------------------------

class ODataClientFactory {
public:
    struct ProbeResult {
        ODataVersion version;
        bool is_service_root;
        std::string initial_content;
        HttpUrl normalized_url;
        std::shared_ptr<HttpAuthParams> auth_params;
        
        ProbeResult() : version(ODataVersion::UNKNOWN), is_service_root(false), normalized_url("") {}
    };
    
    // Normalize query parameters and ensure $format=json is present, with control-char guard.
    static HttpUrl NormalizeUrl(const std::string& url);

    // Single probe to determine content type and version
    // max_page_size is taken here, not applied to the client afterwards, because the probe
    // response IS page one: FromProbeResult buffers it, and for an unprojected read the URL
    // never changes so that buffer is never refetched. Setting the preference after the
    // probe therefore missed the first page entirely (GitHub #185).
    static ProbeResult ProbeUrl(const std::string& url, std::shared_ptr<HttpAuthParams> auth_params,
                                std::optional<uint32_t> max_page_size = std::nullopt);

    // Lightweight schema/service-root probe: requests $top=1 when no $top is already set so
    // fallback probing never downloads an entire page. Do NOT buffer the returned body as
    // page one of a scan when $top=1 was injected.
    static ProbeResult ProbeUrlForSchema(const std::string& url, std::shared_ptr<HttpAuthParams> auth_params,
                                         bool &injected_top_one);
    
    // Create appropriate client based on probe result
    static std::shared_ptr<ODataEntitySetClient> CreateEntitySetClient(const ProbeResult& result);
    static std::shared_ptr<ODataServiceClient> CreateServiceClient(const ProbeResult& result);
    
private:
    static ProbeResult ProbeUrlInternal(const std::string& url, std::shared_ptr<HttpAuthParams> auth_params,
                                        std::optional<uint32_t> max_page_size, bool inject_top_one,
                                        bool *did_inject_top_one);

    // Helper to detect OData version from response
    static ODataVersion DetectVersionFromResponse(const std::string& content, const std::string& content_type);
    
    // Helper to detect if response is a service root document
    static bool IsServiceRootResponse(const std::string& content);
    static bool IsServiceRootRoot(yyjson_val* root);
};

} // namespace erpl_web
