# Configuration and Secrets Management

This document provides a comprehensive guide to the `gale` configuration file structure, field descriptions, secure secret expansion mechanism, and rule validation engine.

Numeric integer fields must be JSON integers within the signed 32-bit range. Fractional and out-of-range values are refused with a field path, not truncated or wrapped. Prices must be finite nonnegative numbers.

---

## Table of Contents

- [Configuration File Location](#configuration-file-location)
- [Complete Configuration Example](#complete-configuration-example)
- [Top-level Fields](#top-level-fields)
  - [Server Configuration (`server`)](#server-configuration-server)
  - [Provider Configuration (`providers`)](#provider-configuration-providers)
  - [Route Configuration (`routes`)](#route-configuration-routes)
- [Secure Secret Resolution](#secure-secret-resolution)
  - [Supported Syntax Formats](#supported-syntax-formats)
  - [Secret Preservation and Boundaries](#secret-preservation-and-boundaries)
- [Configuration Validation Engine](#configuration-validation-engine)
- [Hot Reload](#hot-reload)

---

## Configuration File Location

`gale` follows OS platform conventions to resolve and initialize the default configuration directory:

| OS Platform | Default Path | Note |
|---|---|---|
| **Linux** | `~/.config/gale/config.json` | Follows XDG Base Directory specification (`$XDG_CONFIG_HOME` prioritized) |
| **macOS** | `~/.config/gale/config.json` | Same as Linux (`$XDG_CONFIG_HOME` honored) |
| **Windows** | `%APPDATA%\gale\config.json` | e.g. `C:\Users\<User>\AppData\Roaming\gale\config.json` |

If no config exists at the `gale` path yet and the pre-rename `~/.config/literouter/config.json` does (or the platform equivalent), that file is used instead, so an in-place upgrade keeps its relays. Setting `GALE_CONFIG` or `LITEROUTER_CONFIG` skips this fallback entirely.

### Explicit Path Overrides

You can override the default configuration path at any time via:

1. **CLI Flag**:
   ```bash
   gale serve --config /path/to/custom_config.json
   ```
2. **Environment Variable**:
   ```bash
   export GALE_CONFIG="/path/to/custom_config.json"
   ```

---

## Complete Configuration Example

```jsonc
{
  "schema": 3,

  "server": {
    "host": "127.0.0.1",          // Listen address (binding to non-loopback without api_key triggers a security warning)
    "port": 8787,                 // Port to listen on; 0 lets OS assign an ephemeral free port
    "tls_cert_file": "",         // Absolute PEM certificate chain path; both TLS paths empty keep HTTP
    "tls_key_file": "",          // Absolute unencrypted PEM private key path; restart to apply
    "api_key": "",                // Access key for the model and management endpoints; empty disables authentication
    "pass_through_unknown": true, // Automatically pass through models not listed in `routes` to providers declaring them
    "max_attempts": 0,            // Max candidates to try per request; 0 means try all available candidates
    "routing_policy": "priority", // Chain order: priority (default) / fastest (measured) / cheapest (price) / round_robin (balanced)
    "request_deadline_sec": 0,    // Whole-request budget in seconds; 0 disables it
    "session_affinity_sec": 0,    // How long a conversation stays on one relay; 0 disables it
    "circuit_failure_threshold": 3, // Consecutive retriable errors before tripping circuit breaker
    "circuit_cooldown_sec": 30,     // Cooldown duration (seconds) before half-open probe
    "skip_open_circuits": true,   // Deprioritize or skip open circuit providers during route selection
    "log_capacity": 200,          // Capacity of the in-memory ring buffer for request logs
    "log_bodies": false,          // Capture request/response bodies in logs (disabled by default for prompt privacy)
    "log_body_limit": 2048,       // Maximum body bytes recorded when log_bodies is true
    "persist_telemetry": true,    // Persist counters and the request log to the state dir (see "Telemetry Persistence")
    "reload_on_change": false,    // Apply the config file when it changes on disk (off by default)
    "traffic_bucket_sec": 3600,   // Width of one traffic-trend bucket in seconds; 60 watches the last minutes
    "traffic_bucket_count": 24,   // Buckets kept; 3600 x 24 is "the last day, hourly"
    "response_cache_ttl_sec": 0,  // Local response cache TTL in seconds; 0 disables it
    "response_cache_max_entries": 128, // Cache entries kept; the least recently used is evicted
    "otlp_endpoint": "",          // OpenTelemetry OTLP/HTTP metrics endpoint, e.g. http://127.0.0.1:4318; empty disables
    "compact_after_turns": 0,     // Compact when assistant turns exceed this; 0 disables
    "compaction_model": "",       // Model used to write the summary (normal routing); empty means deterministic excerpts
    "compaction_keep_recent": 8,  // Recent messages kept verbatim
    "compaction_timeout_sec": 30, // Summarizer deadline in seconds; extraction fallback on timeout
    "check_updates": true,        // Silently check GitHub Releases for updates when the desktop app starts
    "china_mirror": false,        // Prefer byte-identical jsDelivr mirrors in China for catalogs & channels
    "update_channel": "every",    // Release channel: every | stable | daily
    "update_source": "auto",      // Update metadata source: auto | github
    "update_mirror": ""           // Optional GitHub download mirror prefix (e.g. https://gh-proxy.com/)
  },

  "providers": [
    {
      "id": "openai-official",                 // Unique ID (used in routing rules and telemetry keys)
      "name": "OpenAI Official",               // Human-friendly label
      "protocol": "openai",                    // Upstream protocol: openai / anthropic / gemini / openai_responses
      "price_in_per_million": 2.5,             // Input price (USD per million tokens); 0 or absent means unpriced
      "price_out_per_million": 10.0,           // Output price (USD per million tokens)
      "base_url": "https://api.openai.com/v1", // Upstream base URL (subpaths preserved)
      "api_key": "${OPENAI_API_KEY}",          // Plaintext key or env placeholder
      "enabled": true,                         // Enable or disable this provider
      "priority": 10,                          // Dispatch priority, lower wins (example value; the field default is 100)
      "weight": 1,                             // Relative weight; round_robin splits first attempts proportionally
      "timeout_sec": 120,                      // Request timeout in seconds
      "connect_timeout_sec": 15,               // TCP / TLS handshake timeout in seconds
      "supports_stream": true,                 // Supports Server-Sent Events (SSE) streaming
      "models": ["gpt-4o", "text-embedding-3-small"], // Models advertised by this provider
      "headers": {                             // Extra HTTP headers attached to every upstream request
        "HTTP-Referer": "https://example.com"
      },
      "chat_path": "/chat/completions",        // Custom chat endpoint path (inferred from protocol if omitted)
      "embeddings_path": "/embeddings",        // Custom embeddings endpoint path
      "note": "Primary upstream provider",
      // Only on protocol: openai_responses; makes forwarded requests stateless
      "strip_responses_state": false
    },
    {
      "id": "anthropic-direct",
      "name": "Anthropic Official",
      "protocol": "anthropic",                 // Native Claude Messages protocol
      "base_url": "https://api.anthropic.com",
      "api_key": "${ANTHROPIC_API_KEY}",
      "enabled": true,
      "priority": 20,
      "models": ["claude-3-5-sonnet-20241022", "claude-3-5-haiku-20241022"],
      "chat_path": "/v1/messages"
    },
    {
      "id": "relay-backup",
      "name": "Third-party Relay Backup",
      "protocol": "openai",
      "base_url": "https://api.relay-example.com/v1",
      "api_key": "${RELAY_KEY:-sk-fallback-test}",
      "enabled": true,
      "priority": 50,
      "models": ["gpt-4o", "claude-3-5-sonnet-20241022"]
    }
  ],

  "routes": [
    {
      "model": "gpt-4o",             // Logical model requested by client
      "enabled": true,
      "targets": [                   // Ordered candidate chain: index 0 is primary, followed by fallbacks
        { "provider": "openai-official", "model": "gpt-4o-2024-08-06" }, // Optional upstream physical model mapping
        { "provider": "relay-backup" } // Omitting model preserves client's requested model name
      ]
    },
    {
      "model": "claude-3-5-sonnet",
      "enabled": true,
      "targets": [
        { "provider": "anthropic-direct", "model": "claude-3-5-sonnet-20241022" },
        { "provider": "relay-backup", "model": "claude-3-5-sonnet-20241022" }
      ]
    }
  ]
}
```

---

## Top-level Fields

### Server Configuration (`server`)

| Field | Type | Default | Description |
|---|---|---|---|
| `host` | `string` | `"127.0.0.1"` | IP address to bind to. Set to `"0.0.0.0"` for LAN access, but ensure `api_key` is configured. |
| `port` | `uint16` | `8787` | Port to bind to. Set to `0` to let OS pick an available ephemeral port. |
| `tls_cert_file` | `string` | `""` | Absolute PEM certificate chain path. Set together with `tls_key_file` for HTTPS; keep both empty for HTTP. Startup validates files, certificate dates, and key matching. Listener changes require restart. |
| `tls_key_file` | `string` | `""` | Absolute path to the matching unencrypted PEM private key. Its contents are never written into the config and never returned by the management API. |
| `api_key` | `string` | `""` | Access credential for the model endpoints and the management API, supporting environment references. Authentication is disabled only while it is empty. A non-loopback `host` warns when it is empty, because that would otherwise expose the request log. |
| `pass_through_unknown` | `bool` | `true` | If client requests an unrouted model, pass through to providers advertising that model. |
| `max_attempts` | `size_t` | `0` | Upper limit of candidate providers to try per request. `0` means try all candidates. |
| `routing_policy` | `string` | `"priority"` | How the **candidate chain is ordered before the first attempt**: `priority` (the default — the declared `priority`/`weight` order), `fastest` (relays with a measurement first, by p95, because a relay that is usually fast and occasionally terrible should not be tried first), `cheapest` (priced relays first, by input + output price per million; an unpriced relay sorts last because its cost is unknown rather than zero), `round_robin` (rotate the first relay between requests so equal relays share traffic; a relay's model fallback chain stays together). Ties keep the priority order, and **session affinity still wins over every policy**: which relay has already seen this conversation is the more specific fact. |
| `request_deadline_sec` | `int` | `0` | Whole-request budget in seconds; `0` disables it. Unlike `timeout_sec` (one attempt) and `max_attempts` (how many), this bounds the number a client actually cares about: how long it will wait. Checked between attempts and while waiting for a streamed answer to start; once bytes are committed the answer is not cut short, because truncating it is worse than letting it finish. A value below 5s leaves no room for a second relay, and validation warns about it. |
| `session_affinity_sec` | `int` | `0` | How long a conversation stays pinned to the relay that **answered it** (seconds); `0` disables it. With it on, a follow-up turn is tried first on the relay that last served that conversation, because the provider can then reuse its **prompt cache** — on a long context that is real money and real latency, and priority order cannot know which relay is warm. Recorded only after a useful answer; a relay whose breaker is open is not held; entries expire and the table is bounded. |
| `reload_on_change` | `bool` | `false` | Watch the config file and apply it when it changes (off by default). With it on, editing and saving `config.json` takes effect within a few seconds — it rides the same 3-second tick as the telemetry flush — so no reload click and no restart. A save from the console itself does not produce a spurious "reloaded" line. It is off by default because a config that moves under a running proxy should be something the operator asked for. |
| `circuit_failure_threshold`| `int` | `3` | Consecutive network/retriable failures before tripping a circuit. `0` disables failure-count tripping; explicit `Retry-After` windows are still honored. |
| `circuit_cooldown_sec` | `uint32` | `30` | Cooldown duration in seconds before testing with a probe request. |
| `skip_open_circuits` | `bool` | `true` | Remove open candidates while healthy ones remain; if all are open, allow one recovery attempt at the earliest cooldown expiry. `false` leaves breaker state observable without affecting routing. |
| `log_capacity` | `size_t` | `200` | Maximum capacity of the in-memory circular log buffer. |
| `log_bodies` | `bool` | `false` | Whether to record request and response bodies in the log buffer. **Obvious credentials are still masked** (the known `sk-`/`AIza`/`ghp_` prefixes, `Bearer <token>`, JWTs, private-key blocks, `api_key: <long value>`), because prompts are where people paste them; masking happens before truncation, so a partial key is never left behind. |
| `log_body_limit` | `size_t` | `2048` | Maximum bytes stored per body when `log_bodies` is true. |
| `persist_telemetry` | `bool` | `true` | Whether counters, per-relay stats and the request log are persisted to the state directory and read back at startup. See "Telemetry Persistence" below. |
| `traffic_bucket_sec` | `int` | `3600` | Width of one **traffic-trend bucket**, in seconds; values below 60 are raised to 60. The default `3600 × 24` is the historical "last day, hourly" chart; `60 × 120` is the last two hours at minute resolution, which is what debugging a relay right now wants. Each bucket carries its own `bucket_sec`, so a history restored from an older telemetry file is never relabelled at the new width. |
| `traffic_bucket_count` | `int` | `24` | How many buckets the trend keeps. Lowering it trims what is already held immediately rather than at the next bucket boundary. |
| `response_cache_ttl_sec` | `int` | `0` | TTL of the **local response cache**, in seconds; `0` disables it (the default). When on, an identical **non-streaming** request (same protocol, model and body) is answered from memory until the TTL expires instead of being sent upstream — the most direct way to stop paying twice for the same question. Streaming requests are never cached: replaying a stored body as an event stream would mean inventing chunk boundaries and timing, and a client that measures time-to-first-token would be lied to. |
| `response_cache_max_entries` | `int` | `128` | Entries kept before the **least recently used** one is dropped (expired ones first). Each entry is a whole answer, so this is the memory ceiling. |
| `otlp_endpoint` | `string` | `""` | OpenTelemetry **OTLP/HTTP** metrics endpoint, e.g. `http://127.0.0.1:4318`; empty disables export. When set, OTLP JSON is pushed to `{endpoint}/v1/metrics` every 30 seconds (counters as CUMULATIVE and monotonic), for deployments with nothing scraping Prometheus. An export failure is logged once per failure run rather than on every tick. |
| `compact_after_turns` | `int` | `0` | **Context compaction**: when a request carries more assistant turns than this, fold the older part of the conversation into one summary before sending it upstream, to get around an upstream's per-session turn limit. `0` disables it (default); the client's body is left untouched. |
| `compaction_model` | `string` | `""` | Model that writes the summary, resolved through the **normal route table**, so the summarizer may live on a different relay. Empty means deterministic excerpts (free, instant, but file paths and tool output are lost). When set, one extra model call is made; failure or timeout falls back to excerpts. The name comes from server config, so a client cannot choose where the extra call goes. |
| `compaction_keep_recent` | `int` | `8` | Recent messages kept verbatim. The cut is always a prefix cut, so the newest exchange stays intact; system/developer instructions are never dropped. |
| `compaction_timeout_sec` | `int` | `30` | Deadline for the summarization call, in seconds. On timeout or error the request still proceeds with an excerpt summary. The extra call's tokens and cost are recorded against that relay. |
| `check_updates` | `bool` | `true` | Whether the desktop app checks GitHub Releases once silently at startup (default `true`). When `false`, updates are checked only manually from Settings or via `gale update`. |
| `china_mirror` | `bool` | `false` | **China mirror switch**. When enabled, trusted GitHub raw files (plugin catalogs, channel picks) are requested via `cdn.jsdelivr.net/gh/...` first with automatic fallback to GitHub. Never routes through untrusted proxies automatically. |
| `update_channel` | `string` | `"every"` | Application update channel: `every` (every release), `stable`, or `daily`. `stable` and `daily` resolve their target version from `<channel>.json` on the repository's `channels` branch. |
| `update_source` | `string` | `"auto"` | Update metadata source policy: `auto` (allows China mirror fallback) or `github` (strict GitHub-only endpoints). |
| `update_mirror` | `string` | `""` | Optional GitHub download mirror prefix (e.g. `https://gh-proxy.com/`) prepended only to GitHub release asset URLs. SHA-256, Ed25519 signature, and SLSA build attestation checks remain enforced. |

### HTTPS listener

The default is `http://127.0.0.1:8787`. To serve the listener over HTTPS, set `server.tls_cert_file` to the absolute path of a PEM chain (leaf certificate first, followed by intermediates), and `server.tls_key_file` to its matching unencrypted PEM private key. The certificate SAN must cover the hostname or IP clients connect to. Missing, expired, not-yet-valid, or mismatched credentials prevent startup, even with `serve --force`.

All model, health and management endpoints on the listener then use HTTPS. Host, port, TLS paths, and replacement certificates at the same paths take effect after restarting the listener; saving or hot reload keeps active requests intact. Status always advertises the actual running scheme and address.

Public CA certificates use the system trust store. For a private CA, set `GALE_CA_BUNDLE=/absolute/path/ca-bundle.pem` in the CLI environment; `status`, `logs`, and management commands verify the chain and hostname. This bundle also applies to upstream requests, so include system roots when needed. Browsers and other clients must trust that CA independently. When binding `0.0.0.0` or `::`, remote clients connect using the actual service hostname covered by the certificate; CLI management can use a local config with `server.host` set to that hostname. Certificate issuance and renewal are managed externally.

### Cost Estimation and Per-Model Pricing

gale supports both provider-level default pricing and **per-model pricing overrides** (`model_prices`).

`price_in_per_million` / `price_out_per_million` specify the default per-million-token input and output prices (USD) for a provider. Because different models hosted on the same relay often carry drastically different rates (e.g. `gpt-4o` vs `gpt-4o-mini`, or `claude-3-5-sonnet` vs `claude-3-5-haiku`), you can specify per-model price overrides using the `model_prices` object:

```jsonc
{
  "price_in_per_million": 2.5,   // fallback input price
  "price_out_per_million": 10.0, // fallback output price
  "model_prices": {
    "gpt-4o-mini": {
      "price_in_per_million": 0.15,
      "price_out_per_million": 0.60
    }
  }
}
```

Resolution and fallback order:
1. Matches the upstream physical model name in `model_prices`;
2. If not matched, matches the client-requested logical model name in `model_prices`;
3. If still not matched, falls back to the relay's default `price_in_per_million` / `price_out_per_million`.

Accounting rules:
- Accumulated only when **tokens are reported**: relays omitting `usage` report 0 without guesswork.
- Accumulated only when **prices are configured**: relays without pricing count as 0, making the total a lower bound of known spend.
- Costs are accumulated at **request completion time** using current prices; subsequent price edits do not recalculate history.
- When `routing_policy` is set to `cheapest`, candidate chains are dynamically sorted by the sum of input and output prices for the requested model.
- When `routing_policy` is set to `round_robin`, first attempts are smoothly distributed by each provider's `weight`; equal weights split evenly, while `3:1` weights converge on a three-to-one split. Failover candidates remain behind the selected first relay.

This makes it possible to track fine-grained spend across heterogeneous models and helps answer "which relay is dearer, and what has today cost me".

### Local Response Cache

With `server.response_cache_ttl_sec` on, an **identical** non-streaming request is answered from memory until the TTL expires instead of being sent upstream. A hit carries `X-Gale-Cache: hit` (a store carries `miss`), the log records `cache` in the `provider` column, and the request total still goes up — but **no relay statistic moves and no tokens are charged**, which is the point.

The key is the SHA-256 of ingress protocol + logical model + the normalised request body, joined with length prefixes so that moving a character across a field boundary is a different key.

**Not** cached: streaming requests (a stored body cannot be replayed as an event stream without inventing timing the client would notice), audio and images (the request is multipart and the answer may be binary), and any non-2xx answer (caching one relay 400 for the whole TTL turns a transient problem into a permanent one). Turning the cache off drops what it held, so re-enabling it cannot serve an answer from before it was switched off.

### Relay-side Protection

`providers[].max_concurrent` and `requests_per_minute` answer "how much is gale itself sending to this relay": **a full relay is not a broken relay**, so a candidate at its limit is skipped and the next one is tried (no breaker failure, no breaker opened) and the log says `skipping a full relay`. When the whole chain is full the client gets `429` with a real `Retry-After` — the seconds until the oldest start in the rolling window leaves it.

Every start is recorded even while no limit is set. Recording only when limited would give an operator a free first minute after turning a limit on, which is exactly when the limit was wanted. The window has a fixed ceiling, so the memory cost of counting is a constant per relay rather than a function of traffic.

### Traffic Trend Window

`traffic_bucket_sec × traffic_bucket_count` sets the console chart's window and resolution. The default `3600 × 24` is "the last day, hourly"; `60 × 120` is "the last two hours, per minute" when a relay is being debugged. Buckets are floored in UTC and each records its own `bucket_sec`, so a history restored from the telemetry file after a restart is never mislabelled at a new width.

### OpenTelemetry Export

Setting `server.otlp_endpoint` (for example `http://127.0.0.1:4318`) makes gale push **OTLP/HTTP JSON** to `{endpoint}/v1/metrics` every 30 seconds: counters such as `gale.requests` are reported as CUMULATIVE and monotonic, and the per-relay metrics carry a `relay=` attribute. It is for deployments with nothing scraping Prometheus. A failed export is logged once rather than on every tick.

### Telemetry Persistence

With `persist_telemetry` on (the default), the server writes the following to `telemetry-<port>.json` in the **state directory** (the port being the one the instance actually bound) (see the [Environment Variables Reference](environment.md)) and reads it back on the next start, so `gale status` and the desktop console do not reset to zero across a restart:

- Global counters: `total_requests` / `total_success` / `total_failure` / `bytes_out` / `tokens_*` / average latency;
- Per-relay stats: requests, successes/failures/aborts, absorbed retries, bytes in and out, tokens and latency;
- The newest **500** request-log entries (`log.seq` keeps counting across the restart and never goes backwards).

Writes match the config file: a temp file in the same directory followed by an atomic rename, mode `0600`. Flushing happens on a background timer (at most once every 3 seconds, and only when something changed) and once more on `stop()`. A corrupt or unrecognised file is ignored and logged, never a reason to refuse startup; a disk write that fails logs one error and leaves request handling alone.

> ⚠️ **Privacy**: with `log_bodies` on as well, bodies (that is, prompts) are written to disk too. Validation warns about that combination. Set `persist_telemetry` to `false` to disable telemetry persistence.

### Provider Configuration (`providers`)

The `protocol` field also accepts `plugin:js-<plugin-id>`. Enable the corresponding [JavaScript plugin](plugins.md) before enabling the provider.

`providers` is an array specifying upstream relays. Each object contains:

| Field | Type | Default | Description |
|---|---|---|---|
| `id` | `string` | Required | Unique identifier (alphanumeric, underscores, dashes) used in routes and telemetry. |
| `name` | `string` | `id` | Human-friendly display label. |
| `protocol` | `string` | `"openai"` | Upstream protocol: `openai` (default), `anthropic`, `gemini`, `openai_responses`, `azure`, `vertex`, `bedrock`, `ollama`. Matching **wire shapes** avoid protocol conversion: Azure shares OpenAI's shape and Vertex shares Gemini's. Routing/validation still parses requests. |
| `api_version` | `string` | `""` | `azure`: the `api-version` query value (empty uses `2024-10-21`); `vertex`: the API version segment in the path (empty uses `v1`). |
| `region` | `string` | `""` | `bedrock`: the AWS region (**required** — SigV4 cannot guess one); `vertex`: the location (empty uses `us-central1`). |
| `project` | `string` | `""` | `vertex`: the project id (**required**). |
| `credentials_file` | `string` | `""` | `vertex`: path to a service-account JSON key (**required**). Its private key signs the RS256 assertion exchanged for an access token, and the token is cached until it is nearly expired. |
| `aws_access_key` | `string` | `""` | `bedrock`: SigV4 access key id (**required**). `${VAR}` references work and are resolved only at signing time. |
| `aws_secret_key` | `string` | `""` | `bedrock`: SigV4 secret access key (**required**), `${VAR}` supported the same way. |
| `aws_session_token` | `string` | `""` | `bedrock`: STS session token for temporary credentials; it is signed along with the rest. |
| `strip_responses_state` | `bool` | `false` | Only meaningful on a relay whose `protocol` is `openai_responses`. Removes the Responses API's server-side state before forwarding: every input item's `id`, any `encrypted*` field on an item (the encrypted reasoning chain), the top-level `previous_response_id`, and nested `encrypted_content` parts in tool outputs and older multi-agent messages. Message text, `call_id` and tool arguments are forwarded untouched, while the trailing `agent_message` for the current turn is retained. Enable it for a relay that **balances across several Azure OpenAI resources without session stickiness**: Azure stores items and encrypts reasoning content per resource, so a conversation that lands on a different one is answered with HTTP 400 (`The requested item was created under a different Azure OpenAI resource`). It also keeps Codex multi-agent and function calls from replaying ciphertext issued by a different backend through a third-party Responses relay. The cost is that the model no longer continues a hidden reasoning chain across turns and reasons again each turn. When it fires, the request log records how many fields were stripped. Ported from [codex-strip-proxy](https://github.com/AnnaofArendelle/codex-strip-proxy) by AnnaofArendelle. |
| `max_concurrent` | `int` | `0` | **Relay-side** in-flight limit; `0` is unlimited. It bounds what gale itself sends to this relay, not what any caller may ask for. A relay at its limit is skipped like an open breaker and the next candidate is tried (**without** counting a breaker failure); when the whole chain is full the client gets `429` with a `Retry-After`. |
| `requests_per_minute` | `int` | `0` | **Relay-side** rolling 60-second start limit; `0` is unlimited. Every start is recorded even when no limit is set — otherwise the first minute after an operator turns a limit on would be free, which is exactly when it was wanted. |
| `price_in_per_million` | `double` | `0` | What this relay charges by default for **input** tokens, in USD per million. `0` means not written down, and an unpriced relay contributes **nothing** to the cost estimate rather than being counted at zero. |
| `price_out_per_million` | `double` | `0` | What this relay charges by default for **output** tokens, in USD per million. |
| `model_prices` | `object` | `{}` | Per-model pricing overrides for this relay. Models without an override fall back to default prices. Format: `{"model_name": {"price_in_per_million": number, "price_out_per_million": number}}`. |
| `base_url` | `string` | Required | Root URL of the upstream service (e.g. `https://api.openai.com/v1`). Must be a valid HTTP/HTTPS URL. |
| `api_key` | `string` | `""` | Upstream key, supporting static strings or environment variable placeholders. |
| `enabled` | `bool` | `true` | Enable or disable this provider from request dispatching. |
| `priority` | `int32` | `100` | Dispatch priority; **lower number wins** (e.g. 1 before 10, 10 before 20). |
| `weight` | `uint32` | `1` | Relative traffic weight. Under the default `priority` policy, a higher weight wins ties within the same priority; under `round_robin`, first attempts are distributed proportionally (for example, `3:1` means roughly three of every four requests). |
| `timeout_sec` | `uint32` | `120` | Upstream response timeout in seconds. |
| `connect_timeout_sec` | `uint32` | `15` | TCP / TLS connection establishment timeout in seconds. |
| `supports_stream` | `bool` | `true` | Whether this provider supports Server-Sent Events (SSE) streaming. |
| `models` | `string[]`| `[]` | Advertised model directory, used in pass-through mode and group matching; never an implicit model fallback chain. Author replacements explicitly in route targets. |
| `groups` | `string[]`| `[]` | Logical relay pool tags (many-to-many, e.g. `["openai-pool", "backup"]`) referenced by `routes[].targets[].group` for group selection and failover. |
| `headers` | `object` | `{}` | Key-value pairs of extra HTTP headers attached to every request. |
| `chat_path` | `string` | By protocol (`openai`, `anthropic`, `gemini`, `openai_responses`, `azure`, `vertex`, `bedrock`, `ollama`) | Custom chat endpoint path; automatically inferred from `protocol` if empty (e.g. `anthropic` → `/v1/messages`, `vertex` → `/v1/projects/…/publishers/google/models/{model}:generateContent`, `bedrock` → `/model/{model}/converse`). |
| `embeddings_path`| `string` | `"/embeddings"`| Custom embeddings endpoint path. |
| `note` | `string` | `""` | Free-form note or description. |

### Route Configuration (`routes`)

`routes` explicitly defines how logical client model requests map to upstream provider candidate chains.

Each route contains:
- `model` (`string`, required): The logical model name requested by clients (e.g. `gpt-4o`), supporting `*` wildcard patterns (such as `claude-*`, `*-fast`, `*`) ranked by specificity.
- `enabled` (`bool`, default `true`): Whether this route rule is active.
- `policy` (`string`, default `""`): Per-route routing policy override (`priority` / `round_robin` / `fastest` / `cheapest`; empty inherits `server.routing_policy`).
- `targets` (`Target[]`, required): Ordered list of candidate hops (each target sets exactly one of `provider`, `group`, or `route`; distinct targets keep cross-group/cross-hop failover ordering).
  - `provider` (`string`, optional): Direct provider `id`.
  - `group` (`string`, optional): Relay group tag (from `providers[].groups`; selects enabled members advertising the target model in `models`, or falls back to all enabled members in the group only if none declare `models`).
  - `route` (`string`, optional): Forward to another enabled `route.model` rule (recursively expanded with cycle detection).
  - `model` (`string`, optional): The physical model name sent to upstream (`*` expands to the wildcard capture when the matched route uses `*`). If omitted, the client's logical model name is used.
  - `policy` (`string`, default `""`): Per-target / intra-group routing policy override (`priority` / `round_robin` / `fastest` / `cheapest`; empty inherits `route.policy` or `server.routing_policy`).

---

## Secure Secret Resolution

### Supported Syntax Formats

In any `api_key` field, `gale` supports 5 declaration formats:

```text
1. "${VAR_NAME}"          // Reads from env var; empty string if unset
2. "${VAR:-fallback}"     // Reads from env var; falls back to default if unset or empty
3. "$VAR_NAME"            // Simplified env var reference
4. "sk-abc123456"         // Plaintext static key
5. ""                     // Empty; sends no Authorization header (for local/LAN gateways)
```

### Secret Preservation and Boundaries

Secret references are preserved and dedicated management fields are redacted;
this is not an absolute guarantee for arbitrary text, logs or custom headers:

1. **Resolved at invocation time**: The configuration holds raw placeholder strings in memory. Secrets are resolved into plaintext by `resolveSecret()` **strictly at the moment of issuing the network request**.
2. **Never persist resolved references**: desktop console saves, CLI edits and `config export` preserve `${VAR}` references rather than writing their resolved value. User-entered literal credentials are still saved as literals.
3. **Hardened file permissions**: every save clamps the file to its owner — `0600` on POSIX, and on Windows the DACL is replaced with a single ACE for the current user, since the config can hold a literal key and `%APPDATA%` is not the only place it may live.

Automatic upstream redirects are refused: configure the final Base URL instead
of replaying credentials or prompts to a Location target. Body redaction detects
known patterns only; arbitrary text and unknown custom credential headers need care.

---

## Configuration Validation Engine

Before loading or saving, the validation engine checks the configuration for issues:

- 🔴 **Error** (Prevents server startup):
  - Duplicate or empty provider `id` or group tag;
  - Invalid `base_url` format (must start with `http://` or `https://`);
  - Route target sets none or more than one of `provider`, `group`, or `route`;
  - Route refers to a non-existent `provider` or forwarded `route`, or forms a cycle;
  - Unknown `policy` override on a route or target;
  - Multiple routes defined for the same model;
  - Port out of valid range (`> 65535`).
- 🟡 **Warning** (Server can run, but attention recommended):
  - Referenced environment variable is not defined in the current system;
  - Route target `group` has no member providers, only disabled members, or declares `models` that none match the requested model;
  - Route candidate chain includes a disabled provider;
  - Server listens on non-loopback (`0.0.0.0`) without `server.api_key`;
  - The listener is bound to a non-loopback address without `server.api_key`, so anyone
    who can reach the port can read the request log.
- 🔵 **Info** (Informational notifications):
  - Provider has an empty models list (can only be reached via explicit routes);
  - Server port is `0` (ephemeral port allocation).

Validate configuration at any time using:
```bash
mcpp run -p cli -- config validate
mcpp run -p cli -- doctor
```

---

## Hot Reload

When editing `config.json` externally, reload changes without restarting:

```bash
# Option 1: Admin API endpoint (add Authorization when a key is configured)
curl -X POST http://127.0.0.1:8787/__gale/reload

# Option 2: Click Reload in the console's service controls
# Option 3: Explicitly enable server.reload_on_change
```

Manual and automatic reload reject semantic errors and keep the active config;
the endpoint returns 422 without applying invalid settings. Real first startup
creates a missing template; `serve --check` and `--print-config` remain read-only.
For configured port 0, CLI/tray discover a verified PID record matching the config
path in the state directory and reject ambiguity instead of guessing an instance.
