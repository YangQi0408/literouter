#pragma once

#include "lr_plugin_login.h"

namespace literouter::detail {

// Recognize the reserved namespace, including invalid or legacy names, so
// unrecognized plugin protocols can never fall back to OpenAI transport.
inline bool isPluginProtocol(std::string_view protocol) {
    if (protocol.size() < 7 || (protocol.front() != 'p' && protocol.front() != 'P')) return false;
    return toLower(protocol.substr(0, 7)) == "plugin:";
}

inline bool isPluginProtocolName(std::string_view name) {
    return !name.empty() && name.size() <= 48 &&
           std::ranges::all_of(name, [](char c) {
               return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
           });
}

inline constexpr std::string_view kJsProtocolPrefix = "plugin:js-";
inline constexpr std::size_t kMaxPluginUpload = 26 * 1024 * 1024; // JSON escaping can grow source by 6x.
bool isPluginPath(std::string_view path);
ProviderProbe probePluginProvider(const ProviderConfig &provider, int timeout_sec,
                                  std::string_view models_path);
std::expected<std::string, std::string> downloadMarketScript(std::string_view path);
nlohmann::json pluginMarketCatalog();
std::expected<nlohmann::json, std::string> pluginUi(const nlohmann::json &settings, std::string_view id);
bool validPluginOptions(const nlohmann::json &ui, const nlohmann::json &options);

class JsPlugin {
public:
    explicit JsPlugin(std::string id, nlohmann::json options);
    ~JsPlugin();
    std::expected<void, std::string> load(const std::filesystem::path &root,
                                          const std::filesystem::path &entry);
    bool has(std::string_view hook) const;
    bool wantsEvent(std::string_view event) const;
    std::vector<std::string> strategies() const;
    // null = explicit null, no value = undefined or a failed hook.
    std::optional<nlohmann::json> call(std::string_view hook, const nlohmann::json &body,
                                      const nlohmann::json &context, nlohmann::json &state,
                                      nlohmann::json *rejection = nullptr) const;
    std::uint64_t failures() const;
    std::string id;
    nlohmann::json options;
    std::string error;
    bool enabled = false;
    bool provider = false;
    bool streaming = false;
    bool declares_provider = false;
    bool codex_login = false;
    std::optional<PluginOAuth> oauth;
    std::string models_path;
    // Presets are copied into normal provider configs only by the operator.
    nlohmann::json presets;
    nlohmann::json ui;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

class JsPlugins {
public:
    void reload(const std::filesystem::path &dir);
    nlohmann::json describe(PluginLogins *logins = nullptr) const;
    std::shared_ptr<const JsPlugin> provider(std::string_view protocol) const;
    std::vector<std::shared_ptr<const JsPlugin>> snapshot() const;
    bool supportsCodexLogin() const;
    std::map<std::string, PluginOAuth, std::less<>> activeOAuth() const;
    std::expected<void, std::string> edit(std::string_view id, const nlohmann::json &change);
    // Success returns whether the detached directory was fully cleaned up.
    std::expected<bool, std::string> remove(std::string_view id);
    std::expected<std::string, std::string> install(const nlohmann::json &upload);
    std::expected<std::string, std::string> installFromMarket(std::string_view id);
private:
    void reloadLocked();
    std::mutex reload_mutex_;
    mutable std::mutex mutex_;
    std::filesystem::path directory_;
    std::vector<std::shared_ptr<const JsPlugin>> plugins_;
};

// Converts an upstream Provider's SSE into canonical OpenAI SSE. Owns the
// plugin snapshot for the lifetime of the response, even across reloads.
class JsProviderStream {
public:
    JsProviderStream(std::shared_ptr<const JsPlugin> plugin, nlohmann::json context);
    std::expected<std::string, std::string> feed(std::string_view chunk);
    std::expected<std::string, std::string> finish();

private:
    std::expected<void, std::string> dispatch(std::string &out, bool eof);
    std::shared_ptr<const JsPlugin> plugin_;
    nlohmann::json context_;
    std::string line_;
    std::string event_;
    std::string data_;
    bool data_seen_ = false;
    bool after_cr_ = false;
};

struct JsRequest {
    explicit JsRequest(std::vector<std::shared_ptr<const JsPlugin>> plugins);
    bool has(std::string_view hook) const;
    bool active() const;
    std::shared_ptr<const JsPlugin> provider(std::string_view protocol) const;
    std::optional<nlohmann::json> order(std::string_view name, const nlohmann::json &seats,
                                       const nlohmann::json &context);
    void usage(const nlohmann::json &row);
    // Applies object rewrites in installation order; null drops only SSE events.
    nlohmann::json rewrite(std::string_view hook, nlohmann::json value,
                           const nlohmann::json &context, nlohmann::json *rejection = nullptr);
    std::string events(std::string_view chunk, const nlohmann::json &context);
    std::string flushEvents();

private:
    struct Session { std::shared_ptr<const JsPlugin> plugin; nlohmann::json state; };
    std::vector<Session> sessions_;
    std::string carry_;
    bool passthrough_ = false;
};

} // namespace literouter::detail
