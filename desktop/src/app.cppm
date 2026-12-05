// The native console's window: composition, transport, and the four actions
// that write to the gateway.
//
// The rules live in `console_logic.hpp` and are tested there; this file is only
// wiring. Two conventions it keeps:
//
//   * A read is a GET and nothing else. Opening the plugin page never starts a
//     login, and reading a login status never refreshes a token.
//   * A write sends the document the gateway last returned, with one field
//     changed. Secrets are never in that document — an empty `api_key` means
//     "keep the stored one", which is what makes a rename safe.
module;
#include "console_logic.hpp"
#include "tray_icon.hpp"

export module literouter.desktop;
import std;
import huxerui;
import literouter.core;

using namespace huxerui;
using namespace lrdesktop;

namespace {

struct Options {
    int port = 8787;
    bool https = false;
    // True when this process started the gateway, which is the only case in
    // which exiting may stop it. An attached window leaves the listener alone.
    bool serving = false;
};

Options options;

// The gateway this process hosts, or nothing when the window attached to one
// somebody else started. Held in a unique_ptr so a failed start leaves no
// half-constructed server behind, and released after RunApplication returns so
// the listener outlives every window.
struct Gateway {
    std::unique_ptr<literouter::ProxyServer> server;
    std::string url;

    ~Gateway() {
        if (server) server->stop();
    }
};

std::unique_ptr<Gateway> gateway;

// Read once at startup and updated by the sidebar toggle. Kept out of the
// window's own state because it is a property of the machine, not of a page.
AutostartState autostart_state = AutostartState::Disabled;

// The arguments this process was launched with, kept so the autostart button
// writes an entry that reproduces this launch instead of a bare default one.
DesktopArgs last_args;

std::string base() {
    return consoleUrl(options.https, options.port, "/__literouter");
}

// Core resolves the config and state paths from the environment, which is what
// makes `--config` behave exactly like the CLI's flag instead of growing a
// second resolution rule here.
void setPathEnvironment(const char *name, const std::string &value) {
    if (value.empty()) return;
#if defined(_WIN32)
    _putenv_s(name, value.c_str());
#else
    ::setenv(name, value.c_str(), 1);
#endif
}

// What a login entry has to pass to reproduce this launch: the same config and
// state directory, and --serve so the entry actually starts a gateway rather
// than opening a window onto nothing.
//
// `--quiet` is deliberately absent: every platform's writer already emits it
// (it is what makes a login launch invisible), and adding it here produced
// `--quiet --quiet` in the entry. `--port` is carried only when the user gave
// one, so an entry written from a default launch keeps following the config.
std::vector<std::string> autostartArguments(const DesktopArgs &args) {
    std::vector<std::string> out{"--serve"};
    if (args.port_given) {
        out.push_back("--port");
        out.push_back(std::to_string(args.port));
    }
    if (args.https) out.push_back("--https");
    if (!args.config_path.empty()) {
        out.push_back("--config");
        out.push_back(args.config_path);
    }
    if (!args.state_dir.empty()) {
        out.push_back("--state-dir");
        out.push_back(args.state_dir);
    }
    return out;
}

// 0 enabled, 1 disabled, 2 unsupported — a number rather than the enum because
// State compares what it holds and an int is what a button row wants anyway.
int autostartIndex(AutostartState state) {
    switch (state) {
        case AutostartState::Enabled:
            return 0;
        case AutostartState::Unsupported:
            return 2;
        case AutostartState::Disabled:
        default:
            return 1;
    }
}

std::string utf8(const Bytes &bytes) {
    return bytes.empty() ? std::string{}
                         : std::string(reinterpret_cast<const char *>(bytes.data()), bytes.size());
}

Bytes bytes(std::string_view text) {
    Bytes out;
    out.reserve(text.size());
    for (const char c : text) {
        out.push_back(static_cast<std::byte>(c));
    }
    return out;
}

// One transport failure or one HTTP answer, flattened. Every caller has to tell
// "the gateway said no" from "the gateway was not there", so the distinction
// survives the flattening.
struct Reply {
    int status = 0;
    std::string body;
    std::string transport_error;

    bool reachable() const { return transport_error.empty(); }
    bool ok() const { return reachable() && status == 200; }
    bool unauthorized() const { return reachable() && (status == 401 || status == 403); }
};

Task<Reply> send(HttpClient &http, std::string key, HttpMethod method, std::string path,
                 std::string body = {}) {
    HttpRequest request{.url = base() + path, .method = method};
    request.headers.push_back({"Accept", "application/json"});
    if (!key.empty()) {
        request.headers.push_back({"Authorization", "Bearer " + key});
    }
    if (!body.empty()) {
        request.headers.push_back({"Content-Type", "application/json"});
        request.body = bytes(body);
    }
    // A save writes a file and re-validates the whole config; a read is a
    // snapshot. The deadline is per operation, so they are not the same number.
    request.timeout = std::chrono::milliseconds{method == HttpMethod::Get ? 8000 : 30000};
    HttpResult<HttpResponse> result = co_await http.SendAsync(std::move(request));
    Reply reply;
    if (!result.Succeeded()) {
        reply.transport_error = result.Error().message;
        co_return reply;
    }
    reply.status = result.Value().status_code;
    reply.body = utf8(result.Value().body);
    co_return reply;
}

Task<Reply> probe(HttpClient &http, std::string key, std::string id) {
    return send(http, std::move(key), HttpMethod::Post, "/probe", probeRequest(id));
}

Task<PageData> loadPage(HttpClient &http, std::string key, std::size_t page) {
    const std::string credential = key;
    Reply reply = co_await send(http, std::move(key), HttpMethod::Get,
                                std::string{pagePath(page)});
    if (!reply.reachable()) {
        PageData out;
        out.error = reply.transport_error;
        co_return out;
    }
    PageData out = parsePage(page, reply.status, reply.body);
    // The plugin page shows the market beside the installed list. Both are read
    // in one load so the "installed" marker is decided from the same snapshot;
    // the market itself is read-only and never installs on its own.
    if (page == 4 && out.status == 200) {
        Reply market = co_await send(http, credential, HttpMethod::Get, "/plugins/market");
        if (market.reachable()) {
            out.market = parseMarket(market.status, market.body, out.plugins);
        }
    }
    co_return out;
}

Task<Reply> saveConfig(HttpClient &http, std::string key, std::string document) {
    return send(http, std::move(key), HttpMethod::Put, "/config", putBody(document));
}

// ── shared pieces ───────────────────────────────────────────────────────────

View Busy(std::string label) {
    return Row {
        ProgressCircle(),
        Text(std::move(label), TextRole::Label),
    }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Center));
}

[[huxerui::composable]]
View ErrorText(std::string text) {
    // By value. A composable is called later than its call site, so a
    // `string_view` over a temporary (every `std::format` result) is already
    // dangling when the text is built, and the garbage reaches HuxerUI's UTF-8
    // check and unmounts the window.
    const ThemeSpec &theme = UseTheme();
    return Text(std::move(text), TextRole::Label).With(Foreground(theme.colors.error));
}

[[huxerui::composable]]
View Card(View content) {
    const ThemeSpec &theme = UseTheme();
    // A local copy, because the composable transform hands the parameter over as
    // a const reference and `With` consumes its receiver.
    View styled = content;
    return std::move(styled).With(Padding(theme.spacing.large),
                                  Background(theme.colors.surface_container_low),
                                  CornerRadius(theme.shapes.medium));
}

// The key is asked for once, in place, rather than behind a dialog: the page
// underneath is already drawn and only its data is missing.
[[huxerui::composable]]
View KeyPrompt(State<std::string> key, std::function<void()> on_connected, std::string message) {
    auto input = UseState(TextEditingValue::FromText(""));
    return Card(Column {
        Text(tr({"Gateway key required", "需要网关密钥"}), TextRole::Title),
        Text(std::string{message}, TextRole::Label),
        TextField(input).Secure(true).Label(tr({"Gateway API key", "网关密钥"})).OnChanged(
            [input](const TextEditingValue &value) { input = value; }),
        Row {
            Button(tr({"Connect", "连接"})).With(Enabled(!input->text.empty())).OnClick([=] {
                key = input->text;
                input = TextEditingValue::FromText("");
                on_connected();
            }),
        },
    }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Stretch)));
}

// ── overview ───────────────────────────────────────────────────────────────
//
// The old console's overview had four tiles, a traffic trend, a runtime card, a
// relay-health table and a per-model usage table. This is that page, drawn from
// one `GET /status`: the gateway already computes every number here, so a panel
// that is missing is a panel this window chose not to draw, not a number it
// could not obtain.

[[huxerui::composable]]
View StatTile(std::string label, std::string value, std::string note, bool danger) {
    const ThemeSpec &theme = UseTheme();
    return Column {
        Text(std::move(label), TextRole::Label)
            .With(Foreground(theme.colors.on_surface_variant)),
        Text(std::move(value), TextRole::Title)
            .With(Foreground(danger ? theme.colors.error : theme.colors.on_surface)),
        Text(std::move(note), TextRole::Label)
            .With(Foreground(theme.colors.on_surface_variant)),
    }.With(Spacing(2.0F), CrossAlign(CrossAxisAlignment::Stretch), Padding(theme.spacing.medium),
           Background(theme.colors.surface_container_low), CornerRadius(theme.shapes.medium));
}

// One label/value row inside a card.
[[huxerui::composable]]
View FactRow(std::string label, std::string value, bool danger) {
    const ThemeSpec &theme = UseTheme();
    return Row {
        Text(std::move(label), TextRole::Label).With(Grow()),
        Text(std::move(value)).With(Foreground(danger ? theme.colors.error
                                                     : theme.colors.on_surface)),
    }.With(Spacing(16.0F), CrossAlign(CrossAxisAlignment::Center));
}

[[huxerui::composable]]
View SectionTitle(std::string title, std::string note) {
    const ThemeSpec &theme = UseTheme();
    return Column {
        Text(std::move(title), TextRole::Title),
        note.empty() ? View{}
                     : Text(std::move(note), TextRole::Label)
                           .With(Foreground(theme.colors.on_surface_variant)),
    }.With(Spacing(2.0F), CrossAlign(CrossAxisAlignment::Stretch));
}

// The traffic trend. Bars rather than a filled area: this toolkit has no chart
// primitive, and a scaled bar per interval answers the same question — "when" —
// without adding a dependency or an untested drawing path.
[[huxerui::composable]]
View TrafficPanel(const Overview &overview) {
    const ThemeSpec &theme = UseTheme();
    if (overview.hourly.empty()) {
        return Card(Column {
            SectionTitle(tr({"Traffic", "流量趋势"}),
                         tr({"No history recorded yet", "还没有记录历史"})),
        }.With(Spacing(6.0F), CrossAlign(CrossAxisAlignment::Stretch)));
    }
    const std::uint64_t peak = trendPeak(overview.hourly);
    std::uint64_t requests = 0;
    std::uint64_t failures = 0;
    for (const auto &bucket : overview.hourly) {
        requests += bucket.requests;
        failures += bucket.failures;
    }
    return Card(Column {
        Row {
            SectionTitle(tr({"Traffic", "流量趋势"}),
                         std::format("{}", tr({"one bar per interval", "每个区间一根柱"})))
                .With(Grow()),
            Text(std::format("{} {}", humanCount(requests), tr({"requests", "请求"})),
                 TextRole::Label)
                .With(Foreground(theme.colors.on_surface_variant)),
            Text(std::format("{} {}", humanCount(failures), tr({"failed", "失败"})),
                 TextRole::Label)
                .With(Foreground(theme.colors.on_surface_variant)),
            Text(std::format("{} {}", tr({"window", "窗口"}),
                             trendWindow(overview.hourly.size(), overview.traffic_bucket_sec)),
                 TextRole::Label)
                .With(Foreground(theme.colors.on_surface_variant)),
        }.With(Spacing(12.0F), CrossAlign(CrossAxisAlignment::End)),
        Divider(),
        Column {
            ForEach(overview.hourly, [&](const TrafficBucket &bucket) {
                const auto position =
                    static_cast<std::size_t>(&bucket - overview.hourly.data());
                return Row {
                    Text(trendOffsetLabel(position, overview.hourly.size(), bucket.bucket_sec),
                         TextRole::Label)
                        .With(Frame{.width = 64.0F}),
                    Text(trendBar(bucket.requests, peak), TextRole::Label)
                        .With(Foreground(theme.colors.primary)),
                    Text(humanCount(bucket.requests)).With(Frame{.width = 72.0F}),
                    Text(humanBytes(bucket.bytes_out), TextRole::Label)
                        .With(Frame{.width = 96.0F}),
                }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Center));
            }),
        }.With(Spacing(2.0F), CrossAlign(CrossAxisAlignment::Stretch)),
    }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Stretch)));
}

