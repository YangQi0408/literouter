// Built-in release check, SHA-256 verified download, and safe platform-native
// self-update for both the standalone CLI and the desktop application.
module;

#include "lr_http.h"
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#  include <shellapi.h>
#  if defined(_MSC_VER)
#    pragma comment(lib, "shell32.lib")
#  endif
#elif defined(__APPLE__)
#  include <mach-o/dyld.h>
#  include <sys/stat.h>
#  include <sys/wait.h>
#  include <unistd.h>
#else
#  include <sys/stat.h>
#  include <sys/wait.h>
#  include <unistd.h>
#endif

module literouter.core;

import std;
import nlohmann.json;

#include "lr_tls.h"
#include "lr_http_tls.h"

namespace literouter {

namespace {

namespace h = httplib;
using json = nlohmann::json;

constexpr std::string_view kDefaultUpdateApi = "https://api.github.com/repos/YangQi0408/literouter";
constexpr std::string_view kDefaultRepoWeb = "https://github.com/YangQi0408/literouter";
constexpr int kMaxRedirects = 5;
constexpr std::uint64_t kMaxAssetBytes = 256ULL * 1024ULL * 1024ULL;
constexpr std::size_t kMaxMetadataBytes = 2ULL * 1024ULL * 1024ULL;
constexpr std::size_t kMaxReleaseNotesChars = 16384;

struct ParsedUrl {
    std::string scheme;
    std::string host;
    std::string root;   // scheme://host[:port]
    std::string target; // /path[?query]
};

bool isLoopbackHost(std::string_view host) {
    const std::string lower = toLower(host);
    return lower == "127.0.0.1" || lower == "localhost" || lower == "::1" || lower == "[::1]";
}

std::optional<ParsedUrl> parseHttpUrl(std::string_view url) {
    const std::size_t scheme_end = url.find("://");
    if (scheme_end == std::string_view::npos || scheme_end == 0) {
        return std::nullopt;
    }
    ParsedUrl out;
    out.scheme = toLower(url.substr(0, scheme_end));
    if (out.scheme != "http" && out.scheme != "https") {
        return std::nullopt;
    }
    const std::size_t authority_start = scheme_end + 3;
    const std::size_t path_pos = url.find_first_of("/?#", authority_start);
    const std::string_view authority =
        path_pos == std::string_view::npos ? url.substr(authority_start)
                                           : url.substr(authority_start, path_pos - authority_start);
    if (authority.empty() || authority.find('@') != std::string_view::npos) {
        return std::nullopt;
    }
    if (authority.front() == '[') {
        const std::size_t close = authority.find(']');
        if (close == std::string_view::npos || close <= 1) {
            return std::nullopt;
        }
        out.host = std::string{authority.substr(0, close + 1)};
    } else {
        const std::size_t colon = authority.find(':');
        out.host = std::string{colon == std::string_view::npos ? authority : authority.substr(0, colon)};
    }
    if (out.host.empty()) {
        return std::nullopt;
    }
    out.root = std::format("{}://{}", out.scheme, authority);
    if (path_pos == std::string_view::npos) {
        out.target = "/";
    } else {
        std::string_view tail = url.substr(path_pos);
        if (const std::size_t hash = tail.find('#'); hash != std::string_view::npos) {
            tail = tail.substr(0, hash);
        }
        if (tail.empty()) {
            out.target = "/";
        } else if (tail.front() == '?') {
            out.target = "/" + std::string{tail};
        } else {
            out.target = std::string{tail};
        }
    }
    return out;
}

std::string resolveRedirectUrl(const ParsedUrl &current, std::string_view location) {
    const std::string trimmed = trim(location);
    if (trimmed.empty()) {
        return {};
    }
    if (trimmed.find("://") != std::string::npos) {
        return trimmed;
    }
    if (startsWith(trimmed, "//")) {
        return std::format("{}:{}", current.scheme, trimmed);
    }
    if (trimmed.front() == '/') {
        return current.root + trimmed;
    }
    return std::format("{}/{}", current.root, trimmed);
}

std::string envString(const char *name) {
    if (const char *raw = std::getenv(name); raw != nullptr && *raw != '\0') {
        return std::string{raw};
    }
    return {};
}

std::string trimTrailingSlash(std::string value) {
    while (value.size() > 1 && value.back() == '/') {
        value.pop_back();
    }
    return value;
}

std::string formatHttpError(h::Error error) {
    switch (error) {
    case h::Error::Connection: return "connection failed";
    case h::Error::ConnectionTimeout: return "connection timed out";
    case h::Error::Read: return "read error";
    case h::Error::Write: return "write error";
    case h::Error::SSLConnection: return "TLS handshake failed";
    case h::Error::SSLLoadingCerts: return "cannot load CA certificates";
    case h::Error::SSLServerVerification: return "server certificate rejected";
    case h::Error::SSLServerHostnameVerification: return "server certificate hostname mismatch";
    case h::Error::ProxyConnection: return "proxy connection failed";
    case h::Error::ConnectionClosed: return "connection closed";
    case h::Error::Timeout: return "request timed out";
    default: return "network error";
    }
}

void configureUpdateClient(h::Client &client, const ParsedUrl &url, int timeout_sec) {
    client.set_follow_location(false);
    const int connect_sec = std::clamp(timeout_sec, 5, 30);
    const int read_sec = std::max(timeout_sec, 10);
    client.set_connection_timeout(connect_sec, 0);
    client.set_read_timeout(read_sec, 0);
    client.set_write_timeout(connect_sec, 0);
    client.set_tcp_nodelay(true);
    if (const UpstreamProxy proxy = resolveUpstreamProxy(); proxy.enabled) {
        client.set_proxy(proxy.host, proxy.port);
        if (!proxy.username.empty()) {
            client.set_proxy_basic_auth(proxy.username, proxy.password);
        }
        if (const auto no_proxy = resolveNoProxyList(); !no_proxy.empty()) {
            client.set_no_proxy(no_proxy);
        }
    }
    if (url.scheme == "https") {
        if (const auto bundle = resolveCaBundle(); !bundle.empty()) {
            detail::applyCaBundle(client, bundle);
        }
        client.enable_server_certificate_verification(true);
        client.enable_server_hostname_verification(true);
    }
}

bool isRedirectStatus(int status) {
    return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

std::expected<std::string, std::string> fetchText(std::string url,
                                                  std::string_view accept,
                                                  int timeout_sec) {
    bool saw_https = false;
    for (int hop = 0; hop <= kMaxRedirects; ++hop) {
        const auto parsed = parseHttpUrl(url);
        if (!parsed) {
            return std::unexpected(std::format("invalid update URL: {}", url));
        }
        if (parsed->scheme == "https") {
            saw_https = true;
        } else {
            if (saw_https) {
                return std::unexpected("refusing insecure redirect from HTTPS to HTTP");
            }
            if (!isLoopbackHost(parsed->host)) {
                return std::unexpected("update URL must use HTTPS for non-loopback hosts");
            }
        }

        h::Client client(parsed->root);
        if (!client.is_valid()) {
            return std::unexpected("cannot initialize update HTTP client");
        }
        configureUpdateClient(client, *parsed, timeout_sec);

        h::Headers headers{
            {"User-Agent", std::string{kUserAgent}},
            {"Accept", std::string{accept}},
        };

        std::string body;
        bool too_large = false;
        int status = 0;
        std::string location;

        auto result = client.Get(
            parsed->target, headers,
            [&](const h::Response &res) {
                status = res.status;
                if (isRedirectStatus(res.status)) {
                    location = res.get_header_value("Location");
                }
                return true;
            },
            [&](const char *data, std::size_t len) {
                if (isRedirectStatus(status)) {
                    return true;
                }
                if (body.size() + len > kMaxMetadataBytes) {
                    too_large = true;
                    return false;
                }
                body.append(data, len);
                return true;
            });

        if (too_large) {
            return std::unexpected("update metadata response exceeded size limit");
        }
        if (!result) {
            return std::unexpected(
                std::format("update request failed: {}", formatHttpError(result.error())));
        }
        if (isRedirectStatus(result->status)) {
            if (location.empty()) {
                return std::unexpected("update server returned redirect without Location");
            }
            url = resolveRedirectUrl(*parsed, location);
            continue;
        }
        if (result->status < 200 || result->status >= 300) {
            return std::unexpected(
                std::format("update server returned HTTP {}", result->status));
        }
        return body;
    }
    return std::unexpected("too many redirects while checking for updates");
}

struct StreamDownload {
    std::string sha256;
    std::uint64_t bytes = 0;
};

std::expected<StreamDownload, std::string> downloadFileStreaming(
    std::string url,
    const std::filesystem::path &temp_path,
    std::function<void(std::uint64_t, std::uint64_t)> progress,
    int timeout_sec) {
    bool saw_https = false;
    for (int hop = 0; hop <= kMaxRedirects; ++hop) {
        const auto parsed = parseHttpUrl(url);
        if (!parsed) {
            return std::unexpected(std::format("invalid download URL: {}", url));
        }
        if (parsed->scheme == "https") {
            saw_https = true;
        } else {
            if (saw_https) {
                return std::unexpected("refusing insecure redirect from HTTPS to HTTP");
            }
            if (!isLoopbackHost(parsed->host)) {
                return std::unexpected("download URL must use HTTPS for non-loopback hosts");
            }
        }

        h::Client client(parsed->root);
        if (!client.is_valid()) {
            return std::unexpected("cannot initialize update download client");
        }
        configureUpdateClient(client, *parsed, timeout_sec);

        h::Headers headers{
            {"User-Agent", std::string{kUserAgent}},
            {"Accept", "application/octet-stream"},
        };

        std::ofstream output;
        std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> md{EVP_MD_CTX_new(),
                                                                   EVP_MD_CTX_free};
        if (!md || EVP_DigestInit_ex(md.get(), EVP_sha256(), nullptr) != 1) {
            return std::unexpected("cannot initialize SHA-256 verifier");
        }

        int status = 0;
        std::string location;
        std::uint64_t expected_total = 0;
        std::uint64_t written = 0;
        std::string stream_error;

        auto result = client.Get(
            parsed->target, headers,
            [&](const h::Response &res) {
                status = res.status;
                if (isRedirectStatus(res.status)) {
                    location = res.get_header_value("Location");
                    return true;
                }
                if (res.status < 200 || res.status >= 300) {
                    return true;
                }
                if (const std::string cl = res.get_header_value("Content-Length"); !cl.empty()) {
                    std::uint64_t parsed_len = 0;
                    auto [ptr, ec] = std::from_chars(cl.data(), cl.data() + cl.size(), parsed_len);
                    if (ec == std::errc{} && ptr == cl.data() + cl.size()) {
                        if (parsed_len > kMaxAssetBytes) {
                            stream_error = "update package exceeds maximum allowed size";
                            return false;
                        }
                        expected_total = parsed_len;
                    }
                }
                output.open(temp_path, std::ios::binary | std::ios::trunc);
                if (!output) {
                    stream_error =
                        std::format("cannot open download file `{}`", pathToUtf8(temp_path));
                    return false;
                }
                return true;
            },
            [&](const char *data, std::size_t len) {
                if (isRedirectStatus(status) || status < 200 || status >= 300) {
                    return true;
                }
                if (written + len > kMaxAssetBytes) {
                    stream_error = "update package exceeds maximum allowed size";
                    return false;
                }
                if (!output.write(data, static_cast<std::streamsize>(len))) {
                    stream_error = "failed writing downloaded update package";
                    return false;
                }
                if (EVP_DigestUpdate(md.get(), data, len) != 1) {
                    stream_error = "failed hashing downloaded update package";
                    return false;
                }
                written += len;
                if (progress) {
                    progress(written, expected_total);
                }
                return true;
            });

        if (output.is_open()) {
            output.flush();
            output.close();
        }
        if (!stream_error.empty()) {
            std::error_code ec;
            std::filesystem::remove(temp_path, ec);
            return std::unexpected(stream_error);
        }
        if (!result) {
            std::error_code ec;
            std::filesystem::remove(temp_path, ec);
            return std::unexpected(
                std::format("update download failed: {}", formatHttpError(result.error())));
        }
        if (isRedirectStatus(result->status)) {
            std::error_code ec;
            std::filesystem::remove(temp_path, ec);
            if (location.empty()) {
                return std::unexpected("update download returned redirect without Location");
            }
            url = resolveRedirectUrl(*parsed, location);
            continue;
        }
        if (result->status < 200 || result->status >= 300) {
            std::error_code ec;
            std::filesystem::remove(temp_path, ec);
            return std::unexpected(
                std::format("update download returned HTTP {}", result->status));
        }

        unsigned char digest[EVP_MAX_MD_SIZE]{};
        unsigned int digest_len = 0;
        if (EVP_DigestFinal_ex(md.get(), digest, &digest_len) != 1 || digest_len != 32) {
            std::error_code ec;
            std::filesystem::remove(temp_path, ec);
            return std::unexpected("failed finalizing SHA-256 digest");
        }
        constexpr std::string_view kHex = "0123456789abcdef";
        std::string hex;
        hex.reserve(64);
        for (unsigned int i = 0; i < digest_len; ++i) {
            hex += kHex[digest[i] >> 4];
            hex += kHex[digest[i] & 0x0f];
        }
        return StreamDownload{.sha256 = std::move(hex), .bytes = written};
    }
    return std::unexpected("too many redirects while downloading update");
}

bool isSafeFilename(std::string_view name) {
    if (name.empty() || name == "." || name == "..") {
        return false;
    }
    return name.find('/') == std::string_view::npos &&
           name.find('\\') == std::string_view::npos &&
           name.find('\0') == std::string_view::npos;
}

struct SemVer {
    std::uint64_t major = 0;
    std::uint64_t minor = 0;
    std::uint64_t patch = 0;
    std::string prerelease;
    bool valid = false;
};

SemVer parseSemVer(std::string_view input) {
    const std::string owned = trim(input);
    std::string_view raw = owned;
    if (!raw.empty() && (raw.front() == 'v' || raw.front() == 'V')) {
        raw.remove_prefix(1);
    }
    if (const std::size_t plus = raw.find('+'); plus != std::string_view::npos) {
        raw = raw.substr(0, plus);
    }
    std::string_view prerelease;
    if (const std::size_t dash = raw.find('-'); dash != std::string_view::npos) {
        prerelease = raw.substr(dash + 1);
        raw = raw.substr(0, dash);
    }
    std::array<std::uint64_t, 3> parts{0, 0, 0};
    std::size_t part_idx = 0;
    std::size_t pos = 0;
    while (pos <= raw.size() && part_idx < 3) {
        const std::size_t dot = raw.find('.', pos);
        const std::string_view token =
            dot == std::string_view::npos ? raw.substr(pos) : raw.substr(pos, dot - pos);
        if (token.empty()) {
            return {};
        }
        std::uint64_t value = 0;
        auto [ptr, ec] = std::from_chars(token.data(), token.data() + token.size(), value);
        if (ec != std::errc{} || ptr != token.data() + token.size()) {
            return {};
        }
        parts[part_idx++] = value;
        if (dot == std::string_view::npos) {
            break;
        }
        pos = dot + 1;
    }
    if (part_idx < 2) {
        return {};
    }
    return SemVer{parts[0], parts[1], parts[2], std::string{prerelease}, true};
}

std::string jsonString(const json &obj, const char *key) {
    const auto it = obj.find(key);
    return (it != obj.end() && it->is_string()) ? it->get<std::string>() : std::string{};
}

std::uint64_t jsonUint64(const json &obj, const char *key) {
    const auto it = obj.find(key);
    if (it == obj.end()) {
        return 0;
    }
    if (it->is_number_unsigned()) {
        return it->get<std::uint64_t>();
    }
    if (it->is_number_integer()) {
        const auto v = it->get<std::int64_t>();
        return v > 0 ? static_cast<std::uint64_t>(v) : 0;
    }
    return 0;
}

#if !defined(_WIN32)
bool runCommandSync(const std::vector<std::string> &argv) {
    if (argv.empty()) {
        return false;
    }
    std::vector<char *> raw;
    raw.reserve(argv.size() + 1);
    for (const auto &arg : argv) {
        raw.push_back(const_cast<char *>(arg.c_str()));
    }
    raw.push_back(nullptr);

    const pid_t pid = ::fork();
    if (pid < 0) {
        return false;
    }
    if (pid == 0) {
        ::execvp(raw[0], raw.data());
        ::_exit(127);
    }
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            return false;
        }
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

bool spawnDetachedSh(const std::filesystem::path &script_path,
                     const std::vector<std::string> &args) {
    std::vector<std::string> full;
    full.reserve(args.size() + 2);
    full.emplace_back("/bin/sh");
    full.push_back(pathToUtf8(script_path));
    for (const auto &arg : args) {
        full.push_back(arg);
    }
    std::vector<char *> raw;
    raw.reserve(full.size() + 1);
    for (auto &item : full) {
        raw.push_back(item.data());
    }
    raw.push_back(nullptr);

    const pid_t pid = ::fork();
    if (pid < 0) {
        return false;
    }
    if (pid == 0) {
        ::setsid();
        ::execv("/bin/sh", raw.data());
        ::_exit(127);
    }
    return true;
}
#endif

} // namespace

int compareVersions(std::string_view a, std::string_view b) {
    const SemVer va = parseSemVer(a);
    const SemVer vb = parseSemVer(b);
    if (!va.valid || !vb.valid) {
        if (a == b) return 0;
        return a < b ? -1 : 1;
    }
    if (va.major != vb.major) return va.major < vb.major ? -1 : 1;
    if (va.minor != vb.minor) return va.minor < vb.minor ? -1 : 1;
    if (va.patch != vb.patch) return va.patch < vb.patch ? -1 : 1;
    if (va.prerelease == vb.prerelease) return 0;
    if (va.prerelease.empty()) return 1;  // final release > prerelease
    if (vb.prerelease.empty()) return -1;
    return va.prerelease < vb.prerelease ? -1 : 1;
}

std::string currentUpdatePlatform() {
#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
    return "windows-x86_64";
#elif defined(__APPLE__) && (defined(__arm64__) || defined(__aarch64__))
    return "macos-arm64";
#elif defined(__linux__) && (defined(__x86_64__) || defined(__amd64__))
    return "linux-x86_64";
#else
    return "unsupported";
#endif
}

std::string expectedUpdateAssetName(std::string_view tag, std::string_view platform,
                                    UpdateChannelKind kind) {
    if (tag.empty() || platform.empty() || platform == "unsupported") {
        return {};
    }
    const std::string vtag =
        (tag.front() == 'v' || tag.front() == 'V') ? ("v" + std::string{tag.substr(1)})
                                                   : ("v" + std::string{tag});
    if (kind == UpdateChannelKind::Desktop) {
        if (platform == "linux-x86_64") {
            return std::format("literouter-{}-linux-x86_64.tar.gz", vtag);
        }
        if (platform == "macos-arm64") {
            return std::format("literouter-{}-macos-arm64-app.zip", vtag);
        }
        if (platform == "windows-x86_64") {
            return std::format("literouter-{}-windows-x86_64-setup.exe", vtag);
        }
        return {};
    }
    if (platform == "linux-x86_64") {
        return std::format("literouter-{}-linux-x86_64", vtag);
    }
    if (platform == "macos-arm64") {
        return std::format("literouter-{}-macos-arm64", vtag);
    }
    if (platform == "windows-x86_64") {
        return std::format("literouter-{}-windows-x86_64.exe", vtag);
    }
    return {};
}

std::expected<std::string, std::string> parseSha256ChecksumText(std::string_view text) {
    std::string trimmed = trim(text);
    if (startsWith(toLower(trimmed), "sha256:")) {
        trimmed = trim(std::string_view{trimmed}.substr(7));
    }
    const std::size_t end = trimmed.find_first_of(" \t\r\n");
    const std::string_view token =
        end == std::string::npos ? std::string_view{trimmed}
                                 : std::string_view{trimmed}.substr(0, end);
    if (token.size() != 64) {
        return std::unexpected("invalid SHA-256 checksum length");
    }
    std::string lower;
    lower.reserve(64);
    for (char ch : token) {
        const unsigned char c = static_cast<unsigned char>(ch);
        if (c >= '0' && c <= '9') {
            lower.push_back(ch);
        } else if (c >= 'a' && c <= 'f') {
            lower.push_back(ch);
        } else if (c >= 'A' && c <= 'F') {
            lower.push_back(static_cast<char>(c - 'A' + 'a'));
        } else {
            return std::unexpected("invalid character in SHA-256 checksum");
        }
    }
    return lower;
}

std::expected<std::string, std::string> sha256FileHex(const std::filesystem::path &path) {
    std::ifstream input{path, std::ios::binary};
    if (!input) {
        return std::unexpected(std::format("cannot open `{}` for hashing", pathToUtf8(path)));
    }
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> md{EVP_MD_CTX_new(), EVP_MD_CTX_free};
    if (!md || EVP_DigestInit_ex(md.get(), EVP_sha256(), nullptr) != 1) {
        return std::unexpected("cannot initialize SHA-256 context");
    }
    std::array<char, 65536> buf{};
    while (input.read(buf.data(), static_cast<std::streamsize>(buf.size())) || input.gcount() > 0) {
        const std::size_t count = static_cast<std::size_t>(input.gcount());
        if (EVP_DigestUpdate(md.get(), buf.data(), count) != 1) {
            return std::unexpected("SHA-256 hashing failed");
        }
    }
    unsigned char digest[EVP_MAX_MD_SIZE]{};
    unsigned int digest_len = 0;
    if (EVP_DigestFinal_ex(md.get(), digest, &digest_len) != 1 || digest_len != 32) {
        return std::unexpected("failed finalizing SHA-256 digest");
    }
    constexpr std::string_view kHex = "0123456789abcdef";
    std::string hex;
    hex.reserve(64);
    for (unsigned int i = 0; i < digest_len; ++i) {
        hex += kHex[digest[i] >> 4];
        hex += kHex[digest[i] & 0x0f];
    }
    return hex;
}

std::filesystem::path currentExecutablePath() {
#if defined(_WIN32)
    std::wstring buf(MAX_PATH * 4, L'\0');
    const DWORD len = ::GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    if (len == 0 || len >= buf.size()) {
        return {};
    }
    buf.resize(len);
    return std::filesystem::path{buf};
#elif defined(__APPLE__)
    std::uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    if (size == 0) {
        return {};
    }
    std::string buf(size, '\0');
    if (_NSGetExecutablePath(buf.data(), &size) != 0) {
        return {};
    }
    std::error_code ec;
    const auto resolved = std::filesystem::weakly_canonical(std::filesystem::path{buf.c_str()}, ec);
    return ec ? std::filesystem::path{buf.c_str()} : resolved;
#else
    std::error_code ec;
    const auto resolved = std::filesystem::read_symlink("/proc/self/exe", ec);
    return ec ? std::filesystem::path{} : resolved;
#endif
}

std::expected<std::string, std::string> fetchTagFromReleaseRedirect(std::string_view latest_url,
                                                                    int timeout_sec) {
    const auto parsed = parseHttpUrl(latest_url);
    if (!parsed) {
        return std::unexpected("invalid release redirect URL");
    }
    if (parsed->scheme != "https" && !isLoopbackHost(parsed->host)) {
        return std::unexpected("release redirect URL must use HTTPS for non-loopback hosts");
    }
    h::Client client(parsed->root);
    if (!client.is_valid()) {
        return std::unexpected("cannot initialize update HTTP client");
    }
    configureUpdateClient(client, *parsed, timeout_sec);
    h::Headers headers{{"User-Agent", std::string{kUserAgent}}};
    auto res = client.Head(parsed->target, headers);
    if (!res) {
        return std::unexpected(
            std::format("release redirect check failed: {}", formatHttpError(res.error())));
    }
    if (!isRedirectStatus(res->status)) {
        return std::unexpected(
            std::format("release redirect endpoint returned HTTP {}", res->status));
    }
    const std::string location = trim(res->get_header_value("Location"));
    constexpr std::string_view kMarker = "/releases/tag/";
    const std::size_t pos = location.rfind(kMarker);
    if (pos == std::string::npos) {
        return std::unexpected("release redirect Location did not name a tag");
    }
    std::string tag = location.substr(pos + kMarker.size());
    if (const std::size_t cut = tag.find_first_of("?#/"); cut != std::string::npos) {
        tag.resize(cut);
    }
    if (tag.empty()) {
        return std::unexpected("release redirect tag was empty");
    }
    return tag;
}

std::expected<UpdateInfo, std::string> checkForUpdate(const UpdateCheckOptions &options) {
    const bool using_default_api =
        options.api_base.empty() && envString("LITEROUTER_UPDATE_API").empty();
    std::string api_base = options.api_base;
    if (api_base.empty()) {
        api_base = envString("LITEROUTER_UPDATE_API");
    }
    if (api_base.empty()) {
        api_base = std::string{kDefaultUpdateApi};
    }
    api_base = trimTrailingSlash(std::move(api_base));

    std::string release_base = options.release_base;
    if (release_base.empty()) {
        release_base = envString("LITEROUTER_RELEASE_BASE");
    }
    if (!release_base.empty()) {
        release_base = trimTrailingSlash(std::move(release_base));
    }

    std::string explicit_tag;
    std::string endpoint;
    if (options.target_version.empty()) {
        endpoint = api_base + "/releases/latest";
    } else {
        explicit_tag = options.target_version;
        if (!explicit_tag.empty() && explicit_tag.front() != 'v' && explicit_tag.front() != 'V') {
            explicit_tag = "v" + explicit_tag;
        }
        endpoint = api_base + "/releases/tags/" + explicit_tag;
    }

    auto raw = fetchText(endpoint, "application/vnd.github+json", options.timeout_sec);
    if (!raw) {
        const bool rate_limited =
            raw.error().find("HTTP 403") != std::string::npos ||
            raw.error().find("HTTP 429") != std::string::npos;
        if (!rate_limited) {
            return std::unexpected(raw.error());
        }
        // Unauthenticated api.github.com is capped at 60 req/hr per IP (common
        // on shared VPNs/NATs). Fall back to the web releases redirect, which
        // has no API quota and still downloads + verifies the exact .sha256.
        const std::string web_base =
            using_default_api ? std::string{kDefaultRepoWeb} : api_base;
        std::string fallback_tag = explicit_tag;
        if (fallback_tag.empty()) {
            auto redirected =
                fetchTagFromReleaseRedirect(web_base + "/releases/latest", options.timeout_sec);
            if (!redirected) {
                return std::unexpected(
                    std::format("{} (redirect fallback: {})", raw.error(), redirected.error()));
            }
            fallback_tag = std::move(*redirected);
        }
        UpdateInfo info;
        info.current_version = std::string{kVersion};
        info.tag = fallback_tag;
        info.latest_version =
            (!fallback_tag.empty() && (fallback_tag.front() == 'v' || fallback_tag.front() == 'V'))
                ? fallback_tag.substr(1)
                : fallback_tag;
        info.release_url = std::format("{}/releases/tag/{}", web_base, fallback_tag);
        info.platform = currentUpdatePlatform();
        info.update_available = compareVersions(info.latest_version, info.current_version) > 0;
        const std::string wanted = expectedUpdateAssetName(info.tag, info.platform, options.kind);
        if (!wanted.empty()) {
            const std::string dl_base =
                release_base.empty()
                    ? std::format("{}/releases/download/{}", web_base, fallback_tag)
                    : release_base;
            info.asset_available = true;
            info.asset.name = wanted;
            info.asset.download_url = std::format("{}/{}", dl_base, wanted);
            info.asset.sha256_url = std::format("{}/{}.sha256", dl_base, wanted);
        }
        return info;
    }
    const json doc = json::parse(*raw, nullptr, false);
    if (doc.is_discarded() || !doc.is_object()) {
        return std::unexpected("invalid JSON from release server");
    }

    const std::string tag = jsonString(doc, "tag_name");
    if (tag.empty()) {
        return std::unexpected("release metadata is missing tag_name");
    }

    UpdateInfo info;
    info.current_version = std::string{kVersion};
    info.tag = tag;
    info.latest_version =
        (!tag.empty() && (tag.front() == 'v' || tag.front() == 'V')) ? tag.substr(1) : tag;
    info.release_url = jsonString(doc, "html_url");
    info.published_at = jsonString(doc, "published_at");
    info.release_notes = truncateUtf8(jsonString(doc, "body"), kMaxReleaseNotesChars);
    info.platform = currentUpdatePlatform();
    info.update_available = compareVersions(info.latest_version, info.current_version) > 0;

    const std::string wanted = expectedUpdateAssetName(info.tag, info.platform, options.kind);
    const std::string wanted_sha = wanted.empty() ? std::string{} : (wanted + ".sha256");

    if (!wanted.empty()) {
        if (const auto assets_it = doc.find("assets");
            assets_it != doc.end() && assets_it->is_array()) {
            for (const auto &item : *assets_it) {
                if (!item.is_object()) {
                    continue;
                }
                const std::string name = jsonString(item, "name");
                if (name == wanted) {
                    info.asset_available = true;
                    info.asset.name = name;
                    info.asset.download_url = jsonString(item, "browser_download_url");
                    info.asset.size = jsonUint64(item, "size");
                    if (const std::string digest = jsonString(item, "digest"); !digest.empty()) {
                        if (auto parsed_digest = parseSha256ChecksumText(digest)) {
                            info.asset.sha256 = std::move(*parsed_digest);
                        }
                    }
                } else if (name == wanted_sha) {
                    info.asset.sha256_url = jsonString(item, "browser_download_url");
                }
            }
        }
        if (!release_base.empty()) {
            info.asset_available = true;
            info.asset.name = wanted;
            info.asset.download_url = std::format("{}/{}", release_base, wanted);
            info.asset.sha256_url = std::format("{}/{}", release_base, wanted_sha);
        }
    }

    return info;
}

std::expected<UpdateDownloadResult, std::string> downloadAndVerifyUpdate(
    const UpdateInfo &info,
    const std::filesystem::path &destination_dir,
    std::function<void(std::uint64_t downloaded, std::uint64_t total)> progress,
    int timeout_sec) {
    if (!info.asset_available || info.asset.download_url.empty() ||
        !isSafeFilename(info.asset.name)) {
        return std::unexpected(
            std::format("no release asset available for platform `{}`", info.platform));
    }

    std::string expected_sha = info.asset.sha256;
    if (!expected_sha.empty()) {
        auto normalized = parseSha256ChecksumText(expected_sha);
        if (!normalized) {
            return std::unexpected("release metadata carried an invalid SHA-256 digest");
        }
        expected_sha = std::move(*normalized);
    }

    if (!info.asset.sha256_url.empty()) {
        auto sha_text = fetchText(info.asset.sha256_url, "text/plain", std::min(timeout_sec, 30));
        if (!sha_text) {
            if (expected_sha.empty()) {
                return std::unexpected(
                    std::format("cannot fetch SHA-256 checksum: {}", sha_text.error()));
            }
        } else {
            auto parsed = parseSha256ChecksumText(*sha_text);
            if (!parsed) {
                return std::unexpected(
                    std::format("invalid SHA-256 checksum file: {}", parsed.error()));
            }
            if (!expected_sha.empty() && expected_sha != *parsed) {
                return std::unexpected("release SHA-256 metadata disagrees with .sha256 file");
            }
            expected_sha = std::move(*parsed);
        }
    }

    if (expected_sha.empty()) {
        return std::unexpected(
            "release has no SHA-256 checksum; refusing to install an unverified download");
    }

    std::error_code ec;
    std::filesystem::create_directories(destination_dir, ec);
    if (ec) {
        return std::unexpected(
            std::format("cannot create update directory `{}`: {}",
                        pathToUtf8(destination_dir), ec.message()));
    }

    const std::filesystem::path temp_path =
        destination_dir / ("." + info.asset.name + ".part." + hexId(6));
    const std::filesystem::path final_path = destination_dir / info.asset.name;

    auto downloaded =
        downloadFileStreaming(info.asset.download_url, temp_path, std::move(progress), timeout_sec);
    if (!downloaded) {
        return std::unexpected(downloaded.error());
    }

    if (downloaded->sha256 != expected_sha) {
        std::filesystem::remove(temp_path, ec);
        return std::unexpected(
            std::format("SHA-256 checksum mismatch for `{}` (expected {}, got {})",
                        info.asset.name, expected_sha, downloaded->sha256));
    }

#if defined(_WIN32)
    std::filesystem::remove(final_path, ec);
    ec.clear();
#endif
    std::filesystem::rename(temp_path, final_path, ec);
    if (ec) {
        std::error_code rm_ec;
        std::filesystem::remove(temp_path, rm_ec);
        return std::unexpected(
            std::format("cannot finalize downloaded file `{}`: {}",
                        pathToUtf8(final_path), ec.message()));
    }

    return UpdateDownloadResult{
        .file_path = final_path,
        .sha256 = std::move(downloaded->sha256),
        .bytes = downloaded->bytes,
    };
}

std::expected<UpdateApplyResult, std::string> applyCliUpdate(
    const std::filesystem::path &verified_binary,
    const std::filesystem::path &current_executable) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(verified_binary, ec)) {
        return std::unexpected("verified update binary does not exist");
    }
    if (current_executable.empty()) {
        return std::unexpected("cannot determine current executable path");
    }
    const std::filesystem::path dir = current_executable.parent_path();
    if (dir.empty()) {
        return std::unexpected("cannot determine target installation directory");
    }

