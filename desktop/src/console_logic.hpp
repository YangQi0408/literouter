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
#include <atomic>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <format>
#include <limits>
#include <optional>
#include <random>
#include <regex>
#include <string>
#include <string_view>
#include <system_error>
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

// Resolved from the environment at startup, then owned by the window so the
// sidebar can switch language without a restart.
inline bool chinese() {
    for (const char *var : {"GALE_LANG", "LC_ALL", "LC_MESSAGES", "LANG"}) {
        const char *value = std::getenv(var);
        if (value != nullptr && *value != '\0' && std::string_view{value} != "auto") {
            return std::string_view{value}.starts_with("zh");
        }
    }
    return false;
}

// The language is a parameter so a test can read both columns from one process.
inline const char *tr(Label label, bool use_chinese) {
    return use_chinese ? label.zh : label.en;
}

// The window's current language. A reference rather than a value so the toggle
// writes it in place; the UI reads it through the same `tr()` every call site
// already uses.
inline bool &languageFlag() {
    static bool zh = chinese();
    return zh;
}

inline void setLanguage(bool use_chinese) {
    languageFlag() = use_chinese;
}

inline const char *tr(Label label) {
    return tr(label, languageFlag());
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
    "gale-desktop [--port N] [--https] [--serve] [--quiet]\n"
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
    std::uint64_t retries_in = 0;
    std::uint64_t bytes_out = 0;
    std::uint64_t bytes_in = 0;
    std::uint64_t tokens_prompt = 0;
    std::uint64_t tokens_completion = 0;
    double latency_ms_avg = 0.0;
    double latency_ms_p95 = 0.0;
    double cost_usd = 0.0;
};

// One row of the `/v1/models` answer. `targets` is the chain the gateway would
// walk for that name, already formatted by the server, so the panel does not
// have to re-derive it from the config document.
struct AvailableModel {
    std::string id;
    std::vector<std::string> targets;
    bool enabled = true;
    std::string policy;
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
    std::uint64_t cache_misses = 0;
    std::uint64_t cache_entries = 0;
    // What `/v1/models` advertises. `/status` does not send it, so it is empty
    // unless the caller merged that second answer in.
    std::vector<std::string> available_models;
    std::vector<AvailableModel> models_available;
    std::vector<TrafficBucket> hourly;
    std::vector<ModelStat> models;
    std::vector<RelayStat> relays;
    std::vector<RelayHealth> health;
};

struct Header {
    std::string name;
    std::string value;
};

// One per-model price override. A relay with a single price leaves the list
// empty and uses `price_in` / `price_out`.
struct ModelPrice {
    std::string model;
    double price_in = 0.0;
    double price_out = 0.0;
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
    std::string embeddings_path;
    // `openai_responses` relays can be asked to drop the encrypted reasoning
    // state before the answer is returned.
    bool strip_responses_state = false;
    // Where each withheld secret came from: "env" is still a reference the
    // server resolves, "literal" means it was blanked and is stored in the file.
    std::string aws_access_key_source;
    std::string aws_secret_key_source;
    std::string aws_session_token_source;
    // The gateway sends a per-header map here; this scalar is filled only when a
    // document carries a scalar, and stays empty for the map.
    std::string headers_source;
    std::vector<ModelPrice> model_prices;
};

// A target is exactly one of: a relay (`provider`), a relay group (`group`), or
// another route (`route`). `policy` overrides the scheduling for this hop.
struct RouteTarget {
    std::string provider;
    std::string model;
    std::string group;
    std::string route;
    std::string policy;
};

struct Route {
    std::string model;
    std::string policy;
    std::vector<RouteTarget> targets;
    bool enabled = false;
    // Parsed only, so a save round-trips it: the editor has no field for it.
    std::string note;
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
    // The ring's own ordering, and what the incremental fetch pages by.
    std::uint64_t seq = 0;
    std::string ingress_protocol;
    std::string upstream_protocol;
    std::string client_ip;
    std::string user_agent;
    bool stream = false;
    // `bytes_in` is what was sent upstream, `bytes_out` the response size.
    std::uint64_t bytes_in = 0;
    std::uint64_t bytes_out = 0;
    int attempt = 0;
    int attempts_total = 0;
    // Where the latency went: queueing, first byte, then the stream.
    double wait_ms = 0.0;
    double ttfb_ms = 0.0;
    double stream_ms = 0.0;
    std::string error;
    std::string request_body;
    std::string response_body;
    std::string datetime;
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

// One control a plugin declares under `ui.fields`. `kind` is one of
// `boolean`, `text`, `number`, `string-map` or `string-list`, and decides which
// control the options dialog draws.
struct PluginField {
    std::string key;
    std::string kind;
    std::string label;
    std::string hint;
    std::string value;
};

struct LoginEndpoint {
    std::string name;
    std::string url;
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
    // `ui.fields`, already localized. Empty means the plugin declares no form
    // and the dialog edits its options as JSON.
    std::vector<PluginField> fields;
    // The OAuth endpoints a login walks through, named by the plugin.
    std::vector<LoginEndpoint> login_endpoints;
    // Provenance from the marketplace's `.gale-meta.json`. A plugin
    // installed from disk has empty strings and `official == false`.
    std::string version;
    std::string source;
    std::string latest_version;
    bool official = false;
    // "" means "follow the default policy"; "on"/"off" are explicit choices.
    std::string auto_update;
    bool auto_update_effective = false;
    bool pinned = false;
    bool update_available = false;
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
    std::string name;
    std::string kind;
    std::string version;
    std::string source;
    std::string url;
    // `summary` is the catalog's own bilingual copy; the window prefers it and
    // falls back to its built-in description.
    std::string summary_en;
    std::string summary_zh;
    bool official = false;
    bool installed = false;
};

// One page's parsed state. `valid` is false when the body was not the shape the
// page expects: a wrong response is a different problem from an empty one, and
// the window says which rather than drawing a blank table.
// One entry of the gateway's `validation.issues`. `path` is a config path such
// as `providers[2].base_url`, which is what makes the message locatable.
struct ValidationIssue {
    std::string level; // "error" | "warning" | "info"
    std::string path;
    std::string message;
};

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
    // `validation.issues`: what the gateway would refuse, shown before a save.
    std::vector<ValidationIssue> issues;
    // The config file cannot be written on this deployment, so Save is refused
    // before it is sent.
    bool config_read_only = false;
};

// Which of the three states the sidebar's gateway card reports. It answers
// "is this thing running and does it accept me" before any page is read, so it
// is derived from the same reply the page body renders: a card that said
// "Online" beside "Gateway unavailable" misinformed the operator exactly in the
// two situations they opened the window to diagnose.
enum class GatewayState { Online, Offline, AuthRequired };

inline GatewayState gatewayState(const PageData &page) {
    if (!page.error.empty()) {
        return GatewayState::Offline;
    }
    if (page.status == 401 || page.status == 403) {
        return GatewayState::AuthRequired;
    }
    // 0 is the not-yet-read snapshot the window opens with.
    if (page.status == 0 || page.status == 200) {
        return GatewayState::Online;
    }
    return GatewayState::Offline;
}

inline Label gatewayLabel(GatewayState state) {
    switch (state) {
        case GatewayState::Offline:
            return {"Offline", "离线"};
        case GatewayState::AuthRequired:
            return {"Auth required", "需要密钥"};
        case GatewayState::Online:
            break;
    }
    return {"Online", "在线"};
}

inline std::string_view pagePath(std::size_t page) {
    constexpr std::array paths{"/status", "/config", "/config", "/logs?since=0&limit=80",
                               "/plugins", "/config"};
    return page > paths.size() ? std::string_view{} : std::string_view{paths[page]};
}

// A log read that starts after the newest entry this window already holds. The
// gateway numbers its ring, so `since` is a cursor rather than a timestamp: a
// poll asks for what arrived, not for a time window that would re-send rows.
inline std::string logsPath(std::uint64_t since, std::size_t limit = 80) {
    return std::format("/logs?since={}&limit={}", since, limit);
}

// ── small readers ───────────────────────────────────────────────────────────

// Case-folded copy for the search boxes. Shared by the page filters, so it sits
// above them rather than inside one of the two `detail` blocks.
inline std::string lower(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (const char c : text) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return out;
}

// What the market search and kind filter show. Market entries have no localized
// description on the wire here, so the human-facing names are paired in both
// languages and the id stays filterable in either.
inline Label marketKindLabel(std::string_view kind) {
    if (kind == "middleware") return {"Middleware", "中间件"};
    if (kind == "provider") return {"Provider", "中转提供方"};
    return {"All types", "全部类型"};
}

// Short descriptions for the market entries the project ships. Unknown ids get
// no invented copy: the id, kind, version and source are still shown.
inline Label marketDescription(std::string_view id) {
    if (id == "model-map") return {"Rewrites model names before a request reaches a relay.",
                                  "请求到达中转站前重写模型名。"};
    if (id == "system-prompt") return {"Adds a system prompt to requests that do not carry one.",
                                      "为没有系统提示词的请求补上系统提示词。"};
    if (id == "word-guard") return {"Blocks or replaces configured words in prompts.",
                                   "拦截或替换提示词中配置的词语。"};
    if (id == "think-tags") return {"Normalizes reasoning tags between protocols.",
                                   "在不同协议间规范思考标签。"};
    if (id == "param-override") return {"Overrides request parameters with configured values.",
                                        "用配置值覆盖请求参数。"};
    if (id == "example-provider") return {"A minimal provider plugin example.", "最小中转提供方插件示例。"};
    if (id == "codex-subscription") return {"Signs Codex subscription requests in with a local browser flow.",
                                           "用本地浏览器流程登录 Codex 订阅请求。"};
    return {};
}