// One relay's breaker state and counters. A relay that has never been asked
// anything has not been shown healthy, so its verdict reads `unknown`.
[[huxerui::composable]]
View RelayHealthPanel(const Overview &overview) {
    const ThemeSpec &theme = UseTheme();
    if (overview.relays.empty()) {
        return Card(Column {
            SectionTitle(tr({"Relay health", "中转站健康"}),
                         tr({"No relay has served a request yet", "还没有中转站处理过请求"})),
        }.With(Spacing(6.0F), CrossAlign(CrossAxisAlignment::Stretch)));
    }
    const auto healthOf = [&overview](std::string_view id) -> const RelayHealth * {
        for (const auto &entry : overview.health) {
            if (entry.provider == id) {
                return &entry;
            }
        }
        return nullptr;
    };
    return Card(Column {
        SectionTitle(tr({"Relay health", "中转站健康"}),
                     std::format("{} {}", overview.relays.size(), tr({"relays", "个中转站"}))),
        Divider(),
        Row {
            Text(tr({"Relay", "中转站"}), TextRole::Label).With(Grow()),
            Text(tr({"State", "状态"}), TextRole::Label).With(Frame{.width = 96.0F}),
            Text(tr({"Requests", "请求"}), TextRole::Label).With(Frame{.width = 88.0F}),
            Text(tr({"Success", "成功率"}), TextRole::Label).With(Frame{.width = 88.0F}),
            Text(tr({"Avg latency", "平均延迟"}), TextRole::Label).With(Frame{.width = 104.0F}),
        }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Center)),
        Column {
            ForEach(overview.relays, [&](const RelayStat &stat) {
                const RelayHealth *health = healthOf(stat.provider);
                const std::string state = health != nullptr ? health->state : "unknown";
                const bool open = state == "open";
                return Column {
                    Row {
                        Text(stat.provider).LineLimit(1).Overflow(TextOverflow::Ellipsis)
                            .With(Grow()),
                        Text(std::string{healthLabel(state, stat.requests)}, TextRole::Label)
                            .With(Frame{.width = 96.0F},
                                  Foreground(open ? theme.colors.error
                                                  : theme.colors.on_surface_variant)),
                        Text(humanCount(stat.requests)).With(Frame{.width = 88.0F}),
                        Text(percentOf(stat.successes, stat.requests), TextRole::Label)
                            .With(Frame{.width = 88.0F}),
                        Text(stat.requests == 0 ? std::string{"—"}
                                                : humanMillis(stat.latency_ms_avg),
                             TextRole::Label)
                            .With(Frame{.width = 104.0F}),
                    }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Center)),
                    health == nullptr || health->last_error.empty()
                        ? View{}
                        : Text(health->last_error, TextRole::Label)
                              .With(Foreground(theme.colors.error)),
                }.With(Spacing(1.0F), CrossAlign(CrossAxisAlignment::Stretch));
            }),
        }.With(Spacing(4.0F), CrossAlign(CrossAxisAlignment::Stretch)),
    }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Stretch)));
}

// Per-model usage, busiest first.
[[huxerui::composable]]
View ModelUsagePanel(const Overview &overview) {
    const ThemeSpec &theme = UseTheme();
    if (overview.models.empty()) {
        return Card(Column {
            SectionTitle(tr({"Model usage", "模型用量"}),
                         tr({"No model has been used yet", "还没有模型被使用"})),
        }.With(Spacing(6.0F), CrossAlign(CrossAxisAlignment::Stretch)));
    }
    const double now = static_cast<double>(std::time(nullptr));
    return Card(Column {
        SectionTitle(tr({"Model usage", "模型用量"}),
                     std::format("{} {}", overview.models.size(), tr({"models", "个模型"}))),
        Divider(),
        Row {
            Text(tr({"Model", "模型"}), TextRole::Label).With(Grow()),
            Text(tr({"Requests", "请求"}), TextRole::Label).With(Frame{.width = 88.0F}),
            Text(tr({"Tokens", "令牌"}), TextRole::Label).With(Frame{.width = 96.0F}),
            Text(tr({"Cost", "花费"}), TextRole::Label).With(Frame{.width = 96.0F}),
            Text(tr({"Avg latency", "平均延迟"}), TextRole::Label).With(Frame{.width = 104.0F}),
            Text(tr({"Last used", "最近使用"}), TextRole::Label).With(Frame{.width = 104.0F}),
        }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Center)),
        Column {
            ForEach(overview.models, [&](const ModelStat &stat) {
                return Row {
                    Text(stat.model).LineLimit(1).Overflow(TextOverflow::Ellipsis).With(Grow()),
                    Text(humanCount(stat.requests)).With(Frame{.width = 88.0F}),
                    Text(humanCount(stat.tokens_prompt + stat.tokens_completion))
                        .With(Frame{.width = 96.0F}),
                    Text(usd(stat.cost_usd), TextRole::Label).With(Frame{.width = 96.0F}),
                    Text(stat.latency_ms_avg > 0.0 ? humanMillis(stat.latency_ms_avg)
                                                   : std::string{"—"},
                         TextRole::Label)
                        .With(Frame{.width = 104.0F}),
                    Text(stat.last_used_unix > 0.0 ? humanUptime(now - stat.last_used_unix)
                                                   : std::string{"—"},
                         TextRole::Label)
                        .With(Frame{.width = 104.0F},
                              Foreground(theme.colors.on_surface_variant)),
                }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Center));
            }),
        }.With(Spacing(2.0F), CrossAlign(CrossAxisAlignment::Stretch)),
    }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Stretch)));
}

[[huxerui::composable]]
View OverviewPage(const PageData &data) {
    const ThemeSpec &theme = UseTheme();
    const Overview &overview = data.overview;
    if (overview.total_requests == 0 && overview.hourly.empty() && overview.relays.empty()) {
        return Card(Column {
            SectionTitle(tr({"No traffic yet", "还没有流量"}),
                         tr({"Send one request to the gateway and this page fills in.",
                             "向网关发一个请求，这一页就会有数据。"})),
        }.With(Spacing(6.0F), CrossAlign(CrossAxisAlignment::Stretch)));
    }
    const std::string tokens =
        humanCount(overview.tokens_prompt + overview.tokens_completion);
    return ScrollView {
        Column {
            // The four tiles the old console had, plus the runtime card's
            // numbers underneath rather than behind a second page.
            Row {
                StatTile(tr({"Requests", "请求数"}), humanCount(overview.total_requests),
                         std::format("{} {}", overview.active_requests,
                                     tr({"in flight", "进行中"})),
                         false)
                    .With(Grow()),
                StatTile(tr({"Success", "成功率"}),
                         percentOf(overview.total_success, overview.total_requests),
                         std::format("{} {} · {} {}", humanCount(overview.total_success),
                                     tr({"ok", "成功"}), humanCount(overview.total_failure),
                                     tr({"failed", "失败"})),
                         overview.total_requests > 0 && overview.total_failure * 2 > overview.total_requests)
                    .With(Grow()),
                StatTile(tr({"Tokens", "令牌"}), tokens,
                         std::format("{} / {}", humanCount(overview.tokens_prompt),
                                     humanCount(overview.tokens_completion)),
                         false)
                    .With(Grow()),
                StatTile(tr({"Cost", "花费"}), usd(overview.cost_usd),
                         tr({"priced relays only", "仅计价中转站"}), false)
                    .With(Grow()),
            }.With(Spacing(12.0F), CrossAlign(CrossAxisAlignment::Stretch)),
            TrafficPanel(overview),
            Card(Column {
                SectionTitle(tr({"Runtime", "运行状态"}),
                             std::format("v{}", overview.version.empty() ? "?" : overview.version)),
                Divider(),
                FactRow(tr({"Uptime", "运行时长"}),
                        overview.running ? humanUptime(overview.uptime_sec)
                                         : tr({"stopped", "已停止"}),
                        false),
                FactRow(tr({"Average latency", "平均延迟"}),
                        overview.total_requests == 0 ? std::string{"—"}
                                                     : humanMillis(overview.latency_ms_avg),
                        false),
                FactRow(tr({"Bytes sent", "已发送字节"}), humanBytes(overview.bytes_out), false),
                FactRow(tr({"Open breakers", "已熔断"}),
                        std::format("{} / {}", overview.breakers_open, overview.relays.size()),
                        overview.breakers_open > 0),
                FactRow(tr({"Cache", "缓存"}),
                        overview.cache_enabled
                            ? std::format("{} {} · {} {}", humanCount(overview.cache_hits),
                                          tr({"hits", "命中"}),
                                          humanCount(overview.cache_entries),
                                          tr({"entries", "条目"}))
                            : tr({"disabled", "未启用"}),
                        false),
            }.With(Spacing(6.0F), CrossAlign(CrossAxisAlignment::Stretch))),
            RelayHealthPanel(overview),
            ModelUsagePanel(overview),
            data.config_path.empty()
                ? View{}
                : Text(std::format("{} {}", tr({"Config", "配置文件"}), data.config_path),
                       TextRole::Label)
                      .With(Foreground(theme.colors.on_surface_variant)),
        }.With(Spacing(12.0F), CrossAlign(CrossAxisAlignment::Stretch)),
    }.With(ScrollBar(), Grow());
}

[[huxerui::composable]]
View LogRow(const LogLine &line) {
    const ThemeSpec &theme = UseTheme();
    const bool warn = line.level == "warn" || line.level == "error";
    return Row {
        Text(line.time, TextRole::Label).With(Frame{.width = 84.0F}),
        Text(line.kind, TextRole::Label).With(Frame{.width = 96.0F}),
        Text(line.model).LineLimit(1).Overflow(TextOverflow::Ellipsis).With(Grow()),
        Text(line.provider, TextRole::Label).LineLimit(1).With(Frame{.width = 130.0F}),
        Text(line.status, TextRole::Label).With(Frame{.width = 56.0F},
                                                Foreground(warn ? theme.colors.error
                                                                : theme.colors.on_surface_variant)),
    }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Center));
}

// ── providers: full field editing, add, remove, probe ──────────────────────

// `index` is only meaningful when `creating` is false; a new relay has no row
// to point at yet. One struct covers both so the dialog has one shape.
struct ProviderEditor {
    bool open = false;
    bool creating = false;
    std::size_t index = 0;
    std::string id;
    // Set when the dialog was opened from a plugin preset rather than from an
    // empty form. The preset is already a complete relay minus credentials, so
    // seeding it here is what makes "add from plugin" one click instead of
    // retyping a base URL.
    Provider seed;
};

