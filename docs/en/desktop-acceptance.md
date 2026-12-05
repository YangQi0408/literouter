# Acceptance record: replacing the web console and tray with HuxerUI

Every row states the old behaviour, what the native app does instead, and **where
the reproducible evidence lives**. An entry without evidence does not count as
passed.

The measurement script ships with the repository
(`desktop/tests/measure_footprint.py`); numbers that only ever existed in one
afternoon's `/tmp` are not accepted.

Verified platform: **Linux only** (X11/Xwayland). macOS and Windows are untested —
see the end of this document.

---

## 0. Environment and method

| Item | Value |
|---|---|
| Toolchain | mcpp 2026.11.27.1, clang llvm@22.1.8, libc++, C++23 |
| Clean source copy | `~/.cache/literouter-clean`, HuxerUI pinned at rev `f52ce2e0…`, no `/tmp` dependency |
| UI driver | private `Xwayland` + `ctypes` calls into `libX11`/`libXtst` (no `xdotool` on this machine) |
| Tray test | private `dbus-daemon` + fake `StatusNotifierWatcher`, the operator's desktop is untouched |
| File picker | private `org.freedesktop.portal.FileChooser` (`fake_file_portal.py`) |
| Live instance | port 8787, `pid 420100`, never restarted or modified during this work |

Every test uses a temporary config, a temporary port and a mock gateway:
**no real credentials, no upstream spend**.

---

## 1. Page-by-page parity

Every write is asserted on the wire (the PUT/POST body), not on pixels.

### 1.1 Overview

| Old console | Native app | Evidence |
|---|---|---|
| Requests, failures, average latency | same, from `GET /status` | `ui_e2e.py` waits for a full status document and takes two scrolled screenshots: `03-overview-full.png`, `03b-overview-lower.png` |
| Traffic trend | same, `hourly` buckets and window labels | `ui_e2e.py`, `03-overview-full.png` (three bars, 12 requests, 1 failure, 3h window); `test_console.cpp`, "the overview reads every panel the old console drew" |
| Upstream and cache-hit counters | same: open breakers, cache hits/entries, per-relay health and per-model usage | `ui_e2e.py`, `03b-overview-lower.png` (2 relays, 2 models, 4 hits/7 cache entries); two overview parsing/formatting groups in `test_console.cpp` |

### 1.2 Relays

| Old console | Native app | Evidence |
|---|---|---|
| List: id, address, key state, priority, weight | same | `ui_crud.py` step 1, `02-add-relay-saved.png` |
| **Add** a relay | full form, enabled by default | `ui_crud.py` step 1: one PUT, `providers` becomes `primary/extra` |
| **Edit** every field | protocol, path, timeouts, concurrency, rate limit, price, groups, headers | `ui_crud.py` step 2: `base_url` → `/v2`, `priority` → 7, id unchanged |
| **Remove** a relay | confirm step plus an impact count | `ui_crud.py` step 5: `providers == ["primary"]` |
| Probe a relay | same; the row's Probe click shows reachability, HTTP status, latency and model count | `ui_crud.py` step 2: window click at `(810,262)`, `POST /__literouter/probe` body `{"provider":"extra"}`, no write request after the probe, screenshot `04b-probe-result.png` |
| Redacted secrets, `${VAR}` kept verbatim | empty `api_key` means "keep the stored one"; `api_key_clear` is never sent | `ui_e2e.py` rename asserts `api_key == ""`; `test_console.cpp`, "renaming a provider preserves the stored secret" |

### 1.3 Routes

| Old console | Native app | Evidence |
|---|---|---|
| List: model, policy, target chain | same | `ui_crud.py` step 3 screenshot |
| **Add** a route | model plus target lines (`relay · upstream-model`), enabled by default | `ui_crud.py` step 3: `routes[0].enabled == true` after the PUT |
| **Edit** a route | same | `ui_crud.py` step 3, second half |
| **Remove** a route | confirm step | `ui_crud.py` step 4: `routes == []` |
| Preview and apply automatic mapping | same rules as the old `auto-mapping.ts`, clause for clause | `ui_e2e.py` uncheck-then-apply; seven mapping groups in `test_console.cpp` |

### 1.4 Logs

| Old console | Native app | Evidence |
|---|---|---|
| Entry list | same | `ui_e2e.py` step 6 |
| Search and outcome filter | same | `ui_e2e.py` asserts the visible rows after typing |
| Export CSV / JSON | same, and it exports the **filtered** view | `ui_config.py`: CSV starts with `time,`, JSON entry count matches |
| Auto refresh | poll every three seconds | `ui_config.py` waits for a `/logs?` request |
| **Pause / resume the poll** | same, and pausing also stops the in-flight read | `ui_config.py`: no `/logs?` for four seconds after pausing; one appears after resuming |
| Clear the view | same | `ui_config.py`, `05-logs-cleared.png` |

