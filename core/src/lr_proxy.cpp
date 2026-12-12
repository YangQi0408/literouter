// The proxy itself: listener, request pipeline, failover, SSE relay, telemetry.
//
// One design note the rest of the file follows from. Streaming failover has a
// constraint ordinary failover does not: once the client has received a byte of
// a streamed answer that answer is committed, because a retry would append the
// second attempt's tokens to the first's inside the same response body. So the
// gate sits at the response headers. An attempt may fail over only if it fails
// *before* headers arrive — connection error, timeout, or a retryable status.
// After that the stream belongs to the client and nothing is retried.
//
// That is why the upstream leg runs on its own thread while the server's thread
// holds the downstream sink, and why the two are joined by a bounded queue
// rather than a plain call.
module;

#include "lr_http.h"
#include <openssl/pem.h>
#include <openssl/err.h>

module gale.core;

import std;
import nlohmann.json;

#include "lr_dump.h"
#include "lr_tls.h"
#include "lr_http_tls.h"
#include "lr_js_plugins.h"
#include "lr_plugin_login.h"

namespace gale {

namespace {

using json = nlohmann::json;
namespace h = httplib;

// Liveness and readiness, which answer two different questions and are
// therefore two endpoints.
//
// Liveness ("is this process alive?") answers before any credential is
// presented, because the things that ask it hold no key — a container runtime,
// a load balancer, a systemd unit — and gating it behind `server.api_key` turns
// every such probe into a 401 and reports a healthy proxy as down. It leaks
// nothing: the body is a constant, and it says only that the listener is up.
//
// Readiness ("should traffic be sent here?") is the one that may say no: a
// proxy whose config has no enabled relay can accept a connection and still
// cannot answer a single request, and a load balancer that keeps sending to it
// is sending to a proxy that will 503. `/health` is the historical name for the
// liveness probe and keeps meaning that, so an existing healthcheck does not
// silently change behaviour.
enum class HealthProbe { None, Live, Ready };

HealthProbe healthProbeFor(std::string_view path) {
    if (path == "/health" || path == "/health/live") {
        return HealthProbe::Live;
    }
    if (path == "/health/ready") {
        return HealthProbe::Ready;
    }
    return HealthProbe::None;
}

json validationJson(const ValidationReport &report) {
    json issues = json::array();
    for (const auto &issue : report.issues) {
        issues.push_back({{"level", issue.levelName()},
                          {"path", issue.path},
                          {"message", issue.message}});
    }
    json out = json::object();
    out["ok"] = report.ok();
    out["summary"] = report.summary();
    out["issues"] = std::move(issues);
    return out;
}

// ── session affinity ────────────────────────────────────────────────────────

// How much of a conversation is hashed to identify it. Long enough that two
// different chats do not collide on a shared greeting, short enough that a long
// system prompt is not hashed whole on every request.
constexpr std::size_t kAffinityKeyChars = 4096;

// A conversation's fingerprint: the system prompt plus the first message. Those
// are the parts a chat client keeps identical from turn to turn — and the parts
// a provider's prompt cache keys on — while the tail is exactly what changes.
std::string sessionKey(const json &body) {
    std::string material;
    const auto pull = [&material](const json &node) {
        if (node.is_string()) {
            material += node.get<std::string>();
        } else if (node.is_array()) {
            for (const auto &part : node) {
                if (part.is_object() && part.contains("text") && part["text"].is_string()) {
                    material += part["text"].get<std::string>();
                }
            }
        }
    };
    if (const auto it = body.find("system"); it != body.end()) {
        pull(*it);
    }
    if (const auto it = body.find("messages");
        it != body.end() && it->is_array() && !it->empty()) {
        const auto &first = (*it)[0];
        if (first.is_object() && first.contains("content")) {
            pull(first["content"]);
        }
    }
    material.resize(std::min(material.size(), kAffinityKeyChars));
    if (material.empty()) {
        return {};
    }
    return std::format("{:016x}", std::hash<std::string>{}(material));
}

// ── Prometheus text exposition ──────────────────────────────────────────────

// A label value, escaped as the exposition format requires: a relay id is free
// text, and an unescaped quote in one would corrupt every line after it.
std::string metricLabel(std::string_view value) {
    std::string out;
    out.reserve(value.size());
    for (const char c : value) {
        switch (c) {
        case '\\': out += "\\\\"; break;
        case '"': out += "\\\""; break;
        case '\n': out += "\\n"; break;
        default: out.push_back(c); break;
        }
    }
    return out;
}

// `# TYPE`/`# HELP` then one line per sample. Counters keep their `_total`
// suffix, gauges do not, and the same snapshot the console renders is what a
// scraper reads — one source of truth for both.
std::string metricsText(const Snapshot &snapshot) {
    std::string out;
    const auto header = [&out](std::string_view name, std::string_view type, std::string_view help) {
        out += std::format("# HELP {} {}\n# TYPE {} {}\n", name, help, name, type);
    };
    const auto sample = [&out](std::string_view name, const std::string &labels, double value) {
        if (value == std::floor(value) && std::abs(value) < 1e15) {
            out += std::format("{}{} {}\n", name, labels, static_cast<long long>(value));
        } else {
            out += std::format("{}{} {:.3f}\n", name, labels, value);
        }
    };
    const auto counter = [&out](std::string_view name, const std::string &labels,
                                std::uint64_t value) {
        out += std::format("{}{} {}\n", name, labels, value);
    };

    header("gale_build_info", "gauge", "Build information; the value is always 1.");
    out += std::format("gale_build_info{{version=\"{}\"}} 1\n", metricLabel(snapshot.version));

    header("gale_running", "gauge", "1 while the listener is accepting requests.");
    sample("gale_running", "", snapshot.running ? 1 : 0);
    header("gale_uptime_seconds", "gauge", "Seconds since this listener started.");
    sample("gale_uptime_seconds", "", snapshot.uptime_sec);
    header("gale_active_requests", "gauge", "Requests currently in flight.");
    sample("gale_active_requests", "", static_cast<double>(snapshot.active_requests));
    header("gale_breakers_open", "gauge", "Relays whose breaker is open right now.");
    sample("gale_breakers_open", "", snapshot.breakers_open);

    header("gale_requests_total", "counter", "Requests finished, by outcome.");
    counter("gale_requests_total", "", snapshot.total_requests);
    counter("gale_successes_total", "", snapshot.total_success);
    counter("gale_failures_total", "", snapshot.total_failure);
    header("gale_log_entries_total", "counter",
           "Request log entries written since this instance started.");
    counter("gale_log_entries_total", "", snapshot.log_seq);
    header("gale_bytes_out_total", "counter", "Response bytes relayed to clients.");
    counter("gale_bytes_out_total", "", snapshot.bytes_out);
    header("gale_tokens_total", "counter", "Tokens reported by relays.");
    counter("gale_tokens_prompt_total", "", snapshot.tokens_prompt);
    counter("gale_tokens_completion_total", "", snapshot.tokens_completion);
    header("gale_cost_usd_total", "counter",
           "Estimated spend, from the tokens relays reported and the prices configured for "
           "them. Relays without a price contribute nothing, so this is a floor.");
    sample("gale_cost_usd_total", "", snapshot.cost_usd);
    header("gale_latency_ms_avg", "gauge",
           "Exponentially weighted average request latency, in milliseconds.");
    sample("gale_latency_ms_avg", "", snapshot.latency_ms_avg);

    header("gale_relay_requests_total", "counter", "Attempts sent to a relay.");
    header("gale_relay_successes_total", "counter", "Attempts a relay answered usefully.");
    header("gale_relay_failures_total", "counter", "Attempts a relay failed.");
    header("gale_relay_aborted_total", "counter",
           "Attempts the client abandoned, which count against nobody.");
    header("gale_relay_retries_in_total", "counter",
           "Attempts a relay absorbed after another one failed.");
    header("gale_relay_bytes_in_total", "counter", "Request bytes sent to a relay.");
    header("gale_relay_bytes_out_total", "counter", "Response bytes received from a relay.");
    header("gale_relay_tokens_prompt_total", "counter", "Prompt tokens a relay reported.");
    header("gale_relay_tokens_completion_total", "counter",
           "Completion tokens a relay reported.");
    header("gale_relay_latency_ms_last", "gauge", "Latency of a relay's last attempt.");
    header("gale_relay_latency_ms_avg", "gauge", "A relay's average latency.");
    header("gale_relay_latency_ms_p95", "gauge",
           "A relay's 95th percentile latency over its recent attempts.");
    header("gale_relay_last_used_unixtime", "gauge", "When a relay was last tried.");
    header("gale_relay_healthy", "gauge",
           "1 when a relay is usable, 0 while its breaker is open or it is disabled.");
    header("gale_relay_cooldown_seconds", "gauge",
           "Seconds left in a relay's breaker window.");
    header("gale_relay_cost_usd_total", "counter",
           "Estimated spend on this relay, from the tokens it reported and its configured "
           "prices.");
    for (const auto &stat : snapshot.providers) {
        const std::string labels = std::format("{{relay=\"{}\"}}", metricLabel(stat.provider));
        counter("gale_relay_requests_total", labels, stat.requests);
        counter("gale_relay_successes_total", labels, stat.successes);
        counter("gale_relay_failures_total", labels, stat.failures);
        counter("gale_relay_aborted_total", labels, stat.aborted);
        counter("gale_relay_retries_in_total", labels, stat.retries_in);
        counter("gale_relay_bytes_in_total", labels, stat.bytes_in);
        counter("gale_relay_bytes_out_total", labels, stat.bytes_out);
        counter("gale_relay_tokens_prompt_total", labels, stat.tokens_prompt);
        counter("gale_relay_tokens_completion_total", labels, stat.tokens_completion);
        sample("gale_relay_latency_ms_last", labels, stat.latency_ms_last);
        sample("gale_relay_latency_ms_avg", labels, stat.latency_ms_avg);
        sample("gale_relay_latency_ms_p95", labels, stat.latency_ms_p95);
        sample("gale_relay_last_used_unixtime", labels, stat.last_used_unix);
        sample("gale_relay_cost_usd_total", labels, stat.cost_usd);
    }
    for (const auto &health : snapshot.health) {
        const std::string labels = std::format("{{relay=\"{}\"}}", metricLabel(health.provider));
        sample("gale_relay_healthy", labels,
               health.state == ProviderHealth::State::Healthy ? 1 : 0);
        sample("gale_relay_cooldown_seconds", labels, health.cooldown_remaining);
    }
    header("gale_cache_enabled", "gauge",
           "1 while the local response cache is storing answers.");
    sample("gale_cache_enabled", "", snapshot.cache_enabled ? 1 : 0);
    header("gale_cache_hits_total", "counter",
           "Requests answered from the local response cache without asking a relay.");
    counter("gale_cache_hits_total", "", snapshot.cache_hits);
    header("gale_cache_misses_total", "counter",
           "Cache lookups that found nothing usable, including expired entries.");
    counter("gale_cache_misses_total", "", snapshot.cache_misses);
    header("gale_cache_entries", "gauge", "Answers currently held in the cache.");
    sample("gale_cache_entries", "", static_cast<double>(snapshot.cache_entries));
    return out;
}

constexpr std::size_t kMaxRequestBody = 64ull * 1024 * 1024;

#include "lr_media.h"
// How much un-drained upstream data may sit in a bridge before the reader stops
// pulling. Bounded so a fast relay cannot balloon the process, high enough that
// an ordinary token cadence never blocks.
constexpr std::size_t kStreamHighWatermark = 64 * 1024;

// Duplicated from lr_upstream.cpp rather than shared: the two units have no
// common internal header on purpose (see the note in that file), and a switch
// over an enum is cheaper to repeat than to route through the module interface.
std::string errorText(h::Error error) {
    switch (error) {
    case h::Error::Success: return "success";
    case h::Error::Unknown: return "unknown error";
    case h::Error::Connection: return "connection failed";
    case h::Error::BindIPAddress: return "cannot bind local address";
    case h::Error::Read: return "read error";
    case h::Error::Write: return "write error";
    case h::Error::ExceedRedirectCount: return "too many redirects";
    case h::Error::Canceled: return "canceled";
    case h::Error::SSLConnection: return "TLS handshake failed";
    case h::Error::SSLLoadingCerts: return "cannot load CA certificates";
    case h::Error::SSLServerVerification: return "upstream certificate rejected";
    case h::Error::SSLServerHostnameVerification: return "upstream certificate hostname mismatch";
    case h::Error::Compression: return "compression error";
    case h::Error::ConnectionTimeout: return "connection timed out";
    case h::Error::ProxyConnection: return "proxy connection failed";
    case h::Error::ConnectionClosed: return "upstream closed the connection";
    case h::Error::Timeout: return "upstream timed out";
    case h::Error::ResourceExhaustion: return "out of resources";
    case h::Error::UnsupportedContentEncoding: return "unsupported content encoding";
    default: return "transport error";
    }
}

bool ciEqual(std::string_view a, std::string_view b) {
    return a.size() == b.size() && toLower(a) == toLower(b);
}

bool isSensitiveHeader(std::string_view name, std::string_view value) {
    const std::string key = toLower(name);
    const std::string text = toLower(trim(value));
    return key == "authorization" || key == "proxy-authorization" ||
           key == "api-key" || key == "x-api-key" || key == "x-goog-api-key" ||
           endsWith(key, "-key") || endsWith(key, "_key") || key.find("apikey") != std::string::npos ||
           key.find("token") != std::string::npos || key.find("secret") != std::string::npos ||
           key.find("password") != std::string::npos || key.find("auth") != std::string::npos ||
           startsWith(text, "bearer ") || startsWith(text, "basic ") ||
           (isSecretReference(value) && value.find(":-") != std::string_view::npos);
}

constexpr std::array<std::pair<const char *, std::string ProviderConfig::*>, 4> kProviderSecrets{{
    {"api_key", &ProviderConfig::api_key},
    {"aws_access_key", &ProviderConfig::aws_access_key},
    {"aws_secret_key", &ProviderConfig::aws_secret_key},
    {"aws_session_token", &ProviderConfig::aws_session_token},
}};

bool isSafeSecretReference(std::string_view raw) {
    const std::string text = trim(raw);
    const std::string name = secretReferenceName(text);
    if (name.empty()) return false;
    const auto letter = [](char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_'; };
    if (!letter(name.front()) || !std::ranges::all_of(name, [&](char c) { return letter(c) || (c >= '0' && c <= '9'); })) return false;
    return text == "$" + name || text == "${" + name + "}";
}

void hideConfigSecret(json &entry, const std::string &field) {
    const std::string raw = entry.value(field, std::string{});
    if (raw.empty()) return;
    if (isSafeSecretReference(raw)) {
        entry[field + "_source"] = "env";
    } else {
        entry[field] = "";
        entry[field + "_source"] = "literal";
    }
}

void inheritStoredProviderSecrets(ProviderConfig &provider, const json &entry,
                                  const ProviderConfig *stored) {
    for (const auto &[field, member] : kProviderSecrets) {
        if (entry.value(std::string{field} + "_clear", false)) {
            (provider.*member).clear();
        } else if ((provider.*member).empty() && stored != nullptr) {
            provider.*member = stored->*member;
        }
    }
    for (auto &[name, value] : provider.headers) {
        bool clearing = false;
        if (const auto flags = entry.find("headers_clear");
            flags != entry.end() && flags->is_array()) {
            for (const auto &flag : *flags) {
                if (flag.is_string() && ciEqual(name, flag.get<std::string>())) clearing = true;
            }
        }
        if (!value.empty() || clearing || stored == nullptr) continue;
        for (const auto &[old_name, old_value] : stored->headers) {
            if (ciEqual(name, old_name) && isSensitiveHeader(old_name, old_value)) {
                value = old_value;
                break;
            }
        }
    }
}

bool safeAdminWrite(const h::Request &req) {
    if (req.method == "GET" || req.method == "HEAD" || req.method == "OPTIONS") return true;
    if (toLower(req.get_header_value("Sec-Fetch-Site")) == "cross-site") return false;
    if (!req.has_header("Origin")) return true; // CLI and non-browser admin clients.
    const std::string origin = toLower(trim(req.get_header_value("Origin")));
    const auto scheme_end = origin.find("://");
    if (scheme_end == std::string::npos) return false;
    const auto scheme = origin.substr(0, scheme_end);
    if (scheme != "http" && scheme != "https") return false;
    const std::string transport = req.ssl != nullptr ? "https" : "http";
    if (scheme != transport && !(transport == "http" && scheme == "https" &&
                                toLower(req.get_header_value("X-Forwarded-Proto")) == "https")) return false;
    const std::string authority = origin.substr(scheme_end + 3);
    if (authority.empty() || authority.find_first_of("/@?#\\ \t\r\n") != std::string::npos) return false;
    const auto canonical = [&scheme](std::string host) {
        const std::string port = scheme == "https" ? ":443" : ":80";
        if (endsWith(host, port)) host.resize(host.size() - port.size());
        return host;
    };
    // Use the actual HTTP authority so a same-origin reverse proxy remains usable.
    return canonical(authority) == canonical(toLower(trim(req.get_header_value("Host"))));
}

ProviderConfig providerForRequest(const ProviderConfig &provider, const h::Request &req) {
    // Business headers, including unknown SDK/relay extensions, survive by
    // default. Credentials and transport metadata belong to this hop: the
    // upstream key, body, destination and compression can all be different.
    static constexpr std::string_view kLocalHeaders[]{
        "authorization", "x-api-key", "api-key", "x-goog-api-key", "cookie",
        "host", "connection", "keep-alive", "proxy-connection", "proxy-authenticate",
        "proxy-authorization", "te", "trailer", "transfer-encoding", "upgrade",
        "accept", "accept-encoding", "content-type", "content-length", "content-encoding",
        "expect", "content-md5", "digest", "content-digest", "repr-digest",
        "forwarded", "x-forwarded-for", "x-forwarded-host", "x-forwarded-proto",
        "x-forwarded-port", "x-real-ip", "x-amz-date", "x-amz-content-sha256",
        "x-amz-security-token", "access-control-request-method", "access-control-request-headers",
    };
    std::set<std::string, std::less<>> connection_headers;
    for (const auto &[name, value] : req.headers) {
        if (!ciEqual(name, "connection")) continue;
        std::string_view remaining = value;
        while (!remaining.empty()) {
            const auto comma = remaining.find(',');
            const std::string token = toLower(trim(remaining.substr(0, comma)));
            if (!token.empty()) connection_headers.insert(token);
            if (comma == std::string_view::npos) break;
            remaining.remove_prefix(comma + 1);
        }
    }
    const WireShape shape = wireShapeOf(provider.protocol);
    const auto allowed = [shape, scripted = detail::isPluginProtocol(provider.protocol),
                          &connection_headers](std::string_view name) {
        if (connection_headers.contains(name) ||
            std::ranges::find(kLocalHeaders, name) != std::end(kLocalHeaders)) {
            return false;
        }
        // A protocol conversion does not make the destination understand the
        // source API's negotiation or account-selection headers.
        if (name == "openai-beta" || name == "openai-organization" || name == "openai-project") {
            return !scripted && (shape == WireShape::OpenAi || shape == WireShape::Responses);
        }
        if (name == "anthropic-version" || name == "anthropic-beta") {
            return shape == WireShape::Anthropic;
        }
        return true;
    };

    ProviderConfig forwarded = provider;
    forwarded.headers.clear();
    for (const auto &[name, value] : req.headers) {
        const std::string key = toLower(name);
        if (!allowed(key)) continue;
        const auto [entry, inserted] = forwarded.headers.try_emplace(key, value);
        // Beta negotiation is a comma-separated list, so every repeated
        // field contributes features. Other headers keep their first value.
        if (!inserted && (key == "anthropic-beta" || key == "openai-beta")) {
            entry->second += ", " + value;
        }
    }
    // Normalize once so both transports receive the same single value. An
    // explicit relay setting always wins, including differently cased names.
    for (const auto &[name, value] : provider.headers) {
        if (!name.empty()) forwarded.headers.insert_or_assign(toLower(name), value);
    }
    return forwarded;
}

std::string requestCacheKey(const h::Request &req, const AppConfig &config,
                            const std::vector<Candidate> &candidates,
                            std::string_view protocol, std::string_view model,
                            std::string_view body) {
    const auto append = [](std::string &out, std::string_view field) {
        out += std::format("{}:", field.size());
        out.append(field);
    };
    std::vector<std::string> contexts;
    for (const auto &candidate : candidates) {
        const auto *provider = config.provider(candidate.provider);
        if (provider == nullptr || !provider->enabled) continue;
        const auto forwarded = providerForRequest(*provider, req);
        std::string context;
        append(context, candidate.provider);
        append(context, candidate.model);
        append(context, provider->base_url);
        append(context, provider->protocol);
        // Endpoint and credential edits apply immediately, even while an old
        // answer is still inside its TTL. Use the actual derived path so Azure
        // API versions and Vertex project/location changes cannot reuse it.
        const std::string_view upstream_model = candidate.model.empty()
            ? model : std::string_view{candidate.model};
        append(context, resolveChatPath(*provider, upstream_model, false));
        append(context, provider->embeddings_path);
        append(context, provider->api_key);
        append(context, provider->credentials_file);
        append(context, provider->region);
        append(context, provider->aws_access_key);
        append(context, provider->aws_secret_key);
        append(context, provider->aws_session_token);
        for (const auto &[name, value] : forwarded.headers) {
            append(context, name);
            append(context, value);
        }
        contexts.push_back(std::move(context));
    }
    // A business header can change the answer without changing the JSON body.
    // Hash the actual forwarded values (after overrides), sorted independently
    // of breaker/latency ordering. Length prefixes prevent ambiguous joins.
    std::ranges::sort(contexts);
    std::string material{"gale-request-with-headers-v1"};
    append(material, req.path);
    // The same-protocol path forwards the whole original body. Its cache key
    // must retain fields the cross-protocol adapter does not understand, such
    // as a Responses previous_response_id or a future vendor extension.
    append(material, body);
    for (const auto &context : contexts) append(material, context);
    return ResponseCache::keyFor(protocol, model, material);
}

bool headerExists(const std::vector<std::pair<std::string, std::string>> &headers,
                  std::string_view name) {
    return std::ranges::any_of(headers, [name](const auto &entry) {
        return ciEqual(entry.first, name);
    });
}

std::string headerValue(const std::vector<std::pair<std::string, std::string>> &headers,
                        std::string_view name) {
    for (const auto &[key, value] : headers) {
        if (ciEqual(key, name)) {
            return value;
        }
    }
    return {};
}

std::string headerValue(const std::map<std::string, std::string> &headers,
                        std::string_view name) {
    for (const auto &[key, value] : headers) {
        if (ciEqual(key, name)) {
            return value;
        }
    }
    return {};
}

// Both of these classify an answer, and the same classification also decides
// whether the hop may be retried — so the rules live in lr_upstream.cpp, next to
// classifyUpstreamFailure(), and these are only the header-container adapters.
// One copy of the rules is what stops "the proxy said WAF, the retry gate said
// not worth retrying" from becoming possible.
template <typename HeadersT>
bool isHtmlResponse(const HeadersT &headers, std::string_view body) {
    return isHtmlResponseBody(headerValue(headers, "content-type"), body);
}

template <typename HeadersT>
bool isCloudflareBlocked(int status, const HeadersT &headers, std::string_view body) {
    return isCloudflareBlockedBody(status, headerValue(headers, "server"),
                                   headerValue(headers, "cf-ray"), body);
}

std::string stripTags(std::string_view html) {
    std::string out;
    bool in_tag = false;
    for (char c : html) {
        if (c == '<') {
            in_tag = true;
        } else if (c == '>') {
            in_tag = false;
            if (!out.empty() && out.back() != ' ') {
                out.push_back(' ');
            }
        } else if (!in_tag) {
            if (c == '\r' || c == '\n' || c == '\t' || c == ' ') {
                if (!out.empty() && out.back() != ' ') {
                    out.push_back(' ');
                }
            } else {
                out.push_back(c);
            }
        }
    }
    return trim(out);
}

std::string extractTagContent(std::string_view html, std::string_view tag) {
    const std::string lower = toLower(html);
    const std::string open = "<" + toLower(tag);
    const std::string close = "</" + toLower(tag) + ">";

    const std::size_t start = lower.find(open);
    if (start == std::string::npos) {
        return {};
    }
    const std::size_t open_close = html.find('>', start);
    if (open_close == std::string::npos) {
        return {};
    }
    const std::size_t end = lower.find(close, open_close + 1);
    if (end == std::string::npos) {
        return {};
    }
    return stripTags(html.substr(open_close + 1, end - open_close - 1));
}

template <typename HeadersT>
std::string summarizeHtmlError(std::string_view provider_id, int status,
                               const HeadersT &headers, std::string_view body) {
    const std::string cf_ray = headerValue(headers, "cf-ray");
    const bool is_cf_block = isCloudflareBlocked(
        status, headers, body);

    const std::string title = extractTagContent(body, "title");
    const std::string h1 = extractTagContent(body, "h1");
    const std::string h2 = extractTagContent(body, "h2");

    std::string detail;
    if (!h1.empty()) {
        detail = h1;
        if (!h2.empty() && h2 != h1) {
            detail += " — " + h2;
        }
    } else if (!title.empty()) {
        detail = title;
    } else {
        detail = truncateUtf8(stripTags(body), 160);
    }

    std::string prefix;
    if (is_cf_block) {
        prefix = "Cloudflare WAF / protection blocked request";
    } else {
        prefix = std::format("Upstream returned HTTP {} with HTML error", status);
    }

    std::string msg;
    if (!detail.empty()) {
        msg = std::format("{} from `{}`: {}", prefix, provider_id, detail);
    } else {
        msg = std::format("{} from `{}`", prefix, provider_id);
    }

    if (!cf_ray.empty()) {
        msg += std::format(" (Ray ID: {})", cf_ray);
    }
    return msg;
}

// Headers that belong to one hop and must not be forwarded: the connection
// framing either side negotiated, and the length/encoding of a body the client
// library has already decoded.
bool isHopByHop(std::string_view name) {
    static constexpr std::array<std::string_view, 11> names{
        "connection",          "keep-alive", "proxy-authenticate", "proxy-authorization",
        "te",                  "trailer",    "transfer-encoding",  "upgrade",
        "content-length",      "content-encoding", "set-cookie",
    };
    return std::ranges::any_of(names, [name](std::string_view candidate) {
        return ciEqual(candidate, name);
    });
}

std::string contentTypeOf(const UpstreamResult &result) {
    if (const auto it = result.headers.find("content-type"); it != result.headers.end()) {
        return it->second;
    }
    return "application/json";
}

std::string contentTypeOf(const std::vector<std::pair<std::string, std::string>> &headers) {
    const std::string value = headerValue(headers, "content-type");
    return value.empty() ? std::string{"application/json"} : value;
}

// How much of a relay's own error body is worth keeping. Long enough for a real
// diagnostic, short enough that a misbehaving relay cannot make the proxy
// buffer a megabyte before answering.
constexpr std::size_t kMaxErrorBody = 64 * 1024;

json errorBody(std::string message, std::string type, std::string code) {
    json error = json::object();
    error["message"] = std::move(message);
    error["type"] = std::move(type);
    error["code"] = std::move(code);
    json root = json::object();
    root["error"] = std::move(error);
    return root;
}

void sendError(h::Response &res, int status, std::string message,
               std::string type = "invalid_request_error",
               std::string code = "invalid_request") {
    res.status = status;
    res.set_content(dumpJson(errorBody(std::move(message), std::move(type), std::move(code))),
                    "application/json");
}

// ── streaming bridge ─────────────────────────────────────────────────────────

// Handoff between the upstream reader thread and the server's response thread.
//
// The reader pushes chunks, the chunked-content provider pops them. The queue is
// bounded (the reader waits when it is full) so a fast relay cannot outrun a
// slow client's socket buffer. `aborted` is the downstream-to-upstream cancel
// signal: when the client hangs up, the provider sets it and calls
// `Client::stop()` so the reader is not left blocked on a socket nobody wants.
struct StreamBridge {
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<std::string> queue;
    std::size_t queued_bytes = 0;

    bool headers_ready = false;
    bool finished = false;
    bool aborted = false;

    int status = 0;
    // When the relay's first response byte arrived, which is where its own
    // thinking time ends and the streaming of the answer begins.
    double headers_unix = 0.0;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string error;
    // The transport's own code, not just its text: the retry below is only for
    // the one error that means nothing was sent, and a string cannot say that.
    h::Error error_code = h::Error::Success;

    std::shared_ptr<h::Client> client;
    std::atomic<std::uint64_t> bytes_out{0};
};

// A relay's recent latencies, for the p95 the console shows. Kept here rather
// than in ProviderStat because it is a window over the last attempts, not a
// lifetime total — and it has no business being written to the state file.
struct LatencyWindow {
    static constexpr std::size_t kDepth = 64;
    std::array<double, kDepth> samples{};
    std::size_t count = 0;
    std::size_t next = 0;

    void add(double ms) {
        samples[next] = ms;
        next = (next + 1) % kDepth;
        if (count < kDepth) {
            ++count;
        }
    }

    double p95() const {
        if (count == 0) {
            return 0.0;
        }
        std::array<double, kDepth> sorted{};
        std::copy_n(samples.begin(), count, sorted.begin());
        // Nearest-rank: the smallest sample at or above 95% of the window, so
        // the value is always one the relay actually served.
        const std::size_t rank =
            static_cast<std::size_t>(std::ceil(0.95 * static_cast<double>(count))) - 1;
        std::nth_element(sorted.begin(), sorted.begin() + static_cast<long>(rank),
                         sorted.begin() + static_cast<long>(count));
        return sorted[rank];
    }
};

// The window an upstream asked for in `Retry-After`, in seconds.
//
// Only the delta-seconds form is read: it is what the APIs and relays this
// speaks to send, and leaving the date form unparsed costs nothing worse than
// the configured cooldown. The value is capped so a relay having a bad day
// cannot park itself for a week. Templated because the buffered path carries its
// headers as a map and the streamed bridge as a vector.
template <typename Headers>
double retryAfterSeconds(const Headers &headers) {
    constexpr double kMaxRetryAfter = 86400.0;
    const std::string raw = trim(headerValue(headers, "retry-after"));
    if (raw.empty()) {
        return 0.0;
    }
    long long seconds = 0;
    const auto *begin = raw.data();
    const auto *end = begin + raw.size();
    const auto parsed = std::from_chars(begin, end, seconds);
    if (parsed.ec != std::errc{} || parsed.ptr != end || seconds <= 0) {
        return 0.0;
    }
    return std::min<double>(static_cast<double>(seconds), kMaxRetryAfter);
}

// This process's id, for the pid file. There is no portable spelling of it, and
// both headers arrive with httplib.h, which this unit already includes.
std::int64_t currentProcessId() {
#ifdef _WIN32
    return static_cast<std::int64_t>(::GetCurrentProcessId());
#else
    return static_cast<std::int64_t>(::getpid());
#endif
}

// ── single instance ─────────────────────────────────────────────────────────

// ── admin transport ─────────────────────────────────────────────────────────

// True when `root` names this machine. `serve`'s pre-bind instance check and
// `status` both talk to a loopback gale, and tunnelling that through a
// corporate proxy would break the two commands that have to work before
// anything else does.
bool isLoopbackRoot(std::string_view root) {
    const auto sep = root.find("://");
    std::string_view authority = sep == std::string_view::npos ? root : root.substr(sep + 3);
    if (const auto slash = authority.find('/'); slash != std::string_view::npos) {
        authority = authority.substr(0, slash);
    }
    std::string_view host = authority;
    // A bracketed IPv6 literal keeps its brackets; anything else loses the port.
    if (host.size() >= 2 && host.front() == '[') {
        if (const auto close = host.find(']'); close != std::string_view::npos) {
            host = host.substr(0, close + 1);
        }
    } else if (const auto colon = host.rfind(':'); colon != std::string_view::npos) {
        host = host.substr(0, colon);
    }
    return host == "127.0.0.1" || host == "localhost" || host == "[::1]" ||
           host == "::1" || startsWith(host, "127.");
}

// The transport half of an admin client, which the three admin clients below
// share so a change here cannot reach only two of them: the trust store, and the
// upstream proxy. Timeouts stay with each caller because they differ — the
// instance check waits on a peer that may be mid-start, the admin calls do not.
void applyAdminTransport(h::Client &client, std::string_view root) {
    if (const auto bundle = resolveCaBundle(); !bundle.empty() && startsWith(root, "https://")) {
        detail::applyCaBundle(client, bundle);
    }
    client.enable_server_certificate_verification(true);

    // A remote instance behind the corporate proxy is reached through it, the
    // same way a relay is; a loopback one never is.
    if (isLoopbackRoot(root)) {
        return;
    }
    if (const UpstreamProxy proxy = resolveUpstreamProxy(); proxy.enabled) {
        client.set_proxy(proxy.host, proxy.port);
        if (!proxy.username.empty()) {
            client.set_proxy_basic_auth(proxy.username, proxy.password);
        }
        if (const auto no_proxy = resolveNoProxyList(); !no_proxy.empty()) {
            client.set_no_proxy(no_proxy);
        }
    }
}

// A gale already answering on this address, if there is one.
//
// Identify the other end before binding so the error can name its pid and
// explain how to stop it. Older listeners used httplib's SO_REUSEPORT default;
// current listeners disable port sharing so an unverifiable HTTPS health probe
// cannot accidentally let two processes split traffic. A failed probe defers
// to the OS bind check rather than implying that the port is free.
std::string existingInstance(const ServerConfig &server,
                             const std::filesystem::path &pid_path) {
    const std::string &host = server.host;
    const int port = server.port;
    // 0.0.0.0 and :: are bind addresses, not destinations.
    const bool wildcard = host.empty() || host == "0.0.0.0" || host == "::" || host == "[::]";
    ServerConfig target = server;
    if (wildcard) target.host = (host == "::" || host == "[::]") ? "::1" : "127.0.0.1";
    h::Client client{serverBaseUrl(target)};
    if (!client.is_valid()) return {};
    applyAdminTransport(client, serverBaseUrl(target));
    client.set_connection_timeout(0, 400000);
    client.set_read_timeout(0, 400000);
    const auto res = client.Get("/health");
    if (!res || res->status != 200) {
        return {};
    }
    const std::string &body = res->body;
    if (body.find("\"status\"") == std::string::npos || body.find("ok") == std::string::npos) {
        return {};
    }

    // The pid file is a courtesy, not the detector: it is what turns "something
    // is there" into "that process is there".
    std::string holder;
    if (std::ifstream input{pid_path, std::ios::binary}; input) {
        const std::string text{std::istreambuf_iterator<char>{input},
                               std::istreambuf_iterator<char>{}};
        const json doc = json::parse(text, nullptr, false);
        if (!doc.is_discarded() && doc.is_object() && doc.value("pid", 0) > 0) {
            holder = std::format(" (pid {})", doc.value("pid", 0));
        }
    }
    return std::format("{}:{} already answers as a gale listener{}; refusing to share the "
                       "port — stop that instance, or serve this one on another port",
                       host, port, holder);
}

// The config is saved by writing a temp file in its own directory and renaming
// it (see ConfigStore::saveAs), so "can the config be saved" is really "does
// that directory accept a new file". Probed once when the path is chosen: the
// answer cannot change under a running process, and the console would rather
// know it up front than learn it from a 500 after the user clicks Save.
bool configTargetWritable(const std::string &path) {
    if (path.empty()) {
        return false;
    }
    std::error_code ec;
    std::filesystem::path destination = pathFromUtf8(path);
    if (const auto status = std::filesystem::symlink_status(destination, ec);
        !ec && std::filesystem::is_symlink(status)) {
        destination = std::filesystem::canonical(destination, ec);
        if (ec) {
            return false;
        }
    }
    // A path that names a directory is not writable as a file; saveAs refuses it
    // for the same reason, and the probe must not report otherwise just because
    // the directory's parent accepts a temp file.
    if (std::filesystem::is_directory(destination, ec)) {
        return false;
    }
    std::filesystem::path parent = destination.parent_path();
    if (parent.empty()) {
        parent = ".";
    }
    // A uniquely named temp file, then removed. The nonce is only there so a
    // stray probe can never be mistaken for, or clobber, a real file.
    const std::filesystem::path probe =
        parent / std::format(".gale-write-probe-{}",
                             std::chrono::steady_clock::now().time_since_epoch().count());
    std::ofstream output{probe, std::ios::binary | std::ios::trunc};
    if (!output) {
        return false;
    }
    output.close();
    std::filesystem::remove(probe, ec);
    return true;
}

// The listening process's own record: who is on this port, since when, and with
// which config. Written after the bind (the bound port is what identifies the
// instance) and removed by stop().
bool writePidFile(const std::filesystem::path &path, const ServerConfig &server,
                  const std::string &config_path) {
    // Called from start(), above which there is no handler: an exception here
    // would abort a proxy that has already bound its port and is about to
    // serve. `dumpJson` cannot throw on the bytes any more, but this stays
    // because the file is a courtesy — the same reason the failed-open branch
    // below returns false rather than failing the start.
    try {
        std::error_code ec;
        if (!path.parent_path().empty()) {
            std::filesystem::create_directories(path.parent_path(), ec);
        }
        json doc = json::object();
        doc["pid"] = static_cast<std::int64_t>(currentProcessId());
        doc["port"] = server.port;
        doc["base_url"] = serverBaseUrl(server);
        doc["started_unix"] = nowUnix();
        doc["config"] = config_path;
        std::ofstream output{path, std::ios::binary | std::ios::trunc};
        if (!output) {
            return false; // a courtesy file is never a reason to refuse to listen
        }
        const std::string text = dumpJson(doc, 2) + "\n";
        output.write(text.data(), static_cast<std::streamsize>(text.size()));
        output.flush();
        return static_cast<bool>(output);
    } catch (const std::exception &) {
        return false;
    } catch (...) {
        return false;
    }
}

// ── log ring ─────────────────────────────────────────────────────────────────

// The one place the persisted telemetry document is shaped, and the reason the
// two readers below exist at all: `fetchStatus` / `fetchLogs` parse the same
// objects off the wire that the state file writes to disk.
ProviderStat providerStatFromJson(const json &item) {
    ProviderStat stat;
    stat.provider = item.value("provider", std::string{});
    stat.requests = item.value("requests", std::uint64_t{0});
    stat.successes = item.value("successes", std::uint64_t{0});
    stat.failures = item.value("failures", std::uint64_t{0});
    stat.aborted = item.value("aborted", std::uint64_t{0});
    stat.retries_in = item.value("retries_in", std::uint64_t{0});
    stat.bytes_out = item.value("bytes_out", std::uint64_t{0});
    stat.bytes_in = item.value("bytes_in", std::uint64_t{0});
    stat.tokens_prompt = item.value("tokens_prompt", std::uint64_t{0});
    stat.tokens_completion = item.value("tokens_completion", std::uint64_t{0});
    stat.latency_ms_last = item.value("latency_ms_last", 0.0);
    stat.latency_ms_avg = item.value("latency_ms_avg", 0.0);
    stat.latency_ms_p95 = item.value("latency_ms_p95", 0.0);
    stat.last_used_unix = item.value("last_used_unix", 0.0);
    stat.cost_usd = item.value("cost_usd", 0.0);
    return stat;
}

ModelStat modelStatFromJson(const json &item) {
    ModelStat stat;
    stat.model = item.value("model", std::string{});
    stat.requests = item.value("requests", std::uint64_t{0});
    stat.successes = item.value("successes", std::uint64_t{0});
    stat.failures = item.value("failures", std::uint64_t{0});
    stat.tokens_prompt = item.value("tokens_prompt", std::uint64_t{0});
    stat.tokens_completion = item.value("tokens_completion", std::uint64_t{0});
    stat.cost_usd = item.value("cost_usd", 0.0);
    stat.latency_ms_avg = item.value("latency_ms_avg", 0.0);
    stat.last_used_unix = item.value("last_used_unix", 0.0);
    return stat;
}

TrafficBucket trafficBucketFromJson(const json &item) {
    TrafficBucket bucket;
    bucket.hour_unix = item.value("hour_unix", 0.0);
    bucket.bucket_sec = item.value("bucket_sec", 3600);
    bucket.requests = item.value("requests", std::uint64_t{0});
    bucket.successes = item.value("successes", std::uint64_t{0});
    bucket.failures = item.value("failures", std::uint64_t{0});
    bucket.bytes_out = item.value("bytes_out", std::uint64_t{0});
    bucket.tokens_prompt = item.value("tokens_prompt", std::uint64_t{0});
    bucket.tokens_completion = item.value("tokens_completion", std::uint64_t{0});
    bucket.cost_usd = item.value("cost_usd", 0.0);
    return bucket;
}

LogEntry logEntryFromJson(const json &item) {
    LogEntry entry;
    entry.seq = item.value("seq", std::uint64_t{0});
    entry.time_unix = item.value("time_unix", 0.0);
    entry.level = item.value("level", std::string{"info"});
    entry.request_id = item.value("request_id", std::string{});
    entry.kind = item.value("kind", std::string{});
    entry.method = item.value("method", std::string{});
    entry.path = item.value("path", std::string{});
    entry.ingress_protocol = item.value("ingress_protocol", std::string{});
    entry.client_ip = item.value("client_ip", std::string{});
    entry.user_agent = item.value("user_agent", std::string{});
    entry.model = item.value("model", std::string{});
    entry.provider = item.value("provider", std::string{});
    entry.upstream_model = item.value("upstream_model", std::string{});
    entry.upstream_protocol = item.value("upstream_protocol", std::string{});
    entry.status = item.value("status", 0);
    entry.stream = item.value("stream", false);
    entry.failover = item.value("failover", false);
    entry.attempt = item.value("attempt", 1);
    entry.attempts_total = item.value("attempts_total", 1);
    entry.latency_ms = item.value("latency_ms", 0.0);
    entry.wait_ms = item.value("wait_ms", 0.0);
    entry.ttfb_ms = item.value("ttfb_ms", 0.0);
    entry.stream_ms = item.value("stream_ms", 0.0);
    entry.request_bytes = item.value("request_bytes", std::uint64_t{0});
    entry.bytes = item.value("bytes", std::uint64_t{0});
    entry.prompt_tokens = item.value("prompt_tokens", std::uint64_t{0});
    entry.completion_tokens = item.value("completion_tokens", std::uint64_t{0});
    entry.cost_usd = item.value("cost_usd", 0.0);
    entry.cache_status = item.value("cache_status", std::string{});
    entry.message = item.value("message", std::string{});
    entry.request_body = item.value("request_body", std::string{});
    entry.response_body = item.value("response_body", std::string{});
    return entry;
}

// How often a dirty telemetry document reaches the disk, and how much of the
// ring goes with it. A ring can be configured to 100k entries; rewriting that
// on a timer would be a write amplifier, and the file only has to be deep
// enough for a restarted console to open on the recent past.
constexpr auto kStateFlushInterval = std::chrono::seconds{3};
constexpr std::size_t kPersistedLogEntries = 500;

struct LogRing {
    std::deque<LogEntry> entries;
    // Overwritten by setCapacity() from server.log_capacity before anything can
    // be pushed; the initial value tracks the same default so the two cannot
    // disagree about what an unconfigured core does.
    std::size_t capacity = static_cast<std::size_t>(ServerConfig{}.log_capacity);
    std::uint64_t next_seq = 1;

    void setCapacity(std::size_t value) {
        capacity = std::max<std::size_t>(16, value);
        while (entries.size() > capacity) {
            entries.pop_front();
        }
    }

    // Used only for the ring read back from the state file: the sequence keeps
    // counting from where the previous process stopped, so a console that has
    // cached `log_seq` does not see it jump backwards.
    void restore(std::deque<LogEntry> restored, std::uint64_t next) {
        entries = std::move(restored);
        for (const auto &entry : entries) {
            next = std::max(next, entry.seq + 1);
        }
        next_seq = std::max<std::uint64_t>(next, 1);
        while (entries.size() > capacity) {
            entries.pop_front();
        }
    }

    void push(LogEntry entry) {
        entry.seq = next_seq++;
        if (entry.time_unix == 0.0) {
            entry.time_unix = nowUnix();
        }
        entries.push_back(std::move(entry));
        while (entries.size() > capacity) {
            entries.pop_front();
        }
    }

    std::vector<LogEntry> since(std::uint64_t seq, std::size_t limit) const {
        std::vector<LogEntry> out;
        if (seq == 0) {
            // `since=0` means "I have nothing; show me the tail". Returning the
            // OLDEST entries instead would make a freshly opened log page show
            // whatever happened at startup and never the request just made.
            const std::size_t skip = entries.size() > limit ? entries.size() - limit : 0;
            out.reserve(entries.size() - skip);
            for (std::size_t i = skip; i < entries.size(); ++i) {
                out.push_back(entries[i]);
            }
            return out;
        }
        for (const auto &entry : entries) {
            if (entry.seq > seq) {
                out.push_back(entry);
                if (out.size() >= limit) {
                    break;
                }
            }
        }
        return out;
    }
};

// Everything one request carries through its attempts. Held by value on the
// stack of the handler, so a request never reads another request's fields —
// which a member on the server would have allowed.
struct RequestContext {
    bool attempted_upstream = false;
    std::string id;
    std::string kind;
    std::string method;
    std::string path;
    std::string ingress_protocol;
    std::string client_ip;
    std::string user_agent;
    std::string model;
    std::string body;
    // Which conversation this request belongs to, for prompt-cache affinity.
    // Empty when the feature is off or the body has nothing stable to key on.
    std::string affinity_key;
    bool stream = false;
    double started = 0.0;
    AppConfig config;
    std::shared_ptr<detail::JsRequest> js;
    json jsContext() const {
        const auto &proto = ingress_protocol;
        return {{"model", model}, {"stream", stream}, {"path", path}, {"agent", "other"},
                {"protocol", proto == "openai" ? "chat" : (proto == "openai_responses" ? "responses" : proto)}};
    }
    json pluginMetadata() const {
        return {{"request_id", id}, {"kind", kind}, {"ingress_protocol", ingress_protocol},
                {"model", model}, {"stream", stream}};
    }
    // Conversation compaction, when enabled. Filled before the candidate loop:
    // the summary call goes through the same router as a normal request, so it
    // can live on a different relay. Only the ingress body is rewritten; the
    // client keeps its full history and the cache key stays on the original.
    bool compacted = false;
    // Every path that ends a request calls finish(), and for a streamed
    // response TWO lambdas can: the content provider when the stream completes,
    // and the resource releaser when httplib tears the response down. They hold
    // separate copies of this struct, so the flag has to be shared for "exactly
    // once" to mean anything — otherwise the second call double-counts the
    // request and logs a phantom abort.
    std::shared_ptr<std::atomic<bool>> reported =
        std::make_shared<std::atomic<bool>>(false);
};

} // namespace

// ─────────────────────────────────────────────────────────────────────────────

struct ProxyServer::Impl {
    // Recreated on every start(). httplib's Server latches `is_decommissioned`
    // in stop() and refuses to bind again afterwards, so a console whose Stop
    // then Start would otherwise work exactly once. Owning it behind a pointer
    // and constructing a fresh one per start is the whole fix.
    std::unique_ptr<h::Server> server;
    detail::JsPlugins js_plugins;
    detail::PluginLogins plugin_logins;
    std::filesystem::path jsDirectory() const {
        const auto path = configPath();
        return path.empty() ? std::filesystem::path{} : pathFromUtf8(path).parent_path() / "plugins";
    }
    std::mutex js_usage_mutex;
    std::condition_variable js_usage_cv;
    std::deque<std::pair<std::shared_ptr<detail::JsRequest>, json>> js_usage;
    std::thread js_usage_worker;
    bool js_usage_stop = false;

