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
| Requests, failures, average latency | same, from `GET /status` | `ui_e2e.py` step 3, `03-overview.png` |
| Traffic trend | same | `test_console.cpp`, "overview metrics" |
| Upstream and cache-hit counters | same | same group |

### 1.2 Relays

| Old console | Native app | Evidence |
|---|---|---|
| List: id, address, key state, priority, weight | same | `ui_crud.py` step 1, `02-add-relay-saved.png` |
| **Add** a relay | full form, enabled by default | `ui_crud.py` step 1: one PUT, `providers` becomes `primary/extra` |
| **Edit** every field | protocol, path, timeouts, concurrency, rate limit, price, groups, headers | `ui_crud.py` step 2: `base_url` → `/v2`, `priority` → 7, id unchanged |
| **Remove** a relay | confirm step plus an impact count | `ui_crud.py` step 5: `providers == ["primary"]` |
| Probe a relay | same | `ui_e2e.py` probe button, `formatProbe` unit test |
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
| Log in (OAuth) and **cancel** | same, the cancel carries the session id | `ui_e2e.py`: `login/cancel` body has `id == "s1"` |
| Plugin options (JSON) | same, malformed JSON stays local and is not sent | `ui_crud.py` step 8: POST body `{"id":"claude-code","options":{"model":"opus"}}` |
| **Local install** | directory picker through the portal | `ui_e2e.py` market install; `test_console.cpp` install request carries files, not a path |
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
| `mcpp build --workspace` | passes, 27.66 s |
| `mcpp build -p desktop --release` | passes, 27.75 s |
| `mcpp test -p core` | **17/17 suites**, `test_proxy` 1380 checks, 0 failed |
| `mcpp test -p cli` | 1/1 suite, 73 checks, 0 failed |
| `mcpp test -p desktop` | 1/1 suite, **454 checks**, 0 failed |
| `ui_e2e.py` | PASS, 28 requests (auth, rename, cancel, mapping, log filter, plugin login cancel, market install, toggle, remove, settings save, dead gateway) |
| `ui_crud.py` | PASS, 23 requests (relay and route create/update/delete, cache clear, plugin reload and options) |
| `ui_config.py` | PASS in three parts (config JSON draft/copy/save, file import and export, log polling and export) |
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
| New (`desktop/` + CLI) | 108,211,786 | 62 |
| **Change** | **−61,087,356 (−36.1%)** | +31 |

The new package has more files but is smaller: the old tray closure shipped its
own copy of about thirty runtime libraries, while the new package uses the
system glib closure and carries only its own loader.

### 5.2 Resident memory (same temporary config, empty relay table, no network)

| State | PSS |
|---|---|
| Old: tray + gateway (hidden) | **11,436 kB (11.2 MB)** |
| New: tray + gateway (hidden) | **107,581 kB (105.1 MB)** |
| New: tray + gateway + window open | **123,469 kB (120.6 MB)** |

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
| New: window open (total, no browser) | **123,469 kB (120.6 MB)** |

**With the console open the new design uses 255,250 kB less (about 249 MB,
−67.4%)**, and no browser has to be installed.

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
   coverage, not an automated differential test.
