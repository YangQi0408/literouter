// The native console's request/response logic: no sockets, no widgets.
//
// Everything here is a function of (status, body), so it is exercised by
// `tests/test_console.cpp` on a machine with no display and no gateway. The
// transport and the view live in `app.cpp`; keeping them apart is what makes
// the rules below testable at all, and the rules are the part that can silently
// corrupt a config file.
//
// Header-only on purpose: mcpp builds one binary per `tests/*.cpp`, and a test
// that includes this file needs no link step against the application target.
#pragma once

#include "autostart.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <ranges>
#include <array>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <format>
#include <regex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace lrdesktop {

using Json = nlohmann::json;

// ── copy ────────────────────────────────────────────────────────────────────

struct Label {
    const char *en;
    const char *zh;
};

inline constexpr std::array pages{
    Label{"Overview", "概览"}, Label{"Providers", "中转站"}, Label{"Routes", "路由"},
    Label{"Logs", "日志"},     Label{"Plugins", "插件"},     Label{"Settings", "设置"}};

// Resolved once: a window that switched language mid-run would need a
// re-composition hook this console has no other reason to carry.
inline bool chinese() {
    for (const char *var : {"LITEROUTER_LANG", "LC_ALL", "LC_MESSAGES", "LANG"}) {
        const char *value = std::getenv(var);
        if (value != nullptr && *value != '\0' && std::string_view{value} != "auto") {
            return std::string_view{value}.starts_with("zh");
        }
    }
    return false;
}

// The language is a parameter so a test can read both columns from one
// process: `chinese()` resolves once, which is right for a window but would make
// the other column unreachable in a single run.
inline const char *tr(Label label, bool use_chinese) {
    return use_chinese ? label.zh : label.en;
}

inline const char *tr(Label label) {
    static const bool zh = chinese();
    return tr(label, zh);
}

// ── command line ────────────────────────────────────────────────────────────
//
// Parsed here rather than in the module so the rules are testable without a
// window: which spellings are accepted, and — the part that has bitten before —
// that `--port 0` means "let the kernel choose" only in the one mode that can
// ask the kernel anything.
struct DesktopArgs {
    int port = 8787;
    bool port_given = false;
    bool https = false;
    // Host the gateway in this process instead of attaching to one that is
    // already listening. Only this mode can stop the listener, and only this
    // mode can report a kernel-assigned port.
    bool serve = false;
    bool quiet = false;
    bool autostart = false;
    bool no_autostart = false;
    bool autostart_status = false;
    bool help = false;
    std::string config_path;
    std::string state_dir;
    // Non-empty when the arguments do not parse; the text is the usage block.
    std::string error;
};

inline constexpr std::string_view kUsage =
    "literouter-desktop [--port N] [--https] [--serve] [--quiet]\n"
    "                  [--config PATH] [--state-dir PATH]\n"
    "                  [--autostart|--no-autostart|--autostart-status] [--help]\n"
    "  --port N      loopback port of the gateway. With --serve, 0 lets the kernel\n"
    "                choose and the chosen port is printed.\n"
    "  --https       the gateway serves TLS; only changes the scheme this window uses.\n"
    "  --serve       start the gateway in this process. Without it the window attaches\n"
    "                to whatever is already listening and never stops it.\n"
    "  --quiet       do not open anything on launch (what a login entry passes).\n";

// `argv` excludes the program name.
inline DesktopArgs parseDesktopArgs(const std::vector<std::string> &argv) {
    DesktopArgs args;
    const auto number = [](std::string_view text, int &out) {
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), out);
        return error == std::errc{} && end == text.data() + text.size();
    };
    for (std::size_t i = 0; i < argv.size(); ++i) {
        const std::string_view arg{argv[i]};
        if (arg == "--https") {
            args.https = true;
        } else if (arg == "--serve") {
            args.serve = true;
        } else if (arg == "--quiet") {
            args.quiet = true;
        } else if (arg == "--autostart") {
            args.autostart = true;
        } else if (arg == "--no-autostart") {
            args.no_autostart = true;
        } else if (arg == "--autostart-status") {
            args.autostart_status = true;
        } else if (arg == "--help" || arg == "-h") {
            args.help = true;
        } else if (arg == "--port" || arg == "--config" || arg == "--state-dir") {
            if (i + 1 >= argv.size()) {
                args.error = std::format("{} needs a value\n", arg);
                return args;
            }
            const std::string &value = argv[++i];
            if (arg == "--config") {
                args.config_path = value;
            } else if (arg == "--state-dir") {
                args.state_dir = value;
            } else {
                int port = 0;
                if (!number(value, port)) {
                    args.error = std::format("--port takes a number, not '{}'\n", value);
                    return args;
                }
                args.port = port;
                args.port_given = true;
            }
        } else {
            args.error = std::format("unknown argument '{}'\n", arg);
            return args;
        }
    }
    // 0 is a request the kernel can only answer, so it is refused where nothing
    // will ask: an attaching window that reported port 0 would build URLs for a
    // port that does not exist.
    if (args.port < 0 || args.port > 65535) {
        args.error = std::format("--port takes 0-65535, not {}\n", args.port);
        return args;
    }
    if (args.port == 0 && !args.serve) {
        args.error = "--port 0 needs --serve; nothing else can ask the kernel for one\n";
        return args;
    }
    if (args.autostart && args.no_autostart) {
        args.error = "--autostart and --no-autostart contradict each other\n";
        return args;
    }
    return args;
}

// Every URL the window builds goes through here, so a kernel-assigned port is
// used by construction rather than remembered at each call site.
inline std::string consoleUrl(bool https, int port, std::string_view path = {}) {
    return std::format("{}://127.0.0.1:{}{}", https ? "https" : "http", port, path);
}

inline Label autostartLabel(AutostartState state) {
    switch (state) {
        case AutostartState::Enabled:
            return Label{"starts at sign-in", "已设置开机启动"};
        case AutostartState::Disabled:
            return Label{"does not start at sign-in", "未设置开机启动"};
        case AutostartState::Unsupported:
        default:
            return Label{"this platform has no autostart entry", "此平台没有开机启动入口"};
    }
}

// ── page state ──────────────────────────────────────────────────────────────

struct Metric {
    std::string label;
    std::string value;
};

// One interval of the recorded traffic history. `bucket_sec` travels with the
// bucket rather than being assumed: `server.traffic_bucket_sec` can change
// between runs, and a reader that hard-coded an hour would mislabel a restored
// history recorded at minute resolution.
struct TrafficBucket {
    double hour_unix = 0.0;
    int bucket_sec = 3600;
    std::uint64_t requests = 0;
    std::uint64_t successes = 0;
    std::uint64_t failures = 0;
    std::uint64_t bytes_out = 0;
    double cost_usd = 0.0;
};

// One row of the per-model usage table.
struct ModelStat {
    std::string model;
    std::uint64_t requests = 0;
    std::uint64_t successes = 0;
    std::uint64_t failures = 0;
    std::uint64_t tokens_prompt = 0;
    std::uint64_t tokens_completion = 0;
    double cost_usd = 0.0;
    double latency_ms_avg = 0.0;
    double last_used_unix = 0.0;
};

// One relay's breaker state, as `GET /status` reports it under `health`.
struct RelayHealth {
    std::string provider;
    std::string state = "unknown"; // healthy | degraded | open | unknown
    int consecutive_failures = 0;
    std::uint64_t total_failures = 0;
    std::string last_error;
    double cooldown_remaining = 0.0;
};

// One relay's counters, as `GET /status` reports it under `providers`.
struct RelayStat {
    std::string provider;
    std::uint64_t requests = 0;
    std::uint64_t successes = 0;
    std::uint64_t failures = 0;
    std::uint64_t aborted = 0;
    std::uint64_t bytes_out = 0;
    std::uint64_t tokens_prompt = 0;
    std::uint64_t tokens_completion = 0;
    double latency_ms_avg = 0.0;
    double cost_usd = 0.0;
};

// Everything the overview draws. Kept as one struct rather than folded into
// `metrics`: the panels below the tiles need typed rows, and a flat list of
// formatted strings would make a chart or a table impossible to render.
struct Overview {
    std::string version;
    bool running = false;
    double uptime_sec = 0.0;
    std::uint64_t total_requests = 0;
    std::uint64_t total_success = 0;
    std::uint64_t total_failure = 0;
    std::uint64_t active_requests = 0;
    std::uint64_t bytes_out = 0;
    std::uint64_t tokens_prompt = 0;
    std::uint64_t tokens_completion = 0;
    double latency_ms_avg = 0.0;
    double cost_usd = 0.0;
    int breakers_open = 0;
    int traffic_bucket_sec = 3600;
    bool cache_enabled = false;
    std::uint64_t cache_hits = 0;
    std::uint64_t cache_entries = 0;
    std::vector<TrafficBucket> hourly;
    std::vector<ModelStat> models;
    std::vector<RelayStat> relays;
    std::vector<RelayHealth> health;
};

struct Header {
    std::string name;
    std::string value;
};

// One relay, as the window shows and edits it. Only the fields the editor can
// write are carried: `model_prices` and the cloud-credential pair stay in the
// document untouched, which is what keeps a save from erasing them.
struct Provider {
    std::string id;
    std::string name;
    std::string base_url;
    // "literal" or "env": the server never sends the secret itself. An empty
    // string means the provider stores no key at all.
    std::string api_key_source;
    std::vector<std::string> models;
    int priority = 100;
    int weight = 1;
    bool enabled = false;
    std::string protocol = "openai";
    std::string chat_path;
    std::string api_version;
    std::string region;
    std::string project;
    std::string credentials_file;
    std::string note;
    std::vector<std::string> groups;
    std::vector<Header> headers;
    int timeout_sec = 120;
    int connect_timeout_sec = 15;
    int max_concurrent = 0;
    int requests_per_minute = 0;
    double price_in = 0.0;
    double price_out = 0.0;
    bool supports_stream = true;
};

struct RouteTarget {
    std::string provider;
    std::string model;
};

struct Route {
    std::string model;
    std::string policy;
    std::vector<RouteTarget> targets;
    bool enabled = false;
};

struct LogLine {
    std::string time;
    std::string kind;
    std::string model;
    std::string provider;
    std::string status;
    std::string level;
    // The fields a filter reads. They are carried rather than parsed on demand
    // because filtering runs on every keystroke and re-parsing 80 entries each
    // time would make the field feel slow.
    std::string message;
    std::string request_id;
    std::string path;
    std::string upstream_model;
    std::string cache_status;
    bool compacted = false;
    bool failover = false;
    double latency_ms = 0.0;
    std::uint64_t prompt_tokens = 0;
    std::uint64_t completion_tokens = 0;
    double cost_usd = 0.0;
};

// One button a plugin declares under `ui.actions`. `key` is what
// `POST /plugins/action` takes; the labels are the plugin's own copy, so they
// are resolved here rather than looked up in this window's dictionary.
struct PluginAction {
    std::string key;
    std::string label;
    std::string method = "GET";
    // The values the action reports, in the order the plugin lists them. Only
    // the ones the reply actually carries are shown.
    std::vector<Metric> results;
};

// One slot a plugin fills (`ui.panels`). The window draws a row on the page
// named by `slot`, and opening it shows that plugin's own controls: the same
// dialog the plugins page opens, so a panel is a shortcut, not a second UI.
struct PluginPanel {
    std::string id;
    std::string slot;
    std::string title;
};

// A relay a plugin can create. The gateway projects these from the plugin
// manifest and refuses any field outside `id`/`name`/`base_url`/`models`/
// `supports_stream`, so a preset can never smuggle credentials or headers in.
struct ProviderPreset {
    std::string key;
    std::string id;
    std::string name;
    std::string base_url;
    std::string protocol;
    std::vector<std::string> models;
    bool supports_stream = false;
};

struct Plugin {
    std::string id;
    std::string login_status;
    std::string login; // "codex" | "oauth2_pkce" | ""
    std::string error;
    bool enabled = false;
    // The gateway refuses to disable a plugin a relay still uses; saying so up
    // front is better than a 409 after the click.
    int failures = 0;
    // `ui.title`, localized. Empty when the plugin declares no UI.
    std::string title;
    // `ui.page`: the plugin has a page of its own rather than only panels.
    bool page = false;
    // `ui.actions`, already filtered to what the plugin declares. An action
    // that reaches the network is marked `POST`, and the window asks first.
    std::vector<PluginAction> actions;
    // The plugin's own settings object, pretty-printed. Edited as one JSON
    // document: the shape is the plugin's business, and a fixed form would have
    // to be rebuilt every time a plugin added a key.
    std::string options = "{}";
};

