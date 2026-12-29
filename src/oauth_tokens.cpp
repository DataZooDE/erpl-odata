#include "oauth_tokens.hpp"

#include "http_wire.hpp"
#include "tracing.hpp"

#include "datazoo/oauth2/grants.hpp"
#include "datazoo/oauth2/loopback.hpp"
#include "datazoo/oauth2/oauth2_browser.hpp"

#include "duckdb/common/exception/http_exception.hpp"
#include "duckdb/common/printer.hpp"
#include "yyjson.hpp"

#include <map>
#include <mutex>

namespace erpl_odata
{

namespace
{
constexpr std::chrono::seconds LOGIN_TIME {60};

oauth2::TokenStore &Tokens()
{
    static auto store = new oauth2::TokenStore(); // never destroyed; a forked child keeps the tokens
    return *store;
}

// What a refresh token that works once was exchanged for. The secret has it too, but another query sees that only after the
// transaction of the first one, which can be a long scan.
struct Successor {
    oauth2::TokenAnswer tokens;
    std::chrono::steady_clock::time_point ends;
};
std::mutex successors_lock;

std::map<std::string, Successor> &Successors()
{
    static auto map = new std::map<std::string, Successor>();
    return *map;
}

std::string LoginOf(const TokenSite &site, const std::string &refresh_token)
{
    oauth2::LoginParts parts;
    parts.provider = "refresh_token";
    parts.site = site.provider.token_url;
    parts.client_id = site.client.id;
    parts.login = refresh_token;
    parts.scope = CredentialsIdentity(site); // the client secret counts too
    return oauth2::LoginIdentity(parts);
}

// The newest successor of `refresh_token`. True if its access token still counts: then it is in `tokens`.
bool FindSuccessor(const TokenSite &site, std::string &refresh_token, oauth2::TokenAnswer &tokens)
{
    std::lock_guard<std::mutex> guard(successors_lock);
    const auto now = std::chrono::steady_clock::now();
    for (;;) {
        const auto found = Successors().find(LoginOf(site, refresh_token));
        if (found == Successors().end()) {
            return false;
        }
        const auto &next = found->second;
        if (now < next.ends) {
            tokens = next.tokens;
            tokens.expires_in = std::chrono::duration_cast<std::chrono::seconds>(next.ends - now).count();
            return true;
        }
        if (next.tokens.refresh_token == refresh_token) {
            return false;
        }
        refresh_token = next.tokens.refresh_token;
    }
}

// A text field of a JSON object. False if `body` is none.
bool TextOf(const std::string &body, const char *name, std::string &out)
{
    std::unique_ptr<duckdb_yyjson::yyjson_doc, decltype(&duckdb_yyjson::yyjson_doc_free)> doc(
        duckdb_yyjson::yyjson_read(body.c_str(), body.size(), 0), duckdb_yyjson::yyjson_doc_free);
    auto root = doc ? duckdb_yyjson::yyjson_doc_get_root(doc.get()) : nullptr;
    if (!root || !duckdb_yyjson::yyjson_is_obj(root)) {
        return false;
    }
    auto value = duckdb_yyjson::yyjson_obj_get(root, name);
    out = value && duckdb_yyjson::yyjson_is_str(value) ? duckdb_yyjson::yyjson_get_str(value) : "";
    return true;
}

// One token request: how it goes out, and what came back last.
class TokenRequest
{
public:
    explicit TokenRequest(const TokenSite &site)
        : site(site), asked("HTTP POST to '" + site.provider.token_url + "'"),
          way(OpenWay(http::ParseUrl(site.provider.token_url).origin, CredentialsIdentity(site), HttpParams(), asked))
    {
    }

    oauth2::TokenAccess Access()
    {
        oauth2::TokenAccess access {way.Parts()};
        access.policy = way.policy;
        access.policy.judge = [usual = way.policy.judge](const http::Attempt &answered) {
            return answered.response.status == 401 ? http::Judgement() : usual(answered); // about the login itself: asking again is no use
        };
        access.policy.observe = [this, log = way.policy.observe](const http::Request &request, const http::Attempt &attempt) {
            last = attempt;
            if (log) {
                log(request, attempt);
            }
        };
        return access;
    }

    const http::Canceller &Canceller() const { return way.canceller; }

    // The endpoint may have done what it was asked for, and its answer did not arrive.
    bool LostAnswer() const { return !last.Answered() && last.sent != http::Sent::NO; }
    bool Cancelled() const { return last.failure == http::Failure::CANCELLED; }