[[huxerui::composable]]
View EditProviderCard(std::size_t index, bool creating, PageData data, State<std::string> key,
                      State<ProviderEditor> editor, std::function<void()> on_saved) {
    auto http = UseService<HttpClient>();
    auto busy = UseState(false);
    auto error = UseState(std::string{});
    auto tasks = UseTaskScope();
    const std::string credential = key;

    // The draft is seeded once from the row being edited. A new relay starts
    // from the values the server would default to, so an untouched save still
    // produces a valid document — except for `enabled`: the parsed default is
    // false because a row the server never sent cannot be serving, but a relay
    // somebody is adding right now is meant to start serving. Seeding it off
    // would let the operator add a relay, save, and watch it never be tried.
    Provider seed = creating || index >= data.providers.size() ? Provider{}
                                                              : data.providers[index];
    if (creating || index >= data.providers.size()) {
        seed.enabled = true;
        // A preset carries an id the gateway already knows how to route; a
        // duplicate is renamed on the way in, so the dialog opens on a usable
        // value rather than one a save would refuse.
        if (!editor->seed.id.empty()) {
            seed = editor->seed;
            seed.enabled = true;
        }
    }
    const ProviderDraft initial = draftOf(seed);
    auto id = UseState(TextEditingValue::FromText(initial.id));
    auto name = UseState(TextEditingValue::FromText(initial.name));
    auto base_url = UseState(TextEditingValue::FromText(initial.base_url));
    auto api_key = UseState(TextEditingValue::FromText(""));
    auto clear_key = UseState(false);
    auto enabled = UseState(initial.enabled);
    auto stream = UseState(initial.supports_stream);
    auto priority = UseState(TextEditingValue::FromText(initial.priority));
    auto weight = UseState(TextEditingValue::FromText(initial.weight));
    auto protocol = UseState(TextEditingValue::FromText(initial.protocol));
    auto chat_path = UseState(TextEditingValue::FromText(initial.chat_path));
    auto api_version = UseState(TextEditingValue::FromText(initial.api_version));
    auto region = UseState(TextEditingValue::FromText(initial.region));
    auto project = UseState(TextEditingValue::FromText(initial.project));
    auto credentials_file = UseState(TextEditingValue::FromText(initial.credentials_file));
    auto note = UseState(TextEditingValue::FromText(initial.note));
    auto models = UseState(TextEditingValue::FromText(initial.models));
    auto groups = UseState(TextEditingValue::FromText(initial.groups));
    auto headers = UseState(TextEditingValue::FromText(initial.headers));
    auto timeout = UseState(TextEditingValue::FromText(initial.timeout_sec));
    auto connect_timeout = UseState(TextEditingValue::FromText(initial.connect_timeout_sec));
    auto concurrent = UseState(TextEditingValue::FromText(initial.max_concurrent));
    auto rpm = UseState(TextEditingValue::FromText(initial.requests_per_minute));
    auto price_in = UseState(TextEditingValue::FromText(initial.price_in));
    auto price_out = UseState(TextEditingValue::FromText(initial.price_out));

    const auto close = [=] {
        if (!busy) {
            editor.Update([](ProviderEditor &state) { state.open = false; });
        }
    };

    // A TextField draws its own label, so these rows carry no second one. The
    // multi-value fields are multiline: a relay has a handful of model ids and
    // a comma-separated line would be unreadable once one id contains a comma.
    return Card(Column {
        Text(creating ? tr({"Add relay", "新增中转站"}) : tr({"Edit relay", "编辑中转站"}),
             TextRole::Title),
        Text(creating ? std::string{tr({"The id becomes the key routes and logs refer to.",
                                       "id 会成为路由和日志引用的键。"})}
                      : std::format("id: {}", seed.id),
             TextRole::Label),
        ScrollView {
            Column {
                TextField(id).Label(tr({"id", "id"})).OnChanged([id](const TextEditingValue &value) {
                    id = value;
                }),
                TextField(name).Label(tr({"Name", "名称"})).OnChanged(
                    [name](const TextEditingValue &value) { name = value; }),
                TextField(base_url).Label(tr({"Base URL", "Base URL"})).OnChanged(
                    [base_url](const TextEditingValue &value) { base_url = value; }),
                TextField(api_key)
                    .Label(tr({"API key (empty keeps the stored one)", "API 密钥（留空则保留已存的）"}))
                    .Secure(true)
                    .Placeholder(creating ? tr({"sk-... or ${ENV_VAR}", "sk-... 或 ${ENV_VAR}"})
                                          : tr({"unchanged", "保持不变"}))
                    .OnChanged([api_key](const TextEditingValue &value) { api_key = value; }),
                Row {
                    Switch(tr({"Enabled", "启用"}), enabled).OnChanged(
                        [enabled](bool value) { enabled = value; }),
                    Switch(tr({"Supports streaming", "支持流式"}), stream).OnChanged(
                        [stream](bool value) { stream = value; }),
                }.With(Spacing(18.0F)),
                TextField(protocol)
                    .Label(tr({"Protocol", "协议"}))
                    .Placeholder("openai · anthropic · gemini · openai_responses · azure · vertex "
                                 "· bedrock · ollama")
                    .OnChanged([protocol](const TextEditingValue &value) { protocol = value; }),
                Row {
                    TextField(priority).Label(tr({"Priority (lower wins)", "优先级（越小越优先）"}))
                        .With(Grow())
                        .OnChanged([priority](const TextEditingValue &value) { priority = value; }),
                    TextField(weight).Label(tr({"Weight", "权重"}))
                        .With(Grow())
                        .OnChanged([weight](const TextEditingValue &value) { weight = value; }),
                }.With(Spacing(10.0F)),
                Row {
                    TextField(timeout).Label(tr({"Request timeout (s)", "请求超时（秒）"}))
                        .With(Grow())
                        .OnChanged([timeout](const TextEditingValue &value) { timeout = value; }),
                    TextField(connect_timeout).Label(tr({"Connect timeout (s)", "连接超时（秒）"}))
                        .With(Grow())
                        .OnChanged([connect_timeout](const TextEditingValue &value) {
                            connect_timeout = value;
                        }),
                }.With(Spacing(10.0F)),
                Row {
                    TextField(concurrent).Label(tr({"Max concurrent (0 = off)", "最大并发（0 = 不限）"}))
                        .With(Grow())
                        .OnChanged([concurrent](const TextEditingValue &value) { concurrent = value; }),
                    TextField(rpm).Label(tr({"Requests per minute (0 = off)", "每分钟请求（0 = 不限）"}))
                        .With(Grow())
                        .OnChanged([rpm](const TextEditingValue &value) { rpm = value; }),
                }.With(Spacing(10.0F)),
                Row {
                    TextField(price_in).Label(tr({"Price in $/1M", "输入价 $/百万"}))
                        .With(Grow())
                        .OnChanged([price_in](const TextEditingValue &value) { price_in = value; }),
                    TextField(price_out).Label(tr({"Price out $/1M", "输出价 $/百万"}))
                        .With(Grow())
                        .OnChanged([price_out](const TextEditingValue &value) { price_out = value; }),
                }.With(Spacing(10.0F)),
                TextField(models)
                    .Label(tr({"Models, one per line", "模型，每行一个"}))
                    .LineLimits(TextFieldLineLimits::MultiLine(3, 8))
                    .OnChanged([models](const TextEditingValue &value) { models = value; }),
                TextField(groups)
                    .Label(tr({"Groups, one per line", "分组，每行一个"}))
                    .LineLimits(TextFieldLineLimits::MultiLine(1, 4))
                    .OnChanged([groups](const TextEditingValue &value) { groups = value; }),
                TextField(headers)
                    .Label(tr({"Extra headers, `Name: value` per line",
                               "额外请求头，每行 `名称: 值`"}))
                    .LineLimits(TextFieldLineLimits::MultiLine(1, 4))
                    .OnChanged([headers](const TextEditingValue &value) { headers = value; }),
                TextField(chat_path)
                    .Label(tr({"Chat path (blank = /chat/completions)", "对话路径（空 = /chat/completions）"}))
                    .OnChanged([chat_path](const TextEditingValue &value) { chat_path = value; }),
                TextField(note).Label(tr({"Note", "备注"})).OnChanged(
                    [note](const TextEditingValue &value) { note = value; }),
                // The cloud protocols need fields the others do not. They are
                // always drawn rather than swapped per protocol: a dialog that
                // rebuilds itself on a keystroke loses the caret position, and
                // an empty optional field is harmless.
                TextField(api_version)
                    .Label(tr({"API version (Azure / Vertex)", "API 版本（Azure / Vertex）"}))
                    .OnChanged([api_version](const TextEditingValue &value) { api_version = value; }),
                TextField(region).Label(tr({"Region (Bedrock / Vertex)", "区域（Bedrock / Vertex）"}))
                    .OnChanged([region](const TextEditingValue &value) { region = value; }),
                TextField(project).Label(tr({"Project (Vertex)", "项目（Vertex）"})).OnChanged(
                    [project](const TextEditingValue &value) { project = value; }),
                TextField(credentials_file)
                    .Label(tr({"Credentials file (Vertex service account)",
                               "凭据文件（Vertex 服务账号）"}))
                    .OnChanged([credentials_file](const TextEditingValue &value) {
                        credentials_file = value;
                    }),
                creating ? View{}
                         : Row {
                               Switch(tr({"Clear the stored key", "清除已保存的密钥"}), clear_key)
                                   .OnChanged([clear_key](bool value) { clear_key = value; }),
                           }.With(Spacing(10.0F)),
                error->empty() ? View{} : ErrorText(error.Get()),
            }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Stretch)),
        }.With(Frame{.max_height = 420.0F}, ScrollBar()),
        Row {
            Button(tr({"Cancel", "取消"})).OnClick(close),
            Button(busy ? tr({"Saving...", "保存中…"}) : tr({"Save", "保存"}))
                .With(Enabled(!busy))
                .OnClick([=] {
                    if (busy) {
                        return;
                    }
                    ProviderDraft draft;
                    draft.id = id->text;
                    draft.name = name->text;
                    draft.base_url = base_url->text;
                    draft.api_key = api_key->text;
                    draft.clear_key = clear_key.Get();
                    draft.enabled = enabled.Get();
                    draft.supports_stream = stream.Get();
                    draft.priority = priority->text;
                    draft.weight = weight->text;
                    draft.protocol = protocol->text;
                    draft.chat_path = chat_path->text;
                    draft.api_version = api_version->text;
                    draft.region = region->text;
                    draft.project = project->text;
                    draft.credentials_file = credentials_file->text;
                    draft.note = note->text;
                    draft.models = models->text;
                    draft.groups = groups->text;
                    draft.headers = headers->text;
                    draft.timeout_sec = timeout->text;
                    draft.connect_timeout_sec = connect_timeout->text;
                    draft.max_concurrent = concurrent->text;
                    draft.requests_per_minute = rpm->text;
                    draft.price_in = price_in->text;
                    draft.price_out = price_out->text;

                    busy = true;
                    error = std::string{};
                    tasks.Launch([=]() -> Task<void> {
                        std::string problem;
                        const std::string document =
                            creating ? addProvider(data.config_json, draft, problem)
                                     : editProvider(data.config_json, index, draft, problem);
                        if (!problem.empty()) {
                            busy = false;
                            error = problem;
                            co_return;
                        }
                        Reply reply = co_await saveConfig(*http, credential, document);
                        busy = false;
                        if (!reply.ok()) {
                            error = reply.reachable() ? formatSaveReply(reply.status, reply.body)
                                                      : reply.transport_error;
                            co_return;
                        }
                        editor.Update([](ProviderEditor &state) { state.open = false; });
                        on_saved();
                    });
                }),
        }.With(Spacing(10.0F)),
    }.With(Spacing(12.0F), CrossAlign(CrossAxisAlignment::Stretch)));
}

[[huxerui::composable]]
View ProviderRow(const Provider &provider, std::size_t index, PageData data, State<std::string> key,
                 State<ProviderEditor> editor, std::function<void()> on_removed) {
    auto http = UseService<HttpClient>();
    auto busy = UseState(false);
    auto report = UseState(std::string{});
    auto confirm = UseState(false);
    auto tasks = UseTaskScope();
    const std::string credential = key;

    const std::string secret = provider.api_key_source == "env"
                                   ? tr({"key from environment", "密钥来自环境变量"})
                                   : provider.api_key_source == "literal"
                                         ? tr({"key stored", "已保存密钥"})
                                         : tr({"no key", "无密钥"});

    // Removing a relay takes its route targets with it. Counting them first is
    // the difference between a confirmation and a surprise.
    const ProviderImpact impact = providerRemovalImpact(data.config_json, provider.id);

    const auto remove = [=] {
        if (busy) {
            return;
        }
        busy = true;
        report = std::string{};
        tasks.Launch([=]() -> Task<void> {
            std::string problem;
            const std::string document = removeProvider(data.config_json, provider.id, problem);
            if (!problem.empty()) {
                busy = false;
                report = problem;
                co_return;
            }
            Reply reply = co_await saveConfig(*http, credential, document);
            busy = false;
            report = reply.ok() ? std::string{}
                                : reply.reachable() ? formatSaveReply(reply.status, reply.body)
                                                    : reply.transport_error;
            if (reply.ok()) {
                // The row it belonged to is gone; without this the list keeps
                // showing a relay the gateway no longer has.
                on_removed();
            }
        });
    };

    return Column {
        Row {
            Column {
                Row {
                    Text(provider.name).LineLimit(1),
                    Text(provider.enabled ? tr({"enabled", "已启用"}) : tr({"disabled", "已停用"}),
                         TextRole::Label),
                    Text(provider.protocol, TextRole::Label),
                }.With(Spacing(8.0F)),
                Text(std::format("{} · {} · {} · {} {}", provider.id, provider.base_url, secret,
                                 tr({"priority", "优先级"}), provider.priority),
                     TextRole::Label)
                    .LineLimit(1).Overflow(TextOverflow::Ellipsis),
                Text(std::format("{} {} · {} {}", provider.models.size(),
                                 tr({"models", "个模型"}), tr({"weight", "权重"}), provider.weight),
                     TextRole::Label),
            }.With(Grow(), Spacing(2.0F), CrossAlign(CrossAxisAlignment::Stretch)),
            Button(tr({"Edit", "编辑"})).OnClick([=] {
                editor = ProviderEditor{.open = true, .creating = false, .index = index,
                                        .id = provider.id};
            }),
            Button(busy ? tr({"Probing...", "探测中…"}) : tr({"Probe", "探测"}))
                .With(Enabled(!busy))
                .OnClick([=] {
                    if (busy) {
                        return;
                    }
                    busy = true;
                    report = std::string{};
                    tasks.Launch([=]() -> Task<void> {
                        Reply reply = co_await probe(*http, credential, provider.id);
                        busy = false;
                        report = reply.reachable() ? formatProbe(reply.status, reply.body)
                                                   : reply.transport_error;
                    });
                }),
            confirm.Get()
                ? View{Button(tr({"Confirm remove", "确认删除"})).With(Enabled(!busy)).OnClick(remove)}
                : View{Button(tr({"Remove", "删除"})).With(Enabled(!busy)).OnClick([=] {
                      confirm = true;
                  })},
        }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Center)),
        confirm.Get() && impact.targets > 0
            ? Text(std::format("{} {} {}", tr({"Removing this also drops", "删除它会同时移除"}),
                               impact.targets, tr({"route targets", "个路由目标"})),
                   TextRole::Label)
            : View{},
        report->empty() ? View{} : Text(report.Get(), TextRole::Label),
    }.With(Spacing(4.0F), CrossAlign(CrossAxisAlignment::Stretch));
}

// ── routes: preview and apply an automatic mapping ──────────────────────────

