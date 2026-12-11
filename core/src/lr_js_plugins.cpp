module;

#include <quickjs.h>

module literouter.core;
import std;
import nlohmann.json;

#include "lr_dump.h"
#include "lr_js_plugins.h"
#include "lr_plugin_login.h"

namespace literouter::detail {
namespace {
using json = nlohmann::json;
constexpr std::size_t kMaxSource = 512 * 1024;
constexpr std::size_t kMaxBody = 4 * 1024 * 1024;
constexpr std::size_t kMaxStreamEvent = 1024 * 1024;

std::string readLimited(const std::filesystem::path &path, std::size_t limit) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) return {};
    const auto size = std::filesystem::file_size(path, ec);
    if (ec || size > limit) return {};
    std::ifstream in(path, std::ios::binary);
    std::string text(static_cast<std::size_t>(size), '\0');
    return in.read(text.data(), static_cast<std::streamsize>(text.size())) ? text : std::string{};
}

json readObject(const std::filesystem::path &path) {
    return json::parse(readLimited(path, kMaxSource), nullptr, false);
}

std::expected<json, std::string> providerPresets(const json &settings, std::string_view plugin_id,
                                                bool streaming) {
    auto out = json::array();
    const auto list = settings.find("providers");
    if (list == settings.end()) return out;
    const auto invalid = [] { return std::unexpected("Invalid plugin provider presets"); };
    if (!list->is_array() || list->empty() || list->size() > 32) return invalid();
    std::set<std::string, std::less<>> ids;
    for (const auto &entry : *list) {
        if (!entry.is_object()) return invalid();
        // Project only these fields. Credentials, arbitrary headers and other
        // provider settings never come from a plugin manifest.
        for (auto it = entry.begin(); it != entry.end(); ++it) {
            if (it.key() != "id" && it.key() != "name" && it.key() != "base_url" &&
                it.key() != "models" && it.key() != "supports_stream") return invalid();
        }
        const auto id = entry.find("id");
        const auto name = entry.find("name");
        const auto url = entry.find("base_url");
        const auto stream = entry.find("supports_stream");
        if (id == entry.end() || !id->is_string() || !isPluginProtocolName(id->get_ref<const std::string &>()) ||
            !ids.insert(id->get<std::string>()).second ||
            (name != entry.end() && (!name->is_string() || name->get_ref<const std::string &>().size() > 128)) ||
            url == entry.end() || !url->is_string() ||
            (stream != entry.end() && !stream->is_boolean())) return invalid();
        const auto &base = url->get_ref<const std::string &>();
        std::string root, path, scheme;
        if (base.size() > 2048 || !(base.starts_with("https://") || base.starts_with("http://")) ||
            base.find_first_of("?#\\") != std::string::npos ||
            std::ranges::any_of(base, [](unsigned char c) { return c <= 0x20 || c == 0x7f; }) ||
            !splitBaseUrl(base, root, path, scheme)) return invalid();
        auto models = json::array();
        if (const auto names = entry.find("models"); names != entry.end()) {
            if (!names->is_array() || names->size() > 256) return invalid();
            std::set<std::string, std::less<>> seen;
            for (const auto &model : *names) {
                if (!model.is_string()) return invalid();
                const auto &value = model.get_ref<const std::string &>();
                if (value.empty() || value.size() > 256 || trim(value) != value ||
                    std::ranges::any_of(value, [](unsigned char c) { return c < 0x20 || c == 0x7f; })) return invalid();
                if (seen.insert(value).second) models.push_back(value);
            }
        }
        out.push_back({{"key", std::string{plugin_id} + "/" + id->get<std::string>()},
                       {"id", *id}, {"name", name == entry.end() || name->get_ref<const std::string &>().empty() ? *id : *name},
                       {"base_url", base}, {"protocol", std::string{kJsProtocolPrefix} + std::string{plugin_id}},
                       {"models", std::move(models)}, {"supports_stream", streaming && (stream == entry.end() || *stream == true)}});
    }
    return out;
}

struct Value {
    Value(JSContext *context, JSValue value) : ctx(context), val(value) {}
    ~Value() { JS_FreeValue(ctx, val); }
    Value(const Value &) = delete;
    Value &operator=(const Value &) = delete;
    JSContext *ctx;
    JSValue val;
};

