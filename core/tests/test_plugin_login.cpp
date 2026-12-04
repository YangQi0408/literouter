module;

#include "../src/lr_http.h"
#include "lr_test_check.h"
#include <openssl/sha.h>

module literouter.core;
import std;
import nlohmann.json;

#include "../src/lr_plugin_login.h"

using namespace literouter;
using namespace literouter::detail;
using json = nlohmann::json;

namespace {
int exchanges = 0;
httplib::Params last_form;
std::string exchange_url;
int oauth_exchanges = 0;
std::string jwt(std::string_view account) {
    auto payload = httplib::detail::base64_encode(json{{"https://api.openai.com/auth", {{"chatgpt_account_id", account}}}}.dump());
    std::ranges::replace(payload, '+', '-');
    std::ranges::replace(payload, '/', '_');
    while (payload.ends_with('=')) payload.pop_back();
    return "e30." + payload + ".fixture";
}

std::expected<json, std::string> mockExchange(std::string_view form) {
    ++exchanges;
    last_form.clear();
    httplib::detail::parse_query_text(form.data(), form.size(), last_form);
    if (exchanges == 1) return json{{"access_token", jwt("test-account")}, {"refresh_token", "test-refresh"}, {"expires_in", 1}};
    return json{{"access_token", jwt("test-account")}, {"refresh_token", "rotated-refresh"}, {"expires_in", 3600}};
}

std::string param(const httplib::Params &params, std::string_view key) {
    const auto it = params.find(std::string{key});
    return it == params.end() ? std::string{} : it->second;
}

std::expected<json, std::string> mockOAuth(std::string_view url, std::string_view form) {
    exchange_url = url;
    last_form.clear();
    httplib::detail::parse_query_text(form.data(), form.size(), last_form);
    if (++oauth_exchanges == 1) return json{{"token_type", "Bearer"}, {"access_token", "first"},
        {"refresh_token", "refresh"}, {"expires_in", 1}};
    return json{{"token_type", "bearer"}, {"access_token", "second"}, {"expires_in", 3600}};
}
} // namespace

