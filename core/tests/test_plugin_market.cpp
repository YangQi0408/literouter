// The dynamic plugin marketplace, driven through the admin API: a loopback
// mock dist branch serves the index and files, and every assertion is made on
// what the gateway actually installed on disk.
//
// Everything goes through ProxyServer rather than calling detail:: directly:
// a `detail::` name defined inside the module carries an implementation
// partition suffix, so a test-side declaration would not resolve at link time.

#include <openssl/sha.h>

#include "../src/lr_http.h"
#include "lr_test_check.h"

import gale.core;
import nlohmann.json;

using namespace gale;
using json = nlohmann::json;

namespace {

// The digest the mock index advertises. Same OpenSSL call the installer makes,
// so a fixture can only match when the bytes match.
std::string digestOf(std::string_view text) {
    std::array<unsigned char, SHA256_DIGEST_LENGTH> digest{};
    if (!SHA256(reinterpret_cast<const unsigned char *>(text.data()), text.size(), digest.data())) return {};
    constexpr std::string_view hex = "0123456789abcdef";
    std::string out;
    for (const auto byte : digest) {
        out += hex[byte >> 4];
        out += hex[byte & 0xf];
    }
    return out;
}

struct Temp {
    std::filesystem::path dir =
        std::filesystem::temp_directory_path() / ("lr-market-" + hexId(8));
    ~Temp() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

} // namespace

int main() {
    lr_test::ProxyEnvironment environment;
    const lr_test::EnvGuard state{"GALE_STATE_DIR"};
    const lr_test::EnvGuard config_env{"GALE_CONFIG"};
    const lr_test::EnvGuard index_url{"GALE_PLUGIN_INDEX_URL"};
    const lr_test::EnvGuard tagged_url{"GALE_PLUGIN_TAGGED_URL"};
    const lr_test::EnvGuard dist_base{"GALE_PLUGIN_DIST_BASE"};
    const lr_test::EnvGuard no_auto{"GALE_NO_PLUGIN_AUTO_UPDATE"};
    Temp temp;
    state.assign(pathToUtf8(temp.dir));
    config_env.assign(pathToUtf8(temp.dir / "config.json"));
    no_auto.assign("1");

    const std::string manifest_v1 = R"({"entry":"index.mjs","enabled":false})";
    const std::string source_v1 = "export function onRequest(body) { return body }";
    const std::string source_v2 = "export function onRequest(body) { return {...body, v: 2} }";

    int port = 0;
    httplib::Server market;
    std::string index_body;
    std::map<std::string, std::string, std::less<>> files;
    market.Get("/dist/index.json", [&](const auto &, auto &res) { res.set_content(index_body, "application/json"); });
    market.Get("/dist/tagged.json", [&](const auto &, auto &res) {
        res.set_content(R"({"version":1,"plugins":[]})", "application/json");
    });
    market.Get(R"(/dist/files/([A-Za-z0-9._-]+)/([A-Za-z0-9._-]+))", [&](const auto &req, auto &res) {
        const auto it = files.find(req.path);
        if (it == files.end()) {
            res.status = 404;
            return;
        }
        res.set_content(it->second, "text/plain");
    });
    port = market.bind_to_any_port("127.0.0.1");
    LR_CHECK_MSG(port > 0, "the mock marketplace bound a loopback port");
    if (port <= 0) return LR_SUMMARY("plugin market");
    std::thread server{[&] { market.listen_after_bind(); }};
    market.wait_until_ready();
    struct Stop {
        httplib::Server &server;
        std::thread &thread;
        ~Stop() {
            server.stop();
            if (thread.joinable()) thread.join();
        }
    } stop{market, server};

    const std::string base = std::format("http://127.0.0.1:{}", port);
    index_url.assign(base + "/dist/index.json");
    tagged_url.assign(base + "/dist/tagged.json");
    dist_base.assign(base + "/dist/");

    const auto entryFor = [&](std::string_view id, std::string_view version,
                              std::string_view source_text, std::string_view dist_path = {}) {
        const auto path = dist_path.empty()
                              ? std::format("files/{}/index.mjs", id)
                              : std::string{dist_path};
        return json{{"id", id}, {"name", id}, {"kind", "middleware"}, {"version", version},
                    {"source", "gale"}, {"official", true},
                    {"url", "https://example.test/" + std::string{id}},
                    {"summary", {{"en", "summary"}, {"zh", "摘要"}}},
                    {"files", json::array({json{{"path", "index.mjs"},
                                                {"dist_path", path},
                                                {"sha256", digestOf(source_text)}}})}};
    };
    const auto publish = [&](std::string_view id, std::string_view version,
                             std::string_view body) {
        files[std::format("/dist/files/{}/index.mjs", id)] = std::string{body};
        index_body = json{{"version", 1},
                          {"packages", {{std::string{id}, entryFor(id, version, body)}}}}
                         .dump();
    };
    publish("fixture-plugin", "1.0.0", source_v1);

    AppConfig cfg;
    cfg.server.port = 0;
    cfg.server.persist_telemetry = false;
    cfg.server.api_key = "local-test";
    ProxyServer proxy;
    proxy.setConfigPath(pathToUtf8(temp.dir / "config.json"));
    const auto started = proxy.start(cfg);
    LR_CHECK_MSG(started.has_value(), started ? "" : started.error());
    if (!started) return LR_SUMMARY("plugin market");

    httplib::Client client{"127.0.0.1", proxy.boundPort()};
    client.set_read_timeout(30);
    const httplib::Headers key{{"Authorization", "Bearer local-test"}};
    const auto get = [&](std::string_view path) { return client.Get(std::string{path}, key); };
    const auto post = [&](std::string_view path, const json &body) {
        return client.Post(std::string{path}, key, body.dump(), "application/json");
    };
    const auto desc = [](const auto &r) { return r ? r->body : std::string{"no HTTP reply"}; };
    const auto plugin_dir = temp.dir / "plugins" / "fixture-plugin";
    const auto meta = [&](std::string_view id) {
        const json doc = json::parse(
            [&] {
                std::ifstream in(temp.dir / "plugins" / std::string{id} / ".gale-meta.json",
                                 std::ios::binary);
                return std::string((std::istreambuf_iterator<char>(in)),
                                   std::istreambuf_iterator<char>());
            }(),
            nullptr, false);
        return doc.is_object() ? doc : json::object();
    };

    // ── 1. dynamic catalog ──────────────────────────────────────────────────
    LR_GROUP("the live index is read, normalized and merged with the pinned entries");
    {
        const auto reply = get("/__gale/plugins/market?refresh=1");
        const auto catalog = json::parse(desc(reply), nullptr, false);
        LR_CHECK_MSG(reply && reply->status == 200 && catalog.is_object(), desc(reply));
        LR_CHECK_EQ(catalog.value("offline", true), false);
        bool found = false, curated = false;
        for (const auto &entry : catalog["entries"]) {
            if (entry.value("id", "") == "fixture-plugin") {
                found = true;
                LR_CHECK_EQ(entry.value("version", ""), std::string{"1.0.0"});
                LR_CHECK_EQ(entry.value("official", false), true);
                LR_CHECK_EQ(entry.value("summary", json::object()).value("zh", ""), std::string{"摘要"});
                LR_CHECK_EQ(entry["files"][0].value("url", ""),
                            std::format("{}files/fixture-plugin/index.mjs", base + "/dist/"));
            }
            if (entry.value("id", "") == "model-map") curated = true;
        }
        LR_CHECK_MSG(found, "the dynamic entry is in the catalog");
        LR_CHECK_MSG(curated, "the pinned Magpie entries remain");
    }

    // ── 2. install from the live index ──────────────────────────────────────
    LR_GROUP("market install verifies the digest and records provenance");
    {
        const auto reply = post("/__gale/plugins/market/install", {{"id", "fixture-plugin"}});
        LR_CHECK_MSG(reply && reply->status == 201, desc(reply));
        const auto stored = meta("fixture-plugin");
        LR_CHECK_EQ(stored.value("source", ""), std::string{"gale"});
        LR_CHECK_EQ(stored.value("official", false), true);
        LR_CHECK_EQ(stored.value("version", ""), std::string{"1.0.0"});
        LR_CHECK_EQ(stored.value("auto_update", "unset"), std::string{""});
        LR_CHECK_EQ(stored.value("pinned", true), false);
        LR_CHECK_MSG(std::filesystem::exists(plugin_dir / "index.mjs"), "the file was written");
        const auto listed = json::parse(desc(get("/__gale/plugins")), nullptr, false);
        bool described = false;
        for (const auto &plugin : listed["plugins"]) {
            if (plugin.value("id", "") != "fixture-plugin") continue;
            described = true;
            LR_CHECK_EQ(plugin.value("version", ""), std::string{"1.0.0"});
            // A freshly installed plugin is disabled, and a disabled plugin is
            // never updated automatically even when it is official.
            LR_CHECK_EQ(plugin.value("auto_update_effective", true), false);
            LR_CHECK_EQ(plugin.value("update_available", false), false);
        }
        LR_CHECK_MSG(described, "the installed plugin is described with provenance");
    }

    // ── 3. tampered bytes ──────────────────────────────────────────────────
    LR_GROUP("a digest mismatch is refused and leaves nothing installed");
    {
        files["/dist/files/tampered/index.mjs"] = source_v1;
        index_body = json{{"version", 1},
                          {"packages", {{"tampered",
                                         json{{"id", "tampered"}, {"kind", "middleware"},
                                              {"version", "1.0.0"}, {"source", "gale"},
                                              {"files", json::array({json{{"path", "index.mjs"},
                                                                          {"dist_path", "files/tampered/index.mjs"},
                                                                          {"sha256", std::string(64, 'a')}}})}}}}}}
                         .dump();
        (void)get("/__gale/plugins/market?refresh=1");
        const auto reply = post("/__gale/plugins/market/install", {{"id", "tampered"}});
        LR_CHECK_MSG(reply && reply->status == 502, desc(reply));
        LR_CHECK_MSG(desc(reply).find("integrity") != std::string::npos, desc(reply));
        LR_CHECK_MSG(!std::filesystem::exists(temp.dir / "plugins" / "tampered"),
                     "nothing is left behind on disk");
    }

    // ── 4. traversal ───────────────────────────────────────────────────────
    LR_GROUP("an entry whose dist_path escapes files/<id>/ is dropped");
    {
        files["/dist/files/escape/index.mjs"] = source_v1;
        index_body = json{{"version", 1},
                          {"packages", {{"escape",
                                         entryFor("escape", "1.0.0", source_v1,
                                                  "files/../escape/index.mjs")}}}}
                         .dump();
        const auto catalog = json::parse(
            desc(get("/__gale/plugins/market?refresh=1")), nullptr, false);
        bool listed = false;
        for (const auto &entry : catalog["entries"]) {
            if (entry.value("id", "") == "escape") listed = true;
        }
        LR_CHECK_MSG(!listed, "a traversing dist_path drops the entry");
        const auto reply = post("/__gale/plugins/market/install", {{"id", "escape"}});
        LR_CHECK_MSG(reply && reply->status != 201, desc(reply));
        LR_CHECK_MSG(!std::filesystem::exists(temp.dir / "plugins" / "escape"),
                     "a traversing entry is not installed");
    }

    // ── 5. offline fallback ────────────────────────────────────────────────
    LR_GROUP("an unreachable index falls back to the built-in catalog");
    {
        index_url.assign("http://127.0.0.1:1/dist/index.json");
        tagged_url.assign("http://127.0.0.1:1/dist/tagged.json");
        const auto catalog = json::parse(
            desc(get("/__gale/plugins/market?refresh=1")), nullptr, false);
        LR_CHECK_EQ(catalog.value("offline", false), true);
        bool curated = false;
        for (const auto &entry : catalog["entries"]) {
            if (entry.value("id", "") == "model-map") curated = true;
        }
        LR_CHECK_MSG(curated, "the pinned Magpie entries survive offline");

        // A built-in install has to leave the same .gale-meta.json the live path
        // writes, or the console cannot show its provenance and the update
        // policy falls back to defaults.
        const auto builtin = post("/__gale/plugins/market/install", {{"id", "example-provider"}});
        LR_CHECK_MSG(builtin && builtin->status == 201, desc(builtin));
        if (builtin && builtin->status == 201) {
            const auto stored = meta("example-provider");
            LR_CHECK_MSG(stored.is_object() && !stored.empty(), "a built-in install writes meta");
            LR_CHECK_EQ(stored.value("official", false), true);
            LR_CHECK_MSG(!stored.value("version", "").empty(), "meta records a version");
            LR_CHECK_EQ(stored.value("pinned", true), false);
        }
        index_url.assign(base + "/dist/index.json");
        tagged_url.assign(base + "/dist/tagged.json");
    }

    // ── 6. auto-update policy through the API ──────────────────────────────
    LR_GROUP("auto-update defaults to on for an official plugin and can be switched off");
    {
        const auto off = post("/__gale/plugins",
                              {{"id", "fixture-plugin"}, {"auto_update", "off"}});
        LR_CHECK_MSG(off && off->status == 200, desc(off));
        LR_CHECK_EQ(meta("fixture-plugin").value("auto_update", ""), std::string{"off"});
        auto listed = json::parse(desc(get("/__gale/plugins")), nullptr, false);
        for (const auto &plugin : listed["plugins"]) {
            if (plugin.value("id", "") != "fixture-plugin") continue;
            LR_CHECK_EQ(plugin.value("auto_update_effective", true), false);
        }
        const auto bad = post("/__gale/plugins",
                              {{"id", "fixture-plugin"}, {"auto_update", "maybe"}});
        LR_CHECK_MSG(bad && bad->status == 422, desc(bad));
        const auto on = post("/__gale/plugins",
                             {{"id", "fixture-plugin"}, {"auto_update", "on"}, {"enabled", true}});
        LR_CHECK_MSG(on && on->status == 200, desc(on));
        LR_CHECK_EQ(meta("fixture-plugin").value("auto_update", ""), std::string{"on"});
        listed = json::parse(desc(get("/__gale/plugins")), nullptr, false);
        for (const auto &plugin : listed["plugins"]) {
            if (plugin.value("id", "") != "fixture-plugin") continue;
            LR_CHECK_EQ(plugin.value("auto_update_effective", false), true);
        }
    }

    // ── 7. check-updates and in-place update ───────────────────────────────
    LR_GROUP("updatePlugin swaps files and keeps options, enabled and auto_update");
    {
        // Keep an option and disable the plugin; both must survive the update.
        auto manifest = json::parse(
            [&] {
                std::ifstream in(plugin_dir / "gale.json", std::ios::binary);
                return std::string((std::istreambuf_iterator<char>(in)),
                                   std::istreambuf_iterator<char>());
            }(),
            nullptr, false);
        manifest["options"] = json{{"keep", "me"}};
        {
            std::ofstream out(plugin_dir / "gale.json", std::ios::binary);
            out << manifest.dump(2);
        }
        const auto reload = post("/__gale/plugins/reload", json::object());
        LR_CHECK_MSG(reload && reload->status == 200, desc(reload));

        publish("fixture-plugin", "2.0.0", source_v2);
        (void)get("/__gale/plugins/market?refresh=1");
        const auto check = json::parse(
            desc(post("/__gale/plugins/check-updates", {{"apply_auto", false}})),
            nullptr, false);
        bool flagged = false;
        for (const auto &row : check["checked"]) {
            if (row.value("id", "") != "fixture-plugin") continue;
            flagged = row.value("update_available", false);
            LR_CHECK_EQ(row.value("latest_version", ""), std::string{"2.0.0"});
        }
        LR_CHECK_MSG(flagged, "a newer catalog version is reported");

        const auto updated = post("/__gale/plugins/update", {{"id", "fixture-plugin"}});
        LR_CHECK_MSG(updated && updated->status == 200, desc(updated));
        const auto stored = meta("fixture-plugin");
        LR_CHECK_EQ(stored.value("version", ""), std::string{"2.0.0"});
        LR_CHECK_EQ(stored.value("auto_update", ""), std::string{"on"});
        LR_CHECK_EQ(stored.value("update_available", true), false);
        {
            std::ifstream in(plugin_dir / "index.mjs", std::ios::binary);
            const std::string installed((std::istreambuf_iterator<char>(in)),
                                        std::istreambuf_iterator<char>());
            LR_CHECK_EQ(installed, source_v2);
        }
        bool described = false;
        for (const auto &plugin : json::parse(desc(get("/__gale/plugins")), nullptr, false)["plugins"]) {
            if (plugin.value("id", "") != "fixture-plugin") continue;
            described = true;
            LR_CHECK_EQ(plugin.value("version", ""), std::string{"2.0.0"});
            LR_CHECK_EQ(plugin.value("auto_update", ""), std::string{"on"});
            LR_CHECK_EQ(plugin["options"].value("keep", ""), std::string{"me"});
        }
        LR_CHECK_MSG(described, "the plugin is still listed after the update");
    }

    // ── 8. apply_auto_updates honours the policy ───────────────────────────
    LR_GROUP("check-updates only applies what the policy allows");
    {
        publish("fixture-plugin", "3.0.0", source_v1);
        (void)get("/__gale/plugins/market?refresh=1");
        const auto applied = json::parse(
            desc(post("/__gale/plugins/check-updates", {{"apply_auto", true}})),
            nullptr, false);
        bool updated = false;
        for (const auto &id : applied["updated"]) {
            if (id == "fixture-plugin") updated = true;
        }
        LR_CHECK_MSG(updated, "an explicit on is applied");
        LR_CHECK_EQ(meta("fixture-plugin").value("version", ""), std::string{"3.0.0"});

        // Switch the plugin off; the next pass must leave it alone.
        LR_CHECK(post("/__gale/plugins",
                      {{"id", "fixture-plugin"}, {"auto_update", "off"}})->status == 200);
        publish("fixture-plugin", "4.0.0", source_v2);
        (void)get("/__gale/plugins/market?refresh=1");
        const auto skipped = json::parse(
            desc(post("/__gale/plugins/check-updates", {{"apply_auto", true}})),
            nullptr, false);
        bool still_updated = false;
        for (const auto &id : skipped["updated"]) {
            if (id == "fixture-plugin") still_updated = true;
        }
        LR_CHECK_MSG(!still_updated, "an explicit off is not applied");
        LR_CHECK_EQ(meta("fixture-plugin").value("version", ""), std::string{"3.0.0"});
    }

    // ── 9. authentication ──────────────────────────────────────────────────
    LR_GROUP("the new endpoints require the same credential as the rest of admin");
    {
        const auto anonymous = client.Post("/__gale/plugins/check-updates", "{}", "application/json");
        LR_CHECK_MSG(anonymous && anonymous->status == 401, desc(anonymous));
        const auto unknown = post("/__gale/plugins/update", {{"id", "no-such-plugin"}});
        LR_CHECK_MSG(unknown && unknown->status == 404, desc(unknown));
        // The check-updates body is optional: an empty one is not a 415.
        const auto empty = client.Post("/__gale/plugins/check-updates", key, "", "");
        LR_CHECK_MSG(empty && empty->status == 200, desc(empty));
    }

    proxy.stop();
    return LR_SUMMARY("plugin market");
}
