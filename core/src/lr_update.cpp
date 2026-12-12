// Built-in release check, SHA-256 verified download, and safe platform-native
// self-update for both the standalone CLI and the desktop application.
module;

#include "lr_http.h"
#include <openssl/asn1.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/objects.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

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

module gale.core;

import std;
import nlohmann.json;

#include "lr_tls.h"
#include "lr_http_tls.h"

namespace gale {

namespace {

namespace h = httplib;
using json = nlohmann::json;

constexpr std::string_view kDefaultUpdateApi = "https://api.github.com/repos/YangQi0408/gale";
constexpr std::string_view kDefaultRepoWeb = "https://github.com/YangQi0408/gale";
constexpr std::string_view kDefaultRepoRaw = "https://raw.githubusercontent.com/YangQi0408/gale";
constexpr std::string_view kDefaultChannelsRef = "channels";
constexpr std::string_view kReleaseSigningPublicKeyB64 =
    "QFlmu6Z2yYxXT0wNkHigUaMoCGm0t+I3QfBqILlbDMs=";
constexpr int kMaxRedirects = 5;
constexpr std::uint64_t kMaxAssetBytes = 256ULL * 1024ULL * 1024ULL;
constexpr std::size_t kMaxMetadataBytes = 2ULL * 1024ULL * 1024ULL;
constexpr std::size_t kMaxReleaseNotesChars = 16384;

#if defined(__has_embed)
#  if __has_embed("attest_root.json")
#    define LR_HAS_ATTEST_ROOT 1
#  endif
#endif
#ifdef LR_HAS_ATTEST_ROOT
#  if defined(__clang__)
#    pragma clang diagnostic push
#    pragma clang diagnostic ignored "-Wc23-extensions"
#  endif
constexpr unsigned char kEmbeddedAttestRoot[] = {
#embed "attest_root.json"
};
#  if defined(__clang__)
#    pragma clang diagnostic pop
#  endif
std::string_view embeddedAttestRootJson() {
    return {reinterpret_cast<const char *>(kEmbeddedAttestRoot), sizeof(kEmbeddedAttestRoot)};
}
#else
std::string_view embeddedAttestRootJson() { return {}; }
#endif

std::expected<std::vector<unsigned char>, std::string> decodeBase64Strict(std::string_view input) {
    std::string clean;
    clean.reserve(input.size());
    for (char ch : input) {
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
            continue;
        }
        clean.push_back(ch);
    }
    if (clean.empty() || (clean.size() % 4) != 0) {
        return std::unexpected("invalid base64 length");
    }
    std::size_t padding = 0;
    if (!clean.empty() && clean.back() == '=') {
        ++padding;
        if (clean.size() >= 2 && clean[clean.size() - 2] == '=') {
            ++padding;
        }
    }
    std::vector<unsigned char> out((clean.size() / 4) * 3);
    const int decoded = EVP_DecodeBlock(
        out.data(), reinterpret_cast<const unsigned char *>(clean.data()),
        static_cast<int>(clean.size()));
    if (decoded < 0) {
        return std::unexpected("invalid base64 encoding");
    }
    const std::size_t actual = static_cast<std::size_t>(decoded) - padding;
    out.resize(actual);
    return out;
}

std::string extractFulcioExtensionString(X509 *cert, const char *oid_dotted) {
    if (cert == nullptr) {
        return {};
    }
    std::unique_ptr<ASN1_OBJECT, decltype(&ASN1_OBJECT_free)> obj{
        OBJ_txt2obj(oid_dotted, 1), ASN1_OBJECT_free};
    if (!obj) {
        return {};
    }
    const int idx = X509_get_ext_by_OBJ(cert, obj.get(), -1);
    if (idx < 0) {
        return {};
    }
    X509_EXTENSION *ext = X509_get_ext(cert, idx);
    if (ext == nullptr) {
        return {};
    }
    ASN1_OCTET_STRING *oct = X509_EXTENSION_get_data(ext);
    if (oct == nullptr || ASN1_STRING_length(oct) <= 0) {
        return {};
    }
    const unsigned char *data = ASN1_STRING_get0_data(oct);
    const int len = ASN1_STRING_length(oct);
    // Fulcio v2 extensions (1.3.6.1.4.1.57264.1.8+) wrap a DER UTF8String;
    // Fulcio v1 extensions (1.3.6.1.4.1.57264.1.1) store raw UTF-8 bytes.
    if (len >= 2 && data[0] == 0x0c) {
        const unsigned char *p = data;
        std::unique_ptr<ASN1_UTF8STRING, decltype(&ASN1_UTF8STRING_free)> utf8{
            d2i_ASN1_UTF8STRING(nullptr, &p, len), ASN1_UTF8STRING_free};
        if (utf8 && ASN1_STRING_get0_data(utf8.get()) != nullptr) {
            return {reinterpret_cast<const char *>(ASN1_STRING_get0_data(utf8.get())),
                    static_cast<std::size_t>(ASN1_STRING_length(utf8.get()))};
        }
    }
    return {reinterpret_cast<const char *>(data), static_cast<std::size_t>(len)};
}

std::vector<std::string> extractSanUris(X509 *cert) {
    std::vector<std::string> uris;
    if (cert == nullptr) {
        return uris;
    }
    std::unique_ptr<GENERAL_NAMES, decltype(&GENERAL_NAMES_free)> names{
        static_cast<GENERAL_NAMES *>(X509_get_ext_d2i(cert, NID_subject_alt_name, nullptr, nullptr)),
        GENERAL_NAMES_free};
    if (!names) {
        return uris;
    }
    const int count = sk_GENERAL_NAME_num(names.get());
    for (int i = 0; i < count; ++i) {
        const GENERAL_NAME *entry = sk_GENERAL_NAME_value(names.get(), i);
        if (entry != nullptr && entry->type == GEN_URI && entry->d.uniformResourceIdentifier != nullptr) {
            const unsigned char *ptr = ASN1_STRING_get0_data(entry->d.uniformResourceIdentifier);
            const int len = ASN1_STRING_length(entry->d.uniformResourceIdentifier);
            if (ptr != nullptr && len > 0) {
                uris.emplace_back(reinterpret_cast<const char *>(ptr), static_cast<std::size_t>(len));
            }
        }
    }
    return uris;
}

std::string regexEscape(std::string_view input) {
    std::string out;
    out.reserve(input.size() * 2);
    for (char ch : input) {
        switch (ch) {
        case '.': case '^': case '$': case '|': case '(': case ')':
        case '[': case ']': case '{': case '}': case '*': case '+': case '?': case '\\':
            out.push_back('\\');
            [[fallthrough]];
        default:
            out.push_back(ch);
        }
    }
    return out;
}

std::expected<void, std::string> verifySingleAttestationBundle(
    const json &bundle,
    std::string_view expected_sha256_hex,
    std::string_view expected_repo,
    std::string_view trusted_root_json) {
    if (!bundle.is_object()) {
        return std::unexpected("attestation bundle is not a JSON object");
    }

    // 1. Extract leaf certificate DER bytes.
    std::string cert_b64;
    if (const auto vm = bundle.find("verificationMaterial"); vm != bundle.end() && vm->is_object()) {
        if (const auto cert = vm->find("certificate"); cert != vm->end() && cert->is_object()) {
            if (const auto rb = cert->find("rawBytes"); rb != cert->end() && rb->is_string()) {
                cert_b64 = rb->get<std::string>();
            }
        }
        if (cert_b64.empty()) {
            if (const auto chain = vm->find("x509CertificateChain");
                chain != vm->end() && chain->is_object()) {
                if (const auto certs = chain->find("certificates");
                    certs != chain->end() && certs->is_array() && !certs->empty() &&
                    (*certs)[0].is_object()) {
                    if (const auto rb = (*certs)[0].find("rawBytes");
                        rb != (*certs)[0].end() && rb->is_string()) {
                        cert_b64 = rb->get<std::string>();
                    }
                }
            }
        }
    }
    if (cert_b64.empty()) {
        return std::unexpected("attestation bundle missing signing certificate");
    }
    auto cert_der = decodeBase64Strict(cert_b64);
    if (!cert_der) {
        return std::unexpected("attestation certificate base64 decode failed");
    }
    const unsigned char *leaf_ptr = cert_der->data();
    std::unique_ptr<X509, decltype(&X509_free)> leaf{
        d2i_X509(nullptr, &leaf_ptr, static_cast<long>(cert_der->size())), X509_free};
    if (!leaf) {
        return std::unexpected("attestation certificate X.509 parse failed");
    }

    // 2. Build X509_STORE from trusted root (supports single JSON or NDJSON).
    const std::string_view root_src =
        trusted_root_json.empty() ? embeddedAttestRootJson() : trusted_root_json;
    if (root_src.empty()) {
        return std::unexpected("no Sigstore trusted root available");
    }

    struct X509StackDeleter {
        void operator()(STACK_OF(X509) *s) const { sk_X509_free(s); }
    };
    std::unique_ptr<X509_STORE, decltype(&X509_STORE_free)> store{X509_STORE_new(), X509_STORE_free};
    std::unique_ptr<STACK_OF(X509), X509StackDeleter> intermediates{sk_X509_new_null()};
    std::vector<std::unique_ptr<X509, decltype(&X509_free)>> owned_intermediates;
    if (!store || !intermediates) {
        return std::unexpected("cannot allocate OpenSSL X509_STORE");
    }
    // Fulcio certificates are short-lived (10 min); validity is bound to signing time.
    X509_STORE_set_flags(store.get(), X509_V_FLAG_NO_CHECK_TIME);

    int loaded_roots = 0;
    auto loadRootDoc = [&](const json &doc) {
        const auto cas = doc.find("certificateAuthorities");
        if (cas == doc.end() || !cas->is_array()) {
            return;
        }
        for (const auto &ca : *cas) {
            if (!ca.is_object()) continue;
            const auto cc = ca.find("certChain");
            if (cc == ca.end() || !cc->is_object()) continue;
            const auto certs = cc->find("certificates");
            if (certs == cc->end() || !certs->is_array()) continue;
            for (const auto &c : *certs) {
                if (!c.is_object()) continue;
                const auto rb = c.find("rawBytes");
                if (rb == c.end() || !rb->is_string()) continue;
                auto der = decodeBase64Strict(rb->get<std::string>());
                if (!der) continue;
                const unsigned char *p = der->data();
                std::unique_ptr<X509, decltype(&X509_free)> x{
                    d2i_X509(nullptr, &p, static_cast<long>(der->size())), X509_free};
                if (!x) continue;
                if (X509_check_issued(x.get(), x.get()) == X509_V_OK) {
                    if (X509_STORE_add_cert(store.get(), x.get()) == 1) {
                        ++loaded_roots;
                    }
                } else {
                    sk_X509_push(intermediates.get(), x.get());
                    owned_intermediates.push_back(std::move(x));
                }
            }
        }
    };

    const json whole = json::parse(root_src, nullptr, false);
    if (!whole.is_discarded() && whole.is_object()) {
        loadRootDoc(whole);
    } else {
        std::size_t pos = 0;
        while (pos < root_src.size()) {
            const std::size_t nl = root_src.find('\n', pos);
            const std::string_view line =
                nl == std::string_view::npos ? root_src.substr(pos) : root_src.substr(pos, nl - pos);
            if (!trim(line).empty()) {
                const json item = json::parse(line, nullptr, false);
                if (!item.is_discarded() && item.is_object()) {
                    loadRootDoc(item);
                }
            }
            if (nl == std::string_view::npos) break;
            pos = nl + 1;
        }
    }
    if (loaded_roots == 0) {
        return std::unexpected("Sigstore trusted root contained no root CA certificates");
    }

    std::unique_ptr<X509_STORE_CTX, decltype(&X509_STORE_CTX_free)> sctx{
        X509_STORE_CTX_new(), X509_STORE_CTX_free};
    if (!sctx || X509_STORE_CTX_init(sctx.get(), store.get(), leaf.get(), intermediates.get()) != 1) {
        return std::unexpected("cannot initialize X.509 verification context");
    }
    if (X509_verify_cert(sctx.get()) != 1) {
        const int err = X509_STORE_CTX_get_error(sctx.get());
        return std::unexpected(
            std::format("attestation certificate chain verification failed: {}",
                        X509_verify_cert_error_string(err)));
    }

    // 3. Verify Fulcio OIDC issuer & GitHub Actions workflow SAN identity.
    std::string issuer = extractFulcioExtensionString(leaf.get(), "1.3.6.1.4.1.57264.1.8");
    if (issuer.empty()) {
        issuer = extractFulcioExtensionString(leaf.get(), "1.3.6.1.4.1.57264.1.1");
    }
    if (issuer != "https://token.actions.githubusercontent.com") {
        return std::unexpected(
            std::format("attestation OIDC issuer mismatch: got \"{}\"", issuer));
    }

    const std::string src_repo = extractFulcioExtensionString(leaf.get(), "1.3.6.1.4.1.57264.1.12");
    const std::string expected_repo_uri = std::format("https://github.com/{}", expected_repo);
    if (!src_repo.empty() && src_repo != expected_repo_uri) {
        return std::unexpected(
            std::format("attestation source repository mismatch: got \"{}\"", src_repo));
    }

    const std::regex san_pattern(
        std::format("^https://github\\.com/{}/\\.github/workflows/release\\.yml@refs/(heads/main|tags/v[0-9A-Za-z.+-]+)$",
                    regexEscape(expected_repo)));
    const auto uris = extractSanUris(leaf.get());
    bool san_matched = false;
    for (const auto &uri : uris) {
        if (std::regex_match(uri, san_pattern)) {
            san_matched = true;
            break;
        }
    }
    if (!san_matched) {
        return std::unexpected("attestation certificate SAN did not match release.yml workflow");
    }

    // 4. Verify DSSE envelope signature using leaf public key.
    const auto dsse = bundle.find("dsseEnvelope");
    if (dsse == bundle.end() || !dsse->is_object()) {
        return std::unexpected("attestation bundle missing dsseEnvelope");
    }
    const auto pt_it = dsse->find("payloadType");
    const auto pl_it = dsse->find("payload");
    const auto sigs_it = dsse->find("signatures");
    if (pt_it == dsse->end() || !pt_it->is_string() || pl_it == dsse->end() || !pl_it->is_string() ||
        sigs_it == dsse->end() || !sigs_it->is_array() || sigs_it->empty()) {
        return std::unexpected("attestation dsseEnvelope is incomplete");
    }
    const std::string payload_type = pt_it->get<std::string>();
    auto payload_bytes = decodeBase64Strict(pl_it->get<std::string>());
    if (!payload_bytes) {
        return std::unexpected("attestation DSSE payload base64 decode failed");
    }
    const std::string pae = std::format(
        "DSSEv1 {} {} {} ", payload_type.size(), payload_type, payload_bytes->size()) +
        std::string(reinterpret_cast<const char *>(payload_bytes->data()), payload_bytes->size());

    EVP_PKEY *leaf_key = X509_get0_pubkey(leaf.get());
    if (leaf_key == nullptr) {
        return std::unexpected("attestation certificate has no public key");
    }
    const int key_id = EVP_PKEY_base_id(leaf_key);
    const EVP_MD *md_alg = (key_id == EVP_PKEY_ED25519 || key_id == EVP_PKEY_ED448) ? nullptr : EVP_sha256();

    bool dsse_sig_ok = false;
    for (const auto &sig_entry : *sigs_it) {
        if (!sig_entry.is_object()) continue;
        const auto s_it = sig_entry.find("sig");
        if (s_it == sig_entry.end() || !s_it->is_string()) continue;
        auto sig_bytes = decodeBase64Strict(s_it->get<std::string>());
        if (!sig_bytes) continue;
        std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> vctx{
            EVP_MD_CTX_new(), EVP_MD_CTX_free};
        if (!vctx) continue;
        if (EVP_DigestVerifyInit(vctx.get(), nullptr, md_alg, nullptr, leaf_key) == 1 &&
            EVP_DigestVerify(vctx.get(), sig_bytes->data(), sig_bytes->size(),
                             reinterpret_cast<const unsigned char *>(pae.data()), pae.size()) == 1) {
            dsse_sig_ok = true;
            break;
        }
    }
    if (!dsse_sig_ok) {
        return std::unexpected("attestation DSSE signature verification failed");
    }

    // 5. Verify in-toto statement subject digest matches expected SHA-256.
    const std::string_view payload_view{
        reinterpret_cast<const char *>(payload_bytes->data()), payload_bytes->size()};
    const json stmt = json::parse(payload_view, nullptr, false);
    if (stmt.is_discarded() || !stmt.is_object()) {
        return std::unexpected("attestation DSSE payload is not valid JSON");
    }
    const auto type_it = stmt.find("_type");
    if (type_it == stmt.end() || !type_it->is_string() ||
        !startsWith(type_it->get<std::string>(), "https://in-toto.io/Statement/")) {
        return std::unexpected("attestation payload is not an in-toto Statement");
    }
    const std::string want_hex = toLower(trim(expected_sha256_hex));
    const auto subj_it = stmt.find("subject");
    if (subj_it == stmt.end() || !subj_it->is_array()) {
        return std::unexpected("attestation statement has no subjects");
    }
    for (const auto &subj : *subj_it) {
        if (!subj.is_object()) continue;
        const auto dig_it = subj.find("digest");
        if (dig_it == subj.end() || !dig_it->is_object()) continue;
        const auto sha_it = dig_it->find("sha256");
        if (sha_it != dig_it->end() && sha_it->is_string() &&
            toLower(trim(sha_it->get<std::string>())) == want_hex) {
            return {};
        }
    }
    return std::unexpected("attestation statement does not cover the downloaded SHA-256 digest");
}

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
    if (const char *raw = std::getenv(name); raw != nullptr) {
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
            return std::format("gale-{}-linux-x86_64.tar.gz", vtag);
        }
        if (platform == "macos-arm64") {
            return std::format("gale-{}-macos-arm64-app.zip", vtag);
        }
        if (platform == "windows-x86_64") {
            return std::format("gale-{}-windows-x86_64-setup.exe", vtag);
        }
        return {};
    }
    if (platform == "linux-x86_64") {
        return std::format("gale-{}-linux-x86_64", vtag);
    }
    if (platform == "macos-arm64") {
        return std::format("gale-{}-macos-arm64", vtag);
    }
    if (platform == "windows-x86_64") {
        return std::format("gale-{}-windows-x86_64.exe", vtag);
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

std::expected<void, std::string> verifyEd25519Signature(std::string_view message,
                                                        std::string_view signature_b64,
                                                        std::string_view public_key_b64) {
    auto pub = decodeBase64Strict(public_key_b64);
    if (!pub || pub->size() != 32) {
        return std::unexpected("invalid Ed25519 public key");
    }
    auto sig = decodeBase64Strict(signature_b64);
    if (!sig || sig->size() != 64) {
        return std::unexpected("invalid Ed25519 signature");
    }
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key{
        EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, nullptr, pub->data(), pub->size()),
        EVP_PKEY_free};
    if (!key) {
        return std::unexpected("cannot load Ed25519 public key");
    }
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx{
        EVP_MD_CTX_new(), EVP_MD_CTX_free};
    if (!ctx || EVP_DigestVerifyInit(ctx.get(), nullptr, nullptr, nullptr, key.get()) != 1) {
        return std::unexpected("cannot initialize Ed25519 verifier");
    }
    if (EVP_DigestVerify(ctx.get(), sig->data(), sig->size(),
                         reinterpret_cast<const unsigned char *>(message.data()),
                         message.size()) != 1) {
        return std::unexpected("Ed25519 signature verification failed");
    }
    return {};
}

