#include "odata_url_helpers.hpp"
#include "duckdb_compat.hpp"
#include "duckdb_argument_helper.hpp"
#include "datasphere_secret.hpp"
#include "http_send.hpp"
#include "tracing.hpp"
#include "oauth_tokens.hpp"
#include "datazoo/http_duckdb/query.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/secret/secret_manager.hpp"
#include "duckdb/common/exception.hpp"
#include <map>
#include <mutex>
#include <fstream>
#include <chrono>

namespace erpl_web {

using erpl_odata::TokenSite;
using erpl_odata::oauth2::TokenAnswer;

// DatasphereSecretData implementation
bool DatasphereSecretData::HasValidToken() const {
    return !access_token.empty() && !IsTokenExpired();
}

bool DatasphereSecretData::IsTokenExpired() const {
    if (expires_at.empty()) {
        return true;
    }
    
    try {
        auto expiration_time = GetExpirationTime();
        auto now = std::chrono::system_clock::now();
        return now >= expiration_time;
    } catch (...) {
        return true;
    }
}

std::chrono::time_point<std::chrono::system_clock> DatasphereSecretData::GetExpirationTime() const {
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

void CreateDatasphereSecretFunctions::Register(duckdb::ExtensionLoader &loader) {
    std::string type = "datasphere";
    
    // Register the new type
    duckdb::SecretType secret_type;
    secret_type.name = duckdb_compat::Ident(type);
    secret_type.deserializer = duckdb::KeyValueSecret::Deserialize<duckdb::KeyValueSecret>;
    secret_type.default_provider = "oauth2";
    
    // Register the oauth2 secret provider
    duckdb::CreateSecretFunction oauth2_function = {type, "oauth2", InQuery<&CreateDatasphereSecretFromOAuth2>, {}};
    duckdb_compat::AddNamedParameter(oauth2_function, "client_id", duckdb::LogicalType(duckdb::LogicalTypeId::VARCHAR));
    duckdb_compat::AddNamedParameter(oauth2_function, "client_secret", duckdb::LogicalType(duckdb::LogicalTypeId::VARCHAR));
    duckdb_compat::AddNamedParameter(oauth2_function, "tenant_name", duckdb::LogicalType(duckdb::LogicalTypeId::VARCHAR));
    duckdb_compat::AddNamedParameter(oauth2_function, "data_center", duckdb::LogicalType(duckdb::LogicalTypeId::VARCHAR));
    duckdb_compat::AddNamedParameter(oauth2_function, "scope", duckdb::LogicalType(duckdb::LogicalTypeId::VARCHAR));
    duckdb_compat::AddNamedParameter(oauth2_function, "redirect_uri", duckdb::LogicalType(duckdb::LogicalTypeId::VARCHAR));
    // Optional for explicit grant/endpoints
    duckdb_compat::AddNamedParameter(oauth2_function, "grant_type", duckdb::LogicalType(duckdb::LogicalTypeId::VARCHAR));
    duckdb_compat::AddNamedParameter(oauth2_function, "token_url", duckdb::LogicalType(duckdb::LogicalTypeId::VARCHAR));
    RegisterCommonSecretParameters(oauth2_function);
    
    // Register the config secret provider
    duckdb::CreateSecretFunction config_function = {type, "config", InQuery<&CreateDatasphereSecretFromConfig>, {}};
    duckdb_compat::AddNamedParameter(config_function, "config_file", duckdb::LogicalType(duckdb::LogicalTypeId::VARCHAR));
    RegisterCommonSecretParameters(config_function);
    
    // Register the file secret provider
    duckdb::CreateSecretFunction file_function = {type, "file", InQuery<&CreateDatasphereSecretFromFile>, {}};
    duckdb_compat::AddNamedParameter(file_function, "filepath", duckdb::LogicalType(duckdb::LogicalTypeId::VARCHAR));
    RegisterCommonSecretParameters(file_function);
    
    loader.RegisterSecretType(secret_type);
    loader.RegisterFunction(oauth2_function);
    loader.RegisterFunction(config_function);
    loader.RegisterFunction(file_function);
}

duckdb::unique_ptr<duckdb::BaseSecret> CreateDatasphereSecretFunctions::CreateDatasphereSecretFromOAuth2(
    duckdb::ClientContext &context, 
    duckdb::CreateSecretInput &input) {
    
    auto scope = input.scope;
    auto result = duckdb::make_uniq<duckdb::KeyValueSecret>(scope, input.type, input.provider, input.name);
    
    // Copy OAuth2 configuration parameters
    auto copy_param = [&](const std::string &key) {
        auto val = input.options.find(key);
        if (val != input.options.end()) {
            result->secret_map[duckdb_compat::Ident(key)] = val->second;
        }
    };
    
    copy_param("client_id");
    copy_param("client_secret");
    copy_param("tenant_name");
    copy_param("data_center");
    copy_param("scope");
    copy_param("redirect_uri");
    copy_param("grant_type");
    copy_param("token_url");
    
    // Set default values if not provided
    if (result->secret_map.find("scope") == result->secret_map.end()) {
        result->secret_map["scope"] = duckdb::Value("default");
    }
    if (result->secret_map.find("redirect_uri") == result->secret_map.end()) {
        result->secret_map["redirect_uri"] = duckdb::Value("http://localhost:65000");
    }
    
    // Redact sensitive keys
    RedactCommonKeys(*result);
    result->redact_keys.insert("client_secret");
    
    return std::move(result);
}

duckdb::unique_ptr<duckdb::BaseSecret> CreateDatasphereSecretFunctions::CreateDatasphereSecretFromConfig(
    duckdb::ClientContext &context, 
    duckdb::CreateSecretInput &input) {
    
    auto scope = input.scope;
    auto result = duckdb::make_uniq<duckdb::KeyValueSecret>(scope, input.type, input.provider, input.name);
    
    // Get config file path
    auto config_file_val = input.options.find("config_file");
    if (config_file_val == input.options.end()) {
        throw duckdb::InvalidInputException("'config_file' parameter is required for config provider");
    }
    
    std::string config_file = config_file_val->second.ToString();
    datazoo::http::RequireFileAccess(context, config_file);
    
    // Read and parse config file
    std::ifstream ifs(config_file);
    if (!ifs.is_open()) {
        throw duckdb::IOException("Could not open config file at: " + config_file);
    }
    
    // For now, implement basic config file parsing
    // This can be enhanced to support JSON, INI, or other formats
    std::string line;
    while (std::getline(ifs, line)) {
        if (line.empty() || line[0] == '#') continue;
        
        size_t pos = line.find('=');
        if (pos != std::string::npos) {
            std::string key = line.substr(0, pos);
            std::string value = line.substr(pos + 1);
            
            // Trim whitespace
            key.erase(0, key.find_first_not_of(" \t"));
            key.erase(key.find_last_not_of(" \t") + 1);
            value.erase(0, value.find_first_not_of(" \t"));
            value.erase(value.find_last_not_of(" \t") + 1);
            
            result->secret_map[duckdb_compat::Ident(key)] = duckdb::Value(value);
        }
    }
    
    // Redact sensitive keys
    RedactCommonKeys(*result);
    result->redact_keys.insert("client_secret");
    
    return std::move(result);
}

duckdb::unique_ptr<duckdb::BaseSecret> CreateDatasphereSecretFunctions::CreateDatasphereSecretFromFile(
    duckdb::ClientContext &context, 
    duckdb::CreateSecretInput &input) {
    
    auto scope = input.scope;
    auto result = duckdb::make_uniq<duckdb::KeyValueSecret>(scope, input.type, input.provider, input.name);
    
    // Get file path
    auto filepath_val = input.options.find("filepath");
    if (filepath_val == input.options.end()) {
        throw duckdb::InvalidInputException("'filepath' parameter is required for file provider");
    }
    
    std::string filepath = filepath_val->second.ToString();
    
    // Store filepath for reference
    result->secret_map["filepath"] = duckdb::Value(filepath);
    
    // For now, just store the filepath
    // In a full implementation, you might want to read and parse the file
    // similar to how gsheets handles service account JSON files
    
    // Redact sensitive keys
    RedactCommonKeys(*result);
    result->redact_keys.insert("filepath");
    
    return std::move(result);
}

void CreateDatasphereSecretFunctions::RegisterCommonSecretParameters(duckdb::CreateSecretFunction &function) {
    // Register common parameters for all Datasphere secret providers
    duckdb_compat::AddNamedParameter(function, "name", duckdb::LogicalType(duckdb::LogicalTypeId::VARCHAR));
    duckdb_compat::AddNamedParameter(function, "scope", duckdb::LogicalType(duckdb::LogicalTypeId::VARCHAR));
}

void CreateDatasphereSecretFunctions::RedactCommonKeys(duckdb::KeyValueSecret &result) {
    // Redact common sensitive keys
    result.redact_keys.insert("client_secret");
    result.redact_keys.insert("access_token");
    result.redact_keys.insert("refresh_token");
}

namespace {
std::string SecretText(const duckdb::KeyValueSecret &secret, const char *key) {
    const auto entry = secret.secret_map.find(key);
    return entry == secret.secret_map.end() || entry->second.IsNull() ? std::string() : entry->second.ToString();
}

bool UsesClientCredentials(const duckdb::KeyValueSecret &secret) {
    return duckdb::StringUtil::Lower(SecretText(secret, "grant_type")) == "client_credentials";
}

// How SAP wants to be asked. The client's id and secret go out as they are: this token endpoint does not decode them.
TokenSite DatasphereTokenSite(const duckdb::KeyValueSecret &secret) {
    const auto text = [&](const char *key) {
        const auto entry = secret.secret_map.find(key);
        if (entry == secret.secret_map.end()) {
            throw duckdb::InvalidInputException("'%s' not found in 'datasphere' secret", key);
        }
        return entry->second.ToString();
    };
    const auto authentication_url = "https://" + SecretText(secret, "tenant_name") + ".authentication." + SecretText(secret, "data_center") + ".hana.ondemand.com";
    TokenSite site;
    site.provider.name = "SAP Datasphere";
    site.provider.authorization_url = authentication_url + "/oauth/authorize";
    site.provider.token_url = authentication_url + "/oauth/token";
    site.provider.client_authentication = erpl_odata::oauth2::ClientAuthentication::BASIC;
    site.provider.basic_percent_encoded = false;
    site.provider.default_lifetime = 0;
    site.client.id = text("client_id");
    site.client.secret = text("client_secret");
    if (!SecretText(secret, "token_url").empty()) {
        // It is about to receive the client's secret, so it gets the same gate as every other place that a Datasphere credential goes
        // to. The `config` provider copies every line of a file into the secret: a tampered file could name a foreign host here.
        site.provider.token_url = SecretText(secret, "token_url");
        RequireGatedServiceUrl(site.provider.token_url, "The Datasphere 'token_url'");
    }
    return site;
}

TokenSite ClientCredentialsSite(const duckdb::KeyValueSecret &secret) {
    auto site = DatasphereTokenSite(secret);
    if (SecretText(secret, "token_url").empty() && (SecretText(secret, "tenant_name").empty() || SecretText(secret, "data_center").empty())) {
        throw duckdb::InvalidInputException("For client_credentials, either 'token_url' must be provided or both 'tenant_name' and 'data_center' must be set in the secret");
    }
    // Default to 'apiaccess' when missing or set to 'default'
    const auto scope = SecretText(secret, "scope");
    site.client.scope = scope.empty() || duckdb::StringUtil::Lower(scope) == "default"
                            ? "openid uaa.resource dmi-api-proxy-sac-saceu10!t3650.apiaccess"
                            : scope;
    return site;
}

// Can this secret get a new token without its user? One with a token from elsewhere may have nothing to ask for another with.
bool CanRenewAlone(const duckdb::KeyValueSecret &secret, TokenSite &site) {
    if (!UsesClientCredentials(secret)) {
        return false;
    }
    try {
        site = ClientCredentialsSite(secret);
        return true;
    } catch (const duckdb::InvalidInputException &) {
        return false;
    }
}

// Did a service say no to the token that is kept? Then a new one is needed, however long it would last.
bool TokenWasRefused(const duckdb::KeyValueSecret &secret) {
    TokenSite site;
    return CanRenewAlone(secret, site) && erpl_odata::WasRefused(site, SecretText(secret, "access_token"));
}

// The token of client credentials, for the requests of one statement. A new one stays in the memory of this process: the secret is
// written by the next statement that needs one, as several threads of a scan may be here at once.
class DatasphereCredentials : public TokenSource {
public:
    DatasphereCredentials(std::string first, TokenSite site) : first(std::move(first)), site(std::move(site)), current(this->first) { }

    const std::string &First() const override { return first; }

    std::string Token(const std::string &rejected) override {
        if (rejected.empty()) {
            std::lock_guard<std::mutex> guard(lock);
            return current;
        }
        erpl_odata::MarkRefused(site, rejected);
        auto token = erpl_odata::TokenWithCredentials(site, rejected);
        std::lock_guard<std::mutex> guard(lock);
        current = token;
        return token;
    }

    void Refused() override {
        erpl_odata::MarkRefused(site, first);
        erpl_odata::ForgetCredentialsToken(site);
    }

private:
    const std::string first;
    const TokenSite site;
    std::mutex lock;
    std::string current;
};

// The lock for one login of a user. Who has the same one waits; others do not.
std::shared_ptr<std::mutex> LoginLock(const std::string &login) {
    static std::mutex guard;
    static std::map<std::string, std::weak_ptr<std::mutex>> locks;
    std::lock_guard<std::mutex> lock(guard);
    for (auto it = locks.begin(); it != locks.end();) {
        it = it->second.expired() ? locks.erase(it) : std::next(it);
    }
    auto found = locks[login].lock();
    if (!found) {
        locks[login] = found = std::make_shared<std::mutex>();
    }
    return found;
}

// A refresh token stands for the login, wherever it is kept; without one, the secret does.
std::string LoginOf(duckdb::ClientContext &context, const duckdb::KeyValueSecret &secret) {
    const auto refresh_token = SecretText(secret, "refresh_token");
    const auto place = refresh_token.empty() ? std::to_string(reinterpret_cast<uintptr_t>(context.db.get())) + "|" + duckdb_compat::Str(secret.GetName())
                                             : std::string();
    erpl_odata::oauth2::LoginParts parts;
    parts.provider = "datasphere";
    parts.site = SecretText(secret, "token_url") + "|" + SecretText(secret, "tenant_name") + "|" + SecretText(secret, "data_center");
    parts.client_id = SecretText(secret, "client_id");
    parts.login = refresh_token + "|" + place;
    return erpl_odata::oauth2::LoginIdentity(parts);
}
} // namespace

// Token management implementation
std::string DatasphereTokenManager::GetToken(duckdb::ClientContext &context, const duckdb::KeyValueSecret *kv_secret) {
    // Check if we have a valid cached token
    if (HasValidCachedToken(kv_secret) && !TokenWasRefused(*kv_secret)) {
        return GetCachedToken(kv_secret);
    }
    
    QueryScope query(context);
    // Once at a time for a login of a user, as a refresh token of SAP works once. Who waited here finds the tokens of the first one, in
    // the secret or in RefreshTokens().
    std::shared_ptr<std::mutex> login_lock;
    std::unique_lock<std::mutex> one_login;
    duckdb::unique_ptr<duckdb::KeyValueSecret> latest;
    if (!UsesClientCredentials(*kv_secret)) {
        login_lock = LoginLock(LoginOf(context, *kv_secret));
        one_login = LockInQuery(*login_lock);
        latest = GetDatasphereKeyValueSecret(context, duckdb_compat::Str(kv_secret->GetName()));
        kv_secret = latest.get();
        if (HasValidCachedToken(kv_secret)) {
            return GetCachedToken(kv_secret);
        }
    }

    const TokenAnswer new_tokens = PerformOAuth2Flow(context, kv_secret);
    
    // Update the secret with new tokens
    UpdateSecretWithTokens(context, kv_secret, new_tokens);
    
    // Return the new token directly instead of trying to read from potentially stale secret
    return new_tokens.access_token;
}

std::shared_ptr<HttpAuthParams> DatasphereTokenManager::Login(duckdb::ClientContext &context, const duckdb::KeyValueSecret *kv_secret) {
    auto login = std::make_shared<HttpAuthParams>();
    login->bearer_token = GetToken(context, kv_secret);
    TokenSite site;
    if (CanRenewAlone(*kv_secret, site)) {
        login->tokens = std::make_shared<DatasphereCredentials>(*login->bearer_token, std::move(site));
    }
    return login;
}

void DatasphereTokenManager::UpdateSecretWithTokens(
    duckdb::ClientContext &context, 
    const duckdb::KeyValueSecret *kv_secret,
    const TokenAnswer &tokens) {
    
    // Get the secret manager
    auto &secret_manager = duckdb::SecretManager::Get(context);
    auto secret_name = duckdb_compat::Str(kv_secret->GetName());
    
    // Get the current secret to preserve metadata
    auto transaction = duckdb::CatalogTransaction::GetSystemCatalogTransaction(context);
    auto old_secret = secret_manager.GetSecretByName(transaction, secret_name);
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
    
    // Add the new tokens
    updated_secret.secret_map["access_token"] = duckdb::Value(tokens.access_token);
    updated_secret.secret_map["refresh_token"] = duckdb::Value(tokens.refresh_token);
    updated_secret.secret_map["expires_at"] = duckdb::Value(std::to_string(std::time(nullptr) + tokens.expires_in));
    updated_secret.secret_map["token_type"] = duckdb::Value("Bearer");
    updated_secret.secret_map["scope"] = duckdb::Value(tokens.scope);
    
    // Register the updated secret
    secret_manager.RegisterSecret(transaction, duckdb::make_uniq<duckdb::KeyValueSecret>(updated_secret),
                                  duckdb::OnCreateConflict::REPLACE_ON_CONFLICT, persist_type, storage_mode);
}

bool DatasphereTokenManager::HasValidCachedToken(const duckdb::KeyValueSecret *kv_secret) {
    // Check if token exists
    auto token_val = kv_secret->secret_map.find("access_token");
    if (token_val == kv_secret->secret_map.end()) {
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
        return expiration_time > current_time;
    } catch (...) {
        return false;
    }
}

std::string DatasphereTokenManager::GetCachedToken(const duckdb::KeyValueSecret *kv_secret) {
    auto token_val = kv_secret->secret_map.find("access_token");
    if (token_val == kv_secret->secret_map.end()) {
        throw duckdb::InvalidInputException("'access_token' not found in 'datasphere' secret");
    }
    return token_val->second.ToString();
}

namespace {
// The clients that SAP delivers prove themselves in a header, a customer's own in the form.
bool IsPreDeliveredClient(const std::string &id) {
    return (id.compare(0, 3, "sb-") == 0 && id.find("!b") != std::string::npos) || (id.size() == 36 && id.find('-') != std::string::npos);
}
} // namespace

TokenAnswer DatasphereTokenManager::PerformOAuth2Flow(duckdb::ClientContext &context, const duckdb::KeyValueSecret *kv_secret) {
    QueryScope query(context);
    const auto text = [&](const char *key) { return SecretText(*kv_secret, key); };
    if (UsesClientCredentials(*kv_secret)) {
        auto tokens = erpl_odata::FetchWithCredentials(ClientCredentialsSite(*kv_secret));
        if (tokens.scope.empty()) {
            tokens.scope = text("scope");
        }
        return tokens;
    }

    auto site = DatasphereTokenSite(*kv_secret);
    for (const auto key : {"tenant_name", "data_center"}) {
        if (text(key).empty()) {
            throw duckdb::InvalidInputException("'%s' not found in 'datasphere' secret", key);
        }
    }
    if (!IsPreDeliveredClient(site.client.id)) {
        site.provider.client_authentication = erpl_odata::oauth2::ClientAuthentication::BODY;
    }
    site.client.scope = text("scope").empty() ? "default" : text("scope");
    if (!text("refresh_token").empty()) {
        site.provider.errors_keep_refresh_token = true;
        TokenAnswer tokens;
        std::string why;
        if (erpl_odata::RefreshTokens(site, text("refresh_token"), tokens, why) == erpl_odata::Refreshed::YES) {
            if (tokens.scope.empty()) {
                tokens.scope = text("scope");
            }
            return tokens;
        }
        ERPL_TRACE_INFO("DATASPHERE_SECRET", "The stored login has ended, a new one is needed: " + why);
    }
    const auto redirect_uri = text("redirect_uri").empty() ? "http://localhost:65000" : text("redirect_uri");
    return erpl_odata::LogInWithBrowser(site, redirect_uri, 65000);
}

// ----------------------------------------------------------------------------
// Unified secret helpers
// ----------------------------------------------------------------------------
duckdb::unique_ptr<duckdb::KeyValueSecret> GetDatasphereKeyValueSecret(duckdb::ClientContext &context, const std::string &secret_name) {
    auto &secret_manager = duckdb::SecretManager::Get(context);
    auto transaction = duckdb::CatalogTransaction::GetSystemCatalogTransaction(context);
    auto secret_entry = secret_manager.GetSecretByName(transaction, secret_name);
    if (!secret_entry) {
        throw duckdb::InvalidInputException("Datasphere secret '" + secret_name + "' not found. Use CREATE SECRET to create it.");
    }
    auto kv_secret = dynamic_cast<const duckdb::KeyValueSecret *>(secret_entry->secret.get());
    if (!kv_secret) {
        throw duckdb::InvalidInputException("Secret '" + secret_name + "' is not a KeyValueSecret");
    }
    // Clone to extend lifetime beyond SecretEntry unique_ptr
    return duckdb::make_uniq<duckdb::KeyValueSecret>(*kv_secret);
}

DatasphereAuthInfo ResolveDatasphereAuth(duckdb::ClientContext &context, const std::string &secret_name) {
    auto kv_secret_up = GetDatasphereKeyValueSecret(context, secret_name);
    const auto *kv_secret = kv_secret_up.get();

    // Resolve tenant and data center
    // Missing keys are reported as bad input naming the secret and the field. TryGetValue
    // with error_on_missing throws InternalException, which invalidates the database
    // instance over a typo in a CREATE SECRET (GitHub #243).
    auto tenant = RequireSecretValue(*kv_secret, "tenant_name", secret_name);
    auto data_center = RequireSecretValue(*kv_secret, "data_center", secret_name);

    // Token: use the public GetToken method which handles caching and refresh automatically
    auto auth_params = DatasphereTokenManager::Login(context, kv_secret);
    const std::string access_token = *auth_params->bearer_token;

    if (access_token.empty()) {
        throw duckdb::InvalidInputException("Datasphere secret '" + secret_name + "' does not contain a valid access_token. Please authenticate first using the OAuth2 flow.");
    }

    return DatasphereAuthInfo{tenant, data_center, access_token, auth_params};
}

} // namespace erpl_web
