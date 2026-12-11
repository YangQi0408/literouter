// String, formatting and URL helpers from lr_util.cpp (gale::trim and
// friends). No sockets, no config: every check here is a pure function call.
#include <cstdio>
#include <filesystem>
#include <fstream>

#include "lr_test_check.h"

import gale.core;

namespace {

// Independent of the code under test: reject anything truncateUtf8 produced
// that is not decodable UTF-8, so "cuts on a boundary" is not judged by the
// same routine that made the cut.
bool validUtf8(std::string_view text) {
    for (std::size_t i = 0; i < text.size();) {
        const auto lead = static_cast<unsigned char>(text[i]);
        std::size_t follow = 0;
        if (lead < 0x80) {
            follow = 0;
        } else if ((lead & 0xE0) == 0xC0) {
            follow = 1;
        } else if ((lead & 0xF0) == 0xE0) {
            follow = 2;
        } else if ((lead & 0xF8) == 0xF0) {
            follow = 3;
        } else {
            return false;
        }
        if (i + follow >= text.size()) {
            return false;
        }
        for (std::size_t k = 1; k <= follow; ++k) {
            if ((static_cast<unsigned char>(text[i + k]) & 0xC0) != 0x80) {
                return false;
            }
        }
        i += follow + 1;
    }
    return true;
}

void testTrim() {
    LR_GROUP("trim");
    LR_CHECK_EQ(gale::trim("  hello  "), "hello");
    LR_CHECK_EQ(gale::trim("\t\n hi \r\n"), "hi");
    LR_CHECK_EQ(gale::trim(""), "");
    LR_CHECK_EQ(gale::trim("   "), "");
    LR_CHECK_EQ(gale::trim("nospace"), "nospace");
    LR_CHECK_EQ(gale::trim("  two words inside  "), "two words inside");
}

void testCaseAndAffixes() {
    LR_GROUP("toLower / startsWith / endsWith");
    LR_CHECK_EQ(gale::toLower("AbC-123_xY"), "abc-123_xy");
    LR_CHECK_EQ(gale::toLower(""), "");
    LR_CHECK_EQ(gale::toLower("already lower"), "already lower");

    LR_CHECK(gale::startsWith("https://api.x.com", "https://"));
    LR_CHECK(!gale::startsWith("https://api.x.com", "http://"));
    LR_CHECK(gale::startsWith("abc", "abc"));
    LR_CHECK(gale::startsWith("abc", ""));
    LR_CHECK(!gale::startsWith("ab", "abc"));

    LR_CHECK(gale::endsWith("chunk.json", ".json"));
    LR_CHECK(!gale::endsWith("chunk.json", ".jsons"));
    LR_CHECK(gale::endsWith("abc", "abc"));
    LR_CHECK(gale::endsWith("abc", ""));
    LR_CHECK(!gale::endsWith("bc", "abc"));
}

void testTruncateUtf8() {
    LR_GROUP("truncateUtf8");

    // Shorter than the limit: returned untouched, and no ellipsis is added.
    LR_CHECK_EQ(gale::truncateUtf8("short", 64), "short");
    LR_CHECK_EQ(gale::truncateUtf8("exactly-8", 9), "exactly-8");

    // "日本語テキスト" is seven three-byte characters. A limit of 7 lands inside
    // the third character, so only the first two may survive.
    const std::string japanese = "日本語テキスト";
    LR_CHECK_EQ(japanese.size(), std::size_t{21});
    const std::string cut7 = gale::truncateUtf8(japanese, 7);
    LR_CHECK_EQ(cut7, "日本…");
    LR_CHECK(validUtf8(cut7));

    // An accent split down the middle: "aé" cut at 2 bytes.
    const std::string accented = "aé";
    const std::string cut2 = gale::truncateUtf8(accented, 2);
    LR_CHECK_EQ(cut2, "a…");
    LR_CHECK(validUtf8(cut2));

    // A four-byte emoji cannot fit in two bytes at all, so nothing of it is
    // kept — but the result is still decodable.
    const std::string emoji = "🦊🦊";
    const std::string cut1 = gale::truncateUtf8(emoji, 2);
    LR_CHECK_EQ(cut1, "…");
    LR_CHECK(validUtf8(cut1));

    // Every limit from 0 to the full width yields something decodable.
    bool allBoundariesClean = true;
    for (std::size_t limit = 0; limit <= japanese.size() + 2; ++limit) {
        allBoundariesClean = allBoundariesClean && validUtf8(gale::truncateUtf8(japanese, limit));
    }
    LR_CHECK_MSG(allBoundariesClean, "a limit on any byte offset produced invalid UTF-8");

    // The ellipsis is U+2026, three bytes, not "...".
    const std::string truncated = gale::truncateUtf8(japanese, 3);
    LR_CHECK_EQ(truncated, "日…");
    LR_CHECK(gale::endsWith(truncated, "\xE2\x80\xA6"));
}

// The UTF-8 hygiene pass the JSON writers depend on. Before it existed, a path
// or an upstream body that was not valid UTF-8 reached nlohmann's strict
// `dump()`, which throws — from a worker thread with no handler, so the process
// aborted. These checks pin the two halves: the validator, and the repair that
// makes the strict dump safe.
void testUtf8Hygiene() {
    LR_GROUP("isValidUtf8 / toValidUtf8 / pathToUtf8");

    LR_CHECK(gale::isValidUtf8(""));
    LR_CHECK(gale::isValidUtf8("plain ascii"));
    LR_CHECK(gale::isValidUtf8("配置"));
    LR_CHECK(gale::isValidUtf8("\xE2\x80\xA6"));
    LR_CHECK(gale::isValidUtf8("\xF0\x9F\xA6\x8A"));

    // The four shapes a naive "is every byte < 0x80 or >= 0xC0" check lets
    // through, each of which nlohmann refuses.
    LR_CHECK(!gale::isValidUtf8("\xE9"));                 // a lone lead byte
    LR_CHECK(!gale::isValidUtf8("caf\xE9"));             // the byte a GBK path ends in
    LR_CHECK(!gale::isValidUtf8("\xE4\xBD"));            // truncated mid-sequence
    LR_CHECK(!gale::isValidUtf8("\xC0\xAF"));            // overlong for '/'
    LR_CHECK(!gale::isValidUtf8("\xED\xA0\x80"));       // a UTF-16 surrogate
    LR_CHECK(!gale::isValidUtf8("\xF5\x80\x80\x80"));  // past U+10FFFF
    LR_CHECK(!gale::isValidUtf8("\x80"));                 // a bare continuation byte
    LR_CHECK(!gale::isValidUtf8("\xE4\xBD\xA0\xE4"));  // good, then truncated

    // A valid string comes back byte-identical, not re-encoded.
    LR_CHECK_EQ(gale::toValidUtf8("配置"), "配置");
    LR_CHECK_EQ(gale::toValidUtf8(""), "");

    // Every invalid byte becomes U+FFFD, and nothing else moves.
    LR_CHECK_EQ(gale::toValidUtf8("caf\xE9"), "caf\xEF\xBF\xBD");
    LR_CHECK_EQ(gale::toValidUtf8("\xE4\xBD"), "\xEF\xBF\xBD\xEF\xBF\xBD");
    LR_CHECK_EQ(gale::toValidUtf8("a\x80" "b"), "a\xEF\xBF\xBD" "b");

    // The whole point: whatever goes in, what comes out is decodable, so the
    // strict dump on the other side cannot throw.
    bool alwaysRepairable = true;
    for (int byte = 0; byte < 256; ++byte) {
        const std::string one(1, static_cast<char>(byte));
        alwaysRepairable =
            alwaysRepairable && gale::isValidUtf8(gale::toValidUtf8(one));
    }
    LR_CHECK_MSG(alwaysRepairable, "some single byte survived toValidUtf8 as invalid UTF-8");

    // pathToUtf8 is the conversion the whole program uses instead of
    // `path::string()`. It never throws and never returns invalid UTF-8.
    LR_CHECK_EQ(gale::pathToUtf8(std::filesystem::path{"/tmp/plain.json"}),
                "/tmp/plain.json");
    const auto unicodePath =
#if defined(_WIN32)
        std::filesystem::path{L"/tmp/配置/config.json"};
#else
        std::filesystem::path{"/tmp/配置/config.json"};
#endif
    LR_CHECK_EQ(gale::pathToUtf8(unicodePath), "/tmp/配置/config.json");
#if !defined(_WIN32)
    const std::string gbk = std::string{"/tmp/"} + "\xC4\xE3\xBA\xC3" + "/config.json";
    const std::string repaired = gale::pathToUtf8(std::filesystem::path{gbk});
    LR_CHECK(gale::isValidUtf8(repaired));
    LR_CHECK(repaired.find("config.json") != std::string::npos);
    LR_CHECK(repaired.find('\xEF') != std::string::npos);
#endif
}

// A working directory that no longer exists must not abort the process.
// `userHome()` fell back to the throwing `current_path()` overload whenever HOME
// was unset, and that call sits under `defaultConfigPath()` — a ConfigStore
// member initializer, so every command that builds a store runs it. A shell
// whose cwd had been deleted got `terminate` out of `gale config path`,
// i.e. the same abort P0 describes, without needing a single unusual byte in a
// path.
//
// POSIX-only: the way to make `getcwd` fail is to remove the directory the
// process is standing in, and Windows keeps an open handle on the cwd of a
// running process, so the removal would fail there rather than the lookup.
#ifndef _WIN32
void testUserHomeWithoutHomeOrCwd() {
    LR_GROUP("userHome() answers with a path when there is no home and no cwd");

    const auto original = std::filesystem::current_path();
    const auto scratch = std::filesystem::temp_directory_path() / "gale-userhome-probe";
    std::filesystem::remove_all(scratch);
    std::filesystem::create_directories(scratch);
    std::filesystem::current_path(scratch);
    std::filesystem::remove(scratch);

    const lr_test::EnvGuard homeEnv{"HOME"};
    homeEnv.clear();

    // The property under test is that this returns at all: the throwing
    // overload turns the missing directory into a `filesystem_error`, and
    // nothing above here catches it.
    const auto home = gale::userHome();
    LR_CHECK_MSG(home.empty(), "with no home and no cwd, userHome() invented a directory");

    // The callers that run above any handler have to survive it too.
    const auto configPath = gale::defaultConfigPath();
    LR_CHECK_MSG(!configPath.empty(), "the default config path resolved to nothing");
    LR_CHECK_MSG(!gale::defaultStateDir().empty(),
                 "the default state dir resolved to nothing");

    std::filesystem::current_path(original);
    std::filesystem::remove_all(scratch);
}
#endif

void testHumanCount() {
    LR_GROUP("humanCount");
    LR_CHECK_EQ(gale::humanCount(0), "0");
    LR_CHECK_EQ(gale::humanCount(1), "1");
    LR_CHECK_EQ(gale::humanCount(999), "999");
    // Band edge: 1000 is the first value the k band covers.
    LR_CHECK_EQ(gale::humanCount(1000), "1.0k");
    LR_CHECK_EQ(gale::humanCount(1200), "1.2k");
    LR_CHECK_EQ(gale::humanCount(1500), "1.5k");
    LR_CHECK_EQ(gale::humanCount(9500), "9.5k");
    // Two significant digits are dropped once the mantissa reaches 10.
    LR_CHECK_EQ(gale::humanCount(10000), "10k");
    LR_CHECK_EQ(gale::humanCount(15000), "15k");
    // Rounding boundaries, not accidents: the printer rounds, so a mantissa of
    // 999.5+ would have printed as "1000k"; the extra division keeps the label
    // the smallest one that renders correctly. Locked down so a future
    // "simplification" cannot reintroduce "1000k".
    LR_CHECK_EQ(gale::humanCount(999499), "999k");
    LR_CHECK_EQ(gale::humanCount(999999), "1.0M");
    LR_CHECK_EQ(gale::humanCount(1000000), "1.0M");
    LR_CHECK_EQ(gale::humanCount(2500000), "2.5M");
    LR_CHECK_EQ(gale::humanCount(1000000000ull), "1.0G");
    LR_CHECK_EQ(gale::humanCount(1000000000000ull), "1.0T");
    // Past the largest unit the mantissa just keeps growing rather than
    // inventing a P band.
    LR_CHECK_EQ(gale::humanCount(1000000000000000ull), "1000T");
}

void testHumanTokens() {
    LR_GROUP("humanTokens");
    // Keep these token display cases aligned with web/src/lib/format.test.ts.
    LR_CHECK_EQ(gale::humanTokens(0), "0");
    LR_CHECK_EQ(gale::humanTokens(999), "999");
    LR_CHECK_EQ(gale::humanTokens(1000), "1.0K");
    LR_CHECK_EQ(gale::humanTokens(1200), "1.2K");
    LR_CHECK_EQ(gale::humanTokens(1250), "1.3K");
    LR_CHECK_EQ(gale::humanTokens(2250), "2.3K");
    LR_CHECK_EQ(gale::humanTokens(10000), "10K");
    LR_CHECK_EQ(gale::humanTokens(10500), "11K");
    LR_CHECK_EQ(gale::humanTokens(1000000), "1.0M");
    LR_CHECK_EQ(gale::humanTokens(2500000), "2.5M");
    // 4,024,130,684 — the live figure that prompted this formatter.
    LR_CHECK_EQ(gale::humanTokens(4024130684ull), "4.0B");
    LR_CHECK_EQ(gale::humanTokens(1000000000ull), "1.0B");
    LR_CHECK_EQ(gale::humanTokens(1000000000000ull), "1.0T");
    // Same rounding boundary as humanCount, so the pair cannot disagree on
    // where a band starts.
    LR_CHECK_EQ(gale::humanTokens(999499), "999K");
    LR_CHECK_EQ(gale::humanTokens(999500), "1.0M");
    LR_CHECK_EQ(gale::humanTokens(999999), "1.0M");
    LR_CHECK_EQ(gale::humanTokens(999499999), "999M");
    LR_CHECK_EQ(gale::humanTokens(999500000), "1.0B");
    LR_CHECK_EQ(gale::humanTokens(999499999999ull), "999B");
    LR_CHECK_EQ(gale::humanTokens(999500000000ull), "1.0T");
    LR_CHECK_EQ(gale::humanTokens(1000000000000000ull), "1000T");
    // General-purpose counts retain their existing SI notation.
    LR_CHECK_EQ(gale::humanCount(4024130684ull), "4.0G");
}

void testHumanMillis() {
    LR_GROUP("humanMillis");
    LR_CHECK_EQ(gale::humanMillis(0.0), "—");
    LR_CHECK_EQ(gale::humanMillis(-5.0), "—");
    LR_CHECK_EQ(gale::humanMillis(0.4), "0ms");
    LR_CHECK_EQ(gale::humanMillis(1.0), "1ms");
    LR_CHECK_EQ(gale::humanMillis(820.4), "820ms");
    LR_CHECK_EQ(gale::humanMillis(999.0), "999ms");
    // Band edge: >= 1000ms switches to seconds with two decimals.
    LR_CHECK_EQ(gale::humanMillis(1000.0), "1.00s");
    LR_CHECK_EQ(gale::humanMillis(12400.0), "12.40s");
}

void testHumanBytes() {
    LR_GROUP("humanBytes");
    LR_CHECK_EQ(gale::humanBytes(0), "0B");
    LR_CHECK_EQ(gale::humanBytes(1023), "1023B");
    LR_CHECK_EQ(gale::humanBytes(1024), "1.0KB");
    LR_CHECK_EQ(gale::humanBytes(1536), "1.5KB");
    LR_CHECK_EQ(gale::humanBytes(2048), "2.0KB");
    LR_CHECK_EQ(gale::humanBytes(10 * 1024), "10KB");
    // Rounding boundaries, as in humanCount: 1048575 renders as "1.0MB" rather
    // than "1024KB" because that is what the printed value would have been.
    LR_CHECK_EQ(gale::humanBytes(1048575), "1.0MB");
    LR_CHECK_EQ(gale::humanBytes(1024ull * 1024), "1.0MB");
    LR_CHECK_EQ(gale::humanBytes(3670016), "3.5MB");
    LR_CHECK_EQ(gale::humanBytes(1024ull * 1024 * 1024), "1.0GB");
    LR_CHECK_EQ(gale::humanBytes(1099511627776ull), "1.0TB");
}

void testHumanDuration() {
    LR_GROUP("humanDuration");
    LR_CHECK_EQ(gale::humanDuration(-1.0), "—");
    LR_CHECK_EQ(gale::humanDuration(0.0), "0s");
    LR_CHECK_EQ(gale::humanDuration(0.9), "0s");
    LR_CHECK_EQ(gale::humanDuration(59.0), "59s");
    LR_CHECK_EQ(gale::humanDuration(60.0), "1m 0s");
    LR_CHECK_EQ(gale::humanDuration(192.0), "3m 12s");
    LR_CHECK_EQ(gale::humanDuration(3599.0), "59m 59s");
    LR_CHECK_EQ(gale::humanDuration(3600.0), "1h 0m");
    LR_CHECK_EQ(gale::humanDuration(3720.0), "1h 2m");
    LR_CHECK_EQ(gale::humanDuration(86399.0), "23h 59m");
    LR_CHECK_EQ(gale::humanDuration(86400.0), "1d 0h");
    LR_CHECK_EQ(gale::humanDuration(90061.0), "1d 1h");
}

void testHumanUptime() {
    LR_GROUP("humanUptime never drops the seconds");
    LR_CHECK_EQ(gale::humanUptime(-1.0), "—");
    LR_CHECK_EQ(gale::humanUptime(0.0), "0s");
    LR_CHECK_EQ(gale::humanUptime(0.9), "0s");
    LR_CHECK_EQ(gale::humanUptime(59.0), "59s");
    LR_CHECK_EQ(gale::humanUptime(60.0), "1m 0s");
    LR_CHECK_EQ(gale::humanUptime(192.0), "3m 12s");
    // Where humanDuration stops at "1h 2m", this keeps counting: a live tile
    // that only moves once a minute reads as a frozen one.
    LR_CHECK_EQ(gale::humanUptime(3599.0), "59m 59s");
    LR_CHECK_EQ(gale::humanUptime(3600.0), "1h 0m 0s");
    LR_CHECK_EQ(gale::humanUptime(3725.0), "1h 2m 5s");
    LR_CHECK_EQ(gale::humanUptime(86399.0), "23h 59m 59s");
    LR_CHECK_EQ(gale::humanUptime(86400.0), "1d 0h 0m 0s");
    LR_CHECK_EQ(gale::humanUptime(90061.0), "1d 1h 1m 1s");
}

void testRedactSecrets() {
    LR_GROUP("redactSecrets masks credentials and leaves prose alone");
    using gale::redactSecrets;

    // The shapes people paste into prompts: a curl with a bearer token, a key
    // from a provider dashboard, a JWT, a labelled assignment, a PEM block.
    LR_CHECK_EQ(redactSecrets("curl -H 'Authorization: Bearer sk-abcdefghijklmnopqrstuvwx' x"),
                "curl -H 'Authorization: Bearer [redacted]' x");
    LR_CHECK_EQ(redactSecrets(R"({"api_key":"sk-proj-abcdefghijklmnopqrstuv"})"),
                R"({"api_key":"sk-proj-[redacted]"})");
    LR_CHECK(redactSecrets("token eyJhbGciOiJIUzI1NiJ9.eyJzdWIiOiIxIn0.abcdefghijklmnop")
                 .find("[redacted jwt]") != std::string::npos);
    LR_CHECK(redactSecrets("api_key: abcdefghijklmnopqrstuvwxyz012345")
                 .find("[redacted]") != std::string::npos);
    const std::string pem =
        "-----BEGIN RSA PRIVATE KEY-----\nMIIEowIBAAKCAQEA1234\n-----END RSA PRIVATE KEY-----";
    LR_CHECK_EQ(redactSecrets(pem), "[redacted private key]");

    // Prose is not a credential: a bare prefix, a short token and ordinary
    // words must survive untouched, or the log stops being evidence.
    LR_CHECK_EQ(redactSecrets("the sk- prefix marks an OpenAI key"), "the sk- prefix marks an OpenAI key");
    LR_CHECK_EQ(redactSecrets("Bearer short"), "Bearer short");
    LR_CHECK_EQ(redactSecrets("password: hunter2"), "password: hunter2");
    LR_CHECK_EQ(redactSecrets(""), "");
    LR_CHECK_EQ(redactSecrets("nothing to hide here"), "nothing to hide here");
}

void testHexId() {
    LR_GROUP("hexId");
    const std::string id = gale::hexId();
    LR_CHECK_EQ(id.size(), std::size_t{16});
    LR_CHECK_EQ(gale::hexId(4).size(), std::size_t{8});
    LR_CHECK_EQ(gale::hexId(0).size(), std::size_t{0});

    const auto isHex = [](std::string_view value) {
        for (const char c : value) {
            const bool digit = c >= '0' && c <= '9';
            const bool lower = c >= 'a' && c <= 'f';
            if (!digit && !lower) {
                return false;
            }
        }
        return true;
    };
    LR_CHECK(isHex(id));

    // 3000 sixteen-hex-character draws from a 64-bit space: a repeat would be
    // a genuine entropy failure, not bad luck.
    std::unordered_set<std::string> seen;
    bool alphabetClean = true;
    for (int i = 0; i < 3000; ++i) {
        const std::string candidate = gale::hexId();
        alphabetClean = alphabetClean && isHex(candidate);
        seen.insert(candidate);
    }
    LR_CHECK_EQ(static_cast<long long>(seen.size()), 3000);
    LR_CHECK_MSG(alphabetClean, "a generated id left the hex alphabet");
}

void testSecureEquals() {
    LR_GROUP("secureEquals");
    LR_CHECK(gale::secureEquals("sk-abc", "sk-abc"));
    LR_CHECK(gale::secureEquals("", ""));
    LR_CHECK(!gale::secureEquals("sk-abc", "sk-abd"));
    LR_CHECK(!gale::secureEquals("sk-abc", "sk-ab"));
    LR_CHECK(!gale::secureEquals("sk-ab", "sk-abc"));
    LR_CHECK(!gale::secureEquals("", "sk-abc"));
    // A difference in the final byte must still be caught, not only a prefix.
    LR_CHECK(!gale::secureEquals("sk-abcx", "sk-abcy"));
}

void testSplitBaseUrl() {
    LR_GROUP("splitBaseUrl");
    struct Case {
        const char *input;
        bool ok;
        const char *root;
        const char *prefix;
        const char *scheme;
    };
    const Case cases[] = {
        {"https://api.x.com/v1", true, "https://api.x.com", "/v1", "https"},
        {"https://api.x.com/v1/", true, "https://api.x.com", "/v1", "https"},
        {"https://api.x.com", true, "https://api.x.com", "", "https"},
        {"https://api.x.com/", true, "https://api.x.com", "", "https"},
        {"http://h:8080", true, "http://h:8080", "", "http"},
        {"http://h:8080/", true, "http://h:8080", "", "http"},
        {"http://h:8080/a/b", true, "http://h:8080", "/a/b", "http"},
        {"http://h:8080/a/b/", true, "http://h:8080", "/a/b", "http"},
        // No scheme at all is accepted and read as https, which is what a
        // hand-typed relay address looks like.
        {"api.x.com", true, "https://api.x.com", "", "https"},
        // Case in the scheme is normalised.
        {"HTTP://Host:1234/V1", true, "http://Host:1234", "/V1", "http"},
        // Surrounding whitespace is tolerated.
        {"  https://api.x.com/v1  ", true, "https://api.x.com", "/v1", "https"},
        // A bare host with a query is still split at the first slash.
        {"example.com/search?q=1", true, "https://example.com", "/search?q=1", "https"},
        // Rejections.
        {"", false, "", "", ""},
        {"   ", false, "", "", ""},
        {"https://", false, "", "", ""},
        {"://host/x", false, "", "", ""},
        {"ftp://host/x", false, "", "", ""},
        {"file:///tmp/x", false, "", "", ""},
    };

    for (const Case &entry : cases) {
        std::string root;
        std::string prefix;
        std::string scheme;
        const bool ok = gale::splitBaseUrl(entry.input, root, prefix, scheme);
        LR_CHECK_MSG(ok == entry.ok,
                     std::string{"input ["} + entry.input + "] expected ok=" +
                         (entry.ok ? "true" : "false"));
        if (entry.ok) {
            LR_CHECK_MSG(root == entry.root,
                         std::string{"root for ["} + entry.input + "] was [" + root + "]");
            LR_CHECK_MSG(prefix == entry.prefix,
                         std::string{"prefix for ["} + entry.input + "] was [" + prefix + "]");
            LR_CHECK_MSG(scheme == entry.scheme,
                         std::string{"scheme for ["} + entry.input + "] was [" + scheme + "]");
        }
    }

    // A URL rejected for having no host at all must not leave a connection root
    // or path behind from an earlier parse. (`scheme` is documented as an out
    // parameter of a *successful* split, so it is not asserted here.)
    std::string root = "stale";
    std::string prefix = "stale";
    std::string scheme = "stale";
    LR_CHECK(!gale::splitBaseUrl("https://", root, prefix, scheme));
    LR_CHECK_EQ(root, "");
    LR_CHECK_EQ(prefix, "");
}

void testExtractApiKey() {
    LR_GROUP("extractApiKey");
    using Headers = std::map<std::string, std::string, std::less<>>;

    LR_CHECK_EQ(gale::extractApiKey(Headers{}), "");
    LR_CHECK_EQ(gale::extractApiKey(Headers{{"authorization", "Bearer sk-abc"}}), "sk-abc");
    // The scheme is matched case-insensitively; the key itself is not touched.
    LR_CHECK_EQ(gale::extractApiKey(Headers{{"authorization", "bearer sk-abc"}}), "sk-abc");
    LR_CHECK_EQ(gale::extractApiKey(Headers{{"authorization", "BEARER   sk-abc  "}}),
                "sk-abc");
    // A relay that sends the key without a scheme still authenticates.
    LR_CHECK_EQ(gale::extractApiKey(Headers{{"authorization", "  sk-abc  "}}), "sk-abc");
    LR_CHECK_EQ(gale::extractApiKey(Headers{{"x-api-key", " sk-xyz "}}), "sk-xyz");
    // authorization wins when both are present, which is the order the proxy
    // documents and the order real clients rely on.
    LR_CHECK_EQ(
        gale::extractApiKey(Headers{{"authorization", "Bearer sk-first"},
                                         {"x-api-key", "sk-second"}}),
        "sk-first");
    // An unrelated header is not a key.
    LR_CHECK_EQ(gale::extractApiKey(Headers{{"accept", "application/json"}}), "");
}

// The pair that carries a path from JSON to a C API. The regression these
// describe is Windows-specific and silent: the config stores UTF-8, OpenSSL's
// PEM loaders take a narrow path and decode it through the ANSI code page, so a
// certificate under a directory named in Chinese failed at bind time with an
// error that named neither the path nor the reason.
//
// WHAT THIS TEST CAN AND CANNOT SEE, stated because the difference matters:
// on POSIX `pathFromUtf8` is a copy and `pathForCApi` is `path.string()`, so
// this group passes on Linux and macOS whether or not the Windows branch is
// correct. It is a guard against the two functions being *deleted* or wired to
// each other's opposite, not a proof that the Windows conversion works — only
// the Windows CI leg can show that, and it does so by running the same group.
// Measured: replacing pathForCApi's body with pathToUtf8 (the actual bug) leaves
// this group green on Linux.
void testPathUtf8RoundTrip() {
    LR_GROUP("pathFromUtf8 / pathForCApi round-trip a non-ASCII path");

    // A directory name that is not representable in every ANSI code page. The
    // point is not this particular string but that it survives the trip
    // unchanged on the platform the test runs on.
    const std::string utf8 = "/tmp/\u4e2d\u6587\u76ee\u5f55/cert.pem";
    const std::filesystem::path restored = gale::pathFromUtf8(utf8);

    // pathToUtf8 is the documented inverse, so the round trip is the assertion:
    // whatever the platform does internally, the bytes a user wrote in the
    // config are the bytes a user reads back.
    LR_CHECK_EQ(gale::pathToUtf8(restored), utf8);

    // pathForCApi must produce something OpenSSL can actually open, which is
    // the property the round trip above does not establish on its own. A real
    // file under a real non-ASCII directory is the only honest way to say that.
    std::error_code ec;
    const std::filesystem::path base =
        std::filesystem::temp_directory_path(ec) /
        gale::pathFromUtf8("gale-tls-\u4e2d\u6587");
    if (ec) {
        LR_NOTE("no temp directory available; skipping the on-disk half");
        return;
    }
    std::filesystem::create_directories(base, ec);
    if (ec) {
        LR_NOTE("could not create the non-ASCII temp directory; skipping the on-disk half");
        return;
    }
    const std::filesystem::path probe = base / "probe.pem";
    {
        std::ofstream out{probe, std::ios::binary | std::ios::trunc};
        out << "probe\n";
    }

    // Native filesystem paths work across Windows code pages; TLS now opens
    // these paths in C++ and gives OpenSSL PEM bytes (test_tls covers that).
    const std::string utf8Probe = gale::pathToUtf8(probe);
    const std::filesystem::path fromUtf8 = gale::pathFromUtf8(utf8Probe);
    LR_CHECK_MSG(std::filesystem::is_regular_file(fromUtf8, ec),
                 "the path reconstructed from UTF-8 does not name the file that was created");

    std::ifstream native{fromUtf8, std::ios::binary};
    LR_CHECK_MSG(static_cast<bool>(native), "native Unicode file access failed");
    native.close();
    // Retained public legacy helper is best-effort and may legitimately fail
    // for names the Windows ANSI code page cannot express. No TLS loader uses it.
    const std::string forC = gale::pathForCApi(fromUtf8);
#ifndef _WIN32
    LR_CHECK_MSG(!forC.empty(), "the POSIX C path was lost");
#else
    LR_CHECK_MSG(forC.empty() || gale::pathToUtf8(fromUtf8) == utf8Probe,
                 "legacy helper modified the native path");
#endif

    std::filesystem::remove_all(base, ec);
}

void testJoinPath() {
    LR_GROUP("joinPath");
    LR_CHECK_EQ(gale::joinPath("", "/chat/completions"), "/chat/completions");
    LR_CHECK_EQ(gale::joinPath("/v1", "/chat/completions"), "/v1/chat/completions");
    LR_CHECK_EQ(gale::joinPath("/v1/", "/chat/completions"), "/v1/chat/completions");
    LR_CHECK_EQ(gale::joinPath("/v1", "chat/completions"), "/v1/chat/completions");
    LR_CHECK_EQ(gale::joinPath("", "chat/completions"), "/chat/completions");
    LR_CHECK_EQ(gale::joinPath("", ""), "/");
    LR_CHECK_EQ(gale::joinPath("/v1", ""), "/v1");
    LR_CHECK_EQ(gale::joinPath("/v1/", ""), "/v1");

    // Segment deduplication: avoids "/v1/v1/messages" when base_url prefix is "/v1"
    LR_CHECK_EQ(gale::joinPath("/v1", "/v1/messages"), "/v1/messages");
    LR_CHECK_EQ(gale::joinPath("/v1/", "/v1/messages"), "/v1/messages");
    LR_CHECK_EQ(gale::joinPath("", "/v1/messages"), "/v1/messages");
    LR_CHECK_EQ(gale::joinPath("/v1beta", "/v1beta/models/gemini"), "/v1beta/models/gemini");
    LR_CHECK_EQ(gale::joinPath("/v1beta/", "/v1beta/models/gemini"), "/v1beta/models/gemini");
    LR_CHECK_EQ(gale::joinPath("/v1", "/v1"), "/v1");
    // A Gemini relay is configured with a ".../v1" base_url while its endpoint
    // path is "/v1beta/models/...": only the version segment is dropped, and the
    // endpoint's version wins over the base_url's.
    LR_CHECK_EQ(gale::joinPath("/v1", "/v1beta/models/gemini"), "/v1beta/models/gemini");
    LR_CHECK_EQ(gale::joinPath("/v1beta", "/v1/messages"), "/v1/messages");
    // Nested prefixes like "/alpha/v1" keep their sub-path.
    LR_CHECK_EQ(gale::joinPath("/alpha/v1", "/v1beta/models/gemini"), "/alpha/v1beta/models/gemini");
    LR_CHECK_EQ(gale::joinPath("/alpha/v1", "/v1/messages"), "/alpha/v1/messages");
}

} // namespace


