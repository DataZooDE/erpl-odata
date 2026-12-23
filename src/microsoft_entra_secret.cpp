#include "microsoft_entra_secret.hpp"
#include "duckdb_compat.hpp"
#include "http_send.hpp"
#include "oauth_tokens.hpp"
#include "tracing.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/secret/secret_manager.hpp"
#include "duckdb/common/exception.hpp"
#include <fstream>
#include <chrono>
#include <mutex>

namespace erpl_web {

using erpl_odata::TokenSite;

// MicrosoftEntraSecretData implementation
bool MicrosoftEntraSecretData::HasValidToken() const {
    return !access_token.empty() && !IsTokenExpired();
}

bool MicrosoftEntraSecretData::IsTokenExpired() const {
    if (expires_at.empty()) {
        return true;
    }

    try {
        auto expiration_time = GetExpirationTime();
        auto now = std::chrono::system_clock::now();
        // Add 5-minute buffer to avoid using tokens that are about to expire
        return now >= (expiration_time - std::chrono::minutes(5));
    } catch (...) {
        return true;
    }
}

std::chrono::time_point<std::chrono::system_clock> MicrosoftEntraSecretData::GetExpirationTime() const {
    if (expires_at.empty()) {
        return std::chrono::system_clock::now();
    }

    try {
        std::time_t expiration_timestamp = std::stoll(expires_at);
        return std::chrono::system_clock::from_time_t(expiration_timestamp);
    } catch (...) {
        return std::chrono::system_clock::now();
    }
}

// Secret creation functions implementation
void CreateMicrosoftEntraSecretFunctions::Register(duckdb::ExtensionLoader &loader) {
    ERPL_TRACE_INFO("MS_ENTRA_SECRET", "Registering Microsoft Entra ID secret functions");

    std::string type = "microsoft_entra";

    // Register the secret type
    duckdb::SecretType secret_type;
    secret_type.name = duckdb_compat::Ident(type);
    secret_type.deserializer = duckdb::KeyValueSecret::Deserialize<duckdb::KeyValueSecret>;
    secret_type.default_provider = "client_credentials";

    // Register the client_credentials provider (most common for service-to-service)
    duckdb::CreateSecretFunction client_creds_function = {type, "client_credentials", InQuery<&CreateMicrosoftEntraSecretFromClientCredentials>, {}};
    duckdb_compat::AddNamedParameter(client_creds_function, "tenant_id", duckdb::LogicalType(duckdb::LogicalTypeId::VARCHAR));
    duckdb_compat::AddNamedParameter(client_creds_function, "client_id", duckdb::LogicalType(duckdb::LogicalTypeId::VARCHAR));
    duckdb_compat::AddNamedParameter(client_creds_function, "client_secret", duckdb::LogicalType(duckdb::LogicalTypeId::VARCHAR));
    duckdb_compat::AddNamedParameter(client_creds_function, "scope", duckdb::LogicalType(duckdb::LogicalTypeId::VARCHAR));
    RegisterCommonSecretParameters(client_creds_function);

    // Register the config provider (for reading credentials from file)
    duckdb::CreateSecretFunction config_function = {type, "config", InQuery<&CreateMicrosoftEntraSecretFromConfig>, {}};
    duckdb_compat::AddNamedParameter(config_function, "tenant_id", duckdb::LogicalType(duckdb::LogicalTypeId::VARCHAR));
    duckdb_compat::AddNamedParameter(config_function, "client_id", duckdb::LogicalType(duckdb::LogicalTypeId::VARCHAR));
    duckdb_compat::AddNamedParameter(config_function, "client_secret", duckdb::LogicalType(duckdb::LogicalTypeId::VARCHAR));
    duckdb_compat::AddNamedParameter(config_function, "scope", duckdb::LogicalType(duckdb::LogicalTypeId::VARCHAR));
    duckdb_compat::AddNamedParameter(config_function, "access_token", duckdb::LogicalType(duckdb::LogicalTypeId::VARCHAR));
    RegisterCommonSecretParameters(config_function);

    loader.RegisterSecretType(secret_type);
    loader.RegisterFunction(client_creds_function);
    loader.RegisterFunction(config_function);

    ERPL_TRACE_INFO("MS_ENTRA_SECRET", "Successfully registered Microsoft Entra ID secret functions");
}

duckdb::unique_ptr<duckdb::BaseSecret> CreateMicrosoftEntraSecretFunctions::CreateMicrosoftEntraSecretFromClientCredentials(
    duckdb::ClientContext &context,
    duckdb::CreateSecretInput &input) {

    ERPL_TRACE_DEBUG("MS_ENTRA_SECRET", "Creating Microsoft Entra secret with client_credentials provider");

    auto scope = input.scope;
    auto result = duckdb::make_uniq<duckdb::KeyValueSecret>(scope, input.type, input.provider, input.name);

    // Copy parameters
    auto copy_param = [&](const std::string &key) {
        auto val = input.options.find(key);
        if (val != input.options.end()) {
            result->secret_map[duckdb_compat::Ident(key)] = val->second;
            ERPL_TRACE_DEBUG("MS_ENTRA_SECRET", "Set parameter: " + key);
        }
    };

    copy_param("tenant_id");
    copy_param("client_id");
    copy_param("client_secret");
    copy_param("scope");

    // Validate required parameters
    if (result->secret_map.find("tenant_id") == result->secret_map.end()) {
        throw duckdb::InvalidInputException("'tenant_id' is required for Microsoft Entra authentication");
    }
    if (result->secret_map.find("client_id") == result->secret_map.end()) {
        throw duckdb::InvalidInputException("'client_id' is required for Microsoft Entra authentication");
    }
    if (result->secret_map.find("client_secret") == result->secret_map.end()) {
        throw duckdb::InvalidInputException("'client_secret' is required for Microsoft Entra authentication");
    }

    // Set default scope if not provided (Graph API default scope)
    if (result->secret_map.find("scope") == result->secret_map.end()) {
        result->secret_map["scope"] = duckdb::Value("https://graph.microsoft.com/.default");
        ERPL_TRACE_DEBUG("MS_ENTRA_SECRET", "Using default scope: https://graph.microsoft.com/.default");
    }

    // Store the grant type
    result->secret_map["grant_type"] = duckdb::Value("client_credentials");

    // Redact sensitive keys
    RedactCommonKeys(*result);
    MicrosoftEntraTokenManager::StartFresh(*result);

    ERPL_TRACE_INFO("MS_ENTRA_SECRET", "Successfully created Microsoft Entra secret");
    return std::move(result);
}

duckdb::unique_ptr<duckdb::BaseSecret> CreateMicrosoftEntraSecretFunctions::CreateMicrosoftEntraSecretFromConfig(
    duckdb::ClientContext &context,
    duckdb::CreateSecretInput &input) {

    ERPL_TRACE_DEBUG("MS_ENTRA_SECRET", "Creating Microsoft Entra secret with config provider");

    auto scope = input.scope;
    auto result = duckdb::make_uniq<duckdb::KeyValueSecret>(scope, input.type, input.provider, input.name);

    // Copy all provided parameters
    auto copy_param = [&](const std::string &key) {
        auto val = input.options.find(key);
        if (val != input.options.end()) {
            result->secret_map[duckdb_compat::Ident(key)] = val->second;
        }
    };

    copy_param("tenant_id");
    copy_param("client_id");
    copy_param("client_secret");
    copy_param("scope");
    copy_param("access_token");

    // Redact sensitive keys
    RedactCommonKeys(*result);
    MicrosoftEntraTokenManager::StartFresh(*result);

    ERPL_TRACE_INFO("MS_ENTRA_SECRET", "Successfully created Microsoft Entra config secret");
    return std::move(result);
}

void CreateMicrosoftEntraSecretFunctions::RegisterCommonSecretParameters(duckdb::CreateSecretFunction &function) {
    duckdb_compat::AddNamedParameter(function, "name", duckdb::LogicalType(duckdb::LogicalTypeId::VARCHAR));
}

void CreateMicrosoftEntraSecretFunctions::RedactCommonKeys(duckdb::KeyValueSecret &result) {
    result.redact_keys.insert("client_secret");
    result.redact_keys.insert("access_token");
    result.redact_keys.insert("refresh_token");
}

// Token management implementation
namespace {
std::string SecretText(const duckdb::KeyValueSecret &secret, const char *key, const std::string &otherwise = "") {
    const auto entry = secret.secret_map.find(key);
    return entry == secret.secret_map.end() ? otherwise : entry->second.ToString();
}

TokenSite EntraTokenSite(const duckdb::KeyValueSecret &secret) {
    for (const auto key : {"tenant_id", "client_id"}) {
        if (secret.secret_map.find(key) == secret.secret_map.end()) {
            throw duckdb::InvalidInputException("'%s' not found in Microsoft Entra secret", key);
        }
    }
    TokenSite site;
    site.provider.name = "Microsoft Entra";
    site.provider.token_url = MicrosoftEntraTokenManager::GetTokenUrl(SecretText(secret, "tenant_id"));
    site.provider.scope_in_every_request = true;
    site.provider.refresh_tokens_rotate = false; // Entra gives a new one, but still takes the old one
    site.client.id = SecretText(secret, "client_id");
    site.client.secret = SecretText(secret, "client_secret");
    site.client.scope = SecretText(secret, "scope", "https://graph.microsoft.com/.default");
    site.endpoint = "Microsoft Entra token endpoint";
    site.not_json = "Failed to parse Microsoft Entra token response";
    site.no_token = "access_token missing in Microsoft Entra token response";
    return site;
}

// A user's login, or one that has a refresh token for another reason. The others prove themselves with the client's secret.
bool IsDelegated(const duckdb::KeyValueSecret &secret) {
    return SecretText(secret, "grant_type") == "authorization_code" || !SecretText(secret, "refresh_token").empty();
}

// The token of client credentials. An attached catalog can replace it for as long as the secret stays as it is.
class EntraCredentials : public TokenSource {
public:
    EntraCredentials(std::string first, std::string secret_name, std::string identity)
        : first(std::move(first)), secret_name(std::move(secret_name)), identity(std::move(identity)), current(this->first) { }

