#pragma once

// Every token of this extension comes from here, over datazoo::oauth2: Microsoft Entra and SAP.
// Each function needs an open QueryScope.

#include "datazoo/oauth2/token_answer.hpp"
#include "datazoo/oauth2/provider.hpp"

#include <string>

namespace erpl_odata
{

namespace oauth2 = datazoo::oauth2;

// One client at one token endpoint, and what a user reads when it gives no token.
struct TokenSite {
    oauth2::Provider provider;
    oauth2::Client client;
    std::string endpoint = "Token endpoint";               // "<endpoint> returned HTTP 401: ..."
    std::string not_json = "Failed to parse token JSON";
    std::string no_token = "access_token missing in token response";
};

// The client credentials grant.
oauth2::TokenAnswer FetchWithCredentials(const TokenSite &site);
// The same, from the memory of this process until a minute before the token ends. `rejected`: a token that was refused, or empty.
std::string TokenWithCredentials(const TokenSite &site, const std::string &rejected);
// The next statement of anybody with this login gets a new one.
void ForgetCredentialsToken(const TokenSite &site);
// For an access token that a secret keeps: a service refused it. Remembered by this process.
void MarkRefused(const TokenSite &site, const std::string &access_token);
bool WasRefused(const TokenSite &site, const std::string &access_token);
// Whose token that is: a hash of the endpoint, the client's id and secret, and the scope.
std::string CredentialsIdentity(const TokenSite &site);

enum class Refreshed { YES, NEEDS_LOGIN };
// NEEDS_LOGIN, with the reason in `why`: the endpoint does not take the refresh token. No answer at all is an error.
// If the answer is lost, the refresh token is sent once more, and by the next statement again, also where it works once: what
// would replace it was in that answer. If the endpoint has used it up, it says so, and then a login is needed.
// Where a refresh token works once, an old one stands for its newest successor in this process.
Refreshed RefreshTokens(const TokenSite &site, std::string refresh_token, oauth2::TokenAnswer &tokens, std::string &why);

// Opens the browser and waits up to a minute for the user. `default_port`: for a redirect address on localhost that names none.
// One at a time in this process: two windows help nobody, and they would share the port.
oauth2::TokenAnswer LogInWithBrowser(const TokenSite &site, const std::string &redirect_uri, int default_port);

} // namespace erpl_odata