    const std::filesystem::path staged = dir / (".literouter.update." + hexId(6));
    std::filesystem::copy_file(verified_binary, staged,
                               std::filesystem::copy_options::overwrite_existing, ec);
    if (ec) {
        return UpdateApplyResult{
            .applied = false,
            .restart_required = false,
            .launched_installer = false,
            .staged_path = verified_binary,
            .message = std::format(
                "cannot write to `{}` ({}); verified binary saved at `{}`",
                pathToUtf8(dir), ec.message(), pathToUtf8(verified_binary)),
        };
    }

#if defined(_WIN32)
    const std::filesystem::path backup =
        current_executable.parent_path() /
        (current_executable.filename().wstring() + L".old");
    std::filesystem::remove(backup, ec);
    ec.clear();
    std::filesystem::rename(current_executable, backup, ec);
    if (ec) {
        std::error_code rm_ec;
        std::filesystem::remove(staged, rm_ec);
        return UpdateApplyResult{
            .applied = false,
            .restart_required = false,
            .launched_installer = false,
            .staged_path = verified_binary,
            .message = std::format(
                "cannot replace `{}` ({}); verified binary saved at `{}`",
                pathToUtf8(current_executable), ec.message(), pathToUtf8(verified_binary)),
        };
    }
    std::filesystem::rename(staged, current_executable, ec);
    if (ec) {
        std::error_code rollback_ec;
        std::filesystem::rename(backup, current_executable, rollback_ec);
        std::filesystem::remove(staged, rollback_ec);
        return std::unexpected(
            std::format("failed moving new binary into place: {}", ec.message()));
    }
    std::error_code clean_ec;
    std::filesystem::remove(backup, clean_ec);
#else
    ::chmod(staged.c_str(), 0755);
    std::filesystem::rename(staged, current_executable, ec);
    if (ec) {
        std::error_code rm_ec;
        std::filesystem::remove(staged, rm_ec);
        return UpdateApplyResult{
            .applied = false,
            .restart_required = false,
            .launched_installer = false,
            .staged_path = verified_binary,
            .message = std::format(
                "cannot replace `{}` ({}); verified binary saved at `{}`",
                pathToUtf8(current_executable), ec.message(), pathToUtf8(verified_binary)),
        };
    }
#endif

