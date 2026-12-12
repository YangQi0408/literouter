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

export module gale.desktop;
import std;
import huxerui;
import gale.core;

using namespace huxerui;
using namespace lrdesktop;

namespace {

struct Options {
    int port = 8787;
    bool https = false;
    // True when this process started the gateway, which is the only case in
    // which exiting may stop it. An attached window leaves the listener alone.
    bool serving = false;
    bool auto_check_updates = true;
};

Options options;

// ── built-in self-update runtime ────────────────────────────────────────────
//
// Network checks and downloads run on a short-lived worker thread (never on the
// UI thread) and publish plain snapshots behind a mutex so HuxerUI only mutates
// State<T> from its own event loop.
struct UpdateSnapshot {
    bool checking = false;
    bool installing = false;
    bool checked = false;
    bool applied = false;
    bool restart_required = false;
    std::uint64_t downloaded = 0;
    std::uint64_t total = 0;
    gale::UpdateInfo info;
    std::string staged_path;
    std::string status_message;
    std::string error;
    std::uint64_t generation = 0;
};

struct UpdateRuntime {
    std::mutex mutex;
    UpdateSnapshot state;

    UpdateSnapshot snapshot() {
        std::scoped_lock lock{mutex};
        return state;
    }

    bool busy() {
        std::scoped_lock lock{mutex};
        return state.checking || state.installing;
    }
};

struct UpdatePreferences {
    bool china_mirror = false;
    std::string channel = "every";
    std::string source = "auto";
    std::string mirror;
};

void launchUpdateCheck(std::shared_ptr<UpdateRuntime> runtime, bool silent,
                       UpdatePreferences prefs = {}) {
    {
        std::scoped_lock lock{runtime->mutex};
        if (runtime->state.checking || runtime->state.installing) {
            return;
        }
        runtime->state.checking = true;
        if (!silent) {
            runtime->state.error.clear();
            runtime->state.status_message.clear();
        }
        ++runtime->state.generation;
    }
    std::thread([runtime = std::move(runtime), silent, prefs = std::move(prefs)] {
        gale::UpdateCheckOptions opts;
        opts.kind = gale::UpdateChannelKind::Desktop;
        opts.china_mirror = prefs.china_mirror;
        opts.channel = prefs.channel.empty() ? "every" : prefs.channel;
        opts.source = prefs.source.empty() ? "auto" : prefs.source;
        opts.mirror = prefs.mirror;
        auto result = gale::checkForUpdate(opts);
        std::scoped_lock lock{runtime->mutex};
        runtime->state.checking = false;
        if (result) {
            runtime->state.checked = true;
            runtime->state.info = std::move(*result);
            runtime->state.error.clear();
        } else if (!silent) {
            runtime->state.error = result.error();
        }
        ++runtime->state.generation;
    }).detach();
}

void launchUpdateInstall(std::shared_ptr<UpdateRuntime> runtime,
                         gale::UpdateInfo info,
                         std::filesystem::path executable,
                         std::vector<std::string> relaunch_args,
                         std::string mirror_prefix = {}) {
    {
        std::scoped_lock lock{runtime->mutex};
        if (runtime->state.checking || runtime->state.installing) {
            return;
        }
        runtime->state.installing = true;
        runtime->state.applied = false;
        runtime->state.restart_required = false;
        runtime->state.downloaded = 0;
        runtime->state.total = info.asset.size;
        runtime->state.staged_path.clear();
        runtime->state.status_message.clear();
        runtime->state.error.clear();
        ++runtime->state.generation;
    }
    std::thread([runtime = std::move(runtime), info = std::move(info),
                 executable = std::move(executable),
                 relaunch_args = std::move(relaunch_args),
                 mirror_prefix = std::move(mirror_prefix)] {
        const std::filesystem::path download_dir = gale::defaultStateDir() / "updates";
        auto downloaded = gale::downloadAndVerifyUpdate(
            info, download_dir,
            [&runtime](std::uint64_t done, std::uint64_t total) {
                std::scoped_lock lock{runtime->mutex};
                runtime->state.downloaded = done;
                if (total > 0) {
                    runtime->state.total = total;
                }
                ++runtime->state.generation;
            },
            300, mirror_prefix);
        if (!downloaded) {
            std::scoped_lock lock{runtime->mutex};
            runtime->state.installing = false;
            runtime->state.error = downloaded.error();
            ++runtime->state.generation;
            return;
        }
        auto applied = gale::applyDesktopUpdate(
            downloaded->file_path, executable, relaunch_args, true);
        std::scoped_lock lock{runtime->mutex};
        runtime->state.installing = false;
        if (!applied) {
            runtime->state.error = applied.error();
            runtime->state.staged_path = gale::pathToUtf8(downloaded->file_path);
        } else {
            runtime->state.applied = applied->applied;
            runtime->state.restart_required = applied->restart_required;
            runtime->state.staged_path = gale::pathToUtf8(applied->staged_path);
            runtime->state.status_message = applied->message;
            if (!applied->applied) {
                runtime->state.error.clear();
            }
        }
        ++runtime->state.generation;
    }).detach();
}

// The gateway this process hosts, or nothing when the window attached to one
// somebody else started. Held in a unique_ptr so a failed start leaves no
// half-constructed server behind, and released after RunApplication returns so
// the listener outlives every window.
struct Gateway {
    std::unique_ptr<gale::ProxyServer> server;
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
    return consoleUrl(options.https, options.port, "/__gale");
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
    bool ok() const { return reachable() && status >= 200 && status < 300; }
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
    HttpResponse response = std::move(result.Value());
    reply.status = response.StatusCode();
    auto text = co_await response.ReadStringAsync();
    if (!text.Succeeded()) {
        reply.transport_error = text.Error().message;
        co_return reply;
    }
    reply.body = std::move(text.Value());
    co_return reply;
}

Task<Reply> probe(HttpClient &http, std::string key, std::string id) {
    return send(http, std::move(key), HttpMethod::Post, "/probe", probeRequest(id));
}

// Named for the caller, not for the endpoint: `/probe` takes a whole provider
// config, so a relay that has never been saved can be probed from the editor.
Task<Reply> probeProvider(HttpClient &http, std::string key, std::string id) {
    return probe(http, std::move(key), std::move(id));
}

// A draft that is not in the config yet. `/probe` accepts the provider object
// itself, which is what lets the editor check credentials before writing a
// config file.
Task<Reply> probeDraft(HttpClient &http, std::string key, std::string body) {
    return send(http, std::move(key), HttpMethod::Post, "/probe", std::move(body));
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
    if (page == 0 && out.status == 200) {
        // The overview names the models a client can ask for, which only
        // `/v1/models` knows. `/status` is telemetry; merging the two here keeps
        // the page on one paint and one snapshot per read.
        Reply models = co_await send(http, credential, HttpMethod::Get, "/v1/models");
        if (models.reachable() && models.status == 200) {
            out.overview.models_available = detail::parseModels(models.status, models.body);
            out.overview.available_models.clear();
            for (const auto &row : out.overview.models_available) {
                out.overview.available_models.push_back(row.id);
            }
        }
    }
    if (page == 4 && out.status == 200) {
        Reply market = co_await send(http, credential, HttpMethod::Get, "/plugins/market");
        if (market.reachable()) {
            out.market = parseMarket(market.status, market.body, out.plugins);
        }
    }
    if (page == 5 && out.status == 200) {
        // The settings cache card needs the live entry count. `/status` is the
        // existing telemetry endpoint; no admin API is added for one number.
        Reply live = co_await send(http, credential, HttpMethod::Get, "/status");
        if (live.reachable()) {
            out.overview = parsePage(0, live.status, live.body).overview;
        }
    }
    co_return out;
}

Task<Reply> saveConfig(HttpClient &http, std::string key, std::string document) {
    return send(http, std::move(key), HttpMethod::Put, "/config", putBody(document));
}

// ── design system ───────────────────────────────────────────────────────────
//
// Material 3 tonal workbench: harmonious Cobalt-Indigo palette, four-tier
// surface elevation, soft hairline outline_variant borders, five-level
// typography, five-level button emphasis (Filled / Tonal / Outlined / Text /
// Danger), and clean Outlined text inputs + pill SearchBar controls.

bool darkMode = false;

Color withAlpha(Color color, float alpha) {
    color.alpha = alpha;
    return color;
}

Color outlineSubtle(const ThemeSpec &theme) {
    return withAlpha(theme.colors.outline, theme.brightness == ThemeBrightness::Dark ? 0.52F : 0.58F);
}

ThemeSpec md3(bool dark) {
    ThemeSpec theme = dark ? MaterialDarkThemeSpec() : MaterialLightThemeSpec();
    if (dark) {
        theme.colors.primary = Color::Rgb(183, 196, 255);
        theme.colors.on_primary = Color::Rgb(19, 34, 96);
        theme.colors.primary_container = Color::Rgb(42, 62, 138);
        theme.colors.on_primary_container = Color::Rgb(221, 226, 255);
        theme.colors.secondary = Color::Rgb(189, 197, 218);
        theme.colors.on_secondary = Color::Rgb(36, 42, 60);
        theme.colors.secondary_container = Color::Rgb(46, 52, 69);
        theme.colors.on_secondary_container = Color::Rgb(221, 226, 244);
        theme.colors.tertiary_container = Color::Rgb(75, 51, 90);
        theme.colors.on_tertiary_container = Color::Rgb(237, 220, 247);
        theme.colors.background = Color::Rgb(17, 19, 25);
        theme.colors.surface = Color::Rgb(17, 19, 25);
        theme.colors.surface_container_low = Color::Rgb(25, 28, 36);
        theme.colors.surface_container = Color::Rgb(30, 34, 43);
        theme.colors.surface_container_high = Color::Rgb(39, 43, 55);
        theme.colors.surface_container_highest = Color::Rgb(48, 53, 68);
        theme.colors.on_surface = Color::Rgb(229, 231, 239);
        theme.colors.on_surface_variant = Color::Rgb(173, 179, 196);
        theme.colors.outline = Color::Rgb(68, 74, 92);
        theme.colors.inverse_surface = Color::Rgb(229, 231, 239);
        theme.colors.inverse_on_surface = Color::Rgb(25, 28, 36);
        theme.colors.error = Color::Rgb(255, 180, 171);
        theme.colors.scrim = Color::Rgb(0, 0, 0, 0.56F);
    } else {
        theme.colors.primary = Color::Rgb(59, 91, 219);
        theme.colors.on_primary = Color::White();
        theme.colors.primary_container = Color::Rgb(221, 226, 255);
        theme.colors.on_primary_container = Color::Rgb(16, 28, 79);
        theme.colors.secondary = Color::Rgb(87, 94, 113);
        theme.colors.on_secondary = Color::White();
        theme.colors.secondary_container = Color::Rgb(220, 226, 244);
        theme.colors.on_secondary_container = Color::Rgb(21, 27, 44);
        theme.colors.tertiary_container = Color::Rgb(237, 220, 247);
        theme.colors.on_tertiary_container = Color::Rgb(48, 25, 62);
        theme.colors.background = Color::Rgb(245, 246, 251);
        theme.colors.surface = Color::Rgb(245, 246, 251);
        theme.colors.surface_container_low = Color::Rgb(253, 253, 255);
        theme.colors.surface_container = Color::Rgb(239, 241, 248);
        theme.colors.surface_container_high = Color::Rgb(232, 235, 244);
        theme.colors.surface_container_highest = Color::Rgb(224, 228, 239);
        theme.colors.on_surface = Color::Rgb(25, 28, 36);
        theme.colors.on_surface_variant = Color::Rgb(70, 74, 88);
        theme.colors.outline = Color::Rgb(198, 202, 216);
        theme.colors.inverse_surface = Color::Rgb(42, 46, 57);
        theme.colors.inverse_on_surface = Color::Rgb(245, 246, 251);
        theme.colors.error = Color::Rgb(186, 26, 26);
        theme.colors.scrim = Color::Rgb(0, 0, 0, 0.36F);
    }
    theme.shapes = {.extra_small = 6.0F, .small = 10.0F, .medium = 12.0F, .large = 16.0F,
                    .extra_large = 24.0F, .full = 10000.0F};
    theme.typography = {.body_large = 15.0F, .body_medium = 14.0F, .body_small = 12.0F,
                        .label_large = 13.5F, .title_large = 20.0F, .headline_small = 24.0F,
                        .family = FontFamily::System()};
    theme.spacing = {.extra_small = 4.0F, .small = 8.0F, .medium = 14.0F, .large = 20.0F,
                     .extra_large = 28.0F};
    theme.elevation = {.low = 1.0F, .medium = 2.0F, .high = 4.0F};
    return theme;
}

Indication md3Indication(Color color, const ThemeSpec &theme) {
    Color hover = color;
    hover.alpha *= 0.08F;
    Color press = color;
    press.alpha *= 0.12F;
    return {
        .hover = IndicationLayer{
            .fill = hover,
            .enter = TweenSpec{.duration = theme.motion.fast, .easing = Easing::EaseOut},
            .exit = TweenSpec{.duration = theme.motion.normal, .easing = Easing::EaseOut},
        },
        .ripple = RippleEffect{
            .color = press,
            .expansion = TweenSpec{.duration = theme.motion.slow, .easing = Easing::Linear},
            .fade_out = TweenSpec{.duration = theme.motion.normal, .easing = Easing::Linear},
        },
    };
}

ThemeDefinition md3Definition(bool dark) {
    const ThemeSpec theme = md3(dark);
    ThemeDefinition def = MaterialThemeDefinition(theme);
    const Color soft_outline = outlineSubtle(theme);
    Color disabled_bg = theme.colors.on_surface;
    disabled_bg.alpha *= 0.10F;
    Color disabled_fg = theme.colors.on_surface;
    disabled_fg.alpha *= 0.38F;

    ButtonStyle primary_btn;
    primary_btn.background = theme.colors.primary;
    primary_btn.label_style = TextStyle{
        Font::FromFamily(theme.typography.family, 13.5F).WithWeight(FontWeight::Medium),
        theme.colors.on_primary};
    primary_btn.disabled_background = disabled_bg;
    primary_btn.disabled_label = disabled_fg;
    primary_btn.padding = EdgeInsets::Symmetric(18.0F, 8.0F);
    primary_btn.minimum_width = 0.0F;
    primary_btn.minimum_height = 36.0F;
    primary_btn.corner_radii = CornerRadii{20.0F};
    primary_btn.indication = md3Indication(theme.colors.on_primary, theme);
    def.Set(primary_btn);

    IconButtonStyle ico_btn = IconButtonStyle::Default();
    ico_btn.foreground = theme.colors.on_surface_variant;
    ico_btn.disabled_foreground = disabled_fg;
    ico_btn.icon_size = 24.0F;
    ico_btn.minimum_interactive_size = 40.0F;
    ico_btn.state_layer_size = 36.0F;
    ico_btn.corner_radius = 18.0F;
    ico_btn.indication = md3Indication(theme.colors.on_surface_variant, theme);
    def.Set(ico_btn);

    TextFieldStyle tf = TextFieldStyle::Default();
    tf.variant = TextFieldVariant::Outlined;
    tf.outlined.background = theme.colors.surface_container_low;
    tf.outlined.disabled_background = withAlpha(theme.colors.on_surface, 0.04F);
    tf.outlined.border = soft_outline;
    tf.outlined.hovered_border = theme.colors.on_surface_variant;
    tf.outlined.focused_border = theme.colors.primary;
    tf.outlined.disabled_border = withAlpha(theme.colors.on_surface, 0.12F);
    tf.outlined.corner_radii = CornerRadii{10.0F};
    tf.outlined.minimum_height = 42.0F;
    tf.filled.background = theme.colors.surface_container;
    tf.filled.border = soft_outline;
    tf.filled.hovered_border = theme.colors.on_surface_variant;
    tf.filled.focused_border = theme.colors.primary;
    tf.filled.corner_radii = CornerRadii::Top(10.0F);
    tf.filled.minimum_height = 42.0F;
    tf.text_style = TextStyle{Font::FromFamily(theme.typography.family, 14.0F),
                              theme.colors.on_surface};
    tf.label_style = TextStyle{Font::FromFamily(theme.typography.family, 13.5F),
                               theme.colors.on_surface_variant};
    tf.floating_label_style = TextStyle{Font::FromFamily(theme.typography.family, 12.0F),
                                        theme.colors.on_surface_variant};
    tf.placeholder_style = TextStyle{Font::FromFamily(theme.typography.family, 13.5F),
                                     theme.colors.on_surface_variant};
    tf.disabled_text = disabled_fg;
    tf.disabled_label = disabled_fg;
    tf.error_label = theme.colors.error;
    tf.disabled_placeholder = disabled_fg;
    tf.disabled_supporting_text = disabled_fg;
    tf.leading_icon = theme.colors.on_surface_variant;
    tf.focused_leading_icon = theme.colors.on_surface_variant;
    tf.disabled_leading_icon = disabled_fg;
    tf.error_leading_icon = theme.colors.error;
    tf.trailing_icon = theme.colors.on_surface_variant;
    tf.focused_trailing_icon = theme.colors.on_surface_variant;
    tf.disabled_trailing_icon = disabled_fg;
    tf.error_trailing_icon = theme.colors.error;
    tf.padding = EdgeInsets::Symmetric(12.0F, 9.0F);
    tf.leading_icon_size = 24.0F;
    tf.trailing_icon_size = 24.0F;
    tf.focused_label = theme.colors.primary;
    tf.caret = theme.colors.primary;
    tf.error_caret = theme.colors.error;
    tf.composition = theme.colors.primary;
    tf.validation_error = theme.colors.error;
    tf.validation_text_style =
        TextStyle{Font::FromFamily(theme.typography.family, 12.0F), theme.colors.error};
    tf.selection = withAlpha(theme.colors.primary, 0.28F);
    def.Set(tf);

    SelectStyle sel = SelectStyle::Default();
    sel.background = theme.colors.surface_container_low;
    sel.foreground = theme.colors.on_surface;
    sel.border = Border{soft_outline, 1.0F};
    sel.indicator = theme.colors.on_surface_variant;
    sel.popup_background = theme.colors.surface_container_high;
    sel.active_item_background = withAlpha(theme.colors.primary, 0.08F);
    sel.selected_item_background = withAlpha(theme.colors.primary, 0.14F);
    sel.validation_error = theme.colors.error;
    sel.validation_text_style =
        TextStyle{Font::FromFamily(theme.typography.family, 12.0F), theme.colors.error};
    sel.corner_radii = CornerRadii{10.0F};
    sel.popup_corner_radii = CornerRadii{12.0F};
    sel.minimum_height = 42.0F;
    sel.minimum_item_height = 38.0F;
    sel.trigger_padding = EdgeInsets::Symmetric(12.0F, 8.0F);
    sel.item_padding = EdgeInsets::Symmetric(12.0F, 8.0F);
    sel.indication = md3Indication(theme.colors.on_surface, theme);
    sel.item_indication = md3Indication(theme.colors.on_surface, theme);
    def.Set(sel);

    ProgressBarStyle pb = ProgressBarStyle::Default();
    pb.height = 6.0F;
    pb.corner_radius = 3.0F;
    pb.track_color = theme.colors.surface_container_highest;
    pb.indicator_color = theme.colors.primary;
    pb.track_gap = 0.0F;
    pb.stop_indicator_size = 0.0F;
    def.Set(pb);

    TabsStyle tabs = TabsStyle::Default();
    tabs.background = Color::Transparent();
    tabs.label_style = TextStyle{
        Font::FromFamily(theme.typography.family, 13.5F).WithWeight(FontWeight::Medium),
        theme.colors.on_surface_variant};
    tabs.selected_label = theme.colors.primary;
    tabs.disabled_label = disabled_fg;
    tabs.indicator = theme.colors.primary;
    tabs.indicator_sizing = TabIndicatorSizing::Content;
    tabs.indicator_min_width = 32.0F;
    tabs.indicator_height = 3.0F;
    tabs.indicator_corner_radius = 2.0F;
    tabs.divider_color = soft_outline;
    tabs.divider_height = 1.0F;
    tabs.minimum_height = 44.0F;
    tabs.expand_items = true;
    tabs.indicator_animation_duration = 0.06;
    tabs.indication = md3Indication(theme.colors.primary, theme);
    def.Set(tabs);

    SegmentedButtonStyle seg = SegmentedButtonStyle::Default();
    seg.background = Color::Transparent();
    seg.selected_background = theme.colors.secondary_container;
    seg.label_style = TextStyle{Font::FromFamily(theme.typography.family, 13.0F),
                                theme.colors.on_surface_variant};
    seg.selected_label = theme.colors.on_secondary_container;
    seg.border = Border{soft_outline, 1.0F};
    seg.selected_border = Border{soft_outline, 1.0F};
    seg.padding = EdgeInsets::Symmetric(14.0F, 7.0F);
    seg.minimum_height = 36.0F;
    seg.corner_radii = CornerRadii{18.0F};
    seg.indication = md3Indication(theme.colors.on_surface, theme);
    seg.selected_indication = md3Indication(theme.colors.on_secondary_container, theme);
    def.Set(seg);

    ChipStyle chip = ChipStyle::Default();
    chip.background = Color::Transparent();
    chip.selected_background = theme.colors.secondary_container;
    chip.label_style = TextStyle{Font::FromFamily(theme.typography.family, 12.5F),
                                 theme.colors.on_surface_variant};
    chip.selected_label = theme.colors.on_secondary_container;
    chip.disabled_background = Color::Transparent();
    chip.disabled_selected_background = disabled_bg;
    chip.disabled_label = disabled_fg;
    chip.disabled_selected_label = disabled_fg;
    chip.border = Border{soft_outline, 1.0F};
    chip.selected_border = std::nullopt;
    chip.disabled_border = Border{withAlpha(theme.colors.on_surface, 0.12F), 1.0F};
    chip.padding = EdgeInsets::Symmetric(12.0F, 5.0F);
    chip.minimum_height = 30.0F;
    chip.corner_radii = CornerRadii{15.0F};
    chip.indication = md3Indication(theme.colors.on_surface_variant, theme);
    chip.selected_indication = md3Indication(theme.colors.on_secondary_container, theme);
    def.Set(chip);

    NavigationPaneStyle nav = NavigationPaneStyle::Default();
    nav.background = theme.colors.surface_container_low;
    nav.label_style = TextStyle{
        Font::FromFamily(theme.typography.family, 13.5F).WithWeight(FontWeight::Medium),
        theme.colors.on_surface_variant};
    nav.selected_content = theme.colors.on_primary_container;
    nav.disabled_content = disabled_fg;
    nav.indicator = theme.colors.primary_container;
    nav.item_margin = EdgeInsets::Symmetric(0.0F, 2.0F);
    nav.item_padding = EdgeInsets::Symmetric(14.0F, 0.0F);
    nav.expanded_min_width = 196.0F;
    nav.item_height = 44.0F;
    nav.icon_size = 24.0F;
    nav.icon_spacing = 10.0F;
    nav.indicator_corner_radius = theme.shapes.full;
    nav.indication = md3Indication(theme.colors.on_primary_container, theme);
    def.Set(nav);

    return def;
}

// A status colour pair. The theme has no slot for these, so they are derived
// from its brightness: the same roles, restated for each mode.
struct Tone {
    Color fg;
    Color bg;
};

enum class ToneRole { Ok, Warn, Error, Info };

Tone toneOf(const ThemeSpec &theme, ToneRole role) {
    const bool dark = theme.brightness == ThemeBrightness::Dark;
    switch (role) {
        case ToneRole::Ok:
            return dark ? Tone{Color::Rgb(110, 231, 183), Color::Rgb(17, 56, 43)}
                        : Tone{Color::Rgb(4, 120, 87), Color::Rgb(220, 252, 231)};
        case ToneRole::Warn:
            return dark ? Tone{Color::Rgb(252, 211, 77), Color::Rgb(59, 41, 14)}
                        : Tone{Color::Rgb(180, 83, 9), Color::Rgb(254, 243, 199)};
        case ToneRole::Error:
            return dark ? Tone{Color::Rgb(253, 164, 175), Color::Rgb(67, 22, 32)}
                        : Tone{Color::Rgb(190, 18, 60), Color::Rgb(255, 228, 230)};
        case ToneRole::Info:
        default:
            return dark ? Tone{Color::Rgb(199, 210, 254), Color::Rgb(37, 47, 92)}
                        : Tone{Color::Rgb(59, 91, 219), Color::Rgb(221, 226, 255)};
    }
}

// ── icons ───────────────────────────────────────────────────────────────────
//
// One 24dp line family, recorded once per process. The strokes are white and
// every use tints them, because a VectorAsset bakes its brush at creation time
// and a theme switch would otherwise leave the icons the old colour.

enum class Ico {
    Logo, Overview, Providers, Routes, Logs, Plugins, Settings, Refresh, Copy, Check, Plus, Edit,
    Trash, Probe, Search, Pause, Play, Download, Upload, Key, Eye, EyeOff, Sun, Moon, Globe, Power,
    Sliders, ExternalLink, ChevronDown, ChevronRight, ChevronLeft, ArrowUp, ArrowDown, ArrowRight,
    Sparkles, Alert, Info, Database, Activity, Shield, X, Count,
};

void circleAt(Path &path, float cx, float cy, float r) {
    path.MoveTo({cx + r, cy})
        .ArcTo({r, r}, 0.0F, ArcSize::Large, ArcDirection::Clockwise, {cx - r, cy})
        .ArcTo({r, r}, 0.0F, ArcSize::Large, ArcDirection::Clockwise, {cx + r, cy});
}

void dotAt(Path &path, float x, float y) {
    circleAt(path, x, y, 0.85F);
}

const std::function<void(Path &)> &shape(Ico which) {
    static const std::array<std::function<void(Path &)>, 42> all = [] {
        std::array<std::function<void(Path &)>, 42> out{};
        out[static_cast<std::size_t>(Ico::Logo)] = [](Path &p) {
            p.MoveTo({12.0F, 3.5F}).LineTo({19.5F, 7.8F}).LineTo({19.5F, 16.2F})
                .LineTo({12.0F, 20.5F}).LineTo({4.5F, 16.2F}).LineTo({4.5F, 7.8F}).Close();
            p.MoveTo({12.0F, 12.0F}).LineTo({12.0F, 20.2F});
            p.MoveTo({4.8F, 8.0F}).LineTo({12.0F, 12.0F}).LineTo({19.2F, 8.0F});
        };
        out[static_cast<std::size_t>(Ico::Overview)] = [](Path &p) {
            p.MoveTo({4.0F, 4.0F}).LineTo({10.5F, 4.0F}).LineTo({10.5F, 10.5F}).LineTo({4.0F, 10.5F}).Close();
            p.MoveTo({13.5F, 4.0F}).LineTo({20.0F, 4.0F}).LineTo({20.0F, 10.5F}).LineTo({13.5F, 10.5F}).Close();
            p.MoveTo({4.0F, 13.5F}).LineTo({10.5F, 13.5F}).LineTo({10.5F, 20.0F}).LineTo({4.0F, 20.0F}).Close();
            p.MoveTo({13.5F, 13.5F}).LineTo({20.0F, 13.5F}).LineTo({20.0F, 20.0F}).LineTo({13.5F, 20.0F}).Close();
        };
        out[static_cast<std::size_t>(Ico::Providers)] = [](Path &p) {
            p.MoveTo({4.0F, 4.5F}).LineTo({20.0F, 4.5F}).LineTo({20.0F, 10.0F}).LineTo({4.0F, 10.0F}).Close();
            p.MoveTo({4.0F, 14.0F}).LineTo({20.0F, 14.0F}).LineTo({20.0F, 19.5F}).LineTo({4.0F, 19.5F}).Close();
            p.MoveTo({7.5F, 7.25F}).LineTo({9.5F, 7.25F});
            p.MoveTo({7.5F, 16.75F}).LineTo({9.5F, 16.75F});
        };
        out[static_cast<std::size_t>(Ico::Routes)] = [](Path &p) {
            p.MoveTo({7.0F, 7.2F}).LineTo({7.0F, 16.8F});
            circleAt(p, 7.0F, 5.2F, 2.0F);
            circleAt(p, 7.0F, 18.8F, 2.0F);
            circleAt(p, 17.5F, 6.2F, 2.0F);
            p.MoveTo({7.0F, 15.0F}).QuadraticTo({17.5F, 14.5F}, {17.5F, 8.2F});
        };
        out[static_cast<std::size_t>(Ico::Logs)] = [](Path &p) {
            p.MoveTo({5.0F, 3.5F}).LineTo({19.0F, 3.5F}).LineTo({19.0F, 20.5F}).LineTo({5.0F, 20.5F}).Close();
            p.MoveTo({8.5F, 8.5F}).LineTo({15.5F, 8.5F});
            p.MoveTo({8.5F, 12.5F}).LineTo({15.5F, 12.5F});
            p.MoveTo({8.5F, 16.5F}).LineTo({12.5F, 16.5F});
        };
        out[static_cast<std::size_t>(Ico::Plugins)] = [](Path &p) {
            p.MoveTo({9.0F, 3.5F}).LineTo({9.0F, 9.0F}).MoveTo({15.0F, 3.5F}).LineTo({15.0F, 9.0F})
                .MoveTo({6.0F, 9.0F}).LineTo({18.0F, 9.0F}).LineTo({18.0F, 14.5F})
                .QuadraticTo({18.0F, 20.5F}, {12.0F, 20.5F}).QuadraticTo({6.0F, 20.5F}, {6.0F, 14.5F})
                .Close();
        };
        out[static_cast<std::size_t>(Ico::Settings)] = [](Path &p) {
            p.MoveTo({4.0F, 7.5F}).LineTo({7.0F, 7.5F}).MoveTo({11.0F, 7.5F}).LineTo({20.0F, 7.5F});
            circleAt(p, 9.0F, 7.5F, 2.0F);
            p.MoveTo({4.0F, 16.5F}).LineTo({13.0F, 16.5F}).MoveTo({17.0F, 16.5F}).LineTo({20.0F, 16.5F});
            circleAt(p, 15.0F, 16.5F, 2.0F);
        };
        out[static_cast<std::size_t>(Ico::Refresh)] = [](Path &p) {
            p.MoveTo({20.0F, 12.0F}).ArcTo({8.0F, 8.0F}, 0.0F, ArcSize::Large,
                                            ArcDirection::Clockwise, {4.0F, 12.0F});
            p.MoveTo({4.0F, 12.0F}).LineTo({4.0F, 6.5F}).MoveTo({4.0F, 12.0F}).LineTo({9.5F, 12.0F});
        };
        out[static_cast<std::size_t>(Ico::Copy)] = [](Path &p) {
            p.MoveTo({9.0F, 9.0F}).LineTo({19.0F, 9.0F}).LineTo({19.0F, 20.0F}).LineTo({9.0F, 20.0F}).Close();
            p.MoveTo({15.0F, 9.0F}).LineTo({15.0F, 4.0F}).LineTo({5.0F, 4.0F}).LineTo({5.0F, 15.0F})
                .LineTo({9.0F, 15.0F});
        };
        out[static_cast<std::size_t>(Ico::Check)] = [](Path &p) {
            p.MoveTo({4.5F, 12.5F}).LineTo({9.5F, 17.5F}).LineTo({19.5F, 6.5F});
        };
        out[static_cast<std::size_t>(Ico::Plus)] = [](Path &p) {
            p.MoveTo({12.0F, 5.0F}).LineTo({12.0F, 19.0F}).MoveTo({5.0F, 12.0F}).LineTo({19.0F, 12.0F});
        };
        out[static_cast<std::size_t>(Ico::Edit)] = [](Path &p) {
            p.MoveTo({4.0F, 20.0F}).LineTo({4.0F, 15.5F}).LineTo({15.5F, 4.0F}).LineTo({20.0F, 8.5F})
                .LineTo({8.5F, 20.0F}).Close();
        };
        out[static_cast<std::size_t>(Ico::Trash)] = [](Path &p) {
            p.MoveTo({4.0F, 7.0F}).LineTo({20.0F, 7.0F}).MoveTo({9.0F, 7.0F}).LineTo({9.0F, 4.0F})
                .LineTo({15.0F, 4.0F}).LineTo({15.0F, 7.0F});
            p.MoveTo({6.0F, 7.0F}).LineTo({7.0F, 20.0F}).LineTo({17.0F, 20.0F}).LineTo({18.0F, 7.0F});
        };
        out[static_cast<std::size_t>(Ico::Probe)] = [](Path &p) {
            p.MoveTo({12.0F, 3.0F}).LineTo({12.0F, 8.0F}).MoveTo({12.0F, 16.0F}).LineTo({12.0F, 21.0F})
                .MoveTo({3.0F, 12.0F}).LineTo({8.0F, 12.0F}).MoveTo({16.0F, 12.0F}).LineTo({21.0F, 12.0F});
            p.MoveTo({16.0F, 8.0F}).LineTo({16.0F, 16.0F}).LineTo({8.0F, 16.0F}).LineTo({8.0F, 8.0F}).Close();
        };
        out[static_cast<std::size_t>(Ico::Search)] = [](Path &p) {
            p.MoveTo({17.0F, 10.5F}).ArcTo({7.0F, 7.0F}, 0.0F, ArcSize::Large,
                                            ArcDirection::Clockwise, {3.0F, 10.5F});
            p.MoveTo({3.0F, 10.5F}).ArcTo({7.0F, 7.0F}, 0.0F, ArcSize::Large,
                                           ArcDirection::Clockwise, {17.0F, 10.5F});
            p.MoveTo({15.5F, 15.5F}).LineTo({21.0F, 21.0F});
        };
        out[static_cast<std::size_t>(Ico::Pause)] = [](Path &p) {
            p.MoveTo({9.0F, 5.0F}).LineTo({9.0F, 19.0F}).MoveTo({15.0F, 5.0F}).LineTo({15.0F, 19.0F});
        };
        out[static_cast<std::size_t>(Ico::Play)] = [](Path &p) {
            p.MoveTo({7.0F, 4.5F}).LineTo({19.0F, 12.0F}).LineTo({7.0F, 19.5F}).Close();
        };
        out[static_cast<std::size_t>(Ico::Download)] = [](Path &p) {
            p.MoveTo({12.0F, 3.5F}).LineTo({12.0F, 15.0F}).MoveTo({7.5F, 10.5F}).LineTo({12.0F, 15.0F})
                .LineTo({16.5F, 10.5F});
            p.MoveTo({4.0F, 20.0F}).LineTo({20.0F, 20.0F});
        };
        out[static_cast<std::size_t>(Ico::Upload)] = [](Path &p) {
            p.MoveTo({12.0F, 15.0F}).LineTo({12.0F, 3.5F}).MoveTo({7.5F, 8.0F}).LineTo({12.0F, 3.5F})
                .LineTo({16.5F, 8.0F});
            p.MoveTo({4.0F, 20.0F}).LineTo({20.0F, 20.0F});
        };
        out[static_cast<std::size_t>(Ico::Key)] = [](Path &p) {
            p.MoveTo({14.0F, 10.0F}).ArcTo({4.0F, 4.0F}, 0.0F, ArcSize::Large,
                                            ArcDirection::Clockwise, {6.0F, 10.0F});
            p.MoveTo({6.0F, 10.0F}).ArcTo({4.0F, 4.0F}, 0.0F, ArcSize::Large,
                                           ArcDirection::Clockwise, {14.0F, 10.0F});
            p.MoveTo({13.0F, 13.0F}).LineTo({20.5F, 20.5F}).MoveTo({17.5F, 17.5F}).LineTo({15.5F, 19.5F});
        };
        out[static_cast<std::size_t>(Ico::Eye)] = [](Path &p) {
            p.MoveTo({2.5F, 12.0F}).QuadraticTo({12.0F, 3.5F}, {21.5F, 12.0F})
                .QuadraticTo({12.0F, 20.5F}, {2.5F, 12.0F}).Close();
            dotAt(p, 12.0F, 12.0F);
        };
        out[static_cast<std::size_t>(Ico::EyeOff)] = [](Path &p) {
            p.MoveTo({3.0F, 12.0F}).QuadraticTo({12.0F, 4.5F}, {21.0F, 12.0F});
            p.MoveTo({3.5F, 20.5F}).LineTo({20.5F, 3.5F});
        };
        out[static_cast<std::size_t>(Ico::Sun)] = [](Path &p) {
            p.MoveTo({17.0F, 12.0F}).ArcTo({5.0F, 5.0F}, 0.0F, ArcSize::Large,
                                            ArcDirection::Clockwise, {7.0F, 12.0F});
            p.MoveTo({7.0F, 12.0F}).ArcTo({5.0F, 5.0F}, 0.0F, ArcSize::Large,
                                           ArcDirection::Clockwise, {17.0F, 12.0F});
            p.MoveTo({12.0F, 2.5F}).LineTo({12.0F, 5.0F}).MoveTo({12.0F, 19.0F}).LineTo({12.0F, 21.5F})
                .MoveTo({2.5F, 12.0F}).LineTo({5.0F, 12.0F}).MoveTo({19.0F, 12.0F}).LineTo({21.5F, 12.0F});
        };
        out[static_cast<std::size_t>(Ico::Moon)] = [](Path &p) {
            p.MoveTo({20.0F, 14.5F}).QuadraticTo({9.5F, 20.0F}, {4.5F, 9.5F})
                .QuadraticTo({9.0F, 4.0F}, {13.0F, 4.0F}).QuadraticTo({9.5F, 11.0F}, {20.0F, 14.5F})
                .Close();
        };
        out[static_cast<std::size_t>(Ico::Globe)] = [](Path &p) {
            p.MoveTo({20.0F, 12.0F}).ArcTo({8.0F, 8.0F}, 0.0F, ArcSize::Large,
                                            ArcDirection::Clockwise, {4.0F, 12.0F});
            p.MoveTo({4.0F, 12.0F}).ArcTo({8.0F, 8.0F}, 0.0F, ArcSize::Large,
                                           ArcDirection::Clockwise, {20.0F, 12.0F});
            p.MoveTo({12.0F, 4.0F}).QuadraticTo({6.5F, 12.0F}, {12.0F, 20.0F})
                .QuadraticTo({17.5F, 12.0F}, {12.0F, 4.0F});
            p.MoveTo({4.5F, 12.0F}).LineTo({19.5F, 12.0F});
        };
        out[static_cast<std::size_t>(Ico::Power)] = [](Path &p) {
            p.MoveTo({17.3F, 7.7F})
                .ArcTo({7.5F, 7.5F}, 0.0F, ArcSize::Large, ArcDirection::Clockwise, {6.7F, 7.7F});
            p.MoveTo({12.0F, 3.0F}).LineTo({12.0F, 11.5F});
        };
        out[static_cast<std::size_t>(Ico::Sliders)] = [](Path &p) {
            p.MoveTo({5.5F, 4.0F}).LineTo({5.5F, 7.0F}).MoveTo({5.5F, 11.0F}).LineTo({5.5F, 20.0F});
            circleAt(p, 5.5F, 9.0F, 2.0F);
            p.MoveTo({12.0F, 4.0F}).LineTo({12.0F, 13.0F}).MoveTo({12.0F, 17.0F}).LineTo({12.0F, 20.0F});
            circleAt(p, 12.0F, 15.0F, 2.0F);
            p.MoveTo({18.5F, 4.0F}).LineTo({18.5F, 6.5F}).MoveTo({18.5F, 10.5F}).LineTo({18.5F, 20.0F});
            circleAt(p, 18.5F, 8.5F, 2.0F);
        };
        out[static_cast<std::size_t>(Ico::ExternalLink)] = [](Path &p) {
            p.MoveTo({13.0F, 4.0F}).LineTo({20.0F, 4.0F}).LineTo({20.0F, 11.0F});
            p.MoveTo({20.0F, 4.0F}).LineTo({11.0F, 13.0F});
            p.MoveTo({18.0F, 14.5F}).LineTo({18.0F, 20.0F}).LineTo({4.0F, 20.0F}).LineTo({4.0F, 6.0F})
                .LineTo({9.5F, 6.0F});
        };
        out[static_cast<std::size_t>(Ico::ChevronDown)] = [](Path &p) {
            p.MoveTo({6.0F, 9.5F}).LineTo({12.0F, 15.5F}).LineTo({18.0F, 9.5F});
        };
        out[static_cast<std::size_t>(Ico::ChevronRight)] = [](Path &p) {
            p.MoveTo({9.5F, 6.0F}).LineTo({15.5F, 12.0F}).LineTo({9.5F, 18.0F});
        };
        out[static_cast<std::size_t>(Ico::ChevronLeft)] = [](Path &p) {
            p.MoveTo({14.5F, 6.0F}).LineTo({8.5F, 12.0F}).LineTo({14.5F, 18.0F});
        };
        out[static_cast<std::size_t>(Ico::ArrowUp)] = [](Path &p) {
            p.MoveTo({12.0F, 19.0F}).LineTo({12.0F, 5.0F}).MoveTo({6.0F, 11.0F}).LineTo({12.0F, 5.0F})
                .LineTo({18.0F, 11.0F});
        };
        out[static_cast<std::size_t>(Ico::ArrowDown)] = [](Path &p) {
            p.MoveTo({12.0F, 5.0F}).LineTo({12.0F, 19.0F}).MoveTo({6.0F, 13.0F}).LineTo({12.0F, 19.0F})
                .LineTo({18.0F, 13.0F});
        };
        out[static_cast<std::size_t>(Ico::ArrowRight)] = [](Path &p) {
            p.MoveTo({4.0F, 12.0F}).LineTo({19.0F, 12.0F}).MoveTo({13.5F, 6.5F}).LineTo({19.0F, 12.0F})
                .LineTo({13.5F, 17.5F});
        };
        out[static_cast<std::size_t>(Ico::Sparkles)] = [](Path &p) {
            p.MoveTo({10.0F, 3.0F}).LineTo({12.0F, 8.0F}).LineTo({17.0F, 10.0F}).LineTo({12.0F, 12.0F})
                .LineTo({10.0F, 17.0F}).LineTo({8.0F, 12.0F}).LineTo({3.0F, 10.0F}).LineTo({8.0F, 8.0F})
                .Close();
            p.MoveTo({17.5F, 14.5F}).LineTo({18.5F, 17.5F}).LineTo({21.5F, 18.5F}).LineTo({18.5F, 19.5F})
                .LineTo({17.5F, 22.5F}).LineTo({16.5F, 19.5F}).LineTo({13.5F, 18.5F}).LineTo({16.5F, 17.5F})
                .Close();
        };
        out[static_cast<std::size_t>(Ico::Alert)] = [](Path &p) {
            p.MoveTo({12.0F, 3.0F}).LineTo({22.0F, 20.5F}).LineTo({2.0F, 20.5F}).Close();
            p.MoveTo({12.0F, 9.0F}).LineTo({12.0F, 14.5F});
            dotAt(p, 12.0F, 17.5F);
        };
        out[static_cast<std::size_t>(Ico::Info)] = [](Path &p) {
            p.MoveTo({20.0F, 12.0F}).ArcTo({8.0F, 8.0F}, 0.0F, ArcSize::Large,
                                            ArcDirection::Clockwise, {4.0F, 12.0F});
            p.MoveTo({4.0F, 12.0F}).ArcTo({8.0F, 8.0F}, 0.0F, ArcSize::Large,
                                           ArcDirection::Clockwise, {20.0F, 12.0F});
            p.MoveTo({12.0F, 11.0F}).LineTo({12.0F, 16.5F});
            dotAt(p, 12.0F, 7.5F);
        };
        out[static_cast<std::size_t>(Ico::Database)] = [](Path &p) {
            p.MoveTo({4.0F, 6.0F}).LineTo({4.0F, 18.0F}).QuadraticTo({12.0F, 22.0F}, {20.0F, 18.0F})
                .LineTo({20.0F, 6.0F});
            p.MoveTo({4.0F, 6.0F}).QuadraticTo({12.0F, 10.0F}, {20.0F, 6.0F})
                .QuadraticTo({12.0F, 2.0F}, {4.0F, 6.0F});
            p.MoveTo({4.0F, 12.0F}).QuadraticTo({12.0F, 16.0F}, {20.0F, 12.0F});
        };
        out[static_cast<std::size_t>(Ico::Activity)] = [](Path &p) {
            p.MoveTo({2.5F, 12.5F}).LineTo({7.0F, 12.5F}).LineTo({9.5F, 5.0F}).LineTo({14.0F, 19.0F})
                .LineTo({16.5F, 12.5F}).LineTo({21.5F, 12.5F});
        };
        out[static_cast<std::size_t>(Ico::Shield)] = [](Path &p) {
            p.MoveTo({12.0F, 2.5F}).LineTo({20.0F, 6.0F}).LineTo({20.0F, 12.0F})
                .QuadraticTo({20.0F, 19.0F}, {12.0F, 21.5F})
                .QuadraticTo({4.0F, 19.0F}, {4.0F, 12.0F}).LineTo({4.0F, 6.0F}).Close();
        };
        out[static_cast<std::size_t>(Ico::X)] = [](Path &p) {
            p.MoveTo({6.0F, 6.0F}).LineTo({18.0F, 18.0F}).MoveTo({18.0F, 6.0F}).LineTo({6.0F, 18.0F});
        };
        return out;
    }();
    return all[static_cast<std::size_t>(which)];
}

// One 24dp asset per glyph, recorded once.
//
// shortcut: every glyph draws at its 24dp ink size; `glyph()`'s size argument
// only bounds the node, it does not scale the strokes. Assets built with a
// custom intrinsic size, a view-box/intrinsic pair, or a builder transform all
// painted nothing, so scaling stays out until the framework behaviour is known.
const VectorAsset &icon(Ico which) {
    static const std::array<VectorAsset, 42> all = [] {
        const auto draw_of = [](const std::function<void(Path &)> &draw) {
            return VectorAsset::Create({24.0F, 24.0F}, [draw](VectorBuilder &builder) {
                Path path;
                draw(path);
                builder.StrokePath(std::move(path), Color::White(),
                                   StrokeStyle{.width = 1.75F, .cap = StrokeCap::Round,
                                               .join = StrokeJoin::Round});
            });
        };
        std::array<VectorAsset, 42> out{};
        for (std::size_t i = 0; i < static_cast<std::size_t>(Ico::Count); ++i) {
            out[i] = draw_of(shape(static_cast<Ico>(i)));
        }
        return out;
    }();
    return all[static_cast<std::size_t>(which)];
}

// A tinted 16dp or 20dp icon. The asset strokes are white, so one asset serves
// both themes and the tint is what colours it.
//
// An Image node with a tight Frame, the same path the sidebar navigation icons
// take. A Canvas plus DrawImage recorded nothing for a VectorAsset here, which
// left every glyph as an empty box; DrawRect in the same painter did draw, so
// the painter ran and only the vector image was dropped.
View glyph(Ico which, float size, Color color) {
    // Bare Image, no Frame and no fit: those variants measured it to nothing in
    // the KPI tile headers. The caller's box decides where it sits; `size` is
    // kept for the layout contract only (see the shortcut note above).
    (void)size;
    return Image(ImageVariant{icon(which)}).Tint(color);
}

// ── MD3 button emphasis hierarchy & surfaces ────────────────────────────────

[[huxerui::composable]]
View TonalBtn(View button, bool compact = false) {
    const ThemeSpec &theme = UseTheme();
    ButtonStyle style;
    style.background = theme.colors.secondary_container;
    style.label_style = TextStyle{
        Font::FromFamily(theme.typography.family, compact ? 13.0F : 13.5F)
            .WithWeight(FontWeight::Medium),
        theme.colors.on_secondary_container};
    style.disabled_background = withAlpha(theme.colors.on_surface, 0.08F);
    style.disabled_label = withAlpha(theme.colors.on_surface, 0.38F);
    style.padding = compact ? EdgeInsets::Symmetric(12.0F, 6.0F)
                            : EdgeInsets::Symmetric(16.0F, 8.0F);
    style.minimum_width = 0.0F;
    style.minimum_height = compact ? 32.0F : 36.0F;
    style.corner_radii = CornerRadii{18.0F};
    style.indication = md3Indication(theme.colors.on_secondary_container, theme);
    return ProvideEnvironment(std::move(style), std::move(button));
}

[[huxerui::composable]]
View OutlinedBtn(View button, bool compact = false) {
    const ThemeSpec &theme = UseTheme();
    ButtonStyle style;
    style.background = Color::Transparent();
    style.label_style = TextStyle{
        Font::FromFamily(theme.typography.family, compact ? 13.0F : 13.5F)
            .WithWeight(FontWeight::Medium),
        theme.colors.on_surface};
    style.disabled_background = Color::Transparent();
    style.disabled_label = withAlpha(theme.colors.on_surface, 0.38F);
    style.padding = compact ? EdgeInsets::Symmetric(12.0F, 6.0F)
                            : EdgeInsets::Symmetric(16.0F, 8.0F);
    style.minimum_width = 0.0F;
    style.minimum_height = compact ? 32.0F : 36.0F;
    style.corner_radii = CornerRadii{18.0F};
    style.indication = md3Indication(theme.colors.on_surface, theme);
    View outlined = button;
    outlined = std::move(outlined).With(CornerRadius(18.0F),
                                        Border{.color = outlineSubtle(theme), .width = 1.0F});
    return ProvideEnvironment(std::move(style), std::move(outlined));
}

[[huxerui::composable]]
View TextBtn(View button, bool muted = false) {
    const ThemeSpec &theme = UseTheme();
    const Color fg = muted ? theme.colors.on_surface_variant : theme.colors.primary;
    ButtonStyle style;
    style.background = Color::Transparent();
    style.label_style = TextStyle{
        Font::FromFamily(theme.typography.family, 13.0F).WithWeight(FontWeight::Medium), fg};
    style.disabled_background = Color::Transparent();
    style.disabled_label = withAlpha(theme.colors.on_surface, 0.38F);
    style.padding = EdgeInsets::Symmetric(10.0F, 6.0F);
    style.minimum_width = 0.0F;
    style.minimum_height = 32.0F;
    style.corner_radii = CornerRadii{16.0F};
    style.indication = md3Indication(fg, theme);
    return ProvideEnvironment(std::move(style), std::move(button));
}

[[huxerui::composable]]
View DangerBtn(View button, bool filled_tonal = false) {
    const ThemeSpec &theme = UseTheme();
    const Tone err = toneOf(theme, ToneRole::Error);
    ButtonStyle style;
    style.background = filled_tonal ? err.bg : Color::Transparent();
    style.label_style = TextStyle{
        Font::FromFamily(theme.typography.family, 13.0F).WithWeight(FontWeight::Medium), err.fg};
    style.disabled_background = Color::Transparent();
    style.disabled_label = withAlpha(theme.colors.on_surface, 0.38F);
    style.padding = filled_tonal ? EdgeInsets::Symmetric(14.0F, 7.0F)
                                 : EdgeInsets::Symmetric(10.0F, 6.0F);
    style.minimum_width = 0.0F;
    style.minimum_height = filled_tonal ? 36.0F : 32.0F;
    style.corner_radii = CornerRadii{18.0F};
    style.indication = md3Indication(err.fg, theme);
    return ProvideEnvironment(std::move(style), std::move(button));
}

[[huxerui::composable]]
View SearchField(State<TextEditingValue> value, std::string placeholder,
                 std::function<void(const TextEditingValue &)> on_changed) {
    const ThemeSpec &theme = UseTheme();
    TextFieldStyle style = TextFieldStyle::Default();
    style.variant = TextFieldVariant::Outlined;
    style.show_label = false;
    style.outlined.background = theme.colors.surface_container_low;
    style.outlined.border = outlineSubtle(theme);
    style.outlined.hovered_border = theme.colors.on_surface_variant;
    style.outlined.focused_border = theme.colors.primary;
    style.outlined.corner_radii = CornerRadii{21.0F};
    style.outlined.minimum_height = 40.0F;
    style.text_style = TextStyle{Font::FromFamily(theme.typography.family, 13.5F),
                                 theme.colors.on_surface};
    style.placeholder_style = TextStyle{Font::FromFamily(theme.typography.family, 13.5F),
                                        theme.colors.on_surface_variant};
    style.padding = EdgeInsets::Symmetric(12.0F, 8.0F);
    style.leading_icon = theme.colors.on_surface_variant;
    style.leading_icon_size = 24.0F;
    style.icon_spacing = 6.0F;
    style.caret = theme.colors.primary;
    style.selection = withAlpha(theme.colors.primary, 0.28F);
    return ProvideEnvironment(
        std::move(style),
        TextField(value)
            .LeadingIcon(ImageVariant{icon(Ico::Search)})
            .Placeholder(std::move(placeholder))
            .OnChanged(std::move(on_changed)));
}

// ── shared pieces ───────────────────────────────────────────────────────────

View Busy(std::string label) {
    return Row {
        ProgressCircle(),
        Text(std::move(label), TextRole::Label),
    }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Center));
}