    void startJsUsage() {
        std::scoped_lock lock{js_usage_mutex};
        js_usage_stop = false;
        js_usage_worker = std::thread([this] {
            std::unique_lock lock{js_usage_mutex};
            for (;;) {
                js_usage_cv.wait(lock, [this] { return js_usage_stop || !js_usage.empty(); });
                if (js_usage_stop) return;
                auto [run, row] = std::move(js_usage.front());
                js_usage.pop_front();
                lock.unlock();
                run->usage(row);
                lock.lock();
            }
        });
    }

    void stopJsUsage() {
        {
            std::scoped_lock lock{js_usage_mutex};
            js_usage_stop = true;
            js_usage.clear();
        }
        js_usage_cv.notify_all();
        if (js_usage_worker.joinable()) js_usage_worker.join();
    }

    // ── per-plugin auto-update ───────────────────────────────────────────────
    //
    // One hourly pass: ask the catalog what is current, then update the plugins
    // whose policy says yes. A plain thread with a stop flag, like the flusher —
    // this toolchain's libc++ does not link <stop_token>. The check runs off the
    // request path, and a failed download only costs the next tick.
    static constexpr auto kPluginUpdateInterval = std::chrono::hours(1);
    std::thread plugin_update_worker;
    std::atomic<bool> plugin_update_stop{false};
    std::mutex plugin_update_mutex;
    std::condition_variable plugin_update_cv;

    void startPluginUpdates() {
        if (plugin_update_worker.joinable()) return;
        if (std::getenv("GALE_NO_PLUGIN_AUTO_UPDATE") != nullptr) return;
        plugin_update_stop.store(false, std::memory_order_relaxed);
        plugin_update_worker = std::thread([this] {
            std::unique_lock lock{plugin_update_mutex};
            while (true) {
                plugin_update_cv.wait_for(lock, kPluginUpdateInterval,
                                          [this] { return plugin_update_stop.load(std::memory_order_relaxed); });
                if (plugin_update_stop.load(std::memory_order_relaxed)) return;
                lock.unlock();
                try {
                    const auto report = js_plugins.checkPluginUpdates(
                        snapshotConfig().server.china_mirror, true);
                    if (!report["updated"].empty()) {
                        std::scoped_lock write{config_write_mutex};
                        if (!js_plugins.supportsCodexLogin()) plugin_logins.clearCodex();
                        plugin_logins.retain(js_plugins.activeOAuth());
                        recordSystem(std::format("plugin auto-update installed {} plugin(s)",
                                                 report["updated"].size()));
                    }
                } catch (const std::exception &e) {
                    recordSystem(std::format("plugin auto-update failed: {}", e.what()), "error");
                } catch (...) {
                    recordSystem("plugin auto-update failed", "error");
                }
                lock.lock();
            }
        });
    }

    void stopPluginUpdates() {
        plugin_update_stop.store(true, std::memory_order_relaxed);
        plugin_update_cv.notify_all();
        if (plugin_update_worker.joinable()) plugin_update_worker.join();
    }
    Router router;
    // Two more gates in front of a relay, for two questions the breaker cannot
    // answer: is this relay full, and has this exact question already been
    // answered.
    UpstreamLimiter upstream_limiter;
    ResponseCache response_cache;
    // Round-robin state is per logical model, so one busy model cannot change
    // which relay another model starts on. Bounded like affinity: an arbitrary
    // pass-through model name must not grow this table forever.
    struct RoundRobinState {
        std::vector<std::string> providers;
        std::vector<std::int64_t> weights;
        std::vector<std::int64_t> current_weights;
    };
    static constexpr std::size_t kMaxRoundRobinModels = 256;
    mutable std::mutex round_robin_mutex;
    std::map<std::string, RoundRobinState, std::less<>> round_robin_state;

    mutable std::mutex config_mutex;
    // Serializes validation and publication of config changes with plugin removal.
    std::mutex config_write_mutex;
    AppConfig config;
    // Actual transport is separate from the next-start settings in config.
    ServerConfig bound_server;
    std::string config_path;
    // Whether that path can actually be written; probed in setConfigPath().
    bool config_writable = false;

    std::thread runner;
    std::atomic<bool> running{false};
    std::atomic<bool> stopping{false};
    std::mutex shutdown_mutex;
    std::thread shutdown_thread;
    bool shutdown_scheduled = false;
    // Signed, and always released through releaseInFlight(): a counter that can
    // only be decremented is one bug away from wrapping to 4 billion.
    std::atomic<int> active_requests{0};
    std::atomic<int> bound_port{0};

    double started_unix = 0.0;

    // ── prompt-cache affinity ────────────────────────────────────────────────
    //
    // Which relay last answered a given conversation, and until when. Bounded on
    // both axes: entries expire, and the table is capped so a busy proxy with
    // many conversations cannot grow it without limit.
    struct Affinity {
        std::string provider;
        double expires_unix = 0.0;
    };
    static constexpr std::size_t kMaxAffinityEntries = 256;
    mutable std::mutex affinity_mutex;
    std::map<std::string, Affinity, std::less<>> affinity;

    std::string affinityProvider(const std::string &key, double now_unix) {
        if (key.empty()) {
            return {};
        }
        std::scoped_lock lock{affinity_mutex};
        const auto it = affinity.find(key);
        if (it == affinity.end()) {
            return {};
        }
        if (it->second.expires_unix <= now_unix) {
            affinity.erase(it);
            return {};
        }
        return it->second.provider;
    }

    void rememberAffinity(const std::string &key, const std::string &provider, double ttl_sec,
                          double now_unix) {
        if (key.empty() || provider.empty() || ttl_sec <= 0.0) {
            return;
        }
        std::scoped_lock lock{affinity_mutex};
        if (affinity.size() >= kMaxAffinityEntries && !affinity.contains(key)) {
            // Drop what has already expired first; only then the oldest entry, so
            // a steady stream of new conversations cannot evict warm ones while
            // stale ones survive.
            std::erase_if(affinity, [now_unix](const auto &entry) {
                return entry.second.expires_unix <= now_unix;
            });
            if (affinity.size() >= kMaxAffinityEntries) {
                auto oldest = affinity.begin();
                for (auto it = affinity.begin(); it != affinity.end(); ++it) {
                    if (it->second.expires_unix < oldest->second.expires_unix) {
                        oldest = it;
                    }
                }
                affinity.erase(oldest);
            }
        }
        affinity[std::string{key}] = Affinity{provider, now_unix + ttl_sec};
    }

    // The last buckets of traffic, oldest first. Bounded by construction: the
    // oldest falls off when a new bucket starts. Both the width and the count
    // come from server.traffic_bucket_sec / server.traffic_bucket_count, so a
    // relay being debugged right now can be watched at minute resolution
    // instead of hour resolution.
    std::size_t traffic_bucket_count = 24;
    int traffic_bucket_sec = 3600;
    std::deque<TrafficBucket> hourly;

    mutable std::mutex telemetry_mutex;
    std::map<std::string, ProviderStat, std::less<>> stats;
    std::map<std::string, ModelStat, std::less<>> model_stats;
    std::map<std::string, LatencyWindow, std::less<>> latency_windows;
    LogRing log;
    std::uint64_t total_requests = 0;
    std::uint64_t total_success = 0;
    std::uint64_t total_failure = 0;
    std::uint64_t bytes_out = 0;
    std::uint64_t tokens_prompt = 0;
    std::uint64_t tokens_completion = 0;
    double cost_usd = 0.0;
    double latency_ms_avg = 0.0;

    // ── persisted telemetry ──────────────────────────────────────────────────
    //
    // Counters, per-relay and per-model stats, and the request ring are all in
    // memory, so without this every restart reset `status` to zeros and emptied the log.
    // They are written to `<state dir>/telemetry-<port>.json` on a short timer and on
    // stop(), and read back once per process at the first start().
    //
    // The path is fixed when the server starts and the switch is what moves at
    // runtime, so a request thread reading it (markStateDirty is on the hot
    // path) never races with a live config edit.
    std::filesystem::path state_path;
    // Set only once this process has written its own pid file, so stop() can
    // never remove the record of an instance that refused to start next to.
    std::filesystem::path pid_path;
    std::atomic<bool> persist_enabled{false};
    bool state_restored = false;
    bool state_write_failed = false;
    std::atomic<bool> state_dirty{false};
    // A plain thread with a stop flag rather than std::jthread: this toolchain's
    // libc++ exports stop_token's out-of-line helpers under an ABI tag the
    // linker does not match, so <stop_token> does not link here.
    std::atomic<bool> flush_stop{false};
    std::mutex flush_wait_mutex;
    std::condition_variable flush_wait;
    std::thread flusher;

    // ── OTLP metrics export ──────────────────────────────────────────────────
    //
    // The Prometheus endpoint is pull-based, which is the wrong shape for a
    // machine behind a home router or inside a container nobody scrapes. This
    // pushes the same numbers to a collector the operator already runs. The
    // endpoint is read under its own lock and re-read every tick, so editing it
    // in the console takes effect without a restart.
    mutable std::mutex otlp_mutex;
    std::string otlp_endpoint;
    double last_otlp_export_unix = 0.0;
    bool otlp_write_failed = false;

    AppConfig snapshotConfig() const {
        std::scoped_lock lock{config_mutex};
        return config;
    }

    std::string configPath() const {
        std::scoped_lock lock{config_mutex};
        return config_path;
    }

    bool configWritable() const {
        std::scoped_lock lock{config_mutex};
        return config_writable;
    }

    void scheduleShutdown(ProxyServer *owner) {
        std::scoped_lock lock{shutdown_mutex};
        if (shutdown_scheduled) {
            return;
        }
        shutdown_scheduled = true;
        shutdown_thread = std::thread([owner] {
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
            owner->stop();
        });
    }

    void joinShutdownThread() {
        std::thread thread;
        {
            std::scoped_lock lock{shutdown_mutex};
            if (!shutdown_thread.joinable() ||
                shutdown_thread.get_id() == std::this_thread::get_id()) {
                return;
            }
            thread = std::move(shutdown_thread);
        }
        thread.join();
        std::scoped_lock lock{shutdown_mutex};
        shutdown_scheduled = false;
    }

    void setConfigPath(std::string path) {
        const bool writable = configTargetWritable(path);
        std::scoped_lock lock{config_mutex};
        config_path = std::move(path);
        config_writable = writable;
    }

    // ── telemetry ────────────────────────────────────────────────────────────

    ProviderStat &statFor(std::string_view provider) {
        if (auto it = stats.find(provider); it != stats.end()) {
            return it->second;
        }
        ProviderStat fresh;
        fresh.provider = std::string{provider};
        return stats.emplace(std::string{provider}, std::move(fresh)).first->second;
    }

    ModelStat &modelStatFor(std::string_view model) {
        if (auto it = model_stats.find(model); it != model_stats.end()) {
            return it->second;
        }
        constexpr std::size_t kMaxModelStats = 512;
        if (model_stats.size() >= kMaxModelStats) {
            auto oldest = model_stats.begin();
            for (auto it = std::next(model_stats.begin()); it != model_stats.end(); ++it) {
                if (it->second.last_used_unix < oldest->second.last_used_unix) {
                    oldest = it;
                }
            }
            model_stats.erase(oldest);
        }
        ModelStat fresh;
        fresh.model = std::string{model};
        return model_stats.emplace(std::string{model}, std::move(fresh)).first->second;
    }

    void appendLog(LogEntry entry) {
        std::scoped_lock lock{telemetry_mutex};
        log.push(std::move(entry));
        markStateDirty();
    }

    void releaseInFlight() {
        int current = active_requests.load(std::memory_order_relaxed);
        while (current > 0 && !active_requests.compare_exchange_weak(
                                  current, current - 1, std::memory_order_relaxed)) {
        }
    }

    // The one place a request is accounted for. Called exactly once per
    // request, on every path, including the ones that never reached a relay.
    // What one finished request owes the log. A struct rather than eight more
    // positional arguments: `status, bytes, message, failover, attempt...` at a
    // call site said nothing about which was which, and adding the upstream
    // model and the response body made that worse rather than better.
    // The answer as the log would keep it: only when the operator asked for
    // bodies, and only up to the limit they set. The request body is capped the
    // same way inside finish().
    // Redacted before it is truncated, never after: a truncated key is still a
    // prefix of a key, while a masked one is not a key at all.
    std::string logged_body(const RequestContext &ctx, std::string_view body) const {
        if (!ctx.config.server.log_bodies || ctx.kind == "audio" || ctx.kind == "images") {
            return {};
        }
        return truncateUtf8(redactSecrets(body),
                            static_cast<std::size_t>(ctx.config.server.log_body_limit));
    }