std::filesystem::path inside(const std::filesystem::path &root, const std::filesystem::path &path) {
    std::error_code ec;
    auto resolved = std::filesystem::canonical(path, ec);
    if (ec) return {};
    auto relative = resolved.lexically_relative(root);
    if (relative.empty() || relative.is_absolute() || *relative.begin() == "..") return {};
    return resolved;
}

char *moduleName(JSContext *ctx, const char *base, const char *requested, void *opaque) {
    try {
        std::string_view name{requested};
        if (name.starts_with("./") || name.starts_with("../")) {
            const auto &root = *static_cast<const std::filesystem::path *>(opaque);
            auto path = inside(root, pathFromUtf8(base).parent_path() / pathFromUtf8(name));
            if (!path.empty() && (path.extension() == ".js" || path.extension() == ".mjs")) {
                return js_strdup(ctx, pathToUtf8(path).c_str());
            }
        }
    } catch (...) {}
    JS_ThrowReferenceError(ctx, "imports must be relative JavaScript modules inside the plugin");
    return nullptr;
}

JSModuleDef *loadModule(JSContext *ctx, const char *name, void *) {
    try {
        const auto text = readLimited(pathFromUtf8(name), kMaxSource);
        if (!text.empty()) {
            Value compiled{ctx, JS_Eval(ctx, text.data(), text.size(), name,
                                       JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY)};
            if (!JS_IsException(compiled.val)) return static_cast<JSModuleDef *>(JS_VALUE_GET_PTR(compiled.val));
            return nullptr;
        }
    } catch (...) {}
    JS_ThrowReferenceError(ctx, "plugin module not found or too large");
    return nullptr;
}

void clearException(JSContext *ctx) {
    if (JS_HasException(ctx)) JS_FreeValue(ctx, JS_GetException(ctx));
}
} // namespace

struct JsPlugin::Impl {
    mutable std::atomic<std::uint64_t> failures{0};
    std::set<std::string, std::less<>> hooks;
    std::set<std::string, std::less<>> events;
    std::map<std::string, std::string, std::less<>> strategies;
    mutable std::timed_mutex lock;
    std::filesystem::path root;
    JSRuntime *runtime = nullptr;
    JSContext *ctx = nullptr;
    JSValue exports = JS_UNDEFINED;
    JSValue runner = JS_UNDEFINED;
    bool jobs_failed = false;
    std::chrono::steady_clock::time_point deadline;
    ~Impl() {
        if (ctx) {
            JS_UpdateStackTop(runtime);
            JS_FreeValue(ctx, runner);
            JS_FreeValue(ctx, exports);
            JS_FreeContext(ctx);
        }
        if (runtime) JS_FreeRuntime(runtime);
    }
};

JsPlugin::JsPlugin(std::string name, json cfg)
    : id(std::move(name)), options(std::move(cfg)), presets(json::array()), impl_(std::make_unique<Impl>()) {}
JsPlugin::~JsPlugin() = default;
bool JsPlugin::has(std::string_view hook) const { return impl_->hooks.contains(hook) || impl_->strategies.contains(hook); }
bool JsPlugin::wantsEvent(std::string_view event) const { return impl_->events.empty() || impl_->events.contains(event); }
std::vector<std::string> JsPlugin::strategies() const {
    std::vector<std::string> out;
    for (const auto &entry : impl_->strategies) out.push_back(entry.second);
    return out;
}
std::uint64_t JsPlugin::failures() const { return impl_->failures.load(std::memory_order_relaxed); }