// 13.5dp body text on the surface colour: the default for a row of data.
[[huxerui::composable]]
View Body(std::string text, std::optional<Color> color = std::nullopt) {
    const ThemeSpec &theme = UseTheme();
    return Text(std::move(text), TextRole::Body)
        .With(Foreground(color.value_or(theme.colors.on_surface)));
}

// Identifiers, model names, URLs and numbers: monospace so digits line up in a
// column and a slug never reads as prose.
[[huxerui::composable]]
View Mono(std::string text, float size = 12.5F, std::optional<Color> color = std::nullopt) {
    const ThemeSpec &theme = UseTheme();
    return Text(std::move(text), TextRole::Body)
        .Style(TextStyle{.font = Font::Monospace(size),
                         .foreground = color.value_or(theme.colors.on_surface)});
}

[[huxerui::composable]]
View Caption(std::string text) {
    const ThemeSpec &theme = UseTheme();
    return Text(std::move(text), TextRole::Label)
        .With(Foreground(theme.colors.on_surface_variant));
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

// The one card shape: low tonal tier, 16dp radius, and subtle 1px outline.
[[huxerui::composable]]
View Card(View content) {
    const ThemeSpec &theme = UseTheme();
    View styled = content;
    return std::move(styled).With(Padding(18.0F), Background(theme.colors.surface_container_low),
                                  CornerRadius(theme.shapes.large),
                                  Border{.color = outlineSubtle(theme), .width = 1.0F});
}

// MD3 Dialog surface: elevated container tier, 24dp radius, generous 24dp pad.
[[huxerui::composable]]
View DialogCard(View content) {
    const ThemeSpec &theme = UseTheme();
    const bool dark = theme.brightness == ThemeBrightness::Dark;
    View styled = content;
    return std::move(styled).With(
        Padding(24.0F),
        Background(dark ? theme.colors.surface_container_high : theme.colors.surface_container_low),
        CornerRadius(theme.shapes.extra_large),
        Shadow{Color::Rgb(0, 0, 0, dark ? 0.42F : 0.14F), {0.0F, 6.0F}, 20.0F, 0.0F},
        Border{.color = outlineSubtle(theme), .width = 1.0F});
}

// A nested block inside a card: the next surface tier up, no border.
[[huxerui::composable]]
View TonalCard(View content, bool highlight = false) {
    const ThemeSpec &theme = UseTheme();
    View styled = content;
    return std::move(styled).With(Padding(14.0F),
                                  Background(highlight ? theme.colors.primary_container
                                                       : theme.colors.surface_container),
                                  CornerRadius(theme.shapes.medium));
}

// A status capsule.
[[huxerui::composable]]
View BadgePill(std::string label, ToneRole role = ToneRole::Info, bool dot = false) {
    const ThemeSpec &theme = UseTheme();
    const Tone tone = toneOf(theme, role);
    Views parts;
    if (dot) {
        parts.Add(Canvas([tone](PaintContext &paint, Size size) {
            paint.DrawCircle({size.width / 2.0F, size.height / 2.0F}, size.width / 2.0F, tone.fg);
        }).With(Frame{.width = 6.0F, .height = 6.0F}));
    }
    parts.Add(Text(std::move(label), TextRole::Label)
                  .Style(TextStyle{.font = Font::System(12.0F).WithWeight(FontWeight::Medium),
                                   .foreground = tone.fg}));
    return Row {
        std::move(parts),
    }.With(Spacing(6.0F), CrossAlign(CrossAxisAlignment::Center),
           Padding(EdgeInsets::Symmetric(10.0F, 3.5F)), Background(tone.bg),
           CornerRadius(theme.shapes.full));
}

// A label/value line with the label muted, used inside every detail panel.
[[huxerui::composable]]
View FactRow(std::string label, std::string value, bool danger = false) {
    const ThemeSpec &theme = UseTheme();
    return Row {
        Text(std::move(label), TextRole::Label)
            .With(Foreground(theme.colors.on_surface_variant), Frame{.width = 128.0F}),
        Mono(std::move(value), 12.5F,
             danger ? theme.colors.error : theme.colors.on_surface)
            .With(Grow()),
    }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Center));
}

[[huxerui::composable]]
View SectionTitle(std::string title, std::string note = {}) {
    const ThemeSpec &theme = UseTheme();
    return Column {
        Text(std::move(title), TextRole::Title)
            .Style(TextStyle{.font = Font::System(16.0F).WithWeight(FontWeight::SemiBold),
                             .foreground = theme.colors.on_surface}),
        note.empty() ? View{}
                     : Text(std::move(note), TextRole::Label)
                           .Style(TextStyle{.font = Font::System(12.5F),
                                            .foreground = theme.colors.on_surface_variant}),
    }.With(Spacing(2.0F), CrossAlign(CrossAxisAlignment::Stretch));
}

// The page headline: one per page, larger than any card title so the eye lands
// on it before the content.
[[huxerui::composable]]
View PageHeadline(std::string title, std::string subtitle) {
    const ThemeSpec &theme = UseTheme();
    return Column {
        Text(std::move(title), TextRole::Title)
            .Style(TextStyle{.font = Font::System(22.0F).WithWeight(FontWeight::SemiBold),
                             .foreground = theme.colors.on_surface}),
        subtitle.empty() ? View{}
                         : Text(std::move(subtitle), TextRole::Body)
                               .With(Foreground(theme.colors.on_surface_variant)),
    }.With(Spacing(3.0F), CrossAlign(CrossAxisAlignment::Stretch));
}

// A KPI tile: label, big number, note, and an icon in a tonal circle.
[[huxerui::composable]]
View StatTile(std::string label, std::string value, std::string note, Ico which,
              bool danger = false, View footer = {}) {
    const ThemeSpec &theme = UseTheme();
    return Column {
        Row {
            Text(std::move(label), TextRole::Label)
                .Style(TextStyle{.font = Font::System(12.5F).WithWeight(FontWeight::Medium),
                                 .foreground = theme.colors.on_surface_variant})
                .With(Grow()),
            Row { glyph(which, 18.0F, theme.colors.on_primary_container) }
                .With(Frame{.width = 34.0F, .height = 34.0F},
                      MainAlign(MainAxisAlignment::Center),
                      CrossAlign(CrossAxisAlignment::Center),
                      Background(theme.colors.primary_container),
                      CornerRadius(theme.shapes.full)),
        }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Center)),
        Text(std::move(value), TextRole::Title)
            .Style(TextStyle{.font = Font::System(24.0F).WithWeight(FontWeight::SemiBold),
                             .foreground = danger ? theme.colors.error : theme.colors.on_surface}),
        Text(std::move(note), TextRole::Label)
            .Style(TextStyle{.font = Font::System(12.0F),
                             .foreground = theme.colors.on_surface_variant}),
        std::move(footer),
    }.With(Spacing(5.0F), CrossAlign(CrossAxisAlignment::Stretch), Padding(16.0F),
           Background(theme.colors.surface_container_low), CornerRadius(theme.shapes.large),
           Border{.color = outlineSubtle(theme), .width = 1.0F});
}

// Nothing to show, and what to do about it.
[[huxerui::composable]]
View EmptyState(Ico which, std::string title, std::string description, View action = {}) {
    const ThemeSpec &theme = UseTheme();
    return Column {
        Row {
            Row { glyph(which, 22.0F, theme.colors.on_primary_container) }
                .With(Frame{.width = 48.0F, .height = 48.0F},
                      MainAlign(MainAxisAlignment::Center),
                      CrossAlign(CrossAxisAlignment::Center)),
        }.With(Background(theme.colors.primary_container), CornerRadius(theme.shapes.large)),
        Text(std::move(title), TextRole::Title)
            .Style(TextStyle{.font = Font::System(16.0F).WithWeight(FontWeight::SemiBold),
                             .foreground = theme.colors.on_surface}),
        Text(std::move(description), TextRole::Body)
            .With(Foreground(theme.colors.on_surface_variant)),
        action,
    }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Center), Padding(24.0F));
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

// A drawn trend. Canvas rather than a bar of text characters: the question the
// panel answers is shape over time, and a grid with bars over it is read in one
// glance where a column of `####` has to be counted.
//
// Bars are requests and the error tone on top is failures, so a window with a
// bad hour is visible without reading a number.
//
// Selecting an interval is a row of chips under the chart rather than a click on
// the canvas: a canvas click arrives in window coordinates, so it would have to
// subtract the node's own origin to find the bar, and that origin moves with the
// page scroll.
[[huxerui::composable]]
View TrafficPanel(const Overview &overview) {
    const ThemeSpec &theme = UseTheme();
    const Color grid = theme.colors.outline;
    const Color fill = theme.colors.primary;
    const Color mark = toneOf(theme, ToneRole::Warn).fg;
    const Color label = theme.colors.on_surface_variant;
    auto selected = UseState<std::size_t>(std::numeric_limits<std::size_t>::max());

    std::uint64_t requests = 0;
    std::uint64_t failures = 0;
    for (const auto &bucket : overview.hourly) {
        requests += bucket.requests;
        failures += bucket.failures;
    }

    // Only the two ends are labelled: a label under every column is unreadable
    // at 40 buckets and unhelpful at 6. The Y axis carries the peak at the top
    // and zero at the baseline, which is what makes a bar's height readable as
    // a number rather than only as a comparison.
    View chart = Canvas([buckets = overview.hourly, peak = trendPeak(overview.hourly), grid,
                         fill, mark, label](PaintContext &paint, Size size) {
        if (size.width < 60.0F || size.height < 40.0F) {
            return;
        }
        constexpr float kFoot = 18.0F;
        constexpr float kGutter = 34.0F;
        const float plot_w = std::max(20.0F, size.width - kGutter);
        const float plot_h = size.height - kFoot;
        for (int i = 0; i <= 4; ++i) {
            const float y = plot_h * static_cast<float>(i) / 4.0F;
            paint.DrawLine({0.0F, y}, {plot_w, y}, grid,
                           StrokeStyle{.width = 1.0F, .dash_pattern = {3.0F, 4.0F}});
        }
        if (peak == 0 || buckets.empty()) {
            return;
        }
        // Y scale: the peak at the top gridline, zero at the baseline. Only two
        // labels, for the same reason the time axis carries only two.
        const auto axis = [&](float y, std::uint64_t value) {
            paint.DrawText({plot_w + 4.0F, y - 7.0F, kGutter - 4.0F, 14.0F},
                           humanCount(value),
                           TextStyle{.font = Font::System(10.0F), .foreground = label});
        };
        axis(0.0F, peak);
        axis(plot_h, 0);

        const auto count = static_cast<float>(buckets.size());
        const float slot = plot_w / count;
        const float bar_w = std::max(2.0F, slot * 0.62F);
        const auto height_of = [plot_h, peak](std::uint64_t value) {
            return plot_h * static_cast<float>(value) / static_cast<float>(peak);
        };
        // A vertical gradient rather than a flat fill: the column reads as a
        // quantity that thins out toward the baseline instead of as a block of
        // colour competing with the buttons around it.
        const LinearGradient wash{
            .start = {0.0F, 0.0F},
            .end = {0.0F, 1.0F},
            .stops = {{0.0F, fill}, {1.0F, Color{fill.red, fill.green, fill.blue, 0.45F}}},
        };
        std::size_t tallest = 0;
        for (std::size_t i = 1; i < buckets.size(); ++i) {
            if (buckets[i].requests > buckets[tallest].requests) {
                tallest = i;
            }
        }
        for (std::size_t i = 0; i < buckets.size(); ++i) {
            const float x = slot * static_cast<float>(i) + (slot - bar_w) / 2.0F;
            const float h = std::max(1.0F, height_of(buckets[i].requests));
            paint.DrawRect({x, plot_h - h, bar_w, h}, Brush{wash},
                           CornerRadii{2.0F, 2.0F, 0.0F, 0.0F});
        }
        // Failures are drawn as a line, not stacked on top of the bar: a
        // failure is a different quantity from a request, and stacking made a
        // 3-failure bucket read as a slightly taller bar. The amber line is
        // continuous so it can be followed across buckets, with a dot on every
        // bucket that actually failed.
        const auto fail_y = [&](std::size_t i) {
            return plot_h - height_of(buckets[i].failures);
        };
        const auto fail_x = [&](std::size_t i) {
            return slot * static_cast<float>(i) + slot / 2.0F;
        };
        for (std::size_t i = 1; i < buckets.size(); ++i) {
            paint.DrawLine({fail_x(i - 1), fail_y(i - 1)}, {fail_x(i), fail_y(i)}, mark,
                           StrokeStyle{.width = 1.5F});
        }
        for (std::size_t i = 0; i < buckets.size(); ++i) {
            if (buckets[i].failures > 0) {
                paint.DrawCircle({fail_x(i), fail_y(i)}, 1.8F, mark);
            }
        }
        // The peak is marked, not just tallest: "when was it busiest" is the
        // question this chart is opened to answer.
        const float peak_x = slot * static_cast<float>(tallest) + slot / 2.0F;
        paint.DrawCircle({peak_x, std::max(3.0F, plot_h - height_of(peak) - 6.0F)}, 3.0F, mark);
        const auto tick = [&](std::size_t index, bool right_aligned) {
            const std::string text = trendOffsetLabel(index, buckets.size(),
                                                      buckets[index].bucket_sec);
            constexpr float kWidth = 56.0F;
            const float x = right_aligned
                                ? plot_w - kWidth
                                : std::min(slot * static_cast<float>(index), plot_w - kWidth);
            paint.DrawText({x, plot_h + 3.0F, kWidth, kFoot}, text,
                           TextStyle{.font = Font::System(11.0F), .foreground = label});
        };
        tick(0, false);
        tick(buckets.size() - 1, true);
    }).With(Frame{.height = 140.0F}, Grow());

    return Card(Column {
        Row {
            SectionTitle(tr({"Traffic", "流量趋势"}),
                         std::format("{} {}", tr({"window", "窗口"}),
                                     trendWindow(overview.hourly.size(),
                                                 overview.traffic_bucket_sec)))
                .With(Grow()),
            BadgePill(std::format("{} {}", humanCount(requests), tr({"requests", "请求"})),
                      ToneRole::Info),
            BadgePill(std::format("{} {}", humanCount(failures), tr({"failed", "失败"})),
                      failures > 0 ? ToneRole::Warn : ToneRole::Ok, failures > 0),
        }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Center)),
        overview.hourly.empty()
            ? EmptyState(Ico::Activity, tr({"Ready for the first request", "等待第一个请求"}),
                         tr({"Send one request and this chart starts recording.",
                             "发送一个请求，这张图就开始记录。"}))
                  .With(Frame{.height = 160.0F}, Grow())
            : std::move(chart),
        overview.hourly.empty()
            ? View{}
            : Flow {
                  ForEach(overview.hourly, [&](const TrafficBucket &bucket) {
                      const std::size_t index = static_cast<std::size_t>(
                          &bucket - overview.hourly.data());
                      const bool on = selected.Get() == index;
                      return Chip(trendOffsetLabel(index, overview.hourly.size(),
                                                   bucket.bucket_sec),
                                  on)
                          .OnChanged([=](bool) {
                              selected = selected.Get() == index
                                             ? std::numeric_limits<std::size_t>::max()
                                             : index;
                          });
                  }),
              }.With(Spacing(6.0F)),
        selected.Get() < overview.hourly.size()
            ? Caption(bucketDetail(overview.hourly[selected.Get()]))
            : View{},
    }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Stretch)));
}