    // " · stripped 3 Responses state fields" when a relay's
    // strip_responses_state removed something, and nothing at all when it did
    // not — the log line for a stateless request should not carry a zero. The
    // count is what turns "I enabled the workaround" into "it fired", which is
    // the difference between reading the log and guessing at it.
    static std::string strippedStateNote(int stripped) {
        if (stripped <= 0) {
            return {};
        }
        return std::format(" · stripped {} Responses state field{}", stripped,
                           stripped == 1 ? "" : "s");
    }

    struct AttemptFacts {
        std::string provider;
        // What the relay was actually asked for, which differs from what the
        // client asked for whenever a route renames the model. Empty when no
        // relay was reached.
        std::string upstream_model;
        int status = 0;
        std::uint64_t bytes = 0;
        // The relay's own token report for this request, and what it cost at the
        // prices written down for it. Kept here as well as in recordAttempt()
        // because the hourly bucket needs them and it is accumulated per
        // *request*, while recordAttempt() sees every attempt.
        std::uint64_t prompt_tokens = 0;
        std::uint64_t completion_tokens = 0;
        double cost_usd = 0.0;
        bool usage_reported = false;
        std::uint64_t request_bytes = 0;
        std::string cache_status;
        std::string message;
        // Where the time went — see LogEntry for what each of the three means.
        double wait_ms = 0.0;
        double ttfb_ms = 0.0;
        double stream_ms = 0.0;
        // The answer as the client received it. Only kept when log_bodies is on
        // (the caller passes what it already capped).
        std::string response_body;
        bool failover = false;
        int attempt = 1;
        int attempts_total = 1;
    };

    void finish(const RequestContext &ctx, AttemptFacts facts) {
        if (ctx.reported->exchange(true)) {
            return;
        }
        LogEntry entry;
        entry.level = facts.status >= 200 && facts.status < 300 ? "info" : "error";
        entry.request_id = ctx.id;
        entry.kind = ctx.kind;
        entry.method = ctx.method;
        entry.path = ctx.path;
        entry.ingress_protocol = ctx.ingress_protocol;
        entry.client_ip = ctx.client_ip;
        entry.user_agent = ctx.user_agent;
        entry.model = ctx.model;
        entry.provider = std::move(facts.provider);
        entry.upstream_model = std::move(facts.upstream_model);
        if (const ProviderConfig *provider = ctx.config.provider(entry.provider); provider != nullptr) {
            entry.upstream_protocol = provider->protocol.empty() ? "openai" : provider->protocol;
        }
        entry.status = facts.status;
        entry.stream = ctx.stream;
        entry.failover = facts.failover;
        entry.attempt = facts.attempt;
        entry.attempts_total = facts.attempts_total;
        entry.latency_ms = (nowUnix() - ctx.started) * 1000.0;
        entry.wait_ms = facts.wait_ms;
        entry.ttfb_ms = facts.ttfb_ms;
        entry.stream_ms = facts.stream_ms;
        entry.request_bytes = facts.request_bytes > 0 ? facts.request_bytes : ctx.body.size();
        entry.bytes = facts.bytes;
        entry.prompt_tokens = facts.prompt_tokens;
        entry.completion_tokens = facts.completion_tokens;
        entry.cost_usd = facts.cost_usd;
        entry.cache_status = std::move(facts.cache_status);
        entry.compacted = ctx.compacted;
        entry.message = std::move(facts.message);
        entry.response_body = std::move(facts.response_body);
        if (ctx.config.server.log_bodies) {
            const auto limit = static_cast<std::size_t>(ctx.config.server.log_body_limit);
            entry.request_body = truncateUtf8(redactSecrets(ctx.body), limit);
        }

        if (ctx.js && ctx.js->has("onUsage")) {
            std::scoped_lock lock{js_usage_mutex};
            if (js_usage.size() < 1024) {
                js_usage.emplace_back(ctx.js, json{{"provider", entry.provider}, {"model", entry.model},
                    {"served", entry.upstream_model}, {"status", entry.status}, {"kind", entry.kind},
                    {"ms", entry.latency_ms}, {"tries", entry.attempt}, {"cost", entry.cost_usd},
                    {"tokens", {{"input", entry.prompt_tokens}, {"output", entry.completion_tokens}}}});
                js_usage_cv.notify_one();
            }
        }

        std::scoped_lock lock{telemetry_mutex};
        ++total_requests;
        if (facts.status >= 200 && facts.status < 300) {
            ++total_success;
        } else if (facts.status > 0) {
            ++total_failure;
        }
        bytes_out += facts.bytes;
        noteHour(facts, facts.cost_usd, nowUnix());
        if (!ctx.model.empty()) {
            auto &model_stat = modelStatFor(ctx.model);
            ++model_stat.requests;
            if (facts.status >= 200 && facts.status < 300) {
                ++model_stat.successes;
            } else if (facts.status > 0) {
                ++model_stat.failures;
            }
            if (entry.latency_ms > 0.0) {
                model_stat.latency_ms_avg +=
                    (entry.latency_ms - model_stat.latency_ms_avg) /
                    static_cast<double>(model_stat.requests);
            }
            model_stat.last_used_unix = nowUnix();
        }
        if (entry.latency_ms > 0.0) {
            latency_ms_avg = latency_ms_avg == 0.0
                                 ? entry.latency_ms
                                 : latency_ms_avg * 0.85 + entry.latency_ms * 0.15;
        }
        log.push(std::move(entry));
        markStateDirty();
        releaseInFlight();
    }

    // What a latency-aware policy orders by, read under the lock: building a
    // whole Snapshot to get two numbers per candidate would be absurd.
    double latencyMetric(std::string_view provider) const {
        std::scoped_lock lock{telemetry_mutex};
        const auto it = stats.find(provider);
        if (it == stats.end()) {
            return 0.0;
        }
        return it->second.latency_ms_p95 > 0.0 ? it->second.latency_ms_p95
                                               : it->second.latency_ms_avg;
    }

    // Called under the telemetry lock from finish(), which is the one place a
    // request — as opposed to an attempt — is accounted for, so a failover adds
    // one request here and two to the relay stats, exactly as the totals do.
    void noteHour(const AttemptFacts &facts, double cost_usd, double time_unix) {
        const double width = static_cast<double>(std::max(60, traffic_bucket_sec));
        const double hour = std::floor(time_unix / width) * width;
        if (hourly.empty() || hourly.back().hour_unix < hour) {
            hourly.push_back(TrafficBucket{});
            hourly.back().hour_unix = hour;
            hourly.back().bucket_sec = std::max(60, traffic_bucket_sec);
            while (hourly.size() > traffic_bucket_count) {
                hourly.pop_front();
            }
        }
        TrafficBucket &bucket = hourly.back();
        ++bucket.requests;
        if (facts.status >= 200 && facts.status < 300) {
            ++bucket.successes;
        } else if (facts.status > 0) {
            ++bucket.failures;
        }
        bucket.bytes_out += facts.bytes;
        bucket.tokens_prompt += facts.prompt_tokens;
        bucket.tokens_completion += facts.completion_tokens;
        bucket.cost_usd += cost_usd;
    }


    void recordSystem(std::string message, std::string level = "info") {
        LogEntry entry;
        entry.level = std::move(level);
        entry.kind = "system";
        entry.message = std::move(message);
        appendLog(std::move(entry));
    }

    // ── telemetry file ───────────────────────────────────────────────────────

    void setPersistence(bool enabled) {
        persist_enabled.store(enabled, std::memory_order_relaxed);
    }

    void markStateDirty() {
        if (persist_enabled.load(std::memory_order_relaxed)) {
            state_dirty.store(true, std::memory_order_relaxed);
        }
    }

    // Assembled under the telemetry lock, written outside it: a request must not
    // wait on a disk write to have its counters counted.
    std::string stateJson() const {
        json root = json::object();
        root["version"] = 1;
        root["saved_unix"] = nowUnix();

        const auto attach = [](json &array, const std::string &text) {
            json node = json::parse(text, nullptr, false);
            if (!node.is_discarded()) {
                array.push_back(std::move(node));
            }
        };

        std::scoped_lock lock{telemetry_mutex};
        json counters = json::object();
        counters["total_requests"] = total_requests;
        counters["total_success"] = total_success;
        counters["total_failure"] = total_failure;
        counters["bytes_out"] = bytes_out;
        counters["tokens_prompt"] = tokens_prompt;
        counters["tokens_completion"] = tokens_completion;
        counters["latency_ms_avg"] = latency_ms_avg;
        counters["cost_usd"] = cost_usd;
        root["counters"] = std::move(counters);

        json providers = json::array();
        for (auto it = stats.begin(); it != stats.end(); ++it) {
            attach(providers, toJsonString(it->second));
        }
        root["providers"] = std::move(providers);

        json models = json::array();
        for (auto it = model_stats.begin(); it != model_stats.end(); ++it) {
            attach(models, toJsonString(it->second));
        }
        root["model_stats"] = std::move(models);

        json entries = json::array();
        const std::size_t skip = log.entries.size() > kPersistedLogEntries
                                     ? log.entries.size() - kPersistedLogEntries
                                     : 0;
        for (std::size_t i = skip; i < log.entries.size(); ++i) {
            attach(entries, toJsonString(log.entries[i]));
        }
        json ring = json::object();
        ring["next_seq"] = log.next_seq;
        ring["entries"] = std::move(entries);
        root["log"] = std::move(ring);

        // The hourly trend goes to disk with the rest, so a restart does not
        // erase the shape of the day.
        json hours = json::array();
        for (const auto &bucket : hourly) {
            json node = json::object();
            node["hour_unix"] = bucket.hour_unix;
            node["bucket_sec"] = bucket.bucket_sec;
            node["requests"] = bucket.requests;
            node["successes"] = bucket.successes;
            node["failures"] = bucket.failures;
            node["bytes_out"] = bucket.bytes_out;
            node["tokens_prompt"] = bucket.tokens_prompt;
            node["tokens_completion"] = bucket.tokens_completion;
            node["cost_usd"] = bucket.cost_usd;
            hours.push_back(std::move(node));
        }
        root["hourly"] = std::move(hours);

        return dumpJson(root, 2);
    }

    // Reported once per failure run rather than once per attempt: a full disk
    // would otherwise fill the very log it is failing to write.
    void reportStateProblem(std::string message) {
        if (state_write_failed) {
            return;
        }
        state_write_failed = true;
        recordSystem(std::move(message), "error");
    }

    void writeState() {
        if (!persist_enabled.load(std::memory_order_relaxed) || state_path.empty()) {
            return;
        }
        const std::string text = stateJson();
        std::error_code ec;
        std::filesystem::create_directories(state_path.parent_path(), ec);

        // Same temp-then-rename dance as the config file: a reader sees either
        // the previous document or the new one, never a half-written one.
        auto temp = state_path;
        temp += std::format(".tmp-{}", hexId(4));
        {
            std::ofstream output{temp, std::ios::binary | std::ios::trunc};
            if (!output) {
                reportStateProblem(
                    std::format("cannot write telemetry file {}", pathToUtf8(temp)));
                return;
            }
            output.write(text.data(), static_cast<std::streamsize>(text.size()));
            output.flush();
            if (!output) {
                output.close();
                std::filesystem::remove(temp, ec);
                reportStateProblem(
                    std::format("write to telemetry file {} failed", pathToUtf8(temp)));
                return;
            }
        }
        std::filesystem::rename(temp, state_path, ec);
        if (ec) {
#ifdef _WIN32
            // Windows can refuse the replace above while the destination is
            // open elsewhere; remove-then-rename is the documented fallback.
            ec.clear();
            std::filesystem::remove(state_path, ec);
            ec.clear();
            std::filesystem::rename(temp, state_path, ec);
#endif
            if (ec) {
                std::filesystem::remove(temp, ec);
                reportStateProblem(std::format("cannot replace telemetry file {}: {}",
                                               pathToUtf8(state_path), ec.message()));
                return;
            }
        }
#ifndef _WIN32
        // The log can carry prompts when log_bodies is on, so this file is not
        // for other accounts to read.
        std::filesystem::permissions(state_path,
                                     std::filesystem::perms::owner_read |
                                         std::filesystem::perms::owner_write,
                                     std::filesystem::perm_options::replace, ec);
#endif
        state_write_failed = false;
    }

    // Never fatal: a state file that cannot be read is a run that starts with
    // empty counters, not a server that refuses to start.
    void loadState() {
        if (!persist_enabled.load(std::memory_order_relaxed) || state_path.empty()) {
            return;
        }
        std::error_code ec;
        if (!std::filesystem::is_regular_file(state_path, ec)) {
            return;
        }
        std::ifstream input{state_path, std::ios::binary};
        if (!input) {
            recordSystem(std::format("cannot read telemetry file {}", pathToUtf8(state_path)),
                         "error");
            return;
        }
        const std::string text{std::istreambuf_iterator<char>{input},
                               std::istreambuf_iterator<char>{}};
        const json root = json::parse(text, nullptr, false);
        if (!root.is_object() || !root.contains("version") ||
            !root.at("version").is_number_integer() || root.at("version") != 1) {
            recordSystem(std::format("ignoring {}: not a readable gale telemetry file",
                                     pathToUtf8(state_path)),
                         "warning");
            return;
        }

        // Read into locals first. nlohmann's accessors throw when a hand-edited
        // file holds the wrong type for a key, and half-applied telemetry is
        // worse than none — so the members are only touched once the whole
        // document has been read successfully.
        std::uint64_t requests = 0;
        std::uint64_t successes = 0;
        std::uint64_t failures = 0;
        std::uint64_t bytes = 0;
        std::uint64_t prompt_tokens = 0;
        std::uint64_t completion_tokens = 0;
        double avg_latency = 0.0;
        double restored_cost = 0.0;
        bool cost_recorded = false;
        std::map<std::string, ProviderStat, std::less<>> restored_stats;
        std::map<std::string, ModelStat, std::less<>> restored_model_stats;
        std::deque<TrafficBucket> restored_hours;
        std::deque<LogEntry> entries;
        std::uint64_t next_seq = 1;
        try {
            if (const auto it = root.find("counters"); it != root.end() && it->is_object()) {
                requests = it->value("total_requests", std::uint64_t{0});
                successes = it->value("total_success", std::uint64_t{0});
                failures = it->value("total_failure", std::uint64_t{0});
                bytes = it->value("bytes_out", std::uint64_t{0});
                prompt_tokens = it->value("tokens_prompt", std::uint64_t{0});
                completion_tokens = it->value("tokens_completion", std::uint64_t{0});
                avg_latency = it->value("latency_ms_avg", 0.0);
                cost_recorded = it->contains("cost_usd");
                restored_cost = it->value("cost_usd", 0.0);
            }
            if (const auto it = root.find("providers"); it != root.end() && it->is_array()) {
                for (const auto &item : *it) {
                    if (item.is_object()) {
                        ProviderStat stat = providerStatFromJson(item);
                        restored_stats[stat.provider] = std::move(stat);
                    }
                }
            }
            if (const auto it = root.find("model_stats"); it != root.end() && it->is_array()) {
                for (const auto &item : *it) {
                    if (!item.is_object()) {
                        continue;
                    }
                    ModelStat stat = modelStatFromJson(item);
                    if (stat.model.empty()) {
                        continue;
                    }
                    restored_model_stats[stat.model] = std::move(stat);
                }
            }
            if (!cost_recorded) {
                // Older telemetry files still have each provider's cost.
                for (const auto &entry : restored_stats) restored_cost += entry.second.cost_usd;
            }
            if (const auto it = root.find("log"); it != root.end() && it->is_object()) {
                if (const auto list = it->find("entries"); list != it->end() && list->is_array()) {
                    for (const auto &item : *list) {
                        if (item.is_object()) {
                            entries.push_back(logEntryFromJson(item));
                        }
                    }
                }
                next_seq = it->value("next_seq", std::uint64_t{1});
            }
            if (const auto it = root.find("hourly"); it != root.end() && it->is_array()) {
                for (const auto &item : *it) {
                    if (item.is_object()) restored_hours.push_back(trafficBucketFromJson(item));
                }
            }
        } catch (const std::exception &error) {
            recordSystem(std::format("ignoring {}: {}", pathToUtf8(state_path), error.what()),
                         "warning");
            return;
        }

        while (restored_model_stats.size() > 512) {
            auto oldest = restored_model_stats.begin();
            for (auto it = std::next(restored_model_stats.begin());
                 it != restored_model_stats.end(); ++it) {
                if (it->second.last_used_unix < oldest->second.last_used_unix) {
                    oldest = it;
                }
            }
            restored_model_stats.erase(oldest);
        }

        const std::size_t restored = entries.size();
        {
            std::scoped_lock lock{telemetry_mutex};
            total_requests = requests;
            total_success = successes;
            total_failure = failures;
            bytes_out = bytes;
            tokens_prompt = prompt_tokens;
            tokens_completion = completion_tokens;
            latency_ms_avg = avg_latency;
            cost_usd = restored_cost;
            for (auto it = restored_stats.begin(); it != restored_stats.end(); ++it) {
                stats[it->first] = std::move(it->second);
            }
            for (auto it = restored_model_stats.begin(); it != restored_model_stats.end(); ++it) {
                model_stats[it->first] = std::move(it->second);
            }
            log.restore(std::move(entries), next_seq);
            while (restored_hours.size() > traffic_bucket_count) {
                restored_hours.pop_front();
            }
            hourly = std::move(restored_hours);
        }
        recordSystem(std::format("restored {} log entries from {}", restored,
                                 pathToUtf8(state_path)));
    }

    void validatePluginProviders(const AppConfig &config, ValidationReport &report) const {
        for (std::size_t i = 0; i < config.providers.size(); ++i) {
            const auto &provider = config.providers[i];
            if (!provider.enabled || !detail::isPluginProtocol(provider.protocol)) continue;
            const auto plugin = js_plugins.provider(provider.protocol);
            if (plugin && plugin->codex_login && !detail::validCodexTransport(provider)) {
                report.issues.push_back({ValidationIssue::Level::Error, std::format("providers[{}].protocol", i),
                                         std::string{detail::kCodexTransportError}});
            } else if (plugin && plugin->oauth && !detail::validPluginTransport(provider, *plugin->oauth)) {
                report.issues.push_back({ValidationIssue::Level::Error, std::format("providers[{}].protocol", i),
                                         detail::kPluginTransportError});
            } else if (!plugin) {
                auto path = std::format("providers[{}].protocol", i);
                if (std::ranges::any_of(report.issues, [&](const auto &issue) {
                        return issue.level == ValidationIssue::Level::Error && issue.path == path;
                    })) continue;
                report.issues.push_back({ValidationIssue::Level::Error,
                    std::move(path),
                    "Plugin protocol is not loaded"});
            }
        }
    }

    ValidationReport validateActiveConfig(const AppConfig &config) const {
        auto report = validate(config);
        validatePluginProviders(config, report);
        return report;
    }

    ProviderProbe probeActiveProvider(const ProviderConfig &provider) {
        if (!detail::isPluginProtocol(provider.protocol)) return probeProvider(provider, provider.timeout_sec);
        const auto plugin = js_plugins.provider(provider.protocol);
        if (!plugin) return {.detail = "Plugin protocol is not loaded"};
        if (plugin->codex_login) {
            const auto transport = plugin_logins.transport(provider);
            if (!transport) return {.detail = transport.error()};
            return detail::probeCodexModels(*transport, provider.timeout_sec);
        }
        std::optional<ProviderConfig> oauth_transport;
        if (plugin->oauth) {
            auto transport = plugin_logins.transport(provider, plugin->id, *plugin->oauth);
            if (!transport) return {.detail = transport.error()};
            oauth_transport = std::move(*transport);
        }
        if (plugin->has("models")) {
            json state = json::object();
            auto result = plugin->call("models", json{{"provider", provider.id},
                                                     {"model_ids", provider.models}}, json::object(), state);
            if (result && result->is_array() && result->size() <= 4096 &&
                std::ranges::all_of(*result, [](const auto &v) { return v.is_string() && !v.empty(); })) {
                return {.reachable = true, .status = 200, .models = result->get<std::vector<std::string>>()};
            }
            return {.detail = "Plugin model discovery failed"};
        }
        return detail::probePluginProvider(oauth_transport ? *oauth_transport : provider, provider.timeout_sec, plugin->models_path);
    }

    // Swaps the routing model in one place, because two callers need it: the
    // console's edit and the file watcher below. In-flight requests keep the
    // config they began with; the next request sees this one.
    void applyConfig(const AppConfig &config) {
        {
            std::scoped_lock lock{config_mutex};
            this->config = config;
        }
        router.setConfig(config);
        upstream_limiter.setConfig(config);
        response_cache.configure(config.server.response_cache_ttl_sec,
                                config.server.response_cache_max_entries);
        {
            std::scoped_lock lock{telemetry_mutex};
            traffic_bucket_sec = std::clamp(config.server.traffic_bucket_sec, 60, 86400);
            traffic_bucket_count =
                static_cast<std::size_t>(std::clamp(config.server.traffic_bucket_count, 2, 10000));
            log.setCapacity(static_cast<std::size_t>(std::max(16, config.server.log_capacity)));
            // A narrower window than the trend currently holds trims it now
            // rather than at the next bucket boundary, so the chart reflects
            // the setting the operator just saved.
            while (hourly.size() > traffic_bucket_count) {
                hourly.pop_front();
            }
        }
        {
            std::scoped_lock lock{otlp_mutex};
            otlp_endpoint = config.server.otlp_endpoint;
        }
        // A live edit decides whether the next flush writes anything, and marking
        // it dirty is what makes switching the flag on take effect now rather than
        // at the next request.
        setPersistence(config.server.persist_telemetry);
        markStateDirty();
    }

    // ── config file watching ─────────────────────────────────────────────────
    //
    // Piggybacked on the flush tick rather than given a thread of its own: that
    // thread already exists, and three seconds is a fine resolution for a human
    // editing a file. Off unless server.reload_on_change is set.
    std::filesystem::file_time_type config_stamp{};
    std::uintmax_t config_size = 0;
    bool config_stamp_valid = false;

    void rememberConfigStamp() {
        const std::string path = configPath();
        if (path.empty()) {
            config_stamp_valid = false;
            return;
        }
        std::error_code ec;
        const auto stamp = std::filesystem::last_write_time(pathFromUtf8(path), ec);
        if (ec) {
            config_stamp_valid = false;
            return;
        }
        config_stamp = stamp;
        config_size = std::filesystem::file_size(pathFromUtf8(path), ec);
        config_stamp_valid = !ec;
    }

    void checkConfigFile() {
        std::scoped_lock write{config_write_mutex};
        const std::string path = configPath();
        if (path.empty() || !snapshotConfig().server.reload_on_change) {
            return;
        }
        std::error_code ec;
        const auto stamp = std::filesystem::last_write_time(pathFromUtf8(path), ec);
        if (ec) {
            return; // the file went away; the server keeps the config it has
        }
        const std::uintmax_t size = std::filesystem::file_size(pathFromUtf8(path), ec);
        if (ec) {
            return;
        }
        if (config_stamp_valid && stamp == config_stamp && size == config_size) {
            return;
        }
        rememberConfigStamp();

        auto loaded = ConfigStore::load(pathFromUtf8(path));
        if (!loaded) {
            recordSystem(std::format("config changed on disk but did not load: {}", loaded.error()),
                         "error");
            return;
        }
        // The console's own save writes the file too; reloading what is already
        // running would only log a line that says nothing happened.
        if (toJsonString(loaded->config()) == toJsonString(snapshotConfig())) {
            return;
        }
        const auto report = validateActiveConfig(loaded->config());
        if (!report.ok()) {
            recordSystem("config changed on disk but failed validation; keeping the active config", "error");
            return;
        }
        applyConfig(loaded->config());
        recordSystem(std::format("config reloaded from {} (file changed)", path));
    }

    void startFlusher() {
        if (flusher.joinable()) {
            return;
        }
        flush_stop.store(false, std::memory_order_relaxed);
        flusher = std::thread([this] {
            std::unique_lock lock{flush_wait_mutex};
            while (true) {
                // The predicate version, so a stop request wakes this instead of
                // holding up shutdown for the rest of the interval.
                flush_wait.wait_for(lock, kStateFlushInterval,
                                    [this] { return flush_stop.load(std::memory_order_relaxed); });
                if (flush_stop.load(std::memory_order_relaxed)) {
                    return;
                }
                // This thread owns no caller, so an escaping exception is
                // std::terminate and takes the proxy with it. Telemetry is
                // bookkeeping: losing one tick is always better than dropping
                // every in-flight request.
                try {
                    if (state_dirty.exchange(false, std::memory_order_relaxed)) {
                        writeState();
                    }
                    checkConfigFile();
                    exportOtlp();
                } catch (const std::exception &e) {
                    recordSystem(std::format("telemetry flush failed: {}", e.what()), "error");
                } catch (...) {
                    recordSystem("telemetry flush failed: unknown error", "error");
                }
            }
        });
    }

    // ── OTLP ─────────────────────────────────────────────────────────────────

    static constexpr double kOtlpIntervalSec = 30.0;

    // One OTLP sum or gauge metric, with optional attributes. `monotonic` is
    // what tells a collector that a counter never decreases, which is the
    // difference between a rate() and a garbage chart.
    static json otlpMetric(std::string name, std::string unit, double value,
                           std::string_view start_nano, std::string_view now_nano,
                           bool gauge, const json &attributes) {
        json point = json::object();
        point["asDouble"] = value;
        point["timeUnixNano"] = std::string{now_nano};
        point["startTimeUnixNano"] = std::string{start_nano};
        if (!attributes.empty()) {
            point["attributes"] = attributes;
        }
        json metric = json::object();
        metric["name"] = std::move(name);
        metric["unit"] = std::move(unit);
        json body = json::object();
        body["dataPoints"] = json::array({std::move(point)});
        if (gauge) {
            metric["gauge"] = std::move(body);
        } else {
            // 2 is CUMULATIVE in the OTLP enumeration; 1 would be DELTA.
            body["aggregationTemporality"] = 2;
            body["isMonotonic"] = true;
            metric["sum"] = std::move(body);
        }
        return metric;
    }

    static json otlpAttribute(std::string_view key, std::string_view value) {
        return json::array({json{{"key", std::string{key}},
                                 {"value", json{{"stringValue", std::string{value}}}}}});
    }

    std::string otlpPayload() {
        std::uint64_t requests = 0;
        std::uint64_t successes = 0;
        std::uint64_t failures = 0;
        std::uint64_t bytes = 0;
        std::uint64_t prompt_tokens = 0;
        std::uint64_t completion_tokens = 0;
        double cost = 0.0;
        std::vector<ProviderStat> providers;
        {
            std::scoped_lock lock{telemetry_mutex};
            requests = total_requests;
            successes = total_success;
            failures = total_failure;
            bytes = bytes_out;
            prompt_tokens = tokens_prompt;
            completion_tokens = tokens_completion;
            cost = cost_usd;
            for (auto it = stats.begin(); it != stats.end(); ++it) {
                providers.push_back(it->second);
            }
        }
        const std::uint64_t active =
            static_cast<std::uint64_t>(std::max(0, active_requests.load()));
        const std::uint64_t cache_hits = response_cache.hits();
        const std::uint64_t cache_misses = response_cache.misses();
        const std::uint64_t cache_entries = response_cache.size();
        const std::uint64_t cache_enabled = response_cache.enabled() ? 1 : 0;

        // Nanosecond strings: OTLP JSON encodes a uint64 as a string, because a
        // JSON number cannot hold it. The window starts when the process did,
        // which is what makes a cumulative sum meaningful across a restart.
        const auto nano = [](double seconds) {
            return std::format("{}", static_cast<std::uint64_t>(seconds * 1e9));
        };
        const std::string start_nano = nano(started_unix > 0.0 ? started_unix : nowUnix());
        const std::string now_nano = nano(nowUnix());

        json metrics = json::array();
        metrics.push_back(otlpMetric("gale.requests", "1",
                                     static_cast<double>(requests), start_nano, now_nano, false,
                                     json::array()));
        metrics.push_back(otlpMetric("gale.successes", "1",
                                     static_cast<double>(successes), start_nano, now_nano, false,
                                     json::array()));
        metrics.push_back(otlpMetric("gale.failures", "1",
                                     static_cast<double>(failures), start_nano, now_nano, false,
                                     json::array()));
        metrics.push_back(otlpMetric("gale.bytes_out", "By",
                                     static_cast<double>(bytes), start_nano, now_nano, false,
                                     json::array()));
        metrics.push_back(otlpMetric("gale.tokens", "1",
                                     static_cast<double>(prompt_tokens + completion_tokens),
                                     start_nano, now_nano, false, json::array()));
        metrics.push_back(otlpMetric("gale.cost_usd", "USD", cost, start_nano, now_nano,
                                     false, json::array()));
        metrics.push_back(otlpMetric("gale.active_requests", "1",
                                     static_cast<double>(active), start_nano, now_nano, true,
                                     json::array()));
        metrics.push_back(otlpMetric("gale.breakers_open", "1",
                                     static_cast<double>(router.openBreakerCount(nowUnix())),
                                     start_nano, now_nano, true, json::array()));
        metrics.push_back(otlpMetric("gale.cache_enabled", "1",
                                     static_cast<double>(cache_enabled), start_nano, now_nano, true,
                                     json::array()));
        metrics.push_back(otlpMetric("gale.cache_hits", "1",
                                     static_cast<double>(cache_hits), start_nano, now_nano, false,
                                     json::array()));
        metrics.push_back(otlpMetric("gale.cache_misses", "1",
                                     static_cast<double>(cache_misses), start_nano, now_nano, false,
                                     json::array()));
        metrics.push_back(otlpMetric("gale.cache_entries", "1",
                                     static_cast<double>(cache_entries), start_nano, now_nano, true,
                                     json::array()));
        for (const auto &stat : providers) {
            const auto attributes = otlpAttribute("relay", stat.provider);
            metrics.push_back(otlpMetric("gale.relay.requests", "1",
                                         static_cast<double>(stat.requests), start_nano, now_nano,
                                         false, attributes));
            metrics.push_back(otlpMetric("gale.relay.failures", "1",
                                         static_cast<double>(stat.failures), start_nano, now_nano,
                                         false, attributes));
            metrics.push_back(otlpMetric("gale.relay.cost_usd", "USD", stat.cost_usd,
                                         start_nano, now_nano, false, attributes));
            metrics.push_back(otlpMetric("gale.relay.latency_ms_p95", "ms",
                                         stat.latency_ms_p95, start_nano, now_nano, true,
                                         attributes));
        }

        json payload = json::object();
        payload["resourceMetrics"] = json::array({json{
            {"resource", json{{"attributes", otlpAttribute("service.name", "gale")}}},
            {"scopeMetrics", json::array({json{
                {"scope", json{{"name", "gale"}, {"version", std::string{kVersion}}}},
                {"metrics", std::move(metrics)}}})}
        }});
        return dumpJson(payload);
    }

