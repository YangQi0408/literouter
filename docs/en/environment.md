# Environment Variables Reference

This document lists all environment variables supported by `gale`, their default values, and platform recommendations.

---

## Quick Reference Table

| Variable | Description | Default / Recommended Format | Scope |
|---|---|---|:---:|
| `GALE_CONFIG` | Absolute path override for reading and writing config | `~/.config/gale/config.json` | Core / CLI |
| `GALE_STATE_DIR` | Absolute path override for runtime state (persisted telemetry, etc.) | `~/.local/state/gale` | Core / CLI |
| `GALE_LANG` | Terminal language override (`auto`, `zh`, `en`) | `auto` (system locale) | CLI |
| `GALE_CA_BUNDLE` | Custom CA bundle for upstream and management-client HTTPS verification | Auto-detected system CA trust store | Core |
| `GALE_PROXY` | HTTP proxy for upstream requests; takes precedence over `HTTPS_PROXY` / `HTTP_PROXY` | Unset (direct) | Core |
| `HTTPS_PROXY` / `HTTP_PROXY` etc. | Standard proxy variables: an `https` upstream uses `HTTPS_PROXY`, falling back to `HTTP_PROXY` | Unset (direct) | Core |
| `NO_PROXY` / `no_proxy` | Comma-separated bypass list (domain suffixes, IPs, CIDR); matches connect directly | Unset (everything proxied) | Core |
| `NO_COLOR` | Adheres to no-color.org; disables ANSI terminal colors when set | Unset (colors enabled) | CLI |
| `GALE_RELEASE_BASE` | Mirror base URL for built-in update downloads and `install.sh` | GitHub Releases | Core / Scripts |
| `GALE_UPDATE_API` | API base URL override for built-in release metadata queries | `https://api.github.com/repos/YangQi0408/gale` | Core |
| `GALE_MIRRORS` | Set to `on` / `1` / `cn` to enable fallback GitHub mirror prefix resolution | Unset (disabled) | Core |
| `GALE_GITHUB_MIRROR` | Custom GitHub mirror prefix used when `GALE_MIRRORS=on` | `https://gh-proxy.com` | Core |
| `GALE_NO_UPDATE_CHECK` | Set to `1` to skip the desktop app's automatic startup update check | Unset (follows `server.check_updates`) | Desktop |
| `GALE_PLUGIN_INDEX_URL` | Overrides the plugin market's `index.json` URL | `https://raw.githubusercontent.com/YangQi0408/gale-plugins/dist/index.json` | Core |
| `GALE_PLUGIN_TAGGED_URL` | Overrides the plugin market's `tagged.json` URL | `https://raw.githubusercontent.com/YangQi0408/gale-plugins/dist/tagged.json` | Core |
| `GALE_PLUGIN_DIST_BASE` | Overrides the base a `dist_path` is joined onto (self-hosted mirrors and tests) | `https://raw.githubusercontent.com/YangQi0408/gale-plugins/dist/` | Core |
| `GALE_NO_PLUGIN_AUTO_UPDATE` | Set to any value to skip the gateway's hourly plugin auto-update thread | Unset (per-plugin policy applies) | Core |

Every `GALE_*` variable above also accepts its pre-rename `LITEROUTER_*` spelling (`LITEROUTER_CONFIG`, `LITEROUTER_STATE_DIR`, `LITEROUTER_CA_BUNDLE`, `LITEROUTER_PROXY`, `LITEROUTER_LANG`, `LITEROUTER_UPDATE_API`, `LITEROUTER_RELEASE_BASE`, `LITEROUTER_MIRRORS`, `LITEROUTER_GITHUB_MIRROR`, `LITEROUTER_NO_UPDATE_CHECK`, `LITEROUTER_PLUGIN_INDEX_URL`, `LITEROUTER_PLUGIN_TAGGED_URL`, `LITEROUTER_NO_PLUGIN_AUTO_UPDATE`), so an existing shell profile or unit file keeps working. `GALE_*` wins when both are set.

---

## Detailed Explanations & Platform Conventions

### 1. `GALE_CONFIG`
Controls where the configuration file is loaded and saved.

- **Default Paths**:
  - **Linux**: `$XDG_CONFIG_HOME/gale/config.json` (or `~/.config/gale/config.json`)
  - **macOS**: same as Linux (`~/.config/gale/config.json` unless `$XDG_CONFIG_HOME` is set)
  - **Windows**: `%APPDATA%\gale\config.json` (typically `C:\Users\<User>\AppData\Roaming\gale\config.json`)
- **Example**:
  ```bash
  export GALE_CONFIG="/etc/gale/config.json"
  ```

### 2. `GALE_STATE_DIR`
Directory for telemetry and listener records.

- **Default Paths**:
  - **Linux / macOS**: `$XDG_STATE_HOME/gale` (or `~/.local/state/gale`)
  - **Windows**: `%LOCALAPPDATA%\gale`