// The numbers that only matter once a row looks wrong: tail latency, the byte
// volumes behind a slow request, and what the relay has billed. Folded away by
// default so the health list stays one line per relay.
[[huxerui::composable]]
View RelayMetricsDrawer(const RelayStat &stat) {
    const ThemeSpec &theme = UseTheme();
    const auto cell = [&](std::string label, std::string value) {
        return Column {
            Caption(std::move(label)),
            Text(std::move(value), TextRole::Label)
                .Style(TextStyle{.font = Font::Monospace(12.5F),
                                 .foreground = theme.colors.on_surface}),
        }.With(Spacing(2.0F), CrossAlign(CrossAxisAlignment::Stretch), Grow());
    };
    return Column {
        Row {
            cell(tr({"P95 latency", "P95 延迟"}),
                 stat.latency_ms_p95 > 0.0 ? humanMillis(stat.latency_ms_p95)
                                           : std::string{"—"}),
            cell(tr({"Tokens", "令牌"}),
                 humanCount(stat.tokens_prompt + stat.tokens_completion)),
            cell(tr({"Bytes in", "入站字节"}), humanBytes(stat.bytes_in)),
            cell(tr({"Bytes out", "出站字节"}), humanBytes(stat.bytes_out)),
            cell(tr({"Cost", "花费"}), usd(stat.cost_usd)),
            cell(tr({"Retries in", "入站重试"}), humanCount(stat.retries_in)),
            cell(tr({"Failed", "失败"}), humanCount(stat.failures)),
        }.With(Spacing(14.0F), CrossAlign(CrossAxisAlignment::Stretch)),
    }.With(Spacing(6.0F), CrossAlign(CrossAxisAlignment::Stretch), Padding(10.0F),
           Background(theme.colors.surface_container_high),
           CornerRadius(theme.shapes.small));
}

// One relay's breaker state and counters, with the two things an operator
// reaches for when a row looks wrong: probe it now, or go read its log.
//
// A relay that has never been asked anything has not been shown healthy, so its
// verdict reads `unknown`.
[[huxerui::composable]]
View RelayHealthPanel(const Overview &overview, State<std::string> key,
                      std::function<void(std::string)> on_logs) {
    const ThemeSpec &theme = UseTheme();
    auto http = UseService<HttpClient>();
    auto tasks = UseTaskScope();
    auto probing = UseState(std::string{});
    auto report = UseState(std::string{});
    // Which row has its detail drawer open. Empty means none, so one relay's
    // numbers never sit open under another's name.
    auto expanded = UseState(std::string{});
    const std::string credential = key;

    const auto healthOf = [&overview](std::string_view id) -> const RelayHealth * {
        for (const auto &entry : overview.health) {
            if (entry.provider == id) {
                return &entry;
            }
        }
        return nullptr;
    };

    if (overview.relays.empty()) {
        return Card(Column {
            SectionTitle(tr({"Relay health", "中转站健康"}), {}),
            EmptyState(Ico::Shield, tr({"Nothing to watch yet", "暂无可监控对象"}),
                       tr({"Add a relay on the Providers page. Its breaker shows up here after "
                           "the first request.",
                           "在「中转站」页添加一个中转站，它的熔断状态会在第一次请求后出现在这里。"})),
        }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Stretch)));
    }
    return Card(Column {
        SectionTitle(tr({"Relay health", "中转站健康"}),
                     std::format("{} {}", overview.relays.size(),
                                 tr({"relays", "个中转站"}))),
        Column {
            ForEach(overview.relays, [&](const RelayStat &stat) {
                const RelayHealth *health = healthOf(stat.provider);
                const std::string state = health != nullptr ? health->state : "unknown";
                const ToneRole role = state == "open"       ? ToneRole::Error
                                      : state == "degraded" ? ToneRole::Warn
                                      : state == "healthy" && stat.requests > 0 ? ToneRole::Ok
                                                                                : ToneRole::Info;
                const bool busy = probing.Get() == stat.provider;
                return Column {
                    Row {
                        Row {
                            Text(stat.provider, TextRole::Body)
                                .Style(TextStyle{.font = Font::Monospace(13.0F),
                                                 .foreground = theme.colors.on_surface})
                                .LineLimit(1)
                                .Overflow(TextOverflow::Ellipsis),
                            health != nullptr && health->cooldown_remaining > 0.0
                                ? Caption(std::format("{} {}", tr({"cooldown", "冷却"}),
                                                      humanUptime(health->cooldown_remaining)))
                                : View{},
                        }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Center), Grow()),
                        BadgePill(std::string{healthLabel(state, stat.requests)}, role,
                                  state == "open" || state == "degraded"),
                        Mono(humanCount(stat.requests), 12.0F, theme.colors.on_surface_variant)
                            .With(Frame{.width = 70.0F}),
                        Column {
                            Mono(percentOf(stat.successes, stat.requests), 12.0F,
                                 theme.colors.on_surface_variant),
                            // A bar reads faster than the percentage it encodes:
                            // one glance shows which relay is slipping.
                            ProgressBar(stat.requests == 0
                                            ? 0.0F
                                            : static_cast<float>(
                                                  static_cast<double>(stat.successes) /
                                                  static_cast<double>(stat.requests)))
                                .With(Frame{.width = 56.0F, .height = 4.0F}),
                        }.With(Frame{.width = 56.0F}, Spacing(3.0F),
                               CrossAlign(CrossAxisAlignment::Stretch)),
                        Mono(stat.requests == 0 ? std::string{"—"}
                                                : humanMillis(stat.latency_ms_avg),
                             12.0F, theme.colors.on_surface_variant)
                            .With(Frame{.width = 72.0F}),
                        TonalBtn(
                            Button(busy ? tr({"Probing...", "探测中…"}) : tr({"Probe", "探测"}))
                                .With(Enabled(!busy))
                                .OnClick([=] {
                                    if (busy) {
                                        return;
                                    }
                                    probing = stat.provider;
                                    report = std::string{};
                                    const std::string id = stat.provider;
                                    tasks.Launch([=]() -> Task<void> {
                                        Reply reply = co_await probeProvider(*http, credential, id);
                                        probing = std::string{};
                                        report = reply.reachable()
                                                     ? std::format("{} · {}", id,
                                                                   formatProbe(reply.status,
                                                                               reply.body))
                                                     : std::format("{} · {}", id,
                                                                   reply.transport_error);
                                    });
                                }),
                            true),
                        IconButton(ImageVariant{icon(Ico::Logs)},
                                   tr({"Open the log for this relay", "查看此中转站的日志"}))
                            .OnClick([=] { on_logs(stat.provider); }),
                        IconButton(ImageVariant{icon(expanded.Get() == stat.provider
                                                         ? Ico::ChevronDown
                                                         : Ico::ChevronRight)},
                                   tr({"More metrics for this relay", "展开此中转站的更多指标"}))
                            .OnClick([=] {
                                expanded = expanded.Get() == stat.provider ? std::string{}
                                                                           : stat.provider;
                            }),
                    }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Center)),
                    health != nullptr && !health->last_error.empty()
                        ? Caption(health->last_error).With(Foreground(theme.colors.error))
                        : View{},
                    expanded.Get() == stat.provider ? RelayMetricsDrawer(stat) : View{},
                }.With(Spacing(3.0F), CrossAlign(CrossAxisAlignment::Stretch), Padding(10.0F),
                       Background(theme.colors.surface_container),
                       CornerRadius(theme.shapes.medium));
            }),
        }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Stretch)),
        report->empty() ? View{} : Caption(report.Get()),
    }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Stretch)));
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
    const auto ageOf = [now](double last_used) -> std::string {
        if (last_used <= 0.0 || now < last_used) {
            return "—";
        }
        const double delta = now - last_used;
        if (delta > 365.0 * 86400.0) {
            return "—";
        }
        return humanUptime(delta);
    };
    return Card(Column {
        SectionTitle(tr({"Model usage", "模型用量"}),
                     std::format("{} {}", overview.models.size(), tr({"models", "个模型"}))),
        Divider(),
        Row {
            Text(tr({"Model", "模型"}), TextRole::Label)
                .With(Foreground(theme.colors.on_surface_variant),
                      Frame{.min_width = 140.0F}, Grow()),
            Text(tr({"Req", "请求"}), TextRole::Label)
                .With(Foreground(theme.colors.on_surface_variant), Frame{.width = 54.0F}),
            Text(tr({"OK / fail", "成功 / 失败"}), TextRole::Label)
                .With(Foreground(theme.colors.on_surface_variant), Frame{.width = 72.0F}),
            Text(tr({"Tokens", "令牌 (入/出)"}), TextRole::Label)
                .With(Foreground(theme.colors.on_surface_variant), Frame{.width = 96.0F}),
            Text(tr({"Cost", "花费"}), TextRole::Label)
                .With(Foreground(theme.colors.on_surface_variant), Frame{.width = 70.0F}),
            Text(tr({"Avg latency", "平均延迟"}), TextRole::Label)
                .With(Foreground(theme.colors.on_surface_variant), Frame{.width = 74.0F}),
            Text(tr({"Last used", "最近使用"}), TextRole::Label)
                .With(Foreground(theme.colors.on_surface_variant), Frame{.width = 68.0F}),
        }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Center)),
        Column {
            ForEach(overview.models, [&](const ModelStat &stat) {
                return Row {
                    Text(stat.model, TextRole::Body)
                        .Style(TextStyle{.font = Font::Monospace(12.5F),
                                         .foreground = theme.colors.on_surface})
                        .LineLimit(1)
                        .Overflow(TextOverflow::Ellipsis)
                        .With(Frame{.min_width = 140.0F}, Grow()),
                    Mono(humanCount(stat.requests), 12.5F).With(Frame{.width = 54.0F}),
                    Text(std::format("{} / {}", humanCount(stat.successes),
                                     humanCount(stat.failures)),
                         TextRole::Label)
                        .With(Frame{.width = 72.0F},
                              Foreground(stat.failures > 0 ? theme.colors.error
                                                           : theme.colors.on_surface_variant)),
                    Mono(std::format("{} / {}", humanCount(stat.tokens_prompt),
                                     humanCount(stat.tokens_completion)),
                         12.0F, theme.colors.on_surface_variant)
                        .With(Frame{.width = 96.0F}),
                    Mono(usd(stat.cost_usd), 12.0F).With(Frame{.width = 70.0F}),
                    Mono(stat.latency_ms_avg > 0.0 ? humanMillis(stat.latency_ms_avg)
                                                   : std::string{"—"},
                         12.0F, theme.colors.on_surface_variant)
                        .With(Frame{.width = 74.0F}),
                    Mono(ageOf(stat.last_used_unix), 12.0F, theme.colors.on_surface_variant)
                        .With(Frame{.width = 68.0F}),
                }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Center),
                       Padding(EdgeInsets::Symmetric(0.0F, 4.0F)));
            }),
        }.With(Spacing(2.0F), CrossAlign(CrossAxisAlignment::Stretch)),
    }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Stretch)));
}

// The exact counts behind a rounded tile.
[[huxerui::composable]]
View ExactTokenCard(std::string total, std::string prompt, std::string completion,
                     std::function<void()> on_close) {
    const auto clipboard = UseApplication().Clipboard();
    return DialogCard(Column {
        SectionTitle(tr({"Token counts", "令牌计数"}),
                     tr({"Exact values behind the rounded tile",
                         "圆整磁贴背后的精确数值"})),
        Divider(),
        FactRow(tr({"Total", "合计"}), total),
        FactRow(tr({"Prompt", "提示"}), prompt),
        FactRow(tr({"Completion", "补全"}), completion),
        Row {
            TonalBtn(Button(tr({"Copy", "复制"}))
                         .With(Enabled(clipboard->SupportsSynchronousText()))
                         .OnClick([clipboard, total] { clipboard->WriteText(total); })),
            Spacer().With(Grow()),
            OutlinedBtn(Button(tr({"Close", "关闭"})).OnClick(std::move(on_close))),
        }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Center)),
    }.With(Spacing(12.0F), CrossAlign(CrossAxisAlignment::Stretch)));
}

// What `/v1/models` advertises, with the chain the gateway would walk. This is
// the answer to "can my client ask for this name", which the usage table does
// not give: a model can be routed and never have been called yet.
[[huxerui::composable]]
View AvailableModelsPanel(const Overview &overview) {
    const ThemeSpec &theme = UseTheme();
    if (overview.models_available.empty()) {
        return Card(Column {
            SectionTitle(tr({"Available models", "可用模型"}), {}),
            EmptyState(Ico::Sparkles, tr({"No model is routed yet", "还没有路由任何模型"}),
                       tr({"Add a route on the Routes page; its model name appears here and "
                           "at /v1/models.",
                           "在「路由」页添加一条规则，它的模型名会出现在这里和 /v1/models。"})),
        }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Stretch)));
    }
    return Card(Column {
        SectionTitle(tr({"Available models", "可用模型"}),
                     std::format("{} {} · {}", overview.models_available.size(),
                                 tr({"names", "个名称"}), "/v1/models")),
        Column {
            ForEach(overview.models_available, [&](const AvailableModel &model) {
                std::string chain;
                for (const auto &hop : model.targets) {
                    chain += chain.empty() ? hop : " → " + hop;
                }
                return Row {
                    Row {
                        Text(model.id, TextRole::Body)
                            .Style(TextStyle{.font = Font::Monospace(13.0F),
                                             .foreground = theme.colors.on_surface})
                            .LineLimit(1)
                            .Overflow(TextOverflow::Ellipsis),
                        BadgePill(model.enabled ? tr({"enabled", "启用"})
                                                : tr({"disabled", "停用"}),
                                  model.enabled ? ToneRole::Ok : ToneRole::Info),
                        model.policy.empty()
                            ? View{}
                            : BadgePill(model.policy, ToneRole::Info),
                    }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Center), Grow()),
                    chain.empty() ? View{}
                                  : Text(chain, TextRole::Label)
                                        .Style(TextStyle{
                                            .font = Font::Monospace(11.5F),
                                            .foreground = theme.colors.on_surface_variant})
                                        .LineLimit(1)
                                        .Overflow(TextOverflow::Ellipsis)
                                        .With(Frame{.width = 220.0F}),
                }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Center), Padding(8.0F),
                       Background(theme.colors.surface_container),
                       CornerRadius(theme.shapes.small));
            }),
        }.With(Spacing(4.0F), CrossAlign(CrossAxisAlignment::Stretch)),
    }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Stretch)));
}

// The one card an operator copies out of this window. It shows the bound
// address rather than the configured port, so `--port 0` reports the kernel's
// choice, and the config path because "which file am I editing" is the next
// question after "where do I point my client".
[[huxerui::composable]]
View EndpointCard(std::string config_path) {
    const ThemeSpec &theme = UseTheme();
    const auto clipboard = UseApplication().Clipboard();
    const std::string url = consoleUrl(options.https, options.port, "/v1");
    const std::string models = consoleUrl(options.https, options.port, "/v1/models");
    return Card(Column {
        Row {
            SectionTitle(tr({"Client endpoint", "客户端端点"}),
                         tr({"Point any OpenAI-compatible client here",
                             "把任何兼容 OpenAI 的客户端指向这里"}))
                .With(Grow()),
            IconButton(ImageVariant{icon(Ico::Copy)}, tr({"Copy the base URL", "复制基础地址"}))
                .OnClick([clipboard, url] { clipboard->WriteText(url); }),
        }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Center)),
        Row {
            glyph(Ico::ExternalLink, 15.0F, theme.colors.on_primary_container),
            Mono(url, 13.0F, theme.colors.on_primary_container).With(Grow()),
        }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Center), Padding(12.0F),
               Background(theme.colors.primary_container),
               CornerRadius(theme.shapes.medium)),
        Column {
            Caption(tr({"Models endpoint", "模型列表"})),
            Mono(models, 12.0F, theme.colors.on_surface),
        }.With(Spacing(2.0F), CrossAlign(CrossAxisAlignment::Stretch)),
        config_path.empty()
            ? View{}
            : Column {
                  Caption(tr({"Config file", "配置文件"})),
                  Mono(std::move(config_path), 12.0F, theme.colors.on_surface),
              }.With(Spacing(2.0F), CrossAlign(CrossAxisAlignment::Stretch)),
    }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Stretch)));
}

// The overview. Every number here comes from one `GET /status`; a panel that is
// missing means this window chose not to draw it, not that the gateway withheld
// it.
//
// Nothing is hidden at zero traffic. An empty gateway is the state a new user
// sees first, so it gets the same layout with an instruction inside the chart
// instead of a blank page.
[[huxerui::composable]]
View OverviewPage(const PageData &data, State<std::string> key, State<bool> token_open,
                  double uptime_boost, std::function<void(std::string)> on_logs) {
    const ThemeSpec &theme = UseTheme();
    const Overview &overview = data.overview;
    const std::string tokens =
        humanCount(overview.tokens_prompt + overview.tokens_completion);
    const double share = overview.total_requests == 0
                             ? 1.0
                             : static_cast<double>(overview.total_success) /
                                   static_cast<double>(overview.total_requests);
    return ScrollView {
        Column {
            Row {
                StatTile(tr({"Total requests", "总请求数"}),
                         humanCount(overview.total_requests),
                         std::format("{} {}", overview.active_requests,
                                     tr({"in flight", "进行中"})),
                         Ico::Activity)
                    .With(Grow()),
                StatTile(tr({"Success rate", "成功率"}),
                         percentOf(overview.total_success, overview.total_requests),
                         std::format("{} {} · {} {}", humanCount(overview.total_success),
                                     tr({"ok", "成功"}), humanCount(overview.total_failure),
                                     tr({"failed", "失败"})),
                         Ico::Check, overview.total_requests > 0 && share < 0.9,
                         ProgressBar(static_cast<float>(share)))
                    .With(Grow()),
                StatTile(tr({"Total tokens", "总令牌数"}), tokens,
                         std::format("{} / {}", humanCount(overview.tokens_prompt),
                                     humanCount(overview.tokens_completion)),
                         Ico::Database, false, View{})
                    .With(Grow())
                    .OnClick([=] { token_open = true; }),
                StatTile(tr({"Total cost", "总花费"}), usd(overview.cost_usd),
                         tr({"priced relays only", "仅计价中转站"}), Ico::Sparkles)
                    .With(Grow()),
            }.With(Spacing(16.0F), CrossAlign(CrossAxisAlignment::Stretch)),
            // The chart takes what is left; the runtime column is a fixed 320 so
            // the numbers line up the same at every window width.
            Row {
                TrafficPanel(overview).With(Grow()),
                Column {
                    Card(Column {
                        Row {
                            BadgePill(overview.running ? tr({"Running", "运行中"})
                                                       : tr({"Stopped", "已停止"}),
                                      overview.running ? ToneRole::Ok : ToneRole::Error, true),
                            Spacer().With(Grow()),
                            glyph(Ico::Power, 16.0F, theme.colors.on_surface_variant),
                        }.With(CrossAlign(CrossAxisAlignment::Center)),
                        FactRow(tr({"Uptime", "运行时长"}),
                                overview.running
                                    ? humanUptime(overview.uptime_sec + uptime_boost)
                                    : tr({"stopped", "已停止"})),
                        FactRow(tr({"Avg latency", "平均延迟"}),
                                overview.total_requests == 0
                                    ? std::string{"—"}
                                    : humanMillis(overview.latency_ms_avg)),
                        FactRow(tr({"Bytes sent", "已发送字节"}),
                                humanBytes(overview.bytes_out)),
                        FactRow(tr({"Open breakers", "已熔断"}),
                                std::format("{} / {}", overview.breakers_open,
                                            overview.relays.size()),
                                overview.breakers_open > 0),
                    }.With(Spacing(9.0F), CrossAlign(CrossAxisAlignment::Stretch))),
                    TonalCard(Column {
                        Row {
                            glyph(Ico::Database, 15.0F, theme.colors.on_surface_variant),
                            Caption(tr({"Response cache", "响应缓存"})).With(Grow()),
                            BadgePill(overview.cache_enabled ? tr({"on", "开启"})
                                                             : tr({"off", "关闭"}),
                                      overview.cache_enabled ? ToneRole::Ok : ToneRole::Info),
                        }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Center)),
                        Row {
                            Column {
                                Caption(tr({"hits", "命中"})),
                                Text(humanCount(overview.cache_hits), TextRole::Title),
                            }.With(Grow(), CrossAlign(CrossAxisAlignment::Stretch)),
                            Column {
                                Caption(tr({"misses", "未命中"})),
                                Text(humanCount(overview.cache_misses), TextRole::Title),
                            }.With(Grow(), CrossAlign(CrossAxisAlignment::Stretch)),
                            Column {
                                Caption(tr({"entries", "条目"})),
                                Text(humanCount(overview.cache_entries), TextRole::Title),
                            }.With(Grow(), CrossAlign(CrossAxisAlignment::Stretch)),
                        }.With(Spacing(12.0F), CrossAlign(CrossAxisAlignment::Stretch)),
                    }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Stretch)),
                           overview.cache_enabled),
                }.With(Frame{.width = 320.0F}, Spacing(16.0F),
                       CrossAlign(CrossAxisAlignment::Stretch)),
            }.With(Spacing(16.0F), CrossAlign(CrossAxisAlignment::Stretch)),
            RelayHealthPanel(overview, key, std::move(on_logs)),
            ModelUsagePanel(overview),
            Row {
                AvailableModelsPanel(overview).With(Grow()),
                Column {
                    EndpointCard(data.config_path),
                }.With(Frame{.width = 320.0F}, CrossAlign(CrossAxisAlignment::Stretch)),
            }.With(Spacing(16.0F), CrossAlign(CrossAxisAlignment::Start)),
        }.With(Spacing(16.0F), CrossAlign(CrossAxisAlignment::Stretch),
               Padding(EdgeInsets{.right = 14.0F})),
    }.With(ScrollBar(), Grow());
}

// ── logs: one row, and the detail it opens ────────────────────────────────
//
// A row answers "what happened" in one glance and the dialog answers "why".
// The row therefore carries the five fields an operator scans for — time, how
// bad, which model, which relay, what came back — and the dialog carries the
// twenty that are only interesting once something looks wrong.

// Which entry the detail dialog is about. Keyed by `seq`, not by list index: a
// poll inserts rows at the top, so an index would point at a different entry by
// the time the dialog paints.
struct LogDetail {
    bool open = false;
    std::uint64_t seq = 0;
};

[[huxerui::composable]]
View LogRow(const LogLine &line, bool selected, std::function<void()> on_open) {
    const ThemeSpec &theme = UseTheme();
    const ToneRole role = line.level == "error"   ? ToneRole::Error
                          : line.level == "warn"  ? ToneRole::Warn
                                                  : ToneRole::Ok;
    const bool failed = !line.status.empty() && line.status.front() != '2';

    Views tags;
    if (line.stream) {
        tags.Add(BadgePill("SSE", ToneRole::Info));
    }
    if (line.failover) {
        tags.Add(BadgePill(tr({"Failover", "故障转移"}), ToneRole::Warn));
    }
    if (line.cache_status == "hit") {
        tags.Add(BadgePill(tr({"Cache", "缓存"}), ToneRole::Ok));
    }

    // The protocol flow is only worth a column when the two differ: printing
    // `openai → openai` on every row is noise that hides the one row where a
    // conversion happened.
    std::string flow = line.ingress_protocol;
    if (!line.upstream_protocol.empty() && line.upstream_protocol != line.ingress_protocol) {
        flow = std::format("{} → {}", line.ingress_protocol, line.upstream_protocol);
    }

    Views meta;
    meta.Add(Mono(line.path.empty() ? std::string{"—"} : line.path, 11.5F,
                  theme.colors.on_surface_variant));
    if (!flow.empty()) {
        meta.Add(Caption(flow));
    }
    if (!line.provider.empty()) {
        meta.Add(Caption(line.provider));
    }
    if (line.prompt_tokens + line.completion_tokens > 0) {
        meta.Add(Caption(std::format("{} tok", humanCount(line.prompt_tokens +
                                                         line.completion_tokens))));
    }
    if (line.cost_usd > 0.0) {
        meta.Add(Caption(usd(line.cost_usd)));
    }

    return Column {
        Row {
            Text(line.time, TextRole::Label).With(Frame{.width = 70.0F}),
            BadgePill(line.level.empty() ? std::string{"info"} : line.level, role),
            Mono(line.model.empty() ? std::string{"—"} : line.model, 12.5F).With(Grow()),
            std::move(tags),
            Text(line.status.empty() ? std::string{"—"} : line.status, TextRole::Label)
                .With(Frame{.width = 44.0F},
                      Foreground(failed ? theme.colors.error : theme.colors.on_surface_variant)),
            Caption(humanMillis(line.latency_ms)).With(Frame{.width = 66.0F}),
        }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Center)),
        Row { std::move(meta) }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Center)),
    }
        .With(Padding(EdgeInsets{12.0F, 10.0F, 12.0F, 10.0F}), Spacing(4.0F),
              CrossAlign(CrossAxisAlignment::Stretch),
              Background(selected ? theme.colors.secondary_container
                                  : theme.colors.surface_container_low),
              CornerRadius(theme.shapes.medium),
              Border{.color = outlineSubtle(theme), .width = 1.0F})
        .OnClick(std::move(on_open));
}

// One horizontal bar split into the three phases a request spends time in.
// Stacked rather than three separate numbers because the question is "where did
// the second go", and that is a proportion, not a value.
View TimingBar(const LogLine &line, const ThemeSpec &theme) {
    const double wait = std::max(0.0, line.wait_ms);
    const double ttfb = std::max(0.0, line.ttfb_ms);
    const double stream = std::max(0.0, line.stream_ms);
    const double total = wait + ttfb + stream;
    if (total <= 0.0) {
        return Caption(tr({"The gateway recorded no phase breakdown for this request.",
                           "网关没有记录这次请求的耗时拆解。"}));
    }
    const auto share = [total](double value) {
        // A phase that took a sliver still gets a visible sliver: a zero-width
        // segment would read as "this phase did not happen".
        return std::max(static_cast<float>(value / total), 0.03F);
    };
    const auto segment = [&theme](double value, Color color) {
        // A Spacer, not `View{}`: this toolkit refuses to modify an empty view
        // ("Cannot modify an empty HuxerUI view"), so the coloured block has to
        // start from something that exists.
        return View{Spacer()}.With(Grow(std::max(static_cast<float>(value), 0.03F)),
                                   Frame{.height = 10.0F}, Background(color),
                                   CornerRadius(5.0F));
    };
    (void)share;
    return Column {
        Row {
            segment(wait / total, theme.colors.tertiary_container),
            segment(ttfb / total, theme.colors.primary),
            segment(stream / total, theme.colors.primary_container),
        }.With(Spacing(2.0F)),
        Row {
            Caption(std::format("{} {}", tr({"wait", "等待"}), humanMillis(wait))),
            Caption(std::format("{} {}", tr({"first byte", "首包"}), humanMillis(ttfb))),
            Caption(std::format("{} {}", tr({"stream", "流式"}), humanMillis(stream))),
        }.With(Spacing(14.0F)),
    }.With(Spacing(6.0F), CrossAlign(CrossAxisAlignment::Stretch));
}

[[huxerui::composable]]
View LogDetailCard(const LogLine &line, std::function<void()> on_close,
                   std::function<void()> on_settings) {
    const ThemeSpec &theme = UseTheme();
    const auto clipboard = UseApplication().Clipboard();
    const ToneRole role = line.level == "error"   ? ToneRole::Error
                          : line.level == "warn"  ? ToneRole::Warn
                                                  : ToneRole::Ok;

    Views badges;
    badges.Add(BadgePill(line.level.empty() ? std::string{"info"} : line.level, role));
    if (!line.status.empty()) {
        badges.Add(BadgePill(std::format("HTTP {}", line.status),
                             line.status.front() == '2' ? ToneRole::Ok : ToneRole::Error));
    }
    if (!line.kind.empty()) {
        badges.Add(BadgePill(line.kind, ToneRole::Info));
    }
    if (line.stream) {
        badges.Add(BadgePill("SSE", ToneRole::Info));
    }
    if (line.failover) {
        badges.Add(BadgePill(tr({"Failover", "故障转移"}), ToneRole::Warn));
    }
    if (line.cache_status == "hit") {
        badges.Add(BadgePill(tr({"Cache hit", "缓存命中"}), ToneRole::Ok));
    }

    const auto orDash = [](const std::string &value) {
        return value.empty() ? std::string{"—"} : value;
    };
    const std::string model_line = line.upstream_model.empty()
                                       ? orDash(line.model)
                                       : std::format("{} → {}", orDash(line.model),
                                                     line.upstream_model);
    const std::string protocol_line =
        line.ingress_protocol.empty() && line.upstream_protocol.empty()
            ? std::string{"—"}
            : std::format("{} → {}", orDash(line.ingress_protocol),
                          orDash(line.upstream_protocol));
    const std::string attempt_line = line.attempts_total > 0
                                         ? std::format("{}/{}", line.attempt,
                                                       line.attempts_total)
                                         : std::string{"—"};

    // A body the gateway did not keep is not the same as one that was empty.
    // Saying which is what turns "the dialog is blank" into an actionable hint.
    const bool bodies_missing = line.request_body.empty() && line.response_body.empty();

    Views facts;
    facts.Add(FactRow(tr({"Datetime", "时间"}), orDash(line.datetime.empty() ? line.time
                                                                            : line.datetime)));
    facts.Add(FactRow(tr({"Request id", "请求 ID"}), orDash(line.request_id)));
    facts.Add(FactRow(tr({"Protocol", "协议"}), protocol_line));
    facts.Add(FactRow(tr({"Model", "模型"}), model_line));
    facts.Add(FactRow(tr({"Relay", "中转站"}), orDash(line.provider)));
    facts.Add(FactRow(tr({"Client", "客户端"}), orDash(line.client_ip)));
    facts.Add(FactRow(tr({"Attempt", "尝试"}), attempt_line));
    facts.Add(FactRow(tr({"Bytes in / out", "字节 入 / 出"}),
                      std::format("{} / {}", humanBytes(line.bytes_in),
                                  humanBytes(line.bytes_out))));

    return DialogCard(Column {
        Row {
            SectionTitle(tr({"Request detail", "请求详情"})).With(Grow()),
            IconButton(ImageVariant{icon(Ico::X)},
                       tr({"Close", "关闭"}))
                .OnClick(on_close),
        }.With(CrossAlign(CrossAxisAlignment::Center)),
        Flow { std::move(badges) }.With(Spacing(6.0F)),
        SectionTitle(tr({"Request & routing", "请求与路由"})),
        Column { std::move(facts) }.With(Spacing(4.0F), CrossAlign(CrossAxisAlignment::Stretch)),
        SectionTitle(tr({"Where the time went", "耗时分布"}),
                     humanMillis(line.latency_ms)),
        TimingBar(line, theme),
        SectionTitle(tr({"Tokens & cost", "令牌与花费"})),
        Row {
            FactRow(tr({"Prompt", "输入"}), humanCount(line.prompt_tokens)),
            FactRow(tr({"Completion", "输出"}), humanCount(line.completion_tokens)),
            FactRow(tr({"Cost", "花费"}), usd(line.cost_usd)),
        }.With(Spacing(20.0F)),
        SectionTitle(tr({"Message", "消息"})),
        SelectionArea {
            Text(orDash(line.message), TextRole::Label),
        }.With(Padding(10.0F), Background(theme.colors.surface_container_low),
               CornerRadius(theme.shapes.small)),
        line.error.empty() ? View{} : ErrorText(line.error),
        bodies_missing
            ? View{Row {
                  Caption(tr({"Request and response bodies were not kept for this entry.",
                              "这条记录没有保存请求与响应正文。"})).With(Grow()),
                  TonalBtn(Button(tr({"Turn on body logging", "开启正文日志"})).OnClick(on_settings), true),
              }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Center))}
            : Column {
                  Row {
                      SectionTitle(tr({"Request body", "请求正文"})).With(Grow()),
                      IconButton(ImageVariant{icon(Ico::Copy)},
                                 tr({"Copy", "复制"}))
                          .OnClick([=] { clipboard->WriteText(line.request_body); }),
                  }.With(CrossAlign(CrossAxisAlignment::Center)),
                  SelectionArea { Mono(line.request_body, 11.5F) }.With(
                      Padding(10.0F), Background(theme.colors.surface_container_low),
                      CornerRadius(theme.shapes.small)),
                  Row {
                      SectionTitle(tr({"Response body", "响应正文"})).With(Grow()),
                      IconButton(ImageVariant{icon(Ico::Copy)},
                                 tr({"Copy", "复制"}))
                          .OnClick([=] { clipboard->WriteText(line.response_body); }),
                  }.With(CrossAlign(CrossAxisAlignment::Center)),
                  SelectionArea { Mono(line.response_body, 11.5F) }.With(
                      Padding(10.0F), Background(theme.colors.surface_container_low),
                      CornerRadius(theme.shapes.small)),
              }.With(Spacing(6.0F), CrossAlign(CrossAxisAlignment::Stretch)),
        Row {
            OutlinedBtn(Button(tr({"Close", "关闭"})).OnClick(on_close)),
        }.With(MainAlign(MainAxisAlignment::End)),
    }.With(Spacing(12.0F), CrossAlign(CrossAxisAlignment::Stretch)));
}

// ── providers: full field editing, add, remove, probe ──────────────────────

// The relay being edited is identified by `id`, not by its position in
// `providers[]`: a malformed entry in that array must never make an edit land
// on a different relay. `index` is only a paint-time hint for the card.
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

// ── providers: the card wall ────────────────────────────────────────────────
//
// A relay is something an operator recognises by name and base URL, and the
// question about it is always one of "keep it, fix it, or drop it". So each one
// is a card carrying exactly the facts that answer that, with the actions that
// follow from the answer next to them.

// Which relay the confirmation dialog is about. The dialog is owned by the page
// rather than the card so it survives the card's own re-render.
struct ProviderRemoval {
    bool open = false;
    std::string id;
    std::string name;
};

// Two letters for the avatar. A relay named `openrouter` and one named `azure`
// look the same in a list of equal-weight rows until something differs, and the
// avatar is that difference.
std::string initialsOf(std::string_view name) {
    std::string out;
    for (const char c : name) {
        if (std::isalnum(static_cast<unsigned char>(c))) {
            out.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
            if (out.size() == 2) {
                break;
            }
        }
    }
    return out.empty() ? std::string{"?"} : out;
}