[[huxerui::composable]]
View MappingCard(PageData data, State<std::string> key, State<MappingPreview> mapping,
                 State<bool> mapping_open, std::function<void()> on_saved) {
    auto http = UseService<HttpClient>();
    auto busy = UseState(false);
    auto tasks = UseTaskScope();
    const std::string credential = key;

    return Card(Column {
        Text(tr({"Automatic model mapping", "自动模型映射"}), TextRole::Title),
        Text(tr({"Each route name is grouped from the spellings the relays advertise. "
                 "Every target keeps the relay's own model id.",
                 "按各中转站公布的模型写法分组生成路由名，每个目标都保留该站真实的模型 ID。"}),
             TextRole::Label),
        ScrollView {
            Column {
                ForEach(mapping->proposals, [=](const MappingProposal &proposal) {
                    const std::string label = std::format(
                        "{}  →  {}", proposal.model, proposal.targets.size());
                    return Column {
                        Row {
                            Checkbox(label, proposal.selected).OnChanged([=](bool value) {
                                mapping.Update([&](MappingPreview &state) {
                                    for (auto &entry : state.proposals) {
                                        if (entry.key == proposal.key) {
                                            entry.selected = value;
                                        }
                                    }
                                });
                            }),
                        }.With(Spacing(8.0F)),
                        Column {
                            ForEach(proposal.targets, [](const MappingTarget &target) {
                                return Text(std::format("      {} · {}", target.provider,
                                                        target.model),
                                            TextRole::Label);
                            }),
                        }.With(Spacing(1.0F)),
                    }.With(Spacing(2.0F), CrossAlign(CrossAxisAlignment::Stretch));
                }),
            }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Stretch)),
        }.With(Frame{.max_height = 260.0F}, ScrollBar()),
        Text(mapping->skipped == 0
                 ? std::string{tr({"Nothing skipped", "没有跳过"})}
                 : std::format("{} {}", mapping->skipped, tr({"already routed", "已存在路由"})),
             TextRole::Label),
        Row {
            Button(tr({"Cancel", "取消"})).OnClick([=] { mapping_open = false; }),
            Button(busy ? tr({"Applying...", "应用中…"}) : tr({"Apply", "应用"}))
                .With(Enabled(!busy))
                .OnClick([=] {
                    if (busy) {
                        return;
                    }
                    // Refused before the write, not after: a half-applied
                    // mapping is worse than one that never ran.
                    if (const std::string issue = mappingIssue(mapping->proposals, data.routes);
                        !issue.empty()) {
                        mapping_open = false;
                        return;
                    }
                    busy = true;
                    tasks.Launch([=]() -> Task<void> {
                        std::string error;
                        const std::string document =
                            applyMapping(data.config_json, mapping.Get(), error);
                        if (!error.empty()) {
                            busy = false;
                            co_return;
                        }
                        co_await saveConfig(*http, credential, document);
                        busy = false;
                        mapping_open = false;
                        on_saved();
                    });
                }),
        }.With(Spacing(10.0F)),
    }.With(Spacing(12.0F), CrossAlign(CrossAxisAlignment::Stretch)));
}

// ── routes: add, edit, remove ──────────────────────────────────────────────

struct RouteEditor {
    bool open = false;
    bool creating = false;
    std::size_t index = 0;
    std::string model;
};

[[huxerui::composable]]
View EditRouteCard(std::size_t index, bool creating, PageData data, State<std::string> key,
                   State<RouteEditor> editor, std::function<void()> on_saved) {
    auto http = UseService<HttpClient>();
    auto busy = UseState(false);
    auto error = UseState(std::string{});
    auto tasks = UseTaskScope();
    const std::string credential = key;

    // Same asymmetry as the relay editor: the parsed default is `false`
    // because a route the server never sent is not serving, but a route being
    // created now is. Seeding it off would add a route that never matches.
    Route seed = creating || index >= data.routes.size() ? Route{} : data.routes[index];
    if (creating || index >= data.routes.size()) {
        seed.enabled = true;
    }
    const RouteDraft initial = draftOf(seed);
    auto model = UseState(TextEditingValue::FromText(initial.model));
    auto policy = UseState(TextEditingValue::FromText(initial.policy));
    auto targets = UseState(TextEditingValue::FromText(initial.targets));
    auto enabled = UseState(initial.enabled);

    const auto close = [=] {
        if (!busy) {
            editor.Update([](RouteEditor &state) { state.open = false; });
        }
    };

    return Card(Column {
        Text(creating ? tr({"Add route", "新增路由"}) : tr({"Edit route", "编辑路由"}),
             TextRole::Title),
        Text(tr({"A target is `relay` or `relay · upstream-model`, one per line, tried in order.",
                 "目标写作 `中转站` 或 `中转站 · 上游模型`，每行一个，按顺序尝试。"}),
             TextRole::Label),
        TextField(model).Label(tr({"Model name or wildcard", "模型名或通配符"})).OnChanged(
            [model](const TextEditingValue &value) { model = value; }),
        TextField(targets)
            .Label(tr({"Targets", "目标"}))
            .LineLimits(TextFieldLineLimits::MultiLine(3, 8))
            .Placeholder("primary · openai/gpt-4o\nbackup")
            .OnChanged([targets](const TextEditingValue &value) { targets = value; }),
        TextField(policy)
            .Label(tr({"Policy (blank inherits the server's)", "策略（留空继承服务器设置）"}))
            .Placeholder("priority · fastest · cheapest · round_robin")
            .OnChanged([policy](const TextEditingValue &value) { policy = value; }),
        Row {
            Switch(tr({"Enabled", "启用"}), enabled).OnChanged(
                [enabled](bool value) { enabled = value; }),
        }.With(Spacing(10.0F)),
        error->empty() ? View{} : ErrorText(error.Get()),
        Row {
            Button(tr({"Cancel", "取消"})).OnClick(close),
            Button(busy ? tr({"Saving...", "保存中…"}) : tr({"Save", "保存"}))
                .With(Enabled(!busy))
                .OnClick([=] {
                    if (busy) {
                        return;
                    }
                    RouteDraft draft;
                    draft.model = model->text;
                    draft.policy = policy->text;
                    draft.targets = targets->text;
                    draft.enabled = enabled.Get();
                    busy = true;
                    error = std::string{};
                    tasks.Launch([=]() -> Task<void> {
                        std::string problem;
                        const std::string document =
                            creating ? addRoute(data.config_json, draft, problem)
                                     : editRoute(data.config_json, index, draft, problem);
                        if (!problem.empty()) {
                            busy = false;
                            error = problem;
                            co_return;
                        }
                        Reply reply = co_await saveConfig(*http, credential, document);
                        busy = false;
                        if (!reply.ok()) {
                            error = reply.reachable() ? formatSaveReply(reply.status, reply.body)
                                                      : reply.transport_error;
                            co_return;
                        }
                        editor.Update([](RouteEditor &state) { state.open = false; });
                        on_saved();
                    });
                }),
        }.With(Spacing(10.0F)),
    }.With(Spacing(12.0F), CrossAlign(CrossAxisAlignment::Stretch)));
}

[[huxerui::composable]]
View RouteRow(const Route &route, std::size_t index, PageData data, State<std::string> key,
              State<RouteEditor> editor, std::function<void()> on_removed) {
    auto http = UseService<HttpClient>();
    auto busy = UseState(false);
    auto report = UseState(std::string{});
    auto confirm = UseState(false);
    auto tasks = UseTaskScope();
    const std::string credential = key;

    std::string targets;
    for (const auto &target : route.targets) {
        if (!targets.empty()) {
            targets += "  →  ";
        }
        targets += target.provider;
        if (!target.model.empty()) {
            targets += " · " + target.model;
        }
    }

    const auto remove = [=] {
        if (busy) {
            return;
        }
        busy = true;
        report = std::string{};
        tasks.Launch([=]() -> Task<void> {
            std::string problem;
            const std::string document = removeRoute(data.config_json, route.model, problem);
            if (!problem.empty()) {
                busy = false;
                report = problem;
                co_return;
            }
            Reply reply = co_await saveConfig(*http, credential, document);
            busy = false;
            report = reply.ok() ? std::string{}
                                : reply.reachable() ? formatSaveReply(reply.status, reply.body)
                                                    : reply.transport_error;
            if (reply.ok()) {
                on_removed();
            }
        });
    };

    return Column {
        Row {
            Column {
                Row {
                    Text(route.model).LineLimit(1).With(Grow()),
                    Text(route.enabled ? tr({"enabled", "已启用"}) : tr({"disabled", "已停用"}),
                         TextRole::Label),
                    Text(route.policy.empty() ? tr({"inherits policy", "继承策略"}) : route.policy,
                         TextRole::Label),
                }.With(Spacing(10.0F)),
                Text(targets.empty() ? std::string{tr({"no targets", "无目标"})} : targets,
                     TextRole::Label)
                    .LineLimit(1).Overflow(TextOverflow::Ellipsis),
            }.With(Grow(), Spacing(2.0F), CrossAlign(CrossAxisAlignment::Stretch)),
            Button(tr({"Edit", "编辑"})).OnClick([=] {
                editor = RouteEditor{.open = true, .creating = false, .index = index,
                                     .model = route.model};
            }),
            confirm.Get()
                ? View{Button(tr({"Confirm remove", "确认删除"})).With(Enabled(!busy)).OnClick(remove)}
                : View{Button(tr({"Remove", "删除"})).With(Enabled(!busy)).OnClick([=] {
                      confirm = true;
                  })},
        }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Center)),
        report->empty() ? View{} : Text(report.Get(), TextRole::Label),
    }.With(Spacing(2.0F), CrossAlign(CrossAxisAlignment::Stretch));
}

// ── plugins: install from disk, options ────────────────────────────────────

struct PluginInstall {
    bool open = false;
    std::string folder;
    std::string id;
    std::string error;
    bool reading = false;
};

[[huxerui::composable]]
View PluginInstallCard(State<PluginInstall> install, State<std::string> key,
                       std::function<void()> on_changed) {
    auto http = UseService<HttpClient>();
    auto picker = UseService<FilePicker>();
    auto busy = UseState(false);
    auto tasks = UseTaskScope();
    const std::string credential = key;
    auto folder = UseState(TextEditingValue::FromText(install->folder));
    auto id = UseState(TextEditingValue::FromText(install->id));

    return Card(Column {
        Text(tr({"Install a plugin", "安装插件"}), TextRole::Title),
        Text(tr({"Pick an unpacked plugin directory. Its `.js`/`.json` files are read here and "
                 "sent to the gateway; the gateway never reads a path on its own.",
                 "选择一个解包后的插件目录。它的 `.js`/`.json` 文件在这里读取后发给网关；"
                 "网关自己不会去读任何路径。"}),
             TextRole::Label),
        Row {
            TextField(folder).Label(tr({"Directory", "目录"})).With(Grow()).OnChanged(
                [folder](const TextEditingValue &value) { folder = value; }),
            Button(tr({"Choose...", "选择…"}))
                .With(Enabled(picker->CanOpenDirectories(false)))
                .OnClick([=] {
                    tasks.Launch([=]() -> Task<void> {
                        std::optional<FileReference> chosen = co_await picker->OpenDirectoryAsync();
                        if (!chosen) {
                            co_return;
                        }
                        // The reference carries a grant; the path is only what
                        // the field shows. Local desktop selections always have
                        // one, and a host without paths leaves the field alone
                        // rather than showing a directory it cannot read.
                        if (std::optional<File> directory = chosen->AsFile(); directory) {
                            folder = TextEditingValue::FromText(directory->Path());
                        }
                    });
                }),
        }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Center)),
        TextField(id).Label(tr({"Plugin id (optional)", "插件 id（可选）"})).OnChanged(
            [id](const TextEditingValue &value) { id = value; }),
        install->error.empty() ? View{} : ErrorText(install->error),
        Row {
            Button(tr({"Cancel", "取消"})).OnClick([=] {
                if (!busy) {
                    install.Update([](PluginInstall &state) { state.open = false; });
                }
            }),
            Button(busy ? tr({"Installing...", "安装中…"}) : tr({"Install", "安装"}))
                .With(Enabled(!busy && !folder->text.empty()))
                .OnClick([=] {
                    if (busy) {
                        return;
                    }
                    busy = true;
                    const std::string directory = folder->text;
                    const std::string wanted = id->text;
                    install.Update([](PluginInstall &state) { state.error.clear(); });
                    tasks.Launch([=]() -> Task<void> {
                        // Reading is a local operation; the request carries the
                        // file contents so the gateway never resolves a path.
                        std::vector<std::pair<std::string, std::string>> files;
                        std::string problem;
                        const File root{directory};
                        IoResult<std::vector<File>> children = root.ListChildren();
                        if (!children.Succeeded()) {
                            problem = children.Error().message;
                        } else {
                            for (const File &child : children.Value()) {
                                const std::string name = child.Name();
                                if (!name.ends_with(".js") && !name.ends_with(".mjs") &&
                                    name != "package.json" && name != "literouter.json") {
                                    continue;
                                }
                                IoResult<std::string> content = co_await child.ReadStringAsync();
                                if (!content.Succeeded()) {
                                    problem = content.Error().message;
                                    break;
                                }
                                files.emplace_back(name, std::move(content).Value());
                            }
                        }
                        if (problem.empty() && files.empty()) {
                            problem = tr({"That directory has no plugin files",
                                          "该目录里没有插件文件"});
                        }
                        if (!problem.empty()) {
                            busy = false;
                            install.Update([&](PluginInstall &state) { state.error = problem; });
                            co_return;
                        }
                        Reply reply = co_await send(*http, credential, HttpMethod::Post,
                                                    "/plugins/install",
                                                    pluginInstallRequest(wanted, {}, files));
                        busy = false;
                        if (!reply.ok()) {
                            install.Update([&](PluginInstall &state) {
                                state.error = reply.reachable()
                                                  ? formatSaveReply(reply.status, reply.body)
                                                  : reply.transport_error;
                            });
                            co_return;
                        }
                        install.Update([](PluginInstall &state) { state.open = false; });
                        on_changed();
                    });
                }),
        }.With(Spacing(10.0F)),
    }.With(Spacing(12.0F), CrossAlign(CrossAxisAlignment::Stretch)));
}