std::expected<void, std::string> JsPlugin::load(const std::filesystem::path &root,
                                               const std::filesystem::path &entry) {
    auto &p = *impl_;
    std::error_code ec;
    p.root = std::filesystem::canonical(root, ec);
    const auto path = ec ? std::filesystem::path{} : inside(p.root, entry);
    if (path.empty() || (path.extension() != ".js" && path.extension() != ".mjs")) {
        return std::unexpected("Invalid plugin entry point");
    }
    const auto text = readLimited(path, kMaxSource);
    if (text.empty()) return std::unexpected("Plugin entry is empty, unreadable or too large");
    p.runtime = JS_NewRuntime();
    if (!p.runtime) return std::unexpected("Cannot create JavaScript runtime");
    JS_SetMemoryLimit(p.runtime, 64 * 1024 * 1024);
    JS_SetMaxStackSize(p.runtime, 512 * 1024);
    JS_SetCanBlock(p.runtime, false);
    JS_SetInterruptHandler(p.runtime, [](JSRuntime *, void *ud) -> int {
        return std::chrono::steady_clock::now() >= static_cast<Impl *>(ud)->deadline;
    }, &p);
    JS_SetModuleLoaderFunc(p.runtime, moduleName, loadModule, &p.root);
    p.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    JSContext *ctx = p.ctx = JS_NewContext(p.runtime);
    if (!ctx) return std::unexpected("Cannot create JavaScript context");
    constexpr std::string_view runner = R"js((() => {
      const parse = JSON.parse, stringify = JSON.stringify, apply = Reflect.apply;
      return (hook, kind, input) => {
        const {body, context, state} = parse(input);
        let rejection;
        context.state = state;
        if (kind === 'onRequest') context.reject = (status, message) => {
          if (Number.isInteger(status) && status >= 400 && status <= 599 && typeof message === 'string') {
            rejection = {status, message: message.slice(0, 1024)};
          }
        };
        const result = kind.startsWith('strategy:') ? apply(hook, undefined, [context.model, body, context.options])
          : kind === 'onUsage' ? apply(hook, undefined, [body, context.options])
          : apply(hook, undefined, [body, context]);
        if (result && typeof result.then === 'function') throw new Error('synchronous hooks only');
        if (!rejection && result !== undefined && kind !== 'onUsage') {
          const array = kind === 'models' || kind.startsWith('strategy:');
          const nullable = kind === 'onEvent' || kind === 'stream' || kind === 'onRequest' || kind === 'onResponse' || kind === 'onProvider';
          if (!(nullable && result === null) && (array ? !Array.isArray(result) : typeof result !== 'object' || Array.isArray(result) || result === null)) {
            throw new Error('unexpected hook result');
          }
        }
        return stringify({result, state: context.state, rejection});
      };
    })())js";
    p.runner = JS_Eval(ctx, runner.data(), runner.size(), "<hook runtime>", JS_EVAL_TYPE_GLOBAL);
    const auto name = pathToUtf8(path);
    Value module{ctx, JS_Eval(ctx, text.data(), text.size(), name.c_str(),
                             JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY)};
    if (JS_IsException(p.runner) || JS_IsException(module.val)) return std::unexpected("Cannot compile JavaScript plugin");
    auto *def = static_cast<JSModuleDef *>(JS_VALUE_GET_PTR(module.val));
    Value executed{ctx, JS_EvalFunction(ctx, JS_DupValue(ctx, module.val))};
    const auto state = JS_PromiseState(ctx, executed.val);
    if (JS_IsException(executed.val) || state == JS_PROMISE_PENDING || state == JS_PROMISE_REJECTED) {
        return std::unexpected("JavaScript plugin initialization failed");
    }
    p.exports = JS_GetModuleNamespace(ctx, def);
    if (JS_IsException(p.exports)) return std::unexpected("Cannot read JavaScript exports");
    for (const auto *key : {"onRequest", "onProvider", "onResponse", "onEvent", "onUsage",
                             "encode", "decode", "stream", "models", "codexRequest"}) {
        Value v{ctx, JS_GetPropertyStr(ctx, p.exports, key)};
        if (JS_IsFunction(ctx, v.val)) p.hooks.emplace(key);
    }
    Value events{ctx, JS_GetPropertyStr(ctx, p.exports, "events")};
    if (JS_IsArray(events.val)) {
        Value size{ctx, JS_GetPropertyStr(ctx, events.val, "length")};
        uint32_t len = 0;
        if (JS_ToUint32(ctx, &len, size.val) == 0) {
            for (uint32_t i = 0; i < std::min(len, 128u); ++i) {
                Value e{ctx, JS_GetPropertyUint32(ctx, events.val, i)};
                if (!JS_IsString(e.val)) continue;
                const char *name = JS_ToCString(ctx, e.val);
                if (name) { p.events.emplace(name); JS_FreeCString(ctx, name); }
            }
        }
    }
    Value strategies{ctx, JS_GetPropertyStr(ctx, p.exports, "strategies")};
    JSPropertyEnum *props = nullptr;
    uint32_t length = 0;
    if (JS_IsObject(strategies.val) && JS_GetOwnPropertyNames(ctx, &props, &length, strategies.val, JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) == 0) {
        for (uint32_t i = 0; i < std::min(length, 32u); ++i) {
            const char *name = JS_AtomToCString(ctx, props[i].atom);
            if (!name) continue;
            const std::string key{name};
            JS_FreeCString(ctx, name);
            if (isPluginProtocolName(key)) p.strategies.emplace("strategy:" + key, key);
        }
        JS_FreePropertyEnum(ctx, props, length);
    }
    provider = codex_login ? has("codexRequest") : has("encode") && has("decode");
    streaming = provider && (codex_login || has("stream"));
    return {};
}