[[huxerui::composable]]
View ProviderCard(const Provider &provider, std::size_t index, PageData data,
                  State<std::string> key, State<ProviderEditor> editor,
                  State<ProviderRemoval> removal, std::function<void()> on_changed) {
    const ThemeSpec &theme = UseTheme();
    auto http = UseService<HttpClient>();
    const auto clipboard = UseApplication().Clipboard();
    auto busy = UseState(false);
    auto probe = UseState(std::string{});
    auto tasks = UseTaskScope();
    const std::string credential = key;
    const std::string id = provider.id;

    const std::string secret =
        provider.api_key_source == "env"
            ? std::string{tr({"Key from environment", "密钥来自环境变量"})}
            : provider.api_key_source == "literal"
                  ? std::string{tr({"Key stored", "已保存密钥"})}
                  : std::string{tr({"No key", "无密钥"})};

    // One writer for the whole card: the switch and the duplicate button both
    // send a document, and both need the same failure text.
    const auto write = [=](std::string document, std::string problem) {
        if (!problem.empty()) {
            probe = problem;
            return;
        }
        busy = true;
        probe = std::string{};
        tasks.Launch([=]() -> Task<void> {
            Reply reply = co_await saveConfig(*http, credential, document);
            busy = false;
            if (!reply.ok()) {
                probe = reply.reachable() ? formatSaveReply(reply.status, reply.body)
                                          : reply.transport_error;
                co_return;
            }
            on_changed();
        });
    };

    const auto toggle = [=](bool wanted) {
        if (busy) {
            return;
        }
        std::string problem;
        const std::string document = setProviderEnabled(data.config_json, id, wanted, problem);
        write(document, problem);
    };

    const auto duplicate = [=] {
        if (busy) {
            return;
        }
        ProviderDraft draft = draftOf(provider);
        draft.id = uniqueProviderId(data.providers, provider.id);
        draft.name = std::format("{} copy", provider.name);
        std::string problem;
        const std::string document = addProvider(data.config_json, draft, problem);
        write(document, problem);
    };

    Views tags;
    tags.Add(BadgePill(provider.protocol));
    for (const auto &group : provider.groups) {
        tags.Add(BadgePill("@" + group, ToneRole::Ok));
    }
    tags.Add(BadgePill(std::format("P{}", provider.priority), ToneRole::Info));
    tags.Add(BadgePill(std::format("W{}", provider.weight), ToneRole::Info));

    Views chips;
    const std::size_t shown = std::min<std::size_t>(provider.models.size(), 3);
    for (std::size_t i = 0; i < shown; ++i) {
        chips.Add(BadgePill(provider.models[i]));
    }
    if (provider.models.size() > shown) {
        chips.Add(BadgePill(std::format("+{}", provider.models.size() - shown)));
    }
    if (provider.models.empty()) {
        chips.Add(Caption(tr({"no models listed", "未列出模型"})));
    }

    View avatar = Row {
        Text(initialsOf(provider.name), TextRole::Label)
            .Style(TextStyle{.font = Font::System(13.5F).WithWeight(FontWeight::SemiBold),
                             .foreground = theme.colors.on_primary_container}),
    }.With(Frame{.width = 40.0F, .height = 40.0F},
           MainAlign(MainAxisAlignment::Center),
           CrossAlign(CrossAxisAlignment::Center),
           Background(theme.colors.primary_container),
           CornerRadius(theme.shapes.medium));

    return Card(Column {
        Row {
            avatar,
            Column {
                Text(provider.name, TextRole::Title)
                    .Style(TextStyle{.font = Font::System(15.5F).WithWeight(FontWeight::SemiBold),
                                     .foreground = theme.colors.on_surface})
                    .LineLimit(1),
                Mono(provider.id, 12.0F, theme.colors.on_surface_variant),
            }.With(Spacing(1.0F), CrossAlign(CrossAxisAlignment::Stretch), Grow()),
            Switch(tr({"Enabled", "启用"}), provider.enabled).OnChanged(toggle),
        }.With(Spacing(12.0F), CrossAlign(CrossAxisAlignment::Center)),
        Flow { std::move(tags) }.With(Spacing(6.0F)),
        Row {
            Mono(provider.base_url, 12.0F, theme.colors.on_surface_variant)
                .With(Grow(), Padding(EdgeInsets{9.0F, 7.0F, 9.0F, 7.0F}),
                      Background(theme.colors.surface_container),
                      CornerRadius(theme.shapes.small)),
            IconButton(ImageVariant{icon(Ico::Copy)}, tr({"Copy the base URL", "复制基础地址"}))
                .OnClick([clipboard, url = provider.base_url] { clipboard->WriteText(url); }),
        }.With(Spacing(6.0F), CrossAlign(CrossAxisAlignment::Center)),
        Row {
            glyph(provider.api_key_source.empty() ? Ico::Alert : Ico::Key, 13.0F,
                  provider.api_key_source.empty() ? toneOf(theme, ToneRole::Warn).fg
                                                  : theme.colors.on_surface_variant),
            Caption(secret),
            provider.note.empty()
                ? View{}
                : Text(provider.note, TextRole::Label)
                      .With(Foreground(theme.colors.on_surface_variant), Grow()),
        }.With(Spacing(6.0F), CrossAlign(CrossAxisAlignment::Center)),
        Flow { std::move(chips) }.With(Spacing(6.0F)),
        Divider(),
        Row {
            TonalBtn(
                Button(tr({"Probe", "探测"})).With(Enabled(!busy)).OnClick([=] {
                    if (busy) {
                        return;
                    }
                    busy = true;
                    probe = std::string{};
                    tasks.Launch([=]() -> Task<void> {
                        Reply reply = co_await probeProvider(*http, credential, id);
                        busy = false;
                        probe = reply.reachable() ? formatProbe(reply.status, reply.body)
                                                  : reply.transport_error;
                    });
                }),
                true),
            TextBtn(Button(tr({"Copy", "复制"})).With(Enabled(!busy)).OnClick(duplicate), true),
            OutlinedBtn(
                Button(tr({"Edit", "编辑"})).OnClick([=] {
                    editor = ProviderEditor{.open = true, .creating = false, .index = index, .id = id};
                }),
                true),
            Spacer().With(Grow()),
            DangerBtn(
                Button(tr({"Remove", "删除"})).With(Enabled(!busy)).OnClick([=] {
                    removal = ProviderRemoval{.open = true, .id = id, .name = provider.name};
                }),
                false),
        }.With(Spacing(6.0F), CrossAlign(CrossAxisAlignment::Center)),
        probe->empty() ? View{} : Caption(probe.Get()),
    }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Stretch)))
        .With(Frame{.min_height = 290.0F});
}

// Removing a relay takes its route targets with it, so the confirmation names
// them. A count alone ("3 route targets") does not tell an operator which
// models stop answering.
[[huxerui::composable]]
View RemoveProviderCard(ProviderRemoval target, PageData data, State<std::string> key,
                        State<ProviderRemoval> removal, std::function<void()> on_removed) {
    auto http = UseService<HttpClient>();
    auto busy = UseState(false);
    auto error = UseState(std::string{});
    auto tasks = UseTaskScope();
    const std::string credential = key;
    const ProviderImpact impact = providerRemovalImpact(data.config_json, target.id);

    return DialogCard(Column {
        SectionTitle(std::format("{} {}", tr({"Remove", "删除"}), target.name), target.id),
        impact.targets == 0
            ? View{Caption(tr({"No route uses this relay.", "没有路由引用这个中转站。"}))}
            : Column {
                  Caption(std::format("{} {}", tr({"These routes lose a target:", "这些路由会失去一个目标："}),
                                      "")),
                  Flow {
                      ForEach(impact.routes, [](const std::string &route) {
                          return BadgePill(route, ToneRole::Warn);
                      }),
                  }.With(Spacing(6.0F)),
              }.With(Spacing(6.0F), CrossAlign(CrossAxisAlignment::Stretch)),
        error->empty() ? View{} : ErrorText(error.Get()),
        Row {
            OutlinedBtn(Button(tr({"Cancel", "取消"})).OnClick([=] {
                removal = ProviderRemoval{};
            })),
            DangerBtn(
                Button(busy ? tr({"Removing...", "删除中…"}) : tr({"Remove", "删除"}))
                    .With(Enabled(!busy))
                    .OnClick([=] {
                        if (busy) {
                            return;
                        }
                        busy = true;
                        error = std::string{};
                        tasks.Launch([=]() -> Task<void> {
                            std::string problem;
                            const std::string document = removeProvider(data.config_json, target.id, problem);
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
                            removal = ProviderRemoval{};
                            on_removed();
                        });
                    }),
                true),
        }.With(Spacing(8.0F), MainAlign(MainAxisAlignment::End)),
    }.With(Spacing(12.0F), CrossAlign(CrossAxisAlignment::Stretch)));
}

// ── providers: the four-tab editor ──────────────────────────────────────────
//
// Twenty-two fields in one column is a form nobody finishes. They are split by
// the question they answer — who is this, what can it serve, how fast may it
// be, and the rest — so each tab is short enough to read at once.

using ModelPriceRows = std::vector<detail::ModelPriceRow>;

// One per-model price. Three fields and a delete, so a wrong price is fixed
// where it is shown instead of in a `model, in, out` line the operator has to
// re-read to find the field they mistyped.
[[huxerui::composable]]
View ModelPriceRowWidget(std::size_t index, State<ModelPriceRows> rows, std::function<void()> on_change) {
    auto model = UseState(TextEditingValue::FromText(
        index < rows->size() ? rows->at(index).fields[0] : std::string{}));
    auto price_in = UseState(TextEditingValue::FromText(
        index < rows->size() ? rows->at(index).fields[1] : std::string{}));
    auto price_out = UseState(TextEditingValue::FromText(
        index < rows->size() ? rows->at(index).fields[2] : std::string{}));
    const auto commit = [=] {
        rows.Update([=](ModelPriceRows &state) {
            if (index < state.size()) {
                state[index].fields = {model->text, price_in->text, price_out->text};
            }
        });
        on_change();
    };
    return Row {
        TextField(model)
            .Label(tr({"Model", "模型"}))
            .With(Grow())
            .OnChanged([=](const TextEditingValue &next) {
                model = next;
                commit();
            }),
        TextField(price_in)
            .Label(tr({"Price in $/1M", "输入价 $/百万"}))
            .With(Frame{.width = 132.0F})
            .OnChanged([=](const TextEditingValue &next) {
                price_in = next;
                commit();
            }),
        TextField(price_out)
            .Label(tr({"Price out $/1M", "输出价 $/百万"}))
            .With(Frame{.width = 132.0F})
            .OnChanged([=](const TextEditingValue &next) {
                price_out = next;
                commit();
            }),
        IconButton(ImageVariant{icon(Ico::Trash)}, tr({"Delete row", "删除这一行"}))
            .OnClick([=] {
                rows.Update([=](ModelPriceRows &state) {
                    if (index < state.size()) {
                        state.erase(state.begin() + static_cast<std::ptrdiff_t>(index));
                    }
                });
                on_change();
            }),
    }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::End));
}

struct ProviderDiscovery {
    bool busy = false;
    std::string error;
    std::string summary;
    std::vector<std::string> models;
};

[[huxerui::composable]]
View EditProviderCard(bool creating, PageData data, State<std::string> key,
                      State<ProviderEditor> editor, std::function<void()> on_saved) {
    auto http = UseService<HttpClient>();
    auto picker = UseService<FilePicker>();
    auto busy = UseState(false);
    auto error = UseState(std::string{});
    auto tab = UseState<std::size_t>(0);
    auto discovery = UseState(ProviderDiscovery{});
    auto picked = UseState(std::vector<std::string>{});
    auto tasks = UseTaskScope();
    const std::string credential = key;

    // The draft is seeded once from the row being edited. A new relay starts
    // from the values the server would default to, so an untouched save still
    // produces a valid document — except for `enabled`: the parsed default is
    // false because a row the server never sent cannot be serving, but a relay
    // somebody is adding right now is meant to start serving. Seeding it off
    // would let the operator add a relay, save, and watch it never be tried.
    const std::size_t seed_index =
        creating ? data.providers.size() : providerIndexById(data.config_json, editor->id);
    Provider seed = creating || seed_index >= data.providers.size() ? Provider{}
                                                                   : data.providers[seed_index];
    if (creating || seed_index >= data.providers.size()) {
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
    const std::string editing_id = creating ? std::string{} : editor->id;
    const Json existing =
        creating ? Json::object()
                 : providerEntryAt(data.config_json, providerIndexById(data.config_json, editing_id));

    auto id = UseState(TextEditingValue::FromText(initial.id));
    auto name = UseState(TextEditingValue::FromText(initial.name));
    auto base_url = UseState(TextEditingValue::FromText(initial.base_url));
    auto api_key = UseState(TextEditingValue::FromText(""));
    auto clear_key = UseState(false);
    auto enabled = UseState(initial.enabled);
    auto stream = UseState(initial.supports_stream);
    auto strip_state = UseState(initial.strip_responses_state);
    auto clear_aws = UseState(false);
    auto aws_key = UseState(TextEditingValue::FromText(""));
    auto aws_secret = UseState(TextEditingValue::FromText(""));
    auto aws_token = UseState(TextEditingValue::FromText(""));
    auto priority = UseState(TextEditingValue::FromText(initial.priority));
    auto weight = UseState(TextEditingValue::FromText(initial.weight));
    auto protocol = UseState(TextEditingValue::FromText(initial.protocol));
    auto chat_path = UseState(TextEditingValue::FromText(initial.chat_path));
    auto embeddings_path = UseState(TextEditingValue::FromText(initial.embeddings_path));
    auto api_version = UseState(TextEditingValue::FromText(initial.api_version));
    auto region = UseState(TextEditingValue::FromText(initial.region));
    auto project = UseState(TextEditingValue::FromText(initial.project));
    auto credentials_file = UseState(TextEditingValue::FromText(initial.credentials_file));
    auto note = UseState(TextEditingValue::FromText(initial.note));
    auto models = UseState(TextEditingValue::FromText(initial.models));
    auto groups = UseState(TextEditingValue::FromText(initial.groups));
    auto headers = UseState(TextEditingValue::FromText(initial.headers));
    auto price_rows = UseState(detail::modelPriceRows(initial.model_prices));
    auto timeout = UseState(TextEditingValue::FromText(initial.timeout_sec));
    auto connect_timeout = UseState(TextEditingValue::FromText(initial.connect_timeout_sec));
    auto concurrent = UseState(TextEditingValue::FromText(initial.max_concurrent));
    auto rpm = UseState(TextEditingValue::FromText(initial.requests_per_minute));
    auto price_in = UseState(TextEditingValue::FromText(initial.price_in));
    auto price_out = UseState(TextEditingValue::FromText(initial.price_out));

    // Read once per composition. The Select is controlled by an index, so a
    // protocol the list does not know (a plugin's, or a value typed by hand) is
    // prepended rather than silently shown as the first built-in one.
    std::vector<std::string> choices = providerProtocolChoices(data.config_json);
    const std::string current_protocol = protocol->text;
    if (std::ranges::find(choices, current_protocol) == choices.end() && !current_protocol.empty()) {
        choices.insert(choices.begin(), current_protocol);
    }
    const auto selected_protocol = static_cast<std::size_t>(
        std::ranges::find(choices, current_protocol) - choices.begin());
    const std::string active_protocol = choices.empty() ? std::string{} : choices[selected_protocol];

    const auto close = [=] {
        if (!busy) {
            editor.Update([](ProviderEditor &state) { state.open = false; });
        }
    };

    // The draft as the form currently stands. Built synchronously — a Task has
    // no composition context, so every State is read here and captured by value.
    const auto draft = [=] {
        ProviderDraft out;
        out.id = id->text;
        out.name = name->text;
        out.base_url = base_url->text;
        out.api_key = api_key->text;
        out.clear_key = clear_key.Get();
        out.clear_aws = clear_aws.Get();
        out.aws_access_key = aws_key->text;
        out.aws_secret_key = aws_secret->text;
        out.aws_session_token = aws_token->text;
        out.enabled = enabled.Get();
        out.supports_stream = stream.Get();
        out.strip_responses_state = strip_state.Get();
        out.priority = priority->text;
        out.weight = weight->text;
        out.protocol = active_protocol;
        out.chat_path = chat_path->text;
        out.embeddings_path = embeddings_path->text;
        out.api_version = api_version->text;
        out.region = region->text;
        out.project = project->text;
        out.credentials_file = credentials_file->text;
        out.note = note->text;
        out.models = models->text;
        out.groups = groups->text;
        out.headers = headers->text;
        out.model_prices = detail::joinModelPriceRows(price_rows.Get());
        out.timeout_sec = timeout->text;
        out.connect_timeout_sec = connect_timeout->text;
        out.max_concurrent = concurrent->text;
        out.requests_per_minute = rpm->text;
        out.price_in = price_in->text;
        out.price_out = price_out->text;
        return out;
    };

    const auto toggle_group = [=](const std::string &group) {
        std::vector<std::string> current = parseStringList(groups->text);
        const auto found = std::ranges::find(current, group);
        if (found == current.end()) {
            current.push_back(group);
        } else {
            current.erase(found);
        }
        groups = TextEditingValue::FromText(joinStringList(current));
    };

    // ── tab 1: connection ──────────────────────────────────────────────────
    Views connection;
    connection.Add(creating ? View{TextField(id)
                                       .Label(tr({"id", "id"}))
                                       .Placeholder(tr({"openrouter", "openrouter"}))
                                       .OnChanged([id](const TextEditingValue &value) { id = value; })}
                            : View{Column {
                                  Caption(tr({"id (fixed once saved)", "id（保存后不可改）"})),
                                  Mono(seed.id, 13.0F),
                              }.With(Spacing(2.0F), CrossAlign(CrossAxisAlignment::Stretch))});
    connection.Add(TextField(name).Label(tr({"Name", "名称"})).OnChanged(
        [name](const TextEditingValue &value) { name = value; }));
    connection.Add(TextField(base_url)
                       .Label(tr({"Base URL", "Base URL"}))
                       .Placeholder(tr({"https://relay.example.com/v1", "https://relay.example.com/v1"}))
                       .OnChanged([base_url](const TextEditingValue &value) { base_url = value; }));
    connection.Add(TextField(api_key)
                       .Label(tr({"API key (empty keeps the stored one",
                                  "API 密钥（留空则保留已存的）"}))
                       .Secure(true)
                       .Placeholder(creating ? tr({"sk-... or ${ENV_VAR}", "sk-... 或 ${ENV_VAR}"})
                                             : tr({"unchanged", "保持不变"}))
                       .OnChanged([api_key](const TextEditingValue &value) { api_key = value; }));
    connection.Add(creating ? View{}
                            : View{Row {
                                  Switch(tr({"Clear the stored key", "清除已保存的密钥"}), clear_key)
                                      .OnChanged([clear_key](bool value) { clear_key = value; }),
                              }});
    connection.Add(Select(choices, selected_protocol, [](const std::string &item) {
                       return Text(item);
                   })
                       .Label(tr({"Protocol", "协议"}))
                       .OnChanged([=](std::size_t position) {
                           if (position < choices.size()) {
                               protocol = TextEditingValue::FromText(choices[position]);
                           }
                       }));
    connection.Add(Row {
        Switch(tr({"Enabled", "启用"}), enabled).OnChanged(
            [enabled](bool value) { enabled = value; }),
        Switch(tr({"Supports streaming", "支持流式"}), stream).OnChanged(
            [stream](bool value) { stream = value; }),
    }.With(Spacing(18.0F)));

    Views group_chips;
    const std::vector<std::string> known_groups = allGroupNames(data.providers);
    const std::vector<std::string> current_groups = parseStringList(groups->text);
    for (const auto &group : known_groups) {
        const bool on = std::ranges::find(current_groups, group) != current_groups.end();
        group_chips.Add(Chip("@" + group, on).OnChanged([=](bool) { toggle_group(group); }));
    }
    connection.Add(Column {
        TextField(groups)
            .Label(tr({"Groups, one per line", "分组，每行一个"}))
            .LineLimits(TextFieldLineLimits::MultiLine(1, 3))
            .OnChanged([groups](const TextEditingValue &value) { groups = value; }),
        known_groups.empty() ? View{}
                             : Row {
                                   Caption(tr({"Existing:", "已有："})),
                                   Flow { std::move(group_chips) }.With(Spacing(6.0F)),
                               }.With(Spacing(6.0F), CrossAlign(CrossAxisAlignment::Center)),
    }.With(Spacing(6.0F), CrossAlign(CrossAxisAlignment::Stretch)));

    // Cloud fields follow the dropdown only, never the text: a dialog that
    // rebuilds itself on a keystroke loses the caret position.
    const bool azure = active_protocol == "azure";
    const bool vertex = active_protocol == "vertex";
    const bool bedrock = active_protocol == "bedrock";
    if (azure || vertex || bedrock) {
        Views cloud;
        if (azure || vertex) {
            cloud.Add(TextField(api_version)
                          .Label(tr({"API version", "API 版本"}))
                          .With(Grow())
                          .OnChanged([api_version](const TextEditingValue &value) {
                              api_version = value;
                          }));
        }
        if (vertex || bedrock) {
            cloud.Add(TextField(region)
                          .Label(tr({"Region", "区域"}))
                          .With(Grow())
                          .OnChanged([region](const TextEditingValue &value) { region = value; }));
        }
        connection.Add(Row { std::move(cloud) }.With(Spacing(10.0F)));
    }
    if (vertex) {
        connection.Add(TextField(project)
                           .Label(tr({"Project", "项目"}))
                           .OnChanged([project](const TextEditingValue &value) { project = value; }));
        connection.Add(Row {
            TextField(credentials_file)
                .Label(tr({"Credentials file", "凭据文件"}))
                .With(Grow())
                .OnChanged([credentials_file](const TextEditingValue &value) {
                    credentials_file = value;
                }),
            OutlinedBtn(
                Button(tr({"Choose...", "选择…"}))
                    .With(Enabled(picker->CanOpenFiles()))
                    .OnClick([=] {
                        busy = true;
                        tasks.Launch([=]() -> Task<void> {
                            auto chosen = co_await picker->OpenFileAsync(
                                FilePickerFilter{.name = "JSON", .extensions = {"json"},
                                                 .content_types = {"application/json"}});
                            if (chosen) {
                                credentials_file = TextEditingValue::FromText(chosen->Name());
                            }
                            busy = false;
                        });
                    }),
                true),
        }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::End)));
    }
    if (bedrock) {
        connection.Add(TextField(aws_key)
                           .Label(tr({"AWS access key (empty keeps the stored one",
                                      "AWS access key（留空则保留已存的）"}))
                           .Secure(true)
                           .OnChanged([aws_key](const TextEditingValue &value) { aws_key = value; }));
        connection.Add(TextField(aws_secret)
                           .Label(tr({"AWS secret key (empty keeps the stored one",
                                      "AWS secret key（留空则保留已存的）"}))
                           .Secure(true)
                           .OnChanged([aws_secret](const TextEditingValue &value) {
                               aws_secret = value;
                           }));
        connection.Add(TextField(aws_token)
                           .Label(tr({"AWS session token (optional)", "AWS session token（可选）"}))
                           .Secure(true)
                           .OnChanged([aws_token](const TextEditingValue &value) {
                               aws_token = value;
                           }));
        connection.Add(Row {
            Switch(tr({"Clear the stored AWS credentials", "清除已保存的 AWS 凭据"}), clear_aws)
                .OnChanged([clear_aws](bool value) { clear_aws = value; }),
        });
    }
    if (active_protocol == "openai_responses") {
        connection.Add(Row {
            Switch(tr({"Strip encrypted reasoning state", "丢弃加密的推理状态"}), strip_state)
                .OnChanged([strip_state](bool value) { strip_state = value; }),
        });
    }

    // ── tab 2: models and pricing ──────────────────────────────────────────
    Views pricing;
    pricing.Add(TextField(models)
                    .Label(tr({"Models, one per line", "模型，每行一个"}))
                    .LineLimits(TextFieldLineLimits::MultiLine(3, 8))
                    .OnChanged([models](const TextEditingValue &value) { models = value; }));
    pricing.Add(Row {
        TonalBtn(
            Button(discovery->busy ? tr({"Discovering...", "发现中…"})
                                   : tr({"Discover models", "发现模型"}))
                .With(Enabled(!discovery->busy && !busy))
                .OnClick([=] {
                    if (discovery->busy) {
                        return;
                    }
                    discovery = ProviderDiscovery{.busy = true};
                    picked = std::vector<std::string>{};
                    const ProviderDraft pending = draft();
                    const Json base = existing;
                    tasks.Launch([=]() -> Task<void> {
                        std::string problem;
                        const Json entry = providerEntryFromDraft(pending, creating, base, problem);
                        if (!problem.empty()) {
                            discovery = ProviderDiscovery{.error = problem};
                            co_return;
                        }
                        Reply reply = co_await probeDraft(*http, credential, inlineProbeRequest(entry));
                        if (!reply.reachable()) {
                            discovery = ProviderDiscovery{.error = reply.transport_error};
                            co_return;
                        }
                        if (!reply.ok()) {
                            discovery = ProviderDiscovery{.error = formatProbe(reply.status, reply.body)};
                            co_return;
                        }
                        ProviderDiscovery found;
                        found.models = probeModels(reply.body);
                        found.summary = formatProbe(reply.status, reply.body);
                        if (found.models.empty()) {
                            found.error = tr({"The relay listed no models", "该中转站没有返回模型"});
                        }
                        discovery = std::move(found);
                    });
                }),
            true),
        discovery->summary.empty() ? View{} : Caption(discovery->summary),
        discovery->error.empty() ? View{} : ErrorText(discovery->error),
    }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Center)));
    if (!discovery->models.empty()) {
        Views options;
        for (const auto &model : discovery->models) {
            const bool on = std::ranges::find(picked.Get(), model) != picked.Get().end();
            options.Add(Checkbox(model, on).OnChanged([=](bool checked) {
                std::vector<std::string> next = picked.Get();
                const auto found = std::ranges::find(next, model);
                if (checked && found == next.end()) {
                    next.push_back(model);
                } else if (!checked && found != next.end()) {
                    next.erase(found);
                }
                picked = std::move(next);
            }));
        }
        pricing.Add(TonalCard(Column {
            Row {
                Caption(std::format("{} {}", discovery->models.size(),
                                    tr({"models found", "个模型"})))
                    .With(Grow()),
                TextBtn(Button(tr({"Select all", "全选"})).OnClick([=] { picked = discovery->models; })),
                TextBtn(Button(tr({"Clear", "清空"})).OnClick([=] { picked = std::vector<std::string>{}; }), true),
            }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Center)),
            ScrollView {
                Column { std::move(options) }.With(Spacing(2.0F),
                                                   CrossAlign(CrossAxisAlignment::Stretch),
                                                   Padding(EdgeInsets{.right = 10.0F})),
            }.With(Frame{.max_height = 150.0F}, ScrollBar()),
            TonalBtn(
                Button(picked->empty()
                           ? tr({"Add selected", "导入所选"})
                           : StringVariant(std::format("{} ({})", tr({"Add selected", "导入所选"}),
                                                       picked->size())))
                    .With(Enabled(!picked->empty()))
                    .OnClick([=] {
                        const std::vector<std::string> merged = mergeDiscoveredModels(
                            parseStringList(models->text), picked.Get());
                        models = TextEditingValue::FromText(joinStringList(merged));
                        discovery.Update([](ProviderDiscovery &state) { state.models.clear(); });
                        picked = std::vector<std::string>{};
                    }),
                true),
        }));
    }
    pricing.Add(Row {
        TextField(price_in).Label(tr({"Price in $/1M", "输入价 $/百万"}))
            .With(Grow())
            .OnChanged([price_in](const TextEditingValue &value) { price_in = value; }),
        TextField(price_out).Label(tr({"Price out $/1M", "输出价 $/百万"}))
            .With(Grow())
            .OnChanged([price_out](const TextEditingValue &value) { price_out = value; }),
    }.With(Spacing(10.0F)));
    pricing.Add(Column {
        SectionTitle(tr({"Per-model prices", "按模型定价"}),
                     tr({"Only the models that differ from the relay default",
                         "只填与中转站默认价不同的模型"})),
        ForEach(std::views::iota(std::size_t{0}, price_rows->size()), [=](std::size_t row) {
            return ModelPriceRowWidget(row, price_rows, [=] {}).Key(price_rows->at(row).id);
        }),
        Row {
            TonalBtn(Button(tr({"Add model price", "新增模型价格"})).OnClick([=] {
                price_rows.Update([](ModelPriceRows &state) {
                    state.push_back({.id = detail::nextRowId(), .fields = {}});
                });
            }), true),
        }.With(MainAlign(MainAxisAlignment::Start)),
    }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Stretch)));

    // ── tab 3: traffic ─────────────────────────────────────────────────────
    Views traffic;
    traffic.Add(Row {
        TextField(priority).Label(tr({"Priority (lower wins)", "优先级（越小越优先）"}))
            .With(Grow())
            .OnChanged([priority](const TextEditingValue &value) { priority = value; }),
        TextField(weight).Label(tr({"Weight (share of traffic)", "权重（分流占比）"}))
            .With(Grow())
            .OnChanged([weight](const TextEditingValue &value) { weight = value; }),
    }.With(Spacing(10.0F)));
    traffic.Add(Row {
        TextField(timeout).Label(tr({"Request timeout (s)", "请求超时（秒）"}))
            .With(Grow())
            .OnChanged([timeout](const TextEditingValue &value) { timeout = value; }),
        TextField(connect_timeout).Label(tr({"Connect timeout (s)", "连接超时（秒）"}))
            .With(Grow())
            .OnChanged([connect_timeout](const TextEditingValue &value) { connect_timeout = value; }),
    }.With(Spacing(10.0F)));
    traffic.Add(Row {
        TextField(concurrent).Label(tr({"Max concurrent (0 = off)", "最大并发（0 = 不限）"}))
            .With(Grow())
            .OnChanged([concurrent](const TextEditingValue &value) { concurrent = value; }),
        TextField(rpm).Label(tr({"Requests per minute (0 = off)", "每分钟请求（0 = 不限）"}))
            .With(Grow())
            .OnChanged([rpm](const TextEditingValue &value) { rpm = value; }),
    }.With(Spacing(10.0F)));

    // ── tab 4: advanced ────────────────────────────────────────────────────
    Views advanced;
    advanced.Add(TextField(headers)
                     .Label(tr({"Extra headers, `Name: value` per line",
                                "额外请求头，每行 `名称: 值`"}))
                     .LineLimits(TextFieldLineLimits::MultiLine(2, 6))
                     .OnChanged([headers](const TextEditingValue &value) { headers = value; }));
    if (seed.headers_source == "env") {
        advanced.Add(Caption(tr({"Some headers are references and stay as written.",
                                 "部分请求头是环境变量引用，会原样保留。"})));
    }
    advanced.Add(TextField(chat_path)
                     .Label(tr({"Chat path (blank = /chat/completions)",
                                "对话路径（空 = /chat/completions）"}))
                     .OnChanged([chat_path](const TextEditingValue &value) { chat_path = value; }));
    advanced.Add(TextField(embeddings_path)
                     .Label(tr({"Embeddings path (blank = /embeddings)",
                                "向量路径（空 = /embeddings）"}))
                     .OnChanged([embeddings_path](const TextEditingValue &value) {
                         embeddings_path = value;
                     }));
    advanced.Add(TextField(note)
                     .Label(tr({"Note", "备注"}))
                     .LineLimits(TextFieldLineLimits::MultiLine(1, 3))
                     .OnChanged([note](const TextEditingValue &value) { note = value; }));

    Views body;
    if (tab.Get() == 0) {
        body = std::move(connection);
    } else if (tab.Get() == 1) {
        body = std::move(pricing);
    } else if (tab.Get() == 2) {
        body = std::move(traffic);
    } else {
        body = std::move(advanced);
    }

    return DialogCard(Column {
        Row {
            Column {
                SectionTitle(creating ? tr({"Add relay", "新增中转站"}) : tr({"Edit relay", "编辑中转站"}),
                             creating ? tr({"The id becomes the key routes and logs refer to.",
                                            "id 会成为路由和日志引用的键。"})
                                      : std::format("id: {}", seed.id)),
            }.With(Grow()),
        }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Center)),
        Tabs({tr({"Connection", "连接"}), tr({"Models & pricing", "模型与价格"}),
              tr({"Traffic", "流量"}), tr({"Advanced", "高级"})},
             tab)
            .OnChanged([tab](std::size_t position) { tab = position; }),
        ScrollView {
            Column { std::move(body) }.With(Spacing(10.0F),
                                            CrossAlign(CrossAxisAlignment::Stretch),
                                            Padding(EdgeInsets{.right = 12.0F})),
        }.With(Frame{.height = 408.0F}, ScrollBar()),
        error->empty() ? View{} : ErrorText(error.Get()),
        Row {
            OutlinedBtn(Button(tr({"Cancel", "取消"})).OnClick(close)),
            Button(busy ? tr({"Saving...", "保存中…"}) : tr({"Save", "保存"}))
                .With(Enabled(!busy))
                .OnClick([=] {
                    if (busy) {
                        return;
                    }
                    const ProviderDraft pending = draft();
                    busy = true;
                    error = std::string{};
                    tasks.Launch([=]() -> Task<void> {
                        std::string problem;
                        const std::string document =
                            creating ? addProvider(data.config_json, pending, problem)
                                     : editProvider(data.config_json, editing_id, pending, problem);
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
        }.With(Spacing(8.0F), MainAlign(MainAxisAlignment::End)),
    }.With(Spacing(12.0F), CrossAlign(CrossAxisAlignment::Stretch)));
}

// A compact summary tile for the page toolbars. One line — number then label —
// so three of them fit in the height a caption line used to take.
[[huxerui::composable]]
View SummaryTile(std::string label, std::string value) {
    const ThemeSpec &theme = UseTheme();
    return Row {
        Text(std::move(value), TextRole::Title)
            .Style(TextStyle{.font = Font::System(17.0F).WithWeight(FontWeight::SemiBold),
                             .foreground = theme.colors.on_surface}),
        Text(std::move(label), TextRole::Label)
            .With(Foreground(theme.colors.on_surface_variant)),
    }.With(Spacing(6.0F), CrossAlign(CrossAxisAlignment::Center), Padding(EdgeInsets{
               .top = 6.0F, .right = 12.0F, .bottom = 6.0F, .left = 12.0F}),
           Background(theme.colors.surface_container_low), CornerRadius(theme.shapes.medium),
           Border{.color = theme.colors.outline, .width = 1.0F});
}

// The page's toolbar: one search box, one status segment, and the groups the
// relays actually declare. A filter that offers a group nothing belongs to is a
// filter that always returns nothing, so the chips come from the data.
[[huxerui::composable]]
View ProviderToolbar(State<std::string> query, State<std::string> status,
                     State<std::string> group, const std::vector<Provider> &providers,
                     std::size_t visible, const std::vector<ProviderPreset> &presets,
                     State<ProviderEditor> editor) {
    auto text = UseState(TextEditingValue::FromText(query.Get()));
    const std::vector<std::string> groups = allGroupNames(providers);
    const std::size_t enabled =
        static_cast<std::size_t>(std::ranges::count_if(providers, [](const Provider &provider) {
            return provider.enabled;
        }));
    std::vector<std::string> seen_protocols;
    for (const auto &provider : providers) {
        if (std::ranges::find(seen_protocols, provider.protocol) == seen_protocols.end()) {
            seen_protocols.push_back(provider.protocol);
        }
    }
    const std::size_t protocols = seen_protocols.size();
    Views chips;
    chips.Add(Chip(tr({"All groups", "全部分组"}), group->empty()).OnChanged([=](bool) {
        group = std::string{};
    }));
    for (const auto &name : groups) {
        chips.Add(Chip("@" + name, group.Get() == name).OnChanged([=](bool) {
            group = group.Get() == name ? std::string{} : name;
        }));
    }

    return Column {
        Row {
            SearchField(text,
                        tr({"Search relays, URL or models...",
                            "搜索中转站、URL 或模型…"}),
                        [=](const TextEditingValue &value) {
                            text = value;
                            query = value.text;
                        })
                .With(Grow()),
            SegmentedButton({tr({"All", "全部"}), tr({"Enabled", "已启用"}),
                             tr({"Disabled", "已停用"})},
                            status.Get() == "enabled"   ? 1
                            : status.Get() == "disabled" ? 2
                                                         : 0)
                .OnChanged([=](std::size_t position) {
                    status = position == 1 ? "enabled" : position == 2 ? "disabled" : std::string{};
                }),
            Button(tr({"Add relay", "新增中转站"})).OnClick([=] {
                editor = ProviderEditor{.open = true, .creating = true};
            }),
        }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Center)),
        Row {
            // Three counts an operator asks before scrolling. The first tile
            // carries the filter ratio once a filter is on, so "2 of 5" is
            // visible without counting the wall.
            SummaryTile(tr({"relays", "个中转站"}),
                        visible == providers.size()
                            ? std::to_string(providers.size())
                            : std::format("{} / {}", visible, providers.size())),
            SummaryTile(tr({"enabled", "已启用"}), std::to_string(enabled)),
            SummaryTile(tr({"protocols", "种协议"}), std::to_string(protocols)),
            Spacer().With(Grow()),
            Flow { std::move(chips) }.With(Spacing(6.0F)),
        }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Center)),
        presets.empty()
            ? View{}
            : Row {
                  Caption(tr({"From a plugin:", "从插件添加："})),
                  Flow {
                      ForEach(presets, [=](const ProviderPreset &preset) {
                          return TonalBtn(
                              Button(preset.name).OnClick([=] {
                                  editor = ProviderEditor{.open = true,
                                                          .creating = true,
                                                          .seed = presetProvider(preset, providers)};
                              }),
                              true);
                      }),
                  }.With(Spacing(6.0F)),
              }.With(Spacing(6.0F), CrossAlign(CrossAxisAlignment::Center)),
    }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Stretch));
}