    void exportOtlp() {
        std::string endpoint;
        {
            std::scoped_lock lock{otlp_mutex};
            endpoint = otlp_endpoint;
        }
        if (endpoint.empty()) {
            otlp_write_failed = false;
            return;
        }
        const double now = nowUnix();
        if (last_otlp_export_unix > 0.0 && now - last_otlp_export_unix < kOtlpIntervalSec) {
            return;
        }
        last_otlp_export_unix = now;

        // A synthetic provider rather than a bespoke HTTP call: the collector is
        // just another HTTPS endpoint, and reusing the upstream unit means the
        // trust store, the timeouts and the error text are the same ones every
        // relay already goes through.
        ProviderConfig sink;
        sink.id = "otlp";
        sink.base_url = endpoint;
        sink.timeout_sec = 10;
        sink.connect_timeout_sec = 5;
        const UpstreamResult result =
            upstreamPostRaw(sink, "/v1/metrics", otlpPayload(), "application/json");
        if (!result.ok || result.status < 200 || result.status >= 300) {
            // Reported once per failure run, like the telemetry file: a collector
            // that is down would otherwise fill the log it cannot receive.
            if (!otlp_write_failed) {
                otlp_write_failed = true;
                recordSystem(result.ok
                                 ? std::format("OTLP export to {} failed with HTTP {}", endpoint,
                                               result.status)
                                 : std::format("OTLP export to {} failed: {}", endpoint,
                                               result.error),
                             "error");
            }
            return;
        }
        otlp_write_failed = false;
    }

    // Requests a stop and joins. No final write: used by the paths where there
    // is nothing worth persisting.
    void joinFlusher() {
        flush_stop.store(true, std::memory_order_relaxed);
        flush_wait.notify_all();
        if (flusher.joinable()) {
            flusher.join();
        }
    }

    // Joins and writes the final document — after the caller's last log entry,
    // so "stopped" is in the file.
    void stopFlusher() {
        joinFlusher();
        writeState();
    }

    // A client that hangs up mid-stream is not a relay failure: counting it as
    // one would let three disconnects trip the breaker on a relay that was
    // serving perfectly. Hence three outcomes rather than a bool.
    enum class AttemptOutcome { Success, Failure, Aborted };

    // `bytes` is what went downstream; `bytes_in` is what went upstream, which
    // is the number that tells an operator whether a relay is being fed the
    // context it was told to expect. The two prices are the relay's own, in
    // dollars per million tokens; 0 means "not written down", and then the
    // attempt costs nothing to the counter rather than costing a guess.
    void recordAttempt(std::string_view provider, std::string_view model,
                       AttemptOutcome outcome, double latency_ms,
                       std::uint64_t bytes, std::uint64_t prompt_tokens,
                       std::uint64_t completion_tokens, std::uint64_t bytes_in = 0,
                       double cost_usd = 0.0) {
        std::scoped_lock lock{telemetry_mutex};
        auto &stat = statFor(provider);
        ++stat.requests;
        switch (outcome) {
        case AttemptOutcome::Success: ++stat.successes; break;
        case AttemptOutcome::Failure: ++stat.failures; break;
        case AttemptOutcome::Aborted: ++stat.aborted; break;
        }
        stat.bytes_out += bytes;
        stat.bytes_in += bytes_in;
        // Priced at the call site rather than at display time: the operator may
        // correct a price later, and the cost already incurred is not re-derived
        // from the new one. The formula is estimateCost(), shared with the CLI's
        // one-off tools so the two cannot drift.
        stat.cost_usd += cost_usd;
        this->cost_usd += cost_usd;
        stat.tokens_prompt += prompt_tokens;
        stat.tokens_completion += completion_tokens;
        if (!model.empty()) {
            auto &model_stat = modelStatFor(model);
            model_stat.tokens_prompt += prompt_tokens;
            model_stat.tokens_completion += completion_tokens;
            model_stat.cost_usd += cost_usd;
        }
        stat.last_used_unix = nowUnix();
        if (latency_ms > 0.0) {
            stat.latency_ms_last = latency_ms;
            stat.latency_ms_avg =
                stat.latency_ms_avg == 0.0 ? latency_ms : stat.latency_ms_avg * 0.75 + latency_ms * 0.25;
            auto &window = latency_windows[std::string{provider}];
            window.add(latency_ms);
            stat.latency_ms_p95 = window.p95();
        }
        tokens_prompt += prompt_tokens;
        tokens_completion += completion_tokens;
    }

    // Remembers which relay served a conversation, so its next turn is routed
    // back there and the provider can reuse the cached prompt prefix.
    void noteAffinity(const RequestContext &ctx, std::string_view provider,
                      AttemptOutcome outcome) {
        if (outcome != AttemptOutcome::Success) {
            return;
        }
        rememberAffinity(ctx.affinity_key, std::string{provider},
                         static_cast<double>(ctx.config.server.session_affinity_sec), nowUnix());
    }

    // A relay that answered a request an earlier relay had already failed.
    // Counted separately from `successes` because "this relay caught the fall"
    // is a different fact from "this relay was asked and worked".
    void noteAbsorbed(std::string_view provider) {
        std::scoped_lock lock{telemetry_mutex};
        ++statFor(provider).retries_in;
    }

    // A relay that was passed over, as its own entry: the request's own entry is
    // written once at the end and cannot say which candidate failed. This is the
    // line an operator reads when asking why a request moved on, so it carries
    // the attempt's latency and the model the relay was actually asked for —
    // without them a failover reads as "something went wrong, somewhere,
    // eventually".
    void logFailover(const RequestContext &ctx, const std::string &provider, int attempt,
                     std::string upstream_model, double latency_ms, double wait_ms, int status,
                     std::string message, int attempts_total) {
        LogEntry entry;
        entry.level = "warn";
        entry.request_id = ctx.id;
        entry.kind = ctx.kind;
        entry.method = ctx.method;
        entry.path = ctx.path;
        entry.ingress_protocol = ctx.ingress_protocol;
        entry.client_ip = ctx.client_ip;
        entry.user_agent = ctx.user_agent;
        entry.model = ctx.model;
        entry.upstream_model = std::move(upstream_model);
        entry.provider = provider;
        if (const ProviderConfig *selected = ctx.config.provider(provider); selected != nullptr) {
            entry.upstream_protocol =
                selected->protocol.empty() ? "openai" : selected->protocol;
        }
        entry.status = status;
        entry.stream = ctx.stream;
        entry.attempt = attempt + 1;
        entry.attempts_total = attempts_total > 0 ? attempts_total : 1;
        entry.failover = true;
        entry.latency_ms = latency_ms;
        entry.wait_ms = wait_ms;
        // A relay that never answered spent its whole latency getting there.
        entry.ttfb_ms = latency_ms;
        entry.request_bytes = ctx.body.size();
        entry.message = std::move(message);
        if (ctx.config.server.log_bodies) {
            entry.request_body = truncateUtf8(
                redactSecrets(ctx.body),
                static_cast<std::size_t>(ctx.config.server.log_body_limit));
        }
        appendLog(std::move(entry));
    }

    // ── auth ─────────────────────────────────────────────────────────────────

    static std::string requestKey(const h::Request &req) {
        std::map<std::string, std::string, std::less<>> headers;
        for (const auto &[name, value] : req.headers) {
            headers.emplace(toLower(name), value);
        }
        return extractApiKey(headers);
    }

    // Single-user admission. Configured carriers: `server.api_key` is the one
    // credential this build knows. When it is empty the listener is open — the
    // documented behaviour, because binding to loopback is already the boundary
    // on a machine with one operator.
    static bool authorized(const AppConfig &cfg, const h::Request &req) {
        if (cfg.server.api_key.empty()) return true;
        const std::string expected = resolveSecret(cfg.server.api_key);
        // A configured reference resolving to nothing is not an open listener.
        return !expected.empty() && secureEquals(expected, requestKey(req));
    }

    bool admitClient(const h::Request &req, h::Response &res, RequestContext &ctx) {
        if (authorized(ctx.config, req)) return true;
        sendError(res, 401, "missing or invalid API key; send `Authorization: Bearer <key>`",
                  "authentication_error", "invalid_api_key");
        return false;
    }