    const std::string &First() const override { return first; }

    std::string Token(const std::string &rejected) override {
        if (rejected.empty()) {
            std::lock_guard<std::mutex> guard(lock);
            if (!refused) {
                return current;
            }
        }
        const auto otherwise = rejected.empty() ? first : rejected;
        auto context = QueryScope::Current();
        if (!context) {
            return otherwise;
        }
        TokenSite site;
        try {
            site = EntraTokenSite(*GetMicrosoftEntraKeyValueSecret(*context, secret_name));
        } catch (const std::exception &) {
            return otherwise; // dropped
        }
        if (erpl_odata::CredentialsIdentity(site) != identity) {
            return otherwise; // it is another login now
        }
        auto token = erpl_odata::TokenWithCredentials(site, rejected);
        std::lock_guard<std::mutex> guard(lock);
        current = token;
        refused = false;
        return token;
    }

    void Refused() override {
        {
            std::lock_guard<std::mutex> guard(lock);
            refused = true;
        }
        if (auto context = QueryScope::Current()) {
            try {
                erpl_odata::ForgetCredentialsToken(EntraTokenSite(*GetMicrosoftEntraKeyValueSecret(*context, secret_name)));
            } catch (const std::exception &) { // dropped: nobody asks for its token
            }
        }
    }

private:
    const std::string first, secret_name, identity;
    std::mutex lock;
    std::string current;
    bool refused = false;
};
} // namespace

void MicrosoftEntraTokenManager::StartFresh(const duckdb::KeyValueSecret &secret) {
    if (secret.secret_map.count("tenant_id") && secret.secret_map.count("client_id")) {
        erpl_odata::ForgetCredentialsToken(EntraTokenSite(secret));
    }
}

std::string MicrosoftEntraTokenManager::GetToken(duckdb::ClientContext &context, const duckdb::KeyValueSecret *kv_secret) {
    if (HasValidCachedToken(kv_secret)) {
        ERPL_TRACE_DEBUG("MS_ENTRA_TOKEN", "Using the token in the secret");
        return GetCachedToken(kv_secret);
    }
    QueryScope query(context);
    auto site = EntraTokenSite(*kv_secret);
    if (IsDelegated(*kv_secret)) {
        const auto refresh_token = SecretText(*kv_secret, "refresh_token");
        if (refresh_token.empty()) {
            throw duckdb::InvalidInputException(
                "Delegated Microsoft Entra token is expired and no refresh_token is available. Recreate the secret with offline_access scope.");
        }
        site.endpoint = "Microsoft Entra refresh token endpoint";
        site.not_json = "Failed to parse Microsoft Entra refresh token response";
        site.no_token = "access_token missing in Microsoft Entra refresh token response";
        erpl_odata::oauth2::TokenAnswer tokens;
        std::string why;
        if (erpl_odata::RefreshTokens(site, refresh_token, tokens, why) == erpl_odata::Refreshed::NEEDS_LOGIN) {
            throw duckdb::IOException("%s", why);
        }
        UpdateSecretWithTokens(context, kv_secret, tokens.access_token, tokens.expires_in, tokens.refresh_token);
        return tokens.access_token;
    }
    if (site.client.secret.empty()) {
        throw duckdb::InvalidInputException("'client_secret' not found in Microsoft Entra secret");
    }
    return erpl_odata::TokenWithCredentials(site, "");
}

std::shared_ptr<HttpAuthParams> MicrosoftEntraTokenManager::Login(duckdb::ClientContext &context, const duckdb::KeyValueSecret *kv_secret) {
    auto login = std::make_shared<HttpAuthParams>();
    const bool kept_in_secret = HasValidCachedToken(kv_secret);
    login->bearer_token = GetToken(context, kv_secret);
    if (!kept_in_secret && !IsDelegated(*kv_secret)) {
        login->tokens = std::make_shared<EntraCredentials>(*login->bearer_token, duckdb_compat::Str(kv_secret->GetName()),
                                                           erpl_odata::CredentialsIdentity(EntraTokenSite(*kv_secret)));
    }
    return login;
}

#ifdef ERPL_ODATA_TEST_SEAMS
static std::string &LoopbackLoginUrl() {
    static std::string url;
    return url;
}

void MicrosoftEntraTokenManager::SetLoopbackLoginUrlForTest(const std::string &url) {
    if (!url.empty() && url.compare(0, 17, "http://127.0.0.1:") != 0) {
        throw std::invalid_argument("the login URL of a test must be on 127.0.0.1");
    }
    LoopbackLoginUrl() = url;
}
#endif

static std::string LoginBaseUrl() {
#ifdef ERPL_ODATA_TEST_SEAMS
    if (!LoopbackLoginUrl().empty()) {
        return LoopbackLoginUrl();
    }
#endif
    return "https://login.microsoftonline.com";
}

std::string MicrosoftEntraTokenManager::GetTokenUrl(const std::string &tenant_id) {
    return LoginBaseUrl() + "/" + tenant_id + "/oauth2/v2.0/token";
}

std::string MicrosoftEntraTokenManager::GetAuthorizationUrl(const std::string &tenant_id) {
    return LoginBaseUrl() + "/" + tenant_id + "/oauth2/v2.0/authorize";
}

bool MicrosoftEntraTokenManager::HasValidCachedToken(const duckdb::KeyValueSecret *kv_secret) {
    // Check if token exists
    auto token_val = kv_secret->secret_map.find("access_token");
    if (token_val == kv_secret->secret_map.end()) {
        return false;
    }

    auto token_str = token_val->second.ToString();
    if (token_str.empty()) {
        return false;
    }

    // Check if token is expired
    auto expires_at_val = kv_secret->secret_map.find("expires_at");
    if (expires_at_val == kv_secret->secret_map.end()) {
        return false;
    }

    try {
        std::time_t expiration_time = std::stoll(expires_at_val->second.ToString());
        std::time_t current_time = std::time(nullptr);
        // Add 5-minute buffer
        return expiration_time > (current_time + 300);
    } catch (...) {
        return false;
    }
}

std::string MicrosoftEntraTokenManager::GetCachedToken(const duckdb::KeyValueSecret *kv_secret) {
    auto token_val = kv_secret->secret_map.find("access_token");
    if (token_val == kv_secret->secret_map.end()) {
        throw duckdb::InvalidInputException("'access_token' not found in Microsoft Entra secret");
    }
    return token_val->second.ToString();
}

void MicrosoftEntraTokenManager::UpdateSecretWithTokens(
    duckdb::ClientContext &context,
    const duckdb::KeyValueSecret *kv_secret,
    const std::string &access_token,
    int64_t expires_in,
    const std::string &refresh_token) {

    ERPL_TRACE_DEBUG("MS_ENTRA_TOKEN", "Updating secret with new token");

    // Get the secret manager
    auto &secret_manager = duckdb::SecretManager::Get(context);
    auto secret_name = duckdb_compat::Str(kv_secret->GetName());
    if (secret_name.empty()) {
        ERPL_TRACE_WARN("MS_ENTRA_TOKEN", "Secret has no name; refreshed token will not be persisted");
        return;
    }

    // Get the current secret to preserve metadata
    auto transaction = duckdb::CatalogTransaction::GetSystemCatalogTransaction(context);
    auto old_secret = secret_manager.GetSecretByName(transaction, secret_name);
    if (!old_secret) {
        ERPL_TRACE_WARN("MS_ENTRA_TOKEN", "Secret not found while persisting refreshed token: " + secret_name);
        return;
    }
    auto persist_type = old_secret->persist_type;
    auto storage_mode = old_secret->storage_mode;

    // Clone the old secret to get metadata
    auto new_secret = old_secret->secret->Clone();
    auto new_secret_kv = dynamic_cast<const duckdb::KeyValueSecret*>(new_secret.get());

    if (!new_secret_kv) {
        throw duckdb::InvalidInputException("Failed to clone secret as KeyValueSecret");
    }

    // Create a new KeyValueSecret by copying the existing one
    duckdb::KeyValueSecret updated_secret(*new_secret_kv);

    // Add the new token
    updated_secret.secret_map["access_token"] = duckdb::Value(access_token);
    if (!refresh_token.empty()) {
        updated_secret.secret_map["refresh_token"] = duckdb::Value(refresh_token);
    }

    // Calculate expiration time
    std::time_t expires_at = std::time(nullptr) + expires_in;
    updated_secret.secret_map["expires_at"] = duckdb::Value(std::to_string(expires_at));

    // Register the updated secret
    secret_manager.RegisterSecret(transaction, duckdb::make_uniq<duckdb::KeyValueSecret>(updated_secret),
                                  duckdb::OnCreateConflict::REPLACE_ON_CONFLICT, persist_type, storage_mode);

    ERPL_TRACE_INFO("MS_ENTRA_TOKEN", "Successfully updated secret with new token");
}

// Unified secret helpers
duckdb::unique_ptr<duckdb::KeyValueSecret> GetMicrosoftEntraKeyValueSecret(
    duckdb::ClientContext &context,
    const std::string &secret_name) {

    auto &secret_manager = duckdb::SecretManager::Get(context);
    auto transaction = duckdb::CatalogTransaction::GetSystemCatalogTransaction(context);
    auto secret_entry = secret_manager.GetSecretByName(transaction, secret_name);

    if (!secret_entry) {
        throw duckdb::InvalidInputException("Microsoft Entra secret '" + secret_name + "' not found. Use CREATE SECRET to create it.");
    }

    auto kv_secret = dynamic_cast<const duckdb::KeyValueSecret *>(secret_entry->secret.get());
    if (!kv_secret) {
        throw duckdb::InvalidInputException("Secret '" + secret_name + "' is not a KeyValueSecret");
    }

    // Clone to extend lifetime beyond SecretEntry unique_ptr
    return duckdb::make_uniq<duckdb::KeyValueSecret>(*kv_secret);
}

MicrosoftEntraAuthInfo ResolveMicrosoftEntraAuth(
    duckdb::ClientContext &context,
    const std::string &secret_name) {

    ERPL_TRACE_DEBUG("MS_ENTRA_AUTH", "Resolving Microsoft Entra authentication for secret: " + secret_name);

    auto kv_secret_up = GetMicrosoftEntraKeyValueSecret(context, secret_name);
    const auto *kv_secret = kv_secret_up.get();

    // Resolve tenant_id
    auto tenant_id_val = kv_secret->secret_map.find("tenant_id");
    std::string tenant_id = (tenant_id_val != kv_secret->secret_map.end())
                                ? tenant_id_val->second.ToString()
                                : "";

    // Get access token (handles caching and refresh automatically)
    auto auth_params = MicrosoftEntraTokenManager::Login(context, kv_secret);
    const auto access_token = *auth_params->bearer_token;

    ERPL_TRACE_INFO("MS_ENTRA_AUTH", "Successfully resolved Microsoft Entra authentication");
    return MicrosoftEntraAuthInfo{tenant_id, access_token, auth_params};
}

} // namespace erpl_web
