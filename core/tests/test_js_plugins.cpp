#include "../src/lr_http.h"
#include "lr_test_check.h"

import literouter.core;
import nlohmann.json;

using namespace literouter;
using json = nlohmann::json;

int main() {
    lr_test::ProxyEnvironment environment;
    const lr_test::EnvGuard state{"LITEROUTER_STATE_DIR"};
    struct Temp {
        std::filesystem::path dir = std::filesystem::temp_directory_path() / ("lr-js-" + hexId(8));
        ~Temp() { std::error_code ec; std::filesystem::remove_all(dir, ec); }
    } temp;
    state.assign(pathToUtf8(temp.dir));
    const auto plugin = temp.dir / "plugins" / "fixture";
    std::filesystem::create_directories(plugin);
    std::ofstream(plugin / "helper.mjs") << "export const label = 'loaded';";
    std::ofstream(plugin / "index.mjs") << R"js(
import { label } from './helper.mjs';
export function onRequest(body, ctx) {
  if (body.model === 'deny') ctx.reject(403, 'refused');
  if (body.model === 'loop') while (true) {}
  if (body.model !== ctx.options.alias) return;
  ctx.state.asked = body.model;
  return {...body, model: 'served', marker: label};
}
export function onProvider(body, ctx) {
  if (ctx.provider.id === 'first') return {...body, per_attempt: true};
}
export function onResponse(body, ctx) {
  if (ctx.state.asked) return {...body, model: ctx.state.asked};
}
export function onEvent(ev, ctx) {
  if (ctx.state.asked) return {...ev, model: ctx.state.asked};
}
export function onUsage(row) {
  if (row.body !== undefined || row.status === 403) throw new Error('private');
}
export const strategies = { reverse: { order: (_pool, seats) => seats.map(x => x.index).reverse() } };
export function models() { return ['script-model']; }
export function encode(ctx) { return {path: '/vendor', body: {target: ctx.upstream_model, stream: ctx.stream}}; }
export function decode(ctx) { return {model: ctx.model, custom: ctx.body.answer}; }
export function stream(ctx) {
  if (ctx.eof) return null;
  if (ctx.data === 'broken') throw new Error('conversion failed');
  return {chunk: {model: ctx.model, delta: ctx.data}};
}
)js";

    std::atomic<int> calls{0};
    httplib::Server upstream;
    upstream.Post("/chat/completions", [&](const auto &req, auto &res) {
        ++calls;
        auto body = json::parse(req.body);
        if (body.value("per_attempt", false)) { res.status = 503; return; }
        if (body.value("stream", false)) {
            res.set_content("data: {\"model\":\"served\"}\n\ndata: [DONE]\n\n", "text/event-stream");
        } else {
            res.set_content(body.dump(), "application/json");
        }
    });
    upstream.Post("/vendor", [&](const auto &req, auto &res) {
        ++calls;
        const auto body = json::parse(req.body);
        const auto target = body.value("target", "");
        if (req.get_header_value("Authorization") != "Bearer upstream-test" || (target != "remote" && target != "broken")) {
            res.status = 400;
            return;
        }
        if (body.value("stream", false)) {
            res.set_content(target == "broken" ? "data: broken\n\n" : "event: token\r\ndata: token\r\n\r\n", "text/event-stream");
        }
        else res.set_content(R"({"answer":42})", "application/json");
    });
    const int port = upstream.bind_to_any_port("127.0.0.1");
    LR_CHECK_MSG(port > 0, "upstream could not bind");
    if (port <= 0) return LR_SUMMARY("test_js_plugins");
    std::thread thread([&] { upstream.listen_after_bind(); });
    upstream.wait_until_ready();

    const auto base = std::format("http://127.0.0.1:{}", port);
    const auto settings_path = plugin / "literouter.json";
    std::ofstream(settings_path) << json{
        {"enabled", true}, {"entry", "index.mjs"}, {"options", {{"alias", "fast"}}},
        {"providers", json::array({
            {{"id", "script"}, {"name", "Script relay"}, {"base_url", base}, {"models", {"remote", "remote"}}},
            {{"id", "buffered"}, {"base_url", base}, {"supports_stream", false}},
        })},
    }.dump();
    AppConfig cfg;
    cfg.server.port = 0;
    cfg.server.persist_telemetry = false;
    cfg.server.api_key = "local-test";
    cfg.providers = {{.id = "first", .base_url = base}, {.id = "second", .base_url = base, .models = {"loop"}}};
    cfg.routes = {{.model = "served", .targets = {{.provider = "first"}, {.provider = "second"}}, .policy = "fixture/reverse"},
                  {.model = "retry", .targets = {{.provider = "first"}, {.provider = "second"}}}};
    ProxyServer proxy;
    proxy.setConfigPath(pathToUtf8(temp.dir / "config.json"));
    auto legacy = cfg;
    legacy.providers.front().protocol = "plugin:old";
    const auto invalid = proxy.start(legacy);
    LR_CHECK_MSG(!invalid && invalid.error().contains("plugin:js-<plugin-id>"),
                 invalid ? "old plugin protocol was accepted" : invalid.error());
    if (invalid) proxy.stop();
    const auto started = proxy.start(cfg);
    LR_CHECK_MSG(started.has_value(), started ? "" : started.error());
    if (started) {
        httplib::Client client{"127.0.0.1", proxy.boundPort()};
        const httplib::Headers key{{"Authorization", "Bearer local-test"}};
        const auto get = [&](std::string_view path) { return client.Get(std::string{path}, key); };
        const auto post = [&](std::string_view path, const json &body) {
            return client.Post(std::string{path}, key, body.dump(), "application/json");
        };
        const auto chat = [&](json body) { return post("/v1/chat/completions", body); };
        const auto desc = [](const auto &r) { return r ? r->body : "no HTTP reply"; };
        const auto listing = get("/__literouter/plugins");
        LR_CHECK_MSG(listing && listing->status == 200, desc(listing));
        const auto list = listing ? json::parse(listing->body, nullptr, false) : json{};
        LR_CHECK_MSG(list.is_object() && list.value("supported", false), "QuickJS is required on all CI platforms: " + list.dump());
        if (list.is_object() && list.value("supported", false)) {
            LR_GROUP("request hooks, strategy order, private state and SSE");
            LR_CHECK_MSG(list["plugins"].size() == 1 && list["plugins"][0].value("error", "-").empty(), list.dump());
            const auto denied = chat({{"model", "deny"}});
            LR_CHECK_MSG(denied && denied->status == 403 && calls == 0, desc(denied));
            const auto unauth = client.Post("/v1/chat/completions", R"({"model":"fast"})", "application/json");
            LR_CHECK_MSG(unauth && unauth->status == 401 && calls == 0, desc(unauth));
            const auto buffered = chat({{"model", "fast"}, {"$reject", {{"status", 401}, {"message", "not a hook"}}}});
            LR_CHECK_MSG(buffered && buffered->status == 200 && calls == 1 &&
                         buffered->body.contains("\"model\":\"fast\"") && buffered->body.contains("loaded"), desc(buffered));
            const auto streamed = chat({{"model", "fast"}, {"stream", true}});
            LR_CHECK_MSG(streamed && streamed->status == 200 && streamed->body.contains("\"model\":\"fast\"") && streamed->body.contains("[DONE]"), desc(streamed));
            const int before_retry = calls.load();
            const auto retried = chat({{"model", "retry"}});
            LR_CHECK_MSG(retried && retried->status == 200 && calls == before_retry + 2 &&
                         !retried->body.contains("per_attempt"), desc(retried));
            const auto timeout = chat({{"model", "loop"}});
            LR_CHECK_MSG(timeout && timeout->status == 200, desc(timeout));

            LR_GROUP("live options and enable state");
            const auto options = post("/__literouter/plugins", {{"id", "fixture"}, {"options", {{"alias", "new"}}}});
            LR_CHECK_MSG(options && options->status == 200, desc(options));
            const auto updated = chat({{"model", "new"}});
            LR_CHECK_MSG(updated && updated->status == 200 && updated->body.contains("\"model\":\"new\""), desc(updated));
            const auto disabled = post("/__literouter/plugins", {{"id", "fixture"}, {"enabled", false}});
            LR_CHECK_MSG(disabled && disabled->status == 200, desc(disabled));
            const auto disabled_config = get("/__literouter/config");
            LR_CHECK_MSG(disabled_config && json::parse(disabled_config->body, nullptr, false).value("plugin_providers", json{}) == json::array(), desc(disabled_config));
            const auto raw = chat({{"model", "new"}});
            LR_CHECK_MSG(raw && raw->status == 404, desc(raw));
            const auto enabled = post("/__literouter/plugins", {{"id", "fixture"}, {"enabled", true}});
            LR_CHECK_MSG(enabled && enabled->status == 200, desc(enabled));

            LR_GROUP("provider discovery and transport through the gateway");
            const auto catalog_response = get("/__literouter/config");
            const auto catalog = json::parse(desc(catalog_response), nullptr, false);
            const auto presets = catalog.is_object() ? catalog.value("plugin_providers", json::array()) : json::array();
            LR_CHECK_MSG(catalog.is_object() && catalog["config"]["providers"].size() == 2,
                         "enabling a plugin must not add relays: " + catalog.dump());
            LR_CHECK_MSG(presets.size() == 2 && presets[0].value("key", "") == "fixture/script" &&
                         presets[0].value("supports_stream", false) && !presets[1].value("supports_stream", true) &&
                         presets[0]["models"] == json::array({"remote"}) && !presets[0].contains("api_key"), presets.dump());
            const auto draft = presets.empty() ? json::object() : presets.front();
            auto selected = appConfigFromJson(json{{"providers", json::array({draft})}}.dump());
            LR_CHECK_MSG(selected && !selected->providers.empty() && selected->providers.front().protocol == "plugin:js-fixture", draft.dump());
            if (selected && !selected->providers.empty()) {
                auto &provider = selected->providers.front();
                provider.api_key = "upstream-test";
                cfg.providers.push_back(std::move(provider));
            }
            cfg.routes.push_back({.model = "custom", .targets = {{.provider = "script", .model = "remote"}}});
            cfg.routes.push_back({.model = "broken-stream", .targets = {{.provider = "script", .model = "broken"},
                                                                      {.provider = "second"}}});
            auto saved = client.Put("/__literouter/config", key, toJsonString(cfg), "application/json");
            LR_CHECK_MSG(saved && saved->status == 200, desc(saved));
            const auto found = post("/__literouter/probe", {{"provider", "script"}});
            LR_CHECK_MSG(found && found->status == 200 && found->body.contains("script-model"), desc(found));
            const auto result = chat({{"model", "custom"}});
            LR_CHECK_MSG(result && result->status == 200 && result->body.contains("\"custom\":42"), desc(result));
            const auto sse = chat({{"model", "custom"}, {"stream", true}});
            LR_CHECK_MSG(sse && sse->status == 200 && sse->body.contains("token") && sse->body.contains("[DONE]"), desc(sse));
            const int before_broken = calls.load();
            const auto broken = chat({{"model", "broken-stream"}, {"stream", true}});
            LR_CHECK_MSG(calls == before_broken + 1 && (!broken || !broken->body.contains("[DONE]")),
                         "a failed committed stream must not try another provider or emit DONE: " + desc(broken));
            const auto blocked = post("/__literouter/plugins", {{"id", "fixture"}, {"enabled", false}});
            LR_CHECK_MSG(blocked && blocked->status == 409, desc(blocked));

            LR_GROUP("invalid provider metadata is refused and never exposed");
            std::ofstream(settings_path) << json{
                {"enabled", true}, {"entry", "index.mjs"},
                {"providers", json::array({{{"id", "bad"}, {"base_url", base}, {"api_key", "not-public"}}})},
            }.dump();
            const auto rejected = post("/__literouter/plugins/reload", json::object());
            LR_CHECK_MSG(rejected && rejected->status == 200 && rejected->body.contains("Invalid plugin provider presets") &&
                         !rejected->body.contains("not-public"), desc(rejected));

            LR_GROUP("local upload is authorized, validated and installed disabled");
            const std::string install_path = "/__literouter/plugins/install";
            const json upload{{"folder", "upload-demo"}, {"files", json::array({
                {{"path", "literouter.json"}, {"source", R"({"entry":"index.mjs","enabled":true,"providers":[{"id":"demo","base_url":"http://127.0.0.1:9"}]})"}},
                {{"path", "index.mjs"}, {"source", "export {encode, decode} from './parts/hooks.mjs';"}},
                {{"path", "parts/hooks.mjs"}, {"source", "export function encode() { return {path:'/chat',body:{}} } export function decode() { return {} }"}},
            })}};
            const auto uploaded_dir = temp.dir / "plugins" / "upload-demo";
            const auto anonymous = client.Post(install_path, upload.dump(), "application/json");
            LR_CHECK_MSG(anonymous && anonymous->status == 401, desc(anonymous));
            auto foreign = key;
            foreign.emplace("Origin", "http://example.invalid");
            const auto cross = client.Post(install_path, foreign, upload.dump(), "application/json");
            LR_CHECK_MSG(cross && cross->status == 403 && !cross->has_header("Access-Control-Allow-Origin"), desc(cross));
            const auto plain = client.Post(install_path, key, upload.dump(), "text/plain");
            LR_CHECK_MSG(plain && plain->status == 415 && !std::filesystem::exists(uploaded_dir), desc(plain));
            auto invalid = upload;
            invalid["files"][2]["path"] = "../escape.mjs";
            const auto bad_path = post(install_path, invalid);
            LR_CHECK_MSG(bad_path && bad_path->status == 422 && !std::filesystem::exists(uploaded_dir), desc(bad_path));
            invalid["files"][2] = {{"path", "extra.js"}, {"source", std::string(512 * 1024 + 1, 'x')}};
            const auto big = post(install_path, invalid);
            LR_CHECK_MSG(big && big->status == 422 && !std::filesystem::exists(uploaded_dir), desc(big));
            const auto installed = post(install_path, upload);
            const auto installed_json = json::parse(desc(installed), nullptr, false);
            LR_CHECK_MSG(installed && installed->status == 201 && installed_json.is_object() &&
                         installed_json.value("installed", "") == "upload-demo" &&
                         std::ranges::any_of(installed_json["plugins"], [](const auto &p) {
                             return p.value("id", "") == "upload-demo" && !p.value("enabled", true) && p.value("provider", false);
                         }), desc(installed));
            std::ifstream input(uploaded_dir / "literouter.json");
            const auto manifest = json::parse(input, nullptr, false);
            LR_CHECK_MSG(manifest.is_object() && !manifest.value("enabled", true) &&
                         std::filesystem::is_regular_file(uploaded_dir / "parts/hooks.mjs"), manifest.dump());
            input.close();
            const auto duplicate = post(install_path, upload);
            LR_CHECK_MSG(duplicate && duplicate->status == 409, desc(duplicate));
            const auto activated = post("/__literouter/plugins", {{"id", "upload-demo"}, {"enabled", true}});
            LR_CHECK_MSG(activated && activated->status == 200 && activated->body.contains("upload-demo/demo"), desc(activated));
            const auto single = post(install_path, {{"files", json::array({
                {{"path", "single.middleware.js"}, {"source", "throw new Error('not run on install')"}},
            })}});
            LR_CHECK_MSG(single && single->status == 201 && single->body.contains("\"installed\":\"single\""), desc(single));
        }
    }
    proxy.stop();
    upstream.stop();
    thread.join();
    return LR_SUMMARY("test_js_plugins");
}