    static void applyCors(const h::Request &req, h::Response &res) {
        res.set_header("Access-Control-Allow-Origin", "*");
        const std::string requested = req.get_header_value("Access-Control-Request-Headers");
        if (req.method == "OPTIONS" && !requested.empty()) {
            res.set_header("Access-Control-Allow-Headers", requested);
            res.set_header("Vary", "Access-Control-Request-Headers");
        } else {
            res.set_header("Access-Control-Allow-Headers",
                           "Authorization, Content-Type, x-api-key, openai-beta, openai-organization, "
                           "anthropic-version, anthropic-beta");
        }
        res.set_header("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
        res.set_header("Access-Control-Max-Age", "86400");
    }

    // ── candidate ordering ───────────────────────────────────────────────────

    // Skip cooling candidates unless this entire compatible chain is cooling.
    // Router orders that recovery chain by the earliest cooldown expiry.
    static std::vector<Candidate> order(std::vector<Candidate> candidates) {
        const bool usable = std::ranges::any_of(candidates, [](const auto &c) { return !c.skipped; });
        if (usable) {
            std::erase_if(candidates, [](const auto &c) { return c.skipped; });
        } else if (!candidates.empty()) {
            // Router orders the recovery candidates by earliest cooldown expiry.
            candidates.resize(1);
            candidates.front().skipped = false;
        }
        return candidates;
    }

    static std::size_t attemptBudget(const AppConfig &cfg, std::size_t candidates) {
        if (cfg.server.max_attempts <= 0) {
            return candidates;
        }
        return std::min<std::size_t>(candidates, static_cast<std::size_t>(cfg.server.max_attempts));
    }

    // Round-robin is deliberately applied to the ordered candidate list rather
    // than inside the router: the router is a pure decision layer, while the
    // scheduler state belongs here. Grouping by provider first keeps a
    // relay's model fallback chain intact; otherwise a renamed primary on one
    // relay and a fallback on another would be interleaved arbitrarily.
    void rotateRoundRobin(const std::string &model, const AppConfig &config,
                          std::vector<Candidate> &candidates, bool advance = true) {
        if (candidates.size() < 2) {
            return;
        }

        struct Group {
            std::string provider;
            std::vector<Candidate> candidates;
            std::int64_t weight = 1;
        };
        std::vector<Group> groups;
        for (auto &candidate : candidates) {
            auto group = std::ranges::find(groups, candidate.provider, &Group::provider);
            if (group == groups.end()) {
                const auto *provider = config.provider(candidate.provider);
                const auto configured_weight = provider == nullptr ? 1 : provider->weight;
                groups.push_back(Group{.provider = candidate.provider,
                                       .weight = std::max<std::int64_t>(1, configured_weight)});
                group = std::prev(groups.end());
            }
            group->candidates.push_back(std::move(candidate));
        }
        if (groups.size() < 2) {
            candidates.clear();
            for (auto &candidate : groups.front().candidates) {
                candidates.push_back(std::move(candidate));
            }
            return;
        }

        std::vector<std::string> providers;
        std::vector<std::int64_t> weights;
        providers.reserve(groups.size());
        weights.reserve(groups.size());
        for (const auto &group : groups) {
            providers.push_back(group.provider);
            weights.push_back(group.weight);
        }

        const auto nextGroup = [&](std::vector<std::int64_t> &current_weights) {
            std::int64_t total_weight = 0;
            for (std::size_t index = 0; index < groups.size(); ++index) {
                total_weight += groups[index].weight;
                current_weights[index] += groups[index].weight;
            }
            std::size_t selected = 0;
            for (std::size_t index = 1; index < groups.size(); ++index) {
                if (current_weights[index] > current_weights[selected]) {
                    selected = index;
                }
            }
            current_weights[selected] -= total_weight;
            return selected;
        };

        std::size_t first = 0;
        {
            std::scoped_lock lock{round_robin_mutex};
            std::vector<std::int64_t> current_weights(groups.size(), 0);
            RoundRobinState *state = nullptr;
            if (advance) {
                if (!round_robin_state.contains(model) &&
                    round_robin_state.size() >= kMaxRoundRobinModels) {
                    round_robin_state.erase(round_robin_state.begin());
                }
                state = &round_robin_state[model];
            }
            if (state != nullptr) {
                if (state->providers != providers || state->weights != weights) {
                    state->providers = providers;
                    state->weights = weights;
                    state->current_weights.assign(groups.size(), 0);
                }
                current_weights = state->current_weights;
            } else if (const auto it = round_robin_state.find(model);
                       it != round_robin_state.end() && it->second.providers == providers &&
                       it->second.weights == weights &&
                       it->second.current_weights.size() == groups.size()) {
                current_weights = it->second.current_weights;
            }
            first = nextGroup(current_weights);
            if (state != nullptr) state->current_weights = std::move(current_weights);
        }

        candidates.clear();
        candidates.reserve(groups.size() * 2);
        for (std::size_t index = 0; index < groups.size(); ++index) {
            for (auto &candidate : groups[(index + first) % groups.size()].candidates) {
                candidates.push_back(std::move(candidate));
            }
        }
        // The router marks an open circuit per provider/model. Rotation is
        // traffic balancing, not permission to jump an unhealthy group ahead of
        // a healthy one, so restore that invariant after moving whole groups.
        std::stable_partition(candidates.begin(), candidates.end(),
                              [](const Candidate &candidate) { return !candidate.skipped; });
    }

    void applyPolicyToSlice(const std::string &rr_key, const std::string &model,
                            const std::string &policy, const AppConfig &config,
                            std::vector<Candidate> &candidates, bool advance_round_robin) {
        if (candidates.size() < 2) {
            return;
        }
        if (policy == "fastest" || policy == "cheapest") {
            const bool fastest = policy == "fastest";
            const auto metric_of = [&](const Candidate &candidate) -> double {
                if (!fastest) {
                    const ProviderConfig *provider = config.provider(candidate.provider);
                    if (provider == nullptr) return -1.0;
                    const auto [p_in, p_out] = provider->pricesFor(candidate.model, model);
                    if (p_in <= 0.0 && p_out <= 0.0) return -1.0;
                    return p_in + p_out;
                }
                const double measured = latencyMetric(candidate.provider);
                return measured > 0.0 ? measured : -1.0;
            };
            std::stable_sort(candidates.begin(), candidates.end(),
                             [&](const Candidate &a, const Candidate &b) {
                                 if (a.skipped != b.skipped) return !a.skipped;
                                 const double left = metric_of(a);
                                 const double right = metric_of(b);
                                 if (left < 0.0 || right < 0.0) {
                                     return left >= 0.0 && right < 0.0;
                                 }
                                 return left < right;
                             });
        } else if (policy == "round_robin") {
            rotateRoundRobin(rr_key, config, candidates, advance_round_robin);
        }
    }

    void applyRoutingPolicy(const std::string &model, const AppConfig &config,
                            std::vector<Candidate> &candidates, bool advance_round_robin = true,
                            detail::JsRequest *js = nullptr, const json &meta = nullptr) {
        if (candidates.size() < 2) {
            return;
        }
        std::vector<std::vector<Candidate>> tiers;
        for (auto &candidate : candidates) {
            if (tiers.empty() || tiers.back().front().tier != candidate.tier) {
                tiers.emplace_back();
            }
            tiers.back().push_back(std::move(candidate));
        }
        const bool single_tier = tiers.size() == 1;
        candidates.clear();
        for (auto &slice : tiers) {
            const std::string effective_policy =
                slice.front().policy.empty() ? config.server.routing_policy : slice.front().policy;
            const std::string rr_key =
                single_tier ? model : std::format("{}#tier:{}", model, slice.front().tier);
            applyPolicyToSlice(rr_key, model, effective_policy, config, slice,
                               advance_round_robin);
            if (js && slice.size() > 1 && effective_policy.contains('/')) {
                auto seats = candidateSeats(slice);
                if (auto order = js->order(effective_policy, seats, meta)) applyPermutation(slice, *order);
            }
            for (auto &candidate : slice) {
                candidates.push_back(std::move(candidate));
            }
        }
    }

    json routeExplanation(const std::string &model) {
        const AppConfig config = snapshotConfig();
        std::vector<Candidate> candidates = order(router.candidatesFor(model));
        applyRoutingPolicy(model, config, candidates, false);
        const RouteConfig *matched_route = config.matchRoute(model);
        const std::string route_policy =
            (matched_route != nullptr && !matched_route->policy.empty())
                ? matched_route->policy
                : config.server.routing_policy;

        json result = json::object();
        result["model"] = model;
        if (matched_route != nullptr) {
            result["matched_route"] = matched_route->model;
        }
        result["policy"] = route_policy;
        result["max_attempts"] = config.server.max_attempts;
        result["session_affinity_applied"] = false;
        if (std::ranges::any_of(js_plugins.snapshot(), [](const auto &p) {
                return p->enabled && p->error.empty() && !p->strategies().empty();
            })) result["plugin_order_applied"] = false;
        json entries = json::array();
        for (std::size_t index = 0; index < candidates.size(); ++index) {
            const auto &candidate = candidates[index];
            const ProviderConfig *provider = config.provider(candidate.provider);
            const std::string effective_policy =
                candidate.policy.empty() ? config.server.routing_policy : candidate.policy;
            json item = json::object();
            item["rank"] = index + 1;
            item["provider"] = candidate.provider;
            item["model"] = candidate.model;
            if (!candidate.group.empty()) {
                item["group"] = candidate.group;
            }
            if (!candidate.via_route.empty()) {
                item["via_route"] = candidate.via_route;
            }
            item["priority"] = provider == nullptr ? 0 : provider->priority;
            item["weight"] = provider == nullptr ? 1 : provider->weight;
            item["skipped"] = candidate.skipped;
            item["selected"] = index == 0 && !candidate.skipped;
            if (provider != nullptr) {
                const double latency = latencyMetric(candidate.provider);
                if (latency > 0.0) item["latency_ms_p95"] = latency;
                const auto [price_in, price_out] = provider->pricesFor(candidate.model, model);
                if (price_in > 0.0 || price_out > 0.0) {
                    item["price_usd_per_million"] = price_in + price_out;
                }
            }
            std::string reason = "configured_order";
            if (candidate.skipped) reason = "circuit_open";
            else if (effective_policy == "fastest") reason = "measured_latency";
            else if (effective_policy == "cheapest") reason = "configured_price";
            else if (effective_policy == "round_robin") reason = "weighted_round_robin";
            item["reason"] = reason;
            entries.push_back(std::move(item));
        }
        result["candidates"] = std::move(entries);
        return result;
    }

    // ── the chat / embeddings pipeline ───────────────────────────────────────

    static json candidateSeats(const std::vector<Candidate> &candidates) {
        json seats = json::array();
        for (std::size_t i = 0; i < candidates.size(); ++i) {
            seats.push_back({{"index", i}, {"provider", candidates[i].provider}, {"model", candidates[i].model}});
        }
        return seats;
    }

    static void applyPermutation(std::vector<Candidate> &candidates, const json &order) {
        if (!order.is_array() || order.size() != candidates.size()) return;
        std::vector<bool> seen(candidates.size());
        std::vector<Candidate> result;
        result.reserve(candidates.size());
        for (const auto &index : order) {
            if (!index.is_number_integer()) return;
            const auto i = index.get<std::size_t>();
            if (i >= candidates.size() || seen[i]) return;
            seen[i] = true;
            result.push_back(candidates[i]);
        }
        candidates = std::move(result);
    }

    void serveJson(const h::Request &req, h::Response &res, std::string_view kind,
                   const MediaRequest *multipart = nullptr) {
        const bool media = kind == "audio" || kind == "images";
        const bool legacy_completion = req.path == "/v1/completions";
        RequestContext ctx;
        ctx.id = hexId(6);
        ctx.kind = std::string{kind};
        ctx.method = req.method;
        ctx.path = req.path;
        ctx.client_ip = req.remote_addr;
        ctx.user_agent = truncateUtf8(req.get_header_value("User-Agent"), 512);
        ctx.body = multipart ? multipart->metadata() : req.body;
        ctx.started = nowUnix();
        ctx.config = snapshotConfig();

        std::string ingress_protocol = "openai";
        if (kind == "anthropic") {
            ingress_protocol = "anthropic";
        } else if (kind == "gemini" || kind == "gemini_stream") {
            ingress_protocol = "gemini";
        } else if (kind == "responses") {
            ingress_protocol = "openai_responses";
        }
        ctx.ingress_protocol = ingress_protocol;

        if (ingress_protocol == "gemini" && req.matches.size() > 1) {
            ctx.model = req.matches[1].str();
        }

        if (!admitClient(req, res, ctx)) {
            finish(ctx, {.status = res.status, .message = "client admission rejected"});
            return;
        }
        std::string rewritten_body;
        const std::string *request_source = &req.body;
        if (!media && !legacy_completion && kind != "embeddings") {
            auto run = std::make_shared<detail::JsRequest>(js_plugins.snapshot());
            if (run->active()) ctx.js = std::move(run);
        }
        if (ctx.js && ctx.js->has("onRequest")) {
            auto original = json::parse(*request_source, nullptr, false);
            if (original.is_object()) {
                if (ingress_protocol == "gemini") original["model"] = ctx.model;
                else if (const auto m = original.find("model"); m != original.end() && m->is_string()) ctx.model = m->get<std::string>();
                ctx.stream = kind == "gemini_stream" || (ingress_protocol == "gemini" && req.get_param_value("alt") == "sse") ||
                             (original.contains("stream") && original["stream"] == true);
                json rejection;
                json seen = ctx.js->rewrite("onRequest", original, ctx.jsContext(), &rejection);
                if (rejection.is_object() && rejection.contains("status") && rejection["status"].is_number_integer() &&
                    rejection.contains("message") && rejection["message"].is_string()) {
                    const auto status = rejection["status"].get<int>();
                    if (status >= 400 && status <= 599) {
                        sendError(res, status, rejection["message"].get<std::string>(), "invalid_request_error", "plugin_rejected");
                        finish(ctx, {.status = res.status, .message = "request rejected by middleware"});
                        return;
                    }
                }
                if (seen.is_object() && seen.contains("model") && seen["model"].is_string() &&
                    !seen["model"].get_ref<const std::string &>().empty() && seen != original) {
                    ctx.model = seen["model"].get<std::string>();
                    if (ingress_protocol == "gemini") seen.erase("model");
                    rewritten_body = dumpJson(seen);
                    ctx.body = rewritten_body;
                    request_source = &rewritten_body;
                }
            }
        }

        if (!media && !legacy_completion && !ctx.config.server.compaction_model.empty() &&
            ctx.config.server.compact_after_turns > 0) {
            if (auto plan = planCompaction(*request_source, ingress_protocol, ctx.config.server)) {
                std::string summary = plan->source; // extraction fallback, always available
                // Route by model, not by a provider id: a summarizer can be a
                // route's target, a group, or a relay that advertises the model.
                // The name is operator-controlled config, never client input.
                auto candidates = router.candidatesFor(ctx.config.server.compaction_model);
                const ProviderConfig *summarizer = nullptr;
                std::string summary_model = ctx.config.server.compaction_model;
                for (auto &candidate : candidates) {
                    const auto *provider = ctx.config.provider(candidate.provider);
                    if (!provider || !provider->enabled || detail::isPluginProtocol(provider->protocol)) continue;
                    if (wireShapeOf(provider->protocol) != WireShape::OpenAi) continue;
                    summarizer = provider;
                    summary_model = std::move(candidate.model);
                    break;
                }
                if (summarizer) {
                json summary_request = {
                    {"model", summary_model},
                    {"stream", false},
                    {"messages", json::array({
                        {{"role", "system"}, {"content", std::string{compactionPrompt()}}},
                        {{"role", "user"}, {"content", plan->source}},
                    })},
                };
                const auto summary_path = resolveChatPath(*summarizer, summary_model, false);
                const auto result = upstreamPost(*summarizer, summary_path, dumpJson(summary_request),
                                                ctx.config.server.compaction_timeout_sec);
                if (result.ok && result.status >= 200 && result.status < 300) {
                    const auto parsed = json::parse(result.body, nullptr, false);
                    if (!parsed.is_discarded() && parsed.is_object()) {
                        std::string text;
                        if (parsed.contains("choices") && parsed["choices"].is_array() && !parsed["choices"].empty()) {
                            text = parsed["choices"][0].value("message", json::object()).value("content", "");
                        }
                        if (text.empty() && parsed.contains("content")) text = parsed["content"].get<std::string>();
                        if (!text.empty()) summary = std::move(text);
                    }
                }
                ProviderStat summary_usage;
                ProxyServer::accumulateUsage(result.body, summary_usage);
                const auto [s_in, s_out] = summarizer->pricesFor(summary_model, ctx.config.server.compaction_model);
                const double compaction_cost = estimateCost(s_in, s_out, summary_usage.tokens_prompt,
                                                           summary_usage.tokens_completion);
                recordAttempt(summarizer->id, ctx.config.server.compaction_model,
                              AttemptOutcome::Success, result.latency_ms, result.body.size(),
                              summary_usage.tokens_prompt, summary_usage.tokens_completion,
                              summary_request.dump().size(), compaction_cost);
                }
                rewritten_body = applyCompactionSummary(plan->body, ingress_protocol, summary);
                ctx.body = rewritten_body;
                request_source = &rewritten_body;
                ctx.compacted = true;
            }
        }

        const auto &request_body = *request_source;
        std::string effective_req_body = ctx.body;
        if (ingress_protocol == "openai_responses") {
            effective_req_body = adaptResponsesToChat(request_body);
        } else if (ingress_protocol == "anthropic") {
            effective_req_body = adaptAnthropicToChat(request_body);
        } else if (ingress_protocol == "gemini") {
            effective_req_body = adaptGeminiToChat(request_body, ctx.model);
        }

        const json body = json::parse(effective_req_body, nullptr, false);
        if (body.is_discarded() || !body.is_object()) {
            sendError(res, 400, "request body is not a JSON object");
            finish(ctx, {.status = res.status, .message = "malformed JSON body"});
            return;
        }

        if (ctx.model.empty()) {
            if (const auto it = body.find("model"); it != body.end() && it->is_string()) {
                ctx.model = it->get<std::string>();
            }
        }
        if (ctx.model.empty() && kind == "images" && !body.contains("model")) {
            ctx.model = "dall-e-2";
        } else if (ctx.model.empty() && kind == "images" && multipart && multipart->model.empty()) {
            ctx.model = "dall-e-2";
        }
        if (ctx.model.empty()) {
            sendError(res, 400, "`model` is required");
            finish(ctx, {.status = res.status, .message = "missing model"});
            return;
        }

        if (media) {
            // Speech responses can be binary and start arriving before the
            // generation finishes, even without an explicit JSON stream flag.
            ctx.stream = req.path == "/v1/audio/speech" ||
                         (body.contains("stream") && body["stream"].is_boolean() && body["stream"].get<bool>());
        } else if (kind == "gemini_stream") {
            ctx.stream = true;
        } else if (ingress_protocol == "gemini") {
            ctx.stream = req.has_param("alt") && req.get_param_value("alt") == "sse";
        } else {
            ctx.stream = (kind == "chat" || kind == "responses" || kind == "anthropic") &&
                         body.contains("stream") && body["stream"].is_boolean() && body["stream"].get<bool>();
        }

        if (!media && ctx.config.server.session_affinity_sec > 0) {
            const auto key = sessionKey(body);
            if (!key.empty()) ctx.affinity_key = key;
        }

        // ── conversation compaction ────────────────────────────────────────
        // Runs before protocol adaptation and before the response cache: the
        // planner needs the ingress wire shape, and two different histories
        // must not collide on one cache entry.
        // ── the local response cache ────────────────────────────────────────
        // Looked up before a candidate is attempted, because a hit needs no relay
        // at all. Streaming is excluded by construction: a cached answer is one
        // body, and the client asked for an event stream. Media is excluded
        // because its request is multipart and its answer can be binary.
        auto candidates = router.candidatesFor(ctx.model);
        const bool plugin_candidate = std::ranges::any_of(candidates, [&](const auto &candidate) {
            const auto *provider = ctx.config.provider(candidate.provider);
            return provider && detail::isPluginProtocol(provider->protocol);
        });
        if (plugin_candidate) {
            std::erase_if(candidates, [&](const Candidate &candidate) {
                const auto *provider = ctx.config.provider(candidate.provider);
                if (!provider || !detail::isPluginProtocol(provider->protocol)) return false;
                const auto plugin = ctx.js ? ctx.js->provider(provider->protocol) : nullptr;
                return !plugin || (ctx.stream && !plugin->streaming);
            });
            if (candidates.empty()) {
                sendError(res, 400, "no plugin protocol candidate supports this request",
                          "invalid_request_error", "unsupported_plugin_protocol");
                finish(ctx, {.status = res.status, .message = "unsupported plugin protocol request"});
                return;
            }
        }
        if (legacy_completion && !candidates.empty()) {
            std::erase_if(candidates, [&](const auto &candidate) {
                const auto *provider = ctx.config.provider(candidate.provider);
                return provider == nullptr || wireShapeOf(provider->protocol) != WireShape::OpenAi;
            });
            if (candidates.empty()) {
                sendError(res, 400, "legacy completions require an OpenAI or Azure provider",
                          "invalid_request_error", "unsupported_completions_protocol");
                finish(ctx, {.status = res.status, .message = "legacy completions require an OpenAI or Azure provider"});
                return;
            }
        }
        const bool cacheable = !media && !ctx.stream && !plugin_candidate && !ctx.js && response_cache.enabled();
        const std::string cache_key =
            cacheable ? requestCacheKey(req, ctx.config, candidates, ingress_protocol,
                                       ctx.model, request_body)
                      : std::string{};
        if (cacheable) {
            if (auto hit = response_cache.lookup(cache_key, nowUnix()); hit) {
                res.status = hit->status;
                res.set_header("X-Gale-Cache", "hit");
                res.set_content(hit->body, hit->content_type);
                // Counted as a request, and counted against nobody: no relay was
                // asked, so no relay stat moves and no tokens are charged. That
                // is the point of the cache.
                finish(ctx, {.provider = "cache",
                             .status = hit->status,
                             .bytes = hit->body.size(),
                             .cache_status = "hit",
                             .message = std::format("{} · served from the local response cache",
                                                    ctx.model)});
                return;
            }
        }

        if (media && !candidates.empty()) {
            std::erase_if(candidates, [&](const Candidate &candidate) {
                const auto *provider = ctx.config.provider(candidate.provider);
                return provider == nullptr ||
                       (!provider->protocol.empty() && !ciEqual(provider->protocol, "openai") &&
                        !ciEqual(provider->protocol, "openai_compatible") &&
                        !ciEqual(provider->protocol, "openai_chat"));
            });
            if (candidates.empty()) {
                sendError(res, 400, "audio and image endpoints require an openai provider",
                          "invalid_request_error", "unsupported_media_protocol");
                finish(ctx, {.status = res.status, .message = "unsupported media protocol"});
                return;
            }

        }
        if (ctx.stream && !media && !candidates.empty()) {
            // This capability filters the chain before max_attempts is applied:
            // an incapable relay must neither consume an attempt nor receive a
            // non-streaming request whose JSON answer would be mislabeled SSE.
            std::erase_if(candidates, [&](const Candidate &candidate) {
                const auto *provider = ctx.config.provider(candidate.provider);
                return provider == nullptr || !provider->supports_stream;
            });
            if (candidates.empty()) {
                sendError(res, 400, "no relay for this model supports streaming",
                          "invalid_request_error", "unsupported_stream");
                finish(ctx, {.status = res.status, .message = "no relay for this model supports streaming"});
                return;
            }
        }
        // Capabilities are filtered before breaker recovery and attempt budgets:
        // an incompatible healthy provider must not hide a compatible cooling one.
        candidates = order(std::move(candidates));
        // Share this order with the read-only `explain` endpoint so its preview
        // cannot drift from the chain a request would actually try.
        applyRoutingPolicy(ctx.model, ctx.config, candidates, true, ctx.js.get(), ctx.js ? ctx.jsContext() : json{});
        if (!ctx.affinity_key.empty()) {
            const std::string warm = affinityProvider(ctx.affinity_key, nowUnix());
            if (!warm.empty()) {
                // Only the warm relay moves, and only if it is still a candidate
                // that is not being skipped; the rest of the chain keeps the order
                // the operator asked for.
                std::stable_partition(candidates.begin(), candidates.end(),
                                      [&warm](const Candidate &candidate) {
                                          return !candidate.skipped && candidate.provider == warm;
                                      });
            }
        }
        if (candidates.empty()) {
            sendError(res, 404,
                      std::format("no relay can serve `{}`. Add it to a route, or list it in a "
                                  "relay's `models` array.",
                                  ctx.model),
                      "invalid_request_error", "model_not_found");
            finish(ctx, {.status = res.status, .message = "no candidate"});
            return;
        }

        const std::size_t budget = attemptBudget(ctx.config, candidates.size());
        // The whole request's budget, as opposed to one attempt's: a chain of
        // slow relays can otherwise keep a client waiting for minutes, and the
        // client asked for an answer, not for an explanation of why not.
        const double deadline_unix =
            ctx.config.server.request_deadline_sec > 0
                ? ctx.started + static_cast<double>(ctx.config.server.request_deadline_sec)
                : 0.0;
        std::string last_error;
        int last_status = 0;
        bool deadline_hit = false;
        // Set when a candidate was passed over because the relay is at its own
        // concurrency or rate limit, which is a different answer to give the
        // client than "every relay failed".
        bool rate_limited = false;
        int last_retry_after = 1;

        for (std::size_t attempt = 0; attempt < budget; ++attempt) {
            const Candidate &candidate = candidates[attempt];
            const ProviderConfig *provider = ctx.config.provider(candidate.provider);
            if (provider == nullptr || !provider->enabled) {
                continue;
            }
            if (deadline_unix > 0.0 && deadline_unix - nowUnix() <= 0.5) {
                // Half a second is not enough to dial anything, so this is where
                // the request stops rather than where another relay is tried.
                deadline_hit = true;
                last_error = std::format(
                    "the {}s request deadline passed after {} attempt(s); `{}` was not tried",
                    ctx.config.server.request_deadline_sec, attempt, candidate.provider);
                break;
            }

            const std::string upstream_model =
                candidate.model.empty() ? ctx.model : candidate.model;
            const bool effective_stream = ctx.stream && provider->supports_stream;

            // ── relay-side admission ────────────────────────────────────────
            // A relay that is full is not a relay that failed, which is why this
            // does not touch the breaker: skipping it for this request and
            // letting the next candidate answer is the right remedy, and the
            // relay may be perfectly healthy again a second from now. The slot
            // lives until the attempt's response ends — for a stream, until the
            // last byte — so a limit of 4 really does mean four in flight.
            auto admitted = upstream_limiter.admit(provider->id, nowUnix());
            if (!admitted) {
                last_error = std::format("{}: {}", provider->id, admitted.error().message);
                last_status = 429;
                rate_limited = true;
                last_retry_after = std::max(last_retry_after, admitted.error().retry_after_sec);
                logFailover(ctx, provider->id, static_cast<int>(attempt), upstream_model, 0.0,
                            (nowUnix() - ctx.started) * 1000.0, 429,
                            std::format("{} — skipping a full relay", last_error),
                            static_cast<int>(budget));
                continue;
            }
            const std::shared_ptr<UpstreamSlot> slot = std::move(*admitted);

            const std::string egress_protocol = provider->protocol.empty() ? "openai" : provider->protocol;
            const auto plugin = ctx.js ? ctx.js->provider(egress_protocol) : nullptr;
            if (!plugin && detail::isPluginProtocol(egress_protocol)) continue;
            const bool codex = plugin && plugin->codex_login;
            auto js_context = ctx.js ? ctx.jsContext() : json::object();
            std::string edited_attempt_body, edited_canonical_body;
            const std::string *attempt_source = &request_body;
            const std::string *canonical_source = &effective_req_body;
            if (ctx.js) {
                js_context["provider"] = {{"id", provider->id}, {"name", provider->name}, {"model", upstream_model}};
                if (ctx.js->has("onProvider")) {
                    auto original = json::parse(request_body, nullptr, false);
                    if (original.is_object()) {
                        auto edited = ctx.js->rewrite("onProvider", original, js_context);
                        if (edited != original) {
                            // A provider-scoped hook edits parameters, not the already selected route or stream mode.
                            for (const char *field : {"model", "stream"}) {
                                if (original.contains(field)) edited[field] = original[field];
                                else edited.erase(field);
                            }
                            edited_attempt_body = dumpJson(edited);
                            attempt_source = &edited_attempt_body;
                            if (ingress_protocol == "openai_responses") edited_canonical_body = adaptResponsesToChat(edited_attempt_body);
                            else if (ingress_protocol == "anthropic") edited_canonical_body = adaptAnthropicToChat(edited_attempt_body);
                            else if (ingress_protocol == "gemini") edited_canonical_body = adaptGeminiToChat(edited_attempt_body, ctx.model);
                            canonical_source = ingress_protocol == "openai" ? attempt_source : &edited_canonical_body;
                        }
                    }
                }
            }
            const auto &attempt_body = *attempt_source;
            const auto &canonical_request = *canonical_source;
            // Compared by wire shape, not by name: an `azure` relay speaks
            // OpenAI's JSON, so a request that arrived in OpenAI's shape needs no
            // conversion even though the two protocol names differ. Comparing
            // names here would send an unconverted body to a relay that cannot
            // read it.
            const bool same_protocol =
                !plugin && (media || wireShapeOf(ingress_protocol) == wireShapeOf(egress_protocol));

            std::string path =
                media ? req.path.substr(3)
                      : (kind == "embeddings" ? provider->embeddings_path
                                              : (plugin ? provider->chat_path :
                                                 resolveChatPath(*provider, upstream_model, effective_stream)));
            if (legacy_completion) {
                if (provider->chat_path.empty() || provider->chat_path == "/chat/completions") {
                    if (const auto at = path.find("/chat/completions"); at != std::string::npos) {
                        path.replace(at, std::string_view{"/chat/completions"}.size(), "/completions");
                    } else {
                        path = "/completions";
                    }
                }
            }
            std::string payload = attempt_body;
            // How many Responses fields the relay below did not get to see, so
            // the log line can say the workaround actually fired instead of
            // leaving the operator to guess whether it did.
            int stripped_state = 0;
            const std::string request_type = multipart ? multipart->contentType() : "application/json";
            json plugin_context;
            if (codex) {
                const ProviderConfig responses{.protocol = "openai_responses"};
                auto body = json::parse(ingress_protocol == "openai_responses" ? attempt_body :
                    adaptChatRequest(responses, upstream_model, canonical_request, true), nullptr, false);
                if (!body.is_object()) continue;
                body["model"] = upstream_model;
                json state = json::object();
                auto adapted = plugin->call("codexRequest", body, json::object(), state);
                if (!adapted || !adapted->is_object()) {
                    last_error = "Codex request conversion failed";
                    last_status = 502;
                    continue;
                }
                (*adapted)["model"] = upstream_model;
                (*adapted)["stream"] = true;
                (*adapted)["store"] = false;
                adapted->erase("previous_response_id");
                path = "/responses";
                payload = dumpJson(*adapted);
            } else if (plugin) {
                plugin_context = ctx.pluginMetadata();
                plugin_context["provider"] = provider->id;
                plugin_context["upstream_model"] = upstream_model;
                plugin_context["chat_path"] = path;
                json args = plugin_context;
                args["body"] = json::parse(canonical_request, nullptr, false);
                if (!args["body"].is_object()) continue;
                args["body"]["model"] = upstream_model;
                json hook_state = json::object();
                auto encoded = plugin->call("encode", args, json::object(), hook_state);
                if (encoded && encoded->is_object() && encoded->contains("path") &&
                    (*encoded)["path"].is_string() &&
                    detail::isPluginPath((*encoded)["path"].get_ref<const std::string &>()) &&
                    (!plugin->oauth || (*encoded)["path"] == plugin->oauth->chat_path) &&
                    encoded->contains("body") && (*encoded)["body"].is_object()) {
                    path = (*encoded)["path"].get<std::string>();
                    payload = dumpJson((*encoded)["body"]);
                } else {
                    recordSystem(plugin->id + " / encode: expected a valid path and JSON body", "warn");
                    last_error = "plugin protocol could not encode the request";
                    last_status = 502;
                    continue;
                }
            } else if (multipart) {
                payload = multipart->payload(upstream_model);
            } else if (kind == "embeddings" && upstream_model != ctx.model) {
                json patched = body;
                patched["model"] = upstream_model;
                payload = dumpJson(patched);
            } else if (kind != "embeddings") {
                if (same_protocol) {
                    // Direct passthrough! When model renaming is configured, rewrite model only if not Gemini (Gemini embeds in path)
                    if (!candidate.model.empty() && candidate.model != ctx.model &&
                        wireShapeOf(egress_protocol) != WireShape::Gemini) {
                        const json parsed_req = json::parse(attempt_body, nullptr, false);
                        if (!parsed_req.is_discarded() && parsed_req.is_object()) {
                            json patched = parsed_req;
                            patched["model"] = upstream_model;
                            payload = dumpJson(patched);
                        } else {
                            payload = attempt_body;
                        }
                    } else {
                        payload = attempt_body;
                    }
                } else {
                    payload = adaptChatRequest(*provider, upstream_model, canonical_request, effective_stream);
                }
            }
            // Only a relay that speaks the Responses wire shape can be holding
            // the state, and only when it asked for this: the flag is a
            // workaround for one deployment, not a global opinion about
            // statelessness. A converted body (chat) has no such state left, so
            // this runs after the branch above and only touches a passthrough.
            if (provider->strip_responses_state && !media && kind != "embeddings" &&
                wireShapeOf(egress_protocol) == WireShape::Responses) {
                payload = stripResponsesState(payload, stripped_state);
            }

            ctx.attempted_upstream = true;
            ProviderConfig forwarded_provider = providerForRequest(*provider, req);
            // Plugins use the regular HTTP/JSON transport and bearer/configured
            // headers. The public raw transport rejects unadapted plugin names.
            if (codex) {
                auto transport = plugin_logins.transport(*provider);
                if (!transport) {
                    last_error = transport.error();
                    last_status = 502;
                    continue;
                }
                forwarded_provider = std::move(*transport);
            } else if (plugin && plugin->oauth) {
                auto transport = plugin_logins.transport(*provider, plugin->id, *plugin->oauth);
                if (!transport) {
                    last_error = transport.error();
                    last_status = 502;
                    continue;
                }
                forwarded_provider = std::move(*transport);
            } else if (plugin) forwarded_provider.protocol = "openai";
            if (ctx.stream) {
                last_status = relayStream(ctx, res, forwarded_provider, candidate, path, payload, attempt,
                                          budget, last_error, ingress_protocol, request_type, media,
                                          slot, stripped_state, codex ? nullptr : plugin, std::move(plugin_context),
                                          std::move(js_context), codex);
                if (last_status == 0) {
                    return; // committed: the response is the client's now
                }
                continue;
            }

            const double attempt_started = nowUnix();
            UpstreamResult result = codex ? detail::postCodexBuffered(forwarded_provider, payload) : media
                ? upstreamPostRaw(forwarded_provider, path, payload, request_type)
                : upstreamPost(forwarded_provider, path, payload);
            const auto waited_ms = [&] { return (attempt_started - ctx.started) * 1000.0; };
            if (!result.ok) {
                last_error = std::format("{}: {}", provider->id, result.error);
                last_status = 502;
                router.recordFailure(provider->id, upstream_model, result.error, nowUnix());
                // No response at all: the request never reached the relay's
                // socket, so it counts as nothing sent.
                recordAttempt(provider->id, ctx.model, AttemptOutcome::Failure,
                              result.latency_ms, 0, 0, 0);
                continue;
            }

            // Classified through the same gate the streaming path uses, so a
            // relay that reports its own capacity problem under a 400 fails
            // over on both transports instead of only on one of them.
            const std::vector<std::pair<std::string, std::string>> upstream_headers(
                result.headers.begin(), result.headers.end());
            const UpstreamFailure verdict =
                classifyUpstreamFailure(result.status, result.body, upstream_headers);
            const bool is_cf_block = verdict.cloudflare_blocked;
            const bool is_html_err = verdict.html_page;
            const bool retryable = verdict.worth_retrying;
            const bool more = attempt + 1 < budget;

            if (retryable && more) {
                last_error = is_cf_block
                                 ? std::format("{}: Cloudflare WAF blocked (HTTP {})", provider->id, result.status)
                                 : std::format("{}: HTTP {}", provider->id, result.status);
                if (!Router::retryableStatus(result.status) && !is_cf_block) {
                    // Name the reason the status code does not: an operator
                    // reading the log needs to know why a 400 moved on.
                    last_error += ", capacity limit in the body";
                }
                last_status = result.status;
                router.recordFailure(provider->id, upstream_model, last_error, nowUnix(),
                                     retryAfterSeconds(result.headers));
                recordAttempt(provider->id, ctx.model, AttemptOutcome::Failure,
                              result.latency_ms, 0, 0, 0, payload.size());
                logFailover(ctx, provider->id, static_cast<int>(attempt), upstream_model,
                            result.latency_ms, waited_ms(), result.status,
                            std::format("{} — failing over", last_error),
                            static_cast<int>(budget));
                continue;
            }

            // Terminal: a success, or a status no other relay could fix.
            // Either way the answer is passed through — which is what lets a
            // relay's own 400 ("context length exceeded") reach the user
            // unedited instead of becoming a generic gateway error.
            //
            // If the upstream returned an HTML error page (e.g. Cloudflare WAF
            // block, Nginx 502 HTML), wrap it as standard OpenAI error JSON
            // so client libraries (OpenAI Python SDK, LangChain) do not crash
            // with JSONDecodeError.
            const bool good = result.status >= 200 && result.status < 300;
            std::string decoded;
            if (codex && good) {
                decoded = adaptChatResponse(forwarded_provider, result.body, ctx.model);
            } else if (plugin && good) {
                auto &args = plugin_context;
                args["status"] = result.status;
                args["body"] = json::parse(result.body, nullptr, false);
                json hook_state = json::object();
                auto converted = args["body"].is_discarded() ? std::nullopt
                    : plugin->call("decode", args, json::object(), hook_state);
                if (!converted || !converted->is_object()) {
                    recordSystem(plugin->id + " / decode: plugin protocol could not decode the response", "warn");
                    last_error = "plugin protocol could not decode the response";
                    last_status = 502;
                    recordAttempt(provider->id, ctx.model, AttemptOutcome::Failure,
                                  result.latency_ms, result.body.size(), 0, 0, payload.size());
                    continue;
                }
                (*converted)["model"] = ctx.model;
                decoded = dumpJson(*converted);
            }
            const bool relay_behaved = good || (!retryable && !is_html_err && result.status != 403);
            if (relay_behaved) {
                router.recordSuccess(provider->id, upstream_model, result.latency_ms, nowUnix());
            } else {
                router.recordFailure(provider->id, upstream_model, std::format("HTTP {}", result.status),
                                     nowUnix(), retryAfterSeconds(result.headers));
            }

            ProviderStat usage;
            const std::string &usage_body = plugin && good ? decoded : result.body;
            ProxyServer::accumulateUsage(usage_body, usage);
            const bool usage_reported = tokenUsageReported(usage_body);
            const auto [p_in, p_out] = provider->pricesFor(upstream_model, ctx.model);
            const double attempt_cost =
                estimateCost(p_in, p_out, usage.tokens_prompt, usage.tokens_completion);
            recordAttempt(provider->id, ctx.model,
                          relay_behaved ? AttemptOutcome::Success : AttemptOutcome::Failure,
                          result.latency_ms, result.body.size(), usage.tokens_prompt,
                          usage.tokens_completion, payload.size(), attempt_cost);
            // Only a relay that answered usefully becomes the conversation's
            // home: pinning a conversation to whatever answered "400 context
            // length exceeded" would bake in the failure.
            noteAffinity(ctx, provider->id,
                                good ? AttemptOutcome::Success : AttemptOutcome::Failure);
            if (good && attempt > 0) {
                noteAbsorbed(provider->id);
            }

            std::string out_body = result.body;
            std::string out_content_type = contentTypeOf(result);
            if (is_html_err) {
                const std::string msg = summarizeHtmlError(provider->id, result.status,
                                                           result.headers, result.body);
                out_body = dumpJson(
                errorBody(msg, "upstream_error", is_cf_block ? "cf_blocked" : "upstream_error"));
                out_content_type = "application/json";
            } else if (good && kind != "embeddings") {
                if (codex && ingress_protocol == "openai_responses") {
                    auto response = json::parse(result.body, nullptr, false);
                    response["model"] = ctx.model;
                    out_body = dumpJson(response);
                } else if (same_protocol) {
                    out_body = result.body;
                    out_content_type = contentTypeOf(result);
                } else {
                    std::string canonical_resp = plugin ? std::move(decoded)
                                                        : adaptChatResponse(*provider, result.body, ctx.model);
                    if (ingress_protocol == "openai") {
                        out_body = canonical_resp;
                    } else if (ingress_protocol == "openai_responses") {
                        out_body = adaptChatToResponses(canonical_resp, ctx.model);
                    } else if (ingress_protocol == "anthropic") {
                        out_body = adaptChatToAnthropic(canonical_resp, ctx.model);
                    } else if (ingress_protocol == "gemini") {
                        out_body = adaptChatToGemini(canonical_resp, ctx.model);
                    }
                    out_content_type = "application/json";
                }
            }

            res.status = result.status;
            if (ctx.js && ctx.js->has("onResponse") && !is_html_err && result.body.size() <= 4 * 1024 * 1024) {
                auto original = json::parse(out_body, nullptr, false);
                if (original.is_object()) {
                    js_context["status"] = result.status;
                    auto edited = ctx.js->rewrite("onResponse", original, js_context);
                    if (edited != original) out_body = dumpJson(edited);
                }
            }
            for (const auto &[name, value] : result.headers) {
                if (!isHopByHop(name) && (!(is_html_err || (plugin && good)) || !ciEqual(name, "content-type"))) {
                    res.set_header(name, value);
                }
            }
            res.set_content(out_body, out_content_type);
            if (cacheable && good && response_cache.enabled()) {
                // Stored after the client-facing transformation, not before: the
                // cache must hold what this client would have been sent, or a
                // later hit would hand an Anthropic client an OpenAI body.
                response_cache.store(cache_key,
                                     CachedResponse{result.status, out_content_type, out_body},
                                     nowUnix());
                // Marked only when the cache actually stored something. A
                // disabled cache that still answered "miss" would be claiming a
                // decision it did not make, and an operator debugging a stale
                // answer would look in the wrong place.
                res.set_header("X-Gale-Cache", "miss");
            }

            finish(ctx, {.provider = provider->id,
                         .upstream_model = upstream_model,
                         .status = result.status,
                         .bytes = out_body.size(),
                         .prompt_tokens = usage.tokens_prompt,
                         .completion_tokens = usage.tokens_completion,
                         .cost_usd = attempt_cost,
                         .usage_reported = usage_reported,
                         .request_bytes = payload.size(),
                         .cache_status = cacheable && good && response_cache.enabled() ? "miss" : std::string{},
                         .message = std::format("{} → {}{}", ctx.model, upstream_model,
                                                strippedStateNote(stripped_state)),
                         // A buffered answer arrives in one piece: httplib reports one
                         // number for connect-plus-answer, so that number is the relay's
                         // time to first byte and there is no streaming phase to report.
                         .wait_ms = waited_ms(),
                         .ttfb_ms = result.latency_ms,
                         .response_body = logged_body(ctx, out_body),
                         .failover = attempt > 0,
                         .attempt = static_cast<int>(attempt) + 1,
                         .attempts_total = static_cast<int>(budget)});
            return;
        }

        // A request that ran out of time is a gateway timeout, not a service
        // that is unavailable: the relays may be perfectly fine, they were
        // simply not given the chance. The retryable-status rule below would
        // otherwise turn it into a 503, which says something less true.
        //
        // A relay-side limit is reported as 429 rather than 503 because it comes
        // with a real Retry-After and because the client's remedy is to slow
        // down and come back, which is exactly what a 429 says.
        const int status = deadline_hit
                               ? 504
                               : (rate_limited
                                      ? 429
                                      : (last_status != 0 && !Router::retryableStatus(last_status)
                                             ? last_status
                                             : 503));
        if (last_error.empty()) {
            last_error = std::format("every relay for `{}` was skipped or disabled", ctx.model);
        }
        sendError(res, status, last_error, rate_limited ? "rate_limit_error" : "upstream_error",
                  rate_limited ? "relay_capacity_exceeded" : "all_relays_failed");
        if (rate_limited) {
            res.set_header("Retry-After", std::to_string(last_retry_after));
        }
        finish(ctx, {.status = status,
                     .message = last_error,
                     .failover = budget > 1,
                     .attempt = static_cast<int>(budget),
                     .attempts_total = static_cast<int>(budget)});
    }

    // Runs one streaming attempt. Returns 0 when the response was committed —
    // the caller must then return — and the HTTP status it failed with
    // otherwise.
    int relayStream(const RequestContext &ctx, h::Response &res, const ProviderConfig &provider,
                    const Candidate &candidate, const std::string &path,
                    const std::string &payload, std::size_t attempt, std::size_t budget,
                    std::string &last_error, const std::string &ingress_protocol,
                    const std::string &request_type = "application/json",
                    bool opaque_response = false,
                    std::shared_ptr<UpstreamSlot> slot = nullptr,
                    int stripped_state = 0, std::shared_ptr<const detail::JsPlugin> plugin = nullptr,
                    json plugin_context = nullptr,
                    json js_context = nullptr, bool codex = false) {
        if (const auto proxy = resolveUpstreamProxy(); proxy.scheme == "https" && !proxy.warning.empty()) {
            last_error = proxy.warning;
            return 502;
        }
        std::string root;
        std::string prefix;
        std::string scheme;
        if (!splitBaseUrl(provider.base_url, root, prefix, scheme)) {
            last_error = std::format("{}: invalid base_url", provider.id);
            router.recordFailure(provider.id,
                                 candidate.model.empty() ? ctx.model : candidate.model,
                                 "invalid base_url", nowUnix());
            recordAttempt(provider.id, ctx.model, AttemptOutcome::Failure, 0.0, 0, 0, 0);
            return 502;
        }

        auto bridge = std::make_shared<StreamBridge>();
        // One transport attempt: take a pooled connection, build the request on
        // it, and start the reader that will deliver the answer. A lambda because
        // it can run a second time (see the retry at the gate), and because
        // duplicating twenty lines of request setup is how two copies drift.
        std::shared_ptr<h::Client> client;
        std::thread reader;
        const auto open_transport = [&] {
            // The connection comes from the same per-thread pool the buffered
            // path uses, so a streamed request does not pay for a TCP and TLS
            // handshake the previous one already paid for. Configuration is
            // therefore also shared with that path (follow_location, both
            // timeouts, keep-alive, the trust store) instead of being repeated
            // here, where it could drift.
            UpstreamConnection connection = checkoutUpstreamConnection(root, provider);
            client = std::shared_ptr<h::Client>(connection,
                                                static_cast<h::Client *>(connection.get()));
            bridge->client = client;
            {
                // A retry starts from a clean bridge: whatever the failed attempt
                // had queued is not part of the answer the client will get.
                std::scoped_lock lock{bridge->mutex};
                bridge->headers_ready = false;
                bridge->finished = false;
                bridge->aborted = false;
                bridge->error.clear();
                bridge->error_code = h::Error::Success;
                bridge->queue.clear();
                bridge->queued_bytes = 0;
            }
            if (!client->is_valid()) {
                std::scoped_lock lock{bridge->mutex};
                bridge->error = "cannot initialize upstream client";
                bridge->finished = true;
                bridge->cv.notify_all();
                return;
            }

            h::Request upstream;
            upstream.method = "POST";
            upstream.path = joinPath(prefix, path);
            upstream.body = payload;
            upstream.set_header("Content-Type", "application/json");
            upstream.set_header("Accept", opaque_response ? "*/*" : "text/event-stream");
            upstream.set_header("User-Agent", std::string{kUserAgent});
            // The same auth unit the buffered path uses, so a signature or a
            // minted Vertex token is produced identically on both legs. A
            // credential that cannot be produced is reported through the bridge,
            // which is what turns it into a failover rather than a crash.
            auto auth = upstreamAuthHeaders(provider, "POST", upstream.path, payload, nowUnix());
            if (!auth) {
                std::scoped_lock lock{bridge->mutex};
                bridge->error = auth.error();
                bridge->finished = true;
                bridge->cv.notify_all();
                return; // never send an unsigned/unauthenticated fallback request
            } else {
                for (const auto &header : *auth) {
                    upstream.set_header(header.name, header.value);
                }
            }
            for (const auto &[name, value] : provider.headers) {
                if (!name.empty()) {
                    upstream.headers.erase(name);
                    upstream.set_header(name, isSecretReference(value) ? resolveSecret(value) : value);
                }
            }

            // Provider headers cannot override a multipart boundary.
            if (opaque_response) {
                upstream.headers.erase("Content-Type");
                upstream.set_header("Content-Type", request_type);
            }

            upstream.response_handler = [bridge](const h::Response &response) {
                std::scoped_lock lock{bridge->mutex};
                if (response.status >= 300 && response.status < 400 &&
                    response.has_header("Location")) {
                    bridge->error = "upstream redirects are disabled; configure the final base_url";
                    bridge->finished = true;
                    bridge->cv.notify_all();
                    return false; // never commit or follow a credential-bearing redirect
                }
                bridge->status = response.status;
                bridge->headers_unix = nowUnix();
                bridge->headers.clear();
                for (const auto &[name, value] : response.headers) {
                    bridge->headers.emplace_back(name, value);
                }
                bridge->headers_ready = true;
                bridge->cv.notify_all();
                // The body is wanted either way: on 2xx it is the answer, on a
                // retryable status it is the diagnostic that gets logged.
                return true;
            };

            upstream.content_receiver = [bridge](const char *data, std::size_t length, std::size_t,
                                                 std::size_t) {
                std::unique_lock lock{bridge->mutex};
                if (bridge->aborted) {
                    return false;
                }
                bridge->cv.wait(lock, [&] {
                    return bridge->aborted || bridge->queued_bytes < kStreamHighWatermark;
                });
                if (bridge->aborted) {
                    return false;
                }
                bridge->queue.emplace_back(data, length);
                bridge->queued_bytes += length;
                bridge->cv.notify_all();
                return true;
            };

            reader = std::thread([bridge, client, upstream = std::move(upstream)]() mutable {
                auto result = client->send(upstream);
                std::scoped_lock lock{bridge->mutex};
                if (!result) {
                    if (bridge->error.empty()) bridge->error = errorText(result.error());
                    bridge->error_code = result.error();
                }
                bridge->finished = true;
                bridge->cv.notify_all();
            });
        };

        // What the relay was asked for: the route's model when it renames, the
        // client's otherwise. Declared before the gate because every outcome —
        // including the failovers, which log their own entry — records it.
        const std::string upstream_model = candidate.model.empty() ? ctx.model : candidate.model;

        // ── the failover gate ───────────────────────────────────────────────
        // Wait for headers-or-death. The deadline is generous because a relay
        // legitimately takes a while to first token on a large prompt; it
        // exists so a black-holed connection cannot pin a worker forever.
        const auto wait_for_gate = [&] {
            // Waiting for a relay to start answering is the one phase a request
            // deadline can still cut short: nothing has been sent to the client
            // yet, so giving up here is a failover, not a truncation.
            double seconds = static_cast<double>(std::max(10, provider.timeout_sec));
            if (ctx.config.server.request_deadline_sec > 0) {
                const double left = (ctx.started +
                                     static_cast<double>(ctx.config.server.request_deadline_sec)) -
                                    nowUnix();
                seconds = std::min(seconds, std::max(0.5, left));
            }
            std::unique_lock lock{bridge->mutex};
            bridge->cv.wait_for(lock, std::chrono::duration<double>(seconds),
                                [&] { return bridge->headers_ready || bridge->finished; });
            return bridge->headers_ready;
        };

        const double attempt_started = nowUnix();
        // Everything before this attempt — the proxy's own hand-off and whatever
        // earlier candidates cost — is "wait", and it is the number that makes a
        // failover chain's price visible.
        const auto waited_ms = [&] { return (attempt_started - ctx.started) * 1000.0; };
        open_transport();
        bool got_headers = wait_for_gate();
        if (!got_headers) {
            client->stop();
            if (reader.joinable()) {
                reader.join();
            }
            // `Error::Connection` is the one transport error that means nothing
            // was ever sent — the pooled socket was found dead and the reconnect
            // did not happen — which is why the buffered path retries it on a
            // fresh connection. This does the same, but only when there is no
            // other candidate to move to: otherwise failing over is both faster
            // and likelier to work, and the retry would only add a connect
            // timeout in front of a relay that is down.
            h::Error transport_error = h::Error::Success;
            {
                std::scoped_lock lock{bridge->mutex};
                transport_error = bridge->error_code;
            }
            if (transport_error == h::Error::Connection && attempt + 1 >= budget) {
                retireUpstreamConnection(root, provider);
                open_transport();
                got_headers = wait_for_gate();
            }
        }

        if (!got_headers) {
            // Transport failure before any byte: safe to fail over.
            {
                std::scoped_lock lock{bridge->mutex};
                bridge->aborted = true;
                bridge->cv.notify_all();
            }
            client->stop();
            if (reader.joinable()) {
                reader.join();
            }

            std::string reason;
            {
                std::scoped_lock lock{bridge->mutex};
                reason = bridge->error.empty() ? "no response headers" : bridge->error;
            }
            last_error = std::format("{}: {}", provider.id, reason);
            retireUpstreamConnection(root, provider);
            router.recordFailure(provider.id, upstream_model, reason, nowUnix());
            recordAttempt(provider.id, ctx.model, AttemptOutcome::Failure,
                          (nowUnix() - attempt_started) * 1000.0, 0, 0, 0);
            logFailover(ctx, provider.id, static_cast<int>(attempt), upstream_model,
                        (nowUnix() - attempt_started) * 1000.0, waited_ms(), 0,
                        std::format("{} — failing over", reason), static_cast<int>(budget));
            return 502;
        }

        int status = 0;
        {
            std::scoped_lock lock{bridge->mutex};
            status = bridge->status;
        }


        // The status alone does not decide this any more: a relay that reports
        // its own capacity problem under a 400 still has to be covered for by
        // the next candidate. The body is drained either way, because a
        // retryable failure needs the reason for the log and a terminal one
        // needs the body to answer the client with — so drain first, decide
        // after, and let the gate below act on the verdict.
        std::string error_detail;
        std::vector<std::pair<std::string, std::string>> error_headers;
        UpstreamFailure verdict;
        if (status >= 400) {
            {
                std::unique_lock lock{bridge->mutex};
                bridge->cv.wait_for(lock, std::chrono::seconds(10),
                                    [&] { return bridge->finished; });
                for (const auto &chunk : bridge->queue) {
                    error_detail.append(chunk);
                    if (error_detail.size() > kMaxErrorBody) {
                        break;
                    }
                }
                error_headers = bridge->headers;
                bridge->aborted = true;
                bridge->cv.notify_all();
            }
            client->stop();
            if (reader.joinable()) {
                reader.join();
            }
            if (codex) {
                error_detail = R"({"error":{"message":"Codex request failed","type":"upstream_error"}})";
                std::erase_if(error_headers, [](const auto &header) { return !ciEqual(header.first, "retry-after"); });
            }
            verdict = classifyUpstreamFailure(status, error_detail, error_headers);
        }

        if (verdict.worth_retrying && attempt + 1 < budget) {
            last_error = std::format("{}: HTTP {} {}", provider.id, status,
                                     truncateUtf8(trim(error_detail), 160));
            // The transfer was cut short, so its socket is not one to hand back.
            retireUpstreamConnection(root, provider);
            // A streamed 429 has the same thing to say about when it will be
            // ready as a buffered one does. A 400 that was really a capacity
            // limit says nothing about when, so it contributes no window.
            router.recordFailure(provider.id, upstream_model, std::format("HTTP {}", status), nowUnix(),
                                 retryAfterSeconds(error_headers));
            recordAttempt(provider.id, ctx.model, AttemptOutcome::Failure,
                          (nowUnix() - attempt_started) * 1000.0, 0, 0, 0, payload.size());
            logFailover(ctx, provider.id, static_cast<int>(attempt), upstream_model,
                        (nowUnix() - attempt_started) * 1000.0, waited_ms(), status,
                        std::format("HTTP {} — failing over{}", status,
                                    Router::retryableStatus(status)
                                        ? std::string{}
                                        : std::string{", capacity limit in the body"}),
                        static_cast<int>(budget));
            return status;
        }

        // ── a committed error is not a stream ───────────────────────────────
        // A relay's own 4xx/5xx that survives the failover gate is final, and
        // its body is a JSON error, not an event stream. Answering it with a
        // chunked provider would mislabel the content type AND hand httplib two
        // contradictory framings — and on that path httplib's body writer does
        // not install the sink's done() callback, so the provider's own
        // stream-termination call threw bad_function_call and killed the
        // process. Drain it and hand it back exactly like the non-streaming
        // path does: same status, same body, same headers.
        if (status >= 400) {
            // Already drained above, where the retry verdict was formed, and the
            // "retry or not" decision was made there too — reaching this point
            // means either the body was not retryable or there is no next
            // candidate left to retry on.
            const std::string &body = error_detail;

            const bool is_cf_block = verdict.cloudflare_blocked;
            const bool is_html_err = verdict.html_page;
            // Drained and stopped above: this socket is finished, not reusable.
            retireUpstreamConnection(root, provider);

            const bool ok_status = status >= 200 && status < 300;
            const bool relay_behaved =
                ok_status || (!verdict.worth_retrying && !is_html_err && status != 403);
            if (relay_behaved) {
                router.recordSuccess(provider.id, upstream_model, 0.0, nowUnix());
            } else {
                router.recordFailure(provider.id, upstream_model, std::format("HTTP {}", status), nowUnix(),
                                     retryAfterSeconds(error_headers));
            }
            ProviderStat error_usage;
            ProxyServer::accumulateUsage(body, error_usage);
            const auto [p_in, p_out] = provider.pricesFor(upstream_model, ctx.model);
            const double error_cost = estimateCost(p_in, p_out, error_usage.tokens_prompt, error_usage.tokens_completion);
            recordAttempt(provider.id, ctx.model,
                          relay_behaved ? AttemptOutcome::Success : AttemptOutcome::Failure,
                          (nowUnix() - attempt_started) * 1000.0, body.size(),
                          error_usage.tokens_prompt, error_usage.tokens_completion,
                          payload.size(), error_cost);

            std::string out_body = body;
            std::string out_content_type = contentTypeOf(error_headers);
            if (is_html_err) {
                const std::string msg = summarizeHtmlError(provider.id, status,
                                                           error_headers, body);
                out_body = dumpJson(
                errorBody(msg, "upstream_error", is_cf_block ? "cf_blocked" : "upstream_error"));
                out_content_type = "application/json";
            } else if (out_body.empty()) {
                // A relay that failed with a bare status still owes the caller
                // the OpenAI error shape every other failure path produces.
                out_body = dumpJson(errorBody(std::format("{}", provider.id), "upstream_error",
                                              "upstream_error"));
                out_content_type = "application/json";
            }

            res.status = status;
            for (const auto &[name, value] : error_headers) {
                if (!isHopByHop(name) && (!is_html_err || !ciEqual(name, "content-type"))) {
                    res.set_header(name, value);
                }
            }
            res.set_content(out_body, out_content_type);
            finish(ctx, {.provider = provider.id,
                         .upstream_model = upstream_model,
                         .status = status,
                         .bytes = out_body.size(),
                         .prompt_tokens = error_usage.tokens_prompt,
                         .completion_tokens = error_usage.tokens_completion,
                         .cost_usd = error_cost,
                         .usage_reported = tokenUsageReported(body),
                         .request_bytes = payload.size(),
                         .message = std::format(
                             "stream rejected with HTTP {} — returned verbatim", status),
                         .response_body = logged_body(ctx, out_body),
                         .failover = attempt > 0,
                         .attempt = static_cast<int>(attempt) + 1,
                         .attempts_total = static_cast<int>(budget)});
            return 0;
        }

        // ── committed ───────────────────────────────────────────────────────
        // Past the gate the status is final, retryable or not. It still has to
        // be classified before it is recorded: committing a relay's 429 as a
        // success would hide exactly the relay that needs the breaker.
        const bool good = status >= 200 && status < 300;
        const bool relay_ok = good || !Router::retryableStatus(status);
        if (relay_ok) {
            router.recordSuccess(provider.id, upstream_model, 0.0, nowUnix());
        } else {
            std::vector<std::pair<std::string, std::string>> commit_headers;
            {
                std::scoped_lock lock{bridge->mutex};
                commit_headers = bridge->headers;
            }
            router.recordFailure(provider.id, upstream_model, std::format("HTTP {}", status), nowUnix(),
                                 retryAfterSeconds(commit_headers));
        }

        std::vector<std::pair<std::string, std::string>> headers;
        {
            std::scoped_lock lock{bridge->mutex};
            headers = bridge->headers;
        }
        res.status = status;
        for (const auto &[name, value] : headers) {
            if (!codex && !isHopByHop(name) && !ciEqual(name, "content-type")) {
                res.set_header(name, value);
            }
        }

        // Keep the relay's own content type when it named one; SSE is the
        // default because that is what a streamed chat answer is.
        std::string stream_type = headerValue(headers, "content-type");
        if (stream_type.empty()) {
            stream_type = opaque_response ? "application/octet-stream" : "text/event-stream";
        } else if (!opaque_response && !startsWith(toLower(stream_type), "text/event-stream")) {
            stream_type = "text/event-stream";
        }
        const bool observe_sse = startsWith(toLower(stream_type), "text/event-stream");
        if (observe_sse) {
            res.set_header("Cache-Control", "no-cache");
            res.set_header("X-Accel-Buffering", "no");
        }

        const std::string provider_id = provider.id;
        const bool failover = attempt > 0;
        const bool absorbed = failover && good;
        const bool stream_ok = relay_ok;
        const int attempt_number = static_cast<int>(attempt) + 1;
        const int total_attempts = static_cast<int>(budget);
        // Captured by value: the request context must outlive the handler call,
        // and by-reference would dangle the moment serveJson returns.
        const RequestContext request_ctx = ctx;

        const std::string egress_proto = provider.protocol.empty() ? "openai" : provider.protocol;
        const std::string ingress_proto = ingress_protocol.empty() ? "openai" : ingress_protocol;
        // Shape, not name — see the note where the buffered path decides this.
        const bool same_protocol = wireShapeOf(ingress_proto) == wireShapeOf(egress_proto);

        std::shared_ptr<StreamProtocolAdapter> adapter;
        if (!opaque_response && !same_protocol) {
            adapter = std::make_shared<StreamProtocolAdapter>(egress_proto, ingress_proto, ctx.model, request_ctx.id);
            stream_type = "text/event-stream";
        }
        auto plugin_stream = plugin ? std::make_shared<detail::JsProviderStream>(std::move(plugin), std::move(plugin_context)) : nullptr;

        // Counting a streamed answer's tokens means watching the stream: the
        // usage block sits somewhere in the tail, and the reader the
        // non-streaming path uses never gets a body here to read it from.
        auto usage_observer = std::make_shared<StreamUsageObserver>();
        auto media_usage_filter = opaque_response ? std::make_shared<MediaUsageFilter>() : nullptr;

        // The log's copy of a streamed answer, for the same reason and with the
        // same bound: a stream is relayed as it arrives, so "the response body"
        // has to be accumulated on the way past. Shared with the provider below,
        // which is what actually sees the bytes that reach the client.
        const bool log_body = ctx.config.server.log_bodies && !opaque_response;
        const std::size_t log_body_limit =
            static_cast<std::size_t>(ctx.config.server.log_body_limit);
        auto streamed_body = std::make_shared<std::string>();
        const std::uint64_t payload_size = payload.size();

        res.set_chunked_content_provider(
            stream_type,
            [this, bridge, client, provider_id, upstream_model, request_ctx, failover, absorbed,
             stream_ok, attempt_number, total_attempts, attempt_started,
             adapter, plugin_stream, codex, codex_events = detail::CodexEvents{}, js_context = std::move(js_context),
             usage_observer, provider_root = root, provider, log_body, log_body_limit,
             streamed_body, payload_size, observe_sse, media_usage_filter, stripped_state,
             slot = std::move(slot)](std::size_t, h::DataSink &sink) mutable -> bool {
                // Where this attempt's time went. `headers_unix` is the first
                // response byte, which is the boundary between the relay thinking
                // and the answer arriving; before it, the whole elapsed time is
                // the relay's (or a failure's).
                const auto phases = [&bridge, attempt_started](double fallback_ttfb) {
                    double first_byte = 0.0;
                    {
                        std::scoped_lock lock{bridge->mutex};
                        first_byte = bridge->headers_unix;
                    }
                    const std::pair<double, double> out{
                        first_byte > 0.0 ? (first_byte - attempt_started) * 1000.0 : fallback_ttfb,
                        first_byte > 0.0 ? (nowUnix() - first_byte) * 1000.0 : 0.0};
                    return out;
                };
                for (;;) {
                    std::string chunk;
                    bool done = false;
                    {
                        std::unique_lock lock{bridge->mutex};
                        if (!bridge->queue.empty()) {
                            chunk = std::move(bridge->queue.front());
                            bridge->queue.pop_front();
                            bridge->queued_bytes -= chunk.size();
                        } else if (bridge->finished) {
                            done = true;
                        } else if (bridge->aborted) {
                            return false;
                        } else {
                            bridge->cv.wait_for(lock, std::chrono::milliseconds(200), [&] {
                                return !bridge->queue.empty() || bridge->finished || bridge->aborted;
                            });
                            continue;
                        }
                    }
                    // Wake the reader: it may have been parked on the
                    // high-water mark that this pop just cleared.
                    bridge->cv.notify_all();

                    std::string stream_error;
                    bool conversion_failed = false;
                    if (done) {
                        std::scoped_lock lock{bridge->mutex};
                        stream_error = bridge->error;
                    }
                    if (codex && stream_error.empty() &&
                        (done ? !codex_events.response().is_object() : !codex_events.feed(chunk))) {
                        stream_error = "Codex response did not complete";
                    }
                    if (plugin_stream && stream_error.empty()) {
                        auto converted = done ? plugin_stream->finish() : plugin_stream->feed(chunk);
                        if (converted) {
                            chunk = std::move(*converted);
                        } else {
                            conversion_failed = true;
                            stream_error = converted.error();
                        }
                    }
                    if (!stream_error.empty()) {
                        // Headers are committed: neither a transport failure
                        // nor a plugin failure can switch providers or emit DONE.
                        {
                            std::scoped_lock lock{bridge->mutex};
                            bridge->aborted = true;
                        }
                        bridge->cv.notify_all();
                        client->stop();
                        retireUpstreamConnection(provider_root, provider);
                        if (!conversion_failed) router.recordFailure(provider_id, upstream_model, stream_error, nowUnix());
                        const double latency = (nowUnix() - attempt_started) * 1000.0;
                        const auto bytes = bridge->bytes_out.load();
                        const auto tokens = usage_observer->usage();
                        const auto measured = phases(latency);
                        const auto [stream_p_in, stream_p_out] = provider.pricesFor(upstream_model, request_ctx.model);
                        const double cost = estimateCost(stream_p_in, stream_p_out, tokens.prompt, tokens.completion);
                        recordAttempt(provider_id, request_ctx.model, AttemptOutcome::Failure, latency, bytes,
                                      tokens.prompt, tokens.completion, payload_size, cost);
                        finish(request_ctx, {.provider = provider_id,
                                             .upstream_model = upstream_model,
                                             .status = 502,
                                             .bytes = bytes,
                                             .prompt_tokens = tokens.prompt,
                                             .completion_tokens = tokens.completion,
                                             .cost_usd = cost,
                                             .request_bytes = payload_size,
                                             .message = "upstream stream interrupted: " + stream_error,
                                             .wait_ms = (attempt_started - request_ctx.started) * 1000.0,
                                             .ttfb_ms = measured.first,
                                             .stream_ms = measured.second,
                                             .response_body = log_body ? *streamed_body : std::string{},
                                             .failover = failover,
                                             .attempt = attempt_number,
                                             .attempts_total = total_attempts});
                        return false;
                    }
                    if (done) {
                        std::string fin;
                        if (plugin_stream) {
                            usage_observer->feed(chunk);
                            fin = adapter ? adapter->feed(chunk) : std::move(chunk);
                        }
                        if (adapter) {
                            fin += adapter->finish();
                        }
                        if (observe_sse && request_ctx.js) {
                            fin = request_ctx.js->events(fin, js_context);
                            fin += request_ctx.js->flushEvents();
                        }
                        if (!fin.empty() && (!sink.is_writable || sink.is_writable()) &&
                            sink.write(fin.data(), fin.size())) {
                            bridge->bytes_out += fin.size();
                        }
                        // httplib only installs the sink's done() callback on
                        // the two chunked body writers; the Content-Length
                        // writer calls the provider directly and leaves it
                        // empty. Terminating through an unset std::function
                        // throws bad_function_call inside the server's request
                        // thread, which std::terminate turns into a dead
                        // process — so this is checked, not assumed. The code
                        // above keeps the two framings from ever meeting, and
                        // this is the belt to that pair of braces.
                        if (sink.done) {
                            sink.done();
                        }
                        const double latency = (nowUnix() - attempt_started) * 1000.0;
                        const std::uint64_t bytes = bridge->bytes_out.load();
                        const TokenUsage tokens = usage_observer->usage();
                        // A stream is the one case where the two halves of a
                        // relay's cost are separable: how long it took to start
                        // answering, and how long the answer took to arrive.
                        const std::pair<double, double> measured = phases(latency);
                        const double ttfb = measured.first;
                        const double streamed_for = measured.second;
                        const auto [stream_p_in, stream_p_out] =
                            provider.pricesFor(upstream_model, request_ctx.model);
                        const double attempt_cost =
                            estimateCost(stream_p_in,
                                         stream_p_out, tokens.prompt,
                                         tokens.completion);
                        recordAttempt(provider_id, request_ctx.model,
                                      stream_ok ? AttemptOutcome::Success
                                                : AttemptOutcome::Failure,
                                      latency, bytes, tokens.prompt, tokens.completion,
                                      payload_size, attempt_cost);
                        noteAffinity(request_ctx, provider_id,
                                     stream_ok ? AttemptOutcome::Success
                                               : AttemptOutcome::Failure);
                        if (absorbed) {
                            noteAbsorbed(provider_id);
                        }
                        finish(request_ctx, {.provider = provider_id,
                                             .upstream_model = upstream_model,
                                             .status = bridge->status,
                                             .bytes = bytes,
                                             .prompt_tokens = tokens.prompt,
                                             .completion_tokens = tokens.completion,
                                             .cost_usd = attempt_cost,
                                             .usage_reported = tokens.reported,
                                             .request_bytes = payload_size,
                                             .message = std::format("stream complete · {} · {}{}",
                                                                    humanBytes(bytes),
                                                                    humanMillis(latency),
                                                                    strippedStateNote(stripped_state)),
                                             .wait_ms = (attempt_started - request_ctx.started) * 1000.0,
                                             .ttfb_ms = ttfb,
                                             .stream_ms = streamed_for,
                                             .response_body = log_body ? *streamed_body
                                                                       : std::string{},
                                             .failover = failover,
                                             .attempt = attempt_number,
                                             .attempts_total = total_attempts});
                        return true;
                    }

                    if (chunk.empty()) {
                        continue;
                    }
                    // Watched before conversion: the counts are the upstream's.
                    if (observe_sse || plugin_stream) {
                        if (media_usage_filter) usage_observer->feed(media_usage_filter->feed(chunk));
                        else usage_observer->feed(chunk);
                    }

                    std::string send_chunk;
                    if (adapter) {
                        send_chunk = adapter->feed(chunk);
                    } else {
                        send_chunk = std::move(chunk);
                    }
                    if (observe_sse && request_ctx.js) send_chunk = request_ctx.js->events(send_chunk, js_context);

                    if (send_chunk.empty()) {
                        continue;
                    }

                    // A dead peer can also be caught before the write buffer
                    // notices, and a half-written chunk is worse than a clean
                    // close. Treated exactly like a failed write.
                    const bool writable = !sink.is_writable || sink.is_writable();
                    if (writable && log_body && streamed_body->size() < log_body_limit) {
                        // Capped as it goes, so a long answer cannot make the log
                        // grow beyond what the operator allowed for an entry, and
                        // redacted for the same reason the request body is: a
                        // relay's answer can quote a key back.
                        const std::string masked = redactSecrets(std::string_view{send_chunk}.substr(
                            0, std::min(send_chunk.size(),
                                        log_body_limit - streamed_body->size())));
                        streamed_body->append(masked);
                    }
                    if (!writable || !sink.write(send_chunk.data(), send_chunk.size())) {
                        // The client hung up. Tell the reader, and unblock it
                        // from a socket nobody is waiting on any more.
                        {
                            std::scoped_lock lock{bridge->mutex};
                            bridge->aborted = true;
                        }
                        bridge->cv.notify_all();
                        client->stop();
                        // Same thread as the checkout, so the pool this retires
                        // from is the pool it came out of.
                        retireUpstreamConnection(provider_root, provider);
                        const double latency = (nowUnix() - attempt_started) * 1000.0;
                        const std::uint64_t bytes = bridge->bytes_out.load();
                        const std::pair<double, double> measured = phases(latency);
                        recordAttempt(provider_id, request_ctx.model,
                                      AttemptOutcome::Aborted, latency, bytes, 0, 0,
                                      payload_size);
                        finish(request_ctx,
                               {.provider = provider_id,
                                .upstream_model = upstream_model,
                                .status = 0,
                                .bytes = bytes,
                                .request_bytes = payload_size,
                                .message = "client disconnected before the stream ended",
                                .wait_ms = (attempt_started - request_ctx.started) * 1000.0,
                                .ttfb_ms = measured.first,
                                .stream_ms = measured.second,
                                .response_body = log_body ? *streamed_body : std::string{},
                                .failover = failover,
                                .attempt = attempt_number,
                                .attempts_total = total_attempts});
                        return false;
                    }
                    bridge->bytes_out += send_chunk.size();
                }
            },
            [this, bridge, client, provider_id, upstream_model, request_ctx, failover,
             attempt_number, total_attempts, payload_size, provider_root = root, provider](bool) {
                // This fires at the end of EVERY chunked response, not only when
                // something went wrong, which makes it the place that decides
                // whether the connection goes back to the pool or is retired.
                //
                // A transfer that finished left its socket in a clean state, so
                // the client must NOT be stopped here: `stop()` closes the
                // socket, and closing it after every streamed answer is exactly
                // what would make the pool pointless — the next request would
                // dial a fresh connection and pay the handshake the pool exists
                // to avoid. A release that arrives while the reader is still on
                // the socket is a different thing (the reader would otherwise
                // outlive the response), and that one is stopped and retired.
                bool finished = false;
                {
                    std::scoped_lock lock{bridge->mutex};
                    finished = bridge->finished;
                    if (!finished) {
                        bridge->aborted = true;
                    }
                }
                if (!finished) {
                    bridge->cv.notify_all();
                    client->stop();
                    retireUpstreamConnection(provider_root, provider);
                }

                // finish() is idempotent, so this is a no-op on every path
                // that already accounted for the request. It is here for the
                // one path that has no other reporter: httplib released the
                // provider WITHOUT ever calling it — a client that vanished
                // between the handler returning and the body being written.
                // Without this the in-flight counter would never come down and
                // the console would report a permanently busy server.
                finish(request_ctx, {.provider = provider_id,
                                     .upstream_model = upstream_model,
                                     .status = 0,
                                     .bytes = bridge->bytes_out.load(),
                                     .request_bytes = payload_size,
                                     .message = "stream ended before any bytes were written",
                                     .failover = failover,
                                     .attempt = attempt_number,
                                     .attempts_total = total_attempts});
            });

        // The provider owns the bridge now; the reader ends with the stream.
        reader.detach();
        return 0;
    }
};

// ─────────────────────────────────────────────────────────────────────────────
// ProxyServer
// ─────────────────────────────────────────────────────────────────────────────

ProxyServer::ProxyServer() : impl_(std::make_unique<Impl>()) {}

ProxyServer::~ProxyServer() {
    stop();
    // Belt and braces: stop() returns early when it already ran, so join the
    // plugin update worker here too — it must never outlive the plugins it
    // touches.
    if (impl_) impl_->stopPluginUpdates();
}

bool ProxyServer::running() const {
    return impl_->running.load();
}

std::string ProxyServer::boundAddress() const {
    std::scoped_lock lock{impl_->config_mutex};
    return impl_->bound_server.host;
}

int ProxyServer::boundPort() const {
    return impl_->bound_port.load();
}

void ProxyServer::setConfigPath(std::string path) {
    impl_->setConfigPath(std::move(path));
}

std::expected<void, std::string> ProxyServer::start(const AppConfig &config) {
    ensureLocalTimezone();
    if (impl_->running.load()) {
        return std::unexpected(std::string{"server is already running"});
    }

    // TLS is a startup invariant, including --force: invalid credentials must
    // never silently turn a requested HTTPS listener into plaintext HTTP.
    impl_->js_plugins.reload(impl_->jsDirectory());
    for (const auto &issue : impl_->validateActiveConfig(config).issues) {
        if (issue.level == ValidationIssue::Level::Error &&
            (startsWith(issue.path, "server.tls_") || issue.path.ends_with(".protocol"))) {
            return std::unexpected(issue.path + ": " + issue.message);
        }
    }
    {
        std::scoped_lock lock{impl_->config_mutex};
        impl_->config = config;
        impl_->bound_server = config.server;
    }
    impl_->router.setConfig(config);
    // The gates are configured here as well as in applyConfig(), because start()
    // does not go through applyConfig() and a freshly started server must not
    // run with the previous process's limits — or, on a first start, with none.
    impl_->upstream_limiter.setConfig(config);
    impl_->response_cache.configure(config.server.response_cache_ttl_sec,
                                   config.server.response_cache_max_entries);
    impl_->traffic_bucket_sec = std::clamp(config.server.traffic_bucket_sec, 60, 86400);
    impl_->traffic_bucket_count =
        static_cast<std::size_t>(std::clamp(config.server.traffic_bucket_count, 2, 10000));
    {
        std::scoped_lock lock{impl_->otlp_mutex};
        impl_->otlp_endpoint = config.server.otlp_endpoint;
    }
    {
        std::scoped_lock lock{impl_->telemetry_mutex};
        impl_->log.setCapacity(static_cast<std::size_t>(std::max(16, config.server.log_capacity)));
    }
    impl_->setPersistence(config.server.persist_telemetry);
    // A verified health probe produces a friendlier diagnostic than bind's
    // address-in-use error; exclusive socket options below remain authoritative.
    if (config.server.port != 0) {
        const std::filesystem::path pid_path = defaultPidPath(config.server.port);
        if (const std::string clash = existingInstance(config.server, pid_path);
            !clash.empty()) {
            return std::unexpected(clash);
        }
    }
    impl_->stopping.store(false);
    // A restarted server must run its periodic plugin checks again: the previous
    // stop() left this flag set, and startPluginUpdates() would then spin up a
    // worker that exits on its first tick.
    impl_->plugin_update_stop.store(false, std::memory_order_relaxed);

    if (config.server.tls_cert_file.empty()) {
        impl_->server = std::make_unique<h::Server>();
    } else {
        // Load PEM through native filesystem paths on all platforms, retaining
        // the chain and never handing OpenSSL a lossy ANSI filename.
        const auto cert_path = pathFromUtf8(config.server.tls_cert_file);
        const auto key_path = pathFromUtf8(config.server.tls_key_file);
        impl_->server = std::make_unique<h::SSLServer>([cert_path, key_path](h::tls::ctx_t context) {
            auto *ctx = static_cast<SSL_CTX *>(context);
            SSL_CTX_set_default_passwd_cb(ctx, [](char *, int, int, void *) -> int { return 0; });
            return detail::loadCertificateChain(ctx, cert_path) && detail::loadPrivateKey(ctx, key_path);
        });
        if (!impl_->server->is_valid()) {
            return std::unexpected(std::string{"cannot initialize HTTPS listener from TLS files"});
        }
    }
    auto &server = *impl_->server;
    // Do not share the listening port, even when a TLS probe cannot verify an
    // existing instance's private CA. SO_REUSEADDR still permits quick restarts.
    server.set_socket_options([](auto sock) {
        int yes = 1;
#ifdef _WIN32
        setsockopt(sock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char *>(&yes), sizeof(yes));
#else
        setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char *>(&yes), sizeof(yes));
#endif
    });
    server.set_payload_max_length(kMaxRequestBody);
    server.set_keep_alive_max_count(64);
    // SSE is the leg this whole proxy exists for, and it is the one leg that
    // writes a burst of tiny payloads back to back. With Nagle on (httplib's
    // default) the first chunk leaves immediately and every following one waits
    // for the previous to be ACKed; a client that delays that ACK — the default
    // on Linux and Windows — then adds its timer to every single chunk. Measured
    // on loopback against a relay that answers in 0.1 ms: the buffered path
    // (one large write) stays at 0.7 ms, the streamed path sat at 42 ms for the
    // whole answer, and the same stream dropped to 0.9 ms the moment the client
    // ACKed immediately. The cost is a handful of extra small packets per
    // answer, which is exactly what the proxy already emits one frame at a time.
    server.set_tcp_nodelay(true);
    // 0 means "no write deadline". A streamed answer can legitimately idle for
    // a long time between tokens, and a write timeout would cut it off.
    server.set_write_timeout(0, 0);