// A server setting the window can edit. `kind` decides which control draws it:
// `number`, `text`, `switch` or `choice`. `key` is the JSON field name under
// `server`, which is also the PUT path, so no lookup table is needed elsewhere.
struct Setting {
    std::string key;
    std::string label;
    std::string group;
    std::string kind; // "number" | "text" | "switch" | "choice"
    std::string value; // always text; the control converts back
    int minimum = 0;
    int maximum = 0; // 0 means unbounded
    std::vector<std::string> choices;
    // Shown under the control. Empty for the obvious ones.
    std::string hint;
};

// One entry of GET /plugins/market. `source` is a git remote and `url` its
// page; both are shown because two catalogs can carry the same id.
struct MarketEntry {
    std::string id;
    std::string kind;
    std::string version;
    std::string source;
    std::string url;
    bool installed = false;
};

// One page's parsed state. `valid` is false when the body was not the shape the
// page expects: a wrong response is a different problem from an empty one, and
// the window says which rather than drawing a blank table.
struct PageData {
    int status = 0;
    bool valid = false;
    std::string error;
    std::vector<Metric> metrics;
    // The typed view of `GET /status`. `metrics` above stays as the flat tile
    // list the older tests assert on; the panels read this one.
    Overview overview;
    std::vector<Provider> providers;
    std::vector<Route> routes;
    std::vector<LogLine> logs;
    std::vector<Plugin> plugins;
    std::vector<Setting> settings;
    std::vector<MarketEntry> market;
    // `plugin_providers`: relays the installed plugins offer to create.
    std::vector<ProviderPreset> presets;
    // `plugin_panels`: the slots plugins want drawn on other pages.
    std::vector<PluginPanel> panels;
    std::string config_path;
    // The redacted document exactly as the gateway sent it. Every edit re-sends
    // this document, so a secret the server withheld stays withheld: an empty
    // `api_key` in a PUT means "keep the stored one", and only
    // `api_key_clear: true` empties it.
    std::string config_json;
};

inline std::string_view pagePath(std::size_t page) {
    constexpr std::array paths{"/status", "/config", "/config", "/logs?since=0&limit=80",
                               "/plugins", "/config"};
    return page > paths.size() ? std::string_view{} : std::string_view{paths[page]};
}

// ── small readers ───────────────────────────────────────────────────────────

namespace detail {

inline std::string text(const Json &object, const char *key) {
    const auto it = object.find(key);
    if (it == object.end() || it->is_null()) {
        return {};
    }
    if (it->is_string()) {
        return it->get<std::string>();
    }
    if (it->is_number_integer()) {
        return std::to_string(it->get<long long>());
    }
    if (it->is_number_unsigned()) {
        return std::to_string(it->get<unsigned long long>());
    }
    if (it->is_number_float()) {
        return std::format("{:.1f}", it->get<double>());
    }
    if (it->is_boolean()) {
        return it->get<bool>() ? "yes" : "no";
    }
    return {};
}

inline bool flag(const Json &object, const char *key, bool fallback) {
    const auto it = object.find(key);
    return it == object.end() || !it->is_boolean() ? fallback : it->get<bool>();
}

inline int integer(const Json &object, const char *key, int fallback) {
    const auto it = object.find(key);
    return it == object.end() || !it->is_number_integer() ? fallback : it->get<int>();
}

inline double number(const Json &object, const char *key, double fallback) {
    const auto it = object.find(key);
    return it == object.end() || !it->is_number() ? fallback : it->get<double>();
}

inline std::uint64_t count(const Json &object, const char *key) {
    const auto it = object.find(key);
    return it == object.end() || !it->is_number() ? 0 : it->get<std::uint64_t>();
}

// A child object, or a null one when the key is absent. Reading through a null
// object is what lets `localized()` take a missing label without a branch at
// every call site.
inline const Json &child(const Json &object, const char *key) {
    static const Json empty = Json::object();
    const auto it = object.find(key);
    return it == object.end() || !it->is_object() ? empty : *it;
}

// A plugin label is either a plain string or `{"en": ..., "zh": ...}`. The
// plugin wrote both columns, so this window picks one rather than translating.
inline std::string localized(const Json &label) {
    if (label.is_string()) {
        return label.get<std::string>();
    }
    if (!label.is_object()) {
        return {};
    }
    std::string value = text(label, chinese() ? "zh" : "en");
    if (value.empty()) {
        value = text(label, "en");
    }
    return value;
}

// The document a GET /config answer wraps: `{path, exists, config, validation}`.
inline const Json *document(const Json &root) {
    if (!root.is_object()) {
        return nullptr;
    }
    const auto nested = root.find("config");
    if (nested != root.end() && nested->is_object()) {
        return &*nested;
    }
    return root.contains("providers") ? &root : nullptr;
}

// One provider entry, with the defaults the server omits left in place.
inline Provider readProvider(const Json &entry) {
    Provider provider;
    provider.id = text(entry, "id");
    provider.name = text(entry, "name");
    if (provider.name.empty()) {
        provider.name = provider.id;
    }
    provider.base_url = text(entry, "base_url");
    provider.api_key_source = text(entry, "api_key_source");
    provider.priority = integer(entry, "priority", 100);
    provider.weight = integer(entry, "weight", 1);
    provider.enabled = flag(entry, "enabled", true);
    provider.protocol = text(entry, "protocol");
    if (provider.protocol.empty()) {
        provider.protocol = "openai";
    }
    provider.chat_path = text(entry, "chat_path");
    provider.api_version = text(entry, "api_version");
    provider.region = text(entry, "region");
    provider.project = text(entry, "project");
    provider.credentials_file = text(entry, "credentials_file");
    provider.note = text(entry, "note");
    provider.timeout_sec = integer(entry, "timeout_sec", 120);
    provider.connect_timeout_sec = integer(entry, "connect_timeout_sec", 15);
    provider.max_concurrent = integer(entry, "max_concurrent", 0);
    provider.requests_per_minute = integer(entry, "requests_per_minute", 0);
    provider.supports_stream = flag(entry, "supports_stream", true);
    provider.price_in = number(entry, "price_in_per_million", 0.0);
    provider.price_out = number(entry, "price_out_per_million", 0.0);
    if (const auto models = entry.find("models"); models != entry.end() && models->is_array()) {
        for (const auto &model : *models) {
            if (model.is_string()) {
                provider.models.push_back(model.get<std::string>());
            }
        }
    }
    if (const auto groups = entry.find("groups"); groups != entry.end() && groups->is_array()) {
        for (const auto &group : *groups) {
            if (group.is_string()) {
                provider.groups.push_back(group.get<std::string>());
            }
        }
    }
    if (const auto headers = entry.find("headers"); headers != entry.end() && headers->is_object()) {
        for (auto it = headers->begin(); it != headers->end(); ++it) {
            if (it.value().is_string()) {
                provider.headers.push_back({it.key(), it.value().get<std::string>()});
            }
        }
    }
    return provider;
}

inline std::vector<Provider> readProviders(const Json &doc) {
    std::vector<Provider> out;
    const auto providers = doc.find("providers");
    if (providers == doc.end() || !providers->is_array()) {
        return out;
    }
    for (const auto &entry : *providers) {
        if (entry.is_object()) {
            out.push_back(readProvider(entry));
        }
    }
    return out;
}

// The overview document, read once into typed rows. Every field is read with a
// fallback because the server omits what sits at its default value: an older
// gateway sends no `hourly`, a cache-disabled one sends no `cache_hits`, and a
// window that insisted on them would show nothing at all.
inline Overview readOverview(const Json &root) {
    Overview out;
    out.version = text(root, "version");
    out.running = flag(root, "running", false);
    out.uptime_sec = number(root, "uptime_sec", 0.0);
    out.total_requests = count(root, "total_requests");
    out.total_success = count(root, "total_success");
    out.total_failure = count(root, "total_failure");
    out.active_requests = count(root, "active_requests");
    out.bytes_out = count(root, "bytes_out");
    out.tokens_prompt = count(root, "tokens_prompt");
    out.tokens_completion = count(root, "tokens_completion");
    out.latency_ms_avg = number(root, "latency_ms_avg", 0.0);
    out.cost_usd = number(root, "cost_usd", 0.0);
    out.breakers_open = integer(root, "breakers_open", 0);
    out.traffic_bucket_sec = integer(root, "traffic_bucket_sec", 3600);
    out.cache_enabled = flag(root, "cache_enabled", false);
    out.cache_hits = count(root, "cache_hits");
    out.cache_entries = count(root, "cache_entries");

    if (const auto items = root.find("hourly"); items != root.end() && items->is_array()) {
        for (const auto &item : *items) {
            if (!item.is_object()) {
                continue;
            }
            TrafficBucket bucket;
            bucket.hour_unix = number(item, "hour_unix", 0.0);
            bucket.bucket_sec = integer(item, "bucket_sec", out.traffic_bucket_sec);
            bucket.requests = count(item, "requests");
            bucket.successes = count(item, "successes");
            bucket.failures = count(item, "failures");
            bucket.bytes_out = count(item, "bytes_out");
            bucket.cost_usd = number(item, "cost_usd", 0.0);
            out.hourly.push_back(std::move(bucket));
        }
    }
    if (const auto items = root.find("model_stats"); items != root.end() && items->is_array()) {
        for (const auto &item : *items) {
            if (!item.is_object()) {
                continue;
            }
            ModelStat stat;
            stat.model = text(item, "model");
            if (stat.model.empty()) {
                continue;
            }
            stat.requests = count(item, "requests");
            stat.successes = count(item, "successes");
            stat.failures = count(item, "failures");
            stat.tokens_prompt = count(item, "tokens_prompt");
            stat.tokens_completion = count(item, "tokens_completion");
            stat.cost_usd = number(item, "cost_usd", 0.0);
            stat.latency_ms_avg = number(item, "latency_ms_avg", 0.0);
            stat.last_used_unix = number(item, "last_used_unix", 0.0);
            out.models.push_back(std::move(stat));
        }
        // Busiest first: the table answers "what is being used", and the
        // server's own order is insertion order.
        std::ranges::stable_sort(out.models, [](const ModelStat &a, const ModelStat &b) {
            return a.requests > b.requests;
        });
    }
    if (const auto items = root.find("providers"); items != root.end() && items->is_array()) {
        for (const auto &item : *items) {
            if (!item.is_object()) {
                continue;
            }
            RelayStat stat;
            stat.provider = text(item, "provider");
            stat.requests = count(item, "requests");
            stat.successes = count(item, "successes");
            stat.failures = count(item, "failures");
            stat.aborted = count(item, "aborted");
            stat.bytes_out = count(item, "bytes_out");
            stat.tokens_prompt = count(item, "tokens_prompt");
            stat.tokens_completion = count(item, "tokens_completion");
            stat.latency_ms_avg = number(item, "latency_ms_avg", 0.0);
            stat.cost_usd = number(item, "cost_usd", 0.0);
            out.relays.push_back(std::move(stat));
        }
    }
    if (const auto items = root.find("health"); items != root.end() && items->is_array()) {
        for (const auto &item : *items) {
            if (!item.is_object()) {
                continue;
            }
            RelayHealth health;
            health.provider = text(item, "provider");
            health.state = text(item, "state");
            if (health.state.empty()) {
                health.state = "unknown";
            }
            health.consecutive_failures = integer(item, "consecutive_failures", 0);
            health.total_failures = count(item, "total_failures");
            health.last_error = text(item, "last_error");
            health.cooldown_remaining = number(item, "cooldown_remaining", 0.0);
            out.health.push_back(std::move(health));
        }
    }
    return out;
}

// The server settings the window can edit, in the order they are drawn. The
// list is fixed rather than derived from the document: a config written by an
// older version has fewer fields, and a field this build does not know how to
// render must not appear as an empty row that a save would then blank.
inline std::vector<Setting> readSettings(const Json &server) {
    std::vector<Setting> out;
    const auto add = [&out, &server](std::string_view key, Label label, Label group,
                                     std::string_view kind, int minimum, int maximum,
                                     std::vector<std::string> choices = {}, Label hint = {}) {
        const auto it = server.find(std::string{key});
        if (it == server.end()) {
            return;
        }
        Setting setting;
        setting.key = std::string{key};
        setting.label = tr(label);
        setting.group = tr(group);
        setting.kind = std::string{kind};
        setting.minimum = minimum;
        setting.maximum = maximum;
        setting.choices = std::move(choices);
        setting.hint = hint.en == nullptr ? std::string{} : tr(hint);
        if (it->is_boolean()) {
            setting.value = it->get<bool>() ? "true" : "false";
        } else if (it->is_number()) {
            setting.value = it->dump();
        } else if (it->is_string()) {
            setting.value = it->get<std::string>();
        }
        out.push_back(std::move(setting));
    };

    const Label connection{"Connection", "连接"};
    const Label routing{"Routing", "路由"};
    const Label cache{"Response cache", "响应缓存"};
    const Label compaction{"Compaction", "上下文压缩"};
    const Label telemetry{"Logs and telemetry", "日志与遥测"};

    add("host", {"Listen host", "监听地址"}, connection, "text", 0, 0, {}, {});
    add("port", {"Port", "端口"}, connection, "number", 0, 65535,
        {}, {"Restart required", "需要重启生效"});
    add("tls_cert_file", {"TLS certificate", "TLS 证书"}, connection, "text", 0, 0, {},
        {"PEM chain; set together with the key", "PEM 证书链，须与私钥成对设置"});
    add("tls_key_file", {"TLS private key", "TLS 私钥"}, connection, "text", 0, 0, {}, {});
    add("reload_on_change", {"Reload on config change", "配置变更即重载"}, connection, "switch",
        0, 0);

    add("routing_policy", {"Routing policy", "路由策略"}, routing, "choice", 0, 0,
        {"priority", "fastest", "cheapest", "round_robin"}, {});
    add("max_attempts", {"Maximum attempts", "最大尝试次数"}, routing, "number", 0, 0);
    add("request_deadline_sec", {"Request deadline (s)", "请求截止时间（秒）"}, routing, "number",
        0, 0, {}, {"0 disables the deadline", "0 表示不设截止时间"});
    add("session_affinity_sec", {"Session affinity (s)", "会话保持（秒）"}, routing, "number", 0,
        0);
    add("pass_through_unknown", {"Pass through unknown fields", "透传未知字段"}, routing, "switch",
        0, 0);
    add("circuit_failure_threshold", {"Circuit failure threshold", "熔断失败阈值"}, routing,
        "number", 0, 0);
    add("circuit_cooldown_sec", {"Circuit cooldown (s)", "熔断冷却（秒）"}, routing, "number", 1,
        0);
    add("skip_open_circuits", {"Skip open circuits", "跳过已熔断的中转站"}, routing, "switch", 0,
        0);

    add("response_cache_ttl_sec", {"Cache TTL (s)", "缓存有效期（秒）"}, cache, "number", 0, 0, {},
        {"0 turns the cache off", "0 表示关闭缓存"});
    add("response_cache_max_entries", {"Cache entries", "缓存条目上限"}, cache, "number", 1, 0);

    add("compact_after_turns", {"Compact after turns", "超过轮数后压缩"}, compaction, "number", 0, 0, {},
        {"0 disables compaction", "0 表示关闭压缩"});
    add("compaction_model", {"Summary model", "摘要模型"}, compaction, "text", 0, 0, {},
        {"Empty uses deterministic excerpts only", "留空则只做确定性摘录"});
    add("compaction_keep_recent", {"Recent messages kept", "保留最近消息数"}, compaction, "number", 0, 0);
    add("compaction_timeout_sec", {"Summary deadline (s)", "摘要超时（秒）"}, compaction, "number", 1, 300);

    add("log_capacity", {"Log capacity", "日志容量"}, telemetry, "number", 16, 0);
    add("log_body_limit", {"Body limit (bytes)", "报文体上限（字节）"}, telemetry, "number", 0, 0);
    add("log_bodies", {"Store request bodies", "记录请求体"}, telemetry, "switch", 0, 0, {},
        {"Prompt text is written to the log file", "提示词会写入日志文件"});
    add("persist_telemetry", {"Persist telemetry", "持久化遥测"}, telemetry, "switch", 0, 0);
    add("traffic_bucket_sec", {"Traffic bucket (s)", "流量分桶（秒）"}, telemetry, "number", 60,
        86400);
    add("traffic_bucket_count", {"Traffic buckets", "流量桶数量"}, telemetry, "number", 2, 10000);
    add("otlp_endpoint", {"OTLP endpoint", "OTLP 端点"}, telemetry, "text", 0, 0, {},
        {"Empty disables export", "留空表示不导出"});
    return out;
}

// `server.api_key` is drawn as a write-only field: the gateway never sends the
// stored value, so the row is always empty and an empty submit keeps whatever
// the file already holds. `api_key_clear` is only sent when the user asks for
// the key to be removed.
inline Setting readAdminKey(const Json &server) {
    Setting setting;
    setting.key = "api_key";
    setting.label = tr({"Administrator key", "管理员密钥"});
    setting.group = tr({"Connection", "连接"});
    setting.kind = "secret";
    setting.value = std::string{};
    setting.hint = tr({"Leave empty to keep the stored key", "留空则保留已保存的密钥"});
    const auto it = server.find("api_key");
    if (it != server.end() && it->is_string() && !it->get<std::string>().empty()) {
        // A `${VAR}` reference is shown as-is: it names a variable, not a key,
        // and hiding it would make the field look unset when it is not.
        setting.value = it->get<std::string>();
        setting.kind = "text";
    }
    return setting;
}

} // namespace detail