    return UpdateApplyResult{
        .applied = true,
        .restart_required = false,
        .launched_installer = false,
        .staged_path = current_executable,
        .message = std::format("updated `{}`", pathToUtf8(current_executable)),
    };
}

std::expected<UpdateApplyResult, std::string> applyDesktopUpdate(
    const std::filesystem::path &verified_artifact,
    const std::filesystem::path &current_executable,
    const std::vector<std::string> &relaunch_args,
    bool relaunch) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(verified_artifact, ec)) {
        return std::unexpected("verified desktop update artifact does not exist");
    }

#if defined(_WIN32)
    (void)relaunch_args;
    const std::filesystem::path install_dir = current_executable.parent_path();
    const bool has_uninstaller =
        !install_dir.empty() && std::filesystem::is_regular_file(install_dir / "unins000.exe", ec);
    const std::wstring params =
        has_uninstaller ? L"/SP- /SILENT /NORESTART /CLOSEAPPLICATIONS" : L"";

    if (has_uninstaller && relaunch && !current_executable.empty()) {
        // Spawn a tiny detached helper so the installer waits until this process
        // releases literouter-desktop.exe, runs silently, and relaunches the app.
        const std::filesystem::path helper =
            verified_artifact.parent_path() / ("literouter-apply-" + hexId(6) + ".cmd");
        {
            std::ofstream out{helper, std::ios::binary | std::ios::trunc};
            if (out) {
                out << "@echo off\r\n"
                    << "setlocal\r\n"
                    << "set \"PID=%~1\"\r\n"
                    << "set \"SETUP=%~2\"\r\n"
                    << "set \"APP=%~3\"\r\n"
                    << "for /L %%i in (1,1,40) do (\r\n"
                    << "  tasklist /FI \"PID eq %PID%\" 2>NUL | find \"%PID%\" >NUL || goto run_setup\r\n"
                    << "  ping -n 2 127.0.0.1 >NUL\r\n"
                    << ")\r\n"
                    << ":run_setup\r\n"
                    << "\"%SETUP%\" /SP- /SILENT /NORESTART /CLOSEAPPLICATIONS\r\n"
                    << "if exist \"%APP%\" start \"\" \"%APP%\" --serve\r\n"
                    << "del \"%~f0\" >NUL 2>&1\r\n";
            }
        }
        if (std::filesystem::is_regular_file(helper, ec)) {
            const std::wstring cmdline =
                L"cmd.exe /c \"\"" + helper.wstring() + L"\" " +
                std::to_wstring(::GetCurrentProcessId()) + L" \"" +
                verified_artifact.wstring() + L"\" \"" + current_executable.wstring() + L"\"\"";
            std::wstring mutable_cmd = cmdline;
            STARTUPINFOW si{};
            si.cb = sizeof(si);
            PROCESS_INFORMATION pi{};
            if (::CreateProcessW(nullptr, mutable_cmd.data(), nullptr, nullptr, FALSE,
                                 CREATE_NO_WINDOW | DETACHED_PROCESS, nullptr, nullptr, &si, &pi)) {
                ::CloseHandle(pi.hThread);
                ::CloseHandle(pi.hProcess);
                return UpdateApplyResult{
                    .applied = true,
                    .restart_required = true,
                    .launched_installer = true,
                    .staged_path = verified_artifact,
                    .message = "Installer started; closing to apply update",
                };
            }
        }
    }

    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.lpVerb = L"open";
    sei.lpFile = verified_artifact.c_str();
    sei.lpParameters = params.empty() ? nullptr : params.c_str();
    sei.nShow = SW_SHOWNORMAL;
    if (!::ShellExecuteExW(&sei)) {
        return UpdateApplyResult{
            .applied = false,
            .restart_required = false,
            .launched_installer = false,
            .staged_path = verified_artifact,
            .message = std::format("cannot launch installer automatically; run `{}`",
                                   pathToUtf8(verified_artifact)),
        };
    }
    return UpdateApplyResult{
        .applied = true,
        .restart_required = true,
        .launched_installer = true,
        .staged_path = verified_artifact,
        .message = "Installer launched; closing literouter-desktop",
    };