    server.set_pre_routing_handler([this](const h::Request &req, h::Response &res) {
        // CORS belongs to the client-facing API only. `Access-Control-Allow-Origin: *`
        // on the management surface would let any page the operator visits read
        // this proxy's log — which can hold prompts — and POST /shutdown.
        if (startsWith(req.path, kAdminPrefix)) {
            res.set_header("Cache-Control", "no-store");
        } else {
            Impl::applyCors(req, res);
        }
        if (startsWith(req.path, kAdminPrefix) && !safeAdminWrite(req)) {
            sendError(res, 403, "cross-origin management writes are not allowed",
                      "authentication_error", "cross_origin_admin_request");
            return h::Server::HandlerResponse::Handled;
        }
        if (req.method == "OPTIONS") {
            res.status = 204;
            return h::Server::HandlerResponse::Handled;
        }
        // Liveness answers unauthenticated, as both protocol documents promise:
        // whatever runs a healthcheck does not carry the operator's key.
        if (healthProbeFor(req.path) != HealthProbe::None && req.method == "GET") {
            return h::Server::HandlerResponse::Unhandled;
        }
        if (Impl::authorized(impl_->snapshotConfig(), req)) {
            return h::Server::HandlerResponse::Unhandled;
        }
        sendError(res, 401, "missing or invalid API key; send `Authorization: Bearer <key>`",
                  "authentication_error", "invalid_api_key");
        return h::Server::HandlerResponse::Handled;
    });