// ── page parsing ────────────────────────────────────────────────────────────

inline PageData parsePage(std::size_t page, int status, std::string_view body) {
    PageData out;
    out.status = status;
    if (status != 200) {
        return out;
    }
    const Json root = Json::parse(body, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        return out;
    }
    const auto metric = [&out](Label label, std::string value) {
        if (!value.empty()) {
            out.metrics.push_back({tr(label), std::move(value)});
        }
    };
    if (page == 0) {
        if (!root.contains("total_requests")) {
            return out;
        }
        metric({"Version", "版本"}, detail::text(root, "version"));
        metric({"Requests", "请求数"}, detail::text(root, "total_requests"));
        metric({"Active", "进行中"}, detail::text(root, "active_requests"));
        metric({"Failures", "失败数"}, detail::text(root, "total_failure"));
        metric({"Average latency (ms)", "平均延迟（毫秒）"}, detail::text(root, "latency_ms_avg"));
        out.overview = detail::readOverview(root);
        out.valid = true;
        return out;
    }
    // Logs and plugins are their own documents; only the three config pages
    // need the config wrapper.
    if (page == 3) {
        const auto entries = root.find("entries");
        if (entries == root.end() || !entries->is_array()) {
            return out;
        }
        for (const auto &entry : *entries) {
            if (!entry.is_object()) {
                continue;
            }
            LogLine line;
            line.time = detail::text(entry, "time");
            line.kind = detail::text(entry, "kind");
            line.model = detail::text(entry, "model");
            line.provider = detail::text(entry, "provider");
            line.status = detail::text(entry, "status");
            line.level = detail::text(entry, "level");
            line.message = detail::text(entry, "message");
            line.request_id = detail::text(entry, "request_id");
            line.path = detail::text(entry, "path");
            line.upstream_model = detail::text(entry, "upstream_model");
            line.cache_status = detail::text(entry, "cache_status");
            line.compacted = detail::flag(entry, "compacted", false);
            line.failover = detail::flag(entry, "failover", false);
            line.latency_ms = entry.contains("latency_ms") && entry["latency_ms"].is_number()
                                  ? entry["latency_ms"].get<double>()
                                  : 0.0;
            line.prompt_tokens = detail::count(entry, "prompt_tokens");
            line.completion_tokens = detail::count(entry, "completion_tokens");
            line.cost_usd = entry.contains("cost_usd") && entry["cost_usd"].is_number()
                                ? entry["cost_usd"].get<double>()
                                : 0.0;
            out.logs.push_back(std::move(line));
        }
        // Newest first, without asking the gateway for a second page.
        std::ranges::reverse(out.logs);
        out.valid = true;
        return out;
    }
    if (page == 4) {
        const auto plugins = root.find("plugins");
        if (plugins == root.end() || !plugins->is_array()) {
            return out;
        }
        for (const auto &entry : *plugins) {
            if (!entry.is_object()) {
                continue;
            }
            Plugin plugin;
            plugin.id = detail::text(entry, "id");
            plugin.login_status = detail::text(entry, "login_status");
            plugin.login = detail::text(entry, "login");
            plugin.error = detail::text(entry, "error");
            plugin.enabled = detail::flag(entry, "enabled", true);
            plugin.failures = detail::integer(entry, "failures", 0);
            if (const auto options = entry.find("options");
                options != entry.end() && options->is_object()) {
                plugin.options = options->dump(2);
            }
            if (const auto ui = entry.find("ui"); ui != entry.end() && ui->is_object()) {
                plugin.title = detail::localized(detail::child(*ui, "title"));
                plugin.page = detail::flag(*ui, "page", false);
                if (const auto actions = ui->find("actions");
                    actions != ui->end() && actions->is_array()) {
                    for (const auto &item : *actions) {
                        if (!item.is_object()) {
                            continue;
                        }
                        PluginAction action;
                        action.key = detail::text(item, "key");
                        if (action.key.empty()) {
                            continue;
                        }
                        action.label = detail::localized(detail::child(item, "label"));
                        if (action.label.empty()) {
                            action.label = action.key;
                        }
                        action.method = detail::text(item, "method");
                        if (action.method.empty()) {
                            action.method = "GET";
                        }
                        if (const auto results = item.find("results");
                            results != item.end() && results->is_array()) {
                            for (const auto &field : *results) {
                                if (!field.is_object()) {
                                    continue;
                                }
                                const std::string key = detail::text(field, "key");
                                if (key.empty()) {
                                    continue;
                                }
                                std::string label = detail::localized(detail::child(field, "label"));
                                action.results.push_back({label.empty() ? key : std::move(label), key});
                            }
                        }
                        plugin.actions.push_back(std::move(action));
                    }
                }
            }
            out.plugins.push_back(std::move(plugin));
        }
        out.valid = true;
        return out;
    }

    const Json *doc = detail::document(root);
    if (doc == nullptr) {
        return out;
    }
    if (page == 1 || page == 2 || page == 5) {
        out.config_json = root.dump(2);
        out.config_path = detail::text(root, "path");
    }
    // The config document also carries what installed plugins want drawn on
    // other pages: a preset becomes a relay on the providers page, a panel
    // becomes a row on the page its slot names. Both are projected by the
    // gateway, so nothing here has to trust a plugin's own JSON.
    if (const auto presets = root.find("plugin_providers");
        presets != root.end() && presets->is_array()) {
        for (const auto &item : *presets) {
            if (!item.is_object()) {
                continue;
            }
            ProviderPreset preset;
            preset.key = detail::text(item, "key");
            preset.id = detail::text(item, "id");
            preset.name = detail::text(item, "name");
            preset.base_url = detail::text(item, "base_url");
            preset.protocol = detail::text(item, "protocol");
            preset.supports_stream = detail::flag(item, "supports_stream", false);
            if (preset.id.empty() || preset.base_url.empty()) {
                continue;
            }
            if (preset.name.empty()) {
                preset.name = preset.id;
            }
            if (const auto models = item.find("models");
                models != item.end() && models->is_array()) {
                for (const auto &model : *models) {
                    if (model.is_string()) {
                        preset.models.push_back(model.get<std::string>());
                    }
                }
            }
            out.presets.push_back(std::move(preset));
        }
    }
    if (const auto panels = root.find("plugin_panels");
        panels != root.end() && panels->is_array()) {
        for (const auto &item : *panels) {
            if (!item.is_object()) {
                continue;
            }
            PluginPanel panel;
            panel.id = detail::text(item, "id");
            panel.slot = detail::text(item, "slot");
            panel.title = detail::localized(detail::child(item, "title"));
            if (panel.id.empty() || panel.slot.empty()) {
                continue;
            }
            if (panel.title.empty()) {
                panel.title = panel.id;
            }
            out.panels.push_back(std::move(panel));
        }
    }

    if (page == 5) {
        const auto server = doc->find("server");
        if (server == doc->end() || !server->is_object()) {
            return out;
        }
        metric({"Listen host", "监听地址"}, detail::text(*server, "host"));
        metric({"Port", "端口"}, detail::text(*server, "port"));
        metric({"Config file", "配置文件"}, out.config_path);
        out.settings = detail::readSettings(*server);
        // The key is not a normal row: it is never read back, so it is appended
        // separately and drawn as a write-only field.
        const Setting key = detail::readAdminKey(*server);
        out.settings.push_back(key);
        out.valid = true;
        return out;
    }
    if (page == 1) {
        const auto providers = doc->find("providers");
        if (providers == doc->end() || !providers->is_array()) {
            return out;
        }
        out.providers = detail::readProviders(*doc);
        out.valid = true;
        return out;
    }
    if (page == 2) {
        // The relay list is read here too, not only on its own page: the
        // mapping preview needs both halves, and a second GET for the same
        // document would only open a window where the two disagree.
        out.providers = detail::readProviders(*doc);
        const auto routes = doc->find("routes");
        if (routes == doc->end() || !routes->is_array()) {
            return out;
        }
        for (const auto &entry : *routes) {
            if (!entry.is_object()) {
                continue;
            }
            Route route;
            route.model = detail::text(entry, "model");
            route.policy = detail::text(entry, "policy");
            route.enabled = detail::flag(entry, "enabled", true);
            if (const auto targets = entry.find("targets"); targets != entry.end() && targets->is_array()) {
                for (const auto &target : *targets) {
                    if (target.is_object()) {
                        route.targets.push_back({detail::text(target, "provider"), detail::text(target, "model")});
                    }
                }
            }
            out.routes.push_back(std::move(route));
        }
        out.valid = true;
        return out;
    }
    return out;
}

