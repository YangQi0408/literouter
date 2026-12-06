#pragma once

namespace literouter::detail {

inline constexpr std::string_view kCodexPlugin = "codex-subscription";
inline constexpr std::string_view kCompactorPlugin = "context-compactor";
inline constexpr std::string_view kCodexBase = "https://chatgpt.com/backend-api/codex";
inline constexpr std::string_view kCodexRedirect = "http://localhost:1455/auth/callback";
inline constexpr std::string_view kCodexTransportError =
    "Codex subscription requires its fixed endpoint and no custom credentials or headers";
inline bool validCodexTransport(const ProviderConfig &provider) {
    return provider.base_url == kCodexBase && provider.api_key.empty() && provider.headers.empty();
}

// Sends only to the fixed OpenAI token endpoint. Public client metadata is
// not a credential; the returned tokens never cross into the JS runtime.
std::expected<nlohmann::json, std::string> exchangeCodexToken(std::string_view form);
std::expected<nlohmann::json, std::string> exchangePluginToken(std::string_view url, std::string_view form);
inline constexpr auto kInvalidPluginCallback = "Invalid plugin callback URL or state";
inline constexpr auto kPluginTransportError = "OAuth provider requires its declared endpoint and no custom credentials or headers";

struct PluginOAuth {
    std::string authorize_url, token_url, client_id, redirect_uri, scope, base_url, chat_path;
    bool operator==(const PluginOAuth &) const = default;
};

std::expected<std::optional<PluginOAuth>, std::string> pluginOAuth(const nlohmann::json &settings, std::string_view id);
bool validPluginTransport(const ProviderConfig &provider, const PluginOAuth &oauth);
bool fixedPluginPath(std::string_view path);
std::expected<nlohmann::json, std::string> requestPluginAction(const ProviderConfig &transport, std::string_view path,
                                                            bool post, const nlohmann::json &fields);
ProviderProbe probeCodexModels(const ProviderConfig &transport, int timeout_sec);
UpstreamResult postCodexBuffered(const ProviderConfig &transport, std::string_view body);

class PluginLogins {
public:
    using Exchange = std::expected<nlohmann::json, std::string> (*)(std::string_view);
    using OAuthExchange = std::expected<nlohmann::json, std::string> (*)(std::string_view, std::string_view);
    explicit PluginLogins(Exchange exchange = exchangeCodexToken, OAuthExchange oauth_exchange = exchangePluginToken);
    std::expected<nlohmann::json, std::string> start(std::string_view provider);
    std::expected<nlohmann::json, std::string> start(std::string_view id, const PluginOAuth &oauth);
    std::expected<nlohmann::json, std::string> complete(std::string_view id, std::string_view callback);
    std::expected<nlohmann::json, std::string> cancel(std::string_view id);
    std::expected<ProviderConfig, std::string> transport(const ProviderConfig &provider);
    std::expected<ProviderConfig, std::string> transport(const ProviderConfig &provider, std::string_view id, const PluginOAuth &oauth);
    void clear();
    void clearCodex();
    std::string status(std::string_view plugin);
    void retain(const std::map<std::string, PluginOAuth, std::less<>> &active);

private:
    struct Session {
        std::string id, state, verifier;
        std::chrono::steady_clock::time_point deadline;
        std::string plugin;
        PluginOAuth oauth;
    };
    struct Credential {
        std::string access, refresh, account;
        std::chrono::steady_clock::time_point expires;
    };
    std::expected<nlohmann::json, std::string> begin(std::string_view plugin, const PluginOAuth &oauth);
    std::expected<Credential, std::string> exchange(const PluginOAuth &oauth, bool codex, std::string form,
                                                    std::string_view fallback_refresh = {});
    Exchange exchange_;
    OAuthExchange oauth_exchange_;
    std::mutex mutex_;
    std::optional<Session> session_;
    std::optional<Credential> credential_;
    std::map<std::string, std::pair<PluginOAuth, Credential>, std::less<>> credentials_;
};

// Incrementally recognizes terminal Responses events without buffering a
// whole stream. Buffered callers use the final snapshot, streaming callers
// use it to detect a truncated or failed stream.
class CodexEvents {
public:
    bool feed(std::string_view bytes);
    const nlohmann::json &response() const;

private:
    std::string pending_;
    nlohmann::json response_;
    bool after_cr_ = false;
};

} // namespace literouter::detail