// ── routes: preview and apply an automatic mapping ──────────────────────────

// One proposed route. The name is editable because the grouping is a guess:
// the relay's own spelling is not always the name a client should ask for. The
// targets are individually tickable because a proposal is a fallback chain, and
// an operator may want the primary without the standby.
[[huxerui::composable]]
View MappingProposalRow(const MappingProposal &proposal, State<MappingPreview> mapping) {
    const std::string key = proposal.key;
    auto name = UseState(TextEditingValue::FromText(proposal.model));

    Views targets;
    for (const auto &target : proposal.targets) {
        targets.Add(Checkbox(std::format("{} · {}", target.provider, target.model),
                             target.selected)
                        .OnChanged([=](bool value) {
                            mapping.Update([&](MappingPreview &state) {
                                for (auto &entry : state.proposals) {
                                    if (entry.key != key) {
                                        continue;
                                    }
                                    for (auto &hop : entry.targets) {
                                        if (hop.provider == target.provider &&
                                            hop.model == target.model) {
                                            hop.selected = value;
                                        }
                                    }
                                }
                            });
                        }));
    }

    return Column {
        Row {
            Checkbox(tr({"Include", "包含"}), proposal.selected).OnChanged([=](bool value) {
                mapping.Update([&](MappingPreview &state) {
                    for (auto &entry : state.proposals) {
                        if (entry.key == key) {
                            entry.selected = value;
                        }
                    }
                });
            }),
            TextField(name)
                .Label(tr({"Route name", "路由名称"}))
                .With(Grow())
                .OnChanged([=](const TextEditingValue &next) {
                    name = next;
                    mapping.Update([&](MappingPreview &state) {
                        for (auto &entry : state.proposals) {
                            if (entry.key == key) {
                                entry.model = next.text;
                            }
                        }
                    });
                }),
        }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::End)),
        Column { std::move(targets) }.With(Spacing(1.0F), CrossAlign(CrossAxisAlignment::Stretch)),
    }.With(Spacing(2.0F), CrossAlign(CrossAxisAlignment::Stretch));
}

[[huxerui::composable]]
View MappingCard(PageData data, State<std::string> key, State<MappingPreview> mapping,
                 State<bool> mapping_open, std::function<void()> on_saved) {
    auto http = UseService<HttpClient>();
    auto busy = UseState(false);
    auto error = UseState(std::string{});
    auto tasks = UseTaskScope();
    auto probing = UseState(false);
    auto probe_note = UseState(std::string{});
    auto query = UseState(std::string{});
    auto search = UseState(TextEditingValue::FromText(std::string{}));
    const std::string credential = key;
    const ThemeSpec &theme = UseTheme();
    // Re-derived every frame rather than stored: renaming a route changes what
    // the check says, and the check is the only thing that can be wrong here.
    const std::string issue = mappingIssue(mapping->proposals, data.routes);
    std::vector<MappingProposal> visible;
    for (const auto &proposal : mapping->proposals) {
        if (mappingMatches(proposal, query.Get())) {
            visible.push_back(proposal);
        }
    }

    // One probe per enabled relay, all in flight at once; a relay that refuses
    // contributes nothing instead of blocking the rest. The batch rebuilds the
    // preview from what the relays actually advertise, so "discover" and "use
    // the configured models" are the same preview built from two sources.
    const auto discover = [=] {
        if (probing.Get() || busy.Get()) {
            return;
        }
        auto collected = std::make_shared<std::vector<Provider>>(data.providers);
        auto remaining = std::make_shared<std::size_t>(0);
        for (const auto &provider : *collected) {
            if (provider.enabled && !provider.id.empty()) {
                ++*remaining;
            }
        }
        if (*remaining == 0) {
            probe_note = tr({"No enabled relay to probe", "没有可探测的已启用中转站"});
            return;
        }
        const std::size_t total = *remaining;
        probing = true;
        probe_note = std::string{};
        for (std::size_t i = 0; i < collected->size(); ++i) {
            if (!(*collected)[i].enabled || (*collected)[i].id.empty()) {
                continue;
            }
            const std::string id = (*collected)[i].id;
            tasks.Launch([=]() -> Task<void> {
                Reply reply = co_await probeProvider(*http, credential, id);
                const std::vector<std::string> found =
                    reply.reachable() && reply.status == 200 ? probeModels(reply.body)
                                                             : std::vector<std::string>{};
                for (auto &provider : *collected) {
                    if (provider.id == id) {
                        provider.models = mergeDiscoveredModels(provider.models, found);
                    }
                }
                --*remaining;
                if (*remaining > 0) {
                    co_return;
                }
                mapping = buildMappingPreview(*collected, data.routes);
                probing = false;
                probe_note = std::format("{} {} {}", tr({"Discovered from", "已探测"}),
                                         total, tr({"relays", "个中转站"}));
            });
        }
    };

    return DialogCard(Column {
        Row {
            SectionTitle(tr({"Automatic model mapping", "自动模型映射"}))
                .With(Grow()),
            TonalBtn(
                Button(probing.Get() ? tr({"Discovering...", "探测中…"})
                                     : tr({"Discover from relays", "从中转站探测"}))
                    .With(Enabled(!probing.Get() && !busy.Get()))
                    .OnClick(discover),
                true),
            TextBtn(
                Button(tr({"Use configured models", "用已配置模型"}))
                    .With(Enabled(!probing.Get() && !busy.Get()))
                    .OnClick([=] {
                        mapping = buildMappingPreview(data.providers, data.routes);
                        probe_note = std::string{};
                    }),
                true),
        }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Center)),
        SearchField(search,
                    tr({"Search route name, relay or model...", "搜索路由名、中转站或模型…"}),
                    [=](const TextEditingValue &value) {
                        search = value;
                        query = value.text;
                    }),
        probe_note->empty() ? View{} : Caption(probe_note.Get()),
        ScrollView {
            Column {
                ForEach(visible, [=](const MappingProposal &proposal) {
                    return MappingProposalRow(proposal, mapping).Key(proposal.key);
                }),
            }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Stretch),
                   Padding(EdgeInsets{.right = 10.0F})),
        }.With(Frame{.max_height = 210.0F}, ScrollBar()),
        Row {
            issue.empty()
                ? Text(mapping->skipped == 0
                           ? std::string{tr({"Nothing skipped", "没有跳过"})}
                           : std::format("{} {}", mapping->skipped,
                                         tr({"already routed", "已存在路由"})),
                       TextRole::Label)
                      .With(Grow())
                : Row {
                      glyph(Ico::Alert, 13.0F, toneOf(theme, ToneRole::Warn).fg),
                      Text(issue, TextRole::Label).With(Grow()),
                  }.With(Spacing(6.0F), CrossAlign(CrossAxisAlignment::Center)),
            TextBtn(Button(tr({"Select all", "全选"})).OnClick([=] {
                mapping.Update([](MappingPreview &state) {
                    for (auto &entry : state.proposals) {
                        entry.selected = true;
                    }
                });
            })),
            TextBtn(Button(tr({"Select none", "全不选"})).OnClick([=] {
                mapping.Update([](MappingPreview &state) {
                    for (auto &entry : state.proposals) {
                        entry.selected = false;
                    }
                });
            }), true),
        }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Center)),
        Row {
            OutlinedBtn(Button(tr({"Cancel", "取消"})).OnClick([=] { mapping_open = false; })),
            Button(busy ? tr({"Applying...", "应用中…"}) : tr({"Apply", "应用"}))
                .With(Enabled(!busy && issue.empty()))
                .OnClick([=] {
                    if (busy || !issue.empty()) {
                        return;
                    }
                    busy = true;
                    error = std::string{};
                    tasks.Launch([=]() -> Task<void> {
                        std::string problem;
                        const std::string document =
                            applyMapping(data.config_json, mapping.Get(), problem);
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
                        mapping_open = false;
                        on_saved();
                    });
                }),
        }.With(Spacing(10.0F)),
        error->empty() ? View{} : ErrorText(error.Get()),
    }.With(Spacing(12.0F), CrossAlign(CrossAxisAlignment::Stretch)));
}

// ── routes: add, edit, remove ──────────────────────────────────────────────

struct RouteEditor {
    bool open = false;
    bool creating = false;
    std::size_t index = 0;
    std::string model;
};

struct RouteRemoval {
    bool open = false;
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
    auto enabled = UseState(initial.enabled);
    auto policy = UseState(initial.policy);
    // The chain is edited as a list, never as text: the previous editor asked
    // the operator to type `relay · model` with a Unicode middle dot, which no
    // keyboard has, and a typo there silently pointed the route at nothing.
    auto chain = UseStateList(initial.targets);
    std::vector<std::string> initial_kinds;
    initial_kinds.reserve(initial.targets.size());
    for (const auto &t : initial.targets) {
        const std::string k = targetKind(t);
        initial_kinds.push_back(k.empty() ? "provider" : k);
    }
    auto hop_kinds = UseStateList(std::move(initial_kinds));

    const std::vector<std::string> policies = routePolicyChoices(data.config_json);
    const std::string server_policy = routingPolicyOf(data.config_json);
    const std::vector<std::string> groups = allGroupNames(data.providers);
    std::vector<std::string> provider_ids;
    for (const auto &provider : data.providers) {
        provider_ids.push_back(provider.id);
    }
    std::vector<std::string> route_names;
    for (const auto &route : data.routes) {
        if (creating || route.model != seed.model) {
            route_names.push_back(route.model);
        }
    }

    const auto close = [=] {
        if (!busy) {
            editor.Update([](RouteEditor &state) { state.open = false; });
        }
    };

    Views hops;
    for (std::size_t i = 0; i < chain.Size(); ++i) {
        const RouteTarget target = chain.At(i);
        const std::string inferred_kind = targetKind(target);
        const std::string kind =
            !inferred_kind.empty()
                ? inferred_kind
                : (i < hop_kinds.Size() && !hop_kinds.At(i).empty() ? hop_kinds.At(i)
                                                                    : std::string{"provider"});
        std::vector<std::string> names =
            kind == "group" ? groups : kind == "route" ? route_names : provider_ids;
        // A hop pointing at something that no longer exists keeps its name in
        // the list, so opening the editor does not silently retarget it.
        const std::string current = targetName(target);
        if (!current.empty() && std::ranges::find(names, current) == names.end()) {
            names.insert(names.begin(), current);
        }
        if (names.empty()) {
            names.emplace_back();
        }
        std::vector<std::string> models{"", target.model};
        if (target.model.empty()) {
            models.pop_back();
        }
        for (const auto &one : targetModels(target, data.providers)) {
            if (std::ranges::find(models, one) == models.end()) {
                models.push_back(one);
            }
        }
        const auto found_name = std::ranges::find(names, current);
        const std::size_t selected_name =
            found_name != names.end() ? static_cast<std::size_t>(found_name - names.begin()) : 0;
        const auto selected_model =
            static_cast<std::size_t>(std::ranges::find(models, target.model) - models.begin());
        const auto selected_policy =
            static_cast<std::size_t>(std::ranges::find(policies, target.policy) - policies.begin());
        const std::string problem = targetProblem(target, data.providers, data.routes);
        const std::size_t members = enabledGroupMembers(target, data.providers);

        Views steps;
        steps.Add(Caption(std::format("{}", i + 1)).With(Frame{.width = 18.0F}));
        const std::vector<std::string> kinds{"provider", "group", "route"};
        steps.Add(Select(kinds, kind == "group" ? 1 : kind == "route" ? 2 : 0,
                         [](const std::string &item) { return Text(item); })
                      .Label(tr({"Kind", "类型"}))
                      .With(Frame{.width = 132.0F})
                      .OnChanged([=](std::size_t position) {
                          RouteTarget next = chain.At(i);
                          const std::string wanted =
                              position == 1 ? "group" : position == 2 ? "route" : "provider";
                          switchTargetKind(next, wanted, provider_ids, groups, route_names);
                          if (i < hop_kinds.Size()) {
                              hop_kinds.Set(i, wanted);
                          }
                          chain.Set(i, std::move(next));
                      }));
        steps.Add(Select(names, selected_name, [](const std::string &item) {
                      return Text(item.empty() ? std::string{tr({"(none)", "（未选）"})} : item);
                  })
                      .Label(kind == "group" ? tr({"Group", "分组"})
                             : kind == "route" ? tr({"Route", "路由"})
                                               : tr({"Relay", "中转站"}))
                      .With(Grow())
                      .OnChanged([=](std::size_t position) {
                          if (position >= names.size()) {
                              return;
                          }
                          RouteTarget next = chain.At(i);
                          setTargetName(next, kind, names[position]);
                          chain.Set(i, std::move(next));
                      }));
        steps.Add(Select(models, selected_model, [](const std::string &item) {
                      return Text(item.empty() ? std::string{tr({"route's own model", "路由自身模型"})}
                                               : item);
                  })
                      .Label(tr({"Upstream model", "上游模型"}))
                      .With(Frame{.width = 200.0F})
                      .OnChanged([=](std::size_t position) {
                          if (position >= models.size()) {
                              return;
                          }
                          RouteTarget next = chain.At(i);
                          next.model = models[position];
                          chain.Set(i, std::move(next));
                      }));
        steps.Add(Select(policies, selected_policy, [=](const std::string &item) {
                      return Text(item.empty()
                                      ? std::format("{} ({})", tr({"inherit", "继承"}), server_policy)
                                      : item);
                  })
                      .Label(tr({"Policy", "策略"}))
                      .With(Frame{.width = 150.0F})
                      .OnChanged([=](std::size_t position) {
                          if (position >= policies.size()) {
                              return;
                          }
                          RouteTarget next = chain.At(i);
                          next.policy = policies[position];
                          chain.Set(i, std::move(next));
                      }));
        steps.Add(IconButton(ImageVariant{icon(Ico::ArrowUp)}, tr({"Move up", "上移"}))
                      .With(Enabled(i > 0))
                      .OnClick([=] {
                          if (i > 0) {
                              chain.Move(i, i - 1);
                              if (i < hop_kinds.Size()) {
                                  hop_kinds.Move(i, i - 1);
                              }
                          }
                      }));
        steps.Add(IconButton(ImageVariant{icon(Ico::ArrowDown)}, tr({"Move down", "下移"}))
                      .With(Enabled(i + 1 < chain.Size()))
                      .OnClick([=] {
                          if (i + 1 < chain.Size()) {
                              chain.Move(i, i + 1);
                              if (i + 1 < hop_kinds.Size()) {
                                  hop_kinds.Move(i, i + 1);
                              }
                          }
                      }));
        steps.Add(IconButton(ImageVariant{icon(Ico::Trash)}, tr({"Delete this hop", "删除这一跳"}))
                      .OnClick([=] {
                          chain.Erase(i);
                          if (i < hop_kinds.Size()) {
                              hop_kinds.Erase(i);
                          }
                      }));

        hops.Add(TonalCard(Column {
            Row { std::move(steps) }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::End)),
            problem.empty()
                ? (members > 0 ? View{Caption(std::format("{} {}", members,
                                                          tr({"enabled relays in this group",
                                                              "个已启用中转站在此分组"})))}
                               : View{})
                : View{Row {
                      glyph(Ico::Alert, 13.0F, toneOf(UseTheme(), ToneRole::Warn).fg),
                      Caption(problem),
                  }.With(Spacing(6.0F), CrossAlign(CrossAxisAlignment::Center))},
        }.With(Spacing(6.0F), CrossAlign(CrossAxisAlignment::Stretch)))
                      .Key(static_cast<std::uint64_t>(i)));
    }

    return DialogCard(Column {
        SectionTitle(creating ? tr({"Add route", "新增路由"}) : tr({"Edit route", "编辑路由"}),
                     tr({"The chain is tried top to bottom; the first hop that answers wins.",
                         "目标链自上而下尝试，第一个应答的跳生效。"})),
        TextField(model).Label(tr({"Model name or wildcard", "模型名或通配符"})).OnChanged(
            [model](const TextEditingValue &value) { model = value; }),
        Row {
            Select(policies, static_cast<std::size_t>(
                                 std::ranges::find(policies, policy.Get()) - policies.begin()),
                   [=](const std::string &item) {
                       return Text(item.empty()
                                       ? std::format("{} ({})", tr({"inherit", "继承"}), server_policy)
                                       : item);
                   })
                .Label(tr({"Policy", "策略"}))
                .With(Grow())
                .OnChanged([=](std::size_t position) {
                    if (position < policies.size()) {
                        policy = policies[position];
                    }
                }),
            Switch(tr({"Enabled", "启用"}), enabled).OnChanged(
                [enabled](bool value) { enabled = value; }),
        }.With(Spacing(12.0F), CrossAlign(CrossAxisAlignment::Center)),
        Divider(),
        Row {
            SectionTitle(tr({"Targets", "目标"})).With(Grow()),
            TonalBtn(Button(tr({"Add target", "新增目标"})).OnClick([=] {
                RouteTarget blank;
                if (!data.providers.empty()) {
                    blank.provider = data.providers.front().id;
                }
                chain.PushBack(std::move(blank));
                hop_kinds.PushBack("provider");
            }), true),
        }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Center)),
        ScrollView {
            Column {
                chain.Empty()
                    ? View{Caption(tr({"A route needs at least one target.",
                                       "路由至少需要一个目标。"}))}
                    : View{Column { std::move(hops) }.With(
                          Spacing(8.0F), CrossAlign(CrossAxisAlignment::Stretch))},
            }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Stretch),
                   Padding(EdgeInsets{.right = 12.0F})),
        }.With(Frame{.height = 300.0F}, ScrollBar()),
        error->empty() ? View{} : ErrorText(error.Get()),
        Row {
            OutlinedBtn(Button(tr({"Cancel", "取消"})).OnClick(close)),
            Button(busy ? tr({"Saving...", "保存中…"}) : tr({"Save", "保存"}))
                .With(Enabled(!busy))
                .OnClick([=] {
                    if (busy) {
                        return;
                    }
                    RouteDraft draft;
                    draft.model = model->text;
                    draft.policy = policy.Get();
                    draft.enabled = enabled.Get();
                    draft.targets.assign(chain.begin(), chain.end());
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
        }.With(Spacing(10.0F), MainAlign(MainAxisAlignment::End)),
    }.With(Spacing(12.0F), CrossAlign(CrossAxisAlignment::Stretch)));
}

[[huxerui::composable]]
// One hop, drawn as a numbered step. The chain is the answer to "what happens
// to my request", so it is shown as the request's path, not as a comma list:
// `1 Primary ──▶ 2 @fallbacks`. A hop that cannot serve says so on the hop.
View HopStep(const RouteTarget &hop, std::size_t number, PageData data) {
    const ThemeSpec &theme = UseTheme();
    const std::string problem = targetProblem(hop, data.providers, data.routes);
    const bool group = !hop.group.empty();
    const bool forward = !hop.route.empty();
    const std::string name = targetName(hop);
    const std::size_t members = enabledGroupMembers(hop, data.providers);

    Views caption;
    if (!hop.model.empty()) {
        caption.Add(Mono(hop.model, 11.5F, theme.colors.on_surface_variant));
    }
    if (group) {
        caption.Add(Caption(std::format("{} {}", members,
                                        tr({"enabled relays", "个已启用中转站"}))));
    }
    if (forward) {
        caption.Add(Caption(tr({"forwards to another route", "转发到另一条路由"})));
    }
    if (!hop.policy.empty()) {
        caption.Add(BadgePill(hop.policy, ToneRole::Info));
    }

    Views header;
    header.Add(Row {
                   Text(std::format("{}", number), TextRole::Label)
                       .Style(TextStyle{.font = Font::System(11.5F).WithWeight(FontWeight::SemiBold),
                                        .foreground = theme.colors.on_primary_container}),
               }
                   .With(Frame{.width = 22.0F, .height = 22.0F},
                         MainAlign(MainAxisAlignment::Center),
                         CrossAlign(CrossAxisAlignment::Center),
                         Background(theme.colors.primary_container),
                         CornerRadius(theme.shapes.full)));
    header.Add(glyph(group ? Ico::Providers : forward ? Ico::Routes : Ico::Activity, 13.0F,
                     theme.colors.on_surface_variant));
    header.Add(Mono(name.empty() ? std::string{tr({"(empty)", "（空）"})} : name, 13.0F,
                    problem.empty() ? theme.colors.on_surface : toneOf(theme, ToneRole::Warn).fg)
                   .With(Grow()));

    View body = Column {
        Row { std::move(header) }.With(Spacing(7.0F), CrossAlign(CrossAxisAlignment::Center)),
        caption.Size() == 0
            ? View{}
            : View{Row { std::move(caption) }.With(Spacing(8.0F),
                                                   CrossAlign(CrossAxisAlignment::Center))},
        problem.empty()
            ? View{}
            : View{Row {
                  glyph(Ico::Alert, 12.0F, toneOf(theme, ToneRole::Warn).fg),
                  Caption(problem),
              }.With(Spacing(5.0F), CrossAlign(CrossAxisAlignment::Center))},
    }.With(Spacing(4.0F), CrossAlign(CrossAxisAlignment::Stretch));

    // Stacked, not side by side: the chain is read top to bottom, and a hop
    // that carries a problem needs the width to say what it is.
    return TonalCard(std::move(body), !problem.empty());
}

[[huxerui::composable]]
View RouteCard(const Route &route, std::size_t index, PageData data, State<std::string> key,
               State<RouteEditor> editor, State<RouteRemoval> removal,
               std::function<void()> on_changed) {
    const ThemeSpec &theme = UseTheme();
    auto http = UseService<HttpClient>();
    auto busy = UseState(false);
    auto report = UseState(std::string{});
    auto tasks = UseTaskScope();
    const std::string credential = key;
    const std::string model = route.model;

    // One writer for the switch and for nothing else: the card's other actions
    // open dialogs, and a failure there belongs to the dialog, not here.
    const auto toggle = [=](bool wanted) {
        if (busy) {
            return;
        }
        busy = true;
        report = std::string{};
        std::string problem;
        const std::string document = setRouteEnabled(data.config_json, model, wanted, problem);
        if (!problem.empty()) {
            busy = false;
            report = problem;
            return;
        }
        tasks.Launch([=]() -> Task<void> {
            Reply reply = co_await saveConfig(*http, credential, document);
            busy = false;
            if (!reply.ok()) {
                report = reply.reachable() ? formatSaveReply(reply.status, reply.body)
                                           : reply.transport_error;
                co_return;
            }
            on_changed();
        });
    };

    // The connector between hops is what makes the list read as one path
    // rather than as N unrelated cards: `1 Primary` then an arrow then
    // `2 Fallback`. Stacked vertically (a hop needs the width to name itself),
    // so the arrow points down the page, not across it.
    Views hops;
    for (std::size_t i = 0; i < route.targets.size(); ++i) {
        if (i > 0) {
            hops.Add(Row {
                glyph(Ico::ArrowDown, 13.0F, theme.colors.on_surface_variant),
                Caption(tr({"then", "然后"})),
            }.With(Spacing(6.0F), CrossAlign(CrossAxisAlignment::Center),
                   Padding(EdgeInsets{.left = 14.0F})));
        }
        hops.Add(HopStep(route.targets[i], i + 1, data));
    }

    Views head;
    head.Add(Row { glyph(Ico::Routes, 15.0F, theme.colors.on_primary_container) }
                 .With(Frame{.width = 30.0F, .height = 30.0F},
                       MainAlign(MainAxisAlignment::Center),
                       CrossAlign(CrossAxisAlignment::Center),
                       Background(theme.colors.primary_container),
                       CornerRadius(theme.shapes.small)));
    head.Add(Mono(model, 13.5F).With(Grow()));
    head.Add(Switch(tr({"Enabled", "启用"}), route.enabled).OnChanged(toggle));

    return Card(Column {
        Row { std::move(head) }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Center)),
        Row {
            route.policy.empty()
                ? BadgePill(std::format("{} · {}", tr({"policy", "策略"}),
                                        routingPolicyOf(data.config_json)),
                            ToneRole::Info)
                : BadgePill(route.policy, ToneRole::Ok),
            model.find('*') != std::string::npos
                ? BadgePill(tr({"wildcard", "通配"}), ToneRole::Warn)
                : View{},
            Caption(std::format("{} {}", route.targets.size(),
                                tr({"targets", "个目标"}))),
        }.With(Spacing(6.0F), CrossAlign(CrossAxisAlignment::Center)),
        route.targets.empty()
            ? View{Row {
                  glyph(Ico::Alert, 13.0F, toneOf(theme, ToneRole::Error).fg),
                  Caption(tr({"This route has no targets and will not be saved.",
                              "该路由没有目标，保存会被拒绝。"})),
              }.With(Spacing(6.0F), CrossAlign(CrossAxisAlignment::Center))}
            : View{Column { std::move(hops) }.With(Spacing(6.0F),
                                                  CrossAlign(CrossAxisAlignment::Stretch))},
        Divider(),
        Row {
            TonalBtn(
                Button(tr({"Edit", "编辑"})).OnClick([=] {
                    editor = RouteEditor{.open = true, .creating = false, .index = index, .model = model};
                }),
                true),
            OutlinedBtn(
                Button(tr({"Duplicate", "复制"})).With(Enabled(!busy)).OnClick([=] {
                    if (busy) {
                        return;
                    }
                    busy = true;
                    report = std::string{};
                    RouteDraft draft = draftOf(route);
                    std::vector<std::string> taken;
                    for (const auto &item : data.routes) {
                        taken.push_back(item.model);
                    }
                    std::string candidate = std::format("{}-copy", model);
                    for (int suffix = 2; std::ranges::find(taken, candidate) != taken.end(); ++suffix) {
                        candidate = std::format("{}-copy-{}", model, suffix);
                    }
                    draft.model = candidate;
                    std::string problem;
                    const std::string document = addRoute(data.config_json, draft, problem);
                    if (!problem.empty()) {
                        busy = false;
                        report = problem;
                        return;
                    }
                    tasks.Launch([=]() -> Task<void> {
                        Reply reply = co_await saveConfig(*http, credential, document);
                        busy = false;
                        if (!reply.ok()) {
                            report = reply.reachable() ? formatSaveReply(reply.status, reply.body)
                                                       : reply.transport_error;
                            co_return;
                        }
                        on_changed();
                    });
                }),
                true),
            Spacer().With(Grow()),
            DangerBtn(
                Button(tr({"Remove", "删除"})).With(Enabled(!busy)).OnClick([=] {
                    removal = RouteRemoval{.open = true, .model = model};
                }),
                false),
        }.With(Spacing(6.0F), CrossAlign(CrossAxisAlignment::Center)),
        report->empty() ? View{} : Caption(report.Get()),
    }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Stretch)));
}

[[huxerui::composable]]
View RemoveRouteCard(RouteRemoval target, PageData data, State<std::string> key,
                     State<RouteRemoval> removal, std::function<void()> on_removed) {
    auto http = UseService<HttpClient>();
    auto busy = UseState(false);
    auto error = UseState(std::string{});
    auto tasks = UseTaskScope();
    const std::string credential = key;

    std::vector<std::string> dependents;
    for (const auto &route : data.routes) {
        for (const auto &hop : route.targets) {
            if (hop.route == target.model) {
                dependents.push_back(route.model);
                break;
            }
        }
    }

    return DialogCard(Column {
        SectionTitle(std::format("{} {}", tr({"Remove route", "删除路由"}), target.model)),
        dependents.empty()
            ? View{Caption(tr({"No other route forwards to this one.",
                               "没有其他路由转发到它。"}))}
            : Column {
                  Caption(tr({"These routes forward to it and will stop resolving:",
                              "这些路由转发到它，删除后将无法解析："})),
                  Flow {
                      ForEach(dependents, [](const std::string &name) {
                          return BadgePill(name, ToneRole::Warn);
                      }),
                  }.With(Spacing(6.0F)),
              }.With(Spacing(6.0F), CrossAlign(CrossAxisAlignment::Stretch)),
        error->empty() ? View{} : ErrorText(error.Get()),
        Row {
            OutlinedBtn(Button(tr({"Cancel", "取消"})).OnClick([=] { removal = RouteRemoval{}; })),
            DangerBtn(
                Button(busy ? tr({"Removing...", "删除中…"}) : tr({"Remove", "删除"}))
                    .With(Enabled(!busy))
                    .OnClick([=] {
                        if (busy) {
                            return;
                        }
                        busy = true;
                        error = std::string{};
                        tasks.Launch([=]() -> Task<void> {
                            std::string problem;
                            const std::string document =
                                removeRoute(data.config_json, target.model, problem);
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
                            removal = RouteRemoval{};
                            on_removed();
                        });
                    }),
                true),
        }.With(Spacing(8.0F), MainAlign(MainAxisAlignment::End)),
    }.With(Spacing(12.0F), CrossAlign(CrossAxisAlignment::Stretch)));
}

// ── plugins: install from disk, options ────────────────────────────────────

struct PluginInstall {
    bool open = false;
    std::string folder;
    std::string id;
    std::string error;
    bool directory = true;
    std::optional<FileReference> source;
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