struct PluginOptions {
    bool open = false;
    std::string id;
    std::string options = "{}";
};

// A row a plugin asked to have drawn on somebody else's page (`ui.panels`).
// Clicking it opens the same dialog the plugins page opens, so a panel is a
// shortcut into one plugin's controls and never a second, divergent UI.
//
// The plugin list is not loaded on this page — only `/config` is — so the row
// reads `/plugins` when it is opened rather than holding a copy that could be
// stale against the page it sits on.
[[huxerui::composable]]
View PluginPanelRows(std::string slot, const PageData &data, State<std::string> key,
                     State<PluginOptions> options) {
    auto http = UseService<HttpClient>();
    auto busy = UseState(false);
    auto error = UseState(std::string{});
    auto tasks = UseTaskScope();
    const std::string credential = key;

    Views rows;
    for (const auto &panel : data.panels) {
        if (panel.slot != slot) {
            continue;
        }
        rows.Add(Row {
            Text(panel.title).With(Grow()),
            Button(tr({"Open", "打开"}))
                .With(Enabled(!busy))
                .OnClick([=] {
                    if (busy) {
                        return;
                    }
                    busy = true;
                    error = std::string{};
                    const std::string id = panel.id;
                    tasks.Launch([=]() -> Task<void> {
                        Reply reply = co_await send(*http, credential, HttpMethod::Get,
                                                    "/plugins");
                        busy = false;
                        if (!reply.reachable()) {
                            error = reply.transport_error;
                            co_return;
                        }
                        const PageData page = parsePage(4, reply.status, reply.body);
                        const auto found = std::ranges::find_if(
                            page.plugins, [&id](const Plugin &plugin) { return plugin.id == id; });
                        if (found == page.plugins.end() || !found->enabled ||
                            !found->error.empty()) {
                            // Disabled or broken: the panel would draw controls
                            // the gateway would refuse to act on.
                            error = tr({"This plugin is not available", "该插件当前不可用"});
                            co_return;
                        }
                        options = PluginOptions{.open = true, .id = found->id,
                                                .options = found->options};
                    });
                }),
        }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Center)));
    }
    if (rows.Size() == 0) {
        return View{};
    }
    return Column {
        SectionTitle(tr({"From installed plugins", "来自已安装插件"}), {}),
        std::move(rows),
        error->empty() ? View{} : ErrorText(error.Get()),
    }.With(Spacing(6.0F), CrossAlign(CrossAxisAlignment::Stretch));
}

// "What would this model name become?" — evaluated against the options text as
// it currently stands, including unsaved edits. Nothing here reaches the
// gateway: the rules are pure string rewrites.
[[huxerui::composable]]
View MappingPreviewRow(State<TextEditingValue> options) {
    auto probe = UseState(TextEditingValue::FromText(""));
    auto result = UseState(std::string{});
    auto failed = UseState(false);
    const auto evaluate = [=](const TextEditingValue &value) {
        std::string problem;
        const std::string mapped = previewMapping(value.text, options->text, problem);
        if (!problem.empty()) {
            failed = true;
            result = problem;
            return;
        }
        failed = false;
        result = mapped;
    };
    return Column {
        Row {
            TextField(probe)
                .Label(tr({"Preview a model name", "预览模型名"}))
                .Placeholder("gpt-4o")
                .With(Grow())
                .OnChanged([=](const TextEditingValue &value) {
                    probe = value;
                    if (!value.text.empty()) {
                        evaluate(value);
                    } else {
                        result = std::string{};
                    }
                }),
            Button(tr({"Preview", "预览"}))
                .With(Enabled(!probe->text.empty()))
                .OnClick([=] { evaluate(probe.Get()); }),
        }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Center)),
        result->empty() ? View{}
                        : failed.Get()
                              ? ErrorText(result.Get())
                              : Text(std::format("{} → {}", probe->text, result.Get())),
    }.With(Spacing(6.0F), CrossAlign(CrossAxisAlignment::Stretch));
}

[[huxerui::composable]]
View PluginOptionsCard(State<PluginOptions> editor, State<std::string> key,
                       std::function<void()> on_changed) {
    auto http = UseService<HttpClient>();
    auto busy = UseState(false);
    auto error = UseState(std::string{});
    auto tasks = UseTaskScope();
    const std::string credential = key;
    auto text = UseState(TextEditingValue::FromText(editor->options));

    return Card(Column {
        Text(std::format("{} · {}", tr({"Plugin options", "插件选项"}), editor->id),
             TextRole::Title),
        Text(tr({"The plugin's own settings, as JSON. An invalid object stays in the field.",
                 "插件自己的设置，JSON 形式。格式不合法时内容会留在输入框里。"}),
             TextRole::Label),
        TextField(text)
            .Label(tr({"Options", "选项"}))
            .LineLimits(TextFieldLineLimits::MultiLine(6, 14))
            .OnChanged([text](const TextEditingValue &value) { text = value; }),
        // A mapping rule set is impossible to read back as JSON: "does
        // gpt-4o-mini become what I think?" is the only question an operator
        // actually has, so the window answers it here, without saving.
        editor->id == "model-map" ? View{MappingPreviewRow(text)} : View{},
        error->empty() ? View{} : ErrorText(error.Get()),
        Row {
            Button(tr({"Cancel", "取消"})).OnClick([=] {
                if (!busy) {
                    editor.Update([](PluginOptions &state) { state.open = false; });
                }
            }),
            Button(busy ? tr({"Saving...", "保存中…"}) : tr({"Save", "保存"}))
                .With(Enabled(!busy))
                .OnClick([=] {
                    if (busy) {
                        return;
                    }
                    std::string problem;
                    const std::string body =
                        pluginOptionsRequest(editor->id, text->text, problem);
                    if (!problem.empty()) {
                        error = problem;
                        return;
                    }
                    busy = true;
                    error = std::string{};
                    tasks.Launch([=]() -> Task<void> {
                        Reply reply =
                            co_await send(*http, credential, HttpMethod::Post, "/plugins", body);
                        busy = false;
                        if (!reply.ok()) {
                            error = reply.reachable() ? formatSaveReply(reply.status, reply.body)
                                                      : reply.transport_error;
                            co_return;
                        }
                        editor.Update([](PluginOptions &state) { state.open = false; });
                        on_changed();
                    });
                }),
        }.With(Spacing(10.0F)),
    }.With(Spacing(12.0F), CrossAlign(CrossAxisAlignment::Stretch)));
}

// ── plugins: login, cancel, status ──────────────────────────────────────────

struct LoginFlow {
    bool open = false;
    std::string provider;
    std::string id;
    std::string url;
    std::string status;
    std::string error;
};

[[huxerui::composable]]
View LoginCard(State<LoginFlow> flow, State<std::string> key, std::function<void()> on_changed) {
    auto http = UseService<HttpClient>();
    auto callback = UseState(TextEditingValue::FromText(""));
    auto busy = UseState(false);
    auto tasks = UseTaskScope();
    const auto clipboard = UseApplication().Clipboard();
    const std::string credential = key;

    View status = Text(flow->status.empty() ? std::string{tr({"Waiting for the browser", "等待浏览器授权"})}
                                            : flow->status,
                       TextRole::Label);
    if (!flow->error.empty()) {
        status = ErrorText(flow->error);
    }

    return Card(Column {
        Text(std::format("{} · {}", tr({"Plugin login", "插件登录"}), flow->provider),
             TextRole::Title),
        Text(tr({"Open the address below, approve access, then paste the callback URL "
                 "the browser was sent to. Nothing is read from the gateway until then.",
                 "打开下面的地址并授权，然后粘贴浏览器跳转到的回调地址。在此之前不会向网关读取任何内容。"}),
             TextRole::Label),
        SelectionArea {
            Text(flow->url.empty() ? std::string{"—"} : flow->url, TextRole::Label),
        }.With(Padding(10.0F), Background(UseTheme().colors.surface_container), CornerRadius(6.0F)),
        Row {
            Button(tr({"Copy address", "复制地址"}))
                .With(Enabled(!flow->url.empty()))
                .OnClick([=] { clipboard->WriteText(flow->url); }),
        },
        TextField(callback).Label(tr({"Callback URL", "回调地址"})).OnChanged(
            [callback](const TextEditingValue &value) { callback = value; }),
        Row {
            Button(tr({"Close", "关闭"})).OnClick([=] {
                flow.Update([](LoginFlow &state) { state.open = false; });
            }),
            Button(busy ? tr({"Finishing...", "处理中…"}) : tr({"Complete", "完成"}))
                .With(Enabled(!busy && !flow->id.empty() && !callback->text.empty()))
                .OnClick([=] {
                    if (busy) {
                        return;
                    }
                    busy = true;
                    const std::string id = flow->id;
                    const std::string address = callback->text;
                    tasks.Launch([=]() -> Task<void> {
                        Reply reply = co_await send(*http, credential, HttpMethod::Post,
                                                    "/plugins/login/complete",
                                                    loginCompleteRequest(id, address));
                        busy = false;
                        const LoginReply parsed = parseLoginReply(reply.status, reply.body);
                        flow.Update([&](LoginFlow &state) {
                            state.status = parsed.status;
                            state.error = parsed.error;
                            if (parsed.error.empty()) {
                                state.open = false;
                            }
                        });
                        on_changed();
                    });
                }),
            Button(tr({"Cancel login", "取消登录"}))
                .With(Enabled(!busy && !flow->id.empty()))
                .OnClick([=] {
                    if (busy) {
                        return;
                    }
                    busy = true;
                    const std::string id = flow->id;
                    tasks.Launch([=]() -> Task<void> {
                        Reply reply = co_await send(*http, credential, HttpMethod::Post,
                                                    "/plugins/login/cancel",
                                                    loginCancelRequest(id));
                        busy = false;
                        const LoginReply parsed = parseLoginReply(reply.status, reply.body);
                        flow.Update([&](LoginFlow &state) {
                            state.status = parsed.status;
                            state.error = parsed.error;
                            if (parsed.error.empty()) {
                                state.open = false;
                            }
                        });
                        on_changed();
                    });
                }),
        }.With(Spacing(10.0F)),
    }.With(Spacing(12.0F), CrossAlign(CrossAxisAlignment::Stretch)));
}

// What one plugin action produced, kept beside the row so the result stays on
// screen after the request returns. `confirm` is set for an action the plugin
// marked POST: those change something upstream, and a read button that quietly
// spent a credit would be a surprise.
struct PluginActionRun {
    bool confirm = false;
    std::string key;
    std::string label;
    std::vector<Metric> values;
    std::string error;
};

[[huxerui::composable]]
View PluginRow(const Plugin &plugin, State<std::string> key, State<LoginFlow> flow,
               State<PluginOptions> options, std::function<void()> on_changed) {
    auto http = UseService<HttpClient>();
    auto busy = UseState(false);
    auto run = UseState(PluginActionRun{});
    auto tasks = UseTaskScope();
    const std::string credential = key;
    const bool can_login = !plugin.login.empty();

    std::string state = plugin.enabled ? tr({"enabled", "已启用"}) : tr({"disabled", "已停用"});
    if (!plugin.login_status.empty()) {
        state += " · " + plugin.login_status;
    }

    // One write at a time per row: a toggle and a remove fired together would
    // race on the same settings file, and the gateway serialises them anyway.
    const auto post = [=](std::string path, std::string body) {
        busy = true;
        tasks.Launch([=]() -> Task<void> {
            co_await send(*http, credential, HttpMethod::Post, std::move(path), std::move(body));
            busy = false;
            on_changed();
        });
    };

    const auto act = [=](PluginAction action) {
        if (busy) {
            return;
        }
        busy = true;
        run = PluginActionRun{.key = action.key, .label = action.label};
        tasks.Launch([=]() -> Task<void> {
            Reply reply = co_await send(*http, credential, HttpMethod::Post, "/plugins/action",
                                        pluginActionRequest(plugin.id, action.key));
            busy = false;
            std::string problem;
            std::vector<Metric> values =
                parsePluginActionReply(reply.status, reply.body, action, problem);
            run.Update([&](PluginActionRun &state) {
                state.values = std::move(values);
                state.error = reply.reachable() ? problem : reply.transport_error;
            });
        });
    };

    return Column {
        Row {
            Column {
                Text(plugin.id).LineLimit(1),
                Text(state, TextRole::Label),
                plugin.error.empty() ? View{} : ErrorText(plugin.error),
            }.With(Grow(), Spacing(2.0F), CrossAlign(CrossAxisAlignment::Stretch)),
            // Enabling is a settings write; disabling is refused while a relay
            // still uses the plugin, so the button says why it is unavailable.
            Switch(tr({"Enabled", "启用"}), plugin.enabled)
                .With(Enabled(!busy))
                .OnChanged([=](bool value) {
                    if (!busy && value != plugin.enabled) {
                        post("/plugins", pluginToggleRequest(plugin.id, value));
                    }
                }),
            Button(plugin.login_status == "connected" ? tr({"Reconnect", "重新登录"})
                                                      : tr({"Log in", "登录"}))
                .With(Enabled(!busy && can_login))
                .OnClick([=] {
                    if (busy || !can_login) {
                        return;
                    }
                    busy = true;
                    flow = LoginFlow{.open = true, .provider = plugin.id};
                    tasks.Launch([=]() -> Task<void> {
                        Reply reply = co_await send(*http, credential, HttpMethod::Post,
                                                    "/plugins/login/start",
                                                    loginStartRequest(plugin.id));
                        busy = false;
                        const LoginReply parsed = parseLoginReply(reply.status, reply.body);
                        flow.Update([&](LoginFlow &state) {
                            state.id = parsed.id;
                            state.url = parsed.url;
                            state.status = parsed.status;
                            state.error = parsed.error;
                            if (!parsed.error.empty()) {
                                state.open = true;
                            }
                        });
                    });
                }),
            Button(tr({"Options", "选项"})).OnClick([=] {
                options = PluginOptions{.open = true, .id = plugin.id, .options = plugin.options};
            }),
            Button(tr({"Remove", "卸载"}))
                .With(Enabled(!busy))
                .OnClick([=] { post("/plugins/remove", pluginRemoveRequest(plugin.id)); }),
        }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Center)),
        // The actions the plugin itself declares. A plugin that needs no UI has
        // none, and the row is then exactly what it was before.
        plugin.actions.empty()
            ? View{}
            : Row {
                  ForEach(plugin.actions, [=](const PluginAction &action) {
                      const bool armed = run->confirm && run->key == action.key;
                      return armed
                                 ? Button(tr({"Confirm", "确认"})).With(Enabled(!busy)).OnClick(
                                       [=] {
                                           run.Update([](PluginActionRun &state) {
                                               state.confirm = false;
                                           });
                                           act(action);
                                       })
                                 : Button(action.label).With(Enabled(!busy)).OnClick([=] {
                                       if (busy) {
                                           return;
                                       }
                                       if (action.method == "POST") {
                                           run = PluginActionRun{.confirm = true,
                                                                 .key = action.key,
                                                                 .label = action.label};
                                           return;
                                       }
                                       act(action);
                                   });
                  }),
              }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Center)),
        // Only the fields the action declared are drawn; a value the plugin
        // returned but did not name here stays out of the window on purpose.
        run->values.empty()
            ? View{}
            : Column {
                  ForEach(run->values, [](const Metric &value) {
                      return FactRow(value.label, value.value, false);
                  }),
              }.With(Spacing(2.0F), CrossAlign(CrossAxisAlignment::Stretch)),
        run->error.empty() ? View{} : ErrorText(run->error),
    }.With(Spacing(4.0F), CrossAlign(CrossAxisAlignment::Stretch));
}

