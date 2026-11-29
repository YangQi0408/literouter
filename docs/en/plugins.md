# Plugins

## JavaScript plugins

Linux, macOS, and Windows use the same Magpie-style ES module API and bundle QuickJS-ng; no additional Node.js, Bun, or QuickJS installation is needed. Both the Web console and CLI accept local UTF-8 `.js`/`.mjs` files and package directories. Installation does not run scripts or overwrite existing plugin IDs. Review the source before enabling a plugin.

In the Web console, choose **Plugins → Install plugin** and select a script or an unpacked plugin directory. The installed plugin appears in the list immediately, disabled. Only JavaScript files and root plugin manifests are uploaded. Limits are 512 KiB per file, 128 files, and 4 MiB total. Archives, npm package names, and remote URLs are not accepted.

```bash
literouter plugin add ./examples/plugins/alias.middleware.js
# Run literouter serve in another terminal using the same configuration.
literouter plugin reload
literouter plugin options alias '{"mapping":{"fast":"gpt-4o"}}'
literouter plugin on alias
literouter plugin list
literouter plugin off alias
```

Plugins live in `plugins/<id>/` next to the configuration file. The Web console can reload, toggle, and edit installed plugins. New requests see changes; in-flight requests keep their plugin snapshot. Package entry points come from `entry` in `literouter.json` or `magpie.middleware` / `magpie.gateway` in `package.json`. Relative ES module imports inside the package are supported; CommonJS, Node/Bun APIs, and direct npm/GitHub installs are not. You can install community middleware such as `@magpie-community/middleware-model-map` from its source directory; this is not full Magpie/OpenCode ABI compatibility.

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

A plugin can declare one or more presets in the `providers` array in `literouter.json`. Each has an `id` and `base_url`, with optional `name`, `models`, and `supports_stream`. Presets cannot set keys, headers, or the protocol name. After enabling the plugin, choose **Providers → Add from plugin**, review the endpoint, supply credentials, and save. Enabling a plugin does not create any providers by itself.

With the proxy running on the same config and a server implementing the [example protocol](../../examples/plugins/example-provider/) at `127.0.0.1:9000`, the CLI equivalent is:

```bash
literouter plugin add ./examples/plugins/example-provider
literouter plugin reload
literouter plugin on example-provider
literouter providers add my-demo --from-plugin example-provider/demo
```

`--from-plugin` reads the preset from the running proxy and writes an ordinary provider entry to the config file. Reload configuration in the console or restart the proxy to apply it. Override preset values with `--base-url`, `--name`, or `--model`, and supply keys with `--key-env` or `--key-stdin`. Manual configurations can still select `plugin:js-example-provider`.

Provider hooks receive `request_id`, `kind`, `ingress_protocol`, `model`, `stream`, `provider`, `upstream_model`, and `chat_path` on their first argument:

| Export | Input and return value |
|---|---|
| `encode(ctx)` | Receives an OpenAI Chat `body` with the upstream model set. Return `{path: "/generate", body: {...}}`; the path must stay on the configured upstream. |
| `decode(ctx)` | Receives the successful upstream response's `status` and JSON `body`. Return an OpenAI Chat completion object, which the proxy converts back to the client's protocol. |
| `stream(ctx)` | Optional; required for streaming. Receives the SSE `event` and `data` string, previous `state` if set, and `eof`. Return `null` or an object with optional `chunk` (an OpenAI Chat chunk) and `state` (a JSON value to pass to the next event). The proxy emits the stream terminator after successful completion. A conversion failure aborts a committed stream without trying another provider. |
| `models(provider, ctx)` | Optional. Return an array of model IDs for the admin probe. `provider.provider` is the configured relay ID and `provider.model_ids` lists the configured models. Alternatively, set `models_path` in the manifest to probe an OpenAI-style model list. |

Plugin protocols support chat, including requests translated from Responses, Anthropic, or Gemini. They do not handle embeddings, legacy `/v1/completions`, image, or audio requests. Literouter sends HTTP requests to the configured `base_url` and retains ownership of credentials, circuit breakers, and stream commitment. CLI direct probes, `bench`, and `replay` do not run plugins. Magpie subscriptions, OAuth sign-in, and the OpenCode Provider ABI are not supported.