    // What a user reads.
    std::string Explain(const oauth2::LoginError &e, const std::vector<std::string> &secrets) const
    {
        if (last.failure == http::Failure::NONE && last.response.status == 0) {
            return e.what(); // nothing was sent
        }
        if (!last.Answered()) {
            return NoAnswer(last, asked);
        }
        const auto status = last.response.status;
        std::string text;
        const bool json = TextOf(last.response.body, status / 100 == 2 ? "access_token" : "error_description", text);
        if (status / 100 == 2) {
            return !json ? site.not_json : text.empty() ? site.no_token : e.what();
        }
        if (IsBusyStatus(status)) {
            return "Request returned HTTP " + std::to_string(status) + " for " + asked;
        }
        text = oauth2::CleanText(text, secrets);
        return site.endpoint + " returned HTTP " + std::to_string(status) + (text.empty() ? "" : ": " + text);
    }

    // `secrets`: beside the client's
    [[noreturn]] void Throw(const oauth2::LoginError &e, std::vector<std::string> secrets) const
    {
        if (e.problem == oauth2::LoginProblem::CANCELLED) {
            ThrowCancelled();
        }
        secrets.push_back(site.client.secret);
        const auto text = Explain(e, secrets);
        ERPL_TRACE_ERROR("OAUTH2", text);
        throw duckdb::IOException("%s", text);
    }

private:
    const TokenSite &site;
    std::string asked;
    Way way;
    http::Attempt last;
};

// For the token store, which keeps a failure for everybody who waits: only a LoginError, with its final text.
class CredentialsGrant : public oauth2::Grant
{
public:
    explicit CredentialsGrant(const TokenSite &site) : site(site) { }