- **Contents**:
  - **`telemetry-<port>.json`**: with `server.persist_telemetry` on, the global counters, per-relay and per-model stats, the recent request log and the last 24 hourly buckets are written here (mode `0600`, temp file plus atomic rename) and read back on the next start. With the switch off, no such file is created. The port in the name is the one the instance actually bound, so each instance owns its history instead of replacing another's. See [Configuration & Secrets](configuration.md);
  - **`gale-<port>.pid`**: records the listener PID, port, start time and config path, and is removed on stop. Listener sockets prevent sharing the same address and port; the PID file identifies the owner when startup conflicts.
    New records include the active `base_url`. For configured port 0, management
    clients verify a matching config-path record and refuse multiple live matches.
- **Example**:
  ```bash
  export GALE_STATE_DIR="/var/lib/gale"
  ```

### 3. `GALE_LANG`
Forces the terminal interface language.

- **Values**:
  - `zh`: Simplified Chinese
  - `en`: English
  - `auto`: Reads `LC_ALL`, `LC_MESSAGES`, `LANG` in turn; if none names a language this build has, Windows falls back to the account's display language (`GetUserDefaultUILanguage`). English is the last resort.

### 4. `GALE_CA_BUNDLE`
Points to a custom certificate authority bundle for corporate proxies or private PKI.

- **Example**:
  ```bash
  export GALE_CA_BUNDLE="/etc/ssl/certs/corp-ca.pem"
  ```

### 5. Plugin Market and Auto-Update (`GALE_PLUGIN_*` / `GALE_NO_PLUGIN_AUTO_UPDATE`)

```bash
# Point at a self-hosted mirror or a test mock index (same version:1 shape)
export GALE_PLUGIN_INDEX_URL="https://mirror.example/plugins/index.json"
export GALE_PLUGIN_TAGGED_URL="https://mirror.example/plugins/tagged.json"
# Base that a `dist_path` in the index is joined onto
export GALE_PLUGIN_DIST_BASE="https://mirror.example/plugins/"

# Turn the hourly plugin auto-update off entirely
export GALE_NO_PLUGIN_AUTO_UPDATE=1
```

- Only `version: 1` indexes are accepted; a different version counts as a failed fetch and the built-in snapshot is used.
- Downloads are restricted to `raw.githubusercontent.com`, `cdn.jsdelivr.net`, and loopback `127.0.0.1` / `localhost` (the last only for tests). Every file's `sha256` is verified; a mismatch aborts the install.
- With `server.china_mirror` on, jsDelivr is tried first and the official URL second.
- Auto-update defaults to official plugins (`official: true` or `source: "gale"`) that are enabled and not `pinned`. An explicit `auto_update: "on"/"off"` overrides the default; `pinned` always wins.

### 6. Proxy Variables (`GALE_PROXY` / `HTTPS_PROXY` / `NO_PROXY`)

Inside a corporate network a relay is usually reachable only through a proxy, so gale reads the standard proxy environment variables the way curl does. The proxy is a property of **the machine and the shell that started the process**, not of an individual relay, which is why it is read from the environment rather than stored in the config file — a config file copied between machines would be wrong about it on every one of them.

**Resolution order, first hit wins:**

1. `GALE_PROXY`
2. `HTTPS_PROXY`, then `https_proxy`
3. `HTTP_PROXY`, then `http_proxy` (curl's fallback for https targets)

The value may be an `http://` URL or a bare `host:port`, defaulting to port `8080`. HTTPS **destinations** remain TLS-verified through CONNECT, but TLS connections to the **proxy itself** (`https://proxy...`) are not supported and requests fail explicitly without sending credentials or falling back to a direct connection. SOCKS5 is not supported. Credentials go in the URL as `http://user:pass@proxy:3128`; percent-escape special characters (`p%40ss` for `p@ss`). Basic `Proxy-Authorization` is sent over the HTTP proxy leg, so use it only on a trusted network.

```bash
# A corporate proxy with credentials
export HTTPS_PROXY="http://user:p%40ss@proxy.corp:3128"

# Or override for gale alone, leaving other tools in this shell untouched
export GALE_PROXY="proxy.corp:3128"

# Keep a local relay and an OTLP collector off the proxy
export NO_PROXY="localhost,127.0.0.1,.corp.example"
```

**Behaviour worth knowing:**

- **Loopback is always direct.** `serve`'s pre-bind instance check and `gale status` both talk to a local instance, so they never go through the proxy and both keep working behind one.
- **`NO_PROXY` understands domain suffixes, IP literals and CIDR** (`10.0.0.0/8`, `[::1]`); `*` bypasses the proxy for everything.
- **Changing the proxy needs a restart.** The connection pool is keyed by the proxy configuration, but it is read when a connection is dialled; restart `gale` after editing the environment.
- **An unusable value means direct, plus a warning.** A proxy string that cannot be parsed (`socks5://...`, a bad port) is never guessed at: gale falls back to a direct connection and prints one line to stderr, rather than quietly sending requests to a proxy nobody intended.

### 7. Secret Environment Variables
Any environment variables referenced in `config.json` via `${VAR_NAME}` or `${VAR:-fallback}` should be exported before starting `gale`:

```bash
export OPENAI_API_KEY="sk-..."
export ANTHROPIC_API_KEY="sk-ant-..."
export DEEPSEEK_API_KEY="sk-..."
```