    return DialogCard(Column {
        SectionTitle(tr({"Install a plugin", "安装插件"}),
                     tr({"Pick one `.js`/`.mjs` file or an unpacked directory. Its text is read here and "
                         "sent to the gateway; the gateway never reads a path on its own.",
                         "选择一个 `.js`/`.mjs` 文件或解包后的目录。文本内容在这里读取后发给网关；"
                         "网关自己不会去读任何路径。"})),
        Row {
            TextField(folder).Label(tr({"File or directory", "文件或目录"})).With(Grow())
                .OnChanged([folder](const TextEditingValue &value) { folder = value; }),
            OutlinedBtn(
                Button(tr({"Choose file...", "选择文件…"}))
                    .With(Enabled(picker->CanOpenFiles()))
                    .OnClick([=] {
                        install.Update([](PluginInstall &state) { state.directory = false; });
                        tasks.Launch([=]() -> Task<void> {
                            std::optional<FileReference> chosen = co_await picker->OpenFileAsync(
                                FilePickerFilter{.name = tr({"JavaScript plugin", "JavaScript 插件"}),
                                                 .extensions = {"js", "mjs"},
                                                 .content_types = {"text/javascript", "application/javascript"}});
                            if (!chosen) {
                                co_return;
                            }
                            std::string label = chosen->Name();
                            if (label.empty()) {
                                if (std::optional<File> file = chosen->AsFile(); file) {
                                    label = file->Path();
                                }
                            }
                            folder = TextEditingValue::FromText(label);
                            install.Update([&](PluginInstall &state) {
                                state.directory = false;
                                state.folder = label;
                                state.source = chosen;
                                state.error.clear();
                            });
                        });
                    }),
                true),
            OutlinedBtn(
                Button(tr({"Choose folder...", "选择目录…"}))
                    .With(Enabled(picker->CanOpenDirectories(false)))
                    .OnClick([=] {
                        install.Update([](PluginInstall &state) { state.directory = true; });
                        tasks.Launch([=]() -> Task<void> {
                            std::optional<FileReference> chosen = co_await picker->OpenDirectoryAsync();
                            if (!chosen) {
                                co_return;
                            }
                            std::string label = chosen->Name();
                            if (label.empty()) {
                                if (std::optional<File> directory = chosen->AsFile(); directory) {
                                    label = directory->Path();
                                }
                            }
                            folder = TextEditingValue::FromText(label);
                            install.Update([&](PluginInstall &state) {
                                state.directory = true;
                                state.folder = label;
                                state.source = chosen;
                                state.error.clear();
                            });
                        });
                    }),
                true),
        }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Center)),
        TextField(id).Label(tr({"Plugin id (optional)", "插件 id（可选）"})).OnChanged(
            [id](const TextEditingValue &value) { id = value; }),
        install->error.empty() ? View{} : ErrorText(install->error),
        Row {
            OutlinedBtn(Button(tr({"Cancel", "取消"})).OnClick([=] {
                if (!busy) {
                    install.Update([](PluginInstall &state) { state.open = false; });
                }
            })),
            Spacer().With(Grow()),
            Button(busy ? tr({"Installing...", "安装中…"}) : tr({"Install", "安装"}))
                .With(Enabled(!busy && !folder->text.empty()))
                .OnClick([=] {
                    if (busy) {
                        return;
                    }
                    const std::string wanted = id->text;
                    if (!wanted.empty() && !validPluginId(wanted)) {
                        install.Update([](PluginInstall &state) {
                            state.error = tr({"Use lowercase letters, digits, underscores and hyphens for the plugin id.",
                                              "插件 ID 只能用小写字母、数字、下划线和连字符。"});
                        });
                        return;
                    }
                    busy = true;
                    const std::optional<FileReference> source = install->source;
                    const std::string path = folder->text;
                    const bool is_directory = install->directory;
                    install.Update([](PluginInstall &state) { state.error.clear(); });
                    tasks.Launch([=]() -> Task<void> {
                        // Reading is local; the request carries file contents so the
                        // gateway never resolves a path on its own.
                        std::vector<std::pair<std::string, std::string>> files;
                        std::string problem;
                        const auto pluginFile = [](const std::string &name) {
                            return name.ends_with(".js") || name.ends_with(".mjs") ||
                                   name == "package.json" || name == "gale.json";
                        };
                        if (source) {
                            if (!is_directory) {
                                const std::string name = source->Name();
                                if (!name.ends_with(".js") && !name.ends_with(".mjs")) {
                                    problem = tr({"Choose a `.js` or `.mjs` file", "请选择 `.js` 或 `.mjs` 文件"});
                                } else {
                                    IoResult<std::string> content = co_await source->ReadStringAsync();
                                    if (!content.Succeeded()) {
                                        problem = content.Error().message;
                                    } else {
                                        files.emplace_back(name, std::move(content).Value());
                                    }
                                }
                            } else {
                                IoResult<std::vector<FileReference>> children = co_await source->ListChildrenAsync();
                                if (!children.Succeeded()) {
                                    problem = children.Error().message;
                                } else {
                                    for (const FileReference &child : children.Value()) {
                                        const std::string name = child.Name();
                                        if (!pluginFile(name)) {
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
                            }
                        } else if (!is_directory) {
                            const File script{path};
                            const std::string name = script.Name();
                            if (!name.ends_with(".js") && !name.ends_with(".mjs")) {
                                problem = tr({"Choose a `.js` or `.mjs` file", "请选择 `.js` 或 `.mjs` 文件"});
                            } else {
                                IoResult<std::string> content = co_await script.ReadStringAsync();
                                if (!content.Succeeded()) {
                                    problem = content.Error().message;
                                } else {
                                    files.emplace_back(name, std::move(content).Value());
                                }
                            }
                        } else {
                            const File root{path};
                            IoResult<std::vector<File>> children = root.ListChildren();
                            if (!children.Succeeded()) {
                                problem = children.Error().message;
                            } else {
                                for (const File &child : children.Value()) {
                                    const std::string name = child.Name();
                                    if (!pluginFile(name)) {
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
                        }
                        if (problem.empty() && files.empty()) {
                            problem = tr({"That path has no plugin files", "该路径下没有插件文件"});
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
    std::vector<PluginField> fields;
    std::vector<PluginAction> actions;
    bool form = false;
    bool action_confirm = false;
    std::string action_key;
    std::vector<Metric> action_values;
    std::string action_error;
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
            TonalBtn(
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
                                error = tr({"This plugin is not available", "该插件当前不可用"});
                                co_return;
                            }
                            options = PluginOptions{.open = true, .id = found->id,
                                                    .options = found->options,
                                                    .fields = found->fields,
                                                    .actions = found->actions,
                                                    .form = !found->fields.empty()};
                        });
                    }),
                true),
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
            OutlinedBtn(
                Button(tr({"Preview", "预览"}))
                    .With(Enabled(!probe->text.empty()))
                    .OnClick([=] { evaluate(probe.Get()); }),
                true),
        }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Center)),
        result->empty() ? View{}
                        : failed.Get()
                              ? ErrorText(result.Get())
                              : Text(std::format("{} → {}", probe->text, result.Get())),
    }.With(Spacing(6.0F), CrossAlign(CrossAxisAlignment::Stretch));
}

using PluginMapRows = std::vector<PluginMapRowData>;

[[huxerui::composable]]
View PluginMapRowWidget(std::size_t index, State<PluginMapRows> rows,
                        std::function<void()> on_change) {
    auto key = UseState(TextEditingValue::FromText(
        index < rows->size() ? rows->at(index).fields.first : std::string{}));
    auto value = UseState(TextEditingValue::FromText(
        index < rows->size() ? rows->at(index).fields.second : std::string{}));
    return Row {
        TextField(key)
            .Label(tr({"Key", "键"}))
            .With(Frame{.width = 220.0F})
            .OnChanged([=](const TextEditingValue &next) {
                key = next;
                rows.Update([=](PluginMapRows &state) {
                    if (index < state.size()) state[index].fields.first = next.text;
                });
                on_change();
            }),
        TextField(value)
            .Label(tr({"Value", "值"}))
            .With(Grow())
            .OnChanged([=](const TextEditingValue &next) {
                value = next;
                rows.Update([=](PluginMapRows &state) {
                    if (index < state.size()) state[index].fields.second = next.text;
                });
                on_change();
            }),
        IconButton(ImageVariant{icon(Ico::Trash)}, tr({"Delete row", "删除这一行"}))
            .OnClick([=] {
                rows.Update([=](PluginMapRows &state) {
                    if (index < state.size()) {
                        state.erase(state.begin() + static_cast<std::ptrdiff_t>(index));
                    }
                });
                on_change();
            }),
    }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Center));
}

[[huxerui::composable]]
View PluginMapField(const PluginField &field, std::string value,
                    State<std::vector<std::string>> values, std::size_t index) {
    auto rows = UseState(pluginMapRows(value));
    const auto commit = [=] {
        values.Update([=](std::vector<std::string> &state) {
            if (index < state.size()) state[index] = joinPluginMapRows(rows.Get());
        });
    };
    return Column {
        SectionTitle(field.label.empty() ? field.key : field.label),
        ForEach(std::views::iota(std::size_t{0}, rows->size()), [=](std::size_t row) {
            return PluginMapRowWidget(row, rows, commit).Key(rows->at(row).id);
        }),
        TonalBtn(
            Button(tr({"Add row", "添加一行"})).OnClick([=] {
                rows.Update([](PluginMapRows &state) {
                    state.push_back({.id = detail::nextRowId(), .fields = {}});
                });
                commit();
            }),
            true),
        field.hint.empty() ? View{} : Caption(field.hint),
    }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Stretch));
}

[[huxerui::composable]]
View PluginFieldControl(const PluginField &field, std::string value,
                        State<std::vector<std::string>> values, std::size_t index) {
    const std::string label = field.label.empty() ? field.key : field.label;
    if (field.kind == "string-map") {
        return PluginMapField(field, std::move(value), values, index);
    }
    if (field.kind == "boolean") {
        return Switch(label, value == "true").OnChanged([=](bool on) {
            values.Update([=](std::vector<std::string> &state) {
                if (index < state.size()) state[index] = on ? "true" : "false";
            });
        });
    }
    auto text = UseState(TextEditingValue::FromText(value));
    return Column {
        TextField(text)
            .Label(label)
            .With(Frame{.height = field.kind == "string-list" ? 96.0F : 46.0F})
            .OnChanged([=](const TextEditingValue &next) {
                text = next;
                values.Update([=](std::vector<std::string> &state) {
                    if (index < state.size()) state[index] = next.text;
                });
            }),
        field.hint.empty() ? View{} : Caption(field.hint),
    }.With(Spacing(4.0F), CrossAlign(CrossAxisAlignment::Stretch));
}

[[huxerui::composable]]
View PluginFieldsForm(const std::vector<PluginField> &fields, State<std::vector<std::string>> values) {
    Views controls;
    for (std::size_t i = 0; i < fields.size(); ++i) {
        const std::string value = i < values->size() ? values->at(i) : std::string{};
        controls.Add(PluginFieldControl(fields[i], value, values, i).Key(fields[i].key));
    }
    return Column { std::move(controls) }
        .With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Stretch));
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
    const bool use_form = !editor->fields.empty() && editor->form;
    std::vector<PluginField> active_fields =
        use_form ? editor->fields : std::vector<PluginField>{};
    std::vector<std::string> initial_values;
    Json previous = Json::object();
    if (use_form) {
        previous = Json::parse(editor->options, nullptr, false);
        for (const auto &field : active_fields) {
            std::string value;
            if (previous.is_object()) {
                const auto it = previous.find(field.key);
                if (it != previous.end()) {
                    if (it->is_string()) value = it->get<std::string>();
                    else if (it->is_boolean()) value = it->get<bool>() ? "true" : "false";
                    else if (it->is_number()) value = it->dump();
                    else value = it->dump(2);
                }
            }
            if (value.empty() && field.kind == "string-map") {
                if (field.key == "mapping" && previous.is_object()) {
                    const auto nested = previous.find("mapping");
                    if (nested != previous.end() && nested->is_object()) {
                        for (auto entry = nested->begin(); entry != nested->end(); ++entry) {
                            if (!value.empty()) value += "\n";
                            value += entry.key() + "=" +
                                     (entry.value().is_string() ? entry.value().get<std::string>()
                                                                : entry.value().dump());
                        }
                    }
                } else if (previous.is_object()) {
                    const auto nested = previous.find(field.key);
                    if (nested != previous.end() && nested->is_object()) {
                        for (auto entry = nested->begin(); entry != nested->end(); ++entry) {
                            if (!value.empty()) value += "\n";
                            value += entry.key() + "=" +
                                     (entry.value().is_string() ? entry.value().get<std::string>()
                                                                : entry.value().dump());
                        }
                    }
                }
            }
            if (value.empty() && field.kind == "string-list" && previous.is_object()) {
                const auto nested = previous.find(field.key);
                if (nested != previous.end() && nested->is_array()) {
                    for (const auto &item : *nested) {
                        if (!value.empty()) value += "\n";
                        value += item.is_string() ? item.get<std::string>() : item.dump();
                    }
                }
            }
            initial_values.push_back(std::move(value));
        }
    }
    auto form_values = UseState(std::move(initial_values));
    const auto sync_form_text = [=] {
        std::vector<PluginField> fields = active_fields;
        for (std::size_t i = 0; i < fields.size() && i < form_values->size(); ++i) {
            fields[i].value = form_values->at(i);
        }
        std::string problem;
        const std::string built = buildPluginOptionsFromForm(fields, previous);
        text = TextEditingValue::FromText(validatePluginOptions(fields, Json::parse(built, nullptr, false), problem));
        if (!problem.empty()) error = problem;
    };

    return DialogCard(Column {
        Row {
            SectionTitle(std::format("{} · {}", tr({"Plugin options", "插件选项"}), editor->id))
                .With(Grow()),
            editor->fields.empty() ? View{}
                                   : SegmentedButton({tr({"Form", "表单"}), tr({"JSON", "JSON"})},
                                                     editor->form ? 0 : 1)
                                         .OnChanged([editor, text](std::size_t index) {
                                             editor.Update([=](PluginOptions &state) {
                                                 state.form = index == 0;
                                             });
                                         }),
        }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Center)),
        Text(use_form ? tr({"Declared by the plugin. Switch to JSON for the raw document.",
                            "来自插件声明。切换到 JSON 可编辑原始文档。"})
                      : tr({"The plugin's own settings, as JSON. An invalid object stays in the field.",
                            "插件自己的设置，JSON 形式。格式不合法时内容会留在输入框里。"}),
             TextRole::Label),
        use_form ? View{ScrollView {
                       Column { PluginFieldsForm(active_fields, form_values) }
                           .With(Padding(EdgeInsets{.right = 10.0F}),
                                 CrossAlign(CrossAxisAlignment::Stretch)),
                   }.With(Frame{.height = 240.0F}, ScrollBar())}
                 : View{TextField(text)
                            .Label(tr({"Options", "选项"}))
                            .LineLimits(TextFieldLineLimits::MultiLine(6, 14))
                            .OnChanged([text](const TextEditingValue &value) { text = value; })},
        use_form ? View{TonalBtn(Button(tr({"Apply form", "应用表单"})).OnClick([=] {
            error = std::string{};
            sync_form_text();
        }), true)} : View{},
        editor->id == "model-map" ? View{MappingPreviewRow(text)} : View{},
        error->empty() ? View{} : ErrorText(error.Get()),
        Row {
            OutlinedBtn(Button(tr({"Cancel", "取消"})).OnClick([=] {
                if (!busy) {
                    editor.Update([](PluginOptions &state) { state.open = false; });
                }
            })),
            Spacer().With(Grow()),
            Button(busy ? tr({"Saving...", "保存中…"}) : tr({"Save", "保存"}))
                .With(Enabled(!busy))
                .OnClick([=] {
                    if (busy) return;
                    if (use_form) sync_form_text();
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
    std::vector<LoginEndpoint> endpoints;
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

    return DialogCard(Column {
        SectionTitle(std::format("{} · {}", tr({"Plugin login", "插件登录"}), flow->provider),
                     tr({"Open the address below, approve access, then paste the callback URL "
                         "the browser was sent to. Nothing is read from the gateway until then.",
                         "打开下面的地址并授权，然后粘贴浏览器跳转到的回调地址。在此之前不会向网关读取任何内容。"})),
        SelectionArea {
            Text(flow->url.empty() ? std::string{"—"} : flow->url, TextRole::Label),
        }.With(Padding(10.0F), Background(UseTheme().colors.surface_container),
               CornerRadius(UseTheme().shapes.small)),
        Row {
            TonalBtn(
                Button(tr({"Copy address", "复制地址"}))
                    .With(Enabled(!flow->url.empty()))
                    .OnClick([=] { clipboard->WriteText(flow->url); }),
                true),
        },
        flow->endpoints.empty()
            ? View{}
            : Column {
                  SectionTitle(tr({"Login endpoints", "登录端点"})),
                  ForEach(flow->endpoints, [=](const LoginEndpoint &endpoint) {
                      return Row {
                          SelectionArea {
                              Text(endpoint.url.empty() ? endpoint.name
                                                        : std::format("{} · {}", endpoint.name,
                                                                      endpoint.url),
                                   TextRole::Label)
                          }
                              .With(Grow(), Padding(8.0F),
                                    Background(UseTheme().colors.surface_container_low),
                                    CornerRadius(6.0F)),
                          IconButton(ImageVariant{icon(Ico::Copy)}, tr({"Copy", "复制"}))
                              .OnClick([=] { clipboard->WriteText(endpoint.url); }),
                      }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Center));
                  }),
              }.With(Spacing(4.0F), CrossAlign(CrossAxisAlignment::Stretch)),
        TextField(callback).Label(tr({"Callback URL", "回调地址"})).OnChanged(
            [callback](const TextEditingValue &value) { callback = value; }).Key("login-callback"),
        Row {
            OutlinedBtn(Button(tr({"Close", "关闭"})).OnClick([=] {
                flow.Update([](LoginFlow &state) { state.open = false; });
            })),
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
            Spacer().With(Grow()),
            DangerBtn(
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
                false),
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

struct PluginRemoval {
    bool open = false;
    std::string id;
};

[[huxerui::composable]]
View RemovePluginCard(PluginRemoval target, PageData data, State<std::string> key,
                      State<PluginRemoval> removal, std::function<void()> on_removed) {
    auto http = UseService<HttpClient>();
    auto busy = UseState(false);
    auto error = UseState(std::string{});
    auto tasks = UseTaskScope();
    const std::string credential = key;
    const auto found = std::ranges::find_if(
        data.plugins, [&target](const Plugin &plugin) { return plugin.id == target.id; });
    const std::string name = found == data.plugins.end() ? target.id : found->id;

    return DialogCard(Column {
        SectionTitle(std::format("{} {}", tr({"Remove plugin", "卸载插件"}), name),
                     tr({"Removal can set cleanup_pending when some files could not be deleted.",
                         "卸载后若仍有文件无法删除，网关会标记 cleanup_pending。"})),
        error->empty() ? View{} : ErrorText(error.Get()),
        Row {
            OutlinedBtn(Button(tr({"Cancel", "取消"})).OnClick([=] { removal = PluginRemoval{}; })),
            DangerBtn(
                Button(busy ? tr({"Removing...", "卸载中…"}) : tr({"Remove", "卸载"}))
                    .With(Enabled(!busy))
                    .OnClick([=] {
                        if (busy) {
                            return;
                        }
                        busy = true;
                        error = std::string{};
                        tasks.Launch([=]() -> Task<void> {
                            Reply reply = co_await send(*http, credential, HttpMethod::Post,
                                                        "/plugins/remove",
                                                        pluginRemoveRequest(target.id));
                            busy = false;
                            if (!reply.ok()) {
                                error = reply.reachable() ? formatSaveReply(reply.status, reply.body)
                                                          : reply.transport_error;
                                co_return;
                            }
                            removal = PluginRemoval{};
                            on_removed();
                        });
                    }),
                true),
        }.With(Spacing(8.0F), MainAlign(MainAxisAlignment::End)),
    }.With(Spacing(12.0F), CrossAlign(CrossAxisAlignment::Stretch)));
}

[[huxerui::composable]]
View PluginRow(const Plugin &plugin, State<std::string> key, State<LoginFlow> flow,
               State<PluginOptions> options, State<PluginRemoval> removal,
               std::function<void()> on_changed) {
    auto http = UseService<HttpClient>();
    auto busy = UseState(false);
    auto run = UseState(PluginActionRun{});
    auto tasks = UseTaskScope();
    const std::string credential = key;
    const bool can_login = !plugin.login.empty();

    std::string state = plugin.enabled ? tr({"enabled", "已启用"}) : tr({"disabled", "已停用"});

    // One write at a time per row: a toggle and a remove fired together would
    // race on the same settings file, and the gateway serialises them anyway.
    const auto post = [=](std::string path, std::string body) {
        busy = true;
        run.Update([](PluginActionRun &state) { state.error.clear(); });
        tasks.Launch([=]() -> Task<void> {
            Reply reply = co_await send(*http, credential, HttpMethod::Post, std::move(path),
                                        std::move(body));
            busy = false;
            if (!reply.ok()) {
                // A failed toggle used to leave the switch where it was with no
                // explanation; show what the gateway said instead.
                const std::string problem =
                    reply.reachable() ? formatSaveReply(reply.status, reply.body)
                                      : reply.transport_error;
                run.Update([&](PluginActionRun &state) { state.error = problem; });
                co_return;
            }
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

    Views badges;
    if (!plugin.title.empty()) {
        badges.Add(BadgePill(plugin.title));
    }
    if (!plugin.login_status.empty()) {
        const ToneRole login_tone =
            plugin.login_status == "connected" ? ToneRole::Ok
            : plugin.login_status == "signed_out" ? ToneRole::Info
                                                  : ToneRole::Warn;
        badges.Add(BadgePill(plugin.login_status, login_tone, true));
    }
    if (plugin.failures > 0) {
        badges.Add(BadgePill(std::format("{} {}", plugin.failures,
                                         tr({"failures", "次失败"})), ToneRole::Error));
    }
    if (!plugin.version.empty()) {
        badges.Add(BadgePill(std::format("v{}", plugin.version), ToneRole::Info));
    }
    if (plugin.official) {
        badges.Add(BadgePill(tr({"official", "官方"}), ToneRole::Ok));
    }
    if (plugin.update_available && !plugin.latest_version.empty()) {
        badges.Add(BadgePill(std::format("{} {}", tr({"update", "可更新"}),
                                         plugin.latest_version),
                             ToneRole::Warn, true));
    }

    return Card(Column {
        Row {
            Column {
                Text(plugin.id, TextRole::Body)
                    .Style(TextStyle{.font = Font::Monospace(14.0F),
                                     .foreground = UseTheme().colors.on_surface})
                    .LineLimit(1),
                Caption(state),
                badges.Size() == 0 ? View{} : Flow { std::move(badges) }.With(Spacing(6.0F)),
                plugin.error.empty() ? View{} : ErrorText(plugin.error),
            }.With(Grow(), Spacing(4.0F), CrossAlign(CrossAxisAlignment::Stretch)),
            Switch(tr({"Enabled", "启用"}), plugin.enabled)
                .With(Enabled(!busy))
                .OnChanged([=](bool value) {
                    if (!busy && value != plugin.enabled) {
                        post("/plugins", pluginToggleRequest(plugin.id, value));
                    }
                }),
            OutlinedBtn(
                Button(plugin.login_status == "connected" ? tr({"Reconnect", "重新登录"})
                                                          : tr({"Log in", "登录"}))
                    .With(Enabled(!busy && can_login))
                    .OnClick([=] {
                        if (busy || !can_login) {
                            return;
                        }
                        busy = true;
                        // Start the flow with a placeholder id so the keyed card is
                        // already remounted for this plugin; a stale callback URL
                        // from the previous login must not survive into it.
                        flow = LoginFlow{.open = true,
                                         .provider = plugin.id,
                                         .id = "starting-" + plugin.id,
                                         .endpoints = plugin.login_endpoints};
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
                true),
            plugin.update_available
                ? TonalBtn(Button(tr({"Update", "更新"})).With(Enabled(!busy)).OnClick([=] {
                      post("/plugins/update", pluginUpdateRequest(plugin.id));
                  }), true)
                : View{},
            TonalBtn(
                Button(tr({"Options", "选项"})).OnClick([=] {
                    options = PluginOptions{.open = true, .id = plugin.id, .options = plugin.options,
                                            .fields = plugin.fields, .actions = plugin.actions,
                                            .form = !plugin.fields.empty()};
                }),
                true),
            DangerBtn(
                Button(tr({"Remove", "卸载"}))
                    .With(Enabled(!busy))
                    .OnClick([=] { removal = PluginRemoval{.open = true, .id = plugin.id}; }),
                false),
        }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Center)),
        // Provenance and the per-plugin update policy. The switch writes the
        // explicit "on"/"off" choice; the effective flag below it is what the
        // gateway's hourly pass actually obeys, and pinning turns it off.
        Row {
            Caption(tr({"Auto-update", "自动更新"})),
            Switch(tr({"Auto-update", "自动更新"}), plugin.auto_update == "on")
                .With(Enabled(!busy && !plugin.pinned))
                .OnChanged([=](bool value) {
                    if (!busy && !plugin.pinned && value != (plugin.auto_update == "on")) {
                        post("/plugins",
                             pluginAutoUpdateRequest(plugin.id, value ? "on" : "off"));
                    }
                }),
            Text(plugin.auto_update_effective
                     ? tr({"updates automatically", "会自动更新"})
                     : tr({"updates manually", "需手动更新"}),
                 TextRole::Label)
                .With(Grow()),
            plugin.source.empty() ? View{} : Caption(plugin.source),
        }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Center)),
        plugin.actions.empty()
            ? View{}
            : Row {
                  ForEach(plugin.actions, [=](const PluginAction &action) {
                      const bool armed = run->confirm && run->key == action.key;
                      return armed
                                 ? DangerBtn(Button(tr({"Confirm", "确认"}))
                                                 .With(Enabled(!busy))
                                                 .OnClick([=] {
                                                     run.Update([](PluginActionRun &state) {
                                                         state.confirm = false;
                                                     });
                                                     act(action);
                                                 }),
                                             true)
                                 : TonalBtn(Button(action.label).With(Enabled(!busy)).OnClick([=] {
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
                                   }), true);
                  }),
              }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Center)),
        run->values.empty()
            ? View{}
            : Column {
                  ForEach(run->values, [](const Metric &value) {
                      return FactRow(value.label, value.value, false);
                  }),
              }.With(Spacing(2.0F), CrossAlign(CrossAxisAlignment::Stretch)),
        run->error.empty() ? View{} : ErrorText(run->error),
    }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Stretch)));
}

// ── logs: filter bar + totals ──────────────────────────────────────────────

// What a filter id is called. The ids come from `levelIds()` / `kindIds()` in
// the logic layer, which is also what `filterLogs` compares against; only the
// wording lives here, in both languages.
Label levelLabel(std::string_view id) {
    if (id == "info") return {"Info", "信息"};
    if (id == "warn") return {"Warn", "警告"};
    if (id == "error") return {"Error", "错误"};
    return {"All levels", "全部级别"};
}

Label kindLabel(std::string_view id) {
    if (id == "chat") return {"Chat", "对话"};
    if (id == "responses") return {"Responses", "Responses"};
    if (id == "anthropic") return {"Anthropic", "Anthropic"};
    if (id == "gemini") return {"Gemini", "Gemini"};
    if (id == "embeddings") return {"Embeddings", "向量"};
    if (id == "other") return {"Other", "其他"};
    return {"All kinds", "全部类型"};
}

[[huxerui::composable]]
View LogFilters(State<std::string> query, State<std::string> level, State<std::string> kind,
                State<std::string> outcome, bool live, bool offline, LogTotals totals) {
    const ThemeSpec &theme = UseTheme();
    auto input = UseState(TextEditingValue::FromText(query.Get()));
    // The page can clear the query from outside ("Reset filters"), so the box
    // follows it; without this the filters reset while the old text stays put.
    auto synced = UseState(query.Get());
    if (synced.Get() != query.Get()) {
        synced = query.Get();
        if (input->text != query.Get()) {
            input = TextEditingValue::FromText(query.Get());
        }
    }

    // Three states, because "nothing new for a while" and "the gateway stopped
    // answering" are different problems and only one of them is the operator's.
    const ToneRole pulse = offline ? ToneRole::Error : live ? ToneRole::Ok : ToneRole::Warn;
    const Label pulse_text = offline ? Label{"Offline", "离线"}
                              : live  ? Label{"Live updates", "实时更新"}
                                      : Label{"Paused", "已暂停"};

    const auto pick = [](const std::vector<std::string> &ids, std::string_view current,
                         Label (*name)(std::string_view)) {
        std::vector<std::string> labels;
        labels.reserve(ids.size());
        for (const auto &id : ids) {
            labels.push_back(tr(name(id)));
        }
        return Select(labels,
                      static_cast<std::size_t>(std::ranges::find(ids, current) - ids.begin()),
                      [](const std::string &item) { return Text(item); });
    };

    return Column {
        Row {
            SearchField(input,
                        tr({"Search model, relay or id...",
                            "按模型、中转站或 ID 搜索…"}),
                        [=](const TextEditingValue &value) {
                            input = value;
                            query = value.text;
                        })
                .With(Grow()),
            pick(levelIds(), level.Get(), levelLabel)
                .Label(tr({"Level", "级别"}))
                .With(Frame{.width = 126.0F})
                .OnChanged([=](std::size_t position) {
                    if (position < levelIds().size()) {
                        level = levelIds()[position];
                    }
                }),
            pick(kindIds(), kind.Get(), kindLabel)
                .Label(tr({"Kind", "类型"}))
                .With(Frame{.width = 132.0F})
                .OnChanged([=](std::size_t position) {
                    if (position < kindIds().size()) {
                        kind = kindIds()[position];
                    }
                }),
            BadgePill(tr(pulse_text), pulse, true),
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
        // The totals describe what the filters currently match, not the ring:
        // a number that disagreed with the rows below it would be worse than
        // no number at all.
        Row {
            Caption(std::format("{} {}", totals.requests, tr({"requests", "请求"}))),
            Caption(std::format("{} {}", humanCount(totals.tokens), tr({"tokens", "令牌"}))),
            Caption(std::format("{} {}", totals.cache_hits, tr({"cache hits", "缓存命中"}))),
            Caption(std::format("{} {}", totals.failed, tr({"failed", "失败"}))),
            Caption(std::format("{} {}", usd(totals.cost_usd), tr({"spent", "花费"}))),
        }.With(Spacing(16.0F), CrossAlign(CrossAxisAlignment::Center)),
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
                        std::function<void()> on_saved, bool modal = true) {
    std::string initial_error;
    auto text = UseState(TextEditingValue::FromText(configImport(document, initial_error)));
    auto error = UseState(std::move(initial_error));
    auto busy = UseState(false);
    auto tasks = UseTaskScope();
    auto http = UseService<HttpClient>();
    const auto picker = UseService<FilePicker>();
    const auto clipboard = UseApplication().Clipboard();
    const File scratch = UseApplication().Directories().temporary_directory.Child("gale-config.json");
    const std::string credential = key;
    View inner = Column {
        SectionTitle(tr({"Configuration JSON", "配置 JSON"}),
                     tr({"Import replaces this draft. Save replaces the gateway configuration. "
                         "Blank keys keep stored secrets.",
                         "导入只替换草稿；保存才替换网关配置。空密钥保留服务端原值。"})),
        TextField(text).LineLimits(TextFieldLineLimits::MultiLine(10, 16))
            .OnChanged([=](const TextEditingValue &value) { text = value; }),
        error->empty() ? View{} : ErrorText(error.Get()),
        Row {
            OutlinedBtn(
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
                true),
            OutlinedBtn(
                Button(tr({"Export file", "导出文件"})).With(Enabled(!busy && picker->CanSaveFiles()))
                    .OnClick([=] {
                        busy = true;
                        const std::string content = text->text;
                        tasks.Launch([=]() -> Task<void> {
                            if (co_await scratch.WriteStringAsync(content)) {
                                co_await picker->SaveFileAsync(scratch,
                                    SaveFileOptions{.suggested_name = "gale-config.json",
                                        .filter = {.name = "JSON", .extensions = {"json"},
                                                   .content_types = {"application/json"}}});
                            } else {
                                error = tr({"Could not write the file", "无法写入文件"});
                            }
                            busy = false;
                        });
                    }),
                true),
            TextBtn(
                Button(tr({"Copy", "复制"}))
                    .With(Enabled(!busy && clipboard->SupportsSynchronousText()))
                    .OnClick([=] {
                        error = clipboard->WriteText(text->text) ? std::string{}
                            : std::string{tr({"Copy failed", "复制失败"})};
                    })),
            Spacer().With(Grow()),
            modal ? OutlinedBtn(Button(tr({"Cancel", "取消"})).With(Enabled(!busy)).OnClick([=] {
                        open = false;
                    }))
                  : View{},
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
        }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Center)),
    }.With(Spacing(12.0F), CrossAlign(CrossAxisAlignment::Stretch));
    return modal ? DialogCard(std::move(inner)) : Card(std::move(inner));
}

[[huxerui::composable]]
View SettingRow(const Setting &setting, State<PageData> data, State<SettingDrafts> drafts,
                State<std::string> key, std::function<void()> on_committed) {
    auto http = UseService<HttpClient>();
    auto busy = UseState(false);
    auto error = UseState(std::string{});
    auto tasks = UseTaskScope();
    const std::string credential = key;

    // A switch and a segmented choice have no partial state to type into, so
    // they save at once. Only the text kinds accumulate a draft.
    const auto commitNow = [=](const std::string &value) {
        if (busy || value == setting.value) {
            return;
        }
        busy = true;
        error = std::string{};
        const std::string field = setting.key;
        const std::string document = data->config_json;
        tasks.Launch([=]() -> Task<void> {
            std::string problem;
            const std::string body = setSetting(document, field, value, problem);
            if (!problem.empty()) {
                busy = false;
                error = problem;
                co_return;
            }
            Reply reply = co_await saveConfig(*http, credential, body);
            busy = false;
            if (!reply.ok()) {
                error = reply.reachable() ? formatSaveReply(reply.status, reply.body)
                                          : reply.transport_error;
                co_return;
            }
            on_committed();
        });
    };

    const std::string target = [&] {
        const auto found = drafts->find(setting.key);
        return found != drafts->end() ? found->second : setting.value;
    }();
    auto field = UseState(TextEditingValue::FromText(target));
    auto synced = UseState(target);
    if (synced.Get() != target) {
        synced = target;
        if (field->text != target) {
            field = TextEditingValue::FromText(target);
        }
    }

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
    Views rows;
    if (!labelled) {
        rows.Add(Text(setting.label, TextRole::Label));
    }
    rows.Add(std::move(control));
    if (!setting.hint.empty() || edited) {
        rows.Add(Text(edited ? std::string{tr({"unsaved", "未保存"})} : setting.hint,
                      TextRole::Label));
    }
    if (!error->empty()) {
        rows.Add(ErrorText(error.Get()));
    }
    return Column { std::move(rows) }
        .With(Spacing(4.0F), CrossAlign(CrossAxisAlignment::Stretch));
}

// The administrator key is write-only in the gateway's document. These rows
// keep a draft locally until the bottom bar saves it, so generating or clearing
// a key never writes by accident.
[[huxerui::composable]]
View AdminKeyCard(const Setting &setting, State<SettingDrafts> drafts, State<bool> show_key,
                  State<std::string> key) {
    const Setting row = setting;
    const auto clipboard = UseApplication().Clipboard();
    const std::string target = [&] {
        const auto found = drafts->find("api_key");
        return found != drafts->end() ? found->second : row.value;
    }();
    auto text = UseState(TextEditingValue::FromText(target));
    auto synced = UseState(target);
    if (synced.Get() != target) {
        synced = target;
        if (text->text != target) {
            text = TextEditingValue::FromText(target);
        }
    }
    auto confirm_clear = UseState(false);
    const auto putDraft = [=](std::string value, bool clear) {
        text = TextEditingValue::FromText(value);
        drafts.Update([=](SettingDrafts &state) {
            state["api_key"] = std::move(value);
            if (clear) {
                state["api_key_clear"] = "true";
            } else {
                state.erase("api_key_clear");
            }
        });
    };
    const bool hidden = row.kind == "secret" && !show_key.Get();
    return Card(Column {
        SectionTitle(row.label, row.hint),
        TextField(text).Secure(hidden).With(Grow()).OnChanged([=](const TextEditingValue &value) {
            text = value;
            drafts.Update([=](SettingDrafts &state) {
                if (value.text == row.value) {
                    state.erase("api_key");
                    state.erase("api_key_clear");
                } else {
                    state["api_key"] = value.text;
                }
            });
        }),
        Row {
            TonalBtn(
                Button(tr({"Generate", "生成"})).OnClick([=] {
                    putDraft(generateAdminKey(), false);
                }),
                true),
            OutlinedBtn(
                Button(show_key.Get() ? tr({"Hide", "隐藏"}) : tr({"Show", "显示"}))
                    .OnClick([show_key] { show_key = !show_key.Get(); }),
                true),
            TextBtn(
                Button(tr({"Copy", "复制"}))
                    .With(Enabled(clipboard->SupportsSynchronousText()))
                    .OnClick([clipboard, text] { clipboard->WriteText(text->text); })),
            Spacer().With(Grow()),
            confirm_clear.Get()
                ? View{Row {
                      Caption(tr({"Remove on Save?", "保存后清除？"})),
                      DangerBtn(
                          Button(tr({"Confirm clear", "确认清空"})).OnClick([=] {
                              putDraft(std::string{}, true);
                              confirm_clear = false;
                          }),
                          true),
                      OutlinedBtn(
                          Button(tr({"Cancel", "取消"})).OnClick([confirm_clear] {
                              confirm_clear = false;
                          }),
                          true),
                  }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Center))}
                : View{DangerBtn(
                      Button(tr({"Clear key", "清空密钥"})).OnClick([confirm_clear] {
                          confirm_clear = true;
                      }),
                      false)},
        }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Center)),
    }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Stretch)));
}