// ── logs: filtering and totals ──────────────────────────────────────────────
//
// A port of `web/src/lib/activity.ts`. The filters must agree with the web
// console because the two read the same log ring, and an operator who switches
// windows must not see a different answer to the same question.

inline std::string_view activityKind(Label label, std::string_view kind) {
    return kind.empty() ? std::string_view{label.en} : kind;
}

// The kinds the gateway emits, with the names the console shows for them. An
// unknown kind is shown as itself rather than dropped: a new kind appearing is
// information, not noise.
inline std::string kindLabel(std::string_view kind) {
    struct Entry {
        std::string_view id;
        Label label;
    };
    static constexpr std::array table{
        Entry{"chat", {"Chat", "对话"}},
        Entry{"responses", {"Responses", "响应"}},
        Entry{"anthropic", {"Anthropic", "Anthropic"}},
        Entry{"gemini", {"Gemini", "Gemini"}},
        Entry{"gemini_stream", {"Gemini stream", "Gemini 流式"}},
        Entry{"embeddings", {"Embeddings", "向量"}},
        Entry{"audio", {"Audio", "音频"}},
        Entry{"images", {"Images", "图像"}},
        Entry{"models", {"Models", "模型列表"}},
        Entry{"admin", {"Admin", "管理"}},
        Entry{"system", {"System", "系统"}},
    };
    for (const auto &entry : table) {
        if (entry.id == kind) {
            return tr(entry.label);
        }
    }
    return std::string{kind};
}

// The filter chips. `all` is first so it is the default and the one a user
// clicks to get back to the full list.
inline constexpr std::array outcomes{Label{"All", "全部"}, Label{"Cache hits", "缓存命中"},
                                     Label{"Failover", "故障转移"},
                                     Label{"Errors", "错误"}};
inline constexpr std::array outcomeIds{"all", "cache", "failover", "errors"};

inline std::string lower(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (const char c : text) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return out;
}

// Every field the search box looks at, in the order the web console lists them.
inline bool logMatches(const LogLine &line, std::string_view needle) {
    if (needle.empty()) {
        return true;
    }
    for (const std::string *field : {&line.message, &line.model, &line.provider, &line.request_id,
                                     &line.upstream_model, &line.path}) {
        if (lower(*field).find(needle) != std::string::npos) {
            return true;
        }
    }
    return false;
}

inline std::vector<LogLine> filterLogs(const std::vector<LogLine> &logs, std::string_view query,
                                       std::string_view level, std::string_view kind,
                                       std::string_view outcome) {
    const std::string needle = lower(std::string{query});
    std::vector<LogLine> out;
    out.reserve(logs.size());
    for (const auto &line : logs) {
        if (level != "all" && line.level != level) {
            continue;
        }
        if (kind != "all" && line.kind != kind) {
            continue;
        }
        if (outcome == "cache" && line.cache_status != "hit") {
            continue;
        }
        if (outcome == "failover" && !line.failover) {
            continue;
        }
        if (outcome == "errors" && line.level != "error") {
            continue;
        }
        if (!logMatches(line, needle)) {
            continue;
        }
        out.push_back(line);
    }
    return out;
}

struct LogTotals {
    std::size_t requests = 0;
    std::uint64_t tokens = 0;
    std::uint64_t prompt_tokens = 0;
    std::uint64_t completion_tokens = 0;
    double cost_usd = 0.0;
    std::size_t cache_hits = 0;
    std::size_t failed = 0;
};

inline LogTotals logTotals(const std::vector<LogLine> &logs) {
    LogTotals out;
    out.requests = logs.size();
    for (const auto &line : logs) {
        out.prompt_tokens += line.prompt_tokens;
        out.completion_tokens += line.completion_tokens;
        out.tokens += line.prompt_tokens + line.completion_tokens;
        out.cost_usd += line.cost_usd;
        if (line.cache_status == "hit") {
            ++out.cache_hits;
        }
        if (line.level == "error") {
            ++out.failed;
        }
    }
    return out;
}

// ── plugin market ───────────────────────────────────────────────────────────

// `GET /plugins/market` answers `{entries:[{id,kind,version,source,url}]}`. An
// entry the gateway already has is marked rather than removed: a market that
// hides what is installed cannot answer "is this already here?".
inline std::vector<MarketEntry> parseMarket(int status, std::string_view body,
                                            const std::vector<Plugin> &installed) {
    std::vector<MarketEntry> out;
    if (status != 200) {
        return out;
    }
    const Json root = Json::parse(body, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        return out;
    }
    const auto entries = root.find("entries");
    if (entries == root.end() || !entries->is_array()) {
        return out;
    }
    for (const auto &entry : *entries) {
        if (!entry.is_object()) {
            continue;
        }
        MarketEntry item;
        item.id = detail::text(entry, "id");
        item.kind = detail::text(entry, "kind");
        item.version = detail::text(entry, "version");
        item.source = detail::text(entry, "source");
        item.url = detail::text(entry, "url");
        if (item.id.empty()) {
            continue;
        }
        item.installed = std::ranges::any_of(
            installed, [&item](const Plugin &plugin) { return plugin.id == item.id; });
        out.push_back(std::move(item));
    }
    return out;
}

inline std::string marketInstallRequest(std::string_view id) {
    return Json{{"id", id}}.dump();
}

inline std::string pluginRemoveRequest(std::string_view id) {
    return Json{{"id", id}}.dump();
}

// `POST /plugins` takes `{id, enabled}` and answers with the whole plugin list.
// Options are deliberately not sent: this window does not edit them, and a body
// that carries a stale `options` object would overwrite what the web console
// wrote.
inline std::string pluginToggleRequest(std::string_view id, bool enabled) {
    return Json{{"id", id}, {"enabled", enabled}}.dump();
}

// `POST /plugins/action` runs one named hook on one plugin. The action is a
// closed set the plugin itself declares, so the console offers the list rather
// than a free-form box.
inline std::string pluginActionRequest(std::string_view id, std::string_view action) {
    return Json{{"id", id}, {"action", action}}.dump();
}

// `POST /plugins/action` answers `{values:{key: number|bool}}`. Only the fields
// the action declared under `results` are drawn: a plugin can return anything,
// and showing an undeclared key would put a token on screen.
inline std::vector<Metric> parsePluginActionReply(int status, std::string_view body,
                                                  const PluginAction &action,
                                                  std::string &error) {
    error.clear();
    std::vector<Metric> out;
    if (status != 200) {
        // Not `formatSaveReply`: that helper lives below with the config
        // writer, and an action failure is a message rather than a save report.
        const Json failure = Json::parse(body, nullptr, false);
        error = !failure.is_discarded() && failure.is_object() && failure.contains("error") &&
                        failure["error"].is_string()
                    ? std::format("HTTP {} · {}", status,
                                  failure["error"].get<std::string>())
                    : std::format("HTTP {}", status);
        return out;
    }
    const Json root = Json::parse(body, nullptr, false);
    const auto values = root.is_object() ? root.find("values") : root.end();
    if (values == root.end() || !values->is_object()) {
        error = tr({"Invalid plugin action response", "无效的插件动作响应"});
        return out;
    }
    for (const auto &field : action.results) {
        const auto value = values->find(field.value);
        if (value == values->end()) {
            continue;
        }
        std::string shown;
        if (value->is_boolean()) {
            shown = value->get<bool>() ? tr({"yes", "是"}) : tr({"no", "否"});
        } else if (value->is_number_integer()) {
            shown = std::to_string(value->get<long long>());
        } else if (value->is_number_float()) {
            shown = std::format("{:.4f}", value->get<double>());
        } else if (value->is_string()) {
            shown = value->get<std::string>();
        } else {
            continue;
        }
        out.push_back({field.label, std::move(shown)});
    }
    return out;
}

// A preset becomes a relay on the providers page. The id is made unique here
// rather than by the server: a duplicate id would be refused on save, and the
// operator would have to guess which one the gateway meant.
inline Provider presetProvider(const ProviderPreset &preset, const std::vector<Provider> &existing) {
    Provider provider;
    provider.id = preset.id;
    for (int suffix = 2; std::ranges::any_of(existing, [&](const Provider &p) {
             return p.id == provider.id;
         });
         ++suffix) {
        provider.id = std::format("{}-{}", preset.id, suffix);
    }
    provider.name = preset.name;
    provider.base_url = preset.base_url;
    provider.protocol = preset.protocol;
    provider.models = preset.models;
    provider.supports_stream = preset.supports_stream;
    provider.enabled = true;
    return provider;
}

// ── model-map preview ───────────────────────────────────────────────────────

// A model-map plugin rewrites the model name a client asked for before the
// request goes upstream. The rules are a JSON object of either exact
// `"from": "to"` pairs or `/regex/flags` keys; `keep_upstream_name` is a
// setting, not a rule.
//
// This mirrors the marketplace plugin's own rules so the window can answer
// "what would this request become?" without executing plugin code. It stops
// after 16 hops, because two rules that point at each other would otherwise
// loop forever.
inline std::string previewMapping(std::string name, std::string_view options, std::string &error) {
    error.clear();
    const Json root = Json::parse(options, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        error = tr({"Options must be a JSON object", "选项必须是 JSON 对象"});
        return {};
    }
    const Json &rules =
        root.contains("mapping") && root["mapping"].is_object() ? root["mapping"] : root;
    std::vector<std::pair<std::string, std::string>> exact;
    std::vector<std::pair<std::regex, std::string>> patterns;
    for (auto it = rules.begin(); it != rules.end(); ++it) {
        if (it.key() == "keep_upstream_name" || !it->is_string()) {
            continue;
        }
        const std::string &key = it.key();
        const std::string &target = it->get_ref<const std::string &>();
        if (key.size() >= 3 && key.front() == '/') {
            const auto last = key.rfind('/');
            if (last != 0) {
                try {
                    patterns.emplace_back(
                        std::regex{key.substr(1, last - 1),
                                   key.find('i', last) != std::string::npos
                                       ? std::regex_constants::icase
                                       : std::regex_constants::ECMAScript},
                        target);
                } catch (const std::regex_error &) {
                    error = std::format("{} · {}", tr({"Bad pattern", "正则表达式有误"}), key);
                    return {};
                }
                continue;
            }
        }
        exact.emplace_back(key, target);
    }
    std::vector<std::string> seen{name};
    for (int hop = 0; hop < 16; ++hop) {
        std::string next;
        bool found = false;
        for (const auto &[from, to] : exact) {
            if (from == name) {
                next = to;
                found = true;
                break;
            }
        }
        if (!found) {
            for (const auto &[pattern, to] : patterns) {
                if (std::regex_search(name, pattern)) {
                    next = std::regex_replace(name, pattern, to);
                    found = true;
                    break;
                }
            }
        }
        if (!found || std::ranges::find(seen, next) != seen.end()) {
            break;
        }
        if (next.size() > 8192) {
            error = tr({"The result is too long", "结果过长"});
            return {};
        }
        name = std::move(next);
        seen.push_back(name);
    }
    return name;
}

// ── settings ────────────────────────────────────────────────────────────────