std::optional<json> JsPlugin::call(std::string_view hook, const json &body,
                                    const json &context, json &state, json *rejection) const {
    if (!has(hook)) return {};
    using namespace std::chrono_literals;
    auto &p = *impl_;
    const auto deadline = std::chrono::steady_clock::now() +
                          (hook == "onEvent" ? 50ms : hook.starts_with("strategy:") ? 20ms : 250ms);
    const auto fail = [&]() -> std::optional<json> {
        p.failures.fetch_add(1, std::memory_order_relaxed);
        return {};
    };
    std::unique_lock hold{p.lock, std::defer_lock};
    if (!hold.try_lock_until(deadline)) return fail();
    if (p.jobs_failed) return fail();
    p.deadline = deadline;
    JS_UpdateStackTop(p.runtime);
    JSContext *ctx = p.ctx;
    json meta = context;
    meta["options"] = options;
    const auto input = dumpJson(json{{"body", body}, {"context", std::move(meta)}, {"state", state}});
    if (input.size() > kMaxBody) return fail();
    const std::string key{hook};
    const auto lookup = [&] {
        if (const auto strategy = p.strategies.find(hook); strategy != p.strategies.end()) {
            Value list{ctx, JS_GetPropertyStr(ctx, p.exports, "strategies")};
            Value entry{ctx, JS_GetPropertyStr(ctx, list.val, strategy->second.c_str())};
            return JS_IsFunction(ctx, entry.val) ? JS_DupValue(ctx, entry.val) : JS_GetPropertyStr(ctx, entry.val, "order");
        }
        return JS_GetPropertyStr(ctx, p.exports, key.c_str());
    };
    Value fn{ctx, lookup()};
    Value kind{ctx, JS_NewString(ctx, key.c_str())};
    Value arg{ctx, JS_NewStringLen(ctx, input.data(), input.size())};
    JSValue argv[]{fn.val, kind.val, arg.val};
    Value reply{ctx, JS_Call(ctx, p.runner, JS_UNDEFINED, 3, argv)};
    // Promise jobs are not part of the synchronous plugin ABI. Drain within
    // this deadline, and never let unfinished jobs run on a later request.
    while (JS_IsJobPending(p.runtime)) {
        JSContext *job_ctx = nullptr;
        if (std::chrono::steady_clock::now() >= deadline || JS_ExecutePendingJob(p.runtime, &job_ctx) < 0) {
            clearException(ctx);
            p.jobs_failed = true;
            return fail();
        }
    }
    if (!JS_IsString(reply.val)) { clearException(ctx); return fail(); }
    std::size_t size = 0;
    const char *out = JS_ToCStringLen(ctx, &size, reply.val);
    if (!out) { clearException(ctx); return fail(); }
    auto result = size <= kMaxBody ? json::parse(std::string_view{out, size}, nullptr, false) : json{};
    JS_FreeCString(ctx, out);
    if (!result.is_object()) return fail();
    if (auto it = result.find("state"); it != result.end() && it->is_object()) state = std::move(*it);
    if (rejection) {
        if (auto it = result.find("rejection"); it != result.end()) *rejection = std::move(*it);
    }
    if (auto it = result.find("result"); it != result.end()) return std::move(*it);
    return {};
}