// The gateway accepts lowercase letters, digits, underscores and hyphens.
// Checking before upload turns a rejected install into a field error instead of
// a failed request.
inline bool validPluginId(std::string_view id) {
    if (id.empty()) {
        return false;
    }
    for (const char c : id) {
        const bool letter = c >= 'a' && c <= 'z';
        const bool digit = c >= '0' && c <= '9';
        if (!letter && !digit && c != '_' && c != '-') {
            return false;
        }
    }
    return true;
}

inline bool marketMatches(const MarketEntry &entry, std::string_view query,
                          std::string_view kind) {
    if (kind == "middleware" || kind == "provider") {
        const std::string actual = lower(entry.kind);
        // Provider plugins declare either `provider` or `example-provider`.
        if (kind == "provider" ? actual.find("provider") == std::string::npos
                                : actual.find("provider") != std::string::npos) {
            return false;
        }
    }
    if (query.empty()) {
        return true;
    }
    const std::string needle = lower(query);
    for (const std::string *field : {&entry.id, &entry.kind, &entry.source, &entry.url}) {
        if (lower(*field).find(needle) != std::string::npos) {
            return true;
        }
    }
    return false;
}

// A config document the deployment cannot write (a read-only bind mount, a
// container layer). Both the root and the server object are checked because the
// gateway has reported it in each place across versions.
inline bool isConfigReadOnly(const Json &root) {
    for (const auto *object : {&root}) {
        const auto flag = object->find("read_only");
        if (flag != object->end() && flag->is_boolean()) {
            return flag->get<bool>();
        }
    }
    const auto server = root.find("server");
    if (server != root.end() && server->is_object()) {
        const auto flag = server->find("read_only");
        if (flag != server->end() && flag->is_boolean()) {
            return flag->get<bool>();
        }
    }
    return false;
}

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

// `/v1/models` answers an OpenAI-shaped list where each entry may carry a
// `gale` block naming the chain the gateway would walk. Read here so the
// overview panel and the page loader agree on what a model row is.
inline std::vector<AvailableModel> readModels(const Json &root) {
    std::vector<AvailableModel> out;
    const auto items = root.find("data");
    if (items == root.end() || !items->is_array()) {
        return out;
    }
    for (const auto &item : *items) {
        if (!item.is_object()) {
            continue;
        }
        AvailableModel row;
        row.id = text(item, "id");
        if (row.id.empty()) {
            continue;
        }
        if (const auto meta = item.find("gale");
            meta != item.end() && meta->is_object()) {
            row.enabled = flag(*meta, "enabled", true);
            row.policy = text(*meta, "policy");
            if (const auto hops = meta->find("targets");
                hops != meta->end() && hops->is_array()) {
                for (const auto &hop : *hops) {
                    if (hop.is_string()) {
                        row.targets.push_back(hop.get<std::string>());
                    }
                }
            }
        }
        out.push_back(std::move(row));
    }
    return out;
}