// Writes one server setting into the redacted document. Numbers stay numbers
// and switches stay booleans because the server rejects a config whose types
// moved; a field the window does not know is left untouched.
inline std::string setSetting(std::string_view json, std::string_view key, std::string_view value,
                              std::string &error) {
    error.clear();
    const Json root = Json::parse(json, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        error = tr({"Not a config document", "不是配置文档"});
        return std::string{json};
    }
    Json out = root;
    Json &target = out.contains("config") && out["config"].is_object() ? out["config"] : out;
    auto server = target.find("server");
    if (server == target.end() || !server->is_object()) {
        error = tr({"No server section", "没有 server 配置"});
        return std::string{json};
    }
    Json &field = (*server)[std::string{key}];
    const bool numeric = field.is_number() || key == "port" || key == "max_attempts" ||
                         key == "request_deadline_sec" || key == "session_affinity_sec" ||
                         key == "circuit_failure_threshold" || key == "circuit_cooldown_sec" ||
                         key == "log_capacity" || key == "log_body_limit" ||
                         key == "traffic_bucket_sec" || key == "traffic_bucket_count" ||
                         key == "response_cache_ttl_sec" ||
                         key == "response_cache_max_entries" ||
                         key == "compact_after_turns" || key == "compaction_keep_recent" ||
                         key == "compaction_timeout_sec";
    if (numeric) {
        int parsed = 0;
        const auto [end, failure] =
            std::from_chars(value.data(), value.data() + value.size(), parsed);
        if (failure != std::errc{} || end != value.data() + value.size()) {
            error = std::format("{} · {}", tr({"Not a number", "不是数字"}), key);
            return std::string{json};
        }
        field = parsed;
        return out.dump(2);
    }
    if (field.is_boolean() || key == "reload_on_change" || key == "pass_through_unknown" ||
        key == "skip_open_circuits" || key == "log_bodies" || key == "persist_telemetry") {
        field = value == "true";
        return out.dump(2);
    }
    // The administrator key is write-only. An empty value keeps the stored one;
    // only an explicit request sends `api_key_clear`.
    field = std::string{value};
    return out.dump(2);
}

// The key is cleared only on request, and the request is a separate flag rather
// than an empty string, because an empty string already means "keep it".
inline std::string clearAdminKey(std::string_view json, std::string &error) {    error.clear();
    const Json root = Json::parse(json, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        error = tr({"Not a config document", "不是配置文档"});
        return std::string{json};
    }
    Json out = root;
    Json &target = out.contains("config") && out["config"].is_object() ? out["config"] : out;
    auto server = target.find("server");
    if (server == target.end() || !server->is_object()) {
        error = tr({"No server section", "没有 server 配置"});
        return std::string{json};
    }
    (*server)["api_key"] = std::string{};
    (*server)["api_key_clear"] = true;
    return out.dump(2);
}

// ── probe ───────────────────────────────────────────────────────────────────

inline std::string probeRequest(std::string_view id) {
    return Json{{"provider", id}}.dump();
}

inline std::string formatProbe(int status, std::string_view body) {
    if (status != 200) {
        return std::format("HTTP {}", status);
    }
    const Json root = Json::parse(body, nullptr, false);
    if (root.is_discarded() || !root.is_object() || !root.contains("models")) {
        return tr({"Invalid probe response", "无效的探测响应"});
    }
    const auto models = root.find("models");
    return std::format("{} · HTTP {} · {:.0f} ms · {} {}", detail::flag(root, "reachable", false)
                           ? tr({"Reachable", "可达"})
                           : tr({"Unreachable", "不可达"}),
                       detail::integer(root, "status", 0),
                       root.contains("latency_ms") && root["latency_ms"].is_number()
                           ? root["latency_ms"].get<double>()
                           : 0.0,
                       models->is_array() ? models->size() : 0, tr({"models", "个模型"}));
}

// ── editing ─────────────────────────────────────────────────────────────────

// What one provider edit carries. Every field is a string because that is what
// a text control hands back; the writer converts and validates, and a bad number
// is an error rather than a silently-zeroed field. `api_key` empty means "keep
// the stored one", exactly as the server reads it — there is no path from this
// window that clears a key without saying so through `clear_key`.
struct ProviderDraft {
    std::string id;
    std::string name;
    std::string base_url;
    std::string api_key;
    bool clear_key = false;
    bool enabled = true;
    std::string priority = "100";
    std::string weight = "1";
    std::string protocol = "openai";
    std::string chat_path;
    std::string api_version;
    std::string region;
    std::string project;
    std::string credentials_file;
    std::string note;
    // One model id per line. Newlines are the separator because a text area is
    // the only multi-value control this toolkit offers.
    std::string models;
    std::string groups;
    std::string headers;
    std::string timeout_sec = "120";
    std::string connect_timeout_sec = "15";
    std::string max_concurrent = "0";
    std::string requests_per_minute = "0";
    std::string price_in = "0";
    std::string price_out = "0";
    bool supports_stream = true;
};

namespace detail {

inline std::vector<std::string> lines(std::string_view text) {
    std::vector<std::string> out;
    for (const auto part : std::views::split(text, '\n')) {
        std::string item{part.begin(), part.end()};
        const auto first = item.find_first_not_of(" \t\r");
        const auto last = item.find_last_not_of(" \t\r");
        if (first == std::string::npos) {
            continue;
        }
        out.push_back(item.substr(first, last - first + 1));
    }
    return out;
}

// "Name: value" per line. A line without a colon is an error: silently dropping
// it would make a typo look like a header that was accepted.
inline bool parseHeaders(std::string_view text, Json &out, std::string &error) {
    out = Json::object();
    for (const auto &line : lines(text)) {
        const auto colon = line.find(':');
        if (colon == std::string::npos) {
            error = std::format("{} · {}", tr({"A header needs `Name: value`", "请求头需要写成 `名称: 值`"}),
                                line);
            return false;
        }
        std::string name = line.substr(0, colon);
        std::string value = line.substr(colon + 1);
        const auto first = name.find_first_not_of(' ');
        const auto last = name.find_last_not_of(' ');
        if (first == std::string::npos) {
            error = tr({"A header has no name", "有请求头缺少名称"});
            return false;
        }
        name = name.substr(first, last - first + 1);
        const auto vfirst = value.find_first_not_of(' ');
        value = vfirst == std::string::npos ? std::string{} : value.substr(vfirst);
        out[name] = value;
    }
    return true;
}

inline bool wholeNumber(std::string_view text, int &out) {
    if (text.empty()) {
        return false;
    }
    const auto [end, failure] = std::from_chars(text.data(), text.data() + text.size(), out);
    return failure == std::errc{} && end == text.data() + text.size();
}

inline bool amount(std::string_view text, double &out) {
    if (text.empty()) {
        return false;
    }
    const auto [end, failure] = std::from_chars(text.data(), text.data() + text.size(), out);
    return failure == std::errc{} && end == text.data() + text.size() && out >= 0.0;
}

// Writes the fields an editor owns onto one provider entry. Fields absent from
// `ProviderDraft` — `model_prices`, the AWS triple, `headers_clear` — are left
// exactly as received, so a save cannot erase what the window never showed.
inline bool applyProviderEdit(Json &entry, const ProviderDraft &edit, bool creating,
                              std::string &error) {
    if (edit.id.empty()) {
        error = tr({"A relay needs an id", "中转站需要一个 id"});
        return false;
    }
    if (edit.base_url.empty()) {
        error = tr({"A relay needs a base URL", "中转站需要一个 base URL"});
        return false;
    }
    if (!edit.base_url.starts_with("http://") && !edit.base_url.starts_with("https://")) {
        error = tr({"The base URL must start with http:// or https://",
                    "base URL 必须以 http:// 或 https:// 开头"});
        return false;
    }
    int priority = 0;
    int weight = 0;
    int timeout = 0;
    int connect = 0;
    int concurrent = 0;
    int rpm = 0;
    double price_in = 0.0;
    double price_out = 0.0;
    if (!wholeNumber(edit.priority, priority)) {
        error = std::format("{} · priority", tr({"Not a number", "不是数字"}));
        return false;
    }
    if (!wholeNumber(edit.weight, weight) || weight < 1) {
        error = std::format("{} · weight", tr({"Not a positive number", "不是正整数"}));
        return false;
    }
    if (!wholeNumber(edit.timeout_sec, timeout) || timeout < 1) {
        error = std::format("{} · timeout_sec", tr({"Not a positive number", "不是正整数"}));
        return false;
    }
    if (!wholeNumber(edit.connect_timeout_sec, connect) || connect < 1) {
        error = std::format("{} · connect_timeout_sec", tr({"Not a positive number", "不是正整数"}));
        return false;
    }
    if (!wholeNumber(edit.max_concurrent, concurrent) || concurrent < 0) {
        error = std::format("{} · max_concurrent", tr({"Not a number", "不是数字"}));
        return false;
    }
    if (!wholeNumber(edit.requests_per_minute, rpm) || rpm < 0) {
        error = std::format("{} · requests_per_minute", tr({"Not a number", "不是数字"}));
        return false;
    }
    if (!amount(edit.price_in, price_in) || !amount(edit.price_out, price_out)) {
        error = std::format("{} · price", tr({"Not a price", "不是价格"}));
        return false;
    }
    Json headers = Json::object();
    if (!parseHeaders(edit.headers, headers, error)) {
        return false;
    }
    // The server rejects an unknown protocol with a path-qualified issue; naming
    // the accepted values here is the difference between a typo and a guess.
    static constexpr std::array protocols{"openai",          "anthropic", "gemini",
                                          "openai_responses", "azure",    "vertex",
                                          "bedrock",         "ollama"};
    const std::string protocol = edit.protocol.empty() ? std::string{"openai"} : edit.protocol;
    if (!protocol.starts_with("plugin:") &&
        std::ranges::find(protocols, protocol) == protocols.end()) {
        error = std::format("{} · {}", tr({"Unknown protocol", "未知协议"}), protocol);
        return false;
    }

    entry["id"] = edit.id;
    entry["name"] = edit.name.empty() ? edit.id : edit.name;
    entry["base_url"] = edit.base_url;
    entry["enabled"] = edit.enabled;
    entry["priority"] = priority;
    entry["weight"] = weight;
    entry["timeout_sec"] = timeout;
    entry["connect_timeout_sec"] = connect;
    entry["max_concurrent"] = concurrent;
    entry["requests_per_minute"] = rpm;
    entry["price_in_per_million"] = price_in;
    entry["price_out_per_million"] = price_out;
    entry["supports_stream"] = edit.supports_stream;
    entry["protocol"] = protocol;
    entry["models"] = lines(edit.models);
    entry["groups"] = lines(edit.groups);
    entry["headers"] = headers;
    // An empty text field means "use the default", and writing an empty string
    // would make the config carry a key the server then has to reinterpret.
    const auto assign = [&entry](const char *key, const std::string &value) {
        if (value.empty()) {
            entry.erase(key);
        } else {
            entry[key] = value;
        }
    };
    assign("chat_path", edit.chat_path);
    assign("api_version", edit.api_version);
    assign("region", edit.region);
    assign("project", edit.project);
    assign("credentials_file", edit.credentials_file);
    assign("note", edit.note);
    // The key is write-only. Empty keeps what the server has stored (matched by
    // id), and only an explicit request clears it.
    if (edit.clear_key) {
        entry["api_key"] = std::string{};
        entry["api_key_clear"] = true;
    } else if (!edit.api_key.empty() || creating) {
        entry["api_key"] = edit.api_key;
    }
    return true;
}

} // namespace detail

// Replaces one provider's editable fields in the redacted document. The `id`
// stays as it was: it is the key the server matches a stored secret against, so
// renaming the id would orphan the key. Every field the editor does not own is
// left untouched.
inline std::string editProvider(std::string_view json, std::size_t index,
                                const ProviderDraft &edit, std::string &error) {
    error.clear();
    const Json root = Json::parse(json, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        error = tr({"Not a config document", "不是配置文档"});
        return std::string{json};
    }
    Json out = root;
    Json &target = out.contains("config") ? out["config"] : out;
    auto providers = target.find("providers");
    if (providers == target.end() || !providers->is_array() || index >= providers->size()) {
        error = tr({"No such provider", "没有这个中转站"});
        return std::string{json};
    }
    ProviderDraft wanted = edit;
    wanted.id = detail::text((*providers)[index], "id");
    if (!detail::applyProviderEdit((*providers)[index], wanted, false, error)) {
        return std::string{json};
    }
    return out.dump(2);
}