void JsPlugins::reload(const std::filesystem::path &dir) {
    std::scoped_lock hold{reload_mutex_};
    directory_ = dir;
    reloadLocked();
}

void JsPlugins::reloadLocked() {
    std::vector<std::shared_ptr<const JsPlugin>> next;
    std::error_code ec;
    std::vector<std::filesystem::path> roots;
    if (!directory_.empty()) {
        for (std::filesystem::directory_iterator it{directory_, ec}, end; !ec && it != end; it.increment(ec)) {
            if (std::filesystem::is_directory(it->symlink_status(ec))) roots.push_back(it->path());
        }
    }
    std::ranges::sort(roots);
    for (const auto &root : roots) {
        if (next.size() >= 16) break;
        auto id = pathToUtf8(root.filename());
        if (!isPluginProtocolName(id) || id.size() > 45) continue;
        const auto settings = readObject(root / "literouter.json");
        if (!settings.is_object()) continue;
        const auto opt = settings.find("options");
        auto p = std::make_shared<JsPlugin>(id, opt != settings.end() && opt->is_object() ? *opt : json::object());
        if (auto ui = pluginUi(settings, id)) p->ui = std::move(*ui);
        else p->error = ui.error();
        if (auto oauth = pluginOAuth(settings, id)) p->oauth = std::move(*oauth);
        else p->error = oauth.error();
        if (p->error.empty() && p->ui.contains("actions") && !p->oauth) p->error = "Plugin actions require OAuth";
        p->enabled = settings.contains("enabled") && settings["enabled"] == true;
        p->declares_provider = (settings.contains("provider") && settings["provider"] == true) || settings.contains("providers");
        p->codex_login = id == kCodexPlugin && settings.contains("login") && settings["login"] == "codex";
        if (p->enabled && p->error.empty()) {
            auto entry = settings.find("entry");
            if (entry == settings.end() || !entry->is_string()) p->error = "Invalid plugin entry point";
            else if (auto result = p->load(root, root / pathFromUtf8(entry->get_ref<const std::string &>())); !result) {
                p->error = result.error();
            }
            if (p->provider) {
                const auto models = settings.find("models_path");
                if (models != settings.end() && models->is_string() && isPluginPath(models->get_ref<const std::string &>())) {
                    p->models_path = models->get<std::string>();
                }
                p->declares_provider = true;
                if (auto presets = providerPresets(settings, id, p->streaming)) {
                    p->presets = std::move(*presets);
                } else {
                    p->error = presets.error();
                }
            } else if ((p->declares_provider || p->oauth) && p->error.empty()) {
                p->error = "Provider plugin must export encode and decode";
            }
        }
        next.push_back(std::move(p));
    }
    {
        std::scoped_lock hold{mutex_};
        next.swap(plugins_);
    }
}

std::vector<std::shared_ptr<const JsPlugin>> JsPlugins::snapshot() const {
    std::scoped_lock hold{mutex_};
    return plugins_;
}

std::shared_ptr<const JsPlugin> JsPlugins::provider(std::string_view protocol) const {
    if (!protocol.starts_with(kJsProtocolPrefix)) return {};
    for (auto &p : snapshot()) if (p->provider && p->error.empty() && p->id == protocol.substr(kJsProtocolPrefix.size())) return p;
    return {};
}

bool JsPlugins::supportsCodexLogin() const {
    return std::ranges::any_of(snapshot(), [](const auto &plugin) {
        return plugin->enabled && plugin->provider && plugin->error.empty() && plugin->codex_login;
    });
}

std::map<std::string, PluginOAuth, std::less<>> JsPlugins::activeOAuth() const {
    std::map<std::string, PluginOAuth, std::less<>> result;
    for (const auto &p : snapshot()) {
        if (p->enabled && p->provider && p->error.empty() && p->oauth) result.emplace(p->id, *p->oauth);
    }
    return result;
}

