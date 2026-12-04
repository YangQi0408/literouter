module;

#include "lr_http.h"
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/sha.h>

module literouter.core;
import std;
import nlohmann.json;

#include "lr_plugin_login.h"

namespace literouter::detail {
namespace {
using json = nlohmann::json;
using namespace std::chrono_literals;
constexpr std::string_view kClientId = "app_EMoamEEZ73f0CkXaXp7hrann";
constexpr auto kInvalidToken = "Codex returned an invalid token response";
constexpr auto kMissingSession = "Unknown plugin login session";
const PluginOAuth kCodexOAuth{"https://auth.openai.com/oauth/authorize", "https://auth.openai.com/oauth/token",
    std::string{kClientId}, std::string{kCodexRedirect}, "openid profile email offline_access", std::string{kCodexBase}, "/responses"};

std::string base64Url(std::span<const unsigned char> bytes) {
    std::string out(4 * ((bytes.size() + 2) / 3) + 1, '\0');
    const int size = EVP_EncodeBlock(reinterpret_cast<unsigned char *>(out.data()), bytes.data(), static_cast<int>(bytes.size()));
    out.resize(static_cast<std::size_t>(size));
    std::ranges::replace(out, '+', '-');
    std::ranges::replace(out, '/', '_');
    while (out.ends_with('=')) out.pop_back();
    return out;
}

std::string randomToken() {
    std::array<unsigned char, 32> bytes{};
    return RAND_bytes(bytes.data(), static_cast<int>(bytes.size())) == 1 ? base64Url(bytes) : std::string{};
}

std::string form(const httplib::Params &params) {
    std::string out;
    for (const auto &[name, value] : params) {
        if (!out.empty()) out += '&';
        out += httplib::encode_uri_component(name) + '=' + httplib::encode_uri_component(value);
    }
    return out;
}

std::string field(const json &node, std::string_view name) {
    const auto it = node.find(name);
    return it != node.end() && it->is_string() ? it->get<std::string>() : std::string{};
}

bool visible(std::string_view value, std::size_t limit) {
    return !value.empty() && value.size() <= limit &&
           std::ranges::all_of(value, [](unsigned char c) { return c > 0x20 && c < 0x7f; });
}

std::string accountClaim(std::string_view access) {
    // This JWT is obtained from the pinned HTTPS token endpoint. Its claim is
    // only a routing hint for the upstream, not local proof of identity.
    const auto first = access.find('.');
    if (first == std::string_view::npos) return {};
    const auto last = access.find('.', first + 1);
    if (last == std::string_view::npos || last <= first + 1 || access.find('.', last + 1) != std::string_view::npos) return {};
    std::string payload{access.substr(first + 1, last - first - 1)};
    std::ranges::replace(payload, '-', '+');
    std::ranges::replace(payload, '_', '/');
    const auto padding = (4 - payload.size() % 4) % 4;
    if (padding == 3) return {};
    payload.append(padding, '=');
    std::string decoded(payload.size(), '\0');
    const int size = EVP_DecodeBlock(reinterpret_cast<unsigned char *>(decoded.data()),
                                     reinterpret_cast<const unsigned char *>(payload.data()), static_cast<int>(payload.size()));
    if (size < 0 || static_cast<std::size_t>(size) < padding) return {};
    decoded.resize(static_cast<std::size_t>(size) - padding);
    const auto claims = json::parse(decoded, nullptr, false);
    const auto auth = claims.find("https://api.openai.com/auth");
    return auth != claims.end() && auth->is_object() ? field(*auth, "chatgpt_account_id") : std::string{};
}
} // namespace

bool fixedPluginPath(std::string_view path) {
    if (path.empty() || path.front() != '/' || path.size() > 1024 || path.contains("//")) return false;
    if (!std::ranges::all_of(path, [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
               c == '/' || c == '_' || c == '-' || c == '.' || c == '~';
    })) return false;
    return std::ranges::none_of(path | std::views::split('/'), [](const auto &segment) {
        const std::string_view value{segment.begin(), segment.end()};
        return value == "." || value == "..";
    });
}

std::expected<std::optional<PluginOAuth>, std::string> pluginOAuth(const json &settings, std::string_view id) {
    constexpr auto invalid = "Invalid plugin OAuth manifest";
    const auto node = settings.find("login");
    if (node == settings.end() || (id == kCodexPlugin && *node == "codex")) return std::optional<PluginOAuth>{};
    if (id == kCodexPlugin || id == "codex" || !node->is_object() || node->value("type", json{}) != "oauth2_pkce") return std::unexpected(invalid);
    for (auto it = node->begin(); it != node->end(); ++it) {
        const auto &key = it.key();
        if (!it->is_string() || (key != "type" && key != "authorize_url" && key != "token_url" && key != "client_id" &&
            key != "redirect_uri" && key != "scope" && key != "base_url" && key != "chat_path")) return std::unexpected(invalid);
    }
    PluginOAuth oauth{field(*node, "authorize_url"), field(*node, "token_url"), field(*node, "client_id"),
        field(*node, "redirect_uri"), field(*node, "scope"), field(*node, "base_url"), field(*node, "chat_path")};
    const auto valid_url = [](std::string_view value, bool redirect, bool require_path) {
        std::string root, path, scheme;
        if (!visible(value, 2048) || !value.starts_with(redirect ? "http://" : "https://") ||
            !splitBaseUrl(value, root, path, scheme)) return false;
        const auto slash = value.find('/', root.size());
        const auto authority = std::string_view{root}.substr(scheme.size() + 3);
        if (redirect) {
            if (!(authority.starts_with("127.0.0.1:") || authority.starts_with("localhost:") || authority.starts_with("[::1]:"))) return false;
        } else {
            // splitBaseUrl already validated the optional port; keep the host
            // syntax identical for the browser and the native HTTPS client.
            const auto host = authority.substr(0, authority.find(':'));
            if (host.empty() || !std::ranges::all_of(host, [](char c) {
                return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-';
            })) return false;
        }
        return slash == std::string_view::npos ? !require_path :
            fixedPluginPath(value.substr(slash)) && (!require_path || !path.empty());
    };
    if (!valid_url(oauth.authorize_url, false, true) || !valid_url(oauth.token_url, false, true) ||
        !valid_url(oauth.redirect_uri, true, true) || !valid_url(oauth.base_url, false, false) ||
        !visible(oauth.client_id, 256) || !fixedPluginPath(oauth.chat_path) || oauth.scope.size() > 1024 ||
        !std::ranges::all_of(oauth.scope, [](unsigned char c) { return c >= 0x20 && c < 0x7f; })) return std::unexpected(invalid);
    const auto presets = settings.find("providers");
    if (presets == settings.end() || !presets->is_array() || presets->empty() ||
        !std::ranges::all_of(*presets, [&](const json &p) { return p.is_object() && field(p, "base_url") == oauth.base_url; })) {
        return std::unexpected(invalid);
    }
    if (const auto models = settings.find("models_path"); models != settings.end() &&
        (!models->is_string() || !fixedPluginPath(models->get_ref<const std::string &>()))) return std::unexpected(invalid);
    return std::optional{std::move(oauth)};
}

bool validPluginTransport(const ProviderConfig &provider, const PluginOAuth &oauth) {
    return provider.base_url == oauth.base_url && provider.api_key.empty() && provider.headers.empty();
}

PluginLogins::PluginLogins(Exchange exchange, OAuthExchange oauth_exchange) : exchange_(exchange), oauth_exchange_(oauth_exchange) {}

std::expected<json, std::string> PluginLogins::start(std::string_view provider) {
    if (provider != "codex") return std::unexpected("Unknown login provider");
    return begin({}, kCodexOAuth);
}

std::expected<json, std::string> PluginLogins::start(std::string_view id, const PluginOAuth &oauth) {
    return begin(id, oauth);
}

std::expected<json, std::string> PluginLogins::begin(std::string_view plugin, const PluginOAuth &oauth) {
    std::unique_lock lock{mutex_, std::try_to_lock};
    const auto now = std::chrono::steady_clock::now();
    if (!lock || (session_ && session_->deadline > now)) return std::unexpected("A plugin login is already in progress");
    auto id = randomToken(), state = randomToken(), verifier = randomToken();
    std::array<unsigned char, SHA256_DIGEST_LENGTH> digest{};
    if (id.empty() || state.empty() || verifier.empty() ||
        !SHA256(reinterpret_cast<const unsigned char *>(verifier.data()), verifier.size(), digest.data())) {
        return std::unexpected("Cannot create plugin login session");
    }
    httplib::Params params{
        {"client_id", oauth.client_id}, {"response_type", "code"}, {"redirect_uri", oauth.redirect_uri},
        {"state", state},
        {"code_challenge", base64Url(digest)}, {"code_challenge_method", "S256"},
    };
    if (!oauth.scope.empty()) params.emplace("scope", oauth.scope);
    if (plugin.empty()) {
        params.emplace("id_token_add_organizations", "true");
        params.emplace("codex_cli_simplified_flow", "true");
        params.emplace("originator", "literouter");
    }
    session_ = Session{id, std::move(state), std::move(verifier), now + 5min, std::string{plugin}, oauth};
    return json{{"status", "pending"}, {"id", std::move(id)}, {"url", oauth.authorize_url + '?' + form(params)}, {"redirect_uri", oauth.redirect_uri}};
}

std::expected<PluginLogins::Credential, std::string> PluginLogins::exchange(const PluginOAuth &oauth, bool codex,
    std::string data, std::string_view fallback_refresh) {
    auto reply = codex ? exchange_(data) : oauth_exchange_(oauth.token_url, data);
    if (!reply) return std::unexpected(reply.error());
    const auto invalid = codex ? kInvalidToken : "Invalid plugin OAuth token response";
    if (!reply->is_object()) return std::unexpected(invalid);
    auto access = field(*reply, "access_token"), refresh = field(*reply, "refresh_token");
    if (refresh.empty() && !reply->contains("refresh_token")) refresh = fallback_refresh;
    auto account = codex ? accountClaim(access) : std::string{};
    const auto expiry = reply->find("expires_in");
    if (!visible(access, 16384) || access.front() == '$' || (!refresh.empty() && !visible(refresh, 16384)) ||
        (reply->contains("refresh_token") && refresh.empty()) || (codex && (refresh.empty() || !visible(account, 128))) ||
        (!codex && toLower(field(*reply, "token_type")) != "bearer") ||
        expiry == reply->end() || !expiry->is_number_integer()) return std::unexpected(invalid);
    const auto ttl = expiry->get<std::int64_t>();
    if (ttl <= 0 || ttl > 30 * 86400) return std::unexpected(invalid);
    return Credential{std::move(access), std::move(refresh), std::move(account),
        std::chrono::steady_clock::now() + std::chrono::seconds(ttl)};
}

std::expected<json, std::string> PluginLogins::complete(std::string_view id, std::string_view callback) {
    std::unique_lock lock{mutex_, std::try_to_lock};
    if (!lock) return std::unexpected("Plugin login is busy");
    if (!session_ || !secureEquals(id, session_->id)) return std::unexpected(kMissingSession);
    if (session_->deadline <= std::chrono::steady_clock::now()) {
        session_.reset();
        return json{{"status", "expired"}};
    }
    const auto &redirect = session_->oauth.redirect_uri;
    constexpr auto invalid = kInvalidPluginCallback;
    if (!visible(callback, 8192) || !callback.starts_with(redirect) || callback.size() <= redirect.size() ||
        callback[redirect.size()] != '?' || callback.contains('#') || callback.contains('\\')) return std::unexpected(invalid);
    httplib::Params query;
    const auto args = callback.substr(redirect.size() + 1);
    httplib::detail::parse_query_text(args.data(), args.size(), query);
    if (query.count("state") != 1 || !secureEquals(query.find("state")->second, session_->state)) return std::unexpected(invalid);
    if (query.count("error") != 0) {
        session_.reset();
        return json{{"status", "failed"}};
    }
    if (query.count("code") != 1 || !visible(query.find("code")->second, 4096)) return std::unexpected(invalid);
    const auto session = std::move(*session_);
    session_.reset(); // A code is single-use, including after an exchange error.
    const bool codex = session.plugin.empty();
    auto token = exchange(session.oauth, codex, form({{"grant_type", "authorization_code"}, {"client_id", session.oauth.client_id},
        {"code", query.find("code")->second}, {"code_verifier", session.verifier}, {"redirect_uri", session.oauth.redirect_uri}}));
    if (!token) return std::unexpected(token.error());
    if (codex) credential_ = std::move(*token);
    else credentials_.insert_or_assign(session.plugin, std::pair{session.oauth, std::move(*token)});
    return json{{"status", "connected"}};
}

std::expected<json, std::string> PluginLogins::cancel(std::string_view id) {
    std::unique_lock lock{mutex_, std::try_to_lock};
    if (!lock) return std::unexpected("Plugin login is busy");
    if (!session_ || !secureEquals(id, session_->id)) return std::unexpected(kMissingSession);
    session_.reset();
    return json{{"status", "cancelled"}};
}

std::expected<ProviderConfig, std::string> PluginLogins::transport(const ProviderConfig &provider) {
    // Keep both URLs and all credential-bearing headers out of plugin control,
    // including configured / client-supplied header overrides.
    if (!validCodexTransport(provider)) return std::unexpected(std::string{kCodexTransportError});
    std::unique_lock lock{mutex_, std::try_to_lock};
    if (!lock) return std::unexpected("Plugin login is busy");
    if (!credential_) return std::unexpected("Sign in to the Codex subscription first");
    if (credential_->expires <= std::chrono::steady_clock::now() + 30s) {
        auto token = exchange(kCodexOAuth, true, form({{"grant_type", "refresh_token"}, {"client_id", std::string{kClientId}},
                                    {"refresh_token", credential_->refresh}}), credential_->refresh);
        if (!token) return std::unexpected(token.error());
        if (token->account != credential_->account) {
            credential_.reset();
            return std::unexpected(kInvalidToken);
        }
        credential_ = std::move(*token);
    }
    auto out = provider;
    out.protocol = "openai_responses";
    out.api_key = credential_->access;
    out.headers = {{"chatgpt-account-id", credential_->account}, {"openai-beta", "responses=experimental"},
                   {"originator", "literouter"}};
    return out;
}

std::expected<ProviderConfig, std::string> PluginLogins::transport(const ProviderConfig &provider, std::string_view id,
                                                                  const PluginOAuth &oauth) {
    if (!validPluginTransport(provider, oauth)) return std::unexpected(kPluginTransportError);
    std::unique_lock lock{mutex_, std::try_to_lock};
    if (!lock) return std::unexpected("Plugin login is busy");
    const auto it = credentials_.find(id);
    constexpr auto missing = "Sign in to the provider plugin first";
    if (it == credentials_.end() || it->second.first != oauth) return std::unexpected(missing);
    auto &credential = it->second.second;
    const auto now = std::chrono::steady_clock::now();
    if (credential.expires <= now + 30s && !credential.refresh.empty()) {
        auto token = exchange(oauth, false, form({{"grant_type", "refresh_token"}, {"client_id", oauth.client_id},
            {"refresh_token", credential.refresh}}), credential.refresh);
        if (token) credential = std::move(*token);
        else if (credential.expires <= std::chrono::steady_clock::now()) return std::unexpected(token.error());
    }
    if (credential.expires <= std::chrono::steady_clock::now()) return std::unexpected(missing);
    auto out = provider;
    out.protocol = "openai";
    out.api_key = credential.access;
    return out;
}

void PluginLogins::retain(const std::map<std::string, PluginOAuth, std::less<>> &active) {
    std::scoped_lock lock{mutex_};
    const auto retained = [&](std::string_view id, const PluginOAuth &spec) {
        const auto it = active.find(id);
        return it != active.end() && it->second == spec;
    };
    std::erase_if(credentials_, [&](const auto &entry) { return !retained(entry.first, entry.second.first); });
    if (session_ && !session_->plugin.empty() && !retained(session_->plugin, session_->oauth)) session_.reset();
}

void PluginLogins::clear() {
    std::scoped_lock lock{mutex_};
    session_.reset();
    credential_.reset();
    credentials_.clear();
}

std::string PluginLogins::status(std::string_view plugin) {
    std::unique_lock lock{mutex_, std::try_to_lock};
    if (!lock) return "busy";
    const auto now = std::chrono::steady_clock::now();
    if (session_ && session_->plugin == plugin && session_->deadline > now) return "pending";
    const Credential *credential = nullptr;
    if (plugin.empty() && credential_) credential = &*credential_;
    else if (auto it = credentials_.find(plugin); it != credentials_.end()) credential = &it->second.second;
    if (!credential) return "signed_out";
    if (credential->expires > now) return "connected";
    return credential->refresh.empty() ? "reauthorize" : "refresh_due";
}

void PluginLogins::clearCodex() {
    std::scoped_lock lock{mutex_};
    if (session_ && session_->plugin.empty()) session_.reset();
    credential_.reset();
}

bool CodexEvents::feed(std::string_view bytes) {
    for (const char c : bytes) {
        if (std::exchange(after_cr_, c == '\r') && c == '\n') continue;
        if (c != '\r' && c != '\n') {
            if (pending_.size() >= 4 * 1024 * 1024) return false;
            pending_.push_back(c);
            continue;
        }
        // Codex emits one JSON object on a data line per event.
        if (pending_.starts_with("data:")) {
            const auto event = json::parse(std::string_view{pending_}.substr(5), nullptr, false);
            const auto type = field(event, "type");
            if (type == "response.failed" || type == "error") return false;
            if (type == "response.completed" || type == "response.done" || type == "response.incomplete") {
                const auto response = event.find("response");
                if (response == event.end() || !response->is_object() || field(*response, "status") == "failed") return false;
                response_ = *response;
            }
        }
        pending_.clear();
    }
    return true;
}

const json &CodexEvents::response() const { return response_; }
} // namespace literouter::detail
