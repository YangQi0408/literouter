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
#include <cstdint>
#include <cstdlib>
#include <format>
#include <string>
#include <string_view>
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
    bool failover = false;
    double latency_ms = 0.0;
    std::uint64_t prompt_tokens = 0;
    std::uint64_t completion_tokens = 0;
    double cost_usd = 0.0;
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
    std::vector<Provider> providers;
    std::vector<Route> routes;
    std::vector<LogLine> logs;
    std::vector<Plugin> plugins;
    std::vector<Setting> settings;
    std::vector<MarketEntry> market;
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
                         key == "response_cache_max_entries";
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
    return std::format("{:.1f}M", static_cast<double>(value) / 1000000.0);
}

inline std::string humanMillis(double ms) {
    return ms < 10.0 ? std::format("{:.2f} ms", ms) : std::format("{:.0f} ms", ms);
}

} // namespace lrdesktop