// ── logs: filter bar + totals ──────────────────────────────────────────────

[[huxerui::composable]]
View LogFilters(State<std::string> query, State<std::string> outcome, LogTotals totals) {
    auto input = UseState(TextEditingValue::FromText(query.Get()));
    return Column {
        Row {
            TextField(input)
                .Label(tr({"Search", "搜索"}))
                .Placeholder(tr({"model, relay, request id, path", "模型、中转站、请求 ID、路径"}))
                .With(Grow())
                .OnChanged([=](const TextEditingValue &value) {
                    input = value;
                    query = value.text;
                }),
        }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Center)),
        Row {
            ForEach(std::vector<std::string>{"all", "cache", "failover", "errors"},
                    [=](const std::string &id) {
                        std::size_t position = 0;
                        for (std::size_t i = 0; i < outcomeIds.size(); ++i) {
                            if (outcomeIds[i] == id) {
                                position = i;
                            }
                        }
                        return Chip(tr(outcomes[position]), outcome.Get() == id)
                            .OnChanged([=](bool selected) {
                                if (selected) {
                                    outcome = id;
                                }
                            });
                    }),
        }.With(Spacing(8.0F)),
        Text(std::format("{} {} · {} {} · {} {} · {} {}",
                         totals.requests, tr({"requests", "请求"}), humanCount(totals.tokens),
                         tr({"tokens", "令牌"}), totals.cache_hits, tr({"cache hits", "缓存命中"}),
                         totals.failed, tr({"failed", "失败"})),
             TextRole::Label),
    }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Stretch));
}

// ── settings: draft rows, one save ────────────────────────────────────────
//
// A text row does not save on Enter. The key event reaches the field's own
// editor but not the `OnSubmitted` binding under this toolkit's X11 input
// path, so a submit-to-save row would silently drop the edit. The draft is held
// here instead and written by one explicit save, which is also what the web
// console does: nothing reaches the gateway until the operator asks.

using SettingDrafts = std::map<std::string, std::string>;

// Export writes the text to a scratch file first, because the save picker takes
// an existing local file rather than bytes. The scratch copy is what makes a
// cancel a no-op: nothing was ever written where the user pointed.
Task<void> exportLogs(std::shared_ptr<FilePicker> picker, File scratch,
                      std::string text, std::string name, std::string kind,
                      std::string extension, std::string content_type) {
    if (!co_await scratch.WriteStringAsync(std::move(text))) {
        co_return;
    }
    co_await picker->SaveFileAsync(
        scratch, SaveFileOptions{.suggested_name = name,
                                 .filter = {.name = kind,
                                            .extensions = {extension},
                                            .content_types = {content_type}}});
}

[[huxerui::composable]]
View ConfigDocumentCard(std::string document, State<std::string> key, State<bool> open,
                        std::function<void()> on_saved) {
    std::string initial_error;
    auto text = UseState(TextEditingValue::FromText(configImport(document, initial_error)));
    auto error = UseState(std::move(initial_error));
    auto busy = UseState(false);
    auto tasks = UseTaskScope();
    auto http = UseService<HttpClient>();
    const auto picker = UseService<FilePicker>();
    const auto clipboard = UseApplication().Clipboard();
    const File scratch = UseApplication().Directories().temporary_directory.Child("literouter-config.json");
    const std::string credential = key;
    return Card(Column {
        Text(tr({"Configuration JSON", "配置 JSON"}), TextRole::Title),
        Text(tr({"Import replaces this draft. Save replaces the gateway configuration. Blank keys keep stored secrets.",
                 "导入只替换草稿；保存才替换网关配置。空密钥保留服务端原值。"}), TextRole::Label),
        TextField(text).LineLimits(TextFieldLineLimits::MultiLine(10, 16))
            .OnChanged([=](const TextEditingValue &value) { text = value; }),
        error->empty() ? View{} : ErrorText(error.Get()),
        Row {
            Button(tr({"Import file", "导入文件"})).With(Enabled(!busy && picker->CanOpenFiles()))
                .OnClick([=] {
                    busy = true;
                    tasks.Launch([=]() -> Task<void> {
                        auto selected = co_await picker->OpenFileAsync(
                            FilePickerFilter{.name = "JSON", .extensions = {"json"},
                                             .content_types = {"application/json"}});
                        if (selected) {
                            auto content = co_await selected->ReadStringAsync();
                            if (content.Succeeded()) {
                                std::string problem;
                                const auto imported = configImport(content.Value(), problem);
                                error = problem;
                                if (problem.empty()) text = TextEditingValue::FromText(imported);
                            } else {
                                error = tr({"Could not read the file", "无法读取文件"});
                            }
                        }
                        busy = false;
                    });
                }),
            Button(tr({"Export file", "导出文件"})).With(Enabled(!busy && picker->CanSaveFiles()))
                .OnClick([=] {
                    busy = true;
                    const std::string content = text->text;
                    tasks.Launch([=]() -> Task<void> {
                        if (co_await scratch.WriteStringAsync(content)) {
                            co_await picker->SaveFileAsync(scratch,
                                SaveFileOptions{.suggested_name = "literouter-config.json",
                                    .filter = {.name = "JSON", .extensions = {"json"},
                                               .content_types = {"application/json"}}});
                        } else {
                            error = tr({"Could not write the file", "无法写入文件"});
                        }
                        busy = false;
                    });
                }),
            Button(tr({"Copy", "复制"}))
                .With(Enabled(!busy && clipboard->SupportsSynchronousText()))
                .OnClick([=] {
                    error = clipboard->WriteText(text->text) ? std::string{}
                        : std::string{tr({"Copy failed", "复制失败"})};
                }),
            Button(tr({"Cancel", "取消"})).With(Enabled(!busy)).OnClick([=] { open = false; }),
            Button(tr({"Save", "保存"})).With(Enabled(!busy)).OnClick([=] {
                std::string problem;
                const std::string content = configImport(text->text, problem);
                error = problem;
                if (!problem.empty()) return;
                busy = true;
                tasks.Launch([=]() -> Task<void> {
                    Reply reply = co_await saveConfig(*http, credential, content);
                    busy = false;
                    if (!reply.ok()) {
                        error = reply.reachable() ? formatSaveReply(reply.status, reply.body)
                                                  : reply.transport_error;
                        co_return;
                    }
                    open = false;
                    on_saved();
                });
            }),
        }.With(Spacing(10.0F)),
    }.With(Spacing(12.0F), CrossAlign(CrossAxisAlignment::Stretch)));
}

[[huxerui::composable]]
View SettingRow(const Setting &setting, State<PageData> data, State<SettingDrafts> drafts,
                State<std::string> key, std::function<void()> on_committed) {
    auto http = UseService<HttpClient>();
    auto busy = UseState(false);
    auto tasks = UseTaskScope();
    const std::string credential = key;

    // A switch and a segmented choice have no partial state to type into, so
    // they save at once. Only the text kinds accumulate a draft.
    const auto commitNow = [=](const std::string &value) {
        if (busy || value == setting.value) {
            return;
        }
        busy = true;
        const std::string field = setting.key;
        const std::string document = data->config_json;
        tasks.Launch([=]() -> Task<void> {
            std::string error;
            const std::string body = setSetting(document, field, value, error);
            if (!error.empty()) {
                busy = false;
                co_return;
            }
            Reply reply = co_await saveConfig(*http, credential, body);
            busy = false;
            if (reply.ok()) {
                on_committed();
            }
        });
    };

    auto field = UseState(TextEditingValue::FromText(setting.value));

    View control;
    bool labelled = false;
    if (setting.kind == "number" || setting.kind == "secret" || setting.kind == "text") {
        labelled = true;
        control = TextField(field)
                      .Label(setting.label)
                      .Secure(setting.kind == "secret")
                      .OnChanged([=](const TextEditingValue &value) {
                          field = value;
                          drafts.Update([&](SettingDrafts &state) {
                              if (value.text == setting.value) {
                                  state.erase(setting.key);
                              } else {
                                  state[setting.key] = value.text;
                              }
                          });
                      });
    } else if (setting.kind == "switch") {
        const bool on = setting.value == "true";
        control = Switch(tr({"Enabled", "启用"}), on).OnChanged(
            [=](bool value) { commitNow(value ? "true" : "false"); });
    } else {
        std::size_t selected = 0;
        std::vector<StringVariant> labels;
        for (std::size_t i = 0; i < setting.choices.size(); ++i) {
            labels.emplace_back(setting.choices[i]);
            if (setting.choices[i] == setting.value) {
                selected = i;
            }
        }
        const std::vector<std::string> choices = setting.choices;
        control = SegmentedButton(std::move(labels), selected).OnChanged([=](std::size_t index) {
            if (index < choices.size()) {
                commitNow(choices[index]);
            }
        });
    }

    // A TextField draws its own label; adding one above it prints the same word
    // twice. A Switch and a SegmentedButton carry no visible label of their own,
    // so those keep the outer row.
    const bool edited = drafts->contains(setting.key);
    return Column {
        labelled ? View{} : Text(setting.label, TextRole::Label),
        control,
        setting.hint.empty() && !edited
            ? View{}
            : Text(edited ? std::string{tr({"unsaved", "未保存"})} : setting.hint, TextRole::Label),
    }.With(Spacing(4.0F), CrossAlign(CrossAxisAlignment::Stretch));
}

// ── plugins: installed list, market, enable toggle, remove ─────────────────

[[huxerui::composable]]
View MarketRow(const MarketEntry &entry, State<std::string> key, std::function<void()> on_changed) {
    auto http = UseService<HttpClient>();
    auto busy = UseState(false);
    auto tasks = UseTaskScope();
    const std::string credential = key;

    return Row {
        Column {
            Text(entry.id).LineLimit(1),
            Text(std::format("{} · {} · {}", entry.kind, entry.version, entry.source),
                 TextRole::Label)
                .LineLimit(1).Overflow(TextOverflow::Ellipsis),
        }.With(Grow(), Spacing(2.0F), CrossAlign(CrossAxisAlignment::Stretch)),
        entry.installed
            ? View{Text(tr({"installed", "已安装"}), TextRole::Label)}
            : View{Button(busy ? tr({"Installing...", "安装中…"}) : tr({"Install", "安装"}))
                       .With(Enabled(!busy))
                       .OnClick([=] {
                           if (busy) {
                               return;
                           }
                           busy = true;
                           tasks.Launch([=]() -> Task<void> {
                               co_await send(*http, credential, HttpMethod::Post,
                                             "/plugins/market/install",
                                             marketInstallRequest(entry.id));
                               busy = false;
                               on_changed();
                           });
                       })},
    }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Center));
}