    server.set_exception_handler(
        [](const h::Request &, h::Response &res, std::exception_ptr ep) {
            std::string detail = "unknown error";
            try {
                std::rethrow_exception(ep);
            } catch (const std::exception &ex) {
                detail = ex.what();
            } catch (...) {
            }
            sendError(res, 500, std::format("gale internal error: {}", detail),
                      "internal_error", "internal_error");
        });

    server.set_error_handler([](const h::Request &, h::Response &res) {
        // A provider-backed response owns its own framing: injecting a body
        // here would leave httplib with a Content-Length and a live content
        // provider at the same time, and it resolves that contradiction by
        // taking the Content-Length path — where the provider's sink has no
        // done() callback. Both conditions matter.
        if (res.body.empty() && !res.content_provider_) {
            const int status = res.status > 0 ? res.status : 500;
            sendError(res, status, "the request could not be routed", "invalid_request_error",
                      "not_found");
        }
    });

    // ── OpenAI surface ──────────────────────────────────────────────────────

    const auto pipeline = [this](const h::Request &req, h::Response &res, std::string_view kind,
                                 const MediaRequest *multipart = nullptr) {
        impl_->active_requests.fetch_add(1, std::memory_order_relaxed);
        try {
            impl_->serveJson(req, res, kind, multipart);
        } catch (...) {
            // A throw before finish() would otherwise leak the counter and make
            // the console report a permanently busy server.
            impl_->releaseInFlight();
            throw;
        }
    };

    server.Post("/v1/chat/completions",
                [pipeline](const h::Request &req, h::Response &res) { pipeline(req, res, "chat"); });
    // A few clients drop the /v1. Same handler, so behaviour cannot diverge
    // between the two spellings.
    server.Post("/chat/completions",
                [pipeline](const h::Request &req, h::Response &res) { pipeline(req, res, "chat"); });
    server.Post("/v1/embeddings", [pipeline](const h::Request &req, h::Response &res) {
        pipeline(req, res, "embeddings");
    });
    server.Post("/v1/completions",
                [pipeline](const h::Request &req, h::Response &res) { pipeline(req, res, "chat"); });
    server.Post("/v1/responses", [pipeline](const h::Request &req, h::Response &res) {
        pipeline(req, res, "responses");
    });
    server.Post("/responses", [pipeline](const h::Request &req, h::Response &res) {
        pipeline(req, res, "responses");
    });

    // Read MIME incrementally into bounded ordered parts. httplib's ordinary
    // handler separates fields/files, losing their interleaving and raw body.
    // The content reader preserves duplicate image[] / timestamp fields and
    // all part headers while sharing the JSON pipeline's admission point.
    for (const char *path : {"/v1/audio/transcriptions", "/v1/audio/translations",
                             "/v1/audio/speech", "/v1/images/generations",
                             "/v1/images/edits", "/v1/images/variations"}) {
        server.Post(path, [pipeline](const h::Request &req, h::Response &res,
                                    const h::ContentReader &reader) {
            const std::string_view kind = startsWith(req.path, "/v1/audio/") ? "audio" : "images";
            const bool multipart_only = req.path == "/v1/audio/transcriptions" ||
                                        req.path == "/v1/audio/translations" ||
                                        req.path == "/v1/images/variations";
            const bool json_only = req.path == "/v1/audio/speech" ||
                                   req.path == "/v1/images/generations";
            if ((multipart_only && !req.is_multipart_form_data()) ||
                (json_only && req.is_multipart_form_data())) {
                sendError(res, 415, multipart_only ? "multipart/form-data is required" : "application/json is required");
                return;
            }
            if (req.is_multipart_form_data()) {
                auto media = readMediaMultipart(reader);
                if (!media) {
                    sendError(res, res.status == 413 ? 413 : 400, media.error());
                    return;
                }
                pipeline(req, res, kind, &*media);
            } else {
                h::Request buffered = req;
                if (!reader([&](const char *data, std::size_t size) {
                        if (size > kMaxRequestBody - buffered.body.size()) return false;
                        buffered.body.append(data, size);
                        return true;
                    })) {
                    sendError(res, res.status == 413 ? 413 : 400, "could not read media request");
                    return;
                }
                pipeline(buffered, res, kind);
            }
        });
    }

    // Anthropic Messages API
    server.Post("/v1/messages", [pipeline](const h::Request &req, h::Response &res) {
        pipeline(req, res, "anthropic");
    });
    server.Post("/messages", [pipeline](const h::Request &req, h::Response &res) {
        pipeline(req, res, "anthropic");
    });

    // Google Gemini API
    server.Post(R"(/v1beta/models/(.*?):generateContent)", [pipeline](const h::Request &req, h::Response &res) {
        pipeline(req, res, "gemini");
    });
    server.Post(R"(/v1/models/(.*?):generateContent)", [pipeline](const h::Request &req, h::Response &res) {
        pipeline(req, res, "gemini");
    });
    server.Post(R"(/v1beta/models/(.*?):streamGenerateContent)", [pipeline](const h::Request &req, h::Response &res) {
        pipeline(req, res, "gemini_stream");
    });
    server.Post(R"(/v1/models/(.*?):streamGenerateContent)", [pipeline](const h::Request &req, h::Response &res) {
        pipeline(req, res, "gemini_stream");
    });

    server.Get("/v1beta/models", [this](const h::Request &, h::Response &res) {
        const AppConfig cfg = impl_->snapshotConfig();
        json models = json::array();
        for (const auto &name : cfg.logicalModels()) {
            json item = json::object();
            item["name"] = "models/" + name;
            item["version"] = "001";
            item["displayName"] = name;
            item["description"] = "Gale model " + name;
            item["supportedGenerationMethods"] = json::array({"generateContent", "streamGenerateContent", "countTokens"});
            models.push_back(std::move(item));
        }
        res.status = 200;
        res.set_content(dumpJson(json{{"models", std::move(models)}}), "application/json");
    });

    const auto modelsListHandler = [this](const h::Request &, h::Response &res) {
        const AppConfig cfg = impl_->snapshotConfig();
        json data = json::array();
        for (const auto &name : cfg.logicalModels()) {
            json item = json::object();
            item["id"] = name;
            item["object"] = "model";
            item["owned_by"] = "gale";
            if (const RouteConfig *route = cfg.route(name); route != nullptr) {
                json hops = json::array();
                for (const auto &target : route->targets) {
                    std::string label = !target.group.empty() ? ("@" + target.group)
                                      : !target.route.empty() ? ("route:" + target.route)
                                                              : target.provider;
                    if (!target.model.empty()) {
                        label += ":" + target.model;
                    }
                    hops.push_back(std::move(label));
                }
                json meta = {{"kind", "route"},
                             {"targets", std::move(hops)},
                             {"enabled", route->enabled}};
                if (!route->policy.empty()) {
                    meta["policy"] = route->policy;
                }
                item["gale"] = std::move(meta);
            }
            data.push_back(std::move(item));
        }
        res.status = 200;
        res.set_content(dumpJson(json{{"object", "list"}, {"data", std::move(data)}}),
                        "application/json");
    };
    server.Get("/v1/models", modelsListHandler);
    server.Get("/models", modelsListHandler);

    const auto modelDetailHandler = [this](const h::Request &req, h::Response &res) {
        const AppConfig cfg = impl_->snapshotConfig();
        const std::string name = req.matches[1];
        const auto known = cfg.logicalModels();
        if (std::ranges::find(known, name) == known.end() && cfg.matchRoute(name) == nullptr) {
            sendError(res, 404, std::format("unknown model `{}`", name), "invalid_request_error",
                      "model_not_found");
            return;
        }
        res.status = 200;
        res.set_content(
            dumpJson(json{{"id", name}, {"object", "model"}, {"owned_by", "gale"}}),
            "application/json");
    };
    server.Get(R"(/v1/models/(.+))", modelDetailHandler);
    server.Get(R"(/models/(.+))", modelDetailHandler);

    server.Get("/health", [](const h::Request &, h::Response &res) {
        res.status = 200;
        res.set_content(R"({"status":"ok"})", "application/json");
    });
    server.Get("/health/live", [](const h::Request &, h::Response &res) {
        // Deliberately the same answer as /health: liveness asks whether the
        // process is alive, and a process that can answer this is.
        res.status = 200;
        res.set_content(R"({"status":"ok"})", "application/json");
    });
    server.Get("/health/ready", [this](const h::Request &, h::Response &res) {
        // Readiness asks the different question: can this instance actually
        // serve a request? A listener with no enabled relay can accept a
        // connection and still cannot answer anything, and telling a load
        // balancer it is ready would be telling it to send work here to fail.
        const AppConfig cfg = impl_->snapshotConfig();
        const bool running = impl_->running.load();
        const bool has_relay = std::ranges::any_of(cfg.providers, [](const ProviderConfig &p) {
            return p.enabled;
        });
        const bool ready = running && has_relay;
        json body = json::object();
        body["status"] = ready ? "ready" : "not_ready";
        body["running"] = running;
        body["enabled_relays"] = has_relay;
        if (!ready) {
            body["reason"] = running ? "no enabled relay can serve a request"
                                     : "the listener is not accepting requests";
        }
        res.status = ready ? 200 : 503;
        res.set_content(dumpJson(body), "application/json");
    });

    // ── management surface ──────────────────────────────────────────────────

    const std::string admin{kAdminPrefix};

    server.Get(admin + "/plugins", [this](const h::Request &, h::Response &res) {
        res.set_content(dumpJson(impl_->js_plugins.describe(&impl_->plugin_logins)), "application/json");
    });
    const auto allowPluginWrite = [this](const h::Request &req, h::Response &res, std::string_view operation = "install") {
        const bool login = operation == "login";
        const bool removal = operation == "remove";
        const bool update = operation == "update";
        const auto config = impl_->snapshotConfig();
        const auto localHost = [](std::string_view host) {
            return host == "127.0.0.1" || host == "localhost" || host == "[::1]" ||
                   startsWith(host, "127.0.0.1:") || startsWith(host, "localhost:") || startsWith(host, "[::1]:");
        };
        if (!Impl::authorized(config, req) ||
            (config.server.api_key.empty() && boundAddress() != "127.0.0.1" &&
             boundAddress() != "::1" && boundAddress() != "localhost") ||
            (config.server.api_key.empty() && !localHost(req.get_header_value("Host")))) {
            sendError(res, 403, login ? "Plugin login requires a loopback listener or an API key" :
                      removal ? "Plugin removal requires a loopback listener or an API key" :
                      update ? "Plugin updates require a loopback listener or an API key" :
                      "Plugin installation requires a loopback listener or an API key",
                      "authentication_error", login ? "plugin_login_forbidden" : removal ? "plugin_remove_forbidden" :
                      update ? "plugin_update_forbidden" : "plugin_install_forbidden");
            return false;
        }
        // An update request may carry no body at all (`check-updates` defaults
        // to apply_auto), so only a body has to declare itself as JSON.
        if (update && req.body.empty()) return true;
        const auto content_type = req.get_header_value("Content-Type");
        if (!ciEqual(trim(std::string_view{content_type}.substr(0, content_type.find(';'))), "application/json")) {
            sendError(res, 415, login ? "Expected a JSON login request" : removal ? "Expected a JSON plugin removal request" :
                      update ? "Expected a JSON plugin update request" : "Expected a JSON plugin upload", "invalid_request",
                      login ? "plugin_login_failed" : removal ? "plugin_remove_failed" :
                      update ? "plugin_update_failed" : "plugin_install_failed");
            return false;
        }
        return true;
    };
    const auto installedPluginReply = [this](h::Response &res, const std::expected<std::string, std::string> &installed) {
        if (!installed) {
            const auto &error = installed.error();
            const int status = error == "Plugin is already installed" ? 409 :
                               error == "Unknown marketplace plugin" ? 404 :
                               error == "Cannot download marketplace plugin" || error == "Marketplace plugin integrity check failed" ? 502 : 422;
            sendError(res, status, error, "invalid_request", "plugin_install_failed");
            return;
        }
        res.status = 201;
        auto result = impl_->js_plugins.describe(&impl_->plugin_logins);
        result["installed"] = *installed;
        res.set_content(dumpJson(result), "application/json");
    };
    server.Get(admin + "/plugins/market", [this](const h::Request &req, h::Response &res) {
        const bool refresh = req.has_param("refresh") && req.get_param_value("refresh") == "1";
        res.set_content(dumpJson(detail::pluginMarketCatalog(
                            impl_->snapshotConfig().server.china_mirror, refresh)),
                        "application/json");
    });
    server.Post(admin + "/plugins/market/install", [this, allowPluginWrite, installedPluginReply](const h::Request &req, h::Response &res) {
        if (!allowPluginWrite(req, res)) return;
        const auto body = req.body.size() <= 1024 ? json::parse(req.body, nullptr, false) : json{};
        if (!body.is_object() || body.size() != 1 || !body.contains("id") || !body["id"].is_string()) {
            sendError(res, 400, "Expected a marketplace plugin ID", "invalid_request", "plugin_install_failed");
            return;
        }
        installedPluginReply(res, impl_->js_plugins.installFromMarket(
                                    body["id"].get_ref<const std::string &>(),
                                    impl_->snapshotConfig().server.china_mirror));
    });
    server.Post(admin + "/plugins/install", [this, allowPluginWrite, installedPluginReply](const h::Request &req, h::Response &res) {
        if (!allowPluginWrite(req, res)) return;
        if (req.body.size() > detail::kMaxPluginUpload) {
            sendError(res, 413, "Invalid plugin package files or size", "invalid_request", "plugin_install_failed");
            return;
        }
        const auto body = json::parse(req.body, nullptr, false);
        if (!body.is_object()) {
            sendError(res, 400, "Invalid plugin package files or size", "invalid_request", "plugin_install_failed");
            return;
        }
        installedPluginReply(res, impl_->js_plugins.install(body));
    });
    server.Post(admin + "/plugins/remove", [this, allowPluginWrite](const h::Request &req, h::Response &res) {
        std::scoped_lock write{impl_->config_write_mutex};
        if (!allowPluginWrite(req, res, "remove")) return;
        const auto body = req.body.size() <= 1024 ? json::parse(req.body, nullptr, false) : json{};
        if (!body.is_object() || body.size() != 1 || !body.contains("id") || !body["id"].is_string()) {
            sendError(res, 400, "Expected a JSON plugin removal request", "invalid_request", "plugin_remove_failed");
            return;
        }
        const auto &id = body["id"].get_ref<const std::string &>();
        const auto protocol = "plugin:js-" + id;
        if (std::ranges::any_of(impl_->snapshotConfig().providers, [&](const auto &p) {
                return p.enabled && p.protocol == protocol;
            })) {
            sendError(res, 409, "Disable the relays that use this plugin first", "invalid_request", "plugin_in_use");
            return;
        }
        const auto removed = impl_->js_plugins.remove(id);
        if (!removed) {
            sendError(res, removed.error() == "Unknown plugin" ? 404 : 500, removed.error(),
                      "invalid_request", "plugin_remove_failed");
            return;
        }
        if (id == detail::kCodexPlugin) impl_->plugin_logins.clearCodex();
        impl_->plugin_logins.retain(impl_->js_plugins.activeOAuth());
        auto reply = impl_->js_plugins.describe(&impl_->plugin_logins);
        reply["cleanup_pending"] = !*removed;
        res.set_content(dumpJson(reply), "application/json");
    });
    for (const std::string_view action : {"start", "complete", "cancel"}) {
        server.Post(admin + "/plugins/login/" + std::string{action},
                    [this, allowPluginWrite, action](const h::Request &req, h::Response &res) {
            std::scoped_lock write{impl_->config_write_mutex};
            if (!allowPluginWrite(req, res, "login")) return;
            const auto body = req.body.size() <= 16 * 1024 ? json::parse(req.body, nullptr, false) : json{};
            const char *key = action == "start" ? "provider" : "id";
            if (!body.is_object() || body.size() != (action == "complete" ? 2u : 1u) ||
                !body.contains(key) || !body[key].is_string() ||
                (action == "complete" && (!body.contains("callback") || !body["callback"].is_string()))) {
                sendError(res, 400, "Expected a JSON login request", "invalid_request", "plugin_login_failed");
                return;
            }
            const auto &value = body[key].get_ref<const std::string &>();
            const auto result = [&]() -> std::expected<json, std::string> {
                if (action == "cancel") return impl_->plugin_logins.cancel(value);
                if (action == "complete") return impl_->plugin_logins.complete(value, body["callback"].get_ref<const std::string &>());
                if (value == "codex") {
                    if (!impl_->js_plugins.supportsCodexLogin()) return std::unexpected("Enable the Codex subscription plugin first");
                    return impl_->plugin_logins.start(value);
                }
                const auto plugin = impl_->js_plugins.provider(std::string{detail::kJsProtocolPrefix} + value);
                if (!plugin || !plugin->oauth) return std::unexpected("Unknown login provider");
                return impl_->plugin_logins.start(plugin->id, *plugin->oauth);
            }();
            if (!result) {
                const auto &error = result.error();
                const int status = error == "Unknown login provider" || error == detail::kInvalidPluginCallback ? 400 :
                    error == "Unknown plugin login session" ? 404 :
                    error == "A plugin login is already in progress" || error == "Plugin login is busy" ||
                    error == "Enable the Codex subscription plugin first" ? 409 : 502;
                sendError(res, status, error, "invalid_request", "plugin_login_failed");
                return;
            }
            res.set_content(dumpJson(*result), "application/json");
        });
    }
    server.Post(admin + "/plugins/action", [this, allowPluginWrite](const h::Request &req, h::Response &res) {
        if (!allowPluginWrite(req, res, "login")) return;
        const auto body = req.body.size() <= 1024 ? json::parse(req.body, nullptr, false) : json{};
        if (!body.is_object() || body.size() != 2 || !body.contains("id") || !body["id"].is_string() ||
            !body.contains("action") || !body["action"].is_string()) {
            sendError(res, 400, "Invalid plugin action request");
            return;
        }
        const auto plugin = impl_->js_plugins.provider(std::string{detail::kJsProtocolPrefix} + body["id"].get<std::string>());
        if (!plugin || !plugin->oauth || !plugin->ui.contains("actions")) {
            sendError(res, 404, "Unknown plugin action");
            return;
        }
        const auto &actions = plugin->ui["actions"];
        const auto action = std::ranges::find_if(actions, [&](const auto &entry) { return entry["key"] == body["action"]; });
        if (action == actions.end()) {
            sendError(res, 404, "Unknown plugin action");
            return;
        }
        ProviderConfig provider{.base_url = plugin->oauth->base_url, .timeout_sec = 10, .connect_timeout_sec = 4};
        const auto transport = impl_->plugin_logins.transport(provider, plugin->id, *plugin->oauth);
        if (!transport) { sendError(res, 409, transport.error()); return; }
        const auto result = detail::requestPluginAction(*transport, (*action)["path"].get_ref<const std::string &>(),
            (*action)["method"] == "POST", action->value("results", json::array()));
        if (!result) { sendError(res, 502, result.error()); return; }
        res.set_content(dumpJson(json{{"values", *result}}), "application/json");
    });
    server.Post(admin + "/plugins", [this](const h::Request &req, h::Response &res) {
        std::scoped_lock write{impl_->config_write_mutex};
        auto body = req.body.size() <= 512 * 1024 ? json::parse(req.body, nullptr, false) : json{};
        if (!body.is_object() || !body.contains("id") || !body["id"].is_string()) {
            sendError(res, 400, "Expected a plugin id and settings", "invalid_request", "invalid_plugin_settings");
            return;
        }
        const auto id = body["id"].get<std::string>();
        if (body.contains("enabled") && body["enabled"] == false &&
            std::ranges::any_of(impl_->snapshotConfig().providers, [&](const auto &p) {
                return p.enabled && p.protocol == "plugin:js-" + id;
            })) {
            sendError(res, 409, "Disable the relays that use this plugin first", "invalid_request", "plugin_in_use");
            return;
        }
        if (auto edited = impl_->js_plugins.edit(id, body); !edited) {
            sendError(res, 422, edited.error(), "invalid_request", "invalid_plugin_settings");
            return;
        }
        if (id == detail::kCodexPlugin && !impl_->js_plugins.supportsCodexLogin()) impl_->plugin_logins.clearCodex();
        impl_->plugin_logins.retain(impl_->js_plugins.activeOAuth());
        res.set_content(dumpJson(impl_->js_plugins.describe(&impl_->plugin_logins)), "application/json");
    });
    server.Post(admin + "/plugins/reload", [this](const h::Request &, h::Response &res) {
        std::scoped_lock write{impl_->config_write_mutex};
        impl_->js_plugins.reload(impl_->jsDirectory());
        if (!impl_->js_plugins.supportsCodexLogin()) impl_->plugin_logins.clearCodex();
        impl_->plugin_logins.retain(impl_->js_plugins.activeOAuth());
        res.set_content(dumpJson(impl_->js_plugins.describe(&impl_->plugin_logins)), "application/json");
    });
    server.Post(admin + "/plugins/check-updates", [this, allowPluginWrite](const h::Request &req, h::Response &res) {
        std::scoped_lock write{impl_->config_write_mutex};
        if (!allowPluginWrite(req, res, "update")) return;
        const auto body = req.body.size() <= 1024 ? json::parse(req.body, nullptr, false) : json{};
        const bool apply_auto = body.is_object() && body.value("apply_auto", true);
        auto report = impl_->js_plugins.checkPluginUpdates(
            impl_->snapshotConfig().server.china_mirror, apply_auto);
        if (!impl_->js_plugins.supportsCodexLogin()) impl_->plugin_logins.clearCodex();
        impl_->plugin_logins.retain(impl_->js_plugins.activeOAuth());
        report["plugins"] = impl_->js_plugins.describe(&impl_->plugin_logins)["plugins"];
        res.set_content(dumpJson(report), "application/json");
    });
    server.Post(admin + "/plugins/update", [this, allowPluginWrite](const h::Request &req, h::Response &res) {
        std::scoped_lock write{impl_->config_write_mutex};
        if (!allowPluginWrite(req, res, "update")) return;
        const auto body = req.body.size() <= 1024 ? json::parse(req.body, nullptr, false) : json{};
        if (!body.is_object() || body.size() != 1 || !body.contains("id") || !body["id"].is_string()) {
            sendError(res, 400, "Expected a plugin id", "invalid_request", "plugin_update_failed");
            return;
        }
        const auto updated = impl_->js_plugins.updatePlugin(
            body["id"].get_ref<const std::string &>(), impl_->snapshotConfig().server.china_mirror);
        if (!updated) {
            const auto &error = updated.error();
            const int status = error == "Unknown plugin" ? 404 :
                               error == "Cannot download marketplace plugin" ||
                               error == "Marketplace plugin integrity check failed" ||
                               error == "No downloadable update for this plugin" ? 502 : 422;
            sendError(res, status, error, "invalid_request", "plugin_update_failed");
            return;
        }
        if (!impl_->js_plugins.supportsCodexLogin()) impl_->plugin_logins.clearCodex();
        impl_->plugin_logins.retain(impl_->js_plugins.activeOAuth());
        res.set_content(dumpJson(impl_->js_plugins.describe(&impl_->plugin_logins)), "application/json");
    });

    // The console's config view. A secret written literally into the file never
    // leaves the machine: it is blanked and labelled, while a `${VAR}` reference
    // passes through untouched — it names a variable, not a key.
    server.Get(admin + "/config", [this](const h::Request &, h::Response &res) {
        const AppConfig cfg = impl_->snapshotConfig();
        json doc = json::parse(toJsonString(cfg), nullptr, false);
        if (doc.is_discarded() || !doc.is_object()) {
            doc = json::object();
        }
        if (doc.contains("server")) hideConfigSecret(doc["server"], "api_key");
        if (auto providers = doc.find("providers");
            providers != doc.end() && providers->is_array()) {
            for (auto &entry : *providers) {
                if (!entry.is_object()) {
                    continue;
                }
                for (const auto &[field, member] : kProviderSecrets) {
                    (void)member;
                    hideConfigSecret(entry, field);
                }
                if (auto headers = entry.find("headers"); headers != entry.end()) {
                    json sources = json::object();
                    for (auto it = headers->begin(); it != headers->end(); ++it) {
                        const std::string raw = it.value().get<std::string>();
                        if (raw.empty() || !isSensitiveHeader(it.key(), raw)) continue;
                        if (isSafeSecretReference(raw)) {
                            sources[it.key()] = "env";
                        } else {
                            it.value() = "";
                            sources[it.key()] = "literal";
                        }
                    }
                    if (!sources.empty()) entry["headers_source"] = std::move(sources);
                }
            }
        }
        const std::string path = impl_->configPath();
        std::error_code ec;
        json root = json::object();
        root["path"] = path;
        root["exists"] = !path.empty() && std::filesystem::is_regular_file(pathFromUtf8(path), ec);
        root["config"] = std::move(doc);
        root["validation"] = validationJson(impl_->validateActiveConfig(cfg));
        std::vector<std::string> protocols;
        std::vector<std::string> strategies;
        auto presets = json::array();
        auto panels = json::array();
        for (const auto &p : impl_->js_plugins.snapshot()) {
            if (!p->error.empty()) continue;
            if (p->provider) {
                protocols.push_back("plugin:js-" + p->id);
                for (const auto &preset : p->presets) presets.push_back(preset);
            }
            for (const auto &name : p->strategies()) strategies.push_back(p->id + "/" + name);
            if (p->enabled && p->ui.contains("panels")) {
                for (const auto &slot : p->ui["panels"]) panels.push_back({{"id", p->id}, {"slot", slot}, {"title", p->ui["title"]}});
            }
        }
        root["plugin_protocols"] = std::move(protocols);
        root["plugin_strategies"] = std::move(strategies);
        root["plugin_providers"] = std::move(presets);
        root["plugin_panels"] = std::move(panels);
        res.status = 200;
        res.set_content(dumpJson(root, 2), "application/json");
    });

    // Writes the whole config back. Editing the file's shape field by field
    // would mean a dozen endpoints and a dozen chances to leave the file
    // inconsistent; one atomic write validated as a whole cannot do that.
    //
    // Secrets round-trip without ever reaching the client: a provider whose
    // `api_key` arrives empty keeps the value already stored under that id
    // (which is what makes it safe for the console to PUT back what it got from
    // the redacting GET), and `api_key_clear: true` is the explicit way to
    // actually empty it.
    server.Put(admin + "/config", [this](const h::Request &req, h::Response &res) {
        std::scoped_lock write{impl_->config_write_mutex};
        const json body = json::parse(req.body, nullptr, false);
        if (body.is_discarded() || !body.is_object()) {
            sendError(res, 400, "expected a config object", "invalid_request", "bad_config_body");
            return;
        }
        const auto nested = body.find("config");
        const json doc = (nested != body.end() && nested->is_object()) ? *nested : body;

        const AppConfig current = impl_->snapshotConfig();
        auto parsed = appConfigFromJson(dumpJson(doc));
        if (!parsed) {
            sendError(res, 422, parsed.error(), "invalid_config", "config_invalid");
            return;
        }

        // Metadata is API-only; the on-disk codec deliberately never stores it.
        for (std::size_t i = 0; i < parsed->providers.size(); ++i) {
            auto &provider = parsed->providers[i];
            const auto &entry = doc.at("providers").at(i);
            inheritStoredProviderSecrets(provider, entry, current.provider(provider.id));
        }

        const bool clear_server = doc.contains("server") && doc.at("server").value("api_key_clear", false);
        if (clear_server) parsed->server.api_key.clear();
        else if (parsed->server.api_key.empty()) parsed->server.api_key = current.server.api_key;

        const ValidationReport report = impl_->validateActiveConfig(*parsed);
        if (!report.ok()) {
            // Nothing is written and nothing takes effect: a half-applied bad
            // config would be the worst of both.
            json refused = validationJson(report);
            refused["ok"] = false;
            res.status = 422;
            res.set_content(dumpJson(refused, 2), "application/json");
            return;
        }

        const std::string path = impl_->configPath();
        bool saved = false;
        if (!path.empty()) {
            ConfigStore store;
            store.config() = *parsed;
            if (auto written = store.saveAs(pathFromUtf8(path)); !written) {
                sendError(res, 500, written.error(), "write_failed", "config_write_failed");
                return;
            }
            saved = true;
        }
        impl_->applyConfig(*parsed);

        json root = validationJson(report);
        root["ok"] = true;
        root["saved"] = saved;
        root["path"] = path;
        res.status = 200;
        res.set_content(dumpJson(root, 2), "application/json");
        impl_->recordSystem(saved ? "config written from the console"
                                  : "config updated in memory (no config path)",
                            report.count(ValidationIssue::Level::Warning) > 0 ? "warn" : "info");
    });

