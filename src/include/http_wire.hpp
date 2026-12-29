#pragma once

// Between datazoo-http and the running query: for http_send.cpp and oauth_tokens.cpp only.

#include "http_send.hpp"

#include "datazoo/http/exchange.hpp"

namespace erpl_odata
{

namespace http = datazoo::http;

// What a request to one origin needs. The query of this thread must outlive it.
struct Way {
    std::shared_ptr<http::Transport> transport;
    std::shared_ptr<http::ConnectionPool> pool;
    http::SharedGovernor *governor = nullptr; // never destroyed
    http::Canceller canceller;
    http::Policy policy;

    http::ExchangeParts Parts() const { return {*transport, *pool, *governor, http::Clock::System()}; }
};

// Throws PermissionException if enable_external_access is off and `origin` is not in erpl_odata_allowed_origins,
// and IOException outside of a query or without a usable trust store.
// `login`: the identity of whom the request is for; only it waits when the site asks for a pause. `asked`: what is sent, for the message: "HTTP GET to 'https://...'".
Way OpenWay(const http::Origin &origin, const std::string &login, const HttpParams &params, const std::string &asked);

// Only the check of OpenWay, for a login that opens a browser before it sends anything.
void RequireAccessTo(const http::Origin &origin);

// An answer that is an error everywhere: the site is busy or gives up. Never a page of data.
bool IsBusyStatus(int status);

// What a user reads if there is no answer: the words that they and our own error mapping know, then the reason.
std::string NoAnswer(const http::Attempt &attempt, const std::string &asked);

// Asks whether the query of this thread was cancelled.
http::Canceller QueryStops();
// DuckDB's own error for that.
[[noreturn]] void ThrowCancelled();

} // namespace erpl_odata