json JsPlugins::describe(PluginLogins *logins) const {
    auto out = json::array();
    for (const auto &p : snapshot()) {
        out.push_back({{"id", p->id}, {"enabled", p->enabled}, {"provider", p->declares_provider},
                       {"error", p->error}, {"failures", p->failures()}, {"options", p->options},
                       {"strategies", p->strategies()}, {"providers", p->presets}});
        // Provenance lives in .literouter-meta.json, written by the marketplace.
        // A locally installed plugin has none, and says so with empty strings
        // rather than pretending to be official.
        auto meta = readPluginMeta(directory_.empty() ? std::filesystem::path{} : directory_ / pathFromUtf8(p->id));
        meta["enabled"] = p->enabled;
        out.back()["version"] = meta.value("version", "");
        out.back()["source"] = meta.value("source", "");
        out.back()["official"] = meta.value("official", false);
        out.back()["auto_update"] = meta.value("auto_update", "");
        out.back()["auto_update_effective"] = pluginAutoUpdateEffective(meta);
        out.back()["pinned"] = meta.value("pinned", false);
        out.back()["latest_version"] = meta.value("latest_version", "");
        out.back()["update_available"] = meta.value("update_available", false);
        if (p->enabled && p->provider && p->error.empty() && p->codex_login) out.back()["login"] = "codex";
        if (p->enabled && p->provider && p->error.empty() && p->oauth) {
            out.back()["login"] = "oauth2_pkce";
            out.back()["login_endpoints"] = {{"authorize", p->oauth->authorize_url}, {"token", p->oauth->token_url},
                                             {"upstream", p->oauth->base_url}};
        }
        if (logins && out.back().contains("login")) out.back()["login_status"] = logins->status(p->codex_login ? "" : p->id);
        if (!p->ui.is_null()) out.back()["ui"] = p->ui;
    }
    return {{"supported", true}, {"plugins", std::move(out)}};
}

std::expected<void, std::string> JsPlugins::edit(std::string_view id, const json &change) {
    std::scoped_lock hold{reload_mutex_};
    if (!isPluginProtocolName(id) || !std::ranges::any_of(snapshot(), [&](const auto &p) { return p->id == id; })) {
        return std::unexpected("Unknown plugin");
    }
    const auto path = directory_ / pathFromUtf8(id) / "literouter.json";
    auto doc = readObject(path);
    if (!doc.is_object()) return std::unexpected("Cannot read plugin settings");
    // auto_update is provenance, not plugin settings: it lives in the meta file
    // beside the manifest so reinstalling never resets the operator's choice.
    std::optional<std::string> auto_update;
    for (auto it = change.begin(); it != change.end(); ++it) {
        if ((it.key() == "enabled" && it->is_boolean()) || (it.key() == "options" && it->is_object())) doc[it.key()] = *it;
        else if (it.key() == "auto_update" && it->is_string() &&
                 (it->get_ref<const std::string &>().empty() || *it == "on" || *it == "off")) {
            auto_update = it->get<std::string>();
        } else if (it.key() != "id") return std::unexpected("Invalid plugin settings");
    }
    if (auto_update) {
        const auto dir = directory_ / pathFromUtf8(id);
        auto meta = readPluginMeta(dir);
        meta["auto_update"] = *auto_update;
        meta["enabled"] = change.value("enabled", doc.value("enabled", false));
        if (!writePluginMeta(dir, meta)) {
            return std::unexpected("Cannot save plugin settings");
        }
    }
    if (const auto options = change.find("options"); options != change.end()) {
        const auto ui = pluginUi(doc, id);
        if (!ui) return std::unexpected(ui.error());
        if (!validPluginOptions(*ui, *options)) return std::unexpected("Plugin options do not match the declared fields");
    }
    const auto text = dumpJson(doc, 2);
    if (text.size() > kMaxSource) return std::unexpected("Plugin settings are too large");
    auto temp = path;
    temp += ".tmp-" + hexId(6);
    std::ofstream file(temp, std::ios::binary);
    file << text << '\n';
    file.close();
    std::error_code ec;
    if (file) std::filesystem::rename(temp, path, ec);
    if (!file || ec) {
        std::filesystem::remove(temp, ec);
        return std::unexpected("Cannot save plugin settings");
    }
    reloadLocked();
    return {};
}