[[huxerui::composable]]
View PageView(std::size_t index, State<std::string> key) {
    auto data = UseState(PageData{});
    auto busy = UseState(true);
    auto revision = UseState(0);
    auto edit = UseState(ProviderEditor{});
    auto route_edit = UseState(RouteEditor{});
    auto cache_report = UseState(std::string{});
    auto config_open = UseState(false);
    auto logs_paused = UseState(false);
    auto install = UseState(PluginInstall{});
    auto options_edit = UseState(PluginOptions{});
    auto mapping = UseState(MappingPreview{});
    auto mapping_open = UseState(false);
    auto flow = UseState(LoginFlow{});
    auto query = UseState(std::string{});
    auto outcome = UseState(std::string{"all"});
    auto drafts = UseState(SettingDrafts{});
    auto saving = UseState(false);
    auto toast = UseToast();
    auto tasks = UseTaskScope();
    // Resolved during composition, not inside the coroutine: UseService reads the
    // composition context, which a resumed Task no longer has.
    const auto http = UseService<HttpClient>();
    const auto picker = UseService<FilePicker>();
    const std::string credential = key;
    const File export_directory = UseApplication().Directories().temporary_directory;

    Lifecycle(
        [=] {
            busy = true;
            auto job = tasks.Launch([=]() -> Task<void> {
                data = co_await loadPage(*http, credential, index);
                busy = false;
            });
            return [job] { job.Cancel(); };
        },
        index, revision, credential);

    // Cancel the timer and any in-flight read on pause, navigation or key change.
    // Poll in place so a refresh does not unmount the filter input or list.
    Lifecycle([=] {
        auto job = tasks.Launch([=]() -> Task<void> {
            if (index != 3 || logs_paused.Get()) co_return;
            while (true) {
                co_await Delay(std::chrono::seconds(3));
                PageData fresh = co_await loadPage(*http, credential, index);
                if (!busy.Get()) data = std::move(fresh);
            }
        });
        return [job] { job.Cancel(); };
    }, index, credential, logs_paused.Get());

    const auto refresh = [revision] { ++revision; };
    const auto saved = [=] {
        toast.Show(tr({"Saved", "已保存"}));
        ++revision;
    };

    // Every edited row is written by one document, so the gateway sees a single
    // consistent config instead of a sequence of half-applied ones.
    const auto saveDrafts = [=] {
        if (saving || drafts->empty()) {
            return;
        }
        saving = true;
        const std::string document = data->config_json;
        const SettingDrafts pending = drafts.Get();
        tasks.Launch([=]() -> Task<void> {
            std::string body = document;
            for (const auto &[field, value] : pending) {
                std::string error;
                body = setSetting(body, field, value, error);
                if (!error.empty()) {
                    saving = false;
                    toast.Show(error);
                    co_return;
                }
            }
            Reply reply = co_await saveConfig(*http, credential, body);
            saving = false;
            if (reply.ok()) {
                drafts = SettingDrafts{};
                toast.Show(tr({"Saved", "已保存"}));
                ++revision;
            } else {
                toast.Show(reply.reachable() ? std::format("{} · {}", reply.status, reply.body)
                                             : reply.transport_error);
            }
        });
    };

    View body = Busy(tr({"Loading...", "加载中…"}));
    if (!busy && !data->error.empty()) {
        body = ErrorText(std::format("{} · {}", tr({"Gateway unavailable", "无法连接网关"}),
                                     data->error));
    } else if (!busy && (data->status == 401 || data->status == 403)) {
        body = KeyPrompt(key, refresh, tr({"The gateway asks for the key configured in server.api_key.",
                                           "网关要求 server.api_key 中配置的密钥。"}));
    } else if (!busy && !data->valid) {
        body = ErrorText(std::format("{} (HTTP {})", tr({"Unexpected gateway response", "网关响应异常"}),
                                     data->status));
    } else if (!busy) {
        if (index == 0) {
            body = OverviewPage(data.Get());
        } else if (index == 1) {
            body = Column {
                Row {
                    Text(std::format("{} {}", data->providers.size(),
                                     tr({"relays", "个中转站"})),
                         TextRole::Label)
                        .With(Grow()),
                    Button(tr({"Add relay", "新增中转站"})).OnClick([=] {
                        edit = ProviderEditor{.open = true, .creating = true};
                    }),
                }.With(CrossAlign(CrossAxisAlignment::Center)),
                // Relays a plugin offers to create. They are seeded into the
                // same editor a hand-written relay uses, so there is one form
                // and one save path; the plugin only supplies the defaults.
                data->presets.empty()
                    ? View{}
                    : Column {
                          Text(tr({"From a plugin", "从插件添加"}), TextRole::Label),
                          Row {
                              ForEach(data->presets, [=](const ProviderPreset &preset) {
                                  return Button(preset.name).OnClick([=] {
                                      edit = ProviderEditor{
                                          .open = true,
                                          .creating = true,
                                          .seed = presetProvider(preset, data->providers)};
                                  });
                              }),
                          }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Center)),
                      }.With(Spacing(6.0F), CrossAlign(CrossAxisAlignment::Stretch)),
                PluginPanelRows("providers", data.Get(), key, options_edit),
                data->providers.empty()
                    ? View{Text(tr({"No relays configured", "还没有配置中转站"}))}
                    : ScrollView {
                          Column {
                              ForEach(data->providers, [=](const Provider &provider) {
                                  const auto position =
                                      static_cast<std::size_t>(&provider - data->providers.data());
                                  return ProviderRow(provider, position, data.Get(), key, edit,
                                                     saved)
                                      .Key(provider.id);
                              }),
                          }.With(Spacing(14.0F), CrossAlign(CrossAxisAlignment::Stretch)),
                      }.With(ScrollBar(), Grow()),
            }.With(Spacing(12.0F), Grow(), CrossAlign(CrossAxisAlignment::Stretch));
        } else if (index == 2) {
            body = Column {
                Row {
                    Text(std::format("{} {}", data->routes.size(), tr({"routes", "条路由"})),
                         TextRole::Label)
                        .With(Grow()),
                    Button(tr({"Preview mapping", "预览映射"}))
                        .With(Enabled(!data->providers.empty()))
                        .OnClick([=] {
                            mapping = buildMappingPreview(data->providers, data->routes);
                            mapping_open = true;
                        }),
                    Button(tr({"Add route", "新增路由"}))
                        .With(Enabled(!data->providers.empty()))
                        .OnClick([=] {
                            route_edit = RouteEditor{.open = true, .creating = true};
                        }),
                }.With(CrossAlign(CrossAxisAlignment::Center)),
                PluginPanelRows("routes", data.Get(), key, options_edit),
                data->routes.empty()
                    ? View{Text(tr({"No routes yet", "还没有路由"}))}
                    : View{ScrollView {
                          Column {
                              ForEach(data->routes, [=](const Route &route) {
                                  const auto position = static_cast<std::size_t>(
                                      &route - data->routes.data());
                                  return RouteRow(route, position, data.Get(), key, route_edit,
                                                  saved)
                                      .Key(route.model);
                              }),
                          }.With(Spacing(12.0F), CrossAlign(CrossAxisAlignment::Stretch)),
                      }.With(ScrollBar(), Grow())},
            }.With(Spacing(12.0F), Grow(), CrossAlign(CrossAxisAlignment::Stretch));
        } else if (index == 3) {
            const std::vector<LogLine> visible =
                filterLogs(data->logs, query.Get(), "all", "all", outcome.Get());
            body = Column {
                LogFilters(query, outcome, logTotals(visible)),
                // Export writes what is on screen, not the whole ring: a filter
                // is the operator's question, and answering a different one in
                // the file would be a lie about what was asked.
                Row {
                    Button(tr({"Export CSV", "导出 CSV"}))
                        .With(Enabled(!visible.empty() && picker->CanSaveFiles()))
                        .OnClick([=] {
                            tasks.Launch([=]() -> Task<void> {
                                co_await exportLogs(picker, export_directory.Child("literouter-logs.csv"),
                                                    logsCsv(visible), "literouter-logs.csv", "CSV",
                                                    "csv", "text/csv");
                            });
                        }),
                    Button(tr({"Export JSON", "导出 JSON"}))
                        .With(Enabled(!visible.empty() && picker->CanSaveFiles()))
                        .OnClick([=] {
                            tasks.Launch([=]() -> Task<void> {
                                co_await exportLogs(picker, export_directory.Child("literouter-logs.json"),
                                                    logsJson(visible), "literouter-logs.json", "JSON",
                                                    "json", "application/json");
                            });
                        }),
                    // Clearing drops what this window holds and moves the read
                    // cursor forward. The gateway's ring keeps its entries: the
                    // console cannot erase the record an operator is looking at.
                    Button(tr({"Clear view", "清空视图"})).OnClick([=] {
                        logs_paused = true;
                        data.Update([](PageData &state) { state.logs.clear(); });
                    }),
                    Button(logs_paused.Get() ? tr({"Resume", "继续刷新"}) : tr({"Pause", "暂停刷新"}))
                        .OnClick([=] { logs_paused = !logs_paused.Get(); }),
                }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Center)),
                Divider(),
                visible.empty()
                    ? View{Text(tr({"No entries match", "没有匹配的记录"}))}
                    : View{ScrollView {
                          Column {
                              ForEach(visible, [](const LogLine &line) {
                                  return LogRow(line);
                              }),
                          }.With(Spacing(6.0F), CrossAlign(CrossAxisAlignment::Stretch)),
                      }.With(ScrollBar(), Grow())},
            }.With(Spacing(10.0F), Grow(), CrossAlign(CrossAxisAlignment::Stretch));
        } else if (index == 4) {
            body = ScrollView {
                Column {
                    Row {
                        Text(std::format("{} {}", data->plugins.size(),
                                         tr({"plugins", "个插件"})),
                             TextRole::Label)
                            .With(Grow()),
                        Button(tr({"Install plugin", "安装插件"})).OnClick([=] {
                            install = PluginInstall{.open = true};
                        }),
                        // Re-reading the directory is what picks up a plugin
                        // copied in by hand. It is a write only in the sense
                        // that the gateway re-parses the folder.
                        Button(tr({"Reload", "重新加载"})).OnClick([=] {
                            if (busy) {
                                return;
                            }
                            busy = true;
                            tasks.Launch([=]() -> Task<void> {
                                co_await send(*http, credential, HttpMethod::Post,
                                              "/plugins/reload");
                                busy = false;
                                saved();
                            });
                        }),
                    }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Center)),
                    data->plugins.empty()
                        ? View{Text(tr({"No plugins", "没有插件"}))}
                        : Column {
                              ForEach(data->plugins, [=](const Plugin &plugin) {
                                  return PluginRow(plugin, key, flow, options_edit, saved)
                                      .Key(plugin.id);
                              }),
                          }.With(Spacing(14.0F), CrossAlign(CrossAxisAlignment::Stretch)),
                    Divider(),
                    Text(tr({"Plugin market", "插件市场"}), TextRole::Title),
                    data->market.empty()
                        ? View{Text(tr({"The market is empty or unavailable",
                                        "市场为空或不可用"}))}
                        : Column {
                              ForEach(data->market, [=](const MarketEntry &entry) {
                                  return MarketRow(entry, key, saved).Key(entry.id);
                              }),
                          }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Stretch)),
                }.With(Spacing(14.0F), CrossAlign(CrossAxisAlignment::Stretch)),
            }.With(ScrollBar(), Grow());
        } else {
            // Settings are grouped by the label the row carries, so the page
            // reads as sections without a second table of group order.
            Views groups;
            std::vector<std::string> order;
            for (const auto &setting : data->settings) {
                if (std::ranges::find(order, setting.group) == order.end()) {
                    order.push_back(setting.group);
                }
            }
            for (const auto &group : order) {
                Views rows;
                for (const auto &setting : data->settings) {
                    if (setting.group == group) {
                        rows.Add(SettingRow(setting, data, drafts, key, saved).Key(setting.key));
                    }
                }
                groups.Add(Column {
                    Text(group, TextRole::Title),
                    std::move(rows),
                }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Stretch)));
            }
            const std::size_t pending = drafts->size();
            body = Column {
                ScrollView {
                    Column {
                        PluginPanelRows("settings", data.Get(), key, options_edit),
                        std::move(groups),
                        // The response cache is the one setting with an action
                        // rather than a value: dropping it is how an operator
                        // tests whether a relay actually answered.
                        Column {
                            Text(tr({"Response cache", "响应缓存"}), TextRole::Title),
                            Text(tr({"Clearing drops every cached answer. The next request "
                                     "for the same prompt reaches the relay again.",
                                     "清空会丢弃所有已缓存的回答，下一次相同提示词会重新请求中转站。"}),
                                 TextRole::Label),
                            Row {
                                Button(tr({"Clear cache", "清空缓存"}))
                                    .With(Enabled(!busy))
                                    .OnClick([=] {
                                        busy = true;
                                        cache_report = std::string{};
                                        tasks.Launch([=]() -> Task<void> {
                                            Reply reply = co_await send(*http, credential,
                                                                        HttpMethod::Post,
                                                                        "/cache/clear");
                                            busy = false;
                                            const CacheReply parsed =
                                                parseCacheReply(reply.status, reply.body);
                                            cache_report =
                                                parsed.error.empty()
                                                    ? std::format("{} {}",
                                                                  tr({"cleared", "已清空"}),
                                                                  parsed.cleared)
                                                    : parsed.error;
                                        });
                                    }),
                                cache_report->empty()
                                    ? View{}
                                    : Text(cache_report.Get(), TextRole::Label),
                            }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Center)),
                        }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Stretch)),
                    }.With(Spacing(20.0F), CrossAlign(CrossAxisAlignment::Stretch)),
                }.With(ScrollBar(), Grow()),
                pending == 0 ? View{}
                             : Row {
                                   Text(std::format("{} · {}", tr({"unsaved", "未保存"}), pending),
                                        TextRole::Label)
                                       .With(Grow()),
                                   Button(tr({"Discard", "放弃"})).OnClick([=] {
                                       drafts = SettingDrafts{};
                                       ++revision;
                                   }),
                                   Button(saving ? tr({"Saving...", "保存中…"})
                                                 : tr({"Save", "保存"}))
                                       .With(Enabled(!saving))
                                       .OnClick(saveDrafts),
                               }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Center)),
            }.With(Spacing(14.0F), Grow(), CrossAlign(CrossAxisAlignment::Stretch));
        }
    }

    const std::string title = tr(pages[index]);
    return Column {
        Row {
            Text(title, TextRole::Title).With(Grow()),
            index == 5 ? View{Button(tr({"Configuration JSON", "配置 JSON"}))
                .With(Enabled(!busy && drafts->empty()))
                .OnClick([=] { config_open = true; })} : View{},
            Button(tr({"Refresh", "刷新"})).With(Enabled(!busy)).OnClick(refresh),
        }.With(CrossAlign(CrossAxisAlignment::Center)),
        Divider(),
        body,
    }
        .With(Padding(20.0F), Spacing(16.0F), Grow(), CrossAlign(CrossAxisAlignment::Stretch))
        .With(Dialog{
            .visible = config_open.Get(),
            .content = [=]() -> View {
                return ConfigDocumentCard(data->config_json, key, config_open, saved);
            },
            .on_dismiss_request = [=] { config_open = false; },
        })
        .With(Dialog{
            .visible = edit.Get().open &&
                       (edit->creating || edit->index < data->providers.size()),
            .content = [=]() -> View {
                if (!edit->creating && edit->index >= data->providers.size()) {
                    return View{};
                }
                return EditProviderCard(edit->index, edit->creating, data.Get(), key, edit, saved);
            },
            .on_dismiss_request = [=] {
                edit.Update([](ProviderEditor &state) { state.open = false; });
            },
        })
        .With(Dialog{
            .visible = route_edit.Get().open &&
                       (route_edit->creating || route_edit->index < data->routes.size()),
            .content = [=]() -> View {
                if (!route_edit->creating && route_edit->index >= data->routes.size()) {
                    return View{};
                }
                return EditRouteCard(route_edit->index, route_edit->creating, data.Get(), key,
                                     route_edit, saved);
            },
            .on_dismiss_request = [=] {
                route_edit.Update([](RouteEditor &state) { state.open = false; });
            },
        })
        .With(Dialog{
            .visible = install.Get().open,
            .content = [=]() -> View { return PluginInstallCard(install, key, saved); },
            .on_dismiss_request = [=] {
                install.Update([](PluginInstall &state) { state.open = false; });
            },
        })
        .With(Dialog{
            .visible = options_edit.Get().open,
            .content = [=]() -> View { return PluginOptionsCard(options_edit, key, saved); },
            .on_dismiss_request = [=] {
                options_edit.Update([](PluginOptions &state) { state.open = false; });
            },
        })
        .With(Dialog{
            .visible = mapping_open.Get(),
            .content = [=]() -> View { return MappingCard(data.Get(), key, mapping, mapping_open, saved); },
            .on_dismiss_request = [=] { mapping_open = false; },
        })
        .With(Dialog{
            .visible = flow.Get().open,
            .content = [=]() -> View { return LoginCard(flow, key, refresh); },
            .on_dismiss_request = [=] { flow.Update([](LoginFlow &state) { state.open = false; }); },
        });
}