#elif defined(__APPLE__)
    (void)relaunch_args;
    // Locate enclosing literouter.app bundle: <bundle>/Contents/MacOS/<exe>.
    std::filesystem::path bundle;
    if (!current_executable.empty()) {
        const auto macos_dir = current_executable.parent_path();
        const auto contents_dir = macos_dir.parent_path();
        const auto app_dir = contents_dir.parent_path();
        if (macos_dir.filename() == "MacOS" && contents_dir.filename() == "Contents" &&
            app_dir.extension() == ".app") {
            bundle = app_dir;
        }
    }
    if (bundle.empty()) {
        return UpdateApplyResult{
            .applied = false,
            .restart_required = false,
            .launched_installer = false,
            .staged_path = verified_artifact,
            .message = std::format(
                "current process is not running from a .app bundle; verified package saved at `{}`",
                pathToUtf8(verified_artifact)),
        };
    }

    const std::filesystem::path parent = bundle.parent_path();
    const std::filesystem::path staging = parent / (".literouter-update-" + hexId(6));
    std::filesystem::create_directories(staging, ec);
    if (ec) {
        return UpdateApplyResult{
            .applied = false,
            .restart_required = false,
            .launched_installer = false,
            .staged_path = verified_artifact,
            .message = std::format(
                "cannot write to `{}` ({}); verified package saved at `{}`",
                pathToUtf8(parent), ec.message(), pathToUtf8(verified_artifact)),
        };
    }

    if (!runCommandSync({"/usr/bin/ditto", "-x", "-k", pathToUtf8(verified_artifact),
                         pathToUtf8(staging)})) {
        std::filesystem::remove_all(staging, ec);
        return std::unexpected("failed to extract macOS .app update archive");
    }

    const std::filesystem::path extracted_app = staging / "literouter.app";
    if (!std::filesystem::is_regular_file(extracted_app / "Contents" / "MacOS" / "literouter",
                                          ec)) {
        std::filesystem::remove_all(staging, ec);
        return std::unexpected("extracted macOS archive does not contain a valid literouter.app");
    }

    const std::filesystem::path helper = parent / (".literouter-apply-" + hexId(6) + ".sh");
    {
        std::ofstream out{helper, std::ios::binary | std::ios::trunc};
        if (!out) {
            std::filesystem::remove_all(staging, ec);
            return std::unexpected("cannot write macOS update helper script");
        }
        out << "#!/bin/sh\n"
            << "set -eu\n"
            << "pid=\"$1\"\n"
            << "target=\"$2\"\n"
            << "incoming=\"$3\"\n"
            << "staging=\"$4\"\n"
            << "relaunch=\"$5\"\n"
            << "self=\"$0\"\n"
            << "i=0\n"
            << "while kill -0 \"$pid\" 2>/dev/null && [ \"$i\" -lt 150 ]; do\n"
            << "  sleep 0.2\n"
            << "  i=$((i + 1))\n"
            << "done\n"
            << "backup=\"${target}.prev.${pid}\"\n"
            << "rm -rf \"$backup\"\n"
            << "mv \"$target\" \"$backup\"\n"
            << "if ! mv \"$incoming\" \"$target\"; then\n"
            << "  mv \"$backup\" \"$target\" 2>/dev/null || true\n"
            << "  rm -rf \"$staging\" \"$self\"\n"
            << "  exit 1\n"
            << "fi\n"
            << "rm -rf \"$backup\" \"$staging\" \"$self\"\n"
            << "if [ \"$relaunch\" = \"1\" ]; then\n"
            << "  /usr/bin/open -a \"$target\" >/dev/null 2>&1 || true\n"
            << "fi\n";
    }
    ::chmod(helper.c_str(), 0700);

    if (!spawnDetachedSh(helper, {std::to_string(::getpid()), pathToUtf8(bundle),
                                  pathToUtf8(extracted_app), pathToUtf8(staging),
                                  relaunch ? "1" : "0"})) {
        std::filesystem::remove(helper, ec);
        std::filesystem::remove_all(staging, ec);
        return std::unexpected("failed to launch macOS update helper");
    }

    return UpdateApplyResult{
        .applied = true,
        .restart_required = true,
        .launched_installer = false,
        .staged_path = verified_artifact,
        .message = "Update staged; restarting literouter.app",
    };