    server.Get(admin + "/status", [this](const h::Request &, h::Response &res) {
        res.status = 200;
        res.set_content(toJsonString(snapshot()), "application/json");
    });

    server.Get(admin + "/explain", [this](const h::Request &req, h::Response &res) {
        const std::string model = req.has_param("model") ? req.get_param_value("model") : "";
        if (model.empty()) {
            sendError(res, 400, "a model query parameter is required", "invalid_request",
                      "missing_model");
            return;
        }
        res.status = 200;
        res.set_content(dumpJson(impl_->routeExplanation(model), 2), "application/json");
    });

    // The same numbers the console renders, in the format a scraper reads. On
    // the management surface, so it inherits the same key check as everything
    // else there: a scraper can send a bearer token, and these counters reveal
    // which relays exist and how they behave.
    server.Get(admin + "/metrics", [this](const h::Request &, h::Response &res) {
        res.status = 200;
        res.set_content(metricsText(snapshot()), "text/plain; version=0.0.4; charset=utf-8");
    });

    server.Get(admin + "/logs", [this](const h::Request &req, h::Response &res) {
        std::uint64_t since = 0;
        std::size_t limit = 500;
        if (req.has_param("since")) {
            try {
                since = std::stoull(req.get_param_value("since"));
            } catch (...) {
            }
        }
        if (req.has_param("limit")) {
            try {
                limit = std::min<std::size_t>(2000, std::stoul(req.get_param_value("limit")));
            } catch (...) {
            }
        }
        json entries = json::array();
        for (const auto &entry : logsSince(since, limit)) {
            if (auto parsed = json::parse(toJsonString(entry), nullptr, false);
                !parsed.is_discarded()) {
                entries.push_back(std::move(parsed));
            }
        }
        json root = json::object();
        root["entries"] = std::move(entries);
        // Read the cursor under the same lock that allocates it. The returned
        // entries remain the client's advancement boundary when a page is full.
        {
            std::scoped_lock lock{impl_->telemetry_mutex};
            root["seq"] = impl_->log.next_seq > 0 ? impl_->log.next_seq - 1 : 0;
        }
        res.status = 200;
        res.set_content(dumpJson(root), "application/json");
    });

    server.Post(admin + "/reload", [this](const h::Request &, h::Response &res) {
        std::scoped_lock write{impl_->config_write_mutex};
        const std::string path = impl_->configPath();
        if (path.empty()) {
            sendError(res, 400, "this server was started without a config path");
            return;
        }
        auto loaded = ConfigStore::load(pathFromUtf8(path));
        if (!loaded) {
            sendError(res, 422, loaded.error(), "invalid_config", "config_invalid");
            return;
        }
        const ValidationReport report = impl_->validateActiveConfig(loaded->config());
        if (report.ok()) impl_->applyConfig(loaded->config());

        json root = validationJson(report);
        res.status = report.ok() ? 200 : 422;
        res.set_content(dumpJson(root, 2), "application/json");
        impl_->recordSystem(report.ok() ? "config reloaded from disk"
                                        : "config reload refused; keeping the active config",
                            report.ok() ? "info" : "warn");
    });

    server.Post(admin + "/reset-stats", [this](const h::Request &, h::Response &res) {
        resetStats();
        res.status = 200;
        res.set_content(R"({"ok":true})", "application/json");
    });

    server.Post(admin + "/cache/clear", [this](const h::Request &, h::Response &res) {
        json root = json::object();
        root["ok"] = true;
        root["cleared"] = impl_->response_cache.clear();
        res.status = 200;
        res.set_content(dumpJson(root), "application/json");
    });

    server.Post(admin + "/shutdown", [this](const h::Request &, h::Response &res) {
        res.status = 200;
        res.set_content(R"({"ok":true,"message":"shutting down"})", "application/json");
        // Off the request thread: stop() joins the accept loop, and doing that
        // from inside a handler is the loop waiting on itself. The owner keeps
        // this thread joinable, so a ProxyServer cannot be destroyed while the
        // delayed callback still holds its pointer.
        impl_->scheduleShutdown(this);
    });

    // Probes a relay two ways: by id, for a configured entry the console's
    // "Test" button points at, or from an inline object, so the same button
    // works on a form entry that has not been written to disk yet.
    server.Post(admin + "/probe", [this](const h::Request &req, h::Response &res) {
        const json body = json::parse(req.body, nullptr, false);
        if (body.is_discarded() || !body.is_object()) {
            sendError(res, 400, R"(expected a provider object, or {"provider": "<id>"})");
            return;
        }
        ProviderConfig provider;
        // Probe a configured relay by id: the secret is resolved here, on the
        // machine that holds it, and never travels over the wire.
        if (const auto by_id = body.find("provider");
            by_id != body.end() && by_id->is_string()) {
            const std::string id = by_id->get<std::string>();
            const AppConfig cfg = impl_->snapshotConfig();
            const ProviderConfig *stored = cfg.provider(id);
            if (stored == nullptr) {
                sendError(res, 404, std::format("no provider `{}` in the running config", id),
                          "not_found", "no_such_provider");
                return;
            }
            provider = *stored;
            provider.timeout_sec = std::clamp(provider.timeout_sec, 3, 30);
            res.status = 200;
            res.set_content(toJsonString(impl_->probeActiveProvider(provider)),
                            "application/json");
            return;
        }
        // Accept both the documented flat provider object and a `{"provider": {...}}`
        // envelope so older console requests keep working too.
        const auto wrapped = body.find("provider");
        if (wrapped != body.end() && !wrapped->is_object()) {
            sendError(res, 422, R"(expected a provider object, or {"provider": "<id>"})");
            return;
        }
        json entry = wrapped != body.end() ? *wrapped : body;
        const bool had_explicit_id = entry.contains("id") && entry["id"].is_string() &&
                                     !entry["id"].get<std::string>().empty();
        if (!had_explicit_id) entry["id"] = "inline-probe";
        auto parsed = appConfigFromJson(dumpJson(json{{"providers", json::array({entry})}}));
        if (!parsed || parsed->providers.empty()) {
            sendError(res, 422, parsed ? "expected a provider object" : parsed.error());
            return;
        }
        if (had_explicit_id) {
            const AppConfig current = impl_->snapshotConfig();
            inheritStoredProviderSecrets(parsed->providers.front(), entry,
                                         current.provider(parsed->providers.front().id));
        }
        const auto report = impl_->validateActiveConfig(*parsed);
        if (!report.ok()) {
            res.status = 422;
            res.set_content(dumpJson(validationJson(report)), "application/json");
            return;
        }
        provider = std::move(parsed->providers.front());
        provider.timeout_sec = std::clamp(provider.timeout_sec, 3, 30);
        provider.connect_timeout_sec = std::clamp(provider.connect_timeout_sec, 1, 20);
        const ProviderProbe probe = impl_->probeActiveProvider(provider);
        res.status = 200;
        res.set_content(toJsonString(probe), "application/json");
    });

    // ── bind ────────────────────────────────────────────────────────────────

    const std::string host = config.server.host;
    int bound = 0;
    if (config.server.port == 0) {
        bound = server.bind_to_any_port(host);
        if (bound <= 0) {
            return std::unexpected(std::format("cannot bind {}:0 — no free port", host));
        }
    } else {
        if (!server.bind_to_port(host, config.server.port)) {
            return std::unexpected(std::format(
                "cannot bind {}:{} — {} (is another gale already listening?)", host,
                config.server.port, std::strerror(errno)));
        }
        bound = config.server.port;
    }
    impl_->bound_port.store(bound);
    {
        std::scoped_lock lock{impl_->config_mutex};
        impl_->bound_server.port = bound;
    }
    // The telemetry file belongs to the instance, and the port is what names it.
    // Computed here rather than before the bind for two reasons: a config asking
    // for port 0 has no name until the kernel picks one, and the accept loop has
    // not started yet, so nothing can be counted before the previous run's
    // numbers are back in place.
    //
    // Read once per process: a later start() (the console's Stop then Start)
    // already holds this process's telemetry in memory, and re-reading the file
    // would drag the counters backwards.
    impl_->state_path = defaultTelemetryPath(bound);
    if (!impl_->state_restored) {
        impl_->state_restored = true;
        impl_->loadState();
    }
    // Named by the port actually bound: a config asking for port 0 is otherwise
    // unidentifiable, and the file is what a later start reads to name the
    // process holding the port it wants.
    const std::filesystem::path pid_path = defaultPidPath(bound);
    auto listening = config.server;
    listening.port = bound;
    if (writePidFile(pid_path, listening, impl_->configPath())) {
        impl_->pid_path = pid_path;
    }
    impl_->started_unix = nowUnix();
    impl_->running.store(true);

    impl_->runner = std::thread([this] {
        impl_->server->listen_after_bind();
        impl_->running.store(false);
    });
    impl_->server->wait_until_ready();

    if (!impl_->running.load()) {
        if (impl_->runner.joinable()) {
            impl_->runner.join();
        }
        return std::unexpected(std::string{"the accept loop stopped during startup"});
    }

    impl_->recordSystem("listening on " + snapshot().base_url);
    impl_->startJsUsage();
    impl_->startPluginUpdates();
    // Remember what the config file looks like now, so that a change is a change.
    impl_->rememberConfigStamp();
    // Started last: everything above can still fail and return, and a flusher
    // is only wanted once there is a server whose telemetry it can write.
    impl_->startFlusher();
    return {};
}

void ProxyServer::stop() {
    if (!impl_) {
        return;
    }
    const bool shouldStop = !impl_->stopping.exchange(true);
    if (!shouldStop) {
        impl_->joinShutdownThread();
        return;
    }
    // A ProxyServer that was constructed but never started has no httplib Server
    // to stop. This is not a hypothetical edge: the console builds one at
    // startup and only creates the listener when the user presses Start, so
    // reaching through a null unique_ptr here crashed on every clean exit that
    // had not started a server first. The exchange above is what makes the
    // second stop() call (from the destructor) a no-op.
    if (!impl_->server) {
        impl_->running.store(false);
        // Nothing was ever started, so there is nothing to write; this is also
        // the branch the destructor takes for a console that never pressed
        // Start.
        impl_->joinFlusher();
        impl_->stopPluginUpdates();
        impl_->joinShutdownThread();
        return;
    }

    impl_->server->stop();
    if (impl_->runner.joinable()) {
        impl_->runner.join();
    }
    // Released rather than kept: the socket is closed, the accept loop is
    // joined, and no handler can run again, so holding the object would only
    // pin a decommissioned listener and its address for the process lifetime.
    impl_->server.reset();
    impl_->running.store(false);
    // The listener is gone, so the record of it should be too — a stale file
    // would otherwise be indistinguishable from one whose process is hung.
    if (!impl_->pid_path.empty()) {
        std::error_code ec;
        std::filesystem::remove(impl_->pid_path, ec);
        impl_->pid_path.clear();
    }
    impl_->recordSystem("stopped");
    // Last, so the entry above is part of what gets written, and so no thread is
    // still holding the document when the object goes away.
    impl_->stopFlusher();
    impl_->stopJsUsage();
    impl_->stopPluginUpdates();
    impl_->plugin_logins.clear();
    impl_->joinShutdownThread();
}

void ProxyServer::updateConfig(const AppConfig &config) {
    std::scoped_lock write{impl_->config_write_mutex};
    ValidationReport plugin_report;
    impl_->validatePluginProviders(config, plugin_report);
    if (!plugin_report.ok()) {
        impl_->recordSystem(plugin_report.issues.front().message, "warn");
        return;
    }
    impl_->applyConfig(config);
}

AppConfig ProxyServer::config() const {
    return impl_->snapshotConfig();
}

Snapshot ProxyServer::snapshot() const {
    Snapshot out;
    const AppConfig cfg = impl_->snapshotConfig();

    out.running = impl_->running.load();
    {
        std::scoped_lock lock{impl_->config_mutex};
        out.host = impl_->bound_server.host;
        out.port = impl_->bound_port.load();
        auto bound = impl_->bound_server;
        bound.port = out.port;
        out.base_url = serverBaseUrl(bound);
    }
    out.started_unix = impl_->started_unix;
    out.uptime_sec = out.running ? nowUnix() - impl_->started_unix : 0.0;
    out.version = std::string{kVersion};
    out.breakers_open = impl_->router.openBreakerCount(nowUnix());
    out.active_requests = static_cast<std::uint64_t>(std::max(0, impl_->active_requests.load()));
    out.config_path = impl_->configPath();
    out.config_writable = impl_->configWritable();

    {
        std::scoped_lock lock{impl_->telemetry_mutex};
        out.total_requests = impl_->total_requests;
        out.total_success = impl_->total_success;
        out.total_failure = impl_->total_failure;
        out.bytes_out = impl_->bytes_out;
        out.tokens_prompt = impl_->tokens_prompt;
        out.tokens_completion = impl_->tokens_completion;
        out.cost_usd = impl_->cost_usd;
        out.hourly.assign(impl_->hourly.begin(), impl_->hourly.end());
        out.traffic_bucket_sec = impl_->traffic_bucket_sec;
        out.traffic_bucket_count = static_cast<int>(impl_->traffic_bucket_count);
        out.latency_ms_avg = impl_->latency_ms_avg;
        out.log_seq = impl_->log.next_seq > 0 ? impl_->log.next_seq - 1 : 0;
        for (const auto &entry : impl_->model_stats) {
            out.model_stats.push_back(entry.second);
        }
        for (const auto &provider : cfg.providers) {
            if (auto it = impl_->stats.find(provider.id); it != impl_->stats.end()) {
                out.providers.push_back(it->second);
            } else {
                ProviderStat empty;
                empty.provider = provider.id;
                out.providers.push_back(std::move(empty));
            }
        }
    }
    out.cache_enabled = impl_->response_cache.enabled();
    out.cache_hits = impl_->response_cache.hits();
    out.cache_misses = impl_->response_cache.misses();
    out.cache_entries = impl_->response_cache.size();
    out.health = impl_->router.health(nowUnix());
    return out;
}

std::vector<LogEntry> ProxyServer::logsSince(std::uint64_t seq, std::size_t limit) const {
    std::scoped_lock lock{impl_->telemetry_mutex};
    return impl_->log.since(seq, limit);
}

void ProxyServer::clearLogs() {
    std::scoped_lock lock{impl_->telemetry_mutex};
    impl_->log.entries.clear();
    // Marked so a cleared log is not resurrected from the file by the next
    // start(): the operator asked for it gone.
    impl_->markStateDirty();
}

void ProxyServer::resetStats() {
    {
        std::scoped_lock lock{impl_->telemetry_mutex};
        impl_->stats.clear();
        impl_->model_stats.clear();
        impl_->latency_windows.clear();
        impl_->total_requests = 0;
        impl_->total_success = 0;
        impl_->total_failure = 0;
        impl_->bytes_out = 0;
        impl_->tokens_prompt = 0;
        impl_->tokens_completion = 0;
        impl_->cost_usd = 0.0;
        impl_->hourly.clear();
        impl_->latency_ms_avg = 0.0;
    }
    impl_->router.resetHealth();
    {
        std::scoped_lock lock{impl_->round_robin_mutex};
        impl_->round_robin_state.clear();
    }
    impl_->recordSystem("counters reset");
}

std::string ProxyServer::adminUrl(const std::string &host, int port, std::string_view path) {
    ServerConfig config;
    config.host = host;
    config.port = port;
    return serverBaseUrl(config, path);
}

std::string ProxyServer::adminUrl(const ServerConfig &server, std::string_view path) {
    return serverBaseUrl(server, path);
}

void ProxyServer::accumulateUsage(std::string_view body, ProviderStat &stat) {
    const json root = json::parse(body, nullptr, false);
    if (root.is_discarded()) {
        return;
    }
    const auto add = [](std::uint64_t a, std::uint64_t b) {
        return b > std::numeric_limits<std::uint64_t>::max() - a
            ? std::numeric_limits<std::uint64_t>::max() : a + b;
    };
    const auto pull = [&](const json &node) {
        if (!node.is_object()) {
            return;
        }
        const auto it = node.find("usage");
        if (it != node.end() && it->is_object()) {
            const auto number = [&](const char *key) -> std::uint64_t {
                const auto value = it->find(key);
                if (value == it->end()) return 0;
                if (value->is_number_unsigned()) return value->get<std::uint64_t>();
                if (value->is_number_float()) {
                    const double n = value->get<double>();
                    if (n >= 0 && n < 18446744073709551616.0 && std::floor(n) == n)
                        return static_cast<std::uint64_t>(n);
                }
                return 0;
            };
            // OpenAI spells these prompt/completion; the Messages-shaped relays
            // that also expose /v1/chat/completions spell them input/output.
            stat.tokens_prompt = add(stat.tokens_prompt, add(number("prompt_tokens"), number("input_tokens")));
            stat.tokens_completion = add(stat.tokens_completion, add(number("completion_tokens"), number("output_tokens")));
        }
        const auto it_gemini = node.find("usageMetadata");
        if (it_gemini != node.end() && it_gemini->is_object()) {
            const auto number = [&](const char *key) -> std::uint64_t {
                const auto value = it_gemini->find(key);
                if (value == it_gemini->end() || !value->is_number_unsigned()) return 0;
                return value->get<std::uint64_t>();
            };
            stat.tokens_prompt = add(stat.tokens_prompt, number("promptTokenCount"));
            stat.tokens_completion = add(stat.tokens_completion, number("candidatesTokenCount"));
        }
    };

    if (root.is_object()) {
        pull(root);
    } else if (root.is_array()) {
        for (const auto &item : root) {
            pull(item);
        }
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// Admin client — what `gale status` and `gale log` use.
// ─────────────────────────────────────────────────────────────────────────────

AdminStatus fetchStatus(std::string_view base_url, std::string_view api_key) {
    AdminStatus out;

    std::string root;
    std::string prefix;
    std::string scheme;
    if (!splitBaseUrl(base_url, root, prefix, scheme)) {
        out.error = std::format("invalid address `{}`", base_url);
        return out;
    }
    if (!isLoopbackRoot(root)) {
        const auto proxy = resolveUpstreamProxy();
        if (proxy.scheme == "https" && !proxy.warning.empty()) { out.error = proxy.warning; return out; }
    }

    h::Client client{root};
    if (!client.is_valid()) {
        out.error = std::format("invalid address `{}`", base_url);
        return out;
    }
    applyAdminTransport(client, root);
    client.set_connection_timeout(2, 0);
    client.set_read_timeout(5, 0);

    h::Headers headers;
    headers.emplace("Accept", "application/json");
    if (!api_key.empty()) {
        headers.emplace("Authorization", std::format("Bearer {}", resolveSecret(api_key)));
    }

    auto result =
        client.Get(std::format("{}{}/status", prefix, ProxyServer::kAdminPrefix), headers);
    if (!result) {
        out.error = errorText(result.error());
        return out;
    }
    if (result->status != 200) {
        out.error =
            std::format("HTTP {} from {}{}/status", result->status, base_url, ProxyServer::kAdminPrefix);
        return out;
    }

    const json parsed = json::parse(result->body, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) {
        out.error = "the server replied with something that is not a status object";
        return out;
    }
    out.reachable = true;

    Snapshot &s = out.snapshot;
    s.running = parsed.value("running", false);
    s.host = parsed.value("host", std::string{});
    s.port = parsed.value("port", 0);
    s.base_url = parsed.value("base_url", std::string{});
    s.uptime_sec = parsed.value("uptime_sec", 0.0);
    s.started_unix = parsed.value("started_unix", 0.0);
    s.config_path = parsed.value("config_path", std::string{});
    s.config_writable = parsed.value("config_writable", false);
    s.version = parsed.value("version", std::string{});
    s.total_requests = parsed.value("total_requests", std::uint64_t{0});
    s.total_success = parsed.value("total_success", std::uint64_t{0});
    s.total_failure = parsed.value("total_failure", std::uint64_t{0});
    s.active_requests = parsed.value("active_requests", std::uint64_t{0});
    s.bytes_out = parsed.value("bytes_out", std::uint64_t{0});
    s.tokens_prompt = parsed.value("tokens_prompt", std::uint64_t{0});
    s.tokens_completion = parsed.value("tokens_completion", std::uint64_t{0});
    s.latency_ms_avg = parsed.value("latency_ms_avg", 0.0);
    s.log_seq = parsed.value("log_seq", std::uint64_t{0});
    s.breakers_open = parsed.value("breakers_open", 0);
    s.cost_usd = parsed.value("cost_usd", 0.0);
    s.traffic_bucket_sec = parsed.value("traffic_bucket_sec", 3600);
    s.traffic_bucket_count = parsed.value("traffic_bucket_count", 24);
    s.cache_enabled = parsed.value("cache_enabled", false);
    s.cache_hits = parsed.value("cache_hits", std::uint64_t{0});
    s.cache_misses = parsed.value("cache_misses", std::uint64_t{0});
    s.cache_entries = parsed.value("cache_entries", std::uint64_t{0});
    if (const auto it = parsed.find("model_stats"); it != parsed.end() && it->is_array()) {
        for (const auto &item : *it) if (item.is_object()) s.model_stats.push_back(modelStatFromJson(item));
    }

    if (const auto it = parsed.find("providers"); it != parsed.end() && it->is_array()) {
        for (const auto &item : *it) {
            if (item.is_object()) {
                s.providers.push_back(providerStatFromJson(item));
            }
        }
    }

    if (const auto it = parsed.find("hourly"); it != parsed.end() && it->is_array()) {
        for (const auto &item : *it) {
            if (!item.is_object()) {
                continue;
            }
            s.hourly.push_back(trafficBucketFromJson(item));
        }
    }

    if (const auto it = parsed.find("health"); it != parsed.end() && it->is_array()) {
        for (const auto &item : *it) {
            if (!item.is_object()) {
                continue;
            }
            ProviderHealth health;
            health.provider = item.value("provider", std::string{});
            const std::string state = item.value("state", std::string{"unknown"});
            health.state = state == "healthy"    ? ProviderHealth::State::Healthy
                           : state == "open"     ? ProviderHealth::State::Open
                           : state == "degraded" ? ProviderHealth::State::Degraded
                                                 : ProviderHealth::State::Unknown;
            health.consecutive_failures = item.value("consecutive_failures", 0);
            health.total_failures = item.value("total_failures", std::uint64_t{0});
            health.last_error = item.value("last_error", std::string{});
            health.cooldown_remaining = item.value("cooldown_remaining", 0.0);
            s.health.push_back(std::move(health));
        }
    }
    return out;
}

// ─────────────────────────────────────────────────────────────────────────────
// Admin client, part two: the log reader and the management POSTs.
// ─────────────────────────────────────────────────────────────────────────────

namespace {

// A client aimed at one running gale, with the auth header applied once.
// `prefix` receives the base URL's own path component, so `--config` pointing at
// a reverse-proxied instance still works.
std::optional<h::Client> makeAdminClient(std::string_view base_url, std::string_view api_key,
                                         std::string &prefix, std::string &error) {
    std::string root;
    std::string scheme;
    if (!splitBaseUrl(base_url, root, prefix, scheme)) {
        error = std::format("invalid address `{}`", base_url);
        return std::nullopt;
    }
    if (!isLoopbackRoot(root)) {
        const auto proxy = resolveUpstreamProxy();
        if (proxy.scheme == "https" && !proxy.warning.empty()) { error = proxy.warning; return std::nullopt; }
    }
    h::Client client{root};
    if (!client.is_valid()) {
        error = std::format("invalid address `{}`", base_url);
        return std::nullopt;
    }
    applyAdminTransport(client, root);
    client.set_connection_timeout(2, 0);
    client.set_read_timeout(5, 0);
    if (!api_key.empty()) {
        h::Headers headers;
        headers.emplace("Authorization", std::format("Bearer {}", resolveSecret(api_key)));
        client.set_default_headers(std::move(headers));
    }
    return client;
}

} // namespace

std::expected<std::string, std::string> runningServerBaseUrl(
    const ServerConfig &server, const std::filesystem::path &config_path) {
    const auto destination = [](ServerConfig target) {
        if (target.host == "0.0.0.0") target.host = "127.0.0.1";
        else if (target.host == "::" || target.host == "[::]") target.host = "::1";
        return serverBaseUrl(target);
    };
    if (server.port != 0) return destination(server);
    if (config_path.empty()) return std::unexpected("dynamic port discovery needs a config path");
    const auto normalize = [](const std::filesystem::path &path) {
        std::error_code ec;
        const auto canonical = std::filesystem::weakly_canonical(path, ec);
        return ec ? path.lexically_normal() : canonical;
    };
    const auto wanted = normalize(config_path);
    std::optional<std::string> found;
    std::error_code ec;
    std::filesystem::directory_iterator entries{defaultStateDir(), ec};
    const std::filesystem::directory_iterator end;
    for (; !ec && entries != end; entries.increment(ec)) {
        const auto &entry = *entries;
        std::error_code entryError;
        const auto name = pathToUtf8(entry.path().filename());
        if (!startsWith(name, "gale-") || !endsWith(name, ".pid") ||
            !entry.is_regular_file(entryError) || entryError ||
            entry.file_size(entryError) > 16384 || entryError) continue;
        try {
            std::ifstream input{entry.path(), std::ios::binary};
            const std::string text{std::istreambuf_iterator<char>{input},
                                   std::istreambuf_iterator<char>{}};
            const json record = json::parse(text, nullptr, false);
            if (!record.is_object() || record.value("pid", 0) <= 0) continue;
            if (normalize(pathFromUtf8(record.value("config", std::string{}))) != wanted) continue;
            const int port = record.value("port", 0);
            if (port < 1 || port > 65535) continue;
            auto target = server;
            target.port = port;
            // Older records have no scheme; newer records reflect the active
            // listener, even when the saved TLS config has since been edited.
            const auto recorded = record.value("base_url", std::string{});
            // Never let an unsigned courtesy file downgrade an HTTPS
            // administrator credential to plaintext. Scheme changes require a
            // matching CLI configuration or explicit restart, not auto-downgrade.
            if (startsWith(recorded, "https://")) target.tls_cert_file = "active-https";
            else if (startsWith(recorded, "http://") && !server.tls_cert_file.empty()) continue;
            const std::string url = destination(target);
            const auto live = fetchStatus(url, server.api_key);
            if (!live.reachable || !live.snapshot.running || live.snapshot.port != port ||
                normalize(pathFromUtf8(live.snapshot.config_path)) != wanted) continue;
            if (found && *found != url)
                return std::unexpected("multiple running instances use this config; use a fixed port");
            found = url;
        } catch (const std::exception &) {
            // A corrupt or stale courtesy file must never crash a management client.
        }
    }
    if (!found) return std::unexpected("no running instance found for this config's dynamic port");
    return *found;
}

AdminLogs fetchLogs(std::string_view base_url, std::uint64_t since, std::size_t limit,
                    std::string_view api_key) {
    AdminLogs out;

    std::string prefix;
    std::string error;
    auto client = makeAdminClient(base_url, api_key, prefix, error);
    if (!client) {
        out.error = std::move(error);
        return out;
    }

    auto result = client->Get(std::format("{}{}/logs?since={}&limit={}", prefix,
                                          ProxyServer::kAdminPrefix, since, limit));
    if (!result) {
        out.error = errorText(result.error());
        return out;
    }
    if (result->status != 200) {
        out.error = std::format("HTTP {} from {}{}/logs", result->status, base_url,
                                ProxyServer::kAdminPrefix);
        return out;
    }

    const json parsed = json::parse(result->body, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) {
        out.error = "the server replied with something that is not a log page";
        return out;
    }
    out.reachable = true;
    out.seq = parsed.value("seq", std::uint64_t{0});

    if (const auto it = parsed.find("entries"); it != parsed.end() && it->is_array()) {
        for (const auto &item : *it) {
            if (item.is_object()) {
                out.entries.push_back(logEntryFromJson(item));
            }
        }
    }
    return out;
}

AdminReply adminPost(std::string_view base_url, std::string_view path, std::string_view body,
                     std::string_view api_key) {
    AdminReply out;

    std::string prefix;
    std::string error;
    auto client = makeAdminClient(base_url, api_key, prefix, error);
    if (!client) {
        out.error = std::move(error);
        return out;
    }

    const std::string target = std::format("{}{}{}", prefix, ProxyServer::kAdminPrefix, path);
    auto result = body.empty() ? client->Post(target)
                               : client->Post(target, std::string{body}, "application/json");
    if (!result) {
        out.error = errorText(result.error());
        return out;
    }
    out.reachable = true;
    out.status = result->status;
    out.body = result->body;
    return out;
}

AdminReply adminGet(std::string_view base_url, std::string_view path, std::string_view api_key) {
    AdminReply out;
    std::string prefix;
    std::string error;
    auto client = makeAdminClient(base_url, api_key, prefix, error);
    if (!client) {
        out.error = std::move(error);
        return out;
    }
    const std::string target = std::format("{}{}{}", prefix, ProxyServer::kAdminPrefix, path);
    auto result = client->Get(target);
    if (!result) {
        out.error = errorText(result.error());
        return out;
    }
    out.reachable = true;
    out.status = result->status;
    out.body = result->body;
    return out;
}

} // namespace gale
