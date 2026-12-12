// Built-in update engine tests: SemVer comparison, asset naming, SHA-256
// verification, loopback mock GitHub Releases API, redirect handling, and
// atomic binary replacement.
#include "../src/lr_http.h"
#include "lr_test_check.h"
#include <openssl/evp.h>
#include <openssl/objects.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

import gale.core;

namespace {

class MockReleaseServer {
public:
    httplib::Server server;
    std::thread thread;
    int port = 0;

    ~MockReleaseServer() {
        server.stop();
        if (thread.joinable()) {
            thread.join();
        }
    }

    bool start() {
        port = server.bind_to_any_port("127.0.0.1");
        if (port <= 0) {
            return false;
        }
        thread = std::thread([this] { server.listen_after_bind(); });
        server.wait_until_ready();
        return true;
    }

    std::string url() const { return std::format("http://127.0.0.1:{}", port); }
};

std::filesystem::path makeTempDir(std::string_view suffix) {
    const auto dir = std::filesystem::temp_directory_path() /
                     std::format("gale-update-test-{}-{}", suffix, gale::hexId(4));
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    return dir;
}

} // namespace

int main() {
    using namespace gale;

    LR_GROUP("compareVersions handles SemVer triples, leading v, and prereleases");
    {
        LR_CHECK_EQ(compareVersions("0.7.0", "0.7.0"), 0);
        LR_CHECK_EQ(compareVersions("v0.7.0", "0.7.0"), 0);
        LR_CHECK_EQ(compareVersions("0.8.0", "0.7.0"), 1);
        LR_CHECK_EQ(compareVersions("0.7.0", "0.8.0"), -1);
        LR_CHECK_EQ(compareVersions("0.10.0", "0.9.9"), 1);
        LR_CHECK_EQ(compareVersions("1.0.0", "0.99.99"), 1);
        LR_CHECK_EQ(compareVersions("0.8.0", "0.8.0-rc.1"), 1);
        LR_CHECK_EQ(compareVersions("0.8.0-rc.1", "0.8.0"), -1);
        LR_CHECK_EQ(compareVersions("0.8.0-rc.2", "0.8.0-rc.1"), 1);
    }

    LR_GROUP("expectedUpdateAssetName matches GitHub Release asset naming across platforms");
    {
        LR_CHECK_EQ(expectedUpdateAssetName("v0.8.0", "linux-x86_64", UpdateChannelKind::Cli),
                    std::string{"gale-v0.8.0-linux-x86_64"});
        LR_CHECK_EQ(expectedUpdateAssetName("0.8.0", "macos-arm64", UpdateChannelKind::Cli),
                    std::string{"gale-v0.8.0-macos-arm64"});
        LR_CHECK_EQ(expectedUpdateAssetName("v0.8.0", "windows-x86_64", UpdateChannelKind::Cli),
                    std::string{"gale-v0.8.0-windows-x86_64.exe"});

        LR_CHECK_EQ(expectedUpdateAssetName("v0.8.0", "linux-x86_64", UpdateChannelKind::Desktop),
                    std::string{"gale-v0.8.0-linux-x86_64.tar.gz"});
        LR_CHECK_EQ(expectedUpdateAssetName("v0.8.0", "macos-arm64", UpdateChannelKind::Desktop),
                    std::string{"gale-v0.8.0-macos-arm64-app.zip"});
        LR_CHECK_EQ(expectedUpdateAssetName("v0.8.0", "windows-x86_64", UpdateChannelKind::Desktop),
                    std::string{"gale-v0.8.0-windows-x86_64-setup.exe"});
        LR_CHECK(expectedUpdateAssetName("v0.8.0", "unsupported", UpdateChannelKind::Cli).empty());
    }

    LR_GROUP("parseSha256ChecksumText and sha256FileHex validate digests strictly");
    {
        const std::string kAbcSha =
            "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
        const auto from_digest = parseSha256ChecksumText("sha256:" + kAbcSha);
        LR_CHECK(from_digest.has_value());
        if (from_digest) {
            LR_CHECK_EQ(*from_digest, kAbcSha);
        }

        const auto from_file_line = parseSha256ChecksumText(
            "BA7816BF8F01CFEA414140DE5DAE2223B00361A396177A9CB410FF61F20015AD  gale.bin\n");
        LR_CHECK(from_file_line.has_value());
        if (from_file_line) {
            LR_CHECK_EQ(*from_file_line, kAbcSha);
        }

        LR_CHECK(!parseSha256ChecksumText("too-short").has_value());
        LR_CHECK(!parseSha256ChecksumText(std::string(64, 'z')).has_value());

        const auto dir = makeTempDir("hash");
        const auto file = dir / "abc.bin";
        {
            std::ofstream out{file, std::ios::binary};
            out << "abc";
        }
        const auto hashed = sha256FileHex(file);
        LR_CHECK_MSG(hashed.has_value(), hashed ? "" : hashed.error());
        if (hashed) {
            LR_CHECK_EQ(*hashed, kAbcSha);
        }
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }

    LR_GROUP("checkForUpdate and downloadAndVerifyUpdate work end-to-end with redirects and SHA-256");
    {
        lr_test::EnvGuard no_api("GALE_UPDATE_API");
        lr_test::EnvGuard no_mirror("GALE_RELEASE_BASE");
        lr_test::EnvGuard no_proxy("GALE_PROXY");
        lr_test::EnvGuard no_http_proxy("HTTP_PROXY");
        lr_test::EnvGuard no_https_proxy("HTTPS_PROXY");
        no_api.clear();
        no_mirror.clear();
        no_proxy.clear();
        no_http_proxy.clear();
        no_https_proxy.clear();

        MockReleaseServer mock;
        LR_CHECK(mock.start());

        const std::string platform = currentUpdatePlatform();
        const std::string cli_asset =
            expectedUpdateAssetName("v9.9.9", platform, UpdateChannelKind::Cli);
        const std::string payload = "gale-mock-binary-payload-v9.9.9";

        // Compute expected sha256 using sha256FileHex on a temp seed file.
        const auto dir = makeTempDir("e2e");
        const auto seed = dir / "seed.bin";
        {
            std::ofstream out{seed, std::ios::binary};
            out << payload;
        }
        const auto expected_sha_res = sha256FileHex(seed);
        LR_CHECK(expected_sha_res.has_value());
        const std::string expected_sha = expected_sha_res ? *expected_sha_res : "";

        bool tamper_download = false;
        bool omit_checksums = false;
        bool mismatch_digest = false;

        mock.server.Get("/releases/latest", [&](const httplib::Request &, httplib::Response &res) {
            const std::string base = mock.url();
            std::string body;
            if (omit_checksums) {
                body = std::format(
                    R"({{"tag_name":"v9.9.9","html_url":"{0}/tag/v9.9.9","body":"New release","published_at":"2026-12-10T00:00:00Z","assets":[{{"name":"{1}","size":{2},"browser_download_url":"{0}/download/{1}"}}]}})",
                    base, cli_asset, payload.size());
            } else {
                const std::string inline_sha =
                    mismatch_digest ? std::string(64, '0') : expected_sha;
                body = std::format(
                    R"({{"tag_name":"v9.9.9","html_url":"{0}/tag/v9.9.9","body":"New release notes","published_at":"2026-12-10T00:00:00Z","assets":[{{"name":"{1}","size":{2},"digest":"sha256:{3}","browser_download_url":"{0}/redirect/{1}"}},{{"name":"{1}.sha256","size":80,"browser_download_url":"{0}/download/{1}.sha256"}}]}})",
                    base, cli_asset, payload.size(), inline_sha);
            }
            res.set_content(body, "application/json");
        });

        mock.server.Get("/redirect/" + cli_asset,
                        [&](const httplib::Request &, httplib::Response &res) {
                            res.status = 302;
                            res.set_header("Location",
                                           "/download/" + cli_asset + "?sig=test123&token=abc");
                        });

        mock.server.Get("/download/" + cli_asset,
                        [&](const httplib::Request &req, httplib::Response &res) {
                            // Verify query string survived redirect!
                            if (!omit_checksums && req.get_param_value("sig") != "test123") {
                                res.status = 400;
                                res.set_content("missing redirect query param", "text/plain");
                                return;
                            }
                            res.set_content(tamper_download ? "corrupted-bytes" : payload,
                                            "application/octet-stream");
                        });

        mock.server.Get("/download/" + cli_asset + ".sha256",
                        [&](const httplib::Request &, httplib::Response &res) {
                            res.set_content(expected_sha + "  " + cli_asset + "\n", "text/plain");
                        });

        if (platform != "unsupported") {
            UpdateCheckOptions opts;
            opts.kind = UpdateChannelKind::Cli;
            opts.api_base = mock.url();
            const auto checked = checkForUpdate(opts);
            LR_CHECK_MSG(checked.has_value(), checked ? "" : checked.error());
            if (checked) {
                LR_CHECK_EQ(checked->tag, std::string{"v9.9.9"});
                LR_CHECK_EQ(checked->latest_version, std::string{"9.9.9"});
                LR_CHECK(checked->update_available);
                LR_CHECK(checked->asset_available);
                LR_CHECK_EQ(checked->asset.name, cli_asset);
                LR_CHECK_EQ(checked->asset.sha256, expected_sha);

                std::uint64_t last_seen = 0;
                const auto dl_dir = dir / "downloads";
                const auto dl = downloadAndVerifyUpdate(
                    *checked, dl_dir,
                    [&](std::uint64_t got, std::uint64_t) { last_seen = got; }, 15);
                LR_CHECK_MSG(dl.has_value(), dl ? "" : dl.error());
                if (dl) {
                    LR_CHECK_EQ(dl->sha256, expected_sha);
                    LR_CHECK_EQ(dl->bytes, static_cast<std::uint64_t>(payload.size()));
                    LR_CHECK_EQ(last_seen, static_cast<std::uint64_t>(payload.size()));
                    LR_CHECK(std::filesystem::is_regular_file(dl->file_path));
                }

                // Tampered payload must be rejected and leave no output file.
                tamper_download = true;
                const auto tampered_dir = dir / "tampered";
                const auto bad_dl = downloadAndVerifyUpdate(*checked, tampered_dir, {}, 15);
                LR_CHECK_MSG(!bad_dl.has_value(), "tampered download must fail SHA-256 check");
                LR_CHECK(!std::filesystem::exists(tampered_dir / cli_asset));
                tamper_download = false;
            }

            // Disagreeing inline digest vs .sha256 file must fail.
            mismatch_digest = true;
            const auto checked_mismatch = checkForUpdate(opts);
            LR_CHECK(checked_mismatch.has_value());
            if (checked_mismatch) {
                const auto res = downloadAndVerifyUpdate(*checked_mismatch, dir / "mismatch", {}, 15);
                LR_CHECK_MSG(!res.has_value(), "disagreeing SHA-256 metadata must be refused");
            }
            mismatch_digest = false;

            // Release without any SHA-256 checksum must fail closed.
            omit_checksums = true;
            const auto checked_no_sha = checkForUpdate(opts);
            LR_CHECK(checked_no_sha.has_value());
            if (checked_no_sha) {
                const auto res = downloadAndVerifyUpdate(*checked_no_sha, dir / "nosha", {}, 15);
                LR_CHECK_MSG(!res.has_value(), "unverified download without SHA-256 must fail");
            }
            omit_checksums = false;

            // Non-loopback plain HTTP must be rejected.
            UpdateCheckOptions bad_opts;
            bad_opts.api_base = "http://example.com/api";
            const auto insecure = checkForUpdate(bad_opts);
            LR_CHECK_MSG(!insecure.has_value(), "non-loopback HTTP update API must be rejected");

            // Rate-limited API (HTTP 403) falls back to HEAD /releases/latest redirect.
            MockReleaseServer rate_limited;
            LR_CHECK(rate_limited.start());
            rate_limited.server.Get("/releases/latest",
                                    [&](const httplib::Request &req, httplib::Response &res) {
                                        if (req.method == "HEAD") {
                                            res.status = 302;
                                            res.set_header("Location",
                                                           rate_limited.url() + "/releases/tag/v9.9.9");
                                        } else {
                                            res.status = 403;
                                            res.set_content("rate limit exceeded", "text/plain");
                                        }
                                    });
            UpdateCheckOptions rl_opts;
            rl_opts.kind = UpdateChannelKind::Cli;
            rl_opts.api_base = rate_limited.url();
            const auto fallback = checkForUpdate(rl_opts);
            LR_CHECK_MSG(fallback.has_value(), fallback ? "" : fallback.error());
            if (fallback) {
                LR_CHECK_EQ(fallback->tag, std::string{"v9.9.9"});
                LR_CHECK(fallback->update_available);
                LR_CHECK(fallback->asset_available);
                LR_CHECK_EQ(fallback->asset.name, cli_asset);
                LR_CHECK_EQ(fallback->asset.sha256_url,
                            rate_limited.url() + "/releases/download/v9.9.9/" + cli_asset + ".sha256");
            }
        }

        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }

    LR_GROUP("applyCliUpdate atomically replaces target binary and applyDesktopUpdate guards dev paths");
    {
        const auto dir = makeTempDir("apply");
        const auto target_bin = dir / "gale-test-bin";
        const auto new_bin = dir / "gale-new-bin";
        {
            std::ofstream out{target_bin, std::ios::binary};
            out << "old-binary";
        }
        {
            std::ofstream out{new_bin, std::ios::binary};
            out << "new-binary-v9.9.9";
        }

        const auto applied = applyCliUpdate(new_bin, target_bin);
        LR_CHECK_MSG(applied.has_value(), applied ? "" : applied.error());
        if (applied) {
            LR_CHECK(applied->applied);
            std::ifstream in{target_bin, std::ios::binary};
            std::string content{std::istreambuf_iterator<char>{in},
                                std::istreambuf_iterator<char>{}};
            LR_CHECK_EQ(content, std::string{"new-binary-v9.9.9"});
        }

        // Calling applyDesktopUpdate on a non-installed binary must not destroy it.
        const auto desktop_res = applyDesktopUpdate(new_bin, target_bin, {}, false);
        LR_CHECK_MSG(desktop_res.has_value(), desktop_res ? "" : desktop_res.error());
        if (desktop_res) {
#if !defined(_WIN32)
            LR_CHECK(!desktop_res->applied);
            LR_CHECK_EQ(pathToUtf8(desktop_res->staged_path), pathToUtf8(new_bin));
#endif
        }

        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }

    LR_GROUP("Ed25519 signed SHA256SUMS, update channels, and 504 Asset API fallback");
    {
        auto b64Encode = [](const unsigned char *data, std::size_t len) -> std::string {
            std::string out(((len + 2) / 3) * 4 + 1, '\0');
            const int n = EVP_EncodeBlock(reinterpret_cast<unsigned char *>(out.data()), data,
                                          static_cast<int>(len));
            out.resize(n > 0 ? static_cast<std::size_t>(n) : 0);
            return out;
        };

        // Generate an ephemeral Ed25519 key pair.
        std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> kctx{
            EVP_PKEY_CTX_new_id(EVP_PKEY_ED25519, nullptr), EVP_PKEY_CTX_free};
        EVP_PKEY *raw_pkey = nullptr;
        LR_CHECK(kctx && EVP_PKEY_keygen_init(kctx.get()) == 1 &&
                 EVP_PKEY_keygen(kctx.get(), &raw_pkey) == 1);
        std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> pkey{raw_pkey, EVP_PKEY_free};

        unsigned char raw_pub[32]{};
        std::size_t pub_len = sizeof(raw_pub);
        LR_CHECK(EVP_PKEY_get_raw_public_key(pkey.get(), raw_pub, &pub_len) == 1 && pub_len == 32);
        const std::string pub_b64 = b64Encode(raw_pub, pub_len);

        auto signEd = [&](std::string_view msg) -> std::string {
            std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> mctx{
                EVP_MD_CTX_new(), EVP_MD_CTX_free};
            unsigned char sig[64]{};
            std::size_t sig_len = sizeof(sig);
            LR_CHECK(mctx && EVP_DigestSignInit(mctx.get(), nullptr, nullptr, nullptr, pkey.get()) == 1 &&
                     EVP_DigestSign(mctx.get(), sig, &sig_len,
                                    reinterpret_cast<const unsigned char *>(msg.data()),
                                    msg.size()) == 1 &&
                     sig_len == 64);
            return b64Encode(sig, sig_len);
        };

        const std::string platform = currentUpdatePlatform();
        const std::string cli_asset = expectedUpdateAssetName("v9.8.0", platform, UpdateChannelKind::Cli);
        const std::string payload = "signed-payload-v9.8.0";
        const auto dir = makeTempDir("signed");
        const auto sample = dir / "sample.bin";
        {
            std::ofstream out{sample, std::ios::binary};
            out << payload;
        }
        const auto expected_sha_res = sha256FileHex(sample);
        LR_CHECK(expected_sha_res.has_value());
        const std::string expected_sha = *expected_sha_res;

        const std::string sums = std::format("{}  {}\n", expected_sha, cli_asset);
        const std::string good_sig = signEd(sums);
        const std::string bad_sig = signEd(sums + "tampered");

        LR_CHECK(verifyEd25519Signature(sums, good_sig, pub_b64).has_value());
        LR_CHECK(!verifyEd25519Signature(sums, bad_sig, pub_b64).has_value());
        LR_CHECK_EQ(lookupSha256Sums(sums, cli_asset).value_or(""), expected_sha);
        LR_CHECK(!lookupSha256Sums(sums, "missing.bin").has_value());

        MockReleaseServer mock;
        LR_CHECK(mock.start());
        bool serve_bad_sig = false;
        int sig_fetch_status = 0;  // 0 = serve the signature, otherwise this HTTP status
        bool return_504_on_web = true;
        bool hit_api_route = false;

        mock.server.Get("/channels/stable.json", [](const httplib::Request &, httplib::Response &res) {
            res.set_content(R"({"version":"9.8.0","urgent":false})", "application/json");
        });
        mock.server.Get("/releases/tags/v9.8.0", [&](const httplib::Request &, httplib::Response &res) {
            const std::string base = mock.url();
            res.set_content(
                std::format(
                    R"({{"tag_name":"v9.8.0","html_url":"{0}/rel","assets":[)"
                    R"({{"name":"{1}","browser_download_url":"{0}/web/{1}","url":"{0}/api/assets/42","size":{2}}},)"
                    R"({{"name":"SHA256SUMS","browser_download_url":"{0}/web/SHA256SUMS"}},)"
                    R"({{"name":"SHA256SUMS.sig","browser_download_url":"{0}/web/SHA256SUMS.sig"}}]}})",
                    base, cli_asset, payload.size()),
                "application/json");
        });
        mock.server.Get("/web/SHA256SUMS", [&](const httplib::Request &, httplib::Response &res) {
            res.set_content(sums, "text/plain");
        });
        mock.server.Get("/web/SHA256SUMS.sig", [&](const httplib::Request &, httplib::Response &res) {
            if (sig_fetch_status != 0) {
                res.status = sig_fetch_status;
                res.set_content("signature unavailable", "text/plain");
                return;
            }
            res.set_content(serve_bad_sig ? bad_sig : good_sig, "text/plain");
        });
        mock.server.Get("/web/" + cli_asset, [&](const httplib::Request &, httplib::Response &res) {
            if (return_504_on_web) {
                res.status = 504;
                res.set_content("gateway timeout", "text/plain");
                return;
            }
            res.set_content(payload, "application/octet-stream");
        });
        mock.server.Get("/api/assets/42", [&](const httplib::Request &req, httplib::Response &res) {
            hit_api_route = (req.get_header_value("Accept") == "application/octet-stream");
            res.set_content(payload, "application/octet-stream");
        });

        UpdateCheckOptions opts;
        opts.kind = UpdateChannelKind::Cli;
        opts.channel = "stable";
        opts.api_base = mock.url();
        opts.channels_base = mock.url() + "/channels";
        opts.signing_public_key_b64 = pub_b64;

        const auto checked = checkForUpdate(opts);
        LR_CHECK_MSG(checked.has_value(), checked ? "" : checked.error());
        if (checked) {
            LR_CHECK_EQ(checked->tag, std::string{"v9.8.0"});
            LR_CHECK_EQ(checked->channel, std::string{"stable"});
            LR_CHECK(checked->signature_verified);
            LR_CHECK_EQ(checked->asset.sha256, expected_sha);
            LR_CHECK_EQ(checked->asset.api_url, mock.url() + "/api/assets/42");

            // 504 on web download falls back to API asset route and succeeds.
            const auto dl = downloadAndVerifyUpdate(*checked, dir / "dl", {}, 15);
            LR_CHECK_MSG(dl.has_value(), dl ? "" : dl.error());
            LR_CHECK(hit_api_route);
            if (dl) {
                LR_CHECK(dl->signature_verified);
                LR_CHECK_EQ(dl->sha256, expected_sha);
            }
        }

        // Bad Ed25519 signature must be refused even if SHA-256 matches.
        serve_bad_sig = true;
        const auto bad_checked = checkForUpdate(opts);
        LR_CHECK_MSG(!bad_checked.has_value(), "bad SHA256SUMS.sig must be refused");
        serve_bad_sig = false;

        // A signature fetch that fails for any reason other than an explicit
        // 404 (here: 500) must fail the check rather than silently downgrade to
        // an unsigned release. A transient network error is not "pre-signing".
        sig_fetch_status = 500;
        const auto sig_500 = checkForUpdate(opts);
        LR_CHECK_MSG(!sig_500.has_value(), "a non-404 signature fetch failure must fail");

        // An explicit 404 on the signature is the pre-signing legacy release and
        // stays tolerated.
        sig_fetch_status = 404;
        const auto sig_404 = checkForUpdate(opts);
        LR_CHECK_MSG(sig_404.has_value(), sig_404 ? "" : sig_404.error());
        if (sig_404) {
            LR_CHECK(!sig_404->signature_verified);
        }
        sig_fetch_status = 0;

        // A failed .sha256 cross-check when the signature was not verified must
        // fail too: skipping it would leave only the API digest.
        {
            UpdateInfo unverified;
            unverified.tag = "v9.8.0";
            unverified.latest_version = "9.8.0";
            unverified.current_version = "0.0.1";
            unverified.platform = platform;
            unverified.asset_available = true;
            unverified.asset.name = cli_asset;
            unverified.asset.download_url = mock.url() + "/web/" + cli_asset;
            unverified.asset.sha256 = expected_sha;
            unverified.asset.sha256_url = mock.url() + "/missing/" + cli_asset + ".sha256";
            const auto res = downloadAndVerifyUpdate(unverified, dir / "nosums", {}, 15);
            LR_CHECK_MSG(!res.has_value(), "a failed .sha256 fetch must fail the download");
        }

        // Invalid channel name must be refused.
        opts.channel = "nightly-invalid";
        LR_CHECK(!checkForUpdate(opts).has_value());

        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }

    LR_GROUP("SLSA build attestation bundle verification (Fulcio chain + OIDC + DSSE)");
    {
        auto b64Encode = [](const unsigned char *data, std::size_t len) -> std::string {
            std::string out(((len + 2) / 3) * 4 + 1, '\0');
            const int n = EVP_EncodeBlock(reinterpret_cast<unsigned char *>(out.data()), data,
                                          static_cast<int>(len));
            out.resize(n > 0 ? static_cast<std::size_t>(n) : 0);
            return out;
        };

        auto genEcKey = []() {
            std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> pctx{
                EVP_PKEY_CTX_new_id(EVP_PKEY_EC, nullptr), EVP_PKEY_CTX_free};
            EVP_PKEY *k = nullptr;
            LR_CHECK(pctx && EVP_PKEY_keygen_init(pctx.get()) == 1 &&
                     EVP_PKEY_CTX_set_ec_paramgen_curve_nid(pctx.get(), NID_X9_62_prime256v1) == 1 &&
                     EVP_PKEY_keygen(pctx.get(), &k) == 1);
            return std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>{k, EVP_PKEY_free};
        };

        auto addExt = [](X509 *cert, X509 *issuer, int nid, const char *val) {
            X509V3_CTX vctx{};
            X509V3_set_ctx(&vctx, issuer, cert, nullptr, nullptr, 0);
            std::unique_ptr<X509_EXTENSION, decltype(&X509_EXTENSION_free)> ext{
                X509V3_EXT_conf_nid(nullptr, &vctx, nid, val), X509_EXTENSION_free};
            LR_CHECK(ext && X509_add_ext(cert, ext.get(), -1) == 1);
        };

        auto addCustomExt = [](X509 *cert, const char *oid, std::string_view value) {
            std::unique_ptr<ASN1_OBJECT, decltype(&ASN1_OBJECT_free)> obj{
                OBJ_txt2obj(oid, 1), ASN1_OBJECT_free};
            std::unique_ptr<ASN1_OCTET_STRING, decltype(&ASN1_OCTET_STRING_free)> oct{
                ASN1_OCTET_STRING_new(), ASN1_OCTET_STRING_free};
            LR_CHECK(obj && oct &&
                     ASN1_OCTET_STRING_set(oct.get(),
                                           reinterpret_cast<const unsigned char *>(value.data()),
                                           static_cast<int>(value.size())) == 1);
            std::unique_ptr<X509_EXTENSION, decltype(&X509_EXTENSION_free)> ext{
                X509_EXTENSION_create_by_OBJ(nullptr, obj.get(), 0, oct.get()), X509_EXTENSION_free};
            LR_CHECK(ext && X509_add_ext(cert, ext.get(), -1) == 1);
        };

        auto certToB64 = [&](X509 *cert) -> std::string {
            unsigned char *der = nullptr;
            const int len = i2d_X509(cert, &der);
            LR_CHECK(len > 0 && der != nullptr);
            std::string res = b64Encode(der, static_cast<std::size_t>(len));
            OPENSSL_free(der);
            return res;
        };

        // 1. Self-signed Fulcio test Root CA.
        auto ca_key = genEcKey();
        std::unique_ptr<X509, decltype(&X509_free)> ca_cert{X509_new(), X509_free};
        X509_set_version(ca_cert.get(), 2);
        ASN1_INTEGER_set(X509_get_serialNumber(ca_cert.get()), 1);
        X509_gmtime_adj(X509_get_notBefore(ca_cert.get()), -3600);
        X509_gmtime_adj(X509_get_notAfter(ca_cert.get()), 3600);
        X509_set_pubkey(ca_cert.get(), ca_key.get());
        X509_NAME_add_entry_by_txt(X509_get_subject_name(ca_cert.get()), "CN", MBSTRING_ASC,
                                   reinterpret_cast<const unsigned char *>("Test Fulcio Root"), -1, -1, 0);
        X509_set_issuer_name(ca_cert.get(), X509_get_subject_name(ca_cert.get()));
        addExt(ca_cert.get(), ca_cert.get(), NID_basic_constraints, "critical,CA:TRUE");
        addExt(ca_cert.get(), ca_cert.get(), NID_key_usage, "critical,keyCertSign,cRLSign");
        LR_CHECK(X509_sign(ca_cert.get(), ca_key.get(), EVP_sha256()) > 0);

        // 2. Leaf signing cert with SAN + Fulcio OIDC extensions.
        auto makeBundle = [&](std::string_view san_uri, std::string_view oidc_issuer,
                              std::string_view digest_hex) -> std::string {
            auto leaf_key = genEcKey();
            std::unique_ptr<X509, decltype(&X509_free)> leaf{X509_new(), X509_free};
            X509_set_version(leaf.get(), 2);
            ASN1_INTEGER_set(X509_get_serialNumber(leaf.get()), 2);
            X509_gmtime_adj(X509_get_notBefore(leaf.get()), -600);
            X509_gmtime_adj(X509_get_notAfter(leaf.get()), 600);
            X509_set_pubkey(leaf.get(), leaf_key.get());
            X509_set_issuer_name(leaf.get(), X509_get_subject_name(ca_cert.get()));
            const std::string san_val = std::format("URI:{}", san_uri);
            addExt(leaf.get(), ca_cert.get(), NID_subject_alt_name, san_val.c_str());
            addCustomExt(leaf.get(), "1.3.6.1.4.1.57264.1.1", oidc_issuer);
            addCustomExt(leaf.get(), "1.3.6.1.4.1.57264.1.12", "https://github.com/YangQi0408/gale");
            LR_CHECK(X509_sign(leaf.get(), ca_key.get(), EVP_sha256()) > 0);

            const std::string pt = "application/vnd.in-toto+json";
            const std::string stmt = std::format(
                R"({{"_type":"https://in-toto.io/Statement/v1","subject":[{{"name":"gale","digest":{{"sha256":"{}"}}}}]}})",
                digest_hex);
            const std::string pae =
                std::format("DSSEv1 {} {} {} ", pt.size(), pt, stmt.size()) + stmt;

            std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> mctx{
                EVP_MD_CTX_new(), EVP_MD_CTX_free};
            std::size_t sig_len = 0;
            LR_CHECK(mctx && EVP_DigestSignInit(mctx.get(), nullptr, EVP_sha256(), nullptr, leaf_key.get()) == 1 &&
                     EVP_DigestSign(mctx.get(), nullptr, &sig_len,
                                    reinterpret_cast<const unsigned char *>(pae.data()), pae.size()) == 1);
            std::vector<unsigned char> sig(sig_len);
            LR_CHECK(EVP_DigestSign(mctx.get(), sig.data(), &sig_len,
                                    reinterpret_cast<const unsigned char *>(pae.data()), pae.size()) == 1);
            sig.resize(sig_len);

            const std::string stmt_b64 = b64Encode(
                reinterpret_cast<const unsigned char *>(stmt.data()), stmt.size());
            const std::string sig_b64 = b64Encode(sig.data(), sig.size());
            return std::format(
                R"({{"attestations":[{{"bundle":{{"verificationMaterial":{{"certificate":{{"rawBytes":"{0}"}}}},)"
                R"("dsseEnvelope":{{"payloadType":"{1}","payload":"{2}","signatures":[{{"sig":"{3}"}}]}}}}}}]}})",
                certToB64(leaf.get()), pt, stmt_b64, sig_b64);
        };

        const std::string root_json = std::format(
            R"({{"certificateAuthorities":[{{"certChain":{{"certificates":[{{"rawBytes":"{}"}}]}}}}]}})",
            certToB64(ca_cert.get()));
        const std::string digest = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";

        const std::string good_bundle = makeBundle(
            "https://github.com/YangQi0408/gale/.github/workflows/release.yml@refs/tags/v0.8.0",
            "https://token.actions.githubusercontent.com",
            digest);
        const auto ok = verifyBuildAttestationBundle(good_bundle, digest, "YangQi0408/gale", root_json);
        LR_CHECK_MSG(ok.has_value(), ok ? "" : ok.error());

        // Wrong digest must fail.
        LR_CHECK(!verifyBuildAttestationBundle(
            good_bundle, "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",
            "YangQi0408/gale", root_json).has_value());

        // Wrong workflow SAN must fail.
        const std::string bad_san = makeBundle(
            "https://github.com/YangQi0408/gale/.github/workflows/other.yml@refs/heads/main",
            "https://token.actions.githubusercontent.com",
            digest);
        LR_CHECK(!verifyBuildAttestationBundle(bad_san, digest, "YangQi0408/gale", root_json).has_value());

        // Wrong OIDC issuer must fail.
        const std::string bad_issuer = makeBundle(
            "https://github.com/YangQi0408/gale/.github/workflows/release.yml@refs/tags/v0.8.0",
            "https://evil.example.com",
            digest);
        LR_CHECK(!verifyBuildAttestationBundle(bad_issuer, digest, "YangQi0408/gale", root_json).has_value());
    }

    return LR_SUMMARY("update engine");
}
