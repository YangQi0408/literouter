# Protocols and API Reference

Every endpoint also supports HTTPS on the same listener: configure `server.tls_cert_file` and `server.tls_key_file`, restart, and use `https://` in the URLs below. Management clients verify the chain and hostname; private CAs use `LITEROUTER_CA_BUNDLE`. See [configuration](configuration.md#https-listener).

This document covers client endpoints, upstream protocols, conversion and matching-wire passthrough, and management APIs. Routing/validation still parses JSON and streaming uses bounded queues; this is not a zero-overhead promise.

---

## Table of Contents

- [Overview](#overview)
- [Client Inbound Endpoints](#client-inbound-endpoints)
  - [OpenAI Chat Completions](#openai-chat-completions)
  - [Anthropic Claude Messages API](#anthropic-claude-messages-api)
  - [Google Gemini GenerateContent](#google-gemini-generatecontent)
  - [OpenAI Responses API](#openai-responses-api)
  - [Embeddings & Legacy Completions](#embeddings--legacy-completions)
  - [Audio and Images](#audio-and-images)
  - [Model Discovery & Health Check](#model-discovery--health-check)
- [Upstream Provider Protocols](#upstream-provider-protocols)
  - [Supported Protocols](#supported-protocols)
  - [Automatic Path Deduction](#automatic-path-deduction)
- [Cross-Protocol Adapters & Wire Passthrough](#cross-protocol-adapters--wire-passthrough)
  - [Same-Protocol Fast Path](#same-protocol-fast-path)
  - [Cross-Protocol Bidirectional Translation](#cross-protocol-bidirectional-translation)
- [Admin API (`/__literouter`)](#admin-api-__literouter)

---

## Overview

`literouter` acts as a multi-protocol aggregation gateway. Whether your client uses the OpenAI Python SDK, Claude Code / Cline, or Google GenAI SDK, you can point them directly to `http://127.0.0.1:8787`. `literouter` handles authentication, protocol bridging, model mapping, and failover seamlessly.

---

## Client Inbound Endpoints

Model endpoints accept `server.api_key`. Authentication is disabled only while that key is empty:
```http
Authorization: Bearer <your-api-key>
```

### OpenAI Chat Completions

- **Endpoints**:
  - `POST /v1/chat/completions`
  - `POST /chat/completions` (supports lightweight clients that omit `/v1`)
- **Streaming**: Supports standard `text/event-stream` SSE when `"stream": true`.

**Example**:
```bash
curl http://127.0.0.1:8787/v1/chat/completions \
  -H "Content-Type: application/json" \
  -d '{
    "model": "gpt-4o",
    "messages": [
      {"role": "user", "content": "Hello!"}
    ],
    "stream": true
  }'
```

### Anthropic Claude Messages API

- **Endpoints**:
  - `POST /v1/messages`
  - `POST /messages`
- **Notes**: Accepts `x-api-key` or `Authorization: Bearer` headers, and `anthropic-version`.

**Example**:
```bash
curl http://127.0.0.1:8787/v1/messages \
  -H "Content-Type: application/json" \
  -H "anthropic-version: 2023-06-01" \
  -d '{
    "model": "claude-3-5-sonnet",
    "max_tokens": 1024,
    "messages": [
      {"role": "user", "content": "Hello Claude!"}
    ]
  }'
```

### Google Gemini GenerateContent

- **Endpoints**:
  - Non-streaming: `POST /v1beta/models/{model}:generateContent`, `POST /v1/models/{model}:generateContent`
  - Streaming: `POST /v1beta/models/{model}:streamGenerateContent`, `POST /v1/models/{model}:streamGenerateContent`

### OpenAI Responses API

- **Endpoints**:
  - `POST /v1/responses`
  - `POST /responses`

### Embeddings & Legacy Completions

- **Embeddings**: `POST /v1/embeddings`
- **Legacy Completions**: `POST /v1/completions` forwards the original prompt-based body and response/SSE without Chat conversion to OpenAI `/completions` or Azure's deployment `/completions` path. Model aliases still apply. Providers in other wire formats are skipped; an exclusively non-OpenAI chain returns `400 unsupported_completions_protocol` without sending or dropping the prompt. An explicit custom `chat_path` overrides the legacy path too.

### Audio and Images

| Endpoint (`POST`) | Request | Response |
|---|---|---|
| `/v1/audio/transcriptions` | `multipart/form-data` with `file` and `model` | JSON, text/subtitle formats, or upstream SSE with `stream=true` |
| `/v1/audio/translations` | `multipart/form-data` with `file` and `model` | Upstream JSON or text/subtitle format |
| `/v1/audio/speech` | JSON with `model`, `input`, `voice`, and optional `response_format` | Audio bytes or upstream SSE; delivered as they arrive |
| `/v1/images/generations` | JSON with `prompt` and model-specific options | JSON or upstream SSE with `stream=true` |
| `/v1/images/edits` | Multipart images/mask, or upstream-compatible JSON | JSON or upstream SSE with `stream=true` |
| `/v1/images/variations` | Multipart image and options | Upstream JSON |

These endpoints require an **`openai` provider** that implements the requested endpoint. Other provider protocols are excluded before the attempt limit; an otherwise routed model with no compatible provider returns `400` with code `unsupported_media_protocol`. There is no audio/image conversion into Chat, Anthropic, Gemini, or Responses requests. Provider-specific field validation and model support remain with that provider.

`base_url` is the API prefix: `https://api.openai.com/v1` plus `/audio/speech`, for example. `chat_path` and `embeddings_path` do not change media paths. The `model` field uses the existing route/model mapping. Image requests that omit it route the OpenAI default `dall-e-2`; audio requests require a model. Multipart fields, repeated fields (`image[]`, timestamp options), filenames, MIME part headers, and binary contents are preserved in order; the MIME boundary is regenerated and only the model field is renamed. Uploads are buffered for replay, bounded by the gateway's **64 MiB request-body limit**; upstream limits may be lower.

Media requests share authentication, routing policy, failover, circuit breakers, request logs, and usage counters with text requests. Non-streaming responses are buffered before commitment. Speech and explicit streaming requests use the response-header gate: connection failures, `429`, and retryable `5xx` may switch providers before a response is committed. After successful headers are committed, a truncated upstream audio/SSE response terminates the client connection, records a failure, and never switches providers. Binary response bytes and the upstream `Content-Type` are preserved; gateway-generated errors remain OpenAI-style JSON. A retry after an ambiguous transport failure may repeat an upstream operation or charge, so use `max_attempts: 1` when replay is unacceptable.

Usage reflects token counts actually reported in JSON/SSE. Audio duration charges and image-per-item charges are not estimated by the token price fields. Binary uploads and media responses are omitted from body logs; multipart logs retain only model/stream and part metadata (names, filenames, MIME types, byte counts). The desktop console's log filters include audio and image.

```bash
curl http://127.0.0.1:8787/v1/audio/transcriptions \
  -H "Authorization: Bearer $LITEROUTER_KEY" \
  -F model=whisper-1 -F file=@recording.wav

curl http://127.0.0.1:8787/v1/audio/speech \
  -H "Authorization: Bearer $LITEROUTER_KEY" -H "Content-Type: application/json" \
  -d '{"model":"tts-1","input":"Hello","voice":"alloy","response_format":"mp3"}' \
  --output speech.mp3

curl http://127.0.0.1:8787/v1/images/generations \
  -H "Authorization: Bearer $LITEROUTER_KEY" -H "Content-Type: application/json" \
  -d '{"model":"gpt-image-1","prompt":"A watercolor hill","size":"1024x1024"}'
```

### Model Discovery & Health Check

| Method | Endpoint | Description |
|---|---|---|
| `GET` | `/v1/models`, `/models`, `/v1beta/models` | Lists all logical models aggregated by literouter, with routing topology metadata |
| `GET` | `/v1/models/{id}`, `/models/{id}` | Inspect a single model's candidate providers and health status |
| `GET` | `/health`, `/health/live` | Unauthenticated **liveness** probe, returns `{"status":"ok"}`. It answers "is this process alive", so it only looks at the listener. |
| `GET` | `/health/ready` | Unauthenticated **readiness** probe. It answers "should traffic be sent here", so a config with no enabled relay returns `503` with `{"status":"not_ready","reason":"..."}` — an instance that can accept a connection and still cannot answer a single request is not ready for a load balancer. |

---

## Upstream Provider Protocols

Configure `providers[].protocol` to specify how to talk to each upstream service:

### Supported Protocols

1. **`openai` (Default)**:
   - For: OpenAI official, DeepSeek, Moonshot (Kimi), SiliconFlow, Groq, Ollama, vLLM, and standard third-party relays.
   - Default header: `Authorization: Bearer <api_key>`.
2. **`anthropic`**:
   - For: Anthropic official (`api.anthropic.com`) and native Claude Messages API providers.
   - Automatically injects: `x-api-key: <api_key>` and `anthropic-version: 2023-06-01`.
3. **`gemini`**:
   - For: Google AI Studio (`generativelanguage.googleapis.com`).
   - Automatically injects: `x-goog-api-key: <api_key>`.
4. **`openai_responses`**:
   - For: Upstream endpoints implementing the OpenAI Responses protocol.
   - Default header: `Authorization: Bearer <api_key>`; path `/v1/responses`.
   - This protocol is **stateful**: the items a response returns (`msg_…`, `rs_…`, tool calls) and the encrypted reasoning chain `encrypted_content` are stored and encrypted by the server that created them. When the upstream balances across several Azure OpenAI resources without session stickiness, the next turn of a conversation that lands on a different resource is refused with 400 (`The requested item was created under a different Azure OpenAI resource` / `The encrypted content for item rs_… could not be verified`).
   - The remedy is `providers[].strip_responses_state: true`: before forwarding, it removes every input item's `id`, any `encrypted*` field on an item, the top-level `previous_response_id`, and nested `encrypted_content` parts in tool outputs and older multi-agent messages, so each request becomes a stateless shape any resource in the pool accepts. The trailing `agent_message` for the current turn is retained so a delegated sub-agent keeps its task. Message text, `call_id` and tool arguments pass through unchanged, and the rest of the same-protocol fast path still holds (a request that actually had fields removed is re-serialised once, and the request log records how many). The cost is that the model no longer continues a hidden reasoning chain across turns and reasons again each turn. The option is off by default, and a relay whose wire shape is not Responses gets a validation warning for it. Ported from [codex-strip-proxy](https://github.com/AnnaofArendelle/codex-strip-proxy) by AnnaofArendelle.
5. **`azure`** (Azure OpenAI):
   - The body matches OpenAI's shape, avoiding protocol conversion. Paths/auth differ: a deployment name, mandatory api-version query and api-key header.
   - Path: `/openai/deployments/{model}/chat/completions?api-version={api_version}`; an empty `api_version` uses `2024-10-21`.
   - `base_url` is the resource root, e.g. `https://my-resource.openai.azure.com`.
6. **`vertex`** (Vertex AI):
   - The body is **Gemini's** generateContent JSON, so it shares that request/response adaptation.
   - Path: `/{api_version}/projects/{project}/locations/{region}/publishers/google/models/{model}:generateContent` (or `:streamGenerateContent?alt=sse`).
   - Authentication mints an OAuth2 access token: the private key in the file `credentials_file` names signs an RS256 assertion, which is exchanged at `token_uri` for a token sent as `Authorization: Bearer`. The token is cached until it is nearly expired — exchanging one per request would add a round trip to every call.
   - Required: `project` and `credentials_file`; `region` defaults to `us-central1`.
7. **`bedrock`** (AWS Bedrock Converse API):
   - **Its own body**, not OpenAI's: `system` is a separate top-level list rather than a message, content is a list of typed blocks (`text` / `image` / `toolUse` / `toolResult`), and the sampling knobs live under `inferenceConfig`.
   - Path: `/model/{model}/converse` (streaming: `/model/{model}/converse-stream`).
   - Authentication is **SigV4**, covering the method, the path, the signed header set and the SHA-256 of the body. Required: `region`, `aws_access_key`, `aws_secret_key`; temporary credentials also need `aws_session_token`. All three accept `${VAR}` references, resolved only at signing time.
   - Its stream is not SSE: Bedrock frames a binary event stream (length prefix plus CRC32s at both ends). literouter verifies the checksums and converts to standard OpenAI SSE; a frame that fails its checksum is refused rather than resynchronised on whatever bytes look like a length.
   - The model catalogue lives on a different host behind a different signing service (the `bedrock` control plane, not `bedrock-runtime`), so a probe can report reachability but cannot list models.
8. **`ollama`** (Ollama's native `/api/chat`):
   - Its own body: sampling knobs sit under `options` with different names (`num_predict`, not `max_tokens`), there is no `developer` role, and images are bare base64 strings rather than data URLs.
   - Its stream is **newline-delimited JSON**, not SSE: one complete object per line, with no `data:` prefix and no blank-line terminator.
   - Unauthenticated by default (local `http://127.0.0.1:11434`); the model list is at `/api/tags`.

### Automatic Path Deduction

When `chat_path` is left empty in provider configuration, `literouter` resolves it based on `protocol`:

| Protocol (`protocol`) | Inferred Chat Path (`chat_path`) |
|---|---|
| `openai` | `/chat/completions` |
| `anthropic` | `/v1/messages` |
| `gemini` | `/v1beta/models/{model}:generateContent` (or `:streamGenerateContent?alt=sse`) |
| `openai_responses` | `/v1/responses` |
| `azure` | `/openai/deployments/{model}/chat/completions?api-version={api_version}` |
| `vertex` | `/{api_version}/projects/{project}/locations/{region}/publishers/google/models/{model}:generateContent` |
| `bedrock` | `/model/{model}/converse` (streaming: `/model/{model}/converse-stream`) |
| `ollama` | `/api/chat` (model list at `/api/tags`) |

---

## Cross-Protocol Adapters & Wire Passthrough

### Same-Protocol Fast Path

When the **client request protocol** matches the **upstream provider protocol** (e.g. OpenAI Chat Completions in and `openai` provider out):

- **Matching-wire passthrough**: Routing/validation parses JSON, but without conversion the original wire bytes are preferred; model aliases or state stripping can rewrite the body.
- **Bounded streaming relay**: Data goes through a bounded string queue rather than waiting for the whole answer. Buffering/copies still exist.

All automatic upstream redirects, including same-origin ones, are refused to
avoid credential/prompt replay and downgrade. Buffered/streamed requests can
fail over before commitment; probes report the redirect status and reason.
Configure the final Base URL.

> The one exception is `strip_responses_state`: a relay that has it on needs the request body rewritten before forwarding (see `openai_responses` above), which costs one JSON parse and one serialisation for that request. With the option off — or with nothing to strip — the client's original bytes are what goes upstream.

Requests forward end-to-end business headers by default, including `User-Agent`, `originator`, request/session identifiers, tracing headers, and unknown custom headers. No header registration or additional configuration is needed. Repeated incoming names use their first value, except `anthropic-beta` and `openai-beta`, whose list values are joined with commas. Explicit `providers[].headers` settings take precedence with case-insensitive replacement, including over merged beta lists. Buffered and streaming requests follow the same rules.

The incoming headers that belong to the local connection are excluded:

- Local credentials (`Authorization`, `x-api-key`, `api-key`, `x-goog-api-key`), cookies, proxy forwarding addresses, and AWS signing fields. Upstream authentication comes from the selected provider.
- `Host`, hop-by-hop headers, and every field named by the incoming `Connection` headers, matched without regard to case.
- `Accept`, `Accept-Encoding`, body type/length/encoding, body digests, and `Expect`. The outgoing request rebuilds its transport metadata for the destination and the actual payload.

Known OpenAI and Anthropic negotiation/account-selection headers are retained only for a destination in that API family; unrelated custom business headers survive protocol conversion. Client API CORS preflight accepts the requested custom header names. The admin API and console retain their same-origin boundary.

When response caching is enabled, the cache key also includes the effective forwarded headers after provider overrides. Identical JSON with different business headers or `User-Agent` values cannot reuse each other's answer; header casing and order do not create separate variants.

For streamed chat/protocol requests, providers with `supports_stream: false` are skipped before the attempt budget is counted. A capable backup can answer even with `max_attempts: 1`. If every candidate lacks streaming support, the request returns HTTP 400 with code `unsupported_stream`; non-streaming requests can still use those providers. Binary media endpoints retain their own response handling.

Large prompts are sent immediately without automatically enabling `Expect: 100-continue`. Some relays cannot complete that handshake, causing small requests to succeed while larger requests fail with a read error after about a second. HTTP 429 remains an upstream rate-limit response; two relay entries using the same account may share its concurrency limit.

> **Upstream connection reuse**: both legs draw their connections from a per-worker-thread pool (one per relay, keyed by the root, the two timeouts and the CA bundle), so consecutive requests do not pay for a TCP and TLS handshake over and over — the streamed leg used to build a fresh connection per attempt, which put the handshake cost on the leg carrying nearly all the traffic. A transfer that ends cleanly leaves its connection in the pool; an aborted or transport-failed transfer retires it, so the next request is only ever handed a clean socket. httplib probes a socket before reusing it (including a TLS peer-closed check), so a relay dropping an idle connection costs one reconnect rather than a failed request.

> **Token counts in streams**: the observer skips complete events without usage and parses events likely to report counts. Split events use bounded carry storage. Counts take the largest reported value; Anthropic splits input/output, Gemini reports cumulatively, and OpenAI needs the client to request stream_options.include_usage. The forwarding queue still copies strings, so this does not imply end-to-end zero copying. Missing usage counts as zero, never a guess.

### Cross-Protocol Bidirectional Translation

When the incoming protocol differs from the upstream target, `literouter`'s translation layer (`core/src/lr_protocol.cpp`) adapts requests and streams on the fly:

```text
Client (e.g. OpenAI SDK)             literouter                Upstream (e.g. Anthropic)
    /v1/chat/completions                 │                           /v1/messages
             │                           │                                │
             │─── OpenAI Request JSON ──▶│                                │
             │                           │── Adapt messages/system/tools ▶│
             │                           │── Inject anthropic-version ───▶│
             │                           │                                │
             │                           │◀── Anthropic SSE Stream Chunk ─│
             │                           │── Transform to OpenAI SSE ────│
             │◀── data: {delta:...} ─────│                                │
```

Key features supported across transformations:
- System & developer prompts, user/assistant role mapping, and tool calls / tool responses;
- Parameter harmonization (`max_tokens`, `temperature`, `top_p`, `top_k`, `stop`);
- SSE streaming chunk adaptation with aligned stop events;
- Token `usage` statistics normalization.

> **Reasoning / thinking content** is preserved across a conversion instead of dropped. An Anthropic upstream's `thinking` blocks become `reasoning_content` on the OpenAI side (`redacted_thinking` is left alone — its payload is encrypted), a Gemini upstream's `thought: true` parts go to `reasoning_content` rather than into the answer (which is where they used to end up), and a Responses upstream's `reasoning` items do too (read from `summary[].text`, with the `content[].text` shape that unencrypted relays use also accepted). Going the other way, `reasoning_content` / `reasoning` becomes a leading Anthropic `thinking` block, a leading Responses `reasoning` item, or a Gemini part with `thought: true`. In a stream, both an Anthropic `thinking_delta` and a Responses `response.reasoning_summary_text.delta` are relayed as `reasoning_content` deltas.
>
> **Two deliberate asymmetries**, neither of them an oversight:
> 1. **The request direction does not synthesize a `thinking` block.** Anthropic only accepts a thinking block back with the signature the provider issued for it, and Gemini only accepts a thinking part back with its `thoughtSignature`; a fabricated one turns a request that would have succeeded into a 400 — so a client's `reasoning_content` is dropped on those two paths. Going the other way (Anthropic / Gemini / Responses → Chat) the client's reasoning is carried over as `reasoning_content`.
> 2. **The reverse stream (OpenAI → Anthropic) does synthesize a `thinking` block**, in the response direction: an upstream reasoning delta opens a `content_block_start` (`type: thinking`, index 0), and when the text starts that block is closed and a text block opens at index 1. Blocks are opened **lazily** — reasoning first means a thinking block first, text with no reasoning means a single text block — and neither leaves a block unclosed. When a stream is cut short without a `finish_reason`, `finish()` closes the index it actually opened rather than a hard-coded 0. Synthesizing is acceptable here and not in the request direction because these blocks are literouter's own: there is no upstream signature to reproduce.

---

## Admin API (`/__literouter`)

Administrative endpoints are prefixed with `/__literouter`. If `server.api_key` is set, Bearer authorization is required.

Neither the admin API nor the desktop console sends CORS headers; only the client-facing endpoints keep `Access-Control-Allow-Origin: *`. The request log can hold prompts, and letting any page read it cross-origin would hand those prompts out. Every admin response carries `Cache-Control: no-store`. Management writes reject foreign/null Origins and `Sec-Fetch-Site: cross-site` with 403 even without an API key; same-origin console requests and CLI clients without an Origin continue to work. A configured administrator key that resolves to empty fails validation and never admits unauthenticated requests, even with `serve --force`.

### 1. Snapshot Status

- **Request**: `GET /__literouter/status`
- **Response**:
  ```json
{
  "active_requests": 0,
  "base_url": "http://127.0.0.1:8787",
  "breakers_open": 0,
  "bytes_out": 12345678,
  "cache_enabled": false,
  "cache_entries": 0,
  "cache_hits": 0,
  "cache_misses": 0,
  "config_path": "/home/you/.config/literouter/config.json",
  "config_writable": false,
  "cost_usd": 0.075,
  "health": [
    {
      "provider": "openai-official",
      "state": "healthy",
      "consecutive_failures": 0,
      "total_failures": 2,
      "last_error": "",
      "cooldown_remaining": 0.0
    }
  ],
  "host": "127.0.0.1",
  "hourly": [
    {
      "hour_unix": 1758000000.0,
      "requests": 12,
      "successes": 11,
      "failures": 1,
      "bytes_out": 184320,
      "tokens_prompt": 9000,
      "tokens_completion": 3200,
      "cost_usd": 0.075,
      "bucket_sec": 3600
    }
  ],
  "latency_ms_avg": 345.2,
  "log_seq": 1420,
  "port": 8787,
  "providers": [
    {
      "provider": "openai-official",
      "requests": 1200,
      "successes": 1198,
      "failures": 2,
      "aborted": 0,
      "retries_in": 5,
      "bytes_in": 120000,
      "bytes_out": 900000,
      "tokens_prompt": 110000,
      "tokens_completion": 40000,
      "latency_ms_last": 310.5,
      "latency_ms_avg": 345.2,
      "latency_ms_p95": 0.0,
      "last_used_unix": 1758003600.5,
      "cost_usd": 0.075
    }
  ],
  "model_stats": [
    {
      "model": "gpt-4o",
      "requests": 300,
      "successes": 298,
      "failures": 2,
      "tokens_prompt": 24000,
      "tokens_completion": 9000,
      "cost_usd": 0.0325,
      "latency_ms_avg": 280.4,
      "last_used_unix": 1758003600.5
    }
  ],
  "running": true,
  "started_unix": 1758000000.0,
  "tokens_completion": 45000,
  "tokens_prompt": 120000,
  "total_failure": 10,
  "total_requests": 1420,
  "total_success": 1410,
  "traffic_bucket_count": 24,
  "traffic_bucket_sec": 3600,
  "uptime_sec": 3600.5,
  "version": "0.7.0"
}
```

  `config_path` is the config file in use (empty when the server runs in memory only); `config_writable` reports whether the server can write the config back to that file — `false` on a read-only deployment (a systemd unit that mounts the config directory read-only, for instance), which is what lets the desktop console grey out Save and explain why instead of failing on click.

  `hourly` holds the last 24 **hour buckets** (`hour_unix` is the start of the hour, on the UTC hour), oldest first: it is what the console's trend chart draws, and it is restored from the telemetry file on restart so the shape of the day does not vanish with the process. The array is empty until there has been traffic.

  `providers` holds cumulative stats (since the last `POST /__literouter/reset-stats` or the restored telemetry file) — `latency_ms_p95` being the nearest-rank p95 over the last 64 attempts, always a sample the relay really served, and 0 when the window is empty — and `health` the breaker state, whose `state` is one of `unknown` / `healthy` / `degraded` / `open`. `uptime_sec` is computed per request, which is what lets the desktop console tick the uptime once a second; it is formatted as `1h 2m 5s` and always keeps the seconds (`humanUptime`), while plain durations — a breaker's remaining cooldown, for instance — still use the minute-rounding `humanDuration`.

  `model_stats` groups usage by the logical model requested by the client and retains up to the 512 most recently used models. Request and outcome counts increment once per client request; tokens and estimated cost include every upstream attempt, including usage incurred during failover. Cost uses the relay prices configured at the time of each attempt. These stats are persisted with telemetry and cleared by `POST /__literouter/reset-stats`.

### 2. Incremental Request Logs

- **Request**: `GET /__literouter/logs?since=<id>&limit=<n>`
- **Parameters**:
  - `since`: Retrieve logs strictly newer than sequence ID `id`;
  - `limit`: Maximum number of entries (default 500, capped at 2000).

  Each entry keeps the ingress and egress context of the request. `method` / `path` / `ingress_protocol` describe what the client actually called; `client_ip` / `user_agent` identify the source; `model` is the logical name the client requested, while `upstream_model` is the name actually sent after route renaming and `upstream_protocol` is the selected relay's protocol. `request_bytes` and `bytes` are the upstream request size and client response size respectively. `prompt_tokens` / `completion_tokens` / `cost_usd` come from usage the upstream reported and the locally configured prices; they are 0 for media or protocols that report no usage. `cache_status` is present only when the local response cache participated, as `hit` or `miss`.

  Each entry splits its latency into **three phases** (`wait_ms` / `ttfb_ms` / `stream_ms`), in the order they are spent:

  | Field | Meaning |
  |---|---|
  | `wait_ms` | From the request arriving to *this relay* being tried — queueing plus whatever earlier candidates cost, which is what makes the price of a failover chain visible |
  | `ttfb_ms` | From the attempt starting to the first response byte: the relay's own thinking time. A buffered answer cannot be split further (httplib reports one number for connect-plus-answer), so there it is the whole call |
  | `stream_ms` | From the first byte to the last: the streaming phase, always 0 for a buffered answer |

  A streamed request is therefore the one case where "how long it took to start answering" and "how long the answer took" are separable — the two numbers that matter when comparing relays.

### Route Explanation Preview

- **Request**: `GET /__literouter/explain?model=<logical-model-name>`
- **Response**: The matched rule (`matched_route`, literal or wildcard), the candidate chain after active per-route/per-tier policies, source group (`group`), forwarding source (`via_route`), upstream model names, weights, breaker state and ordering reasons.
- **Notes**: Uses the running instance's config and health state. It sends no upstream request and does not advance weighted round-robin state. The preview does not include session affinity or plugin ordering. When a plugin strategy is loaded, `plugin_order_applied` is `false`.

### 3. Hot Reload Configuration

- **Request**: `POST /__literouter/reload`
- **Response**: `{"ok": true, "summary": "no issues", "issues": []}`. Validation errors return 422 with the report and leave the active configuration intact.

### 4. Reset Telemetry & Circuit Breakers

- **Request**: `POST /__literouter/reset-stats`
- **Action**: Clears request counters, resets latencies, and forces all circuit breakers back to `Healthy`.

### 5. Clear the Response Cache

- **Request**: `POST /__literouter/cache/clear`
- **Response**: `{"ok": true, "cleared": 3}`, where `cleared` is the number of entries removed by this operation.
- **Action**: Removes all cached responses and resets hit/miss counters; the cache setting itself is unchanged. This endpoint is protected by the same `server.api_key` check as every other admin endpoint.

### 6. Probe Provider & Scan Models

- **Request**: `POST /__literouter/probe`
- **Body** (either form):
  - `{"provider": "<id>"}` — uses the complete saved config; the stored key is not returned to the management client, but is sent to the selected upstream in its protocol's auth header;
  - a provider object (`base_url`, `api_key`, `protocol`, `headers`, `timeout_sec`) — probes an unsaved entry, which is what a form wants.
- **Action**: Runs a live connectivity probe and fetches available model names from upstream.

### 7. Prometheus Metrics

- **Request**: `GET /__literouter/metrics`
- **Response**: Prometheus text format (`text/plain; version=0.0.4`), carrying the *same* numbers as `/__literouter/status` — the console is for a person, this is for a graph, and both read one snapshot.
- **Metrics**: `literouter_build_info`, `literouter_running`, `literouter_uptime_seconds`, `literouter_requests_total` / `successes_total` / `failures_total`, `literouter_active_requests`, `literouter_breakers_open`, `literouter_log_entries_total`, `literouter_bytes_out_total`, `literouter_tokens_*_total`, `literouter_latency_ms_avg`, `literouter_cost_usd_total`;
- **Per relay**: `literouter_relay_*{relay="<id>"}` (requests / successes / failures / client-aborted / absorbed retries / bytes in and out / tokens / `latency_ms_last|avg|p95` / `last_used_unixtime` / `healthy` / `cooldown_seconds` / `cost_usd_total`);
- **Response cache**: `literouter_cache_enabled`, `literouter_cache_hits_total`, `literouter_cache_misses_total`, `literouter_cache_entries`. "Enabled with no hits" and "disabled" look identical in the config; these four are how they are told apart.
- **Auth**: the same `server.api_key` gate as every other management endpoint, which a scraper satisfies with `bearer_token` / `authorization`.
- **Example** (`prometheus.yml`):
  ```yaml
  scrape_configs:
    - job_name: literouter
      authorization:
        credentials_file: /etc/literouter/key
      static_configs:
        - targets: ["127.0.0.1:8787"]
      metrics_path: /__literouter/metrics
  ```

### 8. Graceful Shutdown

- **Request**: `POST /__literouter/shutdown`
- **Action**: Gracefully drains connections and terminates the proxy process.

### 9. Read the running config (redacted)

- **Request**: `GET /__literouter/config`
- **Response**:
  ```json
  {
    "path": "/home/me/.config/literouter/config.json",
    "exists": true,
    "config": { "server": { "...": "..." }, "providers": [ "..." ], "routes": [ "..." ] },
    "plugin_protocols": ["plugin:js-example-provider"],
    "validation": { "ok": false, "summary": "0 errors, 1 warning", "issues": [ "..." ] }
  }
  ```
- `plugin_protocols`, `plugin_strategies`, and `plugin_providers` list loaded plugin protocols, JS routing strategies, and provider presets. Each preset has a `key` (`plugin-id/preset-id`) and supplies `id`, `name`, `base_url`, `protocol`, `models`, and `supports_stream`. These fields are response metadata and are never persisted.
- **Redaction**: server/provider `api_key` and provider `aws_access_key`, `aws_secret_key`, `aws_session_token` are blanked when literal or carrying a fallback credential. Each carries a `<field>_source: "literal"` marker; pure `$VAR` / `${VAR}` references remain visible with source `"env"`. Authentication headers (authorization, API-key, auth/token/secret/password names, Basic/Bearer values) receive the same treatment, with markers in `headers_source`. Ordinary business headers and `credentials_file` paths remain editable. Unknown custom headers cannot be identified as credentials reliably: keep secrets in the dedicated credential fields. API-only markers are never persisted.

### 10. Update & Persist Running Config

- **Request**: `PUT /__literouter/config`
- **Request Body**: `{ "config": <AppConfig> }` or bare `<AppConfig>` object
- **Validation & Atomicity**: Deserializes JSON, then runs semantic validation (`validate()`). If any errors occur, returns **422 Unprocessable Entity** and touches neither memory nor disk config.
- **Secret Preservation Rules**:
  - An empty server or provider `api_key` preserves its stored value (safe round-trip from the redacted GET response). Providers match by ID;
  - `api_key_clear: true`: explicitly clears that secret, subject to validation;
  - Non-empty string: updates to the new value (supports `${VAR}` placeholders).
  - AWS fields follow the same blank-means-keep rule with `<field>_clear: true` for explicit removal. Blank authentication-header values keep the stored value case-insensitively; `headers_clear: ["Authorization"]` explicitly clears a value, and removing a header entry removes it. Provider IDs remain the identity used for preservation.
  - Environment references in provider header values are resolved only when sending upstream, on buffered, streaming and probe paths; saves preserve the reference text.
- **Persistence**: When started with a config path, saves atomically using temporary-file-and-rename and calls `updateConfig()`; when running without a config path, updates memory only and returns `"saved": false`.
- **Response**: `{"ok": true, "saved": true, "path": "...", "summary": "...", "issues": [...]}`

### 11. Manage JavaScript plugins

Login-capable plugins may include `login_status`: `signed_out`, `pending`, `connected`, `refresh_due`, `reauthorize`, or `busy`. This describes local credential state only. Reading it does not refresh tokens or verify that the upstream accepts them.

- `GET /__literouter/plugins` returns `{ "supported": true, "plugins": [...] }`; each entry includes `id`, `enabled`, `provider`, `error`, `failures`, `options`, `strategies`, the loaded `providers` presets, and optional `ui`. `GET /__literouter/config` exposes enabled plugin panels under `plugin_panels` as `{ "id": "…", "slot": "routes", "title": "…" }`; this metadata is not persisted to gateway config.
- `POST /__literouter/plugins` updates an installed plugin by `id` with `enabled` or `options`. Options that do not match declared field types return 422. Disabling a protocol plugin still used by an enabled provider returns 409. Plugin options are visible to the admin UI and must not contain secrets.
- `POST /__literouter/plugins/install` accepts JSON `{ "id": "optional", "folder": "optional-folder-name", "files": [{ "path": "index.mjs", "source": "…" }] }`, with paths relative to the package. Success returns 201, the plugin list, and the `installed` ID. New plugins are disabled; duplicate IDs return 409. Without an API key, installation requires a loopback listener and a local Host. Remote addresses are not accepted.
- `POST /__literouter/plugins/reload` rescans installed local plugins. See [Plugins](plugins.md).
- `POST /__literouter/plugins/remove` uninstalls `{ "id": "plugin-id" }` under the same authentication and loopback rules as installation. Success returns the updated plugin list. Unknown IDs return 404; plugins used by enabled relays return 409. Relays and routes are left unchanged. `cleanup_pending: true` means the plugin was uninstalled, but some files could not be cleaned up.
- `GET /__literouter/plugins/market` returns the plugin market `{ "entries": [...], "offline": false }`. Each entry includes `id`, `name`, `kind`, `version`, `source`, `official`, a source `url`, a bilingual `summary`, and `files` (`path`, `url`, `sha256`). The data comes from the `dist` branch's `index.json` (`version: 1`) plus an optional `tagged.json`, cached in memory for ten minutes; `?refresh=1` forces a refetch. When the index is unreachable the answer carries `offline: true` and falls back to the built-in `#embed` snapshot and the pinned Magpie entries. With `server.china_mirror` on, jsDelivr is tried first. Downloads are limited to `raw.githubusercontent.com`, `cdn.jsdelivr.net`, and loopback addresses.
- `POST /__literouter/plugins/market/install` accepts `{ "id": "model-map" }`. Only catalog IDs are accepted, with the same authentication and loopback rules as local uploads. Every file's `dist_path` must be exactly `files/<plugin-id>/<file>` (only `A-Za-z0-9._-`), and every `sha256` is verified. Success returns 201, `installed`, and the plugin list, and writes `.literouter-meta.json` (`source`, `official`, `version`, `auto_update`, `pinned`). Unknown IDs return 404, duplicates return 409, and download or checksum errors return 502. New plugins are disabled.
- `POST /__literouter/plugins/check-updates` takes an optional `{ "apply_auto": true }` (the default). It compares every installed plugin with the market and returns `{ "checked": [{ "id", "version", "latest_version", "update_available" }], "updated": ["id", …], "errors": [{ "id", "error" }], "plugins": [...] }`, writing `latest_version` / `update_available` back into each plugin's `.literouter-meta.json`. With `apply_auto` it also updates the plugins whose policy allows it.
- `POST /__literouter/plugins/update` takes `{ "id": "plugin-id" }`. It downloads and verifies the market version, then replaces the files in place, keeping `options`, `enabled`, and `auto_update`, and returns the updated plugin list. Unknown plugins return 404; no downloadable version or a checksum failure returns 502.
- `POST /__literouter/plugins` additionally accepts `auto_update`: `""` (follow the default policy), `"on"`, or `"off"`, stored in that plugin's `.literouter-meta.json`; any other value returns 422. The plugin list therefore gains `version`, `source`, `official`, `auto_update`, `auto_update_effective`, `pinned`, `latest_version`, and `update_available`. The default policy updates a plugin only when it is `official` or `source == "literouter"`, not `pinned`, and enabled; an explicit `on`/`off` overrides the default and `pinned` always wins.
- **Auto-update thread**: once started, the gateway runs the equivalent of `check-updates` with `apply_auto: true` every hour and stops cleanly with `stop()`. Set `LITEROUTER_NO_PLUGIN_AUTO_UPDATE` to disable the thread entirely.
- `POST /__literouter/plugins/login/start` accepts `{ "provider": "plugin-id" }` for an enabled OAuth plugin, or `"codex"` for `codex-subscription`. It returns `status: "pending"`, the local session `id`, an authorization `url`, and the expected `redirect_uri`. The plugin list's `login` and `login_endpoints` fields describe the available flow and endpoints, not credentials.
- `POST /__literouter/plugins/login/complete` accepts `{ "id": "…", "callback": "full callback URL" }` and returns `connected`, `failed`, or `expired` in `status`. `POST /__literouter/plugins/login/cancel` accepts `{ "id": "…" }`. Only one login session can be active, for up to five minutes. These routes follow the same authentication and loopback rules as local uploads and do not return subscription credentials or account identifiers.
- `POST /__literouter/plugins/action` accepts `{ "id": "plugin-id", "action": "action-id" }` to invoke a declared management action for an enabled OAuth plugin. Success returns `{ "values": {…} }` with only declared numeric or boolean fields. Unknown actions return 404, unavailable credentials return 409, and upstream failures return 502. It follows the same authentication and loopback rules as login and does not accept a destination, method, or body override.

---
