module;

#include <openssl/sha.h>

module literouter.core;

import std;
import nlohmann.json;

#include "lr_js_plugins.h"
#include "lr_plugin_login.h"

namespace literouter::detail {
namespace {
using json = nlohmann::json;

// A curated snapshot, not an execution or compatibility claim for the whole
// Magpie registry. Pin both the source revision and exact installed bytes.
constexpr std::string_view kCommunity = "https://github.com/magpie-community/plugins";
constexpr std::string_view kRevision = "ab3b1942f080bf925964431931961f4b3ecdb7f0";

struct Entry {
    std::string_view id;
    std::string_view version;
    std::string_view sha256;
};

constexpr Entry kCommunityEntries[]{
    {"model-map", "0.1.1", "2a2fc6a14d699dd252c0a5f75171fd9ec7ea447fc93f599e2f2572ed6d13ccf8"},
    {"system-prompt", "0.1.1", "a8bf0e1add7221f8678356e3e81615a72009e9a98908f3af80953c234169e711"},
    {"word-guard", "0.1.1", "f6bbb2609576b266eaaa71ef5e561268bab99009e6d5cea866903b41bd96550e"},
    {"think-tags", "0.1.2", "982944e7359840cc3ea05f8d686b52a0c9eb26f7f0537963cb6ad6f1d6e1b742"},
    {"param-override", "0.1.0", "a7ab9c7d97b2484b5d539662a9f302679948c50988c1ec3ad1a3ac2f0df7101a"},
};

#if defined(__has_embed)
#  if __has_embed("../../examples/plugins/example-provider/index.mjs") && \
      __has_embed("../../examples/plugins/example-provider/literouter.json")
#    define LR_MARKET_EXAMPLE 1
#  endif
#  if __has_embed("../../plugins-market/codex-subscription/index.mjs") && \
      __has_embed("../../plugins-market/codex-subscription/literouter.json")
#    define LR_MARKET_CODEX 1
#  endif
#  if __has_embed("../../plugins-market/context-compactor/index.mjs") && \
      __has_embed("../../plugins-market/context-compactor/literouter.json")
#    define LR_MARKET_COMPACTOR 1
#  endif
#endif

#if defined(LR_MARKET_EXAMPLE) || defined(LR_MARKET_CODEX) || defined(LR_MARKET_COMPACTOR)
#  if defined(__clang__)
#    pragma clang diagnostic push
#    pragma clang diagnostic ignored "-Wc23-extensions"
#  endif
#endif
#ifdef LR_MARKET_EXAMPLE
constexpr std::string_view kExample = "example-provider";
constexpr unsigned char kExampleSource[] = {
#embed "../../examples/plugins/example-provider/index.mjs"
};
constexpr unsigned char kExampleManifest[] = {
#embed "../../examples/plugins/example-provider/literouter.json"
};
#endif
#ifdef LR_MARKET_CODEX
constexpr unsigned char kCodexSource[] = {
#embed "../../plugins-market/codex-subscription/index.mjs"
};
constexpr unsigned char kCodexManifest[] = {
#embed "../../plugins-market/codex-subscription/literouter.json"
};
#endif
#ifdef LR_MARKET_COMPACTOR
constexpr unsigned char kCompactorSource[] = {
#embed "../../plugins-market/context-compactor/index.mjs"
};
constexpr unsigned char kCompactorManifest[] = {
#embed "../../plugins-market/context-compactor/literouter.json"
};
#endif
#if defined(LR_MARKET_EXAMPLE) || defined(LR_MARKET_CODEX) || defined(LR_MARKET_COMPACTOR)
#  if defined(__clang__)
#    pragma clang diagnostic pop
#  endif
template <std::size_t N>
std::string_view asText(const unsigned char (&bytes)[N]) {
    return {reinterpret_cast<const char *>(bytes), N};
}
#endif

std::string sha256(std::string_view text) {
    std::array<unsigned char, SHA256_DIGEST_LENGTH> digest{};
    if (!SHA256(reinterpret_cast<const unsigned char *>(text.data()), text.size(), digest.data())) return {};
    constexpr std::string_view hex = "0123456789abcdef";
    std::string result;
    result.reserve(digest.size() * 2);
    for (const auto byte : digest) {
        result += hex[byte >> 4];
        result += hex[byte & 0xf];
    }
    return result;
}
} // namespace

json pluginMarketCatalog() {
    auto entries = json::array();
#ifdef LR_MARKET_CODEX
    entries.push_back({{"id", kCodexPlugin}, {"kind", "provider"}, {"version", kVersion}, {"source", "literouter"},
                       {"url", "https://github.com/YangQi0408/literouter/tree/main/plugins-market/codex-subscription"}});
#endif
    for (const auto &entry : kCommunityEntries) {
        entries.push_back({{"id", entry.id}, {"kind", "middleware"}, {"version", entry.version},
                           {"source", "magpie-community"},
                           {"url", std::format("{}/tree/{}/packages/{}", kCommunity, kRevision, entry.id)}});
    }
#ifdef LR_MARKET_COMPACTOR
    entries.push_back({{"id", kCompactorPlugin}, {"kind", "middleware"}, {"version", kVersion}, {"source", "literouter"},
                       {"url", "https://github.com/YangQi0408/literouter/tree/main/plugins-market/context-compactor"}});
#endif
#ifdef LR_MARKET_EXAMPLE
    entries.push_back({{"id", kExample}, {"kind", "provider"}, {"version", kVersion}, {"source", "literouter"},
                       {"url", "https://github.com/YangQi0408/literouter/tree/main/examples/plugins/example-provider"}});
#endif
    return {{"entries", std::move(entries)}};
}

std::expected<std::string, std::string> JsPlugins::installFromMarket(std::string_view id) {
    if (std::ranges::any_of(snapshot(), [id](const auto &p) { return p->id == id; })) {
        return std::unexpected("Plugin is already installed");
    }
    auto files = json::array();
#ifdef LR_MARKET_CODEX
    if (id == kCodexPlugin) {
        files.push_back({{"path", "index.mjs"}, {"source", asText(kCodexSource)}});
        files.push_back({{"path", "literouter.json"}, {"source", asText(kCodexManifest)}});
        return install({{"id", id}, {"files", std::move(files)}});
    }
#endif
#ifdef LR_MARKET_COMPACTOR
    if (id == kCompactorPlugin) {
        files.push_back({{"path", "index.mjs"}, {"source", asText(kCompactorSource)}});
        files.push_back({{"path", "literouter.json"}, {"source", asText(kCompactorManifest)}});
        return install({{"id", id}, {"files", std::move(files)}});
    }
#endif
#ifdef LR_MARKET_EXAMPLE
    if (id == kExample) {
        files.push_back({{"path", "index.mjs"}, {"source", asText(kExampleSource)}});
        files.push_back({{"path", "literouter.json"}, {"source", asText(kExampleManifest)}});
        return install({{"id", id}, {"files", std::move(files)}});
    }
#endif
    const auto entry = std::ranges::find(kCommunityEntries, id, &Entry::id);
    if (entry == std::end(kCommunityEntries)) return std::unexpected("Unknown marketplace plugin");
    const auto name = std::format("{}.middleware.js", entry->id);
    auto source = downloadMarketScript(std::format("/magpie-community/plugins/{}/packages/{}/{}", kRevision, entry->id, name));
    if (!source) return std::unexpected(source.error());
    if (sha256(*source) != entry->sha256) return std::unexpected("Marketplace plugin integrity check failed");
    files.push_back({{"path", name}, {"source", std::move(*source)}});
    return install({{"id", id}, {"files", std::move(files)}});
}
} // namespace literouter::detail