// TLS paths are picked from the local file system, not typed from memory. The
// picker returns a capability, and `AsFile()` gives the path the gateway needs.
[[huxerui::composable]]
View SettingFileRow(const Setting &setting, State<SettingDrafts> drafts) {
    const Setting row = setting;
    auto picker = UseService<FilePicker>();
    const std::string target = [&] {
        const auto found = drafts->find(row.key);
        return found != drafts->end() ? found->second : row.value;
    }();
    auto text = UseState(TextEditingValue::FromText(target));
    auto synced = UseState(target);
    if (synced.Get() != target) {
        synced = target;
        if (text->text != target) {
            text = TextEditingValue::FromText(target);
        }
    }
    auto tasks = UseTaskScope();
    return Row {
        TextField(text).Label(row.label).With(Grow()).OnChanged([=](const TextEditingValue &value) {
            text = value;
            drafts.Update([=](SettingDrafts &state) {
                if (value.text == row.value) {
                    state.erase(row.key);
                } else {
                    state[row.key] = value.text;
                }
            });
        }),
        OutlinedBtn(
            Button(tr({"Browse...", "浏览…"}))
                .With(Enabled(picker->CanOpenFiles()))
                .OnClick([=] {
                    tasks.Launch([=]() -> Task<void> {
                        auto chosen = co_await picker->OpenFileAsync(
                            FilePickerFilter{.name = "PEM", .extensions = {"pem", "crt", "key"}});
                        if (!chosen) co_return;
                        const auto path = chosen->AsFile();
                        if (!path) co_return;
                        std::string value = path->Path();
                        text = TextEditingValue::FromText(value);
                        drafts.Update([=](SettingDrafts &state) {
                            if (value == row.value) {
                                state.erase(row.key);
                            } else {
                                state[row.key] = std::move(value);
                            }
                        });
                    });
                }),
            true),
    }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Center));
}

[[huxerui::composable]]
View SettingCard(SettingsSection section, State<PageData> data, State<SettingDrafts> drafts,
                 State<std::string> key, std::function<void()> on_committed,
                 bool include_circuit = false, Label title = {}) {
    Views rows;
    for (const auto &setting : data->settings) {
        if (setting.key == "api_key" || setting.key == "tls_cert_file" ||
            setting.key == "tls_key_file") {
            continue;
        }
        const bool circuit = setting.key == "circuit_failure_threshold" ||
                             setting.key == "circuit_cooldown_sec" ||
                             setting.key == "skip_open_circuits";
        if (circuit != include_circuit || settingsSectionOfKey(setting.key) != section) {
            continue;
        }
        Setting copy = setting;
        if (copy.key == "routing_policy") {
            std::vector<std::string> choices = copy.choices;
            for (const auto &strategy : pluginStrategies(data->config_json)) {
                if (std::ranges::find(choices, strategy) == choices.end()) {
                    choices.push_back(strategy);
                }
            }
            copy.choices = std::move(choices);
        }
        rows.Add(SettingRow(copy, data, drafts, key, on_committed).Key(copy.key));
    }
    const Label heading = title.en == nullptr ? settingsSectionLabel(section) : title;
    return Card(Column {
        SectionTitle(tr(heading)),
        std::move(rows),
    }.With(Spacing(12.0F), CrossAlign(CrossAxisAlignment::Stretch)));
}

// ── plugins: installed list, market, enable toggle, remove ─────────────────

[[huxerui::composable]]
View MarketRow(const MarketEntry &entry, State<std::string> key, std::function<void()> on_changed) {
    auto http = UseService<HttpClient>();
    auto clipboard = UseApplication().Clipboard();
    auto busy = UseState(false);
    auto error = UseState(std::string{});
    auto tasks = UseTaskScope();
    const std::string credential = key;
    const Label description = marketSummary(entry);

    return Card(Column {
        Row {
            Column {
                Row {
                    Text(entry.name.empty() ? entry.id : entry.name)
                        .LineLimit(1)
                        .With(Grow()),
                    BadgePill(tr(marketKindLabel(entry.kind))),
                    entry.official ? View{BadgePill(tr({"official", "官方"}), ToneRole::Ok)}
                                   : View{},
                }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Center)),
                description.en == nullptr || *description.en == '\0'
                    ? View{}
                    : Text(tr(description), TextRole::Label),
                Text(std::format("{} · {}", entry.version, entry.source), TextRole::Label),
            }.With(Grow(), Spacing(3.0F), CrossAlign(CrossAxisAlignment::Stretch)),
            entry.installed
                ? View{BadgePill(tr({"installed", "已安装"}), ToneRole::Ok, true)}
                : View{TonalBtn(
                      Button(busy ? tr({"Installing...", "安装中…"}) : tr({"Install", "安装"}))
                          .With(Enabled(!busy))
                          .OnClick([=] {
                              if (busy) {
                                  return;
                              }
                              busy = true;
                              error = std::string{};
                              tasks.Launch([=]() -> Task<void> {
                                  Reply reply = co_await send(*http, credential, HttpMethod::Post,
                                                              "/plugins/market/install",
                                                              marketInstallRequest(entry.id));
                                  busy = false;
                                  if (!reply.ok()) {
                                      error = reply.reachable()
                                                  ? formatSaveReply(reply.status, reply.body)
                                                  : reply.transport_error;
                                      co_return;
                                  }
                                  on_changed();
                              });
                          }),
                      true)},
        }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Center)),
        error->empty() ? View{} : ErrorText(error.Get()),
        entry.url.empty()
            ? View{}
            : Row {
                  Caption(tr({"Source", "源码"})),
                  SelectionArea { Mono(entry.url, 11.5F) }.With(Grow()),
                  IconButton(ImageVariant{icon(Ico::Copy)}, tr({"Copy", "复制"}))
                      .OnClick([=] { clipboard->WriteText(entry.url); }),
              }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Center)),
    }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Stretch)));
}

[[huxerui::composable]]
View UpdatesPanel(const UpdateSnapshot &update, const Setting *auto_check_setting,
                  State<PageData> data, State<SettingDrafts> drafts, State<std::string> key,
                  std::function<void()> on_saved, std::function<void()> on_check,
                  std::function<void()> on_install) {
    const ThemeSpec &theme = UseTheme();
    const auto clipboard = UseApplication().Clipboard();
    const std::string current_ver = std::format("v{}", gale::kVersion);
    const std::string platform = gale::currentUpdatePlatform();

    Views overview_rows;
    overview_rows.Add(
        SectionTitle(tr({"Application version", "应用版本"}),
                     tr({"Checks GitHub Releases and verifies SHA-256 before installing",
                         "从 GitHub Releases 检查更新，并在安装前严格校验 SHA-256"})));
    overview_rows.Add(FactRow(tr({"Current version", "当前版本"}), current_ver));
    overview_rows.Add(FactRow(tr({"Platform", "当前平台"}), platform));
    if (auto_check_setting != nullptr) {
        overview_rows.Add(SettingRow(*auto_check_setting, data, drafts, key, on_saved)
                              .Key("check_updates"));
    }
    overview_rows.Add(Row {
        Button(update.checking ? tr({"Checking...", "检查中…"})
                               : tr({"Check for updates", "检查更新"}))
            .With(Enabled(!update.checking && !update.installing))
            .OnClick(std::move(on_check)),
        update.checked && !update.info.update_available
            ? View{BadgePill(tr({"Up to date", "已是最新版本"}), ToneRole::Ok, true)}
            : View{},
    }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Center)));

    Views cards;
    cards.Add(Card(Column { std::move(overview_rows) }
                       .With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Stretch)))
                  .Key("updates-overview"));

    if (update.checking) {
        cards.Add(TonalCard(Busy(tr({"Checking GitHub Releases...", "正在检查 GitHub Releases…"})))
                      .Key("updates-checking"));
    } else if (update.checked && update.info.update_available) {
        Views avail;
        avail.Add(Row {
            SectionTitle(std::format("{} {} → {}", tr({"Update available", "发现新版本"}),
                                     current_ver, update.info.tag),
                         update.info.published_at)
                .With(Grow()),
            BadgePill(update.info.tag, ToneRole::Info, true),
        }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Center)));
        if (update.info.asset_available) {
            avail.Add(FactRow(tr({"Package", "安装包"}),
                              update.info.asset.size > 0
                                  ? std::format("{} ({})", update.info.asset.name,
                                                humanBytes(update.info.asset.size))
                                  : update.info.asset.name));
        } else {
            avail.Add(Caption(tr({"No prebuilt desktop package is published for this platform.",
                                  "当前平台没有可用的预编译桌面安装包。"})));
        }
        if (update.installing) {
            avail.Add(TonalCard(Row {
                Busy(std::format("{} {}",
                                 tr({"Downloading & verifying SHA-256...", "正在下载并校验 SHA-256…"}),
                                 formatUpdateProgress(update.downloaded, update.total))),
            }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Center))));
        }
        if (!update.info.release_notes.empty()) {
            const std::string preview =
                update.info.release_notes.size() > 1600
                    ? update.info.release_notes.substr(0, 1600) + "\n…"
                    : update.info.release_notes;
            avail.Add(Column {
                Caption(tr({"Release notes", "更新说明"})),
                Text(preview, TextRole::Body)
                    .Style(TextStyle{.font = Font::System(12.5F),
                                     .foreground = theme.colors.on_surface}),
            }.With(Spacing(6.0F), CrossAlign(CrossAxisAlignment::Stretch), Padding(10.0F),
                   Background(theme.colors.surface_container),
                   CornerRadius(theme.shapes.small)));
        }
        Views actions;
        if (update.info.asset_available) {
            actions.Add(
                Button(update.installing ? tr({"Installing...", "正在更新…"})
                                         : tr({"Download & install", "下载并更新"}))
                    .With(Enabled(!update.checking && !update.installing))
                    .OnClick(std::move(on_install)));
        }
        if (!update.info.release_url.empty()) {
            const std::string release_url = update.info.release_url;
            actions.Add(OutlinedBtn(
                Button(tr({"Copy release URL", "复制发布页链接"}))
                    .OnClick([clipboard, release_url] { clipboard->WriteText(release_url); })));
        }
        avail.Add(Row { std::move(actions) }.With(Spacing(10.0F),
                                                  CrossAlign(CrossAxisAlignment::Center)));
        cards.Add(TonalCard(Column { std::move(avail) }
                                .With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Stretch)),
                            true)
                      .Key("updates-available"));
    }

    if (!update.status_message.empty() || !update.error.empty()) {
        Views result_rows;
        if (!update.error.empty()) {
            result_rows.Add(BadgePill(tr({"Update failed", "更新失败"}), ToneRole::Error, true));
            result_rows.Add(ErrorText(update.error));
        } else {
            result_rows.Add(BadgePill(
                update.applied ? tr({"Update ready", "更新已就绪"})
                               : tr({"Verified package ready", "安装包已校验"}),
                update.applied ? ToneRole::Ok : ToneRole::Warn, true));
            result_rows.Add(Body(update.status_message));
        }
        if (!update.staged_path.empty()) {
            const std::string staged = update.staged_path;
            result_rows.Add(Row {
                Mono(staged, 12.0F, theme.colors.on_surface_variant).With(Grow()),
                OutlinedBtn(Button(tr({"Copy path", "复制路径"}))
                                .OnClick([clipboard, staged] { clipboard->WriteText(staged); })),
            }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Center)));
        }
        cards.Add(Card(Column { std::move(result_rows) }
                           .With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Stretch)))
                      .Key("updates-result"));
    }

    return Column { std::move(cards) }.With(Spacing(14.0F),
                                            CrossAlign(CrossAxisAlignment::Stretch));
}

[[huxerui::composable]]
View PageView(std::size_t index, State<std::string> key, State<std::array<std::size_t, 3>> counts,
              State<int> warnings, State<GatewayState> gateway,
              State<std::size_t> settings_section, State<UpdateSnapshot> update_state,
              std::function<void(std::size_t)> on_navigate,
              std::function<void()> on_check_update,
              std::function<void()> on_install_update) {
    auto data = UseState(PageData{});
    auto busy = UseState(true);
    auto revision = UseState(0);
    auto edit = UseState(ProviderEditor{});
    auto route_edit = UseState(RouteEditor{});
    auto route_removal = UseState(RouteRemoval{});
    auto route_query = UseState(std::string{});
    auto route_status = UseState(std::string{});
    auto route_search = UseState(TextEditingValue{});
    auto cache_report = UseState(std::string{});
    auto config_open = UseState(false);
    auto logs_paused = UseState(false);
    auto install = UseState(PluginInstall{});
    auto options_edit = UseState(PluginOptions{});
    auto plugin_removal = UseState(PluginRemoval{});
    auto plugin_tab = UseState<std::size_t>(0);
    auto plugin_query = UseState(std::string{});
    auto plugin_search = UseState(TextEditingValue{});
    auto market_query = UseState(std::string{});
    auto market_search = UseState(TextEditingValue{});
    auto market_kind = UseState(std::string{"all"});
    auto mapping = UseState(MappingPreview{});
    auto mapping_open = UseState(false);
    auto flow = UseState(LoginFlow{});
    auto query = UseState(std::string{});
    auto outcome = UseState(std::string{"all"});
    auto level = UseState(std::string{"all"});
    auto kind = UseState(std::string{"all"});
    auto provider_filter = UseState(std::string{});
    auto provider_status = UseState(std::string{});
    auto provider_group = UseState(std::string{});
    auto provider_removal = UseState(ProviderRemoval{});
    auto token_open = UseState(false);
    auto uptime_boost = UseState(0.0);
    auto selected_log = UseState<std::size_t>(std::numeric_limits<std::size_t>::max());
    auto log_detail = UseState(LogDetail{});
    auto log_seq = UseState<std::uint64_t>(0);
    auto drafts = UseState(SettingDrafts{});
    auto saving = UseState(false);
    auto cache_confirm = UseState(false);
    auto show_key = UseState(false);
    auto toast = UseToast();
    auto tasks = UseTaskScope();
    // Resolved during composition, not inside the coroutine: UseService reads the
    // composition context, which a resumed Task no longer has.
    const auto http = UseService<HttpClient>();
    const auto picker = UseService<FilePicker>();
    const auto clipboard = UseApplication().Clipboard();
    const std::string credential = key;
    const File export_directory = UseApplication().Directories().temporary_directory;

    // The sidebar counts and its warning row are derived from whatever page is
    // loaded, not from the page itself: Providers, Routes and Plugins each read
    // the same config, so one snapshot feeds all three badges.
    const auto publish = [=](const PageData &page) {
        counts = std::array<std::size_t, 3>{page.providers.size(), page.routes.size(),
                                            page.plugins.size()};
        warnings = static_cast<int>(page.issues.size()) +
                   (page.overview.breakers_open > 0 ? 1 : 0);
        gateway = gatewayState(page);
    };

    Lifecycle(
        [=] {
            busy = true;
            auto job = tasks.Launch([=]() -> Task<void> {
                PageData loaded = co_await loadPage(*http, credential, index);
                publish(loaded);
                data = std::move(loaded);
                busy = false;
            });
            return [job] { job.Cancel(); };
        },
        index, revision, credential);

    // The overview reads like a live dashboard, so it refreshes on its own. It
    // polls `loadPage(0)`, which is the same snapshot the initial load takes —
    // status plus `/v1/models` — so a model that was just routed appears without
    // a manual refresh. Stopped while another page is open: nothing on screen
    // would change, and the gateway is not asked for numbers nobody reads.
    Lifecycle(
        [=] {
            auto job = tasks.Launch([=]() -> Task<void> {
                if (index != 0) co_return;
                while (true) {
                    co_await Delay(std::chrono::milliseconds(2500));
                    if (busy.Get()) continue;
                    if (!data->error.empty() || data->status == 401) continue;
                    PageData fresh = co_await loadPage(*http, credential, 0);
                    if (!fresh.error.empty() || !fresh.valid) continue;
                    publish(fresh);
                    data = fresh;
                    uptime_boost = 0.0;
                }
            });
            return [job] { job.Cancel(); };
        },
        index, credential);

    // Uptime between polls. `uptime_sec` arrives once every 2.5 s, which makes
    // the runtime card look frozen; this ticks it forward each second locally so
    // the number moves without asking the gateway anything.
    Lifecycle(
        [=] {
            auto job = tasks.Launch([=]() -> Task<void> {
                if (index != 0) co_return;
                while (true) {
                    co_await Delay(std::chrono::seconds(1));
                    if (!data->overview.running) continue;
                    uptime_boost = uptime_boost.Get() + 1.0;
                }
            });
            return [job] { job.Cancel(); };
        },
        index);

    // Cancel the timer and any in-flight read on pause, navigation or key change.
    // Poll in place so a refresh does not unmount the filter input or list.
    //
    // The poll is incremental: it asks for what arrived after the newest entry
    // this window holds, and merges the answer into that ring. Re-reading
    // `since=0` every three seconds would re-send the whole buffer and, worse,
    // replace the list under a reader who is scrolling it.
    Lifecycle([=] {
        auto job = tasks.Launch([=]() -> Task<void> {
            if (index != 3 || logs_paused.Get()) co_return;
            while (true) {
                co_await Delay(std::chrono::seconds(3));
                if (busy.Get()) continue;
                const std::uint64_t since = lastLogSeq(data->logs);
                Reply reply = co_await send(*http, credential, HttpMethod::Get,
                                            logsPath(since));
                if (!reply.reachable() || reply.status != 200) continue;
                PageData fresh = parsePage(3, reply.status, reply.body);
                if (!fresh.valid) continue;
                // A page whose seqs are all behind what is held means the
                // gateway restarted and began numbering again; `appendLogs`
                // replaces the ring in that case instead of appending.
                const std::vector<LogLine> incoming = fresh.logs;
                data.Update([&incoming](PageData &state) {
                    state.logs = appendLogs(std::move(state.logs), incoming, 200);
                });
                log_seq = lastLogSeq(data->logs);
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

    const bool initial_loading = busy.Get() && !data->valid && data->error.empty() && data->status == 0;
    View body = Busy(tr({"Loading...", "加载中…"}));
    if (!initial_loading && !data->error.empty()) {
        body = ErrorText(std::format("{} · {}", tr({"Gateway unavailable", "无法连接网关"}),
                                     data->error));
    } else if (!initial_loading && (data->status == 401 || data->status == 403)) {
        body = KeyPrompt(key, refresh, tr({"The gateway asks for the key configured in server.api_key.",
                                           "网关要求 server.api_key 中配置的密钥。"}));
    } else if (!initial_loading && !data->valid) {
        body = ErrorText(std::format("{} (HTTP {})", tr({"Unexpected gateway response", "网关响应异常"}),
                                     data->status));
    } else if (!initial_loading) {
        if (index == 0) {
            // Clicking a relay's log button jumps to the log page already
            // filtered to it, so the operator lands on the answer instead of
            // repeating the search by hand.
            body = OverviewPage(data.Get(), key, token_open, uptime_boost.Get(),
                                [=](std::string provider) {
                provider_filter = std::move(provider);
                query = provider_filter.Get();
                on_navigate(3);
            });
        } else if (index == 1) {
            const std::string needle = provider_filter.Get();
            const std::string wanted_status = provider_status.Get();
            const std::string wanted_group = provider_group.Get();
            // Indexes, not copies: the card writes back by position in the
            // document, and a copied vector's addresses do not point into it.
            std::vector<std::size_t> visible_providers;
            for (std::size_t i = 0; i < data->providers.size(); ++i) {
                if (filterProviders(data->providers[i], needle, wanted_status, wanted_group)) {
                    visible_providers.push_back(i);
                }
            }
            // Two columns. A card carries a name, a URL, a switch and four
            // actions; at half width each of those still fits on one line.
            Views wall;
            for (std::size_t start = 0; start < visible_providers.size(); start += 2) {
                Views pair;
                for (std::size_t k = start;
                     k < std::min(start + 2, visible_providers.size()); ++k) {
                    const std::size_t position = visible_providers[k];
                    const Provider &provider = data->providers[position];
                    pair.Add(ProviderCard(provider, position, data.Get(), key, edit,
                                          provider_removal, saved)
                                 .Key(provider.id)
                                 .With(Grow()));
                }
                if (pair.Size() == 1) {
                    // An odd last card keeps half width instead of stretching
                    // across the page and reading as a different kind of row.
                    pair.Add(Spacer().With(Grow()));
                }
                // Start alignment avoids measuring Grow cards at full row width to
                // lock a stretch height before Flow chips wrap at half width.
                wall.Add(Row { std::move(pair) }.With(Spacing(14.0F),
                                                     CrossAlign(CrossAxisAlignment::Start)));
            }
            body = Column {
                ProviderToolbar(provider_filter, provider_status, provider_group, data->providers,
                                visible_providers.size(), data->presets, edit),
                PluginPanelRows("providers", data.Get(), key, options_edit),
                visible_providers.empty()
                    ? View{EmptyState(
                          Ico::Providers,
                          data->providers.empty() ? std::string{tr({"No relays yet", "还没有中转站"})}
                                                  : std::string{tr({"Nothing matches", "没有匹配项"})},
                          data->providers.empty()
                              ? std::string{tr({"Add the first relay to start routing.",
                                                "添加第一个中转站才能开始路由。"})}
                              : std::string{tr({"Clear the search or pick another group.",
                                                "清空搜索或换一个分组。"})},
                          data->providers.empty()
                              ? View{Button(tr({"Add relay", "新增中转站"})).OnClick([=] {
                                    edit = ProviderEditor{.open = true, .creating = true};
                                })}
                              : View{})}
                    : ScrollView {
                          Column { std::move(wall) }.With(
                              Spacing(14.0F), CrossAlign(CrossAxisAlignment::Stretch),
                              Padding(EdgeInsets{.right = 14.0F})),
                      }.With(ScrollBar(), Grow()),
            }.With(Spacing(12.0F), Grow(), CrossAlign(CrossAxisAlignment::Stretch));
        } else if (index == 2) {
            const std::string needle = route_query.Get();
            const std::string wanted = route_status.Get();
            std::vector<std::size_t> visible_routes;
            for (std::size_t i = 0; i < data->routes.size(); ++i) {
                if (filterRoutes(data->routes[i], needle, wanted)) {
                    visible_routes.push_back(i);
                }
            }
            const std::string policy = routingPolicyOf(data->config_json);
            Views wall;
            for (const std::size_t position : visible_routes) {
                const Route &route = data->routes[position];
                wall.Add(RouteCard(route, position, data.Get(), key, route_edit, route_removal,
                                   saved)
                             .Key(route.model));
            }
            body = Column {
                Row {
                    SearchField(route_search,
                                tr({"Search routes, relays or models...",
                                    "搜索路由、中转站或模型…"}),
                                [=](const TextEditingValue &value) {
                                    route_search = value;
                                    route_query = value.text;
                                })
                        .With(Grow()),
                    SegmentedButton({tr({"All", "全部"}), tr({"Enabled", "已启用"}),
                                     tr({"Disabled", "已停用"})},
                                    wanted == "enabled" ? 1 : wanted == "disabled" ? 2 : 0)
                        .OnChanged([=](std::size_t choice) {
                            route_status = choice == 1 ? "enabled"
                                           : choice == 2 ? "disabled"
                                                         : std::string{};
                        }),
                    TonalBtn(
                        Button(tr({"Auto-map models", "自动映射模型"}))
                            .With(Enabled(!data->providers.empty()))
                            .OnClick([=] {
                                mapping = buildMappingPreview(data->providers, data->routes);
                                mapping_open = true;
                            })),
                    Button(tr({"Add route", "新增路由"}))
                        .With(Enabled(!data->providers.empty()))
                        .OnClick([=] { route_edit = RouteEditor{.open = true, .creating = true}; }),
                }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Center)),
                TonalCard(Row {
                    glyph(Ico::Routes, 15.0F, toneOf(UseTheme(), ToneRole::Info).fg),
                    Caption(std::format("{} {}", tr({"Server routing policy", "服务器路由策略"}),
                                        policy)),
                    Caption(tr({"· every route inherits it unless it overrides one",
                                "· 每条路由默认继承，可单独覆盖"})),
                }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Center))),
                Row {
                    Caption(std::format("{} / {} {}", visible_routes.size(), data->routes.size(),
                                        tr({"routes shown", "条路由"})))
                        .With(Grow()),
                    data->routes.size() == visible_routes.size()
                        ? View{}
                        : View{TextBtn(Button(tr({"Clear filter", "清除筛选"})).OnClick([=] {
                              route_search = TextEditingValue{};
                              route_query = std::string{};
                              route_status = std::string{};
                          }))},
                }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Center)),
                PluginPanelRows("routes", data.Get(), key, options_edit),
                visible_routes.empty()
                    ? View{EmptyState(
                          Ico::Routes,
                          data->routes.empty() ? std::string{tr({"No routes yet", "还没有路由"})}
                                               : std::string{tr({"Nothing matches", "没有匹配项"})},
                          data->routes.empty()
                              ? std::string{tr({"A route names a model and lists the relays that "
                                                "answer it.",
                                                "路由把一个模型名映射到若干中转站。"})}
                              : std::string{tr({"Clear the search or pick another status.",
                                                "清空搜索或换一个状态。"})},
                          data->routes.empty()
                              ? View{Button(tr({"Add route", "新增路由"}))
                                         .With(Enabled(!data->providers.empty()))
                                         .OnClick([=] {
                                             route_edit =
                                                 RouteEditor{.open = true, .creating = true};
                                         })}
                              : View{})}
                    : View{ScrollView {
                          Column { std::move(wall) }.With(
                              Spacing(12.0F), CrossAlign(CrossAxisAlignment::Stretch),
                              Padding(EdgeInsets{.right = 14.0F})),
                      }.With(ScrollBar(), Grow())},
            }.With(Spacing(12.0F), Grow(), CrossAlign(CrossAxisAlignment::Stretch));
        } else if (index == 3) {
            const std::vector<LogLine> visible =
                filterLogs(data->logs, query.Get(), level.Get(), kind.Get(), outcome.Get());
            const bool filtered = !query->empty() || level.Get() != "all" ||
                                  kind.Get() != "all" || outcome.Get() != "all";
            body = Column {
                Card(Column {
                    LogFilters(query, level, kind, outcome, !logs_paused.Get(),
                               !data->error.empty(), logTotals(visible)),
                    Divider(),
                    Row {
                        TonalBtn(
                            Button(tr({"Export CSV", "导出 CSV"}))
                                .With(Enabled(!visible.empty() && picker->CanSaveFiles()))
                                .OnClick([=] {
                                    tasks.Launch([=]() -> Task<void> {
                                        co_await exportLogs(picker, export_directory.Child("gale-logs.csv"),
                                                            logsCsv(visible), "gale-logs.csv", "CSV",
                                                            "csv", "text/csv");
                                    });
                                }),
                            true),
                        TonalBtn(
                            Button(tr({"Export JSON", "导出 JSON"}))
                                .With(Enabled(!visible.empty() && picker->CanSaveFiles()))
                                .OnClick([=] {
                                    tasks.Launch([=]() -> Task<void> {
                                        co_await exportLogs(picker, export_directory.Child("gale-logs.json"),
                                                            logsJson(visible), "gale-logs.json", "JSON",
                                                            "json", "application/json");
                                    });
                                }),
                            true),
                        OutlinedBtn(
                            Button(tr({"Clear view", "清空视图"})).OnClick([=] {
                                logs_paused = true;
                                data.Update([](PageData &state) { state.logs.clear(); });
                            }),
                            true),
                        OutlinedBtn(
                            Button(logs_paused.Get() ? tr({"Resume", "继续刷新"})
                                                     : tr({"Pause", "暂停刷新"}))
                                .OnClick([=] { logs_paused = !logs_paused.Get(); }),
                            true),
                        Spacer().With(Grow()),
                        filtered ? View{TextBtn(Button(tr({"Reset filters", "重置筛选"})).OnClick([=] {
                                       query = std::string{};
                                       level = std::string{"all"};
                                       kind = std::string{"all"};
                                       outcome = std::string{"all"};
                                   }))}
                                 : View{},
                    }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Center)),
                }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Stretch))),
                visible.empty()
                    ? View{EmptyState(
                          Ico::Logs,
                          data->logs.empty() ? std::string{tr({"No requests yet", "还没有请求"})}
                                             : std::string{tr({"Nothing matches", "没有匹配项"})},
                          data->logs.empty()
                              ? std::string{tr({"Point a client at this gateway and its traffic "
                                                "appears here as it happens.",
                                                "把客户端指向这个网关，流量会实时出现在这里。"})}
                              : std::string{tr({"Clear the search or pick another outcome.",
                                                "清空搜索或换一个结果筛选。"})})}
                    : View{ScrollView {
                          Column {
                              ForEach(visible, [=](const LogLine &line) {
                                  const bool selected = log_detail->open &&
                                                        log_detail->seq == line.seq;
                                  return LogRow(line, selected, [=] {
                                      log_detail = LogDetail{.open = true, .seq = line.seq};
                                  });
                              }),
                          }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Stretch),
                                 Padding(EdgeInsets{.right = 14.0F})),
                      }.With(ScrollBar(), Grow())},
            }.With(Spacing(12.0F), Grow(), CrossAlign(CrossAxisAlignment::Stretch));
        } else if (index == 4) {
            const std::size_t active_tab = plugin_tab.Get();
            std::vector<StringVariant> tab_labels = {
                std::format("{} ({})", tr({"Installed", "已安装"}), data->plugins.size()),
                tr({"Discover Market", "发现市场"}),
            };
            View tab_body;
            if (active_tab == 0) {
                const std::string needle = lower(plugin_query.Get());
                std::vector<std::size_t> visible;
                for (std::size_t i = 0; i < data->plugins.size(); ++i) {
                    const Plugin &plugin = data->plugins[i];
                    const std::string haystack = lower(plugin.id + " " + plugin.title + " " +
                                                       plugin.login_status + " " + plugin.error);
                    if (needle.empty() || haystack.find(needle) != std::string::npos) {
                        visible.push_back(i);
                    }
                }
                tab_body = Column {
                    SearchField(plugin_search,
                                tr({"Search plugins by id, title or login status...",
                                    "按 id、名称或登录状态搜索插件…"}),
                                [=](const TextEditingValue &value) {
                                    plugin_search = value;
                                    plugin_query = value.text;
                                }),
                    visible.empty()
                        ? View{EmptyState(
                              Ico::Plugins,
                              data->plugins.empty()
                                  ? std::string{tr({"No plugins", "没有插件"})}
                                  : std::string{tr({"Nothing matches", "没有匹配项"})},
                              data->plugins.empty()
                                  ? std::string{tr({"Install one from disk or the market.",
                                                    "可以从本地或市场安装插件。"})}
                                  : std::string{tr({"Clear the search to see every plugin.",
                                                    "清空搜索即可看到所有插件。"})})}
                        : Column {
                              ForEach(visible, [=](std::size_t i) {
                                  return PluginRow(data->plugins[i], key, flow, options_edit,
                                                   plugin_removal, saved)
                                      .Key(data->plugins[i].id);
                              }),
                          }.With(Spacing(12.0F), CrossAlign(CrossAxisAlignment::Stretch)),
                }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Stretch));
            } else {
                const std::vector<std::string> kinds{"all", "middleware", "provider"};
                std::vector<StringVariant> labels;
                for (const auto &item : kinds) {
                    labels.push_back(tr(marketKindLabel(item)));
                }
                std::size_t selected = 0;
                for (std::size_t i = 0; i < kinds.size(); ++i) {
                    if (kinds[i] == market_kind.Get()) {
                        selected = i;
                    }
                }
                const std::vector<std::string> active_kinds = kinds;
                std::vector<std::size_t> visible;
                for (std::size_t i = 0; i < data->market.size(); ++i) {
                    if (marketMatches(data->market[i], market_query.Get(), market_kind.Get())) {
                        visible.push_back(i);
                    }
                }
                tab_body = Column {
                    SearchField(market_search,
                                tr({"Search market by name, kind or source...",
                                    "按名称、类型或来源搜索插件市场…"}),
                                [=](const TextEditingValue &value) {
                                    market_search = value;
                                    market_query = value.text;
                                }),
                    SegmentedButton(std::move(labels), selected).OnChanged(
                        [=](std::size_t position) {
                            if (position < active_kinds.size()) {
                                market_kind = active_kinds[position];
                            }
                        }),
                    visible.empty()
                        ? View{EmptyState(
                              Ico::Search,
                              tr({"Nothing matches", "没有匹配项"}),
                              tr({"Clear the search or pick another type.",
                                  "清空搜索或换一个类型。"}))}
                        : Column {
                              ForEach(visible, [=](std::size_t i) {
                                  return MarketRow(data->market[i], key, saved)
                                      .Key(data->market[i].id);
                              }),
                          }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Stretch)),
                }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Stretch));
            }
            body = Column {
                Row {
                    Text(std::format("{} {}", data->plugins.size(),
                                     tr({"plugins", "个插件"})),
                         TextRole::Label)
                        .With(Grow()),
                    OutlinedBtn(Button(tr({"Check updates", "检查更新"})).OnClick([=] {
                        if (busy) {
                            return;
                        }
                        busy = true;
                        tasks.Launch([=]() -> Task<void> {
                            Reply reply = co_await send(*http, credential, HttpMethod::Post,
                                                        "/plugins/check-updates",
                                                        pluginCheckUpdatesRequest(false));
                            busy = false;
                            toast.Show(reply.reachable() && reply.ok()
                                           ? tr({"Update check finished", "更新检查完成"})
                                           : tr({"Update check failed", "更新检查失败"}));
                            saved();
                        });
                    })),
                    Button(tr({"Install plugin", "安装插件"})).OnClick([=] {
                        install = PluginInstall{.open = true};
                    }),
                    OutlinedBtn(Button(tr({"Reload", "重新加载"})).OnClick([=] {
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
                    })),
                }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Center)),
                Tabs(std::move(tab_labels), plugin_tab)
                    .OnChanged([=](std::size_t position) { plugin_tab = position; }),
                ScrollView {
                    Column { std::move(tab_body) }.With(Padding(EdgeInsets{.right = 14.0F}),
                                                       CrossAlign(CrossAxisAlignment::Stretch)),
                }.With(ScrollBar(), Grow()),
            }.With(Spacing(14.0F), Grow(), CrossAlign(CrossAxisAlignment::Stretch));
        } else {
            // Seven sections live behind a left rail. The rail is inside the page
            // so the main sidebar keeps the six top-level destinations fixed.
            const std::array<Label, 7> section_labels{
                settingsSectionLabel(SettingsSection::Connection),
                settingsSectionLabel(SettingsSection::Routing),
                settingsSectionLabel(SettingsSection::Cache),
                settingsSectionLabel(SettingsSection::Compaction),
                settingsSectionLabel(SettingsSection::Telemetry),
                settingsSectionLabel(SettingsSection::Configuration),
                settingsSectionLabel(SettingsSection::Updates),
            };
            std::vector<NavigationItem> section_items;
            for (const Label &label : section_labels) {
                section_items.emplace_back(tr(label));
            }
            if (settings_section.Get() >= section_labels.size()) {
                settings_section = std::size_t{0};
            }
            const auto current_section =
                static_cast<SettingsSection>(settings_section.Get());

            Views banner;
            if (!data->issues.empty()) {
                banner.Add(BadgePill(
                    std::format("{} {}", data->issues.size(),
                                tr({"validation issues", "配置校验问题"})),
                    ToneRole::Warn, true));
                for (const auto &issue : data->issues) {
                    const SettingsSection section = settingsSectionForIssue(issue.path);
                    const std::size_t index = static_cast<std::size_t>(section);
                    const std::string text =
                        std::format("{} · {}", issue.path, issue.message);
                    banner.Add(TextBtn(Button(text).OnClick([=] { settings_section = index; })));
                }
            }
            if (data->config_read_only) {
                banner.Add(BadgePill(tr({"Configuration file is read-only",
                                          "配置文件只读"}),
                                     ToneRole::Warn, true));
            }

            const auto find_setting = [&](std::string_view key) -> const Setting * {
                for (const auto &setting : data->settings) {
                    if (setting.key == key) return &setting;
                }
                return nullptr;
            };

            View section_body;
            if (current_section == SettingsSection::Connection) {
                const std::string address = consoleUrl(options.https, options.port);
                Views connection;
                for (const std::string_view field_key : {"host", "port", "reload_on_change"}) {
                    if (const Setting *setting = find_setting(field_key)) {
                        connection.Add(SettingRow(*setting, data, drafts, key, saved)
                                           .Key(std::string{field_key}));
                    }
                }
                for (const std::string_view field_key : {"tls_cert_file", "tls_key_file"}) {
                    if (const Setting *setting = find_setting(field_key)) {
                        connection.Add(SettingFileRow(*setting, drafts).Key(std::string{field_key}));
                    }
                }
                Views conn_cards;
                conn_cards.Add(
                    TonalCard(Row {
                        glyph(Ico::Info, 15.0F, toneOf(UseTheme(), ToneRole::Info).fg),
                        Caption(std::format("{} {}",
                                            tr({"Listening at", "监听地址"}), address)).With(Grow()),
                        IconButton(ImageVariant{icon(Ico::Copy)},
                                   tr({"Copy the address", "复制地址"}))
                            .OnClick([clipboard, address] { clipboard->WriteText(address); }),
                    }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Center)))
                        .Key("conn-listen"));
                if (const Setting *admin_key = find_setting("api_key")) {
                    conn_cards.Add(AdminKeyCard(*admin_key, drafts, show_key, key).Key("conn-key"));
                }
                conn_cards.Add(
                    Card(Column {
                        SectionTitle(tr({"Network & TLS", "网络与证书"})),
                        std::move(connection),
                    }.With(Spacing(12.0F), CrossAlign(CrossAxisAlignment::Stretch)))
                        .Key("conn-network"));
                section_body = Column { std::move(conn_cards) }
                                   .With(Spacing(14.0F), CrossAlign(CrossAxisAlignment::Stretch));
            } else if (current_section == SettingsSection::Routing) {
                section_body = Column {
                    SettingCard(SettingsSection::Routing, data, drafts, key, saved, false),
                    SettingCard(SettingsSection::Routing, data, drafts, key, saved, true,
                                {"Circuit breaker", "熔断器"}),
                }.With(Spacing(14.0F), CrossAlign(CrossAxisAlignment::Stretch));
            } else if (current_section == SettingsSection::Cache) {
                section_body = Column {
                    SettingCard(SettingsSection::Cache, data, drafts, key, saved),
                    Card(Column {
                        SectionTitle(tr({"Cache action", "缓存操作"}),
                                     std::format("{} {}",
                                                 tr({"Live entries", "实时条目"}),
                                                 data->overview.cache_entries)),
                        Text(tr({"Clearing drops every cached answer. The next request "
                                 "for the same prompt reaches the relay again.",
                                 "清空会丢弃所有已缓存的回答，下一次相同提示词会重新请求中转站。"}),
                             TextRole::Label),
                        cache_confirm.Get()
                            ? View{Row {
                                  Caption(tr({"Clear the response cache now?", "现在清空响应缓存？"})),
                                  DangerBtn(
                                      Button(tr({"Confirm", "确认"})).With(Enabled(!busy)).OnClick([=] {
                                          cache_confirm = false;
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
                                      true),
                                  OutlinedBtn(
                                      Button(tr({"Cancel", "取消"})).OnClick([=] {
                                          cache_confirm = false;
                                      }),
                                      true),
                              }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Center))}
                            : View{Row {
                                  DangerBtn(
                                      Button(tr({"Clear cache", "清空缓存"})).OnClick([=] {
                                          cache_confirm = true;
                                      }),
                                      true),
                              }},
                        cache_report->empty() ? View{}
                                              : Caption(cache_report.Get()),
                    }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Stretch))),
                }.With(Spacing(14.0F), CrossAlign(CrossAxisAlignment::Stretch));
            } else if (current_section == SettingsSection::Compaction) {
                section_body = SettingCard(SettingsSection::Compaction, data, drafts,
                                           key, saved);
            } else if (current_section == SettingsSection::Telemetry) {
                section_body = SettingCard(SettingsSection::Telemetry, data, drafts,
                                           key, saved);
            } else if (current_section == SettingsSection::Updates) {
                section_body = Column {
                    UpdatesPanel(update_state.Get(), nullptr, data, drafts, key, saved,
                                 on_check_update, on_install_update),
                    SettingCard(SettingsSection::Updates, data, drafts, key, saved),
                }.With(Spacing(14.0F), CrossAlign(CrossAxisAlignment::Stretch));
            } else {
                section_body = Column {
                    Card(Column {
                        SectionTitle(tr({"Configuration file", "配置文件"})),
                        FactRow(tr({"Path", "路径"}), data->config_path),
                        data->config_read_only
                            ? BadgePill(tr({"Read-only deployment", "只读部署"}),
                                        ToneRole::Warn, true)
                            : BadgePill(tr({"Writable", "可写"}), ToneRole::Ok, true),
                    }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Stretch))),
                    PluginPanelRows("settings", data.Get(), key, options_edit),
                    ConfigDocumentCard(data->config_json, key, config_open, saved, false),
                }.With(Spacing(14.0F), CrossAlign(CrossAxisAlignment::Stretch));
            }

            const ThemeSpec &settings_theme = UseTheme();
            NavigationPaneStyle rail_style = NavigationPaneStyle::Default();
            rail_style.background = settings_theme.colors.surface_container_low;
            rail_style.label_style = TextStyle{
                Font::FromFamily(settings_theme.typography.family, 13.5F),
                settings_theme.colors.on_surface_variant};
            rail_style.selected_content = settings_theme.colors.on_secondary_container;
            rail_style.disabled_content = withAlpha(settings_theme.colors.on_surface, 0.38F);
            rail_style.indicator = settings_theme.colors.secondary_container;
            rail_style.expanded_min_width = 180.0F;
            rail_style.item_height = 40.0F;
            rail_style.icon_size = 24.0F;
            rail_style.item_margin = EdgeInsets::Symmetric(0.0F, 2.0F);
            rail_style.item_padding = EdgeInsets::Symmetric(12.0F, 0.0F);
            rail_style.indicator_corner_radius = settings_theme.shapes.medium;
            rail_style.indication = md3Indication(settings_theme.colors.on_secondary_container,
                                                  settings_theme);

            const std::size_t pending = drafts->size();
            Views settings_rows;
            if (banner.Size() > 0) {
                settings_rows.Add(Card(Column { std::move(banner) })
                                      .With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Stretch))
                                      .Key("settings-banner"));
            }
            settings_rows.Add(
                Row {
                    Column {
                        ProvideEnvironment(
                            std::move(rail_style),
                            NavigationPane(std::move(section_items), settings_section, true)
                                .OnChanged([=](std::size_t index) { settings_section = index; })),
                    }
                        .With(Frame{.width = 192.0F}, Padding(8.0F),
                              Background(settings_theme.colors.surface_container_low),
                              CornerRadius(settings_theme.shapes.large),
                              Border{.color = outlineSubtle(settings_theme), .width = 1.0F}),
                    ScrollView {
                        Column {
                            PageHeadline(tr(section_labels[settings_section.Get()]),
                                         tr({"One section at a time; switches save immediately, "
                                             "text waits for Save.",
                                             "每次显示一个分区；开关即时保存，文本等待保存。"})),
                            std::move(section_body),
                        }.With(Spacing(14.0F), CrossAlign(CrossAxisAlignment::Stretch),
                               Padding(EdgeInsets{.right = 14.0F})),
                    }.With(ScrollBar(), Grow()).Key("settings-scroll"),
                }
                    .With(Spacing(14.0F), Grow(), CrossAlign(CrossAxisAlignment::Stretch))
                    .Key("settings-split"));
            settings_rows.Add(
                TonalCard(
                    Row {
                        Caption(std::format("{} {}", pending,
                                            tr({"unsaved changes", "项未保存"})))
                            .With(Grow()),
                        OutlinedBtn(
                            Button(tr({"Discard", "放弃"}))
                                .With(Enabled(!saving && pending > 0))
                                .OnClick([=] {
                                    drafts = SettingDrafts{};
                                    ++revision;
                                })),
                        Button(saving ? tr({"Saving...", "保存中…"}) : tr({"Save", "保存"}))
                            .With(Enabled(!saving && pending > 0))
                            .OnClick(saveDrafts),
                    }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Center)),
                    pending > 0)
                    .Key("settings-draft-bar"));
            body = Column { std::move(settings_rows) }
                       .With(Spacing(12.0F), Grow(), CrossAlign(CrossAxisAlignment::Stretch));
        }
    }

    const std::string title = tr(pages[index]);
    Views header_row;
    header_row.Add(PageHeadline(title, {}).With(Grow()));
    if (index == 5) {
        header_row.Add(TonalBtn(Button(tr({"Configuration JSON", "配置 JSON"}))
                                    .With(Enabled(!busy && drafts->empty()))
                                    .OnClick([=] { config_open = true; })));
    }
    header_row.Add(OutlinedBtn(Button(tr({"Refresh", "刷新"})).With(Enabled(!busy)).OnClick(refresh)));

    return Column {
        Row { std::move(header_row) }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Center)),
        Divider(),
        body,
    }
        .With(Padding(EdgeInsets{24.0F, 20.0F, 24.0F, 24.0F}), Spacing(16.0F), Grow(),
              CrossAlign(CrossAxisAlignment::Stretch))
        .With(Dialog{
            .visible = provider_removal.Get().open &&
                       !data->providers.empty(),
            .content = [=]() -> View {
                if (!provider_removal->open) {
                    return View{};
                }
                return RemoveProviderCard(provider_removal.Get(), data.Get(), key, provider_removal,
                                          saved);
            },
            .on_dismiss_request = [=] { provider_removal = ProviderRemoval{}; },
        })
        .With(Dialog{
            .visible = route_removal.Get().open && !data->routes.empty(),
            .content = [=]() -> View {
                if (!route_removal->open) {
                    return View{};
                }
                return RemoveRouteCard(route_removal.Get(), data.Get(), key, route_removal, saved);
            },
            .on_dismiss_request = [=] { route_removal = RouteRemoval{}; },
        })
        .With(Dialog{
            .visible = log_detail.Get().open,
            .content = [=]() -> View {
                if (!log_detail->open) {
                    return View{};
                }
                // The entry is looked up by `seq` on every paint: a poll can
                // insert rows above it while the dialog is open, and an index
                // would then describe a different request.
                const auto found = std::ranges::find_if(
                    data->logs, [&](const LogLine &line) { return line.seq == log_detail->seq; });
                if (found == data->logs.end()) {
                    return View{};
                }
                return LogDetailCard(*found, [=] { log_detail = LogDetail{}; }, [=] {
                    // "Turn on body logging" is a settings change, so it goes
                    // there; resetting the log filters left the user looking at
                    // the same page with the same entry.
                    log_detail = LogDetail{};
                    settings_section = static_cast<std::size_t>(SettingsSection::Telemetry);
                    on_navigate(5);
                });
            },
            .on_dismiss_request = [=] { log_detail = LogDetail{}; },
        })
        .With(Dialog{
            .visible = config_open.Get(),
            .content = [=]() -> View {
                return ConfigDocumentCard(data->config_json, key, config_open, saved);
            },
            .on_dismiss_request = [=] { config_open = false; },
        })
        .With(Dialog{
            .visible = edit.Get().open &&
                       (edit->creating ||
                        providerIndexById(data->config_json, edit->id) !=
                            std::numeric_limits<std::size_t>::max()),
            .content = [=]() -> View {
                if (!edit->creating &&
                    providerIndexById(data->config_json, edit->id) ==
                        std::numeric_limits<std::size_t>::max()) {
                    return View{};
                }
                return EditProviderCard(edit->creating, data.Get(), key, edit, saved);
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
            .visible = plugin_removal.Get().open,
            .content = [=]() -> View {
                return RemovePluginCard(plugin_removal.Get(), data.Get(), key, plugin_removal,
                                        saved);
            },
            .on_dismiss_request = [=] { plugin_removal = PluginRemoval{}; },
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
            .visible = token_open.Get(),
            .content = [=]() -> View {
                const Overview &live = data->overview;
                return ExactTokenCard(exactTokenString(live.tokens_prompt +
                                                       live.tokens_completion),
                                      exactTokenString(live.tokens_prompt),
                                      exactTokenString(live.tokens_completion),
                                      [=] { token_open = false; });
            },
            .on_dismiss_request = [=] { token_open = false; },
        })
        .With(Dialog{
            .visible = flow.Get().open,
            .content = [=]() -> View {
                // Keyed by plugin and login id: a new flow mounts a fresh card,
                // so a callback URL pasted for another plugin cannot leak into
                // this one's login.
                return LoginCard(flow, key, refresh).Key(flow->provider + ":" + flow->id);
            },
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
                  {.tooltip = "gale",
                   .menu =
                       {
                           MenuItem(tr({"Show window", "显示窗口"}), [model] { model->ShowWindow(); }),
                           MenuSection{},
                           MenuItem(tr({"Quit", "退出"}),
                                    [application] { application.Quit(); }),
                       }});
    } catch (const std::exception &error) {
        std::fprintf(stderr, "gale-desktop: no tray icon: %s\n", error.what());
    }
}