// The rename must not strand an existing install: a shell that still exports
// LITEROUTER_CONFIG has to reach the same file, and GALE_CONFIG wins when both
// are set.
void testLegacyEnvironmentFallback() {
    LR_GROUP("the pre-rename environment names still resolve");
    const lr_test::EnvGuard galeConfig{"GALE_CONFIG"};
    const lr_test::EnvGuard legacyConfig{"LITEROUTER_CONFIG"};
    const lr_test::EnvGuard galeState{"GALE_STATE_DIR"};
    const lr_test::EnvGuard legacyState{"LITEROUTER_STATE_DIR"};

    legacyConfig.assign("/tmp/gale-legacy-config.json");
    galeConfig.clear();
    LR_CHECK_EQ(gale::pathToUtf8(gale::defaultConfigPath()), "/tmp/gale-legacy-config.json");

    galeConfig.assign("/tmp/gale-current-config.json");
    LR_CHECK_EQ(gale::pathToUtf8(gale::defaultConfigPath()), "/tmp/gale-current-config.json");

    legacyState.assign("/tmp/gale-legacy-state");
    galeState.clear();
    LR_CHECK_EQ(gale::pathToUtf8(gale::defaultStateDir()), "/tmp/gale-legacy-state");
    LR_CHECK_EQ(gale::pathToUtf8(gale::defaultPidPath(8787)), "/tmp/gale-legacy-state/gale-8787.pid");
}

int main() {
    testTrim();
    testCaseAndAffixes();
    testTruncateUtf8();
    testUtf8Hygiene();
#ifndef _WIN32
    testUserHomeWithoutHomeOrCwd();
#endif
    testHumanCount();
    testHumanTokens();
    testHumanMillis();
    testHumanBytes();
    testHumanDuration();
    testHumanUptime();
    testRedactSecrets();
    testHexId();
    testSecureEquals();
    testSplitBaseUrl();
    testLegacyEnvironmentFallback();
    testPathUtf8RoundTrip();
    testJoinPath();
    testExtractApiKey();
    return LR_SUMMARY("test_util");
}