std::expected<bool, std::string> JsPlugins::remove(std::string_view id) {
    std::scoped_lock lock{reload_mutex_};
    if (directory_.empty() || !isPluginProtocolName(id) || id.size() > 45 ||
        !std::ranges::any_of(snapshot(), [&](const auto &p) { return p->id == id; })) {
        return std::unexpected("Unknown plugin");
    }
    namespace fs = std::filesystem;
    std::error_code ec;
    const auto root = fs::canonical(directory_, ec);
    if (ec) return std::unexpected("Cannot remove plugin directory");
    const auto source = root / pathFromUtf8(id);
    if (!fs::is_directory(fs::symlink_status(source, ec)) || ec || fs::canonical(source, ec) != source || ec) {
        return std::unexpected("Cannot remove plugin directory");
    }
    // Detach before deleting so a reload never observes a half-deleted plugin.
    const auto detached = root / (".remove-" + hexId(8));
    if (!fs::create_directory(detached, ec)) return std::unexpected("Cannot remove plugin directory");
    fs::rename(source, detached / "plugin", ec);
    if (ec) {
        fs::remove(detached, ec);
        return std::unexpected("Cannot remove plugin directory");
    }
    {
        std::scoped_lock publish{mutex_};
        std::erase_if(plugins_, [&](const auto &plugin) { return plugin->id == id; });
    }
    fs::remove_all(detached, ec);
    return !ec;
}

JsRequest::JsRequest(std::vector<std::shared_ptr<const JsPlugin>> plugins) {
    for (auto &p : plugins) if (p->enabled && p->error.empty()) sessions_.push_back({std::move(p), json::object()});
}

bool isPluginPath(std::string_view path) {
    return !path.empty() && path.size() <= 4096 && path.front() == '/' &&
           !path.starts_with("//") && std::ranges::all_of(path, [](unsigned char c) {
               return c > 0x20 && c < 0x7f && c != '#' && c != '\\';
           });
}

JsProviderStream::JsProviderStream(std::shared_ptr<const JsPlugin> plugin, json context)
    : plugin_(std::move(plugin)), context_(std::move(context)) {}

std::expected<void, std::string> JsProviderStream::dispatch(std::string &out, bool eof) {
    if (!eof && !data_seen_) {
        event_.clear();
        return {};
    }
    context_["event"] = std::exchange(event_, {});
    context_["data"] = std::exchange(data_, {});
    context_["eof"] = eof;
    data_seen_ = false;
    json hook_state = json::object();
    auto response = plugin_->call("stream", context_, json::object(), hook_state);
    if (!response) return std::unexpected("JavaScript stream conversion failed; return null to emit nothing");
    if (response->is_null()) return {};
    if (!response->is_object()) return std::unexpected("stream hook must return an object or null");
    if (auto state = response->find("state"); state != response->end()) {
        context_["state"] = std::move(*state);
    }
    if (const auto chunk = response->find("chunk"); chunk != response->end() && !chunk->is_null()) {
        if (!chunk->is_object()) return std::unexpected("stream hook chunk must be an object");
        const std::string data = dumpJson(*chunk);
        if (data.size() > kMaxStreamEvent || out.size() + data.size() > 4 * kMaxStreamEvent) {
            return std::unexpected("stream hook output exceeds limits");
        }
        out += "data: " + data + "\n\n";
    }
    return {};
}

std::expected<std::string, std::string> JsProviderStream::feed(std::string_view chunk) {
    std::string out;
    for (const char c : chunk) {
        if (std::exchange(after_cr_, c == '\r') && c == '\n') continue;
        if (c != '\r' && c != '\n') {
            if (line_.size() >= kMaxStreamEvent) return std::unexpected("plugin SSE line exceeds limits");
            line_.push_back(c);
            continue;
        }
        if (line_.empty()) {
            if (auto processed = dispatch(out, false); !processed) return std::unexpected(processed.error());
            continue;
        }
        const auto colon = line_.find(':');
        const auto field = std::string_view{line_}.substr(0, colon);
        auto value = colon == std::string::npos ? std::string_view{} : std::string_view{line_}.substr(colon + 1);
        if (value.starts_with(' ')) value.remove_prefix(1);
        if (field == "event") event_ = value;
        if (field == "data") {
            if (data_.size() + value.size() + 1 > kMaxStreamEvent) return std::unexpected("plugin SSE event exceeds limits");
            if (data_seen_) data_.push_back('\n');
            data_.append(value);
            data_seen_ = true;
        }
        line_.clear();
    }
    return out;
}