// ── application shell: tray, window lifetime, exit ──────────────────────────
//
// Three behaviours, and the reason each one is not the obvious default:
//
//   * Closing the window hides it when a tray icon exists. The window is a view
//     of a gateway that keeps serving; making the close button stop the
//     listener would turn a UI gesture into a network outage for every client
//     already pointed at it.
//   * Without a tray there is nowhere to hide to, so closing closes. A window
//     that vanished with no icon and no process would look like a crash.
//   * Quitting stops only a gateway this process started. Attaching to one
//     somebody else started and then killing it on exit is how a desktop app
//     takes down a service it does not own.
struct ShellModel {
    std::optional<WindowHandle> window;

    void ShowWindow() const {
        if (!window) return;
        window->Show();
        window->Activate();
    }
};

void InstallShell(ApplicationContext &context) {
    auto model = std::make_shared<ShellModel>();
    context.Provide(model);
    const ApplicationHandle application = UseApplication();
    const SystemTrayHandle tray = application.SystemTray();
    tray.OnActivate([model] { model->ShowWindow(); });
    // The icon is embedded rather than read from disk: a tray icon is the one
    // thing that has to work on a fresh checkout, where no resource step has run
    // and no file sits beside the binary. An invalid payload is caught rather
    // than thrown because a bad icon must not abort startup — the window still
    // works, and the close button falls back to closing.
    try {
        Bytes icon;
        icon.reserve(kTrayIconPng.size());
        for (const unsigned char value : kTrayIconPng) {
            icon.push_back(static_cast<std::byte>(value));
        }
        tray.Show(ImageAsset::FromEncoded(std::move(icon)),
                  {.tooltip = "literouter",
                   .menu =
                       {
                           MenuItem(tr({"Show window", "显示窗口"}), [model] { model->ShowWindow(); }),
                           MenuSection{},
                           MenuItem(tr({"Quit", "退出"}),
                                    [application] { application.Quit(); }),
                       }});
    } catch (const std::exception &error) {
        std::fprintf(stderr, "literouter-desktop: no tray icon: %s\n", error.what());
    }
}

[[huxerui::composable]]
View Console() {
    auto selected = UseState<std::size_t>(0);
    auto key = UseState(std::string{});
    const ThemeSpec &theme = UseTheme();
    const ApplicationHandle application = UseApplication();
    const WindowHandle window = UseWindow();
    const auto model = UseService<ShellModel>();
    const bool tray_available = application.SystemTray().IsAvailable();

    // The tray handler has no composition context, so the handle it needs is
    // published here for the lifetime of this window and cleared on unmount.
    Lifecycle([model, window] {
        model->window = window;
        return [model] { model->window.reset(); };
    });

    // Close hides instead of quitting, but only while there is an icon to come
    // back from. Without one, hiding would leave a running process with no
    // window, no icon and no way to reach either — indistinguishable from a
    // crash. Returning false lets the platform close for real, which stops the
    // gateway this process started.
    window.OnCloseRequest(
        [window, tray_available] {
            if (!tray_available) {
                return false;
            }
            window.Hide();
            return true;
        },
        tray_available);

    // `--quiet` is what a login entry passes: start in the tray without
    // stealing focus from whatever the user is doing. It is ignored when there
    // is no tray, because the window is then the only thing to show.
    Lifecycle(
        [window, tray_available] {
            if (tray_available && last_args.quiet) {
                window.Hide();
            }
        },
        tray_available);

    std::vector<NavigationItem> items;
    for (const auto label : pages) {
        items.emplace_back(tr(label));
    }

    // The address shown is the one actually bound, so `--serve --port 0` reports
    // the kernel's choice rather than the zero it was asked for.
    const std::string address = consoleUrl(options.https, options.port);
    // Whether this window owns the listener decides what Quit does, so it is
    // stated rather than inferred from the address.
    const Label role = options.serving ? Label{"hosting the gateway", "正在托管网关"}
                                       : Label{"attached to a gateway", "连接到已有网关"};

    View footer = Column {
        Button(tr(autostartLabel(autostart_state)))
            .OnClick([] {
                if (autostart_state == AutostartState::Enabled) {
                    autostart_state = disableAutostart().state;
                } else {
                    autostart_state = enableAutostart(autostartArguments(last_args)).state;
                }
            })
            .With(Enabled(autostart_state != AutostartState::Unsupported)),
        Button(tr({"Forget key", "清除密钥"}))
            .With(Enabled(!key->empty()))
            .OnClick([key] { key = std::string{}; }),
    }.With(Spacing(8.0F));

    return Row {
        Column {
            Text("literouter", TextRole::Title),
            Text(address, TextRole::Label),
            Text(tr(role), TextRole::Label).With(Foreground(theme.colors.on_surface_variant)),
            NavigationPane(std::move(items), selected, true)
                .OnChanged([selected](std::size_t index) { selected = index; }),
            Spacer().With(Grow(1.0F)),
            std::move(footer),
        }
            .With(Frame{.width = 208.0F}, Padding(12.0F), Spacing(10.0F),
                  Background(theme.colors.surface_container_low)),
        PageView(selected, key).Key(selected.Get()),
    }.With(CrossAlign(CrossAxisAlignment::Stretch), Background(theme.colors.surface));
}

View App() {
    return FlatTheme {Console()};
}

const Application application{
    App,
    {.window = {.title = "literouter", .initial_size = {980.0F, 660.0F},
                .minimum_size = Size{680.0F, 420.0F}},
     .show_debug_overlay = false,
     .application_hooks = {InstallShell}}};

} // namespace

// Returns an exit code, or -1 to mean "now run the window". Actions that must
// work on a machine with no display — --help, --autostart-status, a listener
// that cannot bind — finish here instead of opening a window nobody can see.
export int configureDesktop(int argc, char **argv) {
    std::vector<std::string> rest;
    rest.reserve(static_cast<std::size_t>(argc > 0 ? argc - 1 : 0));
    for (int i = 1; i < argc; ++i) rest.emplace_back(argv[i]);
    const DesktopArgs args = parseDesktopArgs(rest);
    last_args = args;

    if (!args.error.empty()) {
        std::fprintf(stderr, "literouter-desktop: %s", args.error.c_str());
        std::fputs(kUsage.data(), stderr);
        return 2;
    }
    if (args.help) {
        std::fputs(kUsage.data(), stdout);
        return 0;
    }

    setExecutablePath(literouter::pathFromUtf8(argv[0]));
    // Set before the defaults are resolved, so `--config` and `--state-dir`
    // reach the same resolution the CLI uses and a login entry reproduces the
    // paths it was created with.
    if (!args.config_path.empty()) setPathEnvironment("LITEROUTER_CONFIG", args.config_path);
    if (!args.state_dir.empty()) setPathEnvironment("LITEROUTER_STATE_DIR", args.state_dir);
    const std::filesystem::path config_path = literouter::defaultConfigPath();
    const std::filesystem::path state_dir = literouter::defaultStateDir();

    // Decided before a port is bound: asking "is autostart on?" must work while
    // another instance holds the port.
    if (args.autostart_status) {
        const AutostartStatus status = queryAutostart();
        std::printf("%s\n", tr(autostartLabel(status.state)));
        if (!status.path.empty()) std::printf("%s\n", status.path.c_str());
        if (!status.message.empty()) std::fprintf(stderr, "literouter: %s\n", status.message.c_str());
        return status.state == AutostartState::Unsupported ? 1 : 0;
    }
    if (args.autostart || args.no_autostart) {
        const AutostartStatus status =
            args.autostart ? enableAutostart(autostartArguments(args)) : disableAutostart();
        std::printf("%s: %s\n", tr(autostartLabel(status.state)), status.path.c_str());
        if (!status.message.empty()) std::fprintf(stderr, "literouter: %s\n", status.message.c_str());
        if (status.state == AutostartState::Unsupported) return 1;
        // Falls through: setting autostart is a one-time action, and the user who
        // typed it expects the application to come up afterwards.
    }
    autostart_state = queryAutostart().state;

    options.https = args.https;
    options.port = args.port;
    if (!args.serve) {
        return -1;
    }

    // ── host the gateway ──────────────────────────────────────────────────
    auto store = literouter::ConfigStore::loadOrSeed(config_path);
    if (!store) {
        std::fprintf(stderr, "literouter: %s\n", store.error().c_str());
        return 1;
    }
    literouter::AppConfig config = store->config();
    // `--port` is an override for this run only, exactly as the CLI's flag is:
    // it must reach the listener, not just the address the window prints. The
    // flag was parsed and then dropped, so `--serve --port 0` probed the
    // configured port and refused to start beside a live instance.
    if (args.port_given) {
        config.server.port = args.port;
    }
    if (const auto validation = literouter::validate(config); !validation.ok()) {
        std::fprintf(stderr, "literouter: %s\n", validation.summary().c_str());
        return 1;
    }
    if (!store->existsOnDisk()) {
        if (const auto saved = store->save(); !saved) {
            std::fprintf(stderr, "literouter: %s\n", saved.error().c_str());
            return 1;
        }
    }

    auto hosted = std::make_unique<Gateway>();
    hosted->server = std::make_unique<literouter::ProxyServer>();
    hosted->server->setConfigPath(literouter::pathToUtf8(config_path));
    if (const auto started = hosted->server->start(config); !started) {
        std::fprintf(stderr, "literouter: %s\n", started.error().c_str());
        return 1;
    }
    // The bound port, not the requested one: with `--port 0` the kernel chose,
    // and only the server knows which.
    options.port = hosted->server->boundPort();
    options.serving = true;
    gateway = std::move(hosted);
    return -1;
}

export void shutdownDesktop() {
    // Runs after RunApplication returns, so the listener outlives every window
    // and a reload of the window never sees a closed port.
    gateway.reset();
}