std::expected<std::string, std::string> lookupSha256Sums(std::string_view sums_text,
                                                         std::string_view asset_name) {
    if (asset_name.empty() || !isSafeFilename(asset_name)) {
        return std::unexpected("invalid asset filename for SHA256SUMS lookup");
    }
    std::size_t pos = 0;
    while (pos < sums_text.size()) {
        const std::size_t nl = sums_text.find('\n', pos);
        std::string_view line =
            nl == std::string_view::npos ? sums_text.substr(pos) : sums_text.substr(pos, nl - pos);
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }
        const std::string trimmed = trim(line);
        if (!trimmed.empty()) {
            const std::size_t sep = trimmed.find_first_of(" \t");
            if (sep != std::string::npos) {
                const std::string_view digest_tok = std::string_view{trimmed}.substr(0, sep);
                std::string name_tok = trim(std::string_view{trimmed}.substr(sep + 1));
                if (!name_tok.empty() && name_tok.front() == '*') {
                    name_tok.erase(name_tok.begin());
                }
                if (name_tok == asset_name) {
                    return parseSha256ChecksumText(digest_tok);
                }
            }
        }
        if (nl == std::string_view::npos) break;
        pos = nl + 1;
    }
    return std::unexpected(std::format("`{}` not listed in SHA256SUMS", asset_name));
}

