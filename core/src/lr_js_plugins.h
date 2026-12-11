#pragma once

#include "lr_plugin_login.h"

namespace gale::detail {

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
// One GET over resolveSourceUrls(url, china_mirror). Only GitHub raw, jsDelivr
// and loopback http are accepted, so a config field cannot turn this into an
// arbitrary fetcher. `max_bytes` caps the body; larger replies fail closed.
std::expected<std::string, std::string> downloadMarketUrl(std::string_view url, bool china_mirror,
                                                          std::size_t max_bytes = 2 * 1024 * 1024);
// The merged catalog: the live dist index when reachable, the built-in #embed
// snapshot otherwise. Cached for ten minutes unless `force_refresh`.
nlohmann::json pluginMarketCatalog(bool china_mirror = false, bool force_refresh = false);
// The entry for `id` in pluginMarketCatalog(), or null. Shared by install and
// the per-plugin update check so both read the same validated shape.
nlohmann::json pluginMarketEntry(std::string_view id, bool china_mirror, bool force_refresh = false);
// True when `dist_path` is exactly `files/<id>/<file>` with a portable name.
bool validMarketDistPath(std::string_view dist_path);

// `.gale-meta.json`, the per-plugin provenance file the marketplace writes
// next to the manifest. Missing or unreadable yields an empty object. The
// pre-rename `.literouter-meta.json` is still read, so a plugin installed by an
// older build keeps its version and auto-update choice.
inline constexpr std::string_view kPluginMetaFile = ".gale-meta.json";
inline constexpr std::string_view kLegacyPluginMetaFile = ".literouter-meta.json";
nlohmann::json readPluginMeta(const std::filesystem::path &dir);
// The plugin manifest in `dir`: `gale.json`, or the pre-rename
// `literouter.json` when that is the only one present. Empty when neither
// exists. Writes always use `gale.json`.
inline constexpr std::string_view kPluginManifestFile = "gale.json";
inline constexpr std::string_view kLegacyPluginManifestFile = "literouter.json";
std::filesystem::path pluginManifestPath(const std::filesystem::path &dir);
inline std::filesystem::path pluginDirectory(const std::filesystem::path &root, std::string_view id) {
    return root.empty() ? std::filesystem::path{} : root / pathFromUtf8(id);
}
bool writePluginMeta(const std::filesystem::path &dir, const nlohmann::json &meta);
// auto_update defaults to on only for official/`gale` plugins that are
// neither pinned nor disabled; an explicit "on"/"off" wins unless pinned.
bool pluginAutoUpdateEffective(const nlohmann::json &meta);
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
    std::expected<std::string, std::string> installFromMarket(std::string_view id, bool china_mirror = false);
    // Reads every installed plugin's market version and, when `apply_auto_updates`,
    // updates the ones whose policy says so. Returns {checked, updated, plugins}.
    nlohmann::json checkPluginUpdates(bool china_mirror, bool apply_auto_updates);
    // Downloads the catalog version and swaps files in place, keeping options,
    // enabled and auto_update.
    std::expected<void, std::string> updatePlugin(std::string_view id, bool china_mirror);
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

} // namespace gale::detail