### 1.5 Plugins (including the market)

| Old console | Native app | Evidence |
|---|---|---|
| Installed list, enable toggle | same | `ui_e2e.py` asserts the PUT after toggling |
| Remove | same | `ui_e2e.py` |
| Log in (OAuth) and **cancel** | the native dialog takes a callback URL and completes sign-in; cancel carries the session id | `ui_e2e.py`: `13-login-dialog.png`, `13b-login-callback.png`, `13c-login-complete.png`; asserts `login/start` → `login/cancel` → a second `login/start` → `login/complete`, with `id == "s1"` and the callback URL in the body |
| Plugin options (JSON) | same, malformed JSON stays local and is not sent | `ui_crud.py` step 8: POST body `{"id":"claude-code","options":{"model":"opus"}}` |
| **Local install** | directory picker through the portal; the desktop app reads `.js`/`.mjs`/`.json` files and uploads them | `ui_config.py`: the private portal returns `plugin-src`; asserts `POST /__literouter/plugins/install` body carries `literouter.json` and `index.mjs` verbatim under `files` and has no `folder` path; screenshots `07-install-chosen.png`, `08-installed.png` |
| **Plugin presets** | Providers → Add from plugin seeds the existing editor; the relay is still saved explicitly | `ui_plugins.py` clicks Demo relay, then saves; the PUT asserts `demo` with its `base_url`, `protocol` and `models`; screenshots `02-preset-dialog.png`, `03-preset-saved.png` |
| **Plugin actions and panels** | action buttons on plugin rows and `providers`/`routes`/`settings` panel shortcuts | `ui_plugins.py` clicks Check health and asserts `POST /plugins/action` body `{"id":"model-map","action":"health"}`; clicking the Routes panel re-reads `/plugins` and opens the same options dialog; screenshots `05-plugin-action-result.png`, `07-panel-options.png` |
| **model-map preview** | local preview of exact, regex, capture and chained mappings inside the options dialog | `ui_plugins.py` types `gpt-4o` in the draft opened from the panel, clicks Preview, and asserts that preview wrote nothing; screenshot `08-model-map-preview.png`; rules are also unit-tested in `test_console.cpp` |
| **Reload the plugin directory** | header button → `POST /plugins/reload` | `ui_crud.py` step 7 |
| Market | same, installed entries are marked rather than hidden | `test_console.cpp`, "the market marks what is installed" |

### 1.6 Settings

| Old console | Native app | Evidence |
|---|---|---|
| Grouped field form | same; text rows accumulate a draft and save once | `ui_e2e.py` save and discard |
| Switches and segmented choices save at once | same | `test_console.cpp`, "a setting write keeps its type" |
| **Clear the response cache** | same, echoes the cleared count | `ui_crud.py` step 6: `POST /cache/clear` |
| **Config JSON import / export / copy** | same; import only replaces the draft, only Save writes | `ui_config.py`: no PUT after an import; the exported file equals the imported document; copy-paste then save preserves it |
| Chinese and English | same; every visible string has a Chinese column | `test_console.cpp`, "every visible label has a Chinese column" |

---

## 2. Tray and lifecycle

`desktop/tests/tray_lifecycle.py`, **18/18 passed**:

1. `--serve --port 0` records the kernel-assigned port in the pid record
2. the gateway answers 401 on that port (it is serving, and it wants the key)
3. the tray item registers with `StatusNotifierWatcher`
4. `--quiet` starts with the window hidden (the login-entry shape)
5. `Activate` shows the window
6. **closing the window only hides it, the process keeps running**
7. **the gateway keeps serving after the close** (same port still answers 401)
8. the tray menu offers "show window" and "quit"
9. **quitting from the tray stops the gateway** and closes the port
10. the pid record is removed on exit
11. with no tray host the window is shown normally
12. with no tray host, closing the window exits instead of orphaning a process

Autostart: `--autostart` / `--no-autostart` / `--autostart-status`, and the entry
it writes reproduces this launch's arguments (`test_console.cpp`, "the autostart
entry names the entry point that reproduces this launch").

---

## 3. Dependency boundary

| Check | Result |
|---|---|
| CLI dynamic libraries | only `libc.so.6`, `libm.so.6`, `linux-vdso.so.1`, loader — **no graphics library** |
| Desktop graphics libraries | 8 (glfw / GL / freetype / glib / gio and friends), desktop only |
| `core` and `cli` alone | `mcpp build -p core -p cli` passes without a graphics toolchain |
| TLS | management client keeps certificate and hostname verification; `tls_check.py` asserts an untrusted certificate is refused and nothing is sent |

---

## 4. Test results

Run on the clean copy `~/.cache/literouter-clean`:

| Command | Result |
|---|---|
| `mcpp build --workspace` | passes, 9.11 s |
| `mcpp build -p desktop --release` | passes, 47.40 s |
| `mcpp build -p cli --release` | passes, 2.20 s |
| `mcpp test -p core` | **17/17 suites**, `test_proxy` 1380 checks, 0 failed |
| `mcpp test -p cli` | 1/1 suite, 73 checks, 0 failed |
| `mcpp test -p desktop` | 1/1 suite, **560 checks**, 0 failed |
| `ui_e2e.py` | PASS, 31 requests in the recorded run (auth, full overview, rename, cancel, mapping, log filter, plugin login complete and cancel, market install, toggle, remove, settings save, dead gateway) |
| `ui_crud.py` | PASS, 24 requests (relay and route create/update/delete, relay probe, cache clear, plugin reload and options) |
| `ui_plugins.py` | PASS, 10 requests (plugin preset save, declared action, panel shortcut, model-map local preview) |
| `ui_config.py` | PASS in four parts (config JSON draft/copy/save, file import/export, log polling/export, **local plugin directory install**) |
| `tray_lifecycle.py` | **18/18** |
| `check_config_docs.py` | passes (documented fields match the real binary field by field) |

---

## 5. Size and memory

Method: `desktop/tests/measure_footprint.py`. Memory is **PSS** from
`/proc/<pid>/smaps_rollup`, not RSS: PSS splits each shared page across the
processes mapping it, otherwise the window toolkit's copy of fontconfig or glib
would be charged in full to this one process. The process tree is walked, so
helpers are counted.

### 5.1 Install size (whole distribution, including the private loader and closure)

| Version | Bytes | Files |
|---|---|---|
| Old (`tray/` + CLI + web assets) | 169,299,142 | 31 |
| New (`desktop/` + CLI, release) | 109,345,130 | 62 |
| **Change** | **−59,954,012 (−35.4%)** | +31 |

The new package has more files but is smaller: the old tray closure shipped its
own copy of about thirty runtime libraries; the new package carries a private
loader and 56 runtime libraries, and its release binary is smaller than the dev
binary. Both figures count the whole staged distribution.

### 5.2 Resident memory (same temporary config, empty relay table, no network)

| State | PSS |
|---|---|
| Old: tray + gateway (hidden) | **11,436 kB (11.2 MB)** |
| New: tray + gateway (hidden) | **101,580 kB (99.2 MB)** |
| New: tray + gateway + window open | **117,441 kB (114.7 MB)** |

**The new version is worse on this line, and that is recorded as such.** The old
tray process was only 11.2 MB because it contained no window toolkit; the new
process maps the GLFW / GL / GTK closure even while the window is hidden. That is
the direct cost of one process holding the window, the tray and the gateway
together, not a measurement error.

### 5.3 Total memory with the console open (the comparable measure)

Seeing the old console required adding a browser; the new window is already in
the process.

| Measure | PSS |
|---|---|
| Chrome, blank tab (baseline) | 317,075 kB (309.6 MB) |
| Chrome + old web console | **367,283 kB (358.7 MB)** |
| Old tray + Chrome console (total) | **378,719 kB (369.8 MB)** |
| New: window open (total, no browser) | **117,441 kB (114.7 MB)** |

**With the console open the new design uses 261,278 kB less (about 255.2 MB,
−69.0%)**, and no browser has to be installed.

### 5.4 Caveats

- System shared libraries (`/usr/lib` glib, gtk, …) are not counted separately;
  PSS already splits them across the processes mapping them.
- The old tray figure is a **freshly started process on a temporary config**, not
  the instance that had been serving for days (that one, `pid 420100`, measured
  244,720 kB with real traffic and cache — not comparable).
- macOS and Windows were not measured.

---

## 6. Not verified (not written down as passing)

1. **macOS and Windows are untested.** The code paths and manifests cover all
   three platforms (HuxerUI's `platform/` implementations, per-platform autostart
   directories), but no machine ran `mcpp build` on either and there are no
   screenshots. CI is configured to build all three; this record does not claim a
   pass on that basis.
2. **The file picker** is verified on Linux only, through the private portal;
   the native dialogs on macOS and Windows are untested.
3. **The tray** is verified in a session that implements
   `StatusNotifierWatcher`. The GNOME-without-extension branch (no tray → closing
   the window exits) is covered; other desktop environments were not each tested.
4. Parity with the old console is a page-by-page manual comparison plus unit
   coverage and real-window E2E for the highlighted operations (request bodies
   are asserted); the E2E uses a mock gateway, temporary config and private
   display, with no real credentials or upstream spend. It is not an automated
   differential test. The overview screenshots used for parity come from
   `ui_e2e.py`; `ui_config.py` screenshots cover only config, logs and local
   plugin install.