std::expected<void, std::string> verifyBuildAttestationBundle(
    std::string_view bundle_json,
    std::string_view expected_sha256_hex,
    std::string_view expected_repo,
    std::string_view trusted_root_json) {
    const json doc = json::parse(bundle_json, nullptr, false);
    if (doc.is_discarded() || !doc.is_object()) {
        return std::unexpected("invalid attestation JSON");
    }
    if (const auto arr = doc.find("attestations"); arr != doc.end() && arr->is_array()) {
        if (arr->empty()) {
            return std::unexpected("no build attestations found for this artifact");
        }
        std::string last_err = "attestation verification failed";
        for (const auto &entry : *arr) {
            if (!entry.is_object()) continue;
            const auto b = entry.find("bundle");
            if (b == entry.end() || !b->is_object()) continue;
            if (auto res = verifySingleAttestationBundle(*b, expected_sha256_hex, expected_repo,
                                                         trusted_root_json)) {
                return {};
            } else {
                last_err = res.error();
            }
        }
        return std::unexpected(last_err);
    }
    return verifySingleAttestationBundle(doc, expected_sha256_hex, expected_repo, trusted_root_json);
}

std::expected<std::string, std::string> fetchChannelPick(const UpdateCheckOptions &options,
                                                         std::string_view channel,
                                                         std::string_view api_base) {
    std::vector<std::pair<std::string, std::string>> tries;
    const std::string filename = std::format("{}.json", channel);
    if (!options.channels_base.empty()) {
        const std::string base = trimTrailingSlash(options.channels_base);
        tries.emplace_back(std::format("{}/{}", base, filename), "application/json");
    } else {
        // 1. GitHub API contents endpoint on `channels` branch (when allowed)
        tries.emplace_back(
            std::format("{}/contents/{}?ref={}", api_base, filename, kDefaultChannelsRef),
            "application/vnd.github.raw");
        // 2. Raw / jsDelivr (respecting china_mirror)
        const std::string raw_url =
            std::format("{}/{}/{}", kDefaultRepoRaw, kDefaultChannelsRef, filename);
        if (options.source == "github") {
            const std::string u =
                options.mirror.empty() ? raw_url : applyMirrorPrefix(options.mirror, raw_url);
            tries.emplace_back(u, "application/json");
        } else {
            for (const auto &u : resolveSourceUrls(raw_url, options.china_mirror)) {
                tries.emplace_back(u, "application/json");
            }
        }
    }

    std::string last_err = "cannot fetch channel release pick";
    for (const auto &[url, accept] : tries) {
        auto raw = fetchText(url, accept, options.timeout_sec);
        if (!raw) {
            last_err = raw.error();
            continue;
        }
        const json doc = json::parse(*raw, nullptr, false);
        if (doc.is_discarded() || !doc.is_object()) {
            last_err = "channel pick is not valid JSON";
            continue;
        }
        std::string version = trim(jsonString(doc, "version"));
        if (!version.empty() && (version.front() == 'v' || version.front() == 'V')) {
            version.erase(version.begin());
        }
        if (!parseSemVer(version).valid) {
            last_err = std::format("channel pick named invalid version \"{}\"", version);
            continue;
        }
        return "v" + version;
    }
    return std::unexpected(std::format("the {} channel release pick failed: {}", channel, last_err));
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
    const std::string channel = options.channel.empty() ? "every" : toLower(trim(options.channel));
    if (channel != "every" && channel != "stable" && channel != "daily") {
        return std::unexpected(
            std::format("unsupported update channel \"{}\"; expected every, stable, or daily",
                        options.channel));
    }

    const bool using_default_api =
        options.api_base.empty() && envString("GALE_UPDATE_API").empty();
    std::string api_base = options.api_base;
    if (api_base.empty()) {
        api_base = envString("GALE_UPDATE_API");
    }
    if (api_base.empty()) {
        api_base = std::string{kDefaultUpdateApi};
    }
    api_base = trimTrailingSlash(std::move(api_base));

    std::string release_base = options.release_base;
    if (release_base.empty()) {
        release_base = envString("GALE_RELEASE_BASE");
    }
    if (!release_base.empty()) {
        release_base = trimTrailingSlash(std::move(release_base));
    }

    const std::string pubkey_b64 = options.signing_public_key_b64.empty()
                                       ? std::string{kReleaseSigningPublicKeyB64}
                                       : options.signing_public_key_b64;

    std::string explicit_tag;
    std::string endpoint;
    if (!options.target_version.empty()) {
        explicit_tag = options.target_version;
        if (!explicit_tag.empty() && explicit_tag.front() != 'v' && explicit_tag.front() != 'V') {
            explicit_tag = "v" + explicit_tag;
        }
        endpoint = api_base + "/releases/tags/" + explicit_tag;
    } else if (channel != "every") {
        auto picked = fetchChannelPick(options, channel, api_base);
        if (!picked) {
            return std::unexpected(picked.error());
        }
        explicit_tag = std::move(*picked);
        endpoint = api_base + "/releases/tags/" + explicit_tag;
    } else {
        endpoint = api_base + "/releases/latest";
    }

    auto verifySignedSumsIfPresent = [&](UpdateInfo &info, const std::string &sums_url,
                                         const std::string &sig_url) -> std::expected<void, std::string> {
        if (sums_url.empty() || sig_url.empty() || info.asset.name.empty()) {
            return {};
        }
        auto sums_text = fetchText(sums_url, "text/plain", options.timeout_sec);
        auto sig_text = fetchText(sig_url, "text/plain", options.timeout_sec);
        if (!sums_text || !sig_text) {
            // Older releases before signing was enabled may not carry SHA256SUMS.sig.
            // Only an explicit 404 may be tolerated; timeouts, TLS errors, 403 and 5xx
            // must fail so a transient network error cannot silently downgrade a
            // signed release to an unverified download.
            const bool missing_sums = !sums_text &&
                                      sums_text.error().find("HTTP 404") != std::string::npos;
            const bool missing_sig = !sig_text &&
                                     sig_text.error().find("HTTP 404") != std::string::npos;
            if (missing_sums || missing_sig) {
                return {};
            }
            return std::unexpected(std::format(
                "cannot fetch release signature metadata: {}",
                !sums_text ? sums_text.error() : sig_text.error()));
        }
        if (auto verified = verifyEd25519Signature(*sums_text, *sig_text, pubkey_b64); !verified) {
            return std::unexpected(
                std::format("release SHA256SUMS signature check failed: {}", verified.error()));
        }
        auto expected_sha = lookupSha256Sums(*sums_text, info.asset.name);
        if (!expected_sha) {
            return std::unexpected(expected_sha.error());
        }
        info.asset.sha256 = std::move(*expected_sha);
        info.signature_verified = true;
        return {};
    };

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
        // has no API quota and still downloads + verifies SHA256SUMS.sig or .sha256.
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
        info.channel = channel;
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
            if (auto sig_res = verifySignedSumsIfPresent(
                    info, dl_base + "/SHA256SUMS", dl_base + "/SHA256SUMS.sig");
                !sig_res) {
                return std::unexpected(sig_res.error());
            }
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
    info.channel = channel;
    info.latest_version =
        (!tag.empty() && (tag.front() == 'v' || tag.front() == 'V')) ? tag.substr(1) : tag;
    info.release_url = jsonString(doc, "html_url");
    info.published_at = jsonString(doc, "published_at");
    info.release_notes = truncateUtf8(jsonString(doc, "body"), kMaxReleaseNotesChars);
    info.platform = currentUpdatePlatform();
    info.update_available = compareVersions(info.latest_version, info.current_version) > 0;

    const std::string wanted = expectedUpdateAssetName(info.tag, info.platform, options.kind);
    const std::string wanted_sha = wanted.empty() ? std::string{} : (wanted + ".sha256");
    std::string sums_url;
    std::string sig_url;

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
                    info.asset.api_url = jsonString(item, "url");
                    info.asset.size = jsonUint64(item, "size");
                    if (const std::string digest = jsonString(item, "digest"); !digest.empty()) {
                        if (auto parsed_digest = parseSha256ChecksumText(digest)) {
                            info.asset.sha256 = std::move(*parsed_digest);
                        }
                    }
                } else if (name == wanted_sha) {
                    info.asset.sha256_url = jsonString(item, "browser_download_url");
                } else if (name == "SHA256SUMS") {
                    sums_url = jsonString(item, "browser_download_url");
                } else if (name == "SHA256SUMS.sig") {
                    sig_url = jsonString(item, "browser_download_url");
                }
            }
        }
        if (!release_base.empty()) {
            info.asset_available = true;
            info.asset.name = wanted;
            info.asset.download_url = std::format("{}/{}", release_base, wanted);
            info.asset.sha256_url = std::format("{}/{}", release_base, wanted_sha);
            sums_url = std::format("{}/SHA256SUMS", release_base);
            sig_url = std::format("{}/SHA256SUMS.sig", release_base);
        }
        if (auto sig_res = verifySignedSumsIfPresent(info, sums_url, sig_url); !sig_res) {
            return std::unexpected(sig_res.error());
        }
    }

    return info;
}

