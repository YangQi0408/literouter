// Source & mirror resolution for plugin catalogs, channel picks, and GitHub
// release assets. Modeled after Magpie's internal/source + internal/update/mirror:
//
// - Official endpoints remain the default.
// - When `china_mirror` is enabled, byte-identical mirrors (jsDelivr for
//   trusted GitHub raw repositories) are tried first, with automatic fallback
//   to the official URL.
// - Generic third-party GitHub proxies (e.g. gh-proxy.com) are NEVER enabled
//   automatically; they are only used when explicitly requested via
//   `GALE_MIRRORS=on` or `server.update_mirror` / `--mirror`, and every
//   downloaded artifact is still cryptographically verified.
module;

module gale.core;

import std;
#include "lr_env.h"

namespace gale {
namespace {

constexpr std::string_view kJsDelivrBase = "https://cdn.jsdelivr.net/gh/";
constexpr std::string_view kDefaultGithubMirror = "https://gh-proxy.com";

// GitHub repositories whose raw files jsDelivr mirrors byte-for-byte when the
// China mirror switch is enabled.
constexpr std::string_view kTrustedRawRepos[] = {
    "YangQi0408/gale",
    "YangQi0408/gale-plugins",
    "magpie-community/plugins",
};

struct SimpleUrl {
    std::string scheme;
    std::string host;
    std::string path;
    std::string query;
};

std::optional<SimpleUrl> splitUrl(std::string_view raw) {
    const auto scheme_end = raw.find("://");
    if (scheme_end == std::string_view::npos || scheme_end == 0) {
        return std::nullopt;
    }
    SimpleUrl out;
    out.scheme = toLower(raw.substr(0, scheme_end));
    if (out.scheme != "http" && out.scheme != "https") {
        return std::nullopt;
    }
    const auto auth_start = scheme_end + 3;
    const auto path_pos = raw.find_first_of("/?#", auth_start);
    const auto authority = path_pos == std::string_view::npos
                               ? raw.substr(auth_start)
                               : raw.substr(auth_start, path_pos - auth_start);
    if (authority.empty() || authority.find('@') != std::string_view::npos) {
        return std::nullopt;
    }
    if (authority.front() == '[') {
        const auto close = authority.find(']');
        if (close == std::string_view::npos || close <= 1) {
            return std::nullopt;
        }
        out.host = toLower(authority.substr(0, close + 1));
    } else {
        const auto colon = authority.find(':');
        out.host = toLower(colon == std::string_view::npos ? authority : authority.substr(0, colon));
    }
    if (out.host.empty()) {
        return std::nullopt;
    }
    if (path_pos != std::string_view::npos) {
        auto tail = raw.substr(path_pos);
        if (const auto hash = tail.find('#'); hash != std::string_view::npos) {
            tail = tail.substr(0, hash);
        }
        if (const auto q = tail.find('?'); q != std::string_view::npos) {
            out.path = std::string{tail.substr(0, q)};
            out.query = std::string{tail.substr(q + 1)};
        } else {
            out.path = std::string{tail};
        }
    }
    return out;
}

bool isGithubHost(std::string_view host) {
    const std::string lower = toLower(host);
    return lower == "github.com" || lower == "api.github.com" ||
           lower == "raw.githubusercontent.com" || lower == "codeload.github.com" ||
           endsWith(lower, ".github.com") || endsWith(lower, ".githubusercontent.com");
}

bool envMirrorsEnabled() {
    const char *raw = envCompat("GALE_MIRRORS", "LITEROUTER_MIRRORS");
    if (raw == nullptr || *raw == '\0') {
        return false;
    }
    const std::string v = toLower(trim(raw));
    return v == "on" || v == "true" || v == "1" || v == "cn";
}

std::string envGithubMirrorBase() {
    const char *raw = envCompat("GALE_GITHUB_MIRROR", "LITEROUTER_GITHUB_MIRROR");
    std::string base = (raw != nullptr && *raw != '\0') ? trim(raw) : std::string{kDefaultGithubMirror};
    while (!base.empty() && base.back() == '/') {
        base.pop_back();
    }
    return base;
}

void pushUnique(std::vector<std::string> &out, std::string candidate) {
    if (candidate.empty()) {
        return;
    }
    if (std::ranges::find(out, candidate) == out.end()) {
        out.push_back(std::move(candidate));
    }
}

} // namespace

std::string chinaFirstUrl(std::string_view url) {
    const auto parsed = splitUrl(url);
    if (!parsed || parsed->scheme != "https" || !parsed->query.empty()) {
        return {};
    }
    if (parsed->host != "raw.githubusercontent.com") {
        return {};
    }
    for (const auto repo : kTrustedRawRepos) {
        const std::string prefix = std::format("/{}/", repo);
        if (!startsWith(parsed->path, prefix)) {
            continue;
        }
        const std::string_view rest = std::string_view{parsed->path}.substr(prefix.size());
        const auto slash = rest.find('/');
        if (slash == std::string_view::npos || slash == 0 || slash + 1 >= rest.size()) {
            return {};
        }
        const std::string_view ref = rest.substr(0, slash);
        const std::string_view file_path = rest.substr(slash + 1);
        return std::format("{}{}@{}/{}", kJsDelivrBase, repo, ref, file_path);
    }
    return {};
}

std::vector<std::string> resolveSourceUrls(std::string_view url, bool china_mirror) {
    std::vector<std::string> out;
    if (china_mirror) {
        pushUnique(out, chinaFirstUrl(url));
    }
    pushUnique(out, std::string{url});

    if (envMirrorsEnabled()) {
        if (const auto parsed = splitUrl(url); parsed && isGithubHost(parsed->host)) {
            const std::string base = envGithubMirrorBase();
            if (!base.empty() && validateUpdateMirror(base).has_value()) {
                pushUnique(out, std::format("{}/{}", base, url));
            }
        }
    }
    return out;
}

std::expected<void, std::string> validateUpdateMirror(std::string_view prefix) {
    const std::string trimmed = trim(prefix);
    if (trimmed.empty() || trimmed == "off" || trimmed == "direct") {
        return {};
    }
    const auto parsed = splitUrl(trimmed);
    if (!parsed || (parsed->scheme != "http" && parsed->scheme != "https") || parsed->host.empty()) {
        return std::unexpected(
            std::format("mirror must be an http(s):// prefix (e.g. https://gh-proxy.com/), not \"{}\"",
                        trimmed));
    }
    return {};
}

std::string applyMirrorPrefix(std::string_view prefix, std::string_view url) {
    std::string clean = trim(prefix);
    if (clean.empty() || clean == "off" || clean == "direct") {
        return std::string{url};
    }
    const auto parsed = splitUrl(url);
    if (!parsed || !isGithubHost(parsed->host)) {
        return std::string{url};
    }
    if (clean.back() != '/') {
        clean.push_back('/');
    }
    return clean + std::string{url};
}

} // namespace gale