    Result Fetch(const std::string &, const http::Canceller &canceller) override
    {
        TokenRequest request(site);
        try {
            return oauth2::ClientCredentialsGrant(request.Access(), site.provider, site.client).Fetch("", canceller);
        } catch (const oauth2::LoginError &e) {
            if (e.problem == oauth2::LoginProblem::CANCELLED) {
                throw;
            }
            throw oauth2::LoginError(e.problem, request.Explain(e, {site.client.secret}), e.error);
        }
    }

private:
    const TokenSite &site;
};

// A site that cannot work, as DuckDB's own kind of error.
template <class F>
auto Checked(F &&run) -> decltype(run())
{
    try {
        return run();
    } catch (const std::invalid_argument &e) {
        throw duckdb::InvalidInputException("%s", std::string(e.what()));
    }
}

// Where to listen for `redirect_uri`. An address that is not on this computer belongs to somebody who forwards it: then, as ever, the
// default port.
std::string ListenAt(const std::string &redirect_uri, int default_port)
{
    try {
        oauth2::ParseRedirect(redirect_uri);
        return redirect_uri;
    } catch (const std::invalid_argument &) {
        const auto path = HttpUrl(redirect_uri).Path();
        return "http://localhost:" + std::to_string(default_port) + (path.empty() ? "/" : path);
    }
}

void AskUser(const std::string &url, const std::string &listening)
{
    duckdb::Printer::Print("\nA login is needed. Open this address in a browser, if it does not open by itself:\n\n    " + url +
                           "\n\nSign in with your company's account and grant access. This query waits for a minute.\n");
    std::string why;
    if (!erpl_web::OAuth2Browser::CanOpenBrowser()) {
        why = "no graphical session was detected (DISPLAY and WAYLAND_DISPLAY are unset, or xdg-open is not installed)";
    } else {
        try {
            erpl_web::OAuth2Browser::OpenUrl(url);
        } catch (const std::exception &e) {
            why = e.what();
        }
    }
    if (!why.empty()) {
        ERPL_TRACE_WARN("OAUTH2", "Could not open a browser: " + why);
        const auto port = std::to_string(oauth2::ParseRedirect(listening).port);
        duckdb::Printer::Print("Could not open a browser: " + why + ".\nIf the browser runs on another computer, first forward the port " +
                               "to this one, e.g. ssh -L " + port + ":localhost:" + port + " <this computer>\n");
    }
}
} // namespace

std::string CredentialsIdentity(const TokenSite &site)
{
    oauth2::LoginParts parts;
    parts.provider = "client_credentials";
    parts.site = site.provider.token_url;
    parts.client_id = site.client.id;
    parts.scope = site.client.scope;
    parts.login = site.client.secret;
    return oauth2::LoginIdentity(parts);
}

oauth2::TokenAnswer FetchWithCredentials(const TokenSite &site)
{
    return Checked([&] {
        TokenRequest request(site);
        try {
            return oauth2::ClientCredentialsGrant(request.Access(), site.provider, site.client).Fetch("", request.Canceller()).tokens;
        } catch (const oauth2::LoginError &e) {
            request.Throw(e, {});
        }
    });
}

std::string TokenWithCredentials(const TokenSite &site, const std::string &rejected)
{
    // also for a token that is in memory
    RequireAccessTo(Checked([&] { return http::ParseUrl(site.provider.token_url).origin; }));
    return Checked([&] {
        CredentialsGrant grant(site);
        try {
            return Tokens().AccessToken(CredentialsIdentity(site), rejected, QueryStops(), grant);
        } catch (const oauth2::LoginError &e) {
            if (e.problem == oauth2::LoginProblem::CANCELLED) {
                ThrowCancelled();
            }
            throw duckdb::IOException("%s", std::string(e.what()));
        }
    });
}

void ForgetCredentialsToken(const TokenSite &site)
{
    Tokens().Forget(CredentialsIdentity(site));
}

namespace
{
// The store remembers used refresh tokens; these are none of them. Whatever scope was asked for: the answer may have named another.
std::string AsRefused(const std::string &access_token)
{
    return "access token " + access_token;
}

std::string AnyScope(TokenSite site)
{
    site.client.scope.clear();
    return CredentialsIdentity(site);
}
} // namespace

void MarkRefused(const TokenSite &site, const std::string &access_token)
{
    Tokens().Spend(AnyScope(site), AsRefused(access_token));
}

bool WasRefused(const TokenSite &site, const std::string &access_token)
{
    return Tokens().Spent(AnyScope(site), AsRefused(access_token));
}

Refreshed RefreshTokens(const TokenSite &site, std::string refresh_token, oauth2::TokenAnswer &tokens, std::string &why)
{
    RequireAccessTo(Checked([&] { return http::ParseUrl(site.provider.token_url).origin; })); // also for a token that is in memory
    const bool works_once = site.provider.refresh_tokens_rotate;
    if (works_once && FindSuccessor(site, refresh_token, tokens)) {
        return Refreshed::YES;
    }
    const auto login = CredentialsIdentity(site);
    return Checked([&] {
        for (bool again = true;; again = false) {
            TokenRequest request(site);
            try {
                // The store only remembers which refresh tokens are used up. The secret keeps the login.
                tokens = oauth2::RefreshGrant(request.Access(), site.provider, site.client, Tokens(), login, nullptr, nullptr)
                             .Fetch(refresh_token, request.Canceller())
                             .tokens;
                if (works_once) {
                    std::lock_guard<std::mutex> guard(successors_lock);
                    Successors()[LoginOf(site, refresh_token)] = {tokens, std::chrono::steady_clock::now() + std::chrono::seconds(tokens.expires_in)};
                }
                return Refreshed::YES;
            } catch (const oauth2::LoginError &e) {
                if (request.LostAnswer()) {
                    Tokens().Unspend(login, refresh_token);
                    if (request.Cancelled()) {
                        ThrowCancelled();
                    }
                    if (works_once && again) {
                        ERPL_TRACE_INFO("OAUTH2", "The answer to a refresh was lost, it is sent once more");
                        continue; // the others are repeated by the library
                    }
                } else if (e.NeedsLogin() || e.problem == oauth2::LoginProblem::REFUSED) {
                    why = request.Explain(e, {site.client.secret, refresh_token});
                    return Refreshed::NEEDS_LOGIN;
                }
                request.Throw(e, {refresh_token});
            }
        }
    });
}

oauth2::TokenAnswer LogInWithBrowser(const TokenSite &site, const std::string &redirect_uri, int default_port)
{
    return Checked([&] {
        RequireAccessTo(http::ParseUrl(site.provider.authorization_url).origin); // before a browser opens
        RequireAccessTo(http::ParseUrl(site.provider.token_url).origin);         // token exchange happens after login
        static std::mutex one_browser;
        const auto lock = LockInQuery(one_browser);
        const auto listen_at = ListenAt(redirect_uri, default_port);
        const auto login = oauth2::StartLogin(site.provider, site.client, redirect_uri);
        std::string code;
        try {
            oauth2::LoopbackListener listener(listen_at);
            AskUser(login.url, listen_at);
            auto canceller = QueryStops();
            canceller.deadline = std::chrono::steady_clock::now() + LOGIN_TIME;
            code = listener.Wait(login, site.provider.name, canceller);
        } catch (const oauth2::LoginError &e) {
            if (e.problem == oauth2::LoginProblem::CANCELLED) {
                ThrowCancelled();
            }
            throw duckdb::IOException("%s", e.problem == oauth2::LoginProblem::DEADLINE
                                                ? "Timeout waiting for OAuth2 callback: " + std::string(e.what()) +
                                                      ". Either the login was not finished in the browser, or the browser runs on another "
                                                      "computer and the port is not forwarded, or the redirect address of the application "
                                                      "is another one"
                                                : std::string(e.what()));
        } catch (const std::invalid_argument &) {
            throw;
        } catch (const std::runtime_error &e) { // the port is in use
            throw duckdb::IOException("%s", std::string(e.what()));
        }
        TokenRequest request(site);
        try {
            return oauth2::ExchangeCode(request.Access(), site.provider, site.client, login, code, request.Canceller());
        } catch (const oauth2::LoginError &e) {
            request.Throw(e, {code, login.verifier});
        }
    });
}

} // namespace erpl_odata
