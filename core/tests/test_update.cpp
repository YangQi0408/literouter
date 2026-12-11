// Built-in update engine tests: SemVer comparison, asset naming, SHA-256
// verification, loopback mock GitHub Releases API, redirect handling, and
// atomic binary replacement.
#include "../src/lr_http.h"
#include "lr_test_check.h"

import literouter.core;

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
                     std::format("literouter-update-test-{}-{}", suffix, literouter::hexId(4));
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    return dir;
}

} // namespace

int main() {
    using namespace literouter;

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
                    std::string{"literouter-v0.8.0-linux-x86_64"});
        LR_CHECK_EQ(expectedUpdateAssetName("0.8.0", "macos-arm64", UpdateChannelKind::Cli),
                    std::string{"literouter-v0.8.0-macos-arm64"});
        LR_CHECK_EQ(expectedUpdateAssetName("v0.8.0", "windows-x86_64", UpdateChannelKind::Cli),
                    std::string{"literouter-v0.8.0-windows-x86_64.exe"});

        LR_CHECK_EQ(expectedUpdateAssetName("v0.8.0", "linux-x86_64", UpdateChannelKind::Desktop),
                    std::string{"literouter-v0.8.0-linux-x86_64.tar.gz"});
        LR_CHECK_EQ(expectedUpdateAssetName("v0.8.0", "macos-arm64", UpdateChannelKind::Desktop),
                    std::string{"literouter-v0.8.0-macos-arm64-app.zip"});
        LR_CHECK_EQ(expectedUpdateAssetName("v0.8.0", "windows-x86_64", UpdateChannelKind::Desktop),
                    std::string{"literouter-v0.8.0-windows-x86_64-setup.exe"});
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
            "BA7816BF8F01CFEA414140DE5DAE2223B00361A396177A9CB410FF61F20015AD  literouter.bin\n");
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
        lr_test::EnvGuard no_api("LITEROUTER_UPDATE_API");
        lr_test::EnvGuard no_mirror("LITEROUTER_RELEASE_BASE");
        lr_test::EnvGuard no_proxy("LITEROUTER_PROXY");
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
        const std::string payload = "literouter-mock-binary-payload-v9.9.9";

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
        const auto target_bin = dir / "literouter-test-bin";
        const auto new_bin = dir / "literouter-new-bin";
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

    return LR_SUMMARY("update engine");
}