// The sidebar. Fixed width, brand header, one gateway status card, the six
// destinations, and a dock of window-level controls at the bottom.
//
// The status card is the answer to "is this thing running and where", which is
// the first question anybody opening the window has. It is a card rather than a
// line of text because it is also the copy target for the base URL.
[[huxerui::composable]]
View Sidebar(State<std::size_t> selected, State<bool> dark, State<bool> chinese,
             State<std::array<std::size_t, 3>> counts, State<int> warnings,
             State<GatewayState> gateway, State<std::string> key,
             State<UpdateSnapshot> update_state,
             std::function<void()> on_service,
             std::function<void()> on_open_updates) {
    const ThemeSpec &theme = UseTheme();
    const ApplicationHandle application = UseApplication();
    const auto clipboard = application.Clipboard();

    std::vector<NavigationItem> items;
    const std::array<Ico, 6> icons{Ico::Overview, Ico::Providers, Ico::Routes, Ico::Logs,
                                   Ico::Plugins, Ico::Settings};
    for (std::size_t i = 0; i < pages.size(); ++i) {
        std::string label = tr(pages[i]);
        // Only the three pages that hold a counted thing carry a number; a
        // count on Settings would be noise.
        const int slot = i == 1 ? 0 : i == 2 ? 1 : i == 4 ? 2 : -1;
        if (slot >= 0 && counts->at(static_cast<std::size_t>(slot)) > 0) {
            label += std::format("   {}", counts->at(static_cast<std::size_t>(slot)));
        }
        // Validation issues and open breakers are reported on the page that
        // fixes them. Appended to the label rather than drawn as a row of its
        // own: a fixed sidebar that grows when the config is unhealthy moves
        // every destination under the pointer.
        if (i == 5 && warnings.Get() > 0) {
            label += std::format("   \u26a0 {}", warnings.Get());
        }
        items.emplace_back(ImageVariant{icon(icons[i])}, label);
    }

    const std::string address = consoleUrl(options.https, options.port);
    const Label role = options.serving ? Label{"hosting the gateway", "正在托管网关"}
                                       : Label{"attached to a gateway", "连接到已有网关"};

    View brand = Row {
        Row {
            glyph(Ico::Logo, 22.0F, theme.colors.on_primary),
        }
            .With(Frame{.width = 36.0F, .height = 36.0F},
                  MainAlign(MainAxisAlignment::Center),
                  CrossAlign(CrossAxisAlignment::Center),
                  Background(theme.colors.primary),
                  CornerRadius(theme.shapes.medium)),
        Text("gale", TextRole::Body)
            .Style(TextStyle{.font = Font::Monospace(15.0F).WithWeight(FontWeight::SemiBold),
                             .foreground = theme.colors.on_surface}),
    }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Center));

    // The badge reports what the last read actually found. It is the card's
    // whole job: an "Online" beside a page that says "Gateway unavailable" is
    // worse than no card at all.
    const GatewayState reach = gateway.Get();
    const ToneRole reach_role = reach == GatewayState::Online    ? ToneRole::Ok
                                : reach == GatewayState::Offline ? ToneRole::Error
                                                                 : ToneRole::Warn;

    View status = Column {
        Row {
            BadgePill(tr(gatewayLabel(reach)), reach_role, true),
            Spacer().With(Grow(1.0F)),
            IconButton(ImageVariant{icon(Ico::Copy)}, tr({"Copy the base URL", "复制基础地址"}))
                .OnClick([clipboard, address] { clipboard->WriteText(address); }),
        }.With(CrossAlign(CrossAxisAlignment::Center)),
        Mono(address, 12.0F, theme.colors.on_surface),
        Caption(tr(role)),
    }.With(Spacing(5.0F), CrossAlign(CrossAxisAlignment::Stretch), Padding(12.0F),
           Background(theme.colors.surface_container), CornerRadius(theme.shapes.medium),
           Border{.color = outlineSubtle(theme), .width = 1.0F});

    View dock = Row {
        IconButton(ImageVariant{icon(dark.Get() ? Ico::Sun : Ico::Moon)},
                   dark.Get() ? tr({"Light mode", "浅色模式"}) : tr({"Dark mode", "深色模式"}))
            .OnClick([dark] { dark = !dark.Get(); }),
        IconButton(ImageVariant{icon(Ico::Globe)},
                   chinese.Get() ? std::string{"Switch to English"} : std::string{"切换到中文"})
            .OnClick([chinese] {
                setLanguage(!chinese.Get());
                chinese = !chinese.Get();
            }),
        IconButton(ImageVariant{icon(Ico::Sliders)}, tr({"Service control", "服务控制"}))
            .OnClick(on_service),
    }.With(Spacing(4.0F), CrossAlign(CrossAxisAlignment::Center));

    Views sidebar;
    sidebar.Add(brand);
    sidebar.Add(status);
    sidebar.Add(NavigationPane(std::move(items), selected, true)
                    .OnChanged([selected](std::size_t index) { selected = index; }));
    sidebar.Add(Spacer().With(Grow(1.0F)));
    if (const UpdateSnapshot &up = update_state.Get(); up.checked && up.info.update_available) {
        sidebar.Add(
            TonalCard(
                Row {
                    glyph(Ico::Download, 15.0F, theme.colors.on_primary_container),
                    Caption(std::format("{} {}", tr({"Update", "发现新版"}), up.info.tag))
                        .With(Grow()),
                    TextBtn(Button(tr({"View", "查看"})).OnClick(on_open_updates)),
                }.With(Spacing(6.0F), CrossAlign(CrossAxisAlignment::Center)),
                true)
                .Key("sidebar-update-banner"));
    }
    sidebar.Add(Divider());
    sidebar.Add(Row {
        Caption(tr({"Start at login", "开机自启"})).With(Grow()),
        Switch(autostart_state == AutostartState::Enabled)
            .With(Enabled(autostart_state != AutostartState::Unsupported))
            .OnChanged([](bool value) {
                autostart_state = value
                                      ? enableAutostart(autostartArguments(last_args)).state
                                      : disableAutostart().state;
            }),
    }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Center)));
    sidebar.Add(dock);

    return Column { std::move(sidebar) }.With(Frame{.width = 232.0F}, Padding(14.0F), Spacing(12.0F),
           Background(theme.colors.surface_container_low));
}

// Reload, reset, shutdown and the admin key. Every one of these is a button that
// changes the running gateway rather than the file, so each says what it does
// and the two that destroy state ask first.
[[huxerui::composable]]
View ServiceCard(State<bool> open, State<std::string> key, std::function<void()> on_changed) {
    auto http = UseService<HttpClient>();
    auto busy = UseState(false);
    auto report = UseState(std::string{});
    auto confirm = UseState(std::string{});
    auto draft = UseState(TextEditingValue::FromText(""));
    auto tasks = UseTaskScope();
    const std::string credential = key;

    const auto post = [=](std::string path, std::string label) {
        if (busy) {
            return;
        }
        busy = true;
        report = std::string{};
        confirm = std::string{};
        tasks.Launch([=]() -> Task<void> {
            Reply reply = co_await send(*http, credential, HttpMethod::Post, std::move(path));
            busy = false;
            report = reply.ok() ? std::format("{} · {}", label, tr({"done", "已完成"}))
                                : reply.reachable() ? formatSaveReply(reply.status, reply.body)
                                                    : reply.transport_error;
            if (reply.ok()) {
                on_changed();
            }
        });
    };

    const auto armed = [=](std::string id, std::string label, std::string path) -> View {
        if (confirm.Get() != id) {
            return DangerBtn(
                Button(std::move(label)).With(Enabled(!busy)).OnClick([=] { confirm = id; }),
                true);
        }
        return Row {
            Caption(tr({"This cannot be undone.", "此操作无法撤销。"})),
            DangerBtn(
                Button(tr({"Confirm", "确认"})).With(Enabled(!busy)).OnClick([=] {
                    post(std::move(path), label);
                }),
                true),
            OutlinedBtn(Button(tr({"Cancel", "取消"})).OnClick([confirm] {
                confirm = std::string{};
            }), true),
        }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Center));
    };

    return DialogCard(Column {
        SectionTitle(tr({"Service control", "服务控制"}),
                     tr({"Actions on the running gateway, not on the file",
                         "这些操作作用于运行中的网关，而不是配置文件"})),
        Row {
            TonalBtn(Button(tr({"Reload config", "重新加载配置"})).With(Enabled(!busy)).OnClick([=] {
                post("/reload", tr({"Reload", "重新加载"}));
            })),
            armed("reset", tr({"Reset statistics", "重置统计"}), "/reset-stats"),
        }.With(Spacing(10.0F), CrossAlign(CrossAxisAlignment::Center)),
        options.serving ? armed("stop", tr({"Shut down gateway", "关闭网关"}), "/shutdown")
                        : View{Caption(tr({"This window attached to a gateway it did not start, "
                                           "so it will not stop it.",
                                           "本窗口连接的是别处启动的网关，因此不会关闭它。"}))},
        Divider(),
        TextField(draft)
            .Secure(true)
            .Label(tr({"Gateway API key", "网关密钥"}))
            .OnChanged([draft](const TextEditingValue &value) { draft = value; }),
        Row {
            Button(tr({"Save key", "保存密钥"}))
                .With(Enabled(!busy && !draft->text.empty()))
                .OnClick([=] {
                    key = draft->text;
                    draft = TextEditingValue::FromText("");
                }),
            DangerBtn(Button(tr({"Forget", "清除"})).With(Enabled(!key->empty())).OnClick([key] {
                key = std::string{};
            }), false),
            Spacer().With(Grow(1.0F)),
            OutlinedBtn(Button(tr({"Close", "关闭"})).OnClick([open] { open = false; })),
        }.With(Spacing(8.0F), CrossAlign(CrossAxisAlignment::Center)),
        report->empty() ? View{} : Caption(report.Get()),
    }.With(Spacing(12.0F), CrossAlign(CrossAxisAlignment::Stretch)));
}

[[huxerui::composable]]
View Console(State<bool> dark, State<bool> chinese) {
    auto selected = UseState<std::size_t>(0);
    auto settings_section = UseState<std::size_t>(
        static_cast<std::size_t>(SettingsSection::Connection));
    auto key = UseState(std::string{});
    auto counts = UseState(std::array<std::size_t, 3>{});
    auto warnings = UseState(0);
    auto gateway = UseState(GatewayState::Online);
    auto service = UseState(false);
    auto update_state = UseState(UpdateSnapshot{});
    auto update_runtime = UseState(std::make_shared<UpdateRuntime>());
    auto update_tasks = UseTaskScope();
    auto toast = UseToast();
    const ThemeSpec &theme = UseTheme();
    const ApplicationHandle application = UseApplication();
    const WindowHandle window = UseWindow();
    const auto model = UseService<ShellModel>();
    const bool tray_available = application.SystemTray().IsAvailable();

    const auto watchUpdate = [=]() {
        const auto runtime = update_runtime.Get();
        update_tasks.Launch([=]() -> Task<void> {
            std::uint64_t seen = update_state->generation;
            while (true) {
                const UpdateSnapshot snap = runtime->snapshot();
                if (snap.generation != seen) {
                    seen = snap.generation;
                    update_state = snap;
                    if (snap.restart_required) {
                        toast.Show(tr({"Update ready; restarting...", "更新已就绪，正在重启…"}));
                        co_await Delay(std::chrono::milliseconds(400));
                        application.Quit();
                        co_return;
                    }
                }
                if (!snap.checking && !snap.installing) {
                    co_return;
                }
                co_await Delay(std::chrono::milliseconds(120));
            }
        });
    };

    const auto currentUpdatePrefs = [=]() -> UpdatePreferences {
        UpdatePreferences prefs;
        if (auto store = gale::ConfigStore::load(gale::defaultConfigPath())) {
            const auto &s = store->config().server;
            prefs.china_mirror = s.china_mirror;
            prefs.channel = s.update_channel;
            prefs.source = s.update_source;
            prefs.mirror = s.update_mirror;
        }
        return prefs;
    };

    const auto triggerCheck = [=](bool silent) {
        launchUpdateCheck(update_runtime.Get(), silent, currentUpdatePrefs());
        watchUpdate();
    };

    const auto triggerInstall = [=]() {
        const UpdateSnapshot snap = update_state.Get();
        if (!snap.checked || !snap.info.update_available || !snap.info.asset_available) {
            return;
        }
        launchUpdateInstall(update_runtime.Get(), snap.info, appExecutablePath(),
                            autostartArguments(last_args), currentUpdatePrefs().mirror);
        watchUpdate();
    };

    // Silent background update check once on startup when enabled.
    Lifecycle([=] {
        const char *no_check = std::getenv("GALE_NO_UPDATE_CHECK");
        if (shouldAutoCheckUpdates(no_check, options.auto_check_updates)) {
            triggerCheck(true);
        }
    });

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

    // Reading `chinese` is what subscribes this scope to the language toggle:
    // every page below is re-invoked with fresh `tr()` results when it changes.
    (void)chinese.Get();

    return Row {
        Sidebar(selected, dark, chinese, counts, warnings, gateway, key, update_state,
                [service] { service = true; },
                [selected, settings_section] {
                    settings_section = static_cast<std::size_t>(SettingsSection::Updates);
                    selected = std::size_t{5};
                }),
        Divider(Axis::Vertical),
        PageView(selected, key, counts, warnings, gateway, settings_section, update_state,
                 [selected](std::size_t page) { selected = page; },
                 [triggerCheck] { triggerCheck(false); },
                 triggerInstall)
            .Key(selected.Get()),
    }
        .With(CrossAlign(CrossAxisAlignment::Stretch), Background(theme.colors.surface))
        .With(Dialog{
            .visible = service.Get(),
            .content = [=]() -> View {
                return ServiceCard(service, key, [counts, warnings] {
                    counts = std::array<std::size_t, 3>{};
                    warnings = 0;
                });
            },
            .on_dismiss_request = [=] { service = false; },
        });
}

View App() {
    auto dark = UseState(darkMode);
    auto chinese = UseState(languageFlag());
    darkMode = dark.Get();
    return Theme {md3Definition(dark.Get()), Console(dark, chinese)};
}

const Application application{
    App,
    {.window = {.title = "gale", .initial_size = {1140.0F, 740.0F},
                .minimum_size = Size{760.0F, 480.0F}},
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
        std::fprintf(stderr, "gale-desktop: %s", args.error.c_str());
        std::fputs(kUsage.data(), stderr);
        return 2;
    }
    if (args.help) {
        std::fputs(kUsage.data(), stdout);
        return 0;
    }

    setExecutablePath(gale::pathFromUtf8(argv[0]));
    // Set before the defaults are resolved, so `--config` and `--state-dir`
    // reach the same resolution the CLI uses and a login entry reproduces the
    // paths it was created with.
    if (!args.config_path.empty()) setPathEnvironment("GALE_CONFIG", args.config_path);
    if (!args.state_dir.empty()) setPathEnvironment("GALE_STATE_DIR", args.state_dir);
    const std::filesystem::path config_path = gale::defaultConfigPath();
    const std::filesystem::path state_dir = gale::defaultStateDir();

    // Decided before a port is bound: asking "is autostart on?" must work while
    // another instance holds the port.
    if (args.autostart_status) {
        const AutostartStatus status = queryAutostart();
        std::printf("%s\n", tr(autostartLabel(status.state)));
        if (!status.path.empty()) std::printf("%s\n", status.path.c_str());
        if (!status.message.empty()) std::fprintf(stderr, "gale: %s\n", status.message.c_str());
        return status.state == AutostartState::Unsupported ? 1 : 0;
    }
    if (args.autostart || args.no_autostart) {
        const AutostartStatus status =
            args.autostart ? enableAutostart(autostartArguments(args)) : disableAutostart();
        std::printf("%s: %s\n", tr(autostartLabel(status.state)), status.path.c_str());
        if (!status.message.empty()) std::fprintf(stderr, "gale: %s\n", status.message.c_str());
        if (status.state == AutostartState::Unsupported) return 1;
        // Falls through: setting autostart is a one-time action, and the user who
        // typed it expects the application to come up afterwards.
    }
    autostart_state = queryAutostart().state;
#if defined(__linux__)
    if (const auto updated = resolveLinuxSchemaDataDirs(
            std::getenv("GSETTINGS_SCHEMA_DIR"), std::getenv("XDG_DATA_DIRS"))) {
        setPathEnvironment("XDG_DATA_DIRS", *updated);
    }
#endif

    options.https = args.https;
    options.port = args.port;
    if (!args.serve) {
        return -1;
    }

    // ── host the gateway ──────────────────────────────────────────────────
    auto store = gale::ConfigStore::loadOrSeed(config_path);
    if (!store) {
        std::fprintf(stderr, "gale: %s\n", store.error().c_str());
        return 1;
    }
    gale::AppConfig config = store->config();
    options.auto_check_updates = config.server.check_updates;
    // `--port` is an override for this run only, exactly as the CLI's flag is:
    // it must reach the listener, not just the address the window prints. The
    // flag was parsed and then dropped, so `--serve --port 0` probed the
    // configured port and refused to start beside a live instance.
    if (args.port_given) {
        config.server.port = args.port;
    }
    if (const auto validation = gale::validate(config); !validation.ok()) {
        std::fprintf(stderr, "gale: %s\n", validation.summary().c_str());
        return 1;
    }
    if (!store->existsOnDisk()) {
        if (const auto saved = store->save(); !saved) {
            std::fprintf(stderr, "gale: %s\n", saved.error().c_str());
            return 1;
        }
    }

    auto hosted = std::make_unique<Gateway>();
    hosted->server = std::make_unique<gale::ProxyServer>();
    hosted->server->setConfigPath(gale::pathToUtf8(config_path));
    if (const auto started = hosted->server->start(config); !started) {
        std::fprintf(stderr, "gale: %s\n", started.error().c_str());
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

