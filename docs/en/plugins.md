# Plugins

`gale plugin list` shows hook failure counts and distinguishes load errors from disabled plugins. These counters describe the currently loaded instance and reset on reload. In the desktop console, use **Refresh status** to fetch current diagnostics without reloading plugins.

The `model-map` options editor supports **Preview mapping** for unsaved rules, including exact names, regular expressions, captures, chains and cycles (up to 16 steps). It follows the pinned marketplace version; locally modified plugin code may behave differently. Preview runs locally in the desktop app with the pinned rules and sends no inference request.

OAuth plugins display their local credential state. “Credential available locally” does not verify upstream acceptance. An expired refreshable token is refreshed on next use; an expired token without refresh credentials requires sign-in again. Reading status does not refresh or expose tokens.

The gale plugin system takes inspiration from [Magpie](https://github.com/yetone/magpie): gateway middleware and upstream providers are separate, and the console separates Installed from Discover. Middleware accepts Magpie's `magpie.middleware` / `magpie.gateway` manifest entries and common hooks. This is not full Magpie or OpenCode plugin compatibility.

## Plugin marketplace

Open **Plugins → Discover** to search, filter by type, inspect versions and sources, and confirm installation. Gale maintains and ships its own offline catalog rather than mirroring Magpie. It includes `model-map`, `system-prompt`, `word-guard`, `think-tags`, and `param-override` from [Magpie Community](https://github.com/magpie-community/plugins). Builds with embedded resources also include `codex-subscription` (experimental), `context-compactor`, and `example-provider` (development example). Both bundled plugins install offline; subscription authorization and inference require a network connection.

The server downloads community scripts over HTTPS only when you confirm installation. It pins each source revision and checks its SHA-256. The marketplace does not accept arbitrary URLs, run npm lifecycle scripts, auto-update plugins, or overwrite existing IDs. Installs are disabled by default; configure and enable them under Installed. The gateway remains single-user and does not implement the Magpie or OpenCode subscription Provider ABI.

```bash
gale plugin market
gale plugin install model-map
```

Both commands use the running proxy's catalog; point the CLI at the same configuration file.

## Develop and share plugins

Start with [alias.middleware.js](../../examples/plugins/alias.middleware.js) for request and response hooks, or [example-provider](../../examples/plugins/example-provider/) for a nonstandard chat API. The provider example declares its entry point and relay preset in `gale.json`; `index.mjs` implements model listing, request encoding, response decoding, and streaming. For personal use, an upstream that already speaks a built-in protocol can be configured as a relay without writing a protocol plugin.

1. Keep `gale.json`, JavaScript ES modules, a README, and a license in your repository. Document the required gale version, how to obtain credentials, supported endpoints, how models are discovered, and what was tested against the live service. Use relative package imports, not Node.js or Bun APIs.
2. Run `gale plugin add ./my-provider --id my-provider` and then `gale plugin reload` against a running proxy with the same config. Installs are disabled by default. Review the source before enabling it, then run `gale provider add --from-plugin <plugin-id> --preset <preset-id>` to select a provider preset.
3. Test model discovery, buffered replies, SSE, and failures with a local mock upstream, then test the live service using a supported interface. Options are plain configuration, not a place for API keys or subscription tokens. Gale manages ordinary API keys in the relay config and OAuth credentials in the host. Scripts cannot directly access credentials, the network, or files.
4. Publish a versioned source package for others to unpack and install. To request inclusion in Discover, open a PR in [gale](https://github.com/YangQi0408/gale) with pinned source, a license, descriptions in English and Chinese, and verification results. The catalog currently ships with gale builds. It does not crawl users' repositories or offer self-service publishing.

For comparison, Magpie keeps its [community source in `packages/`](https://github.com/magpie-community/plugins/tree/main/packages), a [market index in `registry.json`](https://github.com/magpie-community/plugins/blob/main/registry.json), and release packages on npm and [the `dist` branch](https://github.com/magpie-community/plugins/tree/dist), with SHA-512 verification for the latter. Its marketplace also searches npm and independent GitHub repositories tagged `magpie-plugin`. These are references for authoring, review, and publishing, not runtime compatibility.

## Provider authorization and management actions

Start from the [OAuth Provider example](../../examples/plugins/example-oauth-provider/). It uses reserved `.test` domains and does not connect to a live provider. The service must allow public third-party OAuth clients and support authorization code flow with PKCE S256 and Bearer tokens. The `login` object accepts:

| Field | Purpose |
|---|---|
| `type` | `oauth2_pkce`. |
| `authorize_url`, `token_url` | Fixed HTTPS authorization and token endpoints. |
| `client_id`, `scope` | Registered public client ID and optional scopes. Client secrets are not supported. |
| `redirect_uri` | Registered HTTP loopback callback with an explicit port and path. The user pastes the full URL after authorization; gale does not bind the callback port. |
| `base_url`, `chat_path` | Fixed HTTPS upstream and chat path. Every provider preset must use the same `base_url`, and `encode` must return the declared `chat_path`. An optional top-level `models_path` can probe the model list. |

Install and enable the plugin, then choose **Log in** or **Reconnect** in its native console row. The login dialog shows the authorization address and a **Copy address** button; after authorizing in an external browser, paste the callback URL into the dialog and choose **Complete**. Check the authorization, token, and upstream endpoints before proceeding. After signing in, add the relay through **Providers → Add from plugin**. Keep the declared URL and leave custom keys and headers empty. Each plugin has one in-memory credential. The host refreshes it near expiration when the service supplies a refresh token. Changing the login declaration, disabling or removing the plugin, or stopping the proxy invalidates the stored credential. **Cancel login** abandons the pending authorization without storing a credential.

In `ui`, `actions` can declare a `key`, `label`, `method` (`GET` or `POST`), a fixed relative `path`, and optional `results` containing a `key` and `label` for each top-level field. The native plugin row draws one button per declared action. Actions do not submit form data; a `POST` button first changes to **Confirm**, then sends an empty JSON object. The host returns only declared numeric or boolean values, not the raw upstream body. Paths cannot contain query parameters or escapes, and redirects are disabled. Neither console input nor plugin code can select the action destination. This API does not implement WorkBuddy's private login, device flows, client impersonation, or account pools.

## Codex subscription login (experimental)

With `codex-subscription`, gale handles browser OAuth, refreshes tokens on demand, discovers models, and makes Responses requests directly. **There is no CLIProxyAPI, Magpie, Codex CLI, or other gateway dependency.**

1. Install and enable `codex-subscription`. Builds without embedded marketplace resources can install `plugins-market/codex-subscription` through the CLI.
2. In Plugins, choose **Log in** or **Reconnect**. The native login dialog shows and can copy the authorization address. After authorizing in an external browser, paste the full `http://localhost:1455/auth/callback?...` address into the dialog and select **Complete**. Gale does not bind the callback port: the address is usable even if the browser says the page cannot be reached. Do not share that URL. Choose **Cancel login** in the dialog to abandon the pending authorization.
3. Under **Providers → Add from plugin**, select Codex / ChatGPT Subscription. Keep the fixed upstream URL and leave the API key and custom headers empty. Save the relay, discover models, and select the ones you want to advertise.

Subscription tokens live only in gale's process memory. Restarting requires a new login. Tokens do not reach JavaScript, the management UI, or the config file. Signing in does not send inference requests or change routes. Model tool calls are returned to the client, not executed on the gateway.

**Sources and verification:** The plugin architecture follows Magpie. OAuth / PKCE and Responses behavior draw on [Pi 1.6.1](https://github.com/earendil-works/pi), [OpenCode `e1d864a`](https://github.com/anomalyco/opencode/blob/e1d864a24dec1507160e430597eae53487358c21/packages/core/src/plugin/provider/openai.ts), and [CLIProxyAPI `dbe641f`](https://github.com/router-for-me/CLIProxyAPI/blob/dbe641f286a489ecb39e3c041c554371e6add864/internal/runtime/executor/codex_executor_stream.go); model discovery follows [Magpie `3cc0813`](https://github.com/yetone/magpie/blob/3cc08138e8bd591cd9f3b1966677d58864f13825/internal/provider/codex_models.go). These are source references, not runtime dependencies. **No subscription account was available during development. Tests use simulated tokens and Responses events; live sign-in, model discovery, and inference are unverified.** The subscription endpoint is not the public OpenAI API and may change.

## Context compactor (bundled middleware)

`context-compactor` counts the model turns in a request and, once the budget is crossed, collapses the older part of the conversation into one digest message before the request reaches the relay. It exists to get around an upstream's per-session turn limit without abandoning the session. It calls no model and touches no network: the digest is built from excerpts of the dropped messages, so the compression is lossy but deterministic and never rewrites the originals.

| Option | Default | Meaning |
|---|---|---|
| `max_turns` | 40 | Compact only after this many assistant turns. |
| `keep_recent` | 8 | Recent messages kept verbatim. |
| `digest_chars` | 160 | Character cap per digest line. |
| `digest_budget` | 12000 | Character cap for the whole digest. |

All four ingress shapes are handled: OpenAI/Anthropic `messages`, Responses `input`, and Gemini `contents`. System and developer instructions plus the last `keep_recent` messages stay untouched, and a `tool_calls` entry is never separated from its result. A Responses request carrying `previous_response_id` is left alone, because its history lives upstream and a rewrite would detach it from its own chain.

The plugin is the extraction-only mode: free, instant, but it forgets file paths and tool results. Gale also has a **server-level model-backed mode** (`server.compact_after_turns` plus `server.compaction_model`) that makes one extra model call to write a factual summary, keeping those details. It falls back to extraction on timeout, and the extra call's tokens and cost are recorded against the summarizer relay. See [configuration](configuration.md).

Configure it under **Plugins → Installed**. The budget is global: every session through this gateway is measured the same way, not counted per conversation.

## JavaScript plugins

Linux, macOS, and Windows use the same Magpie-style ES module API and bundle QuickJS-ng; no additional Node.js, Bun, or QuickJS installation is needed. Both the desktop console and CLI accept local UTF-8 `.js`/`.mjs` files and package directories. Installation does not run scripts or overwrite existing plugin IDs. Review the source before enabling a plugin.

Run `gale plugin add <path>` to install a script or an unpacked plugin directory. The installed plugin appears in the list immediately, disabled. Only JavaScript files and root plugin manifests are uploaded. Limits are 512 KiB per file, 128 files, and 4 MiB total. Archives, npm package names, and remote URLs are not accepted.

```bash
gale plugin add ./examples/plugins/alias.middleware.js
# Run gale serve in another terminal using the same configuration.
gale plugin reload
gale plugin options alias '{"mapping":{"fast":"gpt-4o"}}'
gale plugin on alias
gale plugin list
gale plugin off alias
gale plugin remove alias
```

In **Plugins → Installed**, select the trash icon and confirm to delete the installed files and plugin settings. Disable any relays still using the plugin and apply the configuration first. Removal does not delete relays or routes, or delist the plugin from the marketplace. Removing `codex-subscription` clears its subscription credentials from process memory.

A plugin installed before the rename keeps working: its manifest may still be named `literouter.json` and its provenance file `.literouter-meta.json`. Both are read, and any write uses the current `gale.json` / `.gale-meta.json` names.

Plugins live in `plugins/<id>/` next to the configuration file. The desktop console can reload, toggle, and edit installed plugins. New requests see changes; in-flight requests keep their plugin snapshot. Package entry points come from `entry` in `gale.json` or `magpie.middleware` / `magpie.gateway` in `package.json`. Relative ES module imports inside the package are supported; CommonJS, Node/Bun APIs, and direct npm/GitHub installs are not. You can install community middleware such as `@magpie-community/middleware-model-map` from its source directory; this is not full Magpie/OpenCode ABI compatibility.

### Configuration forms and page panels

Plugins can declare a `ui` object in `gale.json`. For example:

```json
{
  "ui": {
    "title": { "en": "Model map", "zh": "模型映射" },
    "page": true,
    "panels": ["routes"],
    "fields": [
      { "key": "mapping", "type": "string-map", "label": "Model mappings" },
      { "key": "keep_upstream_name", "type": "boolean", "label": "Keep upstream name" }
    ]
  }
}
```

`page: true` opens a dedicated configuration view within Plugins; otherwise the editor opens in a dialog. Panel slots are `routes`, `providers`, and `settings`, and appear only for enabled plugins that loaded successfully. Supported field types are `text`, `number`, `boolean`, and `string-map`. Titles and labels accept plain text or an object with `en` and optional `zh`. Forms, panels, and Advanced JSON save the same `options` object. Undeclared fields can still be edited through JSON. Do not put credentials in plugin options. The host renders the UI; plugins cannot inject scripts or replace built-in pages.

**When to use `model-map`:** Prefer built-in routes for static aliases, wildcard mappings, and per-relay failover. Use `model-map` when an old client name should be normalized before route lookup and restored in responses. For example, `legacy-coder` can resolve to the existing `coding` route while the client still sees `legacy-coder`. The plugin supports regex rules but does not advertise aliases through `/v1/models`. Use a route when the alias should be discoverable. Gale provides an options form and routing panel for the unmodified `model-map` script.

| Export | Behavior |
|---|---|
| `onRequest(body, ctx)` | Receives the client's JSON after authentication and before routing. Return an object to replace it, or use `ctx.reject(status, message)`. |
| `onProvider(body, ctx)` | Rewrites the body for one attempt without changing the selected model or stream mode. Changes do not carry over to another attempt. |
| `onResponse(body, ctx)` | Can rewrite the buffered JSON reply after conversion to the client's protocol. |
| `onEvent(event, ctx)` | Can replace a JSON SSE object, drop it with `null`, or preserve it with `undefined`. Export `events` to filter by event name. |
| `strategies` | `name: (pool, seats, options) => order`, or an object with `order`. Select `plugin-id/strategy-name` in routing settings. Returns a permutation of **zero-based** indices within a failover tier. |
| `onUsage(row, options)` | Observes status, latency and token metadata from a bounded background queue; no request bodies. A full queue drops rows. |

`ctx` includes `protocol` (`chat`, `responses`, `anthropic`, or `gemini`), `model`, `path`, `stream`, `options`, and a request-scoped `state`. Attempt and response hooks can also receive `provider`, `status` or `event`. Gateway hooks fail open on errors or timeouts. Chat requests with active JavaScript plugins bypass the response cache. Plugins do not receive authentication headers or APIs for files, networking, processes or environment variables. They can read prompts and responses passed to their hooks, so **only enable trusted plugins**.

### JavaScript providers

A plugin can declare one or more presets in the `providers` array in `gale.json`. Each has an `id` and `base_url`, with optional `name`, `models`, and `supports_stream`. Presets cannot set keys, headers, or the protocol name. After enabling the plugin, run `gale provider add --from-plugin <plugin-id> --preset <preset-id>`, review the endpoint, supply credentials, and save. Enabling a plugin does not create any providers by itself.

With the proxy running on the same config and a server implementing the [example protocol](../../examples/plugins/example-provider/) at `127.0.0.1:9000`, the CLI equivalent is:

```bash
gale plugin add ./examples/plugins/example-provider
gale plugin reload
gale plugin on example-provider
gale providers add my-demo --from-plugin example-provider/demo
```

`--from-plugin` reads the preset from the running proxy and writes an ordinary provider entry to the config file. Reload configuration in the console or restart the proxy to apply it. Override preset values with `--base-url`, `--name`, or `--model`, and supply keys with `--key-env` or `--key-stdin`. Manual configurations can still select `plugin:js-example-provider`.

Provider hooks receive `request_id`, `kind`, `ingress_protocol`, `model`, `stream`, `provider`, `upstream_model`, and `chat_path` on their first argument:

| Export | Input and return value |
|---|---|
| `encode(ctx)` | Receives an OpenAI Chat `body` with the upstream model set. Return `{path: "/generate", body: {...}}`; the path must stay on the configured upstream. |
| `decode(ctx)` | Receives the successful upstream response's `status` and JSON `body`. Return an OpenAI Chat completion object, which the proxy converts back to the client's protocol. |
| `stream(ctx)` | Optional; required for streaming. Receives the SSE `event` and `data` string, previous `state` if set, and `eof`. Return `null` or an object with optional `chunk` (an OpenAI Chat chunk) and `state` (a JSON value to pass to the next event). The proxy emits the stream terminator after successful completion. A conversion failure aborts a committed stream without trying another provider. |
| `models(provider, ctx)` | Optional. Return an array of model IDs for the admin probe. `provider.provider` is the configured relay ID and `provider.model_ids` lists the configured models. Alternatively, set `models_path` in the manifest to probe an OpenAI-style model list. |

Plugin protocols support chat, including requests translated from Responses, Anthropic, or Gemini. They do not handle embeddings, legacy `/v1/completions`, image, or audio requests. Gale sends HTTP requests and retains ownership of circuit breakers and stream commitment. CLI direct probes, `bench`, and `replay` do not run plugins. The Codex subscription plugin uses a dedicated `codexRequest` hook to shape Responses requests; generic OAuth plugins use the manifest above. Neither exposes credentials to JavaScript.