// Appends one relay. The id must be free: two relays sharing an id would make
// every route that names it ambiguous, and the server rejects the document
// rather than guessing which one was meant.
inline std::string addProvider(std::string_view json, const ProviderDraft &edit, std::string &error) {
    error.clear();
    const Json root = Json::parse(json, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        error = tr({"Not a config document", "不是配置文档"});
        return std::string{json};
    }
    Json out = root;
    Json &target = out.contains("config") ? out["config"] : out;
    if (!target.contains("providers") || !target["providers"].is_array()) {
        target["providers"] = Json::array();
    }
    for (const auto &entry : target["providers"]) {
        if (detail::text(entry, "id") == edit.id) {
            error = std::format("{} · {}", tr({"That id is already used", "该 id 已被使用"}), edit.id);
            return std::string{json};
        }
    }
    Json entry = Json::object();
    if (!detail::applyProviderEdit(entry, edit, true, error)) {
        return std::string{json};
    }
    target["providers"].push_back(std::move(entry));
    return out.dump(2);
}

// How many route targets a removal would take with it. Counted before the write
// so the window can say what is about to disappear rather than report it after.
struct ProviderImpact {
    int targets = 0;
    std::vector<std::string> routes;
};

inline ProviderImpact providerRemovalImpact(std::string_view json, std::string_view id) {
    ProviderImpact impact;
    const Json root = Json::parse(json, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        return impact;
    }
    const Json &target = root.contains("config") && root["config"].is_object() ? root["config"] : root;
    const auto routes = target.find("routes");
    if (routes == target.end() || !routes->is_array()) {
        return impact;
    }
    for (const auto &route : *routes) {
        const auto targets = route.find("targets");
        if (targets == route.end() || !targets->is_array()) {
            continue;
        }
        int here = 0;
        int total = 0;
        for (const auto &entry : *targets) {
            ++total;
            if (detail::text(entry, "provider") == id) {
                ++here;
            }
        }
        if (here == 0) {
            continue;
        }
        impact.targets += here;
        if (here == total) {
            impact.routes.push_back(detail::text(route, "model"));
        }
    }
    return impact;
}

// Removes one relay and every target that named it. A route left with no
// targets is dropped rather than kept as an empty shell: the server rejects a
// route with no targets, so keeping it would make the whole save fail.
inline std::string removeProvider(std::string_view json, std::string_view id, std::string &error) {
    error.clear();
    const Json root = Json::parse(json, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        error = tr({"Not a config document", "不是配置文档"});
        return std::string{json};
    }
    Json out = root;
    Json &target = out.contains("config") ? out["config"] : out;
    auto providers = target.find("providers");
    if (providers == target.end() || !providers->is_array()) {
        error = tr({"No relays to remove", "没有可删除的中转站"});
        return std::string{json};
    }
    const auto found = std::ranges::find_if(*providers, [&](const Json &entry) {
        return detail::text(entry, "id") == id;
    });
    if (found == providers->end()) {
        error = tr({"No such provider", "没有这个中转站"});
        return std::string{json};
    }
    providers->erase(found);
    if (auto routes = target.find("routes"); routes != target.end() && routes->is_array()) {
        Json kept = Json::array();
        for (auto &route : *routes) {
            auto targets = route.find("targets");
            if (targets == route.end() || !targets->is_array()) {
                kept.push_back(std::move(route));
                continue;
            }
            Json survivors = Json::array();
            for (auto &entry : *targets) {
                if (detail::text(entry, "provider") != id) {
                    survivors.push_back(std::move(entry));
                }
            }
            if (survivors.empty()) {
                continue;
            }
            route["targets"] = std::move(survivors);
            kept.push_back(std::move(route));
        }
        *routes = std::move(kept);
    }
    return out.dump(2);
}

// The body of `PUT /config`. The document this console holds is the whole
// `GET /config` answer — path, exists, config — so the config object is lifted
// out of it here. Sending that answer unchanged would nest a second `config`
// key and the server would read a document with no providers at all.
inline std::string putBody(std::string_view json) {
    const Json root = Json::parse(json, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        return Json{{"config", Json::object()}}.dump();
    }
    const auto nested = root.find("config");
    const Json &doc = (nested != root.end() && nested->is_object()) ? *nested : root;
    return Json{{"config", doc}}.dump();
}

// A file import must never turn a parse failure into an empty configuration.
// Keep credentials verbatim; only the gateway may validate and persist them.
inline std::string configImport(std::string_view text, std::string &error) {
    error.clear();
    const Json root = Json::parse(text, nullptr, false);
    if (!root.is_object()) {
        error = tr({"Configuration must be a JSON object", "配置必须是 JSON 对象"});
        return {};
    }
    const auto nested = root.find("config");
    const Json &doc = nested == root.end() ? root : *nested;
    if (!doc.is_object() || !doc.contains("server") || !doc["server"].is_object() ||
        !doc.contains("providers") || !doc["providers"].is_array() ||
        !doc.contains("routes") || !doc["routes"].is_array()) {
        error = tr({"Configuration needs server, providers and routes",
                    "配置需要 server 对象、providers 数组和 routes 数组"});
        return {};
    }
    return doc.dump(2);
}

// "Save refused" arrives as a validation report, not an error object.
inline std::string formatSaveReply(int status, std::string_view body) {
    if (status == 200) {
        const Json root = Json::parse(body, nullptr, false);
        if (root.is_discarded() || !root.is_object()) {
            return tr({"Saved", "已保存"});
        }
        return detail::flag(root, "saved", false) ? tr({"Saved", "已保存"})
                                                  : tr({"Saved in memory", "已保存到内存"});
    }
    const Json root = Json::parse(body, nullptr, false);
    if (!root.is_discarded() && root.is_object()) {
        if (const auto issues = root.find("issues"); issues != root.end() && issues->is_array() &&
                                                      !issues->empty()) {
            const std::string first = detail::text(issues->front(), "message");
            if (!first.empty()) {
                return std::format("{} · {}", tr({"Save refused", "保存被拒绝"}), first);
            }
        }
        const std::string message = detail::text(root, "message");
        if (!message.empty()) {
            return std::format("{} · {}", tr({"Save refused", "保存被拒绝"}), message);
        }
    }
    return std::format("{} · HTTP {}", tr({"Save refused", "保存被拒绝"}), status);
}

// ── automatic model mapping ─────────────────────────────────────────────────
//
// A port of `web/src/lib/auto-mapping.ts`, kept behaviour-for-behaviour: the two
// consoles must propose the same routes from the same config, or moving between
// them silently rewrites a route table. The rule that matters most is the last
// one — a target always keeps the relay's own model id, even when the route
// name is the normalized public spelling.

struct MappingTarget {
    std::string provider;
    std::string model;
    bool selected = false;
};

struct MappingProposal {
    std::string key;
    std::string model;
    bool selected = true;
    std::vector<MappingTarget> targets;
};

struct MappingPreview {
    std::vector<MappingProposal> proposals;
    std::size_t skipped = 0;
};

namespace detail {

inline char lower(char c) {
    return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
}

inline bool startsWith(std::string_view text, std::string_view prefix) {
    if (text.size() < prefix.size()) {
        return false;
    }
    for (std::size_t i = 0; i < prefix.size(); ++i) {
        if (lower(text[i]) != lower(prefix[i])) {
            return false;
        }
    }
    return true;
}

// `(?:[-_.\d]|$)` after a family name.
inline bool boundary(std::string_view rest) {
    return rest.empty() || rest.front() == '-' || rest.front() == '_' || rest.front() == '.' ||
           std::isdigit(static_cast<unsigned char>(rest.front())) != 0;
}

// `[-_.]` after a family name.
inline bool separator(std::string_view rest) {
    return !rest.empty() && (rest.front() == '-' || rest.front() == '_' || rest.front() == '.');
}

inline bool familyName(std::string_view text) {
    static constexpr std::array<std::string_view, 12> names{
        "chatgpt", "mistral", "mixtral", "codestral", "devstral", "ministral",
        "deepseek", "gemini", "claude", "llama", "qwen", "gpt"};
    for (const auto name : names) {
        if (startsWith(text, name) && boundary(text.substr(name.size()))) {
            return true;
        }
    }
    // `o1`..`o9`, the reasoning models.
    return text.size() >= 2 && lower(text[0]) == 'o' && text[1] >= '1' && text[1] <= '9' &&
           boundary(text.substr(2));
}

struct Identity {
    std::string key;
    std::string name;
    bool prefixed = false;
};

inline std::string trim(std::string_view text) {
    std::size_t begin = 0;
    std::size_t end = text.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(text[begin])) != 0) {
        ++begin;
    }
    while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1])) != 0) {
        --end;
    }
    return std::string{text.substr(begin, end - begin)};
}

inline std::string normalize(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    bool gap = false;
    for (const char c : text) {
        if (c == '_' || std::isspace(static_cast<unsigned char>(c)) != 0) {
            gap = true;
            continue;
        }
        if (gap && !out.empty()) {
            out.push_back('-');
        }
        gap = false;
        out.push_back(lower(c));
    }
    return out;
}

// One row per (vendor namespace, its own model family, which boundary the
// family name must be followed by). A namespace is stripped ONLY when the rest
// still names that vendor's model: `anthropic/gpt-4o` is a relay's own label and
// stays whole, which is what keeps unrelated models out of one route.
struct Namespace {
    std::string_view prefix;
    std::string_view family;
    bool separator_only;
};

inline constexpr std::array namespaces{
    Namespace{"openai/", "gpt", false},      Namespace{"openai/", "chatgpt", false},
    Namespace{"openai/", "o", false},        Namespace{"anthropic/", "claude", true},
    Namespace{"google/", "gemini", true},     Namespace{"models/", "gemini", true},
    Namespace{"deepseek/", "deepseek", true}, Namespace{"qwen/", "qwen", false},
    Namespace{"meta-llama/", "llama", false}, Namespace{"meta/", "llama", false},
    Namespace{"mistralai/", "mistral", true}, Namespace{"mistralai/", "mixtral", true},
    Namespace{"mistralai/", "codestral", true},
    Namespace{"mistralai/", "devstral", true},
    Namespace{"mistralai/", "ministral", true},
};

inline bool familyFollows(std::string_view rest, std::string_view family, bool separator_only) {
    if (!startsWith(rest, family)) {
        return false;
    }
    const std::string_view tail = rest.substr(family.size());
    if (separator_only) {
        return separator(tail);
    }
    // The `o` prefix covers o1..o9; a bare `o` is not a family.
    if (family == "o") {
        return !tail.empty() && tail.front() >= '1' && tail.front() <= '9' && boundary(tail.substr(1));
    }
    return boundary(tail);
}

inline Identity identity(std::string_view raw) {
    const std::string trimmed = trim(raw);
    std::string text = trimmed;
    for (const auto &entry : namespaces) {
        if (startsWith(text, entry.prefix) &&
            familyFollows(std::string_view{text}.substr(entry.prefix.size()), entry.family,
                          entry.separator_only)) {
            text = std::string{std::string_view{text}.substr(entry.prefix.size())};
            break;
        }
    }

    // Unknown names, path-like identifiers and fine-tunes require an exact
    // match: `ft:gpt-4o:org:x` must never be merged with `gpt-4o`.
    if (!familyName(text) || text.find('/') != std::string::npos ||
        text.find(':') != std::string::npos) {
        return {"exact:" + trimmed, trimmed, false};
    }
    const std::string name = normalize(text);
    std::string key = "known:";
    for (const char c : name) {
        key.push_back(c == '.' ? '-' : c);
    }
    return {key, name, name != normalize(trimmed)};
}

inline bool matchPattern(std::string_view pattern, std::string_view model) {
    if (pattern.find('*') == std::string_view::npos) {
        return pattern == model;
    }
    // `*` is the only metacharacter, so this is a plain backtracking match
    // rather than a regex: patterns are user input and a config file is not a
    // place to compile one.
    std::size_t p = 0;
    std::size_t m = 0;
    std::size_t star = std::string_view::npos;
    std::size_t resume = 0;
    while (m < model.size()) {
        if (p < pattern.size() && (pattern[p] == '*' || pattern[p] == model[m])) {
            if (pattern[p] == '*') {
                star = p++;
                resume = m;
            } else {
                ++p;
                ++m;
            }
        } else if (star != std::string_view::npos) {
            p = star + 1;
            m = ++resume;
        } else {
            return false;
        }
    }
    while (p < pattern.size() && pattern[p] == '*') {
        ++p;
    }
    return p == pattern.size();
}

} // namespace detail