// A non-200 answer advertises nothing rather than pretending the gateway has no
// models.
inline std::vector<AvailableModel> parseModels(int status, std::string_view body) {
    if (status != 200) {
        return {};
    }
    const Json root = Json::parse(body, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        return {};
    }
    return readModels(root);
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
    std::string value = text(label, languageFlag() ? "zh" : "en");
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
    provider.embeddings_path = text(entry, "embeddings_path");
    provider.strip_responses_state = flag(entry, "strip_responses_state", false);
    provider.aws_access_key_source = text(entry, "aws_access_key_source");
    provider.aws_secret_key_source = text(entry, "aws_secret_key_source");
    provider.aws_session_token_source = text(entry, "aws_session_token_source");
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
    // The gateway reports the source per header; the editor wants one verdict,
    // and "a secret is stored literally" is the part that changes what it does.
    if (const auto sources = entry.find("headers_source");
        sources != entry.end() && sources->is_object()) {
        provider.headers_source = "env";
        for (auto it = sources->begin(); it != sources->end(); ++it) {
            if (it.value().is_string() && it.value().get<std::string>() == "literal") {
                provider.headers_source = "literal";
                break;
            }
        }
    } else {
        provider.headers_source = text(entry, "headers_source");
    }
    if (const auto prices = entry.find("model_prices"); prices != entry.end() && prices->is_object()) {
        for (auto it = prices->begin(); it != prices->end(); ++it) {
            if (!it.value().is_object()) {
                continue;
            }
            ModelPrice price;
            price.model = it.key();
            price.price_in = number(it.value(), "price_in_per_million", 0.0);
            price.price_out = number(it.value(), "price_out_per_million", 0.0);
            provider.model_prices.push_back(std::move(price));
        }
        // Sorted so the editor's rows do not jump around between refreshes.
        std::ranges::sort(provider.model_prices, {}, &ModelPrice::model);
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

inline std::vector<Route> readRoutes(const Json &doc) {
    std::vector<Route> out;
    const auto routes = doc.find("routes");
    if (routes == doc.end() || !routes->is_array()) {
        return out;
    }
    for (const auto &entry : *routes) {
        if (!entry.is_object()) {
            continue;
        }
        Route route;
        route.model = text(entry, "model");
        route.policy = text(entry, "policy");
        route.note = text(entry, "note");
        route.enabled = flag(entry, "enabled", true);
        const auto targets = entry.find("targets");
        if (targets != entry.end() && targets->is_array()) {
            for (const auto &target : *targets) {
                if (!target.is_object()) {
                    continue;
                }
                RouteTarget parsed;
                parsed.provider = text(target, "provider");
                parsed.model = text(target, "model");
                parsed.group = text(target, "group");
                parsed.route = text(target, "route");
                parsed.policy = text(target, "policy");
                route.targets.push_back(std::move(parsed));
            }
        }
        out.push_back(std::move(route));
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
    out.cache_misses = count(root, "cache_misses");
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
            stat.retries_in = count(item, "retries_in");
            stat.bytes_out = count(item, "bytes_out");
            stat.bytes_in = count(item, "bytes_in");
            stat.tokens_prompt = count(item, "tokens_prompt");
            stat.tokens_completion = count(item, "tokens_completion");
            stat.latency_ms_avg = number(item, "latency_ms_avg", 0.0);
            stat.latency_ms_p95 = number(item, "latency_ms_p95", 0.0);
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
    const Label updates{"Updates", "软件更新"};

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
    add("check_updates", {"Check for updates at startup", "启动时自动检查更新"}, updates, "switch",
        0, 0, {},
        {"Silently checks GitHub Releases once on launch", "启动时在后台静默检查一次 GitHub Releases 新版本"});
    add("china_mirror", {"China mirror", "国内镜像"}, updates, "switch", 0, 0, {},
        {"Prefer byte-identical jsDelivr mirrors for plugins and channel picks",
         "优先使用逐字节一致的 jsDelivr 国内镜像拉取插件与更新通道清单"});
    add("update_channel", {"Update channel", "更新通道"}, updates, "choice", 0, 0,
        {"every", "stable", "daily"},
        {"every = every release; stable / daily follow the repository channels branch",
         "every 跟随每次发布；stable / daily 跟随仓库 channels 分支"});
    add("update_source", {"Update source", "更新源"}, updates, "choice", 0, 0,
        {"auto", "github"},
        {"auto tries China mirror fallback; github uses GitHub endpoints only",
         "auto 允许国内镜像回退；github 仅使用 GitHub 端点"});
    add("update_mirror", {"Download mirror prefix", "下载镜像前缀"}, updates, "text", 0, 0, {},
        {"Optional prefix before GitHub URLs (e.g. https://gh-proxy.com/); SHA-256 & signature are still verified",
         "可选的 GitHub 下载代理前缀（如 https://gh-proxy.com/），下载后仍严格验签与校验 SHA-256"});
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

// The `@group` chips the providers page offers, without the `@` the UI adds.
inline std::vector<std::string> allGroupNames(const std::vector<Provider> &providers) {
    std::vector<std::string> out;
    for (const auto &provider : providers) {
        for (const auto &group : provider.groups) {
            if (!group.empty() && std::ranges::find(out, group) == out.end()) {
                out.push_back(group);
            }
        }
    }
    std::ranges::sort(out);
    return out;
}

// The providers page's search box and two chips. `query` is a substring of any
// field an operator would type; an empty query matches, so the unfiltered page
// needs no special case.
inline bool filterProviders(const Provider &provider, std::string_view query,
                            std::string_view status, std::string_view group) {
    if (status == "enabled" && !provider.enabled) {
        return false;
    }
    if (status == "disabled" && provider.enabled) {
        return false;
    }
    if (!group.empty() && std::ranges::find(provider.groups, group) == provider.groups.end()) {
        return false;
    }
    const std::string needle = lower(query);
    if (needle.empty()) {
        return true;
    }
    if (lower(provider.id).find(needle) != std::string::npos ||
        lower(provider.name).find(needle) != std::string::npos ||
        lower(provider.base_url).find(needle) != std::string::npos ||
        lower(provider.protocol).find(needle) != std::string::npos) {
        return true;
    }
    for (const auto &list : {&provider.groups, &provider.models}) {
        for (const auto &item : *list) {
            if (lower(item).find(needle) != std::string::npos) {
                return true;
            }
        }
    }
    return false;
}

// What a probe discovered merged into what the relay already lists. The current
// order is kept so a save does not reorder a hand-written list.
inline std::vector<std::string> mergeDiscoveredModels(const std::vector<std::string> &current,
                                                     const std::vector<std::string> &discovered) {
    std::vector<std::string> out = current;
    for (const auto &model : discovered) {
        if (!model.empty() && std::ranges::find(out, model) == out.end()) {
            out.push_back(model);
        }
    }
    return out;
}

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
        // `/status` carries no model list; a caller that merged `/v1/models`
        // in gets it read here so one page object holds both.
        if (const auto models = root.find("models"); models != root.end() && models->is_array()) {
            for (const auto &model : *models) {
                const std::string id =
                    model.is_string() ? model.get<std::string>() : detail::text(model, "id");
                if (id.empty()) {
                    continue;
                }
                out.overview.available_models.push_back(id);
                AvailableModel row;
                row.id = id;
                row.enabled = true;
                const auto meta = model.is_object() ? model.find("gale") : model.end();
                if (meta != model.end() && meta->is_object()) {
                    row.enabled = detail::flag(*meta, "enabled", true);
                    row.policy = detail::text(*meta, "policy");
                    if (const auto hops = meta->find("targets");
                        hops != meta->end() && hops->is_array()) {
                        for (const auto &hop : *hops) {
                            if (hop.is_string()) {
                                row.targets.push_back(hop.get<std::string>());
                            }
                        }
                    }
                }
                out.overview.models_available.push_back(std::move(row));
            }
        }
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
            line.seq = detail::count(entry, "seq");
            line.ingress_protocol = detail::text(entry, "ingress_protocol");
            line.upstream_protocol = detail::text(entry, "upstream_protocol");
            line.client_ip = detail::text(entry, "client_ip");
            line.user_agent = detail::text(entry, "user_agent");
            line.stream = detail::flag(entry, "stream", false);
            line.bytes_in = detail::count(entry, "request_bytes");
            line.bytes_out = detail::count(entry, "bytes");
            line.attempt = detail::integer(entry, "attempt", 0);
            line.attempts_total = detail::integer(entry, "attempts_total", 0);
            line.wait_ms = detail::number(entry, "wait_ms", 0.0);
            line.ttfb_ms = detail::number(entry, "ttfb_ms", 0.0);
            line.stream_ms = detail::number(entry, "stream_ms", 0.0);
            // The gateway writes a refusal into `message`; `error` is only
            // present when the relay itself returned one.
            line.error = detail::text(entry, "error");
            line.request_body = detail::text(entry, "request_body");
            line.response_body = detail::text(entry, "response_body");
            line.datetime = detail::text(entry, "datetime");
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
            plugin.version = detail::text(entry, "version");
            plugin.source = detail::text(entry, "source");
            plugin.latest_version = detail::text(entry, "latest_version");
            plugin.official = detail::flag(entry, "official", false);
            plugin.auto_update = detail::text(entry, "auto_update");
            plugin.auto_update_effective = detail::flag(entry, "auto_update_effective", false);
            plugin.pinned = detail::flag(entry, "pinned", false);
            plugin.update_available = detail::flag(entry, "update_available", false);
            if (const auto options = entry.find("options");
                options != entry.end() && options->is_object()) {
                plugin.options = options->dump(2);
            }
            // Either `{authorize, token, upstream}` or a list of strings/objects.
            if (const auto endpoints = entry.find("login_endpoints"); endpoints != entry.end()) {
                if (endpoints->is_array()) {
                    for (const auto &endpoint : *endpoints) {
                        if (endpoint.is_string()) {
                            const std::string value = endpoint.get<std::string>();
                            if (!value.empty()) {
                                plugin.login_endpoints.push_back({value, value});
                            }
                        } else if (endpoint.is_object()) {
                            LoginEndpoint item;
                            item.name = detail::text(endpoint, "name");
                            item.url = detail::text(endpoint, "url");
                            if (item.name.empty()) {
                                item.name = item.url;
                            }
                            if (!item.url.empty()) {
                                plugin.login_endpoints.push_back(std::move(item));
                            }
                        }
                    }
                } else if (endpoints->is_object()) {
                    for (auto it = endpoints->begin(); it != endpoints->end(); ++it) {
                        if (it.value().is_string() && !it.value().get<std::string>().empty()) {
                            plugin.login_endpoints.push_back(
                                {it.key(), it.value().get<std::string>()});
                        }
                    }
                }
            }
            if (const auto ui = entry.find("ui"); ui != entry.end() && ui->is_object()) {
                plugin.title = detail::localized(detail::child(*ui, "title"));
                plugin.page = detail::flag(*ui, "page", false);
                if (const auto fields = ui->find("fields");
                    fields != ui->end() && fields->is_array()) {
                    for (const auto &item : *fields) {
                        if (!item.is_object()) {
                            continue;
                        }
                        PluginField field;
                        field.key = detail::text(item, "key");
                        if (field.key.empty()) {
                            continue;
                        }
                        // The plugin spells the control `type`; the docs show
                        // both, so either key is accepted.
                        field.kind = detail::text(item, "kind");
                        if (field.kind.empty()) {
                            field.kind = detail::text(item, "type");
                        }
                        if (field.kind.empty()) {
                            field.kind = "text";
                        }
                        field.label = detail::localized(detail::child(item, "label"));
                        if (field.label.empty()) {
                            field.label = field.key;
                        }
                        field.hint = detail::localized(detail::child(item, "hint"));
                        plugin.fields.push_back(std::move(field));
                    }
                }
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
        // The validation banner and the read-only warning are drawn above the
        // form, so they are read before the server block is checked.
        if (const auto validation = root.find("validation");
            validation != root.end() && validation->is_object()) {
            if (const auto issues = validation->find("issues");
                issues != validation->end() && issues->is_array()) {
                for (const auto &item : *issues) {
                    if (!item.is_object()) {
                        continue;
                    }
                    out.issues.push_back({detail::text(item, "level"), detail::text(item, "path"),
                                          detail::text(item, "message")});
                }
            }
        }
        out.config_read_only = isConfigReadOnly(root);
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
        out.routes = detail::readRoutes(*doc);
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

// The filter selects the console offers, as ids rather than labels: the id is
// what `filterLogs` compares against.
inline const std::vector<std::string> &levelIds() {
    static const std::vector<std::string> ids{"all", "info", "warn", "error"};
    return ids;
}

inline const std::vector<std::string> &kindIds() {
    static const std::vector<std::string> ids{"all",    "chat",       "responses", "anthropic",
                                              "gemini", "embeddings", "other"};
    return ids;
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
            // `other` is the catch-all chip: it takes every kind the list above
            // does not name, so a kind this build has never heard of is still
            // reachable by a filter.
            const bool unlisted =
                kind == "other" && std::ranges::find(kindIds(), line.kind) == kindIds().end();
            if (!unlisted) {
                continue;
            }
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

// The filter selects the console offers, as ids rather than labels: the id is
// what `filterLogs` compares against.
inline std::uint64_t lastLogSeq(const std::vector<LogLine> &logs) {
    std::uint64_t last = 0;
    for (const auto &line : logs) {
        last = std::max(last, line.seq);
    }
    return last;
}

// Merges a poll into the ring the page already shows. The gateway's ring is
// ordered by `seq`, so an id already present is the same row rather than a new
// one; `capacity` bounds what the window keeps. A page whose seqs are all lower
// than what is held means the server restarted and started numbering again, so
// the incoming page replaces the view instead of being appended behind it.
inline std::vector<LogLine> appendLogs(std::vector<LogLine> existing,
                                       const std::vector<LogLine> &incoming,
                                       std::size_t capacity) {
    if (incoming.empty()) {
        return existing;
    }
    // Clear view can empty the ring while a poll is in flight: do not read
    // `front()` until there is a row to read.
    const bool restart = !existing.empty() && [&] {
        std::uint64_t lowest = existing.front().seq;
        for (const auto &line : existing) {
            lowest = std::min(lowest, line.seq);
        }
        return std::ranges::all_of(incoming, [&](const LogLine &line) {
            return line.seq < lowest;
        });
    }();
    if (restart) {
        existing = incoming;
    } else {
        for (const auto &line : incoming) {
            const bool known = std::ranges::any_of(
                existing, [&line](const LogLine &held) { return held.seq == line.seq; });
            if (!known) {
                existing.push_back(line);
            }
        }
    }
    // Newest first, the same order `parsePage` returns, so a polled page and a
    // freshly loaded one cannot disagree about which row is on top.
    std::ranges::stable_sort(existing, [](const LogLine &left, const LogLine &right) {
        return left.seq > right.seq;
    });
    if (capacity > 0 && existing.size() > capacity) {
        existing.erase(existing.begin() + static_cast<std::ptrdiff_t>(capacity), existing.end());
    }
    return existing;
}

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

// The strategy names installed plugins offer (`plugin_strategies`). They are
// accepted by `server.routing_policy` and by a route's `policy`.
inline std::vector<std::string> pluginStrategies(const Json &configRoot) {
    std::vector<std::string> out;
    const auto it =
        configRoot.is_object() ? configRoot.find("plugin_strategies") : configRoot.end();
    if (it == configRoot.end() || !it->is_array()) {
        return out;
    }
    for (const auto &item : *it) {
        if (item.is_string() && !item.get<std::string>().empty()) {
            out.push_back(item.get<std::string>());
        }
    }
    return out;
}

// The protocol names plugins contribute (`plugin:js-<id>`). A relay may be
// saved with one, so the protocol picker has to offer them.
inline std::vector<std::string> pluginProtocols(const Json &configRoot) {
    std::vector<std::string> out;
    const auto it =
        configRoot.is_object() ? configRoot.find("plugin_protocols") : configRoot.end();
    if (it == configRoot.end() || !it->is_array()) {
        return out;
    }
    for (const auto &item : *it) {
        if (item.is_string() && !item.get<std::string>().empty()) {
            out.push_back(item.get<std::string>());
        }
    }
    return out;
}

// The market's two kinds, plus `all`. `provider` entries can be added as a
// relay; `middleware` entries only as a plugin.
inline bool filterMarket(const MarketEntry &entry, std::string_view query, std::string_view kind) {
    if (kind != "all" && entry.kind != kind) {
        return false;
    }
    const std::string needle = lower(query);
    if (needle.empty()) {
        return true;
    }
    for (const std::string *field : {&entry.id, &entry.kind, &entry.version, &entry.source, &entry.url}) {
        if (lower(*field).find(needle) != std::string::npos) {
            return true;
        }
    }
    return false;
}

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
        item.name = detail::text(entry, "name");
        item.kind = detail::text(entry, "kind");
        item.version = detail::text(entry, "version");
        item.source = detail::text(entry, "source");
        item.url = detail::text(entry, "url");
        item.official = detail::flag(entry, "official", false);
        if (const auto summary = entry.find("summary");
            summary != entry.end() && summary->is_object()) {
            // Kept as strings, not a Label: the Label's views must outlive the
            // parse, and a std::string member is the copy that survives the
            // move into the returned vector.
            item.summary_en = detail::text(*summary, "en");
            item.summary_zh = detail::text(*summary, "zh");
        }
        if (item.id.empty()) {
            continue;
        }
        item.installed = std::ranges::any_of(
            installed, [&item](const Plugin &plugin) { return plugin.id == item.id; });
        out.push_back(std::move(item));
    }
    return out;
}

// The catalog's own copy, resolved at draw time so the Label points at strings
// the entry still owns. Falls back to the built-in description.
inline Label marketSummary(const MarketEntry &entry) {
    if (!entry.summary_en.empty() && !entry.summary_zh.empty()) {
        return {entry.summary_en.c_str(), entry.summary_zh.c_str()};
    }
    return marketDescription(entry.id);
}

inline std::string marketInstallRequest(std::string_view id) {
    return Json{{"id", id}}.dump();
}

inline std::string pluginRemoveRequest(std::string_view id) {
    return Json{{"id", id}}.dump();
}

// `POST /plugins/update` takes `{id}` and swaps the plugin's files for the
// catalog version, keeping its options, enabled flag and auto-update choice.
inline std::string pluginUpdateRequest(std::string_view id) {
    return Json{{"id", id}}.dump();
}

// `POST /plugins` also accepts `auto_update` (`""`, `"on"` or `"off"`), which
// the gateway stores in the plugin's `.gale-meta.json`.
inline std::string pluginAutoUpdateRequest(std::string_view id, std::string_view mode) {
    return Json{{"id", id}, {"auto_update", mode}}.dump();
}

// `POST /plugins/check-updates` takes `{apply_auto}` and answers
// `{checked, updated, errors, plugins}`.
inline std::string pluginCheckUpdatesRequest(bool apply_auto) {
    return Json{{"apply_auto", apply_auto}}.dump();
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
        key == "skip_open_circuits" || key == "log_bodies" || key == "persist_telemetry" ||
        key == "check_updates" || key == "china_mirror" || key == "api_key_clear") {
        field = value == "true";
        return out.dump(2);
    }
    // The administrator key is write-only. An empty value keeps the stored one;
    // only an explicit request sends `api_key_clear`.
    field = std::string{value};
    return out.dump(2);
}

enum class SettingsSection : std::size_t {
    Connection,
    Routing,
    Cache,
    Compaction,
    Telemetry,
    Configuration,
    Updates,
};

inline SettingsSection settingsSectionOfKey(std::string_view key) {
    if (key == "api_key" || key == "api_key_clear" || key == "host" || key == "port" ||
        key == "tls_cert_file" || key == "tls_key_file" || key == "reload_on_change") {
        return SettingsSection::Connection;
    }
    if (key == "routing_policy" || key == "max_attempts" || key == "request_deadline_sec" ||
        key == "session_affinity_sec" || key == "pass_through_unknown" ||
        key == "circuit_failure_threshold" || key == "circuit_cooldown_sec" ||
        key == "skip_open_circuits") {
        return SettingsSection::Routing;
    }
    if (key == "response_cache_ttl_sec" || key == "response_cache_max_entries") {
        return SettingsSection::Cache;
    }
    if (key == "compact_after_turns" || key == "compaction_model" ||
        key == "compaction_keep_recent" || key == "compaction_timeout_sec") {
        return SettingsSection::Compaction;
    }
    if (key == "log_capacity" || key == "log_bodies" || key == "log_body_limit" ||
        key == "persist_telemetry" || key == "traffic_bucket_sec" ||
        key == "traffic_bucket_count" || key == "otlp_endpoint") {
        return SettingsSection::Telemetry;
    }
    if (key == "check_updates" || key == "china_mirror" || key == "update_channel" ||
        key == "update_source" || key == "update_mirror") {
        return SettingsSection::Updates;
    }
    return SettingsSection::Configuration;
}

inline Label settingsSectionLabel(SettingsSection section) {
    switch (section) {
        case SettingsSection::Connection:
            return {"Connection & Access", "连接与访问"};
        case SettingsSection::Routing:
            return {"Routing & Resilience", "路由与容错"};
        case SettingsSection::Cache:
            return {"Response Cache", "响应缓存"};
        case SettingsSection::Compaction:
            return {"Compaction", "上下文压缩"};
        case SettingsSection::Telemetry:
            return {"Logs & Telemetry", "日志与遥测"};
        case SettingsSection::Updates:
            return {"Updates", "软件更新"};
        case SettingsSection::Configuration:
        default:
            return {"Configuration File", "配置文件"};
    }
}

// The validation banner is a jump list: a path naming `server.port` opens the
// Connection section, while a problem under `providers` opens the JSON file.
inline SettingsSection settingsSectionForIssue(std::string_view path) {
    if (path.starts_with("providers") || path.starts_with("routes") ||
        path.starts_with("plugin")) {
        return SettingsSection::Configuration;
    }
    const std::size_t dot = path.find('.');
    if (dot == std::string_view::npos) {
        return SettingsSection::Configuration;
    }
    return settingsSectionOfKey(path.substr(dot + 1));
}

inline std::string generateAdminKey() {
    std::random_device device;
    std::mt19937_64 generator((std::uint64_t{device()} << 32) ^ device());
    std::uniform_int_distribution<int> digit(0, 9);
    std::string out{"lr_"};
    for (int i = 0; i < 32; ++i) {
        out.push_back(static_cast<char>('0' + digit(generator)));
    }
    return out;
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

// The model ids a probe discovered, in the order the relay listed them. The
// discovery panel merges these into the draft; nothing here writes.
inline std::vector<std::string> probeModels(std::string_view body) {
    std::vector<std::string> out;
    const Json root = Json::parse(body, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        return out;
    }
    const auto models = root.find("models");
    if (models == root.end() || !models->is_array()) {
        return out;
    }
    for (const auto &model : *models) {
        if (model.is_string() && !model.get<std::string>().empty()) {
            out.push_back(model.get<std::string>());
        }
    }
    return out;
}

// A probe can also test a draft that is not in the config yet: `/probe` accepts
// the flat provider object directly in place of `{"provider": "<id>"}`, so an
// unsaved relay can be checked before it is added.
inline std::string inlineProbeRequest(const Json &providerEntry) {
    if (providerEntry.is_object()) {
        return providerEntry.dump();
    }
    return Json::object().dump();
}

inline std::string formatProbe(int status, std::string_view body) {
    if (status != 200) {
        const Json root = Json::parse(body, nullptr, false);
        if (!root.is_discarded() && root.is_object()) {
            std::string detail_msg;
            if (const auto issues = root.find("issues");
                issues != root.end() && issues->is_array() && !issues->empty()) {
                for (const auto &issue : *issues) {
                    if (detail::text(issue, "level") == "error") {
                        detail_msg = detail::text(issue, "message");
                        if (!detail_msg.empty()) break;
                    }
                }
                if (detail_msg.empty()) {
                    detail_msg = detail::text(issues->front(), "message");
                }
            }
            if (detail_msg.empty()) {
                if (const auto err = root.find("error"); err != root.end() && err->is_object()) {
                    detail_msg = detail::text(*err, "message");
                }
            }
            if (detail_msg.empty()) {
                detail_msg = detail::text(root, "message");
            }
            if (!detail_msg.empty()) {
                return std::format("HTTP {} · {}", status, detail_msg);
            }
        }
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
    // `model, price_in, price_out` per line. A text area is the only repeating
    // control this toolkit offers, so the per-model price table is edited as
    // text and parsed on save.
    std::string model_prices;
    std::string embeddings_path;
    std::string aws_access_key;
    std::string aws_secret_key;
    std::string aws_session_token;
    bool clear_aws = false;
    bool strip_responses_state = false;
    std::string timeout_sec = "120";
    std::string connect_timeout_sec = "15";
    std::string max_concurrent = "0";
    std::string requests_per_minute = "0";
    std::string price_in = "0";
    std::string price_out = "0";
    bool supports_stream = true;
};

namespace detail {

// Rows of the per-model price editor and the plugin key/value editor are edited
// in place, so each one needs an identity that survives a delete in the middle.
// A stable id (never the vector index) is what lets a row keep its own widget
// state instead of inheriting the deleted row's.
inline std::string nextRowId() {
    static std::atomic<std::uint64_t> counter{0};
    return std::format("row-{}", counter.fetch_add(1, std::memory_order_relaxed));
}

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

// The per-model price table as rows, and back again. A row is
// `model, in, out`; a half-typed row is kept as written rather than dropped,
// because the editor commits on every keystroke and losing one would look like
// a rejected edit. `parseModelPrices` is what refuses an incomplete row on save.
struct ModelPriceRow {
    std::string id;
    std::array<std::string, 3> fields{};

    bool operator==(const ModelPriceRow &) const = default;
};

inline std::vector<ModelPriceRow> modelPriceRows(std::string_view text) {
    std::vector<ModelPriceRow> out;
    for (const auto &line : lines(text)) {
        ModelPriceRow row{.id = nextRowId()};
        std::size_t slot = 0;
        for (const auto part : std::views::split(line, ',')) {
            if (slot >= row.fields.size()) {
                break;
            }
            std::string item{part.begin(), part.end()};
            const auto first = item.find_first_not_of(" \t");
            const auto last = item.find_last_not_of(" \t");
            row.fields[slot++] = first == std::string::npos
                                     ? std::string{}
                                     : item.substr(first, last - first + 1);
        }
        out.push_back(std::move(row));
    }
    return out;
}

// A row with no model is dropped: an empty row is what "+ Add model price"
// creates, and it must not turn into a config entry named "".
inline std::string joinModelPriceRows(const std::vector<ModelPriceRow> &rows) {
    std::string out;
    for (const auto &entry : rows) {
        const auto &row = entry.fields;
        if (row[0].empty()) {
            continue;
        }
        if (!out.empty()) {
            out.push_back('\n');
        }
        out += std::format("{}, {}, {}", row[0], row[1].empty() ? "0" : row[1],
                           row[2].empty() ? "0" : row[2]);
    }
    return out;
}

// `model, price_in, price_out` per line into the `model_prices` object. A line
// with the wrong number of parts is an error rather than a skipped row: a
// silently ignored price is a bill nobody expected.
inline bool parseModelPrices(std::string_view text, Json &out, std::string &error) {
    out = Json::object();
    for (const auto &line : lines(text)) {
        std::vector<std::string> parts;
        for (const auto part : std::views::split(line, ',')) {
            std::string item{part.begin(), part.end()};
            const auto first = item.find_first_not_of(" \t");
            const auto last = item.find_last_not_of(" \t");
            parts.push_back(first == std::string::npos ? std::string{}
                                                      : item.substr(first, last - first + 1));
        }
        if (parts.size() != 3 || parts[0].empty()) {
            error = std::format("{} · {}",
                                tr({"Expected `model, price in, price out`",
                                    "应写成 `模型, 输入价, 输出价`"}),
                                line);
            return false;
        }
        double price_in = 0.0;
        double price_out = 0.0;
        if (!amount(parts[1], price_in) || !amount(parts[2], price_out)) {
            error = std::format("{} · {}", tr({"Not a price", "不是价格"}), line);
            return false;
        }
        Json entry = Json::object();
        if (price_in > 0.0) {
            entry["price_in_per_million"] = price_in;
        }
        if (price_out > 0.0) {
            entry["price_out_per_million"] = price_out;
        }
        out[parts[0]] = std::move(entry);
    }
    return true;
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
    assign("embeddings_path", edit.embeddings_path);
    assign("api_version", edit.api_version);
    assign("region", edit.region);
    assign("project", edit.project);
    assign("credentials_file", edit.credentials_file);
    assign("note", edit.note);
    if (edit.strip_responses_state) {
        entry["strip_responses_state"] = true;
    } else {
        entry.erase("strip_responses_state");
    }
    Json prices = Json::object();
    if (!parseModelPrices(edit.model_prices, prices, error)) {
        return false;
    }
    if (prices.empty()) {
        entry.erase("model_prices");
    } else {
        entry["model_prices"] = std::move(prices);
    }
    // The AWS triple is write-only like `api_key`: empty keeps the stored value,
    // and `clear_aws` is the explicit way to drop all three at once.
    for (const auto *field : {"aws_access_key", "aws_secret_key", "aws_session_token"}) {
        if (edit.clear_aws) {
            entry[std::string{field} + "_clear"] = true;
        }
    }
    if (!edit.aws_access_key.empty()) {
        entry["aws_access_key"] = edit.aws_access_key;
    }
    if (!edit.aws_secret_key.empty()) {
        entry["aws_secret_key"] = edit.aws_secret_key;
    }
    if (!edit.aws_session_token.empty()) {
        entry["aws_session_token"] = edit.aws_session_token;
    }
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

// `models` and `groups` are edited as one id per line, so the text control's
// value and the stored array need a pair of converters. Trimming and dropping
// blank lines is what makes a trailing newline harmless.
inline std::vector<std::string> parseStringList(std::string_view text) {
    return detail::lines(text);
}

inline std::string joinStringList(const std::vector<std::string> &items) {
    std::string out;
    for (const auto &item : items) {
        if (!out.empty()) {
            out.push_back('\n');
        }
        out += item;
    }
    return out;
}

// Index of the provider whose `id` matches, or npos. Editing by id rather than by
// array position means a malformed (non-object) entry in `providers[]` can never
// make an edit land on the wrong relay.
inline std::size_t providerIndexById(std::string_view json, std::string_view id) {
    constexpr auto kNone = std::numeric_limits<std::size_t>::max();
    if (id.empty()) {
        return kNone;
    }
    const Json root = Json::parse(json, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        return kNone;
    }
    const Json &target = root.contains("config") && root["config"].is_object() ? root["config"] : root;
    const auto providers = target.find("providers");
    if (providers == target.end() || !providers->is_array()) {
        return kNone;
    }
    for (std::size_t i = 0; i < providers->size(); ++i) {
        if ((*providers)[i].is_object() && detail::text((*providers)[i], "id") == id) {
            return i;
        }
    }
    return kNone;
}

// Replaces one provider's editable fields in the redacted document. The `id`
// stays as it was: it is the key the server matches a stored secret against, so
// renaming the id would orphan the key. Every field the editor does not own is
// left untouched.
inline std::string editProvider(std::string_view json, std::string_view id,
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
    const std::size_t index = providerIndexById(json, id);
    if (providers == target.end() || !providers->is_array() ||
        index >= providers->size()) {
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

// One relay's raw entry, for the editor that wants the untouched object rather
// than the parsed struct. Empty when the index is past the end or the entry is
// not an object.
inline Json providerEntryAt(std::string_view json, std::size_t index) {
    const Json root = Json::parse(json, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        return Json::object();
    }
    const Json &target = root.contains("config") && root["config"].is_object() ? root["config"] : root;
    const auto providers = target.find("providers");
    if (providers == target.end() || !providers->is_array() || index >= providers->size() ||
        !(*providers)[index].is_object()) {
        return Json::object();
    }
    return (*providers)[index];
}

// The protocols the dropdown offers: the built-in eight, then whatever the
// installed plugins declare. A plugin protocol is `plugin:<id>`, which is what
// the server stores, so the choice is used verbatim.
inline std::vector<std::string> providerProtocolChoices(const Json &configRoot) {
    std::vector<std::string> out{"openai",    "anthropic", "gemini", "openai_responses",
                                 "azure",     "vertex",    "bedrock", "ollama"};
    for (const auto &protocol : pluginProtocols(configRoot)) {
        if (std::ranges::find(out, protocol) == out.end()) {
            out.push_back(protocol);
        }
    }
    return out;
}

// A free id derived from `base`, for the duplicate action. Two relays sharing an
// id make every route that names it ambiguous, so the copy is renamed on the
// way in rather than refused after a save.
inline std::string uniqueProviderId(const std::vector<Provider> &providers, std::string_view base) {
    const auto taken = [&providers](const std::string &id) {
        return std::ranges::any_of(providers, [&id](const Provider &p) { return p.id == id; });
    };
    for (int suffix = 2;; ++suffix) {
        const std::string candidate = std::format("{}-{}", base, suffix);
        if (!taken(candidate)) {
            return candidate;
        }
    }
}

// One relay's `enabled` flag, flipped in place. The card's switch saves at once,
// so this writes the smallest possible change: every other field of every other
// relay is re-sent exactly as the gateway sent it.
inline std::string setProviderEnabled(std::string_view json, std::string_view id, bool enabled,
                                     std::string &error) {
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
        error = tr({"No relays to change", "没有可修改的中转站"});
        return std::string{json};
    }
    for (auto &entry : *providers) {
        if (detail::text(entry, "id") == id) {
            entry["enabled"] = enabled;
            return out.dump(2);
        }
    }
    error = tr({"No such provider", "没有这个中转站"});
    return std::string{json};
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

// The mapping dialog's search box. A proposal matches when its own route name
// or any of its targets mentions the query: "which relay carries claude" is
// asked with the relay's name as often as with the model's.
inline bool mappingMatches(const MappingProposal &proposal, std::string_view query) {
    if (query.empty()) {
        return true;
    }
    const std::string needle = lower(query);
    if (lower(proposal.model).find(needle) != std::string::npos) {
        return true;
    }
    return std::ranges::any_of(proposal.targets, [&](const MappingTarget &target) {
        return lower(target.provider).find(needle) != std::string::npos ||
               lower(target.model).find(needle) != std::string::npos;
    });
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
    draft.embeddings_path = provider.embeddings_path;
    draft.strip_responses_state = provider.strip_responses_state;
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
    for (const auto &price : provider.model_prices) {
        draft.model_prices += (draft.model_prices.empty() ? "" : "\n") +
                              std::format("{}, {:.6g}, {:.6g}", price.model, price.price_in,
                                          price.price_out);
    }
    return draft;
}

// The provider object a draft describes, for probing a relay that has not been
// saved. It goes through the same writer the save path uses, so a probe cannot
// test a field a save would not send.
inline Json providerEntryFromDraft(const ProviderDraft &draft, bool creating, const Json &existing,
                                   std::string &error) {
    Json entry = existing.is_object() ? existing : Json::object();
    if (!detail::applyProviderEdit(entry, draft, creating, error)) {
        return Json{};
    }
    return entry;
}

// ── route editing ───────────────────────────────────────────────────────────
//
// A route names what a client asks for and lists the relays that can answer it,
// in the order they are tried. The editor writes the whole list at once: a
// route with no targets is rejected by the server, so it can never be saved in
// a half-built state.

// Whether adding `targets` to the route named `model` would make the chain loop
// back on itself. A forward target names another route, and the server follows
// those, so a cycle is not a cosmetic problem: it is a request that never
// leaves the gateway. `routes` is the config as it stands, `model` the route
// being written, so a target that forwards to itself is caught too.
inline bool createsRouteCycle(const std::vector<Route> &routes, std::string_view model,
                              const std::vector<RouteTarget> &targets) {
    // A malformed config could describe a cycle longer than the route list; the
    // budget keeps the walk finite whatever it is handed.
    const std::size_t budget = routes.size() + targets.size() + 8;
    std::vector<std::string> visited;
    std::vector<std::string> pending;
    for (const auto &target : targets) {
        if (!target.route.empty()) {
            pending.push_back(target.route);
        }
    }
    while (!pending.empty()) {
        if (visited.size() >= budget) {
            return true;
        }
        const std::string current = std::move(pending.back());
        pending.pop_back();
        if (current == model) {
            return true;
        }
        if (std::ranges::find(visited, current) != visited.end()) {
            continue;
        }
        visited.push_back(current);
        for (const auto &route : routes) {
            if (route.model != current) {
                continue;
            }
            for (const auto &target : route.targets) {
                if (!target.route.empty()) {
                    pending.push_back(target.route);
                }
            }
        }
    }
    return false;
}

struct RouteDraft {
    std::string model;
    std::string policy;
    bool enabled = true;
    // The chain, in the order it is tried. Structured rather than a text blob:
    // the previous editor asked the operator to type `relay · model` with a
    // Unicode middle dot, which is a character no keyboard has.
    std::vector<RouteTarget> targets;
};

namespace detail {

inline Json targetsJson(const std::vector<RouteTarget> &targets) {
    Json array = Json::array();
    for (const auto &target : targets) {
        Json one = Json::object();
        if (!target.provider.empty()) {
            one["provider"] = target.provider;
        }
        if (!target.group.empty()) {
            one["group"] = target.group;
        }
        if (!target.route.empty()) {
            one["route"] = target.route;
        }
        if (!target.model.empty()) {
            one["model"] = target.model;
        }
        if (!target.policy.empty()) {
            one["policy"] = target.policy;
        }
        array.push_back(std::move(one));
    }
    return array;
}

// Rejects what the server would reject anyway, before the write, so the
// operator reads one message instead of a 422 with a path in it. `config` is
// the inner config object, because a group hop and a forward hop are only
// checkable against the relays and routes it declares.
inline bool applyRouteDraft(Json &entry, const RouteDraft &draft, const Json &config,
                            std::string &error) {
    if (draft.model.empty()) {
        error = tr({"A route needs a model name", "路由需要一个模型名"});
        return false;
    }
    if (draft.targets.empty()) {
        error = tr({"A route needs at least one target", "路由至少需要一个目标"});
        return false;
    }
    const std::vector<Provider> providers = readProviders(config);
    const std::vector<Route> routes = readRoutes(config);
    for (const auto &target : draft.targets) {
        const int kinds = (!target.provider.empty() ? 1 : 0) + (!target.group.empty() ? 1 : 0) +
                          (!target.route.empty() ? 1 : 0);
        if (kinds != 1) {
            error = tr({"Each target names exactly one relay, group, or route",
                        "每个目标只能指定中转站、分组或路由其中之一"});
            return false;
        }
        if (!target.provider.empty() &&
            std::ranges::none_of(providers, [&](const Provider &provider) {
                return provider.id == target.provider;
            })) {
            error = std::format("{} · {}", tr({"No such relay", "没有这个中转站"}),
                                target.provider);
            return false;
        }
        if (!target.group.empty() &&
            std::ranges::none_of(providers, [&](const Provider &provider) {
                return std::ranges::find(provider.groups, target.group) != provider.groups.end();
            })) {
            error = std::format("{} · {}", tr({"No relay is in that group", "没有中转站属于该分组"}),
                                target.group);
            return false;
        }
        if (!target.route.empty() &&
            std::ranges::none_of(routes, [&](const Route &route) {
                return route.model == target.route;
            })) {
            error = std::format("{} · {}", tr({"No such route", "没有这条路由"}), target.route);
            return false;
        }
    }
    if (createsRouteCycle(routes, draft.model, draft.targets)) {
        error = tr({"That chain loops back on itself", "目标链会绕回自身"});
        return false;
    }
    entry["model"] = draft.model;
    entry["enabled"] = draft.enabled;
    entry["targets"] = targetsJson(draft.targets);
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
    const Json config = target;
    if (!detail::applyRouteDraft((*routes)[index], draft, config, error)) {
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
    const Json config = target;
    Json entry = Json::object();
    if (!detail::applyRouteDraft(entry, draft, config, error)) {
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
    draft.targets = route.targets;
    return draft;
}

// What a target points at, in the form the editor stores it: one of the three
// kinds plus a name. `kind` is `provider`, `group`, or `route`; an empty kind
// means the row is still blank.
inline std::string targetKind(const RouteTarget &target) {
    if (!target.provider.empty()) {
        return "provider";
    }
    if (!target.group.empty()) {
        return "group";
    }
    if (!target.route.empty()) {
        return "route";
    }
    return {};
}

inline std::string targetName(const RouteTarget &target) {
    if (!target.provider.empty()) {
        return target.provider;
    }
    if (!target.group.empty()) {
        return target.group;
    }
    return target.route;
}

// Writes `name` into the field `kind` selects, clearing the other two. The
// server refuses a target that names more than one, so the three fields are
// never written independently.
inline void setTargetName(RouteTarget &target, std::string_view kind, std::string name) {
    target.provider.clear();
    target.group.clear();
    target.route.clear();
    if (kind == "provider") {
        target.provider = std::move(name);
    } else if (kind == "group") {
        target.group = std::move(name);
    } else if (kind == "route") {
        target.route = std::move(name);
    }
}

// Switches a route hop's target kind and seeds it with the first available
// candidate of that kind so the hop does not lose its kind when its previous
// name is cleared.
inline void switchTargetKind(RouteTarget &target, std::string_view wanted,
                             const std::vector<std::string> &providers,
                             const std::vector<std::string> &groups,
                             const std::vector<std::string> &routes) {
    std::string fallback;
    if (wanted == "group" && !groups.empty()) {
        fallback = groups.front();
    } else if (wanted == "route" && !routes.empty()) {
        fallback = routes.front();
    } else if (wanted == "provider" && !providers.empty()) {
        fallback = providers.front();
    }
    setTargetName(target, wanted, std::move(fallback));
    target.model.clear();
}

// What is wrong with one hop, in the words the operator needs. Empty when the
// hop will serve. The server reports the same problems as `validation.issues`
// with a `routes[i].targets[j]` path; a route card is read without scrolling to
// a banner, so the reason is attached to the hop it belongs to.
inline std::string targetProblem(const RouteTarget &target, const std::vector<Provider> &providers,
                                 const std::vector<Route> &routes) {
    if (!target.provider.empty()) {
        const auto found = std::ranges::find(providers, target.provider, &Provider::id);
        if (found == providers.end()) {
            return std::format("{}{}", tr({"no relay ", "没有中转站 "}), target.provider);
        }
        if (!found->enabled) {
            return std::format("{}{}{}", tr({"relay ", "中转站 "}), target.provider,
                               tr({" is disabled, so this hop is skipped",
                                   " 已停用，这一跳会被跳过"}));
        }
        return {};
    }
    if (!target.group.empty()) {
        std::size_t members = 0;
        std::size_t enabled = 0;
        for (const auto &provider : providers) {
            if (std::ranges::find(provider.groups, target.group) == provider.groups.end()) {
                continue;
            }
            ++members;
            enabled += provider.enabled ? 1 : 0;
        }
        if (members == 0) {
            return std::format("{}@{}", tr({"no relay in ", "没有中转站属于 "}), target.group);
        }
        if (enabled == 0) {
            return std::format("{}@{}{}", tr({"every relay in ", ""}), target.group,
                               tr({" is disabled, so this hop is skipped",
                                   " 都已停用，这一跳会被跳过"}));
        }
        return {};
    }
    if (!target.route.empty()) {
        const auto found = std::ranges::find(routes, target.route, &Route::model);
        if (found == routes.end()) {
            return std::format("{}{}", tr({"no route ", "没有路由 "}), target.route);
        }
        if (!found->enabled) {
            return std::format("{}{}{}", tr({"route ", "路由 "}), target.route,
                               tr({" is disabled, so this hop is skipped",
                                   " 已停用，这一跳会被跳过"}));
        }
        return {};
    }
    return tr({"this hop names nothing", "这一跳没有指定目标"});
}

// How many enabled relays a group hop actually offers, for the `N members`
// caption. Zero for a hop that is not a group.
inline std::size_t enabledGroupMembers(const RouteTarget &target,
                                       const std::vector<Provider> &providers) {
    if (target.group.empty()) {
        return 0;
    }
    return static_cast<std::size_t>(std::ranges::count_if(providers, [&](const Provider &provider) {
        return provider.enabled &&
               std::ranges::find(provider.groups, target.group) != provider.groups.end();
    }));
}

// The models a hop can actually answer with, for the quick-pick chips under the
// upstream-model box: the relay's own list, or every model the enabled members
// of a group advertise. A forward hop offers nothing because its models belong
// to the route it names.
inline std::vector<std::string> targetModels(const RouteTarget &target,
                                             const std::vector<Provider> &providers) {
    std::vector<std::string> out;
    for (const auto &provider : providers) {
        if (!target.provider.empty() && provider.id != target.provider) {
            continue;
        }
        if (!target.group.empty() &&
            std::ranges::find(provider.groups, target.group) == provider.groups.end()) {
            continue;
        }
        if (target.provider.empty() && target.group.empty()) {
            return out;
        }
        for (const auto &model : provider.models) {
            if (!model.empty() && std::ranges::find(out, model) == out.end()) {
                out.push_back(model);
            }
        }
    }
    std::ranges::sort(out);
    return out;
}

// ── routes: the chain, read and written ─────────────────────────────────────

// The policies a route or a hop may override with: the server's four, then
// whatever the installed plugins contribute. The empty string comes first and
// means "inherit", which is what an absent `policy` key already says.
inline std::vector<std::string> routePolicyChoices(const Json &configRoot) {
    std::vector<std::string> out{"", "priority", "fastest", "cheapest", "round_robin"};
    for (const auto &strategy : pluginStrategies(configRoot)) {
        if (std::ranges::find(out, strategy) == out.end()) {
            out.push_back(strategy);
        }
    }
    return out;
}

// `server.routing_policy`, with the server's own default when the key is absent.
inline std::string routingPolicyOf(const Json &configRoot) {
    const Json &doc = configRoot.contains("config") && configRoot["config"].is_object()
                          ? configRoot["config"]
                          : configRoot;
    const auto server = doc.find("server");
    if (server == doc.end() || !server->is_object()) {
        return std::string{"priority"};
    }
    const std::string policy = detail::text(*server, "routing_policy");
    return policy.empty() ? std::string{"priority"} : policy;
}

// Flips one route's `enabled`. A separate write from `editRoute` because the
// card's switch must not re-send the chain: a save that rewrote the targets
// from a stale view would silently undo an edit made in another window.
inline std::string setRouteEnabled(std::string_view json, std::string_view model, bool enabled,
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
    if (routes == target.end() || !routes->is_array()) {
        error = tr({"No routes to change", "没有可修改的路由"});
        return std::string{json};
    }
    for (auto &entry : *routes) {
        if (detail::text(entry, "model") == model) {
            entry["enabled"] = enabled;
            return out.dump(2);
        }
    }
    error = tr({"No such route", "没有这条路由"});
    return std::string{json};
}

// The routes page's search box and status chips. Matches a hop's name and its
// upstream model too: an operator hunting for "the route that still points at
// the retired relay" types the relay, not the route name.
inline bool filterRoutes(const Route &route, std::string_view query, std::string_view status) {
    if (status == "enabled" && !route.enabled) {
        return false;
    }
    if (status == "disabled" && route.enabled) {
        return false;
    }
    const std::string needle = lower(query);
    if (needle.empty()) {
        return true;
    }
    if (lower(route.model).find(needle) != std::string::npos ||
        lower(route.policy).find(needle) != std::string::npos) {
        return true;
    }
    for (const auto &target : route.targets) {
        if (lower(targetName(target)).find(needle) != std::string::npos ||
            lower(target.model).find(needle) != std::string::npos) {
            return true;
        }
    }
    return false;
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

// A `string-map` value is edited as `key=value` lines and a `string-list` as one
// value per line, because that is all a text area can carry. A line without `=`
// in a map keeps its text as the key with an empty value rather than being
// dropped, so a typo stays visible in the field.
inline Json pluginFieldValue(const PluginField &field, std::string_view text) {
    if (field.kind == "boolean") {
        return text == "true";
    }
    if (field.kind == "number") {
        double parsed = 0.0;
        const auto [end, failure] =
            std::from_chars(text.data(), text.data() + text.size(), parsed);
        // A non-numeric entry stays a string here and is refused by
        // `validatePluginOptions`, so the operator sees the value they typed.
        return failure == std::errc{} && end == text.data() + text.size()
                   ? Json{parsed}
                   : Json{std::string{text}};
    }
    if (field.kind == "string-map") {
        Json out = Json::object();
        for (const auto &line : detail::lines(text)) {
            const auto equals = line.find('=');
            if (equals == std::string::npos) {
                out[line] = std::string{};
                continue;
            }
            out[detail::trim(std::string_view{line}.substr(0, equals))] =
                detail::trim(std::string_view{line}.substr(equals + 1));
        }
        return out;
    }
    if (field.kind == "string-list") {
        Json out = Json::array();
        for (const auto &line : detail::lines(text)) {
            out.push_back(line);
        }
        return out;
    }
    return std::string{text};
}

// A flat model-map options object is what the plugin stores until somebody
// edits it with a structured form. Normalising it keeps one rule shape for the
// form and the preview without rewriting the gateway's own options.
inline std::string normalizeModelMapOptions(std::string_view options) {
    const Json root = Json::parse(options, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        return "{}";
    }
    if (root.contains("mapping") && root["mapping"].is_object()) {
        return root.dump(2);
    }
    Json mapping = Json::object();
    Json out = Json::object();
    for (auto it = root.begin(); it != root.end(); ++it) {
        if (it.value().is_string()) {
            mapping[it.key()] = it.value();
        } else {
            out[it.key()] = it.value();
        }
    }
    out["mapping"] = std::move(mapping);
    return out.dump(2);
}

// The plain-text values a declared form starts from. Maps are `key=value`
// lines, lists one value per line, and model-map's flat rules are shown as a
// nested `mapping` so the same form edits both shapes.
inline std::vector<std::string> pluginFormValues(const std::vector<PluginField> &fields,
                                                 std::string_view options) {
    const Json root = Json::parse(options, nullptr, false);
    std::vector<std::string> out;
    out.reserve(fields.size());
    for (const auto &field : fields) {
        std::string value;
        const auto it = root.is_object() ? root.find(field.key) : root.end();
        if (it != root.end()) {
            if (it->is_string()) value = it->get<std::string>();
            else if (it->is_boolean()) value = it->get<bool>() ? "true" : "false";
            else if (it->is_number()) value = it->dump();
            else value = it->dump(2);
        }
        if (field.kind == "string-map") {
            value.clear();
            const Json *source = it != root.end() && it->is_object() ? &*it : nullptr;
            if (source == nullptr && field.key == "mapping" && root.is_object()) {
                for (auto entry = root.begin(); entry != root.end(); ++entry) {
                    if (entry.key() == "keep_upstream_name" || !entry.value().is_string()) {
                        continue;
                    }
                    if (!value.empty()) value += "\n";
                    value += entry.key() + "=" + entry.value().get<std::string>();
                }
            } else if (source != nullptr) {
                for (auto entry = source->begin(); entry != source->end(); ++entry) {
                    if (!value.empty()) value += "\n";
                    value += entry.key() + "=" +
                             (entry.value().is_string() ? entry.value().get<std::string>()
                                                        : entry.value().dump());
                }
            }
        }
        if (field.kind == "string-list" && it != root.end() && it->is_array()) {
            value.clear();
            for (const auto &item : *it) {
                if (!value.empty()) value += "\n";
                value += item.is_string() ? item.get<std::string>() : item.dump();
            }
        }
        out.push_back(std::move(value));
    }
    return out;
}

struct PluginMapRowData {
    std::string id;
    std::pair<std::string, std::string> fields;

    bool operator==(const PluginMapRowData &) const = default;
};

inline std::vector<PluginMapRowData> pluginMapRows(std::string_view text) {
    std::vector<PluginMapRowData> rows;
    for (const std::string &line : detail::lines(text)) {
        const auto equals = line.find('=');
        if (equals == std::string::npos) {
            rows.push_back({detail::nextRowId(), {line, std::string{}}});
        } else {
            rows.push_back({detail::nextRowId(),
                            {detail::trim(std::string_view{line}.substr(0, equals)),
                             detail::trim(std::string_view{line}.substr(equals + 1))}});
        }
    }
    return rows;
}

inline std::string joinPluginMapRows(const std::vector<PluginMapRowData> &rows) {
    std::string out;
    for (const auto &row : rows) {
        if (!out.empty()) out += "\n";
        out += row.fields.first + "=" + row.fields.second;
    }
    return out;
}

// The options object a form submits: every declared field from its form value,
// then every key the form does not declare carried over from `previous`. Without
// the carry-over, opening a plugin's form and saving would erase the settings the
// plugin wrote itself.
inline std::string buildPluginOptionsFromForm(const std::vector<PluginField> &fields,
                                              const Json &previous) {
    Json out = previous.is_object() ? previous : Json::object();
    for (const auto &field : fields) {
        if (field.key.empty()) {
            continue;
        }
        out[field.key] = pluginFieldValue(field, field.value);
    }
    return out.dump(2);
}

// Pretty-prints the options a form produced, refusing a `number` field whose text
// was not a number. The gateway would accept the string and then behave
// unpredictably, so the field is named here instead.
inline std::string validatePluginOptions(const std::vector<PluginField> &fields,
                                        const Json &options, std::string &error) {
    error.clear();
    if (!options.is_object()) {
        error = tr({"Options must be a JSON object", "选项必须是 JSON 对象"});
        return {};
    }
    for (const auto &field : fields) {
        if (field.kind != "number") {
            continue;
        }
        const auto it = options.find(field.key);
        if (it == options.end() || !it->is_string()) {
            continue;
        }
        error = std::format("{} · {}", tr({"Not a number", "不是数字"}),
                            field.label.empty() ? field.key : field.label);
        return {};
    }
    return options.dump(2);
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

// Token counts read as `1.2k` / `3.4M`. A trailing `.0` is dropped because a
// round number is not more precise for being written as one.
inline std::string humanTokens(std::uint64_t value) {
    const auto scaled = [](double amount, std::string_view suffix) {
        std::string text = std::format("{:.1f}", amount);
        if (text.ends_with(".0")) {
            text.erase(text.size() - 2);
        }
        return text + std::string{suffix};
    };
    if (value < 1000) {
        return std::to_string(value);
    }
    if (value < 1000000) {
        return scaled(static_cast<double>(value) / 1000.0, "k");
    }
    if (value < 1000000000) {
        return scaled(static_cast<double>(value) / 1000000.0, "M");
    }
    return scaled(static_cast<double>(value) / 1000000000.0, "G");
}

// The exact count with thousands separators, for the dialog behind a rounded
// tile. Copyable as-is, which `humanTokens` deliberately is not.
inline std::string exactTokenString(std::uint64_t value) {
    const std::string digits = std::to_string(value);
    std::string out;
    out.reserve(digits.size() + digits.size() / 3);
    for (std::size_t i = 0; i < digits.size(); ++i) {
        if (i > 0 && (digits.size() - i) % 3 == 0) {
            out.push_back(',');
        }
        out.push_back(digits[i]);
    }
    return out;
}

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

// A wall-clock label for one bucket. The chart itself only needs offsets, but
// the bucket detail names the moment a spike happened.
inline std::string clockLabel(double unix_seconds) {
    if (unix_seconds <= 0.0) {
        return "—";
    }
    const std::time_t when = static_cast<std::time_t>(unix_seconds);
    std::tm parts{};
#if defined(_WIN32)
    localtime_s(&parts, &when);
#else
    localtime_r(&when, &parts);
#endif
    return std::format("{:02}:{:02}", parts.tm_hour, parts.tm_min);
}

// The one-line answer for a selected interval: when it was, how much traffic it
// carried, and what that cost. Kept pure so the chart's selection is testable
// without a window.
inline std::string bucketDetail(const TrafficBucket &bucket) {
    return std::format("{} · {} {} · {} {} · {} {} · {} · {}", clockLabel(bucket.hour_unix),
                       humanCount(bucket.requests), tr({"requests", "请求"}),
                       humanCount(bucket.successes), tr({"ok", "成功"}),
                       humanCount(bucket.failures), tr({"failed", "失败"}),
                       humanBytes(bucket.bytes_out), usd(bucket.cost_usd));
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

// `mcpp run` / xlings subos prepends `${subosdir}/share` to `XDG_DATA_DIRS`.
// When `XDG_DATA_DIRS` was unset beforehand, GLib sees a non-empty list
// without `/usr/local/share:/usr/share`, stops using its built-in fallback,
// finds zero compiled GSettings schemas, and aborts `RunApplication()`.
// Preserve every caller-supplied entry and append existing standard data dirs
// that provide `glib-2.0/schemas/gschemas.compiled`.
inline std::optional<std::string> resolveLinuxSchemaDataDirs(
    const char *current_schema_dir,
    const char *current_data_dirs,
    const std::vector<std::string> &fallback_data_dirs = {"/usr/local/share", "/usr/share"}) {
#if defined(_WIN32)
    (void)current_schema_dir;
    (void)current_data_dirs;
    (void)fallback_data_dirs;
    return std::nullopt;
#else
    if (current_schema_dir != nullptr && *current_schema_dir != '\0') {
        return std::nullopt;
    }
    if (current_data_dirs == nullptr || *current_data_dirs == '\0') {
        return std::nullopt;
    }

    auto has_compiled_schema = [](const std::filesystem::path &data_dir) {
        std::error_code ec;
        return std::filesystem::is_regular_file(
            data_dir / "glib-2.0" / "schemas" / "gschemas.compiled", ec);
    };

    std::vector<std::string> entries;
    bool already_has_schemas = false;
    std::string_view remaining(current_data_dirs);
    while (!remaining.empty()) {
        const std::size_t colon = remaining.find(':');
        const std::string_view part = colon == std::string_view::npos
                                          ? remaining
                                          : remaining.substr(0, colon);
        if (!part.empty()) {
            entries.emplace_back(part);
            if (has_compiled_schema(std::filesystem::path(part))) {
                already_has_schemas = true;
            }
        }
        if (colon == std::string_view::npos) break;
        remaining.remove_prefix(colon + 1);
    }
    if (already_has_schemas) {
        return std::nullopt;
    }

    bool added = false;
    for (const std::string &candidate : fallback_data_dirs) {
        if (candidate.empty() || !has_compiled_schema(std::filesystem::path(candidate))) {
            continue;
        }
        if (std::ranges::find(entries, candidate) == entries.end()) {
            entries.push_back(candidate);
            added = true;
        }
    }
    if (!added) {
        return std::nullopt;
    }

    std::string joined;
    for (std::size_t i = 0; i < entries.size(); ++i) {
        if (i > 0) joined.push_back(':');
        joined += entries[i];
    }
    return joined;
#endif
}

inline bool shouldAutoCheckUpdates(const char *no_update_env, bool config_check_updates) {
    if (no_update_env != nullptr && *no_update_env != '\0') {
        const std::string val = lower(no_update_env);
        if (val == "1" || val == "true" || val == "yes") {
            return false;
        }
    }
    return config_check_updates;
}

inline std::string formatUpdateProgress(std::uint64_t downloaded, std::uint64_t total) {
    if (total > 0) {
        const double pct =
            std::min(100.0, 100.0 * static_cast<double>(downloaded) / static_cast<double>(total));
        return std::format("{} / {} ({:.0f}%)", humanBytes(downloaded), humanBytes(total), pct);
    }
    return humanBytes(downloaded);
}

} // namespace lrdesktop