std::expected<UpdateDownloadResult, std::string> downloadAndVerifyUpdate(
    const UpdateInfo &info,
    const std::filesystem::path &destination_dir,
    std::function<void(std::uint64_t downloaded, std::uint64_t total)> progress,
    int timeout_sec,
    std::string_view mirror_prefix,
    std::string_view attestation_api_base) {
    if (!info.asset_available || info.asset.download_url.empty() ||
        !isSafeFilename(info.asset.name)) {
        return std::unexpected(
            std::format("no release asset available for platform `{}`", info.platform));
    }
    if (!mirror_prefix.empty()) {
        if (auto valid = validateUpdateMirror(mirror_prefix); !valid) {
            return std::unexpected(valid.error());
        }
    }

    std::string expected_sha = info.asset.sha256;
    if (!expected_sha.empty()) {
        auto normalized = parseSha256ChecksumText(expected_sha);
        if (!normalized) {
            return std::unexpected("release metadata carried an invalid SHA-256 digest");
        }
        expected_sha = std::move(*normalized);
    }

    if (!info.signature_verified && !info.asset.sha256_url.empty()) {
        auto sha_text = fetchText(info.asset.sha256_url, "text/plain", std::min(timeout_sec, 30));
        if (!sha_text) {
            // A failed cross-check fetch must fail: skipping it silently would let a
            // transient error downgrade the verification to the API digest alone.
            return std::unexpected(
                std::format("cannot fetch SHA-256 checksum: {}", sha_text.error()));
        }
        {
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

    const std::string primary_url =
        mirror_prefix.empty() ? info.asset.download_url
                              : applyMirrorPrefix(mirror_prefix, info.asset.download_url);
    const bool used_mirror = primary_url != info.asset.download_url;

    auto downloaded = downloadFileStreaming(primary_url, temp_path, progress, timeout_sec);
    if (!downloaded) {
        // When github.com returns 502/503/504 on a direct download (not via user
        // mirror), fall back to GitHub's API asset endpoint with Accept: octet-stream.
        const bool busy_gateway =
            downloaded.error().find("HTTP 502") != std::string::npos ||
            downloaded.error().find("HTTP 503") != std::string::npos ||
            downloaded.error().find("HTTP 504") != std::string::npos;
        if (!used_mirror && busy_gateway && !info.asset.api_url.empty()) {
            downloaded =
                downloadFileStreaming(info.asset.api_url, temp_path, progress, timeout_sec);
        }
        if (!downloaded) {
            if (used_mirror) {
                return std::unexpected(
                    std::format("through mirror {}: {}", trim(mirror_prefix), downloaded.error()));
            }
            return std::unexpected(downloaded.error());
        }
    }

    if (downloaded->sha256 != expected_sha) {
        std::filesystem::remove(temp_path, ec);
        if (used_mirror) {
            return std::unexpected(
                std::format("through mirror {}: SHA-256 checksum mismatch for `{}` (expected {}, got {})",
                            trim(mirror_prefix), info.asset.name, expected_sha, downloaded->sha256));
        }
        return std::unexpected(
            std::format("SHA-256 checksum mismatch for `{}` (expected {}, got {})",
                        info.asset.name, expected_sha, downloaded->sha256));
    }

    // Optional second-layer verification: GitHub SLSA Build Attestation.
    // - Verified when signature_verified is true (or an explicit attestation_api_base is provided).
    // - Invalid bundle or HTTP 404 is a hard refusal (file is deleted).
    // - Network error / 403 / 429 / 5xx leaves attestation_verified = false with a note so
    //   a GitHub API outage never blocks an Ed25519 + SHA-256 verified update.
    bool attestation_verified = false;
    std::string attestation_note;
    std::string attest_base = trimTrailingSlash(std::string{attestation_api_base});
    if (attest_base.empty() && info.signature_verified &&
        startsWith(info.asset.download_url, "https://github.com/YangQi0408/gale/")) {
        attest_base = std::string{kDefaultUpdateApi};
    }
    if (!attest_base.empty()) {
        const std::string attest_url =
            std::format("{}/attestations/sha256:{}", attest_base, expected_sha);
        auto attest_raw = fetchText(attest_url, "application/vnd.github+json", std::min(timeout_sec, 20));
        if (!attest_raw) {
            if (attest_raw.error().find("HTTP 404") != std::string::npos) {
                std::filesystem::remove(temp_path, ec);
                return std::unexpected(
                    "GitHub reported no build attestation for this release artifact (HTTP 404)");
            }
            attestation_note = std::format("attestation unavailable ({})", attest_raw.error());
        } else {
            auto verified = verifyBuildAttestationBundle(*attest_raw, expected_sha);
            if (!verified) {
                std::filesystem::remove(temp_path, ec);
                return std::unexpected(
                    std::format("build attestation verification failed: {}", verified.error()));
            }
            attestation_verified = true;
        }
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
        .signature_verified = info.signature_verified,
        .attestation_verified = attestation_verified,
        .attestation_note = std::move(attestation_note),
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

    const std::filesystem::path staged = dir / (".gale.update." + hexId(6));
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
    // Apply the mode after the rename: a strict umask (e.g. 077) can strip the
    // execute bits from the newly created destination.
    ::chmod(current_executable.c_str(), 0755);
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
    const std::filesystem::path install_dir = current_executable.parent_path();
    const bool has_uninstaller =
        !install_dir.empty() && std::filesystem::is_regular_file(install_dir / "unins000.exe", ec);
    const std::wstring params =
        has_uninstaller ? L"/SP- /SILENT /NORESTART /CLOSEAPPLICATIONS" : L"";

    if (has_uninstaller && relaunch && !current_executable.empty()) {
        // Spawn a tiny detached helper so the installer waits until this process
        // releases gale-desktop.exe, runs silently, and relaunches the app.
        const std::filesystem::path helper =
            verified_artifact.parent_path() / ("gale-apply-" + hexId(6) + ".cmd");
        {
            std::ofstream out{helper, std::ios::binary | std::ios::trunc};
            if (out) {
                out << "@echo off\r\n"
                    << "setlocal\r\n"
                    << "set \"PID=%~1\"\r\n"
                    << "set \"SETUP=%~2\"\r\n"
                    << "set \"APP=%~3\"\r\n"
                    << "shift 3\r\n"
                    << "set \"APPARGS=\"\r\n"
                    << ":collect_args\r\n"
                    << "if \"%~1\"==\"\" goto args_done\r\n"
                    << "set APPARGS=%APPARGS% \"%~1\"\r\n"
                    << "shift\r\n"
                    << "goto collect_args\r\n"
                    << ":args_done\r\n"
                    << "for /L %%i in (1,1,40) do (\r\n"
                    << "  tasklist /FI \"PID eq %PID%\" 2>NUL | find \"%PID%\" >NUL || goto run_setup\r\n"
                    << "  ping -n 2 127.0.0.1 >NUL\r\n"
                    << ")\r\n"
                    << ":run_setup\r\n"
                    << "\"%SETUP%\" /SP- /SILENT /NORESTART /CLOSEAPPLICATIONS\r\n"
                    << "if exist \"%APP%\" start \"\" \"%APP%\" %APPARGS%\r\n"
                    << "del \"%~f0\" >NUL 2>&1\r\n";
            }
        }
        if (std::filesystem::is_regular_file(helper, ec)) {
            std::wstring extra_args;
            for (const auto &arg : relaunch_args) {
                extra_args += L" \"" + std::wstring(arg.begin(), arg.end()) + L"\"";
            }
            const std::wstring cmdline =
                L"cmd.exe /c \"\"" + helper.wstring() + L"\" " +
                std::to_wstring(::GetCurrentProcessId()) + L" \"" +
                verified_artifact.wstring() + L"\" \"" + current_executable.wstring() + L"\"" +
                extra_args + L"\"";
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
        .message = "Installer launched; closing gale-desktop",
    };

#elif defined(__APPLE__)
    // Locate enclosing gale.app bundle: <bundle>/Contents/MacOS/<exe>.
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
    const std::filesystem::path staging = parent / (".gale-update-" + hexId(6));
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

    const std::filesystem::path extracted_app = staging / "gale.app";
    if (!std::filesystem::is_regular_file(extracted_app / "Contents" / "MacOS" / "gale",
                                          ec)) {
        std::filesystem::remove_all(staging, ec);
        return std::unexpected("extracted macOS archive does not contain a valid gale.app");
    }

    const std::filesystem::path helper = parent / (".gale-apply-" + hexId(6) + ".sh");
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
            << "shift 5\n"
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
            << "  /usr/bin/open -a \"$target\" --args \"$@\" >/dev/null 2>&1 || true\n"
            << "fi\n";
    }
    ::chmod(helper.c_str(), 0700);

    std::vector<std::string> macHelperArgs{std::to_string(::getpid()), pathToUtf8(bundle),
                                          pathToUtf8(extracted_app), pathToUtf8(staging),
                                          relaunch ? "1" : "0"};
    for (const auto &arg : relaunch_args) {
        macHelperArgs.push_back(arg);
    }

    if (!spawnDetachedSh(helper, macHelperArgs)) {
        std::filesystem::remove(helper, ec);
        std::filesystem::remove_all(staging, ec);
        return std::unexpected("failed to launch macOS update helper");
    }

    return UpdateApplyResult{
        .applied = true,
        .restart_required = true,
        .launched_installer = false,
        .staged_path = verified_artifact,
        .message = "Update staged; restarting gale.app",
    };

#else
    // Linux staged package: <app_dir>/gale-desktop + <app_dir>/lib/desktop/gale-desktop.bin
    std::filesystem::path app_dir;
    if (!current_executable.empty()) {
        const auto parent = current_executable.parent_path();
        if (std::filesystem::is_regular_file(parent / "gale-desktop", ec) &&
            std::filesystem::is_regular_file(parent / "lib" / "desktop" / "gale-desktop.bin",
                                             ec)) {
            app_dir = parent;
        } else if (parent.filename() == "desktop" &&
                   parent.parent_path().filename() == "lib") {
            const auto root = parent.parent_path().parent_path();
            if (std::filesystem::is_regular_file(root / "gale-desktop", ec) &&
                std::filesystem::is_regular_file(root / "lib" / "desktop" / "gale-desktop.bin",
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
    const std::filesystem::path staging = parent / (".gale-update-" + hexId(6));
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
    if (std::filesystem::is_regular_file(staging / "gale-desktop", ec) &&
        std::filesystem::is_regular_file(staging / "lib" / "desktop" / "gale-desktop.bin",
                                         ec)) {
        extracted_root = staging;
    } else {
        for (const auto &entry : std::filesystem::directory_iterator(staging, ec)) {
            if (!entry.is_directory(ec)) {
                continue;
            }
            if (std::filesystem::is_regular_file(entry.path() / "gale-desktop", ec) &&
                std::filesystem::is_regular_file(
                    entry.path() / "lib" / "desktop" / "gale-desktop.bin", ec)) {
                extracted_root = entry.path();
                break;
            }
        }
    }
    if (extracted_root.empty()) {
        std::filesystem::remove_all(staging, ec);
        return std::unexpected(
            "extracted archive does not contain a valid gale-desktop package");
    }

    // If installed under <prefix>/lib/gale, also update sibling <prefix>/bin/gale
    // when that directory is writable.
    std::string cli_target;
    if (app_dir.filename() == "gale" && parent.filename() == "lib") {
        const auto bin_dir = parent.parent_path() / "bin";
        const auto candidate = bin_dir / "gale";
        if (std::filesystem::exists(candidate, ec) && ::access(bin_dir.c_str(), W_OK) == 0) {
            cli_target = pathToUtf8(candidate);
        }
    }

    const std::filesystem::path helper = parent / (".gale-apply-" + hexId(6) + ".sh");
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
            << "if [ -n \"$cli_target\" ] && [ -f \"$target/gale\" ]; then\n"
            << "  tmp_cli=\"${cli_target}.new.${pid}\"\n"
            << "  if cp \"$target/gale\" \"$tmp_cli\" 2>/dev/null; then\n"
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
        helper_args.push_back(pathToUtf8(app_dir / "gale-desktop"));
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
        .message = "Update staged; restarting gale-desktop",
    };
#endif
}

} // namespace gale
