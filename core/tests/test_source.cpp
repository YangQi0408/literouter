#include "lr_test_check.h"

import literouter.core;

using namespace literouter;

namespace {

void testChinaFirstRewritesTrustedReposOnly() {
    LR_GROUP("chinaFirstUrl rewrites only trusted GitHub raw repos");

    LR_CHECK_EQ(
        chinaFirstUrl("https://raw.githubusercontent.com/YangQi0408/literouter-plugins/dist/index.json"),
        std::string{"https://cdn.jsdelivr.net/gh/YangQi0408/literouter-plugins@dist/index.json"});

    LR_CHECK_EQ(
        chinaFirstUrl("https://raw.githubusercontent.com/YangQi0408/literouter/channels/stable.json"),
        std::string{"https://cdn.jsdelivr.net/gh/YangQi0408/literouter@channels/stable.json"});

    LR_CHECK_EQ(
        chinaFirstUrl("https://raw.githubusercontent.com/magpie-community/plugins/ab3b194/packages/model-map/model-map.middleware.js"),
        std::string{"https://cdn.jsdelivr.net/gh/magpie-community/plugins@ab3b194/packages/model-map/model-map.middleware.js"});

    // Untrusted repo or query string or non-HTTPS must not be rewritten.
    LR_CHECK_EQ(chinaFirstUrl("https://raw.githubusercontent.com/random/repo/main/file.js"), std::string{});
    LR_CHECK_EQ(chinaFirstUrl("https://raw.githubusercontent.com/YangQi0408/literouter/channels/stable.json?t=1"),
                std::string{});
    LR_CHECK_EQ(chinaFirstUrl("http://raw.githubusercontent.com/YangQi0408/literouter/channels/stable.json"),
                std::string{});
    LR_CHECK_EQ(chinaFirstUrl("https://github.com/YangQi0408/literouter/releases/download/v0.7.0/file"),
                std::string{});
}

void testResolveSourceUrlsOrder() {
    LR_GROUP("resolveSourceUrls ordering and env fallback");
    lr_test::EnvGuard mirrors_guard("LITEROUTER_MIRRORS");
    lr_test::EnvGuard base_guard("LITEROUTER_GITHUB_MIRROR");
    mirrors_guard.clear();
    base_guard.clear();

    const std::string raw = "https://raw.githubusercontent.com/YangQi0408/literouter-plugins/dist/index.json";

    // Default: official only.
    {
        const auto urls = resolveSourceUrls(raw, false);
        LR_CHECK_EQ(urls.size(), std::size_t{1});
        LR_CHECK_EQ(urls[0], raw);
    }

    // China mirror on: jsDelivr first, official second.
    {
        const auto urls = resolveSourceUrls(raw, true);
        LR_CHECK_EQ(urls.size(), std::size_t{2});
        LR_CHECK_EQ(urls[0],
                    std::string{"https://cdn.jsdelivr.net/gh/YangQi0408/literouter-plugins@dist/index.json"});
        LR_CHECK_EQ(urls[1], raw);
    }

    // Explicit env fallback appends custom GitHub mirror after official.
    mirrors_guard.assign("on");
    base_guard.assign("https://mirror.example.org/");
    {
        const auto urls = resolveSourceUrls(raw, true);
        LR_CHECK_EQ(urls.size(), std::size_t{3});
        LR_CHECK_EQ(urls[0],
                    std::string{"https://cdn.jsdelivr.net/gh/YangQi0408/literouter-plugins@dist/index.json"});
        LR_CHECK_EQ(urls[1], raw);
        LR_CHECK_EQ(urls[2], "https://mirror.example.org/" + raw);
    }
}

void testMirrorPrefixValidationAndApplication() {
    LR_GROUP("validateUpdateMirror and applyMirrorPrefix");

    LR_CHECK(validateUpdateMirror("").has_value());
    LR_CHECK(validateUpdateMirror("off").has_value());
    LR_CHECK(validateUpdateMirror("direct").has_value());
    LR_CHECK(validateUpdateMirror("https://gh-proxy.com/").has_value());
    LR_CHECK(validateUpdateMirror("http://127.0.0.1:9000").has_value());
    LR_CHECK(!validateUpdateMirror("ftp://mirror.example/").has_value());
    LR_CHECK(!validateUpdateMirror("not-a-url").has_value());

    const std::string gh = "https://github.com/YangQi0408/literouter/releases/download/v0.7.0/literouter-linux-x86_64";
    LR_CHECK_EQ(applyMirrorPrefix("https://gh-proxy.com", gh), "https://gh-proxy.com/" + gh);
    LR_CHECK_EQ(applyMirrorPrefix("https://gh-proxy.com/", gh), "https://gh-proxy.com/" + gh);
    LR_CHECK_EQ(applyMirrorPrefix("off", gh), gh);
    LR_CHECK_EQ(applyMirrorPrefix("direct", gh), gh);
    LR_CHECK_EQ(applyMirrorPrefix("", gh), gh);

    // Non-GitHub URLs are never routed through a GitHub mirror.
    const std::string other = "http://127.0.0.1:8080/releases/download/v0.7.0/file";
    LR_CHECK_EQ(applyMirrorPrefix("https://gh-proxy.com/", other), other);
}

} // namespace

int main() {
    testChinaFirstRewritesTrustedReposOnly();
    testResolveSourceUrlsOrder();
    testMirrorPrefixValidationAndApplication();
    LR_SUMMARY("test_source");
}