inline MappingPreview buildMappingPreview(const std::vector<Provider> &providers,
                                          const std::vector<Route> &routes) {
    struct Group {
        std::string key;
        std::vector<detail::Identity> names;
        std::vector<MappingTarget> targets;
    };
    std::vector<Group> groups;

    // Same priority / descending weight / declaration tie-break as automatic
    // routing, so the order a proposal writes is the order it would be tried.
    std::vector<const Provider *> ordered;
    for (const auto &provider : providers) {
        if (provider.enabled && !provider.id.empty()) {
            ordered.push_back(&provider);
        }
    }
    std::ranges::stable_sort(ordered, [](const Provider *a, const Provider *b) {
        if (a->priority != b->priority) {
            return a->priority < b->priority;
        }
        return a->weight > b->weight;
    });

    for (const Provider *provider : ordered) {
        std::vector<std::string> models = provider->models;
        std::ranges::sort(models);
        models.erase(std::unique(models.begin(), models.end()), models.end());
        for (const auto &model : models) {
            const bool trimmed = !model.empty() && model.front() != ' ' && model.back() != ' ' &&
                                 model.find_first_of(" \t") == std::string::npos;
            if (!trimmed || model.find('*') != std::string::npos) {
                continue;
            }
            const detail::Identity id = detail::identity(model);
            auto group = std::ranges::find(groups, id.key, &Group::key);
            if (group == groups.end()) {
                groups.push_back({id.key, {}, {}});
                group = std::prev(groups.end());
            }
            group->names.push_back(id);
            const bool known = std::ranges::any_of(group->targets, [&](const MappingTarget &target) {
                return target.provider == provider->id && target.model == model;
            });
            if (!known) {
                group->targets.push_back({provider->id, model, false});
            }
        }
    }

    std::vector<std::string> existing;
    for (const auto &route : routes) {
        if (route.model.find('*') == std::string::npos) {
            existing.push_back(detail::identity(route.model).key);
        }
    }

    MappingPreview preview;
    for (auto &group : groups) {
        std::ranges::stable_sort(group.names, [](const detail::Identity &a, const detail::Identity &b) {
            if (a.prefixed != b.prefixed) {
                return !a.prefixed;
            }
            const bool a_dotted = a.name.find('.') != std::string::npos;
            const bool b_dotted = b.name.find('.') != std::string::npos;
            if (a_dotted != b_dotted) {
                return a_dotted;
            }
            return a.name < b.name;
        });
        const std::string model = group.names.front().name;
        const bool taken = std::ranges::find(existing, group.key) != existing.end() ||
                           std::ranges::any_of(routes, [&](const Route &route) {
                               if (detail::matchPattern(route.model, model)) {
                                   return true;
                               }
                               return std::ranges::any_of(group.targets, [&](const MappingTarget &target) {
                                   return detail::matchPattern(route.model, target.model);
                               });
                           });
        if (taken) {
            ++preview.skipped;
            continue;
        }
        // One spelling per provider by default: a relay that advertises both
        // `openai/gpt-4o` and `gpt-4o` gets one target, not two fallbacks that
        // reach the same upstream.
        std::vector<std::string> exact;
        for (const auto &target : group.targets) {
            if (target.model == model) {
                exact.push_back(target.provider);
            }
        }
        std::vector<std::string> chosen;
        for (auto &target : group.targets) {
            if (std::ranges::find(chosen, target.provider) != chosen.end()) {
                continue;
            }
            const bool same_provider_exact = std::ranges::find(exact, target.provider) != exact.end();
            if (same_provider_exact && target.model != model) {
                continue;
            }
            target.selected = true;
            chosen.push_back(target.provider);
        }
        preview.proposals.push_back({group.key, model, true, std::move(group.targets)});
    }
    std::ranges::stable_sort(preview.proposals, [](const MappingProposal &a, const MappingProposal &b) {
        return a.model < b.model;
    });
    return preview;
}

inline std::vector<Route> mappingRoutes(const std::vector<MappingProposal> &proposals) {
    std::vector<Route> routes;
    for (const auto &proposal : proposals) {
        if (!proposal.selected) {
            continue;
        }
        std::string model = proposal.model;
        while (!model.empty() && std::isspace(static_cast<unsigned char>(model.front())) != 0) {
            model.erase(model.begin());
        }
        while (!model.empty() && std::isspace(static_cast<unsigned char>(model.back())) != 0) {
            model.pop_back();
        }
        Route route;
        route.model = std::move(model);
        route.enabled = true;
        for (const auto &target : proposal.targets) {
            if (target.selected) {
                route.targets.push_back({target.provider, target.model});
            }
        }
        routes.push_back(std::move(route));
    }
    return routes;
}

// Validated before anything is written, including edited names: a half-applied
// mapping is worse than a refused one.
inline std::string mappingIssue(const std::vector<MappingProposal> &proposals,
                                const std::vector<Route> &existing) {
    std::vector<std::string> names;
    for (const auto &route : mappingRoutes(proposals)) {
        if (route.model.empty() || route.model.find('*') != std::string::npos) {
            return tr({"A route name is invalid", "路由名称无效"});
        }
        if (route.targets.empty()) {
            return std::format("{}: {}", tr({"No target selected", "未选择目标"}), route.model);
        }
        const bool duplicate = std::ranges::find(names, route.model) != names.end() ||
                               std::ranges::any_of(existing, [&](const Route &item) {
                                   return detail::matchPattern(item.model, route.model);
                               });
        if (duplicate) {
            return std::format("{}: {}", tr({"Route already exists", "路由已存在"}), route.model);
        }
        names.push_back(route.model);
    }
    return {};
}

inline std::string applyMapping(std::string_view json, const MappingPreview &preview,
                                std::string &error) {
    error.clear();
    const Json root = Json::parse(json, nullptr, false);
    if (root.is_discarded() || !root.is_object() || detail::document(root) == nullptr) {
        error = tr({"Not a config document", "不是配置文档"});
        return std::string{json};
    }
    Json out = root;
    Json &target = out.contains("config") ? out["config"] : out;
    Json &routes = target["routes"];
    if (!routes.is_array()) {
        routes = Json::array();
    }
    for (const auto &route : mappingRoutes(preview.proposals)) {
        Json entry = Json::object();
        entry["model"] = route.model;
        entry["enabled"] = route.enabled;
        if (!route.policy.empty()) {
            entry["policy"] = route.policy;
        }
        entry["targets"] = Json::array();
        for (const auto &target_entry : route.targets) {
            Json one = Json::object();
            one["provider"] = target_entry.provider;
            if (!target_entry.model.empty()) {
                one["model"] = target_entry.model;
            }
            entry["targets"].push_back(std::move(one));
        }
        routes.push_back(std::move(entry));
    }
    return out.dump(2);
}

// A provider as the editor's initial draft: multi-value fields joined by
// newlines, headers as `Name: value` lines. Round-tripping this back through
// `addProvider`/`editProvider` reproduces the same document.
inline ProviderDraft draftOf(const Provider &provider) {
    ProviderDraft draft;
    draft.id = provider.id;
    draft.name = provider.name;
    draft.base_url = provider.base_url;
    draft.enabled = provider.enabled;
    draft.priority = std::to_string(provider.priority);
    draft.weight = std::to_string(provider.weight);
    draft.protocol = provider.protocol;
    draft.chat_path = provider.chat_path;
    draft.api_version = provider.api_version;
    draft.region = provider.region;
    draft.project = provider.project;
    draft.credentials_file = provider.credentials_file;
    draft.note = provider.note;
    draft.timeout_sec = std::to_string(provider.timeout_sec);
    draft.connect_timeout_sec = std::to_string(provider.connect_timeout_sec);
    draft.max_concurrent = std::to_string(provider.max_concurrent);
    draft.requests_per_minute = std::to_string(provider.requests_per_minute);
    draft.price_in = std::format("{:.6g}", provider.price_in);
    draft.price_out = std::format("{:.6g}", provider.price_out);
    draft.supports_stream = provider.supports_stream;
    for (const auto &model : provider.models) {
        draft.models += (draft.models.empty() ? "" : "\n") + model;
    }
    for (const auto &group : provider.groups) {
        draft.groups += (draft.groups.empty() ? "" : "\n") + group;
    }
    for (const auto &header : provider.headers) {
        draft.headers += (draft.headers.empty() ? "" : "\n") + header.name + ": " + header.value;
    }
    return draft;
}

// ── route editing ───────────────────────────────────────────────────────────
//
// A route names what a client asks for and lists the relays that can answer it,
// in the order they are tried. The editor writes the whole list at once: a
// route with no targets is rejected by the server, so it can never be saved in
// a half-built state.

struct RouteDraft {
    std::string model;
    std::string policy;
    bool enabled = true;
    // One target per line: `provider` or `provider · upstream-model`. The
    // separator is a middle dot so a model id containing a slash still parses.
    std::string targets;
};

namespace detail {

inline std::vector<RouteTarget> parseTargets(std::string_view text, std::string &error) {
    std::vector<RouteTarget> out;
    for (const auto &line : lines(text)) {
        RouteTarget target;
        const auto dot = line.find("\xc2\xb7"); // U+00B7 middle dot
        if (dot == std::string::npos) {
            target.provider = line;
        } else {
            target.provider = line.substr(0, dot);
            target.model = line.substr(dot + 2);
            const auto first = target.model.find_first_not_of(" \t");
            const auto last = target.model.find_last_not_of(" \t");
            target.model = first == std::string::npos ? std::string{}
                                                      : target.model.substr(first, last - first + 1);
        }
        const auto pfirst = target.provider.find_first_not_of(" \t");
        const auto plast = target.provider.find_last_not_of(" \t");
        target.provider = pfirst == std::string::npos
                              ? std::string{}
                              : target.provider.substr(pfirst, plast - pfirst + 1);
        if (target.provider.empty()) {
            error = tr({"A target needs a relay id", "目标需要中转站 id"});
            return {};
        }
        out.push_back(std::move(target));
    }
    return out;
}

inline Json targetsJson(const std::vector<RouteTarget> &targets) {
    Json array = Json::array();
    for (const auto &target : targets) {
        Json one = Json::object();
        one["provider"] = target.provider;
        if (!target.model.empty()) {
            one["model"] = target.model;
        }
        array.push_back(std::move(one));
    }
    return array;
}

// Rejects what the server would reject anyway, before the write, so the
// operator reads one message instead of a 422 with a path in it.
inline bool applyRouteDraft(Json &entry, const RouteDraft &draft, const Json &providers,
                            std::string &error) {
    if (draft.model.empty()) {
        error = tr({"A route needs a model name", "路由需要一个模型名"});
        return false;
    }
    std::vector<RouteTarget> targets = parseTargets(draft.targets, error);
    if (!error.empty()) {
        return false;
    }
    if (targets.empty()) {
        error = tr({"A route needs at least one target", "路由至少需要一个目标"});
        return false;
    }
    for (const auto &target : targets) {
        bool known = false;
        if (providers.is_array()) {
            for (const auto &provider : providers) {
                if (text(provider, "id") == target.provider) {
                    known = true;
                    break;
                }
            }
        }
        if (!known) {
            error = std::format("{} · {}", tr({"No such relay", "没有这个中转站"}), target.provider);
            return false;
        }
    }
    entry["model"] = draft.model;
    entry["enabled"] = draft.enabled;
    entry["targets"] = targetsJson(targets);
    if (draft.policy.empty()) {
        entry.erase("policy");
    } else {
        entry["policy"] = draft.policy;
    }
    return true;
}

} // namespace detail

inline std::string editRoute(std::string_view json, std::size_t index, const RouteDraft &draft,
                             std::string &error) {
    error.clear();
    const Json root = Json::parse(json, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        error = tr({"Not a config document", "不是配置文档"});
        return std::string{json};
    }
    Json out = root;
    Json &target = out.contains("config") ? out["config"] : out;
    auto routes = target.find("routes");
    if (routes == target.end() || !routes->is_array() || index >= routes->size()) {
        error = tr({"No such route", "没有这条路由"});
        return std::string{json};
    }
    const Json providers = target.contains("providers") ? target["providers"] : Json::array();
    if (!detail::applyRouteDraft((*routes)[index], draft, providers, error)) {
        return std::string{json};
    }
    return out.dump(2);
}