int main() {
    LR_GROUP("authorization code, state, PKCE, refresh and origin restrictions");
    PluginLogins login(mockExchange);
    LR_CHECK_EQ(login.status(""), "signed_out");
    ProviderConfig configured{.base_url = std::string{kCodexBase}, .protocol = "plugin:js-codex-subscription"};
    LR_CHECK_MSG(!login.transport(configured), "transport before login");
    const auto start = login.start("codex");
    LR_CHECK_MSG(start.has_value(), start ? start->dump() : start.error());
    if (!start) return LR_SUMMARY("test_plugin_login");
    const auto id = start->value("id", ""), url = start->value("url", "");
    LR_CHECK_EQ(login.status(""), "pending");
    LR_CHECK_EQ(login.status("other"), "signed_out");
    httplib::Params authorization;
    if (const auto q = url.find('?'); q != std::string::npos) {
        httplib::detail::parse_query_text(url.data() + q + 1, url.size() - q - 1, authorization);
    }
    const auto state = param(authorization, "state");
    LR_CHECK_MSG(url.starts_with("https://auth.openai.com/oauth/authorize?") && state.size() == 43 && state != id &&
                 param(authorization, "redirect_uri") == kCodexRedirect && param(authorization, "code_challenge_method") == "S256", url);
    LR_CHECK_MSG(!login.start("codex"), "second simultaneous login accepted");
    const auto callback = std::string{kCodexRedirect} + "?state=" + state + "&code=test%2Bcode";
    LR_CHECK_MSG(!login.complete(id, "https://example.invalid/" + callback), "wrong callback origin accepted");
    LR_CHECK_MSG(!login.complete(id, callback + "&state=duplicate"), "duplicate state accepted");
    LR_CHECK_MSG(!login.complete("wrong", callback) && exchanges == 0, "unrecognized session reached exchange");
    const auto completed = login.complete(id, callback);
    LR_CHECK_EQ(login.status(""), "connected");
    LR_CHECK_MSG(completed && *completed == json({{"status", "connected"}}), completed ? completed->dump() : completed.error());
    const auto verifier = param(last_form, "code_verifier");
    std::array<unsigned char, SHA256_DIGEST_LENGTH> digest{};
    SHA256(reinterpret_cast<const unsigned char *>(verifier.data()), verifier.size(), digest.data());
    auto challenge = httplib::detail::base64_encode(std::string{reinterpret_cast<const char *>(digest.data()), digest.size()});
    std::ranges::replace(challenge, '+', '-');
    std::ranges::replace(challenge, '/', '_');
    challenge.pop_back();
    LR_CHECK_MSG(verifier.size() == 43 && challenge == param(authorization, "code_challenge") &&
                 param(last_form, "code") == "test+code" && param(last_form, "grant_type") == "authorization_code",
                 "authorization form does not match PKCE challenge");
    LR_CHECK_MSG(!login.complete(id, callback) && exchanges == 1, "authorization code replayed");
    auto invalid = configured;
    invalid.base_url = "https://example.invalid";
    LR_CHECK_MSG(!login.transport(invalid) && exchanges == 1, "credential can leave the fixed origin");
    invalid = configured;
    invalid.headers["Authorization"] = "arbitrary";
    LR_CHECK_MSG(!login.transport(invalid) && exchanges == 1, "configured header can override authorization");
    const auto transport = login.transport(configured);
    LR_CHECK_MSG(transport && transport->api_key == jwt("test-account") && transport->protocol == "openai_responses" &&
                 transport->headers.at("chatgpt-account-id") == "test-account" && configured.api_key.empty(), "invalid ephemeral transport");
    LR_CHECK_MSG(exchanges == 2 && param(last_form, "grant_type") == "refresh_token" && param(last_form, "refresh_token") == "test-refresh",
                 "expiring token was not refreshed");
    const auto next = login.start("codex");
    if (next) LR_CHECK_MSG(login.cancel(next->value("id", "")).has_value(), "cannot cancel login");
    login.clear();
    LR_CHECK_EQ(login.status(""), "signed_out");
    LR_CHECK_MSG(!login.transport(configured), "credential survives clear");

    LR_GROUP("community OAuth binds redirect, endpoint, and plugin identity");
    json manifest{{"login", {{"type", "oauth2_pkce"}, {"authorize_url", "https://auth.example.test/authorize"},
        {"token_url", "https://auth.example.test/token"}, {"client_id", "fixture-client"},
        {"redirect_uri", "http://127.0.0.1:4890/callback"}, {"base_url", "https://api.example.test/v1"},
        {"chat_path", "/chat/completions"}}}, {"providers", json::array({{{"base_url", "https://api.example.test/v1"}}})}};
    const auto spec = pluginOAuth(manifest, "fixture");
    LR_CHECK_MSG(spec && spec->has_value(), manifest.dump());
    if (!spec || !*spec) return LR_SUMMARY("test_plugin_login");
    for (const auto *bad : {"http://auth.example.test/token", "https://other@auth.example.test/token",
                             "https://auth.example.test/%2e%2e/token", "https://auth.example.test/token?extra=true"}) {
        auto broken = manifest;
        broken["login"]["token_url"] = bad;
        LR_CHECK_MSG(!pluginOAuth(broken, "fixture"), bad);
    }
    LR_CHECK_MSG(!fixedPluginPath("/models/../secrets") && !fixedPluginPath("//example.test") &&
                 !fixedPluginPath("/models?next=http://example.test"), "path escapes accepted");
    PluginLogins generic(mockExchange, mockOAuth);
    const auto &oauth = **spec;
    const auto begin = generic.start("fixture", oauth);
    LR_CHECK_EQ(generic.status("fixture"), "pending");
    LR_CHECK_EQ(generic.status(""), "signed_out");
    LR_CHECK_MSG(begin && begin->value("redirect_uri", "") == oauth.redirect_uri, "missing callback hint");
    if (!begin) return LR_SUMMARY("test_plugin_login");
    const auto generic_url = begin->value("url", "");
    const auto generic_id = begin->value("id", "");
    const auto sep = generic_url.find('?');
    httplib::Params generic_params;
    if (sep != std::string::npos) httplib::detail::parse_query_text(generic_url.data() + sep + 1, generic_url.size() - sep - 1, generic_params);
    const auto suffix = "?state=" + param(generic_params, "state") + "&code=demo";
    LR_CHECK_MSG(!generic.complete(generic_id, std::string{kCodexRedirect} + suffix) && oauth_exchanges == 0, "wrong endpoint accepted");
    const auto connected = generic.complete(generic_id, oauth.redirect_uri + suffix);
    LR_CHECK_EQ(generic.status("fixture"), "connected");
    LR_CHECK_EQ(oauth_exchanges, 1);
    LR_CHECK_MSG(connected && connected->size() == 1 && connected->value("status", "") == "connected" &&
                 exchange_url == oauth.token_url && param(last_form, "client_id") == oauth.client_id, "unexpected exchange result");
    ProviderConfig relay{.base_url = oauth.base_url};
    auto changed = oauth;
    changed.chat_path = "/different";
    LR_CHECK_MSG(!generic.transport(relay, "other", oauth) && !generic.transport(relay, "fixture", changed), "credential crossed identity");
    auto wrong = relay;
    wrong.base_url = "https://api.example.test/v2";
    LR_CHECK_MSG(!generic.transport(wrong, "fixture", oauth), "credential crossed declared base path");
    wrong = relay;
    wrong.headers["Authorization"] = "custom";
    LR_CHECK_MSG(!generic.transport(wrong, "fixture", oauth) && oauth_exchanges == 1, "custom authorization accepted");
    const auto live = generic.transport(relay, "fixture", oauth);
    LR_CHECK_MSG(live && live->api_key == "second" && relay.api_key.empty() && param(last_form, "refresh_token") == "refresh", "refresh failed");
    generic.retain({{"fixture", changed}});
    LR_CHECK_EQ(generic.status("fixture"), "signed_out");
    LR_CHECK_MSG(!generic.transport(relay, "fixture", oauth), "changed manifest did not clear credential");

    LR_GROUP("fragmented Responses SSE and terminal snapshots");
    CodexEvents events;
    LR_CHECK_MSG(events.feed("data: {\"type\":\"response.output_text.delta\",\"delta\":\"hello\"}\r") &&
                 !events.response().is_object(), "nonterminal delta completed a response");
    LR_CHECK_MSG(events.feed("\n\r\ndata: {\"type\":\"response.completed\",\"res") &&
                 events.feed("ponse\":{\"status\":\"completed\",\"output\":[]}}\n\n") &&
                 events.response().is_object(), "fragmented terminal event lost");
    CodexEvents failed;
    LR_CHECK_MSG(!failed.feed("data: {\"type\":\"response.failed\"}\n\n"), "failure event accepted");
    return LR_SUMMARY("test_plugin_login");
}