std::expected<std::string, std::string> JsProviderStream::finish() {
    if (!line_.empty() || data_seen_) return std::unexpected("upstream ended with an incomplete plugin SSE event");
    std::string out;
    if (auto processed = dispatch(out, true); !processed) return std::unexpected(processed.error());
    out += "data: [DONE]\n\n";
    return out;
}

bool JsRequest::has(std::string_view hook) const {
    return std::ranges::any_of(sessions_, [&](const auto &session) { return session.plugin->has(hook); });
}

bool JsRequest::active() const { return !sessions_.empty(); }

std::shared_ptr<const JsPlugin> JsRequest::provider(std::string_view protocol) const {
    if (!protocol.starts_with(kJsProtocolPrefix)) return {};
    for (const auto &s : sessions_) if (s.plugin->provider && s.plugin->id == protocol.substr(kJsProtocolPrefix.size())) return s.plugin;
    return {};
}

std::optional<json> JsRequest::order(std::string_view name, const json &seats, const json &context) {
    const auto slash = name.find('/');
    if (slash == std::string_view::npos) return {};
    const auto id = name.substr(0, slash);
    const auto hook = "strategy:" + std::string{name.substr(slash + 1)};
    for (auto &session : sessions_) {
        if (session.plugin->id == id) return session.plugin->call(hook, seats, context, session.state);
    }
    return {};
}

void JsRequest::usage(const json &row) {
    for (const auto &session : sessions_) {
        json state = json::object();
        session.plugin->call("onUsage", row, json::object(), state);
    }
}

json JsRequest::rewrite(std::string_view hook, json value, const json &context, json *rejection) {
    for (auto &s : sessions_) {
        if (hook == "onEvent" && !s.plugin->wantsEvent(context.value("event", ""))) continue;
        auto result = s.plugin->call(hook, value, context, s.state, rejection);
        if (rejection && rejection->is_object()) break;
        if (!result) continue;
        if (hook == "onEvent" && result->is_null()) return nullptr;
        if (result->is_object()) value = std::move(*result);
    }
    return value;
}

std::string JsRequest::events(std::string_view chunk, const json &context) {
    if (!has("onEvent") || passthrough_) return std::string{chunk};
    carry_.append(chunk);
    if (carry_.size() > kMaxBody) { passthrough_ = true; return flushEvents(); }
    std::string out;
    std::size_t pos = 0;
    while (pos < carry_.size()) {
        auto end = carry_.find("\n\n", pos);
        const auto crlf = carry_.find("\r\n\r\n", pos);
        const bool cr = crlf < end;
        if (cr) end = crlf;
        if (end == std::string::npos) break;
        const auto next = end + (cr ? 4 : 2);
        std::string_view block{carry_.data() + pos, end - pos};
        std::string data, other, event;
        while (!block.empty()) {
            const auto nl = block.find('\n');
            auto line = block.substr(0, nl);
            block.remove_prefix(nl == std::string_view::npos ? block.size() : nl + 1);
            if (line.ends_with('\r')) line.remove_suffix(1);
            if (line.starts_with("data:")) {
                if (!data.empty()) data += '\n';
                data += line.substr(5);
            } else {
                if (line.starts_with("event:")) event = trim(line.substr(6));
                other.append(line);
                other += '\n';
            }
        }
        const auto value = json::parse(data, nullptr, false);
        if (value.is_object()) {
            auto meta = context;
            meta["event"] = event;
            auto edited = rewrite("onEvent", value, meta);
            if (edited != value && !edited.is_null()) out += other + "data: " + dumpJson(edited) + "\n\n";
            else if (edited == value) out.append(carry_, pos, next - pos);
        } else out.append(carry_, pos, next - pos);
        pos = next;
    }
    carry_.erase(0, pos);
    return out;
}

std::string JsRequest::flushEvents() { return std::exchange(carry_, {}); }

} // namespace literouter::detail