inline std::string addRoute(std::string_view json, const RouteDraft &draft, std::string &error) {
    error.clear();
    const Json root = Json::parse(json, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        error = tr({"Not a config document", "不是配置文档"});
        return std::string{json};
    }
    Json out = root;
    Json &target = out.contains("config") ? out["config"] : out;
    if (!target.contains("routes") || !target["routes"].is_array()) {
        target["routes"] = Json::array();
    }
    for (const auto &route : target["routes"]) {
        if (detail::text(route, "model") == draft.model) {
            error = std::format("{} · {}", tr({"That route already exists", "该路由已存在"}),
                                draft.model);
            return std::string{json};
        }
    }
    const Json providers = target.contains("providers") ? target["providers"] : Json::array();
    Json entry = Json::object();
    if (!detail::applyRouteDraft(entry, draft, providers, error)) {
        return std::string{json};
    }
    target["routes"].push_back(std::move(entry));
    return out.dump(2);
}

inline std::string removeRoute(std::string_view json, std::string_view model, std::string &error) {
    error.clear();
    const Json root = Json::parse(json, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        error = tr({"Not a config document", "不是配置文档"});
        return std::string{json};
    }
    Json out = root;
    Json &target = out.contains("config") ? out["config"] : out;
    auto routes = target.find("routes");
    if (routes == target.end() || !routes->is_array()) {
        error = tr({"No routes to remove", "没有可删除的路由"});
        return std::string{json};
    }
    const auto found = std::ranges::find_if(*routes, [&](const Json &entry) {
        return detail::text(entry, "model") == model;
    });
    if (found == routes->end()) {
        error = tr({"No such route", "没有这条路由"});
        return std::string{json};
    }
    routes->erase(found);
    return out.dump(2);
}

inline RouteDraft draftOf(const Route &route) {
    RouteDraft draft;
    draft.model = route.model;
    draft.policy = route.policy;
    draft.enabled = route.enabled;
    for (const auto &target : route.targets) {
        if (!draft.targets.empty()) {
            draft.targets += "\n";
        }
        draft.targets += target.provider;
        if (!target.model.empty()) {
            draft.targets += " \xc2\xb7 " + target.model;
        }
    }
    return draft;
}

// ── logs: export and clear ──────────────────────────────────────────────────

// The console can only clear its own view: the gateway's ring buffer has no
// truncate endpoint, and inventing one would let a console erase the evidence
// an operator is looking at. Clearing here advances the `since` cursor instead,
// which is what the old console did.
inline std::string logsCsv(const std::vector<LogLine> &lines) {
    const auto quote = [](std::string_view value) {
        std::string out{"\""};
        for (const char c : value) {
            if (c == '"') {
                out += "\"\"";
            } else if (c == '\n' || c == '\r') {
                out += ' ';
            } else {
                out += c;
            }
        }
        out += '"';
        return out;
    };
    std::string out{"time,kind,model,provider,status,level,latency_ms,prompt_tokens,completion_tokens,"
                    "cost_usd,request_id,message\n"};
    for (const auto &line : lines) {
        out += quote(line.time);
        out += ',';
        out += quote(line.kind);
        out += ',';
        out += quote(line.model);
        out += ',';
        out += quote(line.provider);
        out += ',';
        out += quote(line.status);
        out += ',';
        out += quote(line.level);
        out += ',';
        out += std::format("{:.0f},", line.latency_ms);
        out += std::to_string(line.prompt_tokens);
        out += ',';
        out += std::to_string(line.completion_tokens);
        out += ',';
        out += std::format("{:.6f},", line.cost_usd);
        out += quote(line.request_id);
        out += ',';
        out += quote(line.message);
        out += '\n';
    }
    return out;
}

inline std::string logsJson(const std::vector<LogLine> &lines) {
    Json array = Json::array();
    for (const auto &line : lines) {
        array.push_back({{"time", line.time},
                         {"kind", line.kind},
                         {"model", line.model},
                         {"provider", line.provider},
                         {"status", line.status},
                         {"level", line.level},
                         {"message", line.message},
                         {"request_id", line.request_id},
                         {"path", line.path},
                         {"upstream_model", line.upstream_model},
                         {"cache_status", line.cache_status},
                         {"failover", line.failover},
                         {"latency_ms", line.latency_ms},
                         {"prompt_tokens", line.prompt_tokens},
                         {"completion_tokens", line.completion_tokens},
                         {"cost_usd", line.cost_usd}});
    }
    return array.dump(2);
}

// ── cache: clear ────────────────────────────────────────────────────────────

struct CacheReply {
    bool ok = false;
    std::uint64_t cleared = 0;
    std::string error;
};

inline CacheReply parseCacheReply(int status, std::string_view body) {
    CacheReply out;
    const Json root = Json::parse(body, nullptr, false);
    if (status != 200 || root.is_discarded() || !root.is_object()) {
        out.error = std::format("HTTP {}", status);
        return out;
    }
    out.ok = detail::flag(root, "ok", false);
    out.cleared = detail::count(root, "cleared");
    if (!out.ok) {
        out.error = tr({"The gateway refused", "网关拒绝了"});
    }
    return out;
}

// ── plugins: install from a local path ──────────────────────────────────────

// `POST /plugins/install` takes `{id?, folder?, files:{path: source}}`. The
// window reads the directory itself and sends its text files; there is no
// server-side path access, so a remote console cannot make the gateway read a
// file it was not given.
inline std::string pluginInstallRequest(std::string_view id, std::string_view folder,
                                        const std::vector<std::pair<std::string, std::string>> &files) {
    Json body = Json::object();
    if (!id.empty()) {
        body["id"] = id;
    }
    if (!folder.empty()) {
        body["folder"] = folder;
    }
    Json map = Json::object();
    for (const auto &[path, source] : files) {
        map[path] = source;
    }
    body["files"] = std::move(map);
    return body.dump();
}

// Options are edited as one JSON object per plugin. A malformed object is
// refused here rather than by the server, so the text stays in the field.
inline std::string pluginOptionsRequest(std::string_view id, std::string_view json,
                                        std::string &error) {
    error.clear();
    const Json parsed = Json::parse(json, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) {
        error = tr({"Options must be a JSON object", "选项必须是 JSON 对象"});
        return {};
    }
    return Json{{"id", id}, {"options", parsed}}.dump();
}

// ── plugin login ────────────────────────────────────────────────────────────

inline std::string loginStartRequest(std::string_view provider) {
    return Json{{"provider", provider}}.dump();
}

inline std::string loginCompleteRequest(std::string_view id, std::string_view callback) {
    return Json{{"id", id}, {"callback", callback}}.dump();
}

inline std::string loginCancelRequest(std::string_view id) {
    return Json{{"id", id}}.dump();
}

struct LoginReply {
    std::string id;
    std::string url;
    std::string status;
    std::string error;
};

inline LoginReply parseLoginReply(int status, std::string_view body) {
    LoginReply reply;
    const Json root = Json::parse(body, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        reply.error = std::format("HTTP {}", status);
        return reply;
    }
    reply.id = detail::text(root, "id");
    reply.url = detail::text(root, "url");
    reply.status = detail::text(root, "status");
    if (status != 200) {
        reply.error = detail::text(root, "message");
        if (reply.error.empty()) {
            reply.error = std::format("HTTP {}", status);
        }
    }
    return reply;
}

// ── formatting ──────────────────────────────────────────────────────────────

inline std::string humanCount(std::uint64_t value) {
    if (value < 1000) {
        return std::to_string(value);
    }
    if (value < 1000000) {
        return std::format("{:.1f}k", static_cast<double>(value) / 1000.0);
    }
    if (value < 1000000000) {
        return std::format("{:.1f}M", static_cast<double>(value) / 1000000.0);
    }
    return std::format("{:.1f}G", static_cast<double>(value) / 1000000000.0);
}

inline std::string humanMillis(double ms) {
    return ms < 10.0 ? std::format("{:.2f} ms", ms) : std::format("{:.0f} ms", ms);
}

// Byte counts as the console shows them. 1024-based, because these are
// transferred bytes and an operator comparing them against `du` expects the
// same unit.
inline std::string humanBytes(std::uint64_t value) {
    constexpr double kKb = 1024.0;
    constexpr double kMb = kKb * 1024.0;
    constexpr double kGb = kMb * 1024.0;
    const double bytes = static_cast<double>(value);
    if (bytes < kKb) {
        return std::format("{} B", value);
    }
    if (bytes < kMb) {
        return std::format("{:.1f} KB", bytes / kKb);
    }
    if (bytes < kGb) {
        return std::format("{:.1f} MB", bytes / kMb);
    }
    return std::format("{:.2f} GB", bytes / kGb);
}

// A duration as `1d 4h` / `3h 12m` / `45s`. Negative input is not a duration,
// and printing `0s` for it would make a value that is not a measurement look
// like one.
inline std::string humanUptime(double seconds) {
    if (seconds < 0.0) {
        return "—";
    }
    const auto total = static_cast<std::uint64_t>(seconds);
    const std::uint64_t days = total / 86400;
    const std::uint64_t hours = (total % 86400) / 3600;
    const std::uint64_t minutes = (total % 3600) / 60;
    if (days > 0) {
        return std::format("{}d {}h", days, hours);
    }
    if (hours > 0) {
        return std::format("{}h {}m", hours, minutes);
    }
    if (minutes > 0) {
        return std::format("{}m {}s", minutes, total % 60);
    }
    return std::format("{}s", total);
}

// A success rate. A ratio over zero requests is not 0%: nothing was attempted,
// and claiming a rate would read as a total outage.
inline std::string percentOf(std::uint64_t part, std::uint64_t whole) {
    if (whole == 0) {
        return "—";
    }
    return std::format("{:.1f}%", 100.0 * static_cast<double>(part) / static_cast<double>(whole));
}

inline std::string usd(double value) {
    return value > 0.0 ? std::format("${:.4f}", value) : std::string{"—"};
}

// The width of a trend window: "24h" for hour-wide buckets, "2h" for
// minute-wide ones. The count alone would read as hours whatever the width is.
inline std::string trendWindow(std::size_t buckets, int bucket_sec) {
    const long long total = static_cast<long long>(buckets) * bucket_sec;
    if (total > 0 && total % 86400 == 0) {
        return std::format("{}d", total / 86400);
    }
    if (total > 0 && total % 3600 == 0) {
        return std::format("{}h", total / 3600);
    }
    return std::format("{}m", total / 60);
}

// One bar's time label: how far back this bucket is from the newest one. Drawn
// as an offset rather than a clock time because a restored history's timestamps
// are the server's, and a reader comparing two runs wants the shape, not a
// wall clock that may not match their own.
inline std::string trendOffsetLabel(std::size_t position, std::size_t total, int bucket_sec) {
    if (total == 0 || position >= total) {
        return "—";
    }
    const long long back = static_cast<long long>(total - 1 - position) * bucket_sec;
    if (back <= 0) {
        return tr({"now", "现在"});
    }
    return std::format("-{}", humanUptime(static_cast<double>(back)));
}

// The relay health table's verdict for one row. A relay with a healthy breaker
// that has never been asked anything has not been shown healthy, so it reads
// `unknown` rather than `healthy`.
inline std::string_view healthLabel(std::string_view state, std::uint64_t requests) {
    if (state == "healthy") {
        return requests == 0 ? std::string_view{tr({"unknown", "未知"})}
                             : std::string_view{tr({"healthy", "健康"})};
    }
    if (state == "degraded") {
        return tr({"degraded", "降级"});
    }
    if (state == "open") {
        return tr({"open", "已熔断"});
    }
    return tr({"unknown", "未知"});
}

// The busiest interval's request count, which is what the trend scales to. The
// shape is relative, so an absolute axis would only add noise.
inline std::uint64_t trendPeak(const std::vector<TrafficBucket> &buckets) {
    std::uint64_t peak = 0;
    for (const auto &bucket : buckets) {
        peak = std::max(peak, bucket.requests);
    }
    return peak;
}

// One bar per bucket, scaled to the peak. Drawn as text because this toolkit
// has no chart primitive, and a bar of block characters is readable, copyable
// and needs no extra dependency.
inline std::string trendBar(std::uint64_t value, std::uint64_t peak, int width = 12) {
    if (peak == 0 || width <= 0) {
        return std::string(static_cast<std::size_t>(width), ' ');
    }
    const auto filled = static_cast<int>(
        std::max(0.0, std::round(static_cast<double>(value) / static_cast<double>(peak) * width)));
    std::string bar(static_cast<std::size_t>(filled), '#');
    bar.append(static_cast<std::size_t>(width - filled), '.');
    return bar;
}

} // namespace lrdesktop