#else
    // Linux staged package: <app_dir>/literouter-desktop + <app_dir>/lib/desktop/literouter-desktop.bin
    std::filesystem::path app_dir;
    if (!current_executable.empty()) {
        const auto parent = current_executable.parent_path();
        if (std::filesystem::is_regular_file(parent / "literouter-desktop", ec) &&
            std::filesystem::is_regular_file(parent / "lib" / "desktop" / "literouter-desktop.bin",
                                             ec)) {
            app_dir = parent;
        } else if (parent.filename() == "desktop" &&
                   parent.parent_path().filename() == "lib") {
            const auto root = parent.parent_path().parent_path();
            if (std::filesystem::is_regular_file(root / "literouter-desktop", ec) &&
                std::filesystem::is_regular_file(root / "lib" / "desktop" / "literouter-desktop.bin",
                                                 ec)) {
                app_dir = root;
            }
        }
    }

    if (app_dir.empty()) {
        return UpdateApplyResult{
            .applied = false,
            .restart_required = false,
            .launched_installer = false,
            .staged_path = verified_artifact,
            .message = std::format(
                "current process is not an installed Linux desktop package; verified archive saved at `{}`",
                pathToUtf8(verified_artifact)),
        };
    }

    const std::filesystem::path parent = app_dir.parent_path();
    const std::filesystem::path staging = parent / (".literouter-update-" + hexId(6));
    std::filesystem::create_directories(staging, ec);
    if (ec) {
        return UpdateApplyResult{
            .applied = false,
            .restart_required = false,
            .launched_installer = false,
            .staged_path = verified_artifact,
            .message = std::format(
                "cannot write to `{}` ({}); verified archive saved at `{}` — rerun install.sh with sudo",
                pathToUtf8(parent), ec.message(), pathToUtf8(verified_artifact)),
        };
    }

    if (!runCommandSync(
            {"tar", "-xzf", pathToUtf8(verified_artifact), "-C", pathToUtf8(staging)})) {
        std::filesystem::remove_all(staging, ec);
        return std::unexpected("failed to extract Linux desktop update archive");
    }

    std::filesystem::path extracted_root;
    if (std::filesystem::is_regular_file(staging / "literouter-desktop", ec) &&
        std::filesystem::is_regular_file(staging / "lib" / "desktop" / "literouter-desktop.bin",
                                         ec)) {
        extracted_root = staging;
    } else {
        for (const auto &entry : std::filesystem::directory_iterator(staging, ec)) {
            if (!entry.is_directory(ec)) {
                continue;
            }
            if (std::filesystem::is_regular_file(entry.path() / "literouter-desktop", ec) &&
                std::filesystem::is_regular_file(
                    entry.path() / "lib" / "desktop" / "literouter-desktop.bin", ec)) {
                extracted_root = entry.path();
                break;
            }
        }
    }
    if (extracted_root.empty()) {
        std::filesystem::remove_all(staging, ec);
        return std::unexpected(
            "extracted archive does not contain a valid literouter-desktop package");
    }

    // If installed under <prefix>/lib/literouter, also update sibling <prefix>/bin/literouter
    // when that directory is writable.
    std::string cli_target;
    if (app_dir.filename() == "literouter" && parent.filename() == "lib") {
        const auto bin_dir = parent.parent_path() / "bin";
        const auto candidate = bin_dir / "literouter";
        if (std::filesystem::exists(candidate, ec) && ::access(bin_dir.c_str(), W_OK) == 0) {
            cli_target = pathToUtf8(candidate);
        }
    }

    const std::filesystem::path helper = parent / (".literouter-apply-" + hexId(6) + ".sh");
    {
        std::ofstream out{helper, std::ios::binary | std::ios::trunc};
        if (!out) {
            std::filesystem::remove_all(staging, ec);
            return std::unexpected("cannot write Linux update helper script");
        }
        out << "#!/bin/sh\n"
            << "set -eu\n"
            << "pid=\"$1\"\n"
            << "target=\"$2\"\n"
            << "incoming=\"$3\"\n"
            << "staging=\"$4\"\n"
            << "cli_target=\"$5\"\n"
            << "relaunch=\"$6\"\n"
            << "shift 6\n"
            << "self=\"$0\"\n"
            << "i=0\n"
            << "while kill -0 \"$pid\" 2>/dev/null && [ \"$i\" -lt 150 ]; do\n"
            << "  sleep 0.2\n"
            << "  i=$((i + 1))\n"
            << "done\n"
            << "backup=\"${target}.prev.${pid}\"\n"
            << "rm -rf \"$backup\"\n"
            << "mv \"$target\" \"$backup\"\n"
            << "if ! mv \"$incoming\" \"$target\"; then\n"
            << "  mv \"$backup\" \"$target\" 2>/dev/null || true\n"
            << "  rm -rf \"$staging\" \"$self\"\n"
            << "  exit 1\n"
            << "fi\n"
            << "if [ -n \"$cli_target\" ] && [ -f \"$target/literouter\" ]; then\n"
            << "  tmp_cli=\"${cli_target}.new.${pid}\"\n"
            << "  if cp \"$target/literouter\" \"$tmp_cli\" 2>/dev/null; then\n"
            << "    chmod 0755 \"$tmp_cli\" 2>/dev/null || true\n"
            << "    mv \"$tmp_cli\" \"$cli_target\" 2>/dev/null || rm -f \"$tmp_cli\"\n"
            << "  fi\n"
            << "fi\n"
            << "rm -rf \"$backup\" \"$staging\" \"$self\"\n"
            << "if [ \"$relaunch\" = \"1\" ] && [ \"$#\" -gt 0 ]; then\n"
            << "  \"$@\" >/dev/null 2>&1 &\n"
            << "fi\n";
    }
    ::chmod(helper.c_str(), 0700);

    std::vector<std::string> helper_args{
        std::to_string(::getpid()),
        pathToUtf8(app_dir),
        pathToUtf8(extracted_root),
        pathToUtf8(staging),
        cli_target,
        relaunch ? "1" : "0",
    };
    if (relaunch) {
        helper_args.push_back(pathToUtf8(app_dir / "literouter-desktop"));
        for (const auto &arg : relaunch_args) {
            helper_args.push_back(arg);
        }
    }

    if (!spawnDetachedSh(helper, helper_args)) {
        std::filesystem::remove(helper, ec);
        std::filesystem::remove_all(staging, ec);
        return std::unexpected("failed to launch Linux update helper");
    }

    return UpdateApplyResult{
        .applied = true,
        .restart_required = true,
        .launched_installer = false,
        .staged_path = verified_artifact,
        .message = "Update staged; restarting literouter-desktop",
    };
#endif
}

} // namespace literouter
