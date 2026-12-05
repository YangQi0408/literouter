# 验收记录：用 HuxerUI 替换 Web 控制台与托盘

本文件是逐项验收的书面记录。每一条都写明：旧界面的行为、新界面如何做到、
以及**可复现的证据**在哪里。没有证据的条目不算通过。

测量脚本随仓库提供（`desktop/tests/measure_footprint.py`），不接受只在
某个下午的 `/tmp` 里跑过一次的数字。

验证平台：**仅 Linux**（X11/Xwayland）。macOS 与 Windows 未实测，见文末。

---

## 0. 环境与方法

| 项目 | 值 |
|---|---|
| 构建工具链 | mcpp 2026.11.27.1，clang llvm@22.1.8，libc++，C++23 |
| 干净源码副本 | `~/.cache/literouter-clean`，HuxerUI 固定 rev `f52ce2e0…`，无 `/tmp` 依赖 |
| 界面驱动 | 私有 `Xwayland` + `ctypes` 直调 `libX11`/`libXtst`（本机无 `xdotool`） |
| 托盘测试 | 私有 `dbus-daemon` + 假 `StatusNotifierWatcher`，不碰操作员桌面 |
| 文件选择器 | 私有 `org.freedesktop.portal.FileChooser`（`fake_file_portal.py`） |
| 在线实例 | 8787 端口 `pid 420100` 全程未重启、未修改 |

全部测试使用临时配置、临时端口、模拟网关，**不使用真实凭据，不产生上游费用**。

---

## 1. 逐页功能对照

旧界面的每一页都在新界面里有对应页，且每一项写操作都有 wire 级断言
（断言 PUT/POST 的请求体，而不是看像素）。

### 1.1 概览

| 旧界面 | 新界面 | 证据 |
|---|---|---|
| 请求总数、失败数、平均延迟 | 同左，来自 `GET /status` | `ui_e2e.py` 连接后等待完整状态并滚动取证：`03-overview-full.png`、`03b-overview-lower.png` |
| 流量趋势 | 同左，`hourly` 分桶与窗口标签 | `ui_e2e.py` 截图 `03-overview-full.png`（三根柱、12 请求、1 失败、窗口 3h）；`test_console.cpp`「the overview reads every panel the old console drew」 |
| 上游 / 缓存命中统计 | 同左，含熔断数、缓存命中与条目数、按中转站健康检查、按模型统计 | `ui_e2e.py` 截图 `03b-overview-lower.png`（2 个中转站、2 个模型、缓存 4 命中/7 条目）；`test_console.cpp` 两组概览解析与格式单测 |

### 1.2 中转站

| 旧界面 | 新界面 | 证据 |
|---|---|---|
| 列表（id、地址、密钥状态、优先级、权重） | 同左 | `ui_crud.py` 步骤 1 截图 `02-add-relay-saved.png` |
| **新增**中转站 | 完整表单，默认启用 | `ui_crud.py` 步骤 1：1 次 PUT，`providers` 变为 `primary/extra` |
| **编辑**全部字段 | 表单含协议、路径、超时、并发、限速、价格、分组、请求头 | `ui_crud.py` 步骤 2：`base_url` 改为 `/v2`、`priority` 改为 7，id 不变 |
| **删除**中转站 | 二次确认 + 影响面计数 | `ui_crud.py` 步骤 5：`providers == ["primary"]` |
| 探测中转站 | 同左，点击行内 Probe 后展示可达性、状态码、延迟和模型数 | `ui_crud.py` 步骤 2：窗口点击 `(810,262)`，`POST /__literouter/probe` body 为 `{"provider":"extra"}`，断言探测后无写请求；截图 `04b-probe-result.png` |
| 密钥脱敏、`${VAR}` 原样保留 | 空 `api_key` 表示「保留原值」，从不发 `api_key_clear` | `ui_e2e.py` 重命名断言 `api_key==""`；`test_console.cpp`「renaming a provider preserves the stored secret」 |

### 1.3 路由

| 旧界面 | 新界面 | 证据 |
|---|---|---|
| 路由列表（模型、策略、目标链） | 同左 | `ui_crud.py` 步骤 3 截图 |
| **新增**路由 | 模型名 + 目标行（`中转站 · 上游模型`），默认启用 | `ui_crud.py` 步骤 3：PUT 后 `routes[0].enabled == true` |
| **编辑**路由 | 同左 | `ui_crud.py` 步骤 3 后半 |
| **删除**路由 | 二次确认 | `ui_crud.py` 步骤 4：`routes == []` |
| 预览并应用自动映射 | 同左，规则与旧 `auto-mapping.ts` 逐条对齐 | `ui_e2e.py` 取消勾选后 Apply；`test_console.cpp` 中 7 组映射单测 |

### 1.4 日志

| 旧界面 | 新界面 | 证据 |
|---|---|---|
| 日志列表 | 同左 | `ui_e2e.py` 第 6 步 |
| 搜索与结果筛选 | 同左 | `ui_e2e.py` 输入查询后断言可见行 |
| 导出 CSV / JSON | 同左，导出**当前筛选结果** | `ui_config.py`：断言 CSV 以 `time,` 开头、JSON 条数等于条目数 |
| 自动刷新 | 每 3 秒轮询 | `ui_config.py`：等待到 `/logs?` 请求 |
| **暂停 / 继续刷新** | 同左，暂停同时停止在途读取 | `ui_config.py`：暂停后 4 秒内无 `/logs?` 请求；继续后再次出现 |
| 清空视图 | 同左 | `ui_config.py` 截图 `05-logs-cleared.png` |

### 1.5 插件（含市场）

| 旧界面 | 新界面 | 证据 |
|---|---|---|
| 已装插件列表、启用开关 | 同左 | `ui_e2e.py` 开关后断言 PUT |
| 卸载 | 同左 | `ui_e2e.py` |
| 登录（OAuth）与**取消** | 同左，真实窗口里填回调地址并完成；取消携带会话 id | `ui_e2e.py`：`13-login-dialog.png`、`13b-login-callback.png`、`13c-login-complete.png`；断言 `login/start` → `login/cancel` → 再次 `login/start` → `login/complete`，body 含 `id == "s1"` 与回调 URL |
| 插件选项（JSON） | 同左，格式非法时留在本地不发送 | `ui_crud.py` 步骤 8：POST body `{"id":"claude-code","options":{"model":"opus"}}` |
| **本地安装** | 目录选择器（portal）选解包目录，桌面端读取 `.js`/`.mjs`/`.json` 后上传 | `ui_config.py`：私有 portal 返回 `plugin-src`，断言 `POST /__literouter/plugins/install` body 的 `files` 含 `literouter.json` 与 `index.mjs` 原文，且不含 `folder` 路径；截图 `07-install-chosen.png`、`08-installed.png` |
| **插件预设** | 中转站页「从插件添加」，预设只填入编辑器，仍需显式保存 | `ui_plugins.py` 窗口点击 Demo relay 后保存，断言 PUT 中 `demo` 的 `base_url`/`protocol`/`models`，截图 `02-preset-dialog.png`、`03-preset-saved.png` |
| **插件动作与面板** | 插件行动作按钮与 `providers`/`routes`/`settings` 面板入口 | `ui_plugins.py` 点击「检查健康」，断言 `POST /plugins/action` body 为 `{"id":"model-map","action":"health"}`；点击路由页面板后重新读取 `/plugins` 并打开同一选项对话框，截图 `05-plugin-action-result.png`、`07-panel-options.png` |
| **model-map 预览** | 选项对话框内本地预览精确/正则/捕获/链式映射 | `ui_plugins.py` 在面板打开的选项草稿里输入 `gpt-4o` 并点预览，断言预览不产生任何写请求，截图 `08-model-map-preview.png`；`test_console.cpp` 规则单测 |
| **重新加载插件目录** | 顶部「重新加载」按钮 → `POST /plugins/reload` | `ui_crud.py` 步骤 7 |
| 插件市场 | 同左，已装项标记而非隐藏 | `test_console.cpp`「the market marks what is installed」 |

### 1.6 设置

| 旧界面 | 新界面 | 证据 |
|---|---|---|
| 分组的字段表单 | 同左，文本行按草稿累积、一次保存 | `ui_e2e.py` 设置保存 + 放弃 |
| 开关 / 分段选项即时保存 | 同左 | `test_console.cpp`「a setting write keeps its type」 |
| **清空响应缓存** | 同左，回显清理条数 | `ui_crud.py` 步骤 6：`POST /cache/clear` |
| **配置 JSON 导入 / 导出 / 复制** | 同左，导入只替换草稿，保存才写 | `ui_config.py`：导入后**无 PUT**；导出文件与导入内容逐字节相等；复制粘贴后保存的文档不变 |
| 中英双语 | 同左，每个可见字符串都有中文列 | `test_console.cpp`「every visible label has a Chinese column」 |

---

## 2. 托盘与生命周期

`desktop/tests/tray_lifecycle.py`，**18/18 通过**：

1. `--serve --port 0` 把内核分配的端口写进 pid 记录
2. 该端口上网关应答 401（需要密钥，说明确实在服务）
3. 托盘项注册到 `StatusNotifierWatcher`
4. `--quiet` 启动时窗口隐藏（自启场景）
5. `Activate` 托盘图标显示窗口
6. **关闭窗口只隐藏，进程继续运行**
7. **关窗后网关继续服务**（同一端口仍返回 401）
8. 托盘菜单有「显示窗口」「退出」
9. **从托盘退出才停止网关**，端口关闭
10. 退出时删除 pid 记录
11. 无托盘宿主时窗口正常显示
12. 无托盘时关窗直接退出，不留下无窗口无图标的进程

自启动：`--autostart` / `--no-autostart` / `--autostart-status` 三个动作，
写出的入口复现本次启动的参数（`test_console.cpp`「the autostart entry names the
entry point that reproduces this launch」）。

---

## 3. 依赖边界

| 检查 | 结果 |
|---|---|
| CLI 动态库 | 仅 `libc.so.6`、`libm.so.6`、`linux-vdso.so.1`、loader — **无任何图形库** |
| desktop 图形库 | 8 个（glfw / GL / freetype / glib / gio 等），只属于 desktop |
| `core` / `cli` 单独构建 | `mcpp build -p core -p cli` 通过，不需要图形工具链 |
| TLS | 管理客户端证书与主机名校验保持开启；`tls_check.py` 断言不受信证书被拒且不发送任何数据 |

---

## 4. 测试结果

在干净源码副本 `~/.cache/literouter-clean` 上运行：

| 命令 | 结果 |
|---|---|
| `mcpp build --workspace` | 通过，9.11 s |
| `mcpp build -p desktop --release` | 通过，47.40 s |
| `mcpp build -p cli --release` | 通过，2.20 s |
| `mcpp test -p core` | **17/17 套件**，`test_proxy` 1380 项检查，0 失败 |
| `mcpp test -p cli` | 1/1 套件，73 项检查，0 失败 |
| `mcpp test -p desktop` | 1/1 套件，**560 项检查**，0 失败 |
| `ui_e2e.py` | PASS，31 个请求（鉴权、满载概览、重命名、取消、映射、日志筛选、插件登录完成与取消、市场安装、开关、卸载、设置保存、网关失联） |
| `ui_crud.py` | PASS，24 个请求（中转站与路由的增删改、探测中转站、清缓存、插件重载与选项） |
| `ui_plugins.py` | PASS，10 个请求（插件预设保存、声明动作、面板快捷入口、model-map 本地预览） |
| `ui_config.py` | PASS 四段（配置 JSON 草稿/复制/保存、文件导入导出、日志轮询与导出、**本地插件目录安装**） |
| `tray_lifecycle.py` | **18/18** |
| `check_config_docs.py` | 通过（文档字段与真实二进制输出逐字段一致） |

---

## 5. 体积与内存对照

测量方法见 `desktop/tests/measure_footprint.py`。内存用 **PSS**（`/proc/<pid>/smaps_rollup`），
不是 RSS：PSS 把共享页按映射者分摊，否则窗口工具链加载的那份 fontconfig / glib
会被整份算在这个进程头上。进程树逐层遍历，子进程计入。

### 5.1 安装体积（整个分发包，含私有 loader 与共享库闭包）

| 版本 | 字节 | 文件数 |
|---|---|---|
| 旧（`tray/` + CLI + Web 资源） | 169,299,142 | 31 |
| 新（`desktop/` + CLI，release） | 109,345,130 | 62 |
| **变化** | **−59,954,012（−35.4%）** | +31 |

新包文件更多但更小：旧的托盘闭包含 30 余个运行时库的独立副本；新包带私有 loader 与 56 个运行时库，release 二进制比 dev 小。两种口径都是整个分发目录。

### 5.2 常驻内存（同一份临时配置，空中转站表，无网络）

| 状态 | PSS |
|---|---|
| 旧：托盘 + 网关（隐藏） | **11,436 kB（11.2 MB）** |
| 新：托盘 + 网关（隐藏） | **101,580 kB（99.2 MB）** |
| 新：托盘 + 网关 + 窗口打开 | **117,441 kB（114.7 MB）** |

**这一项新版本更差，如实记录**：旧托盘进程只有 11.2 MB，因为它不含窗口工具链；
新进程即使窗口隐藏也把 GLFW / GL / GTK 闭包映射进地址空间。这是「单进程同时持有
窗口、托盘和网关」的直接代价，不是测量误差。

### 5.3 打开控制台后的总内存（这才是可比口径）

旧界面要「看控制台」必须再加一个浏览器；新界面窗口已在同一进程里。

| 口径 | PSS |
|---|---|
| Chrome 空标签页（基线） | 317,075 kB（309.6 MB） |
| Chrome + 旧 Web 控制台 | **367,283 kB（358.7 MB）** |
| 旧托盘 + Chrome 控制台（合计） | **378,719 kB（369.8 MB）** |
| 新：窗口打开（合计，无浏览器） | **117,441 kB（114.7 MB）** |

**打开控制台这一状态下，新方案少 261,278 kB（约 255.2 MB，−69.0%）**，
且不再需要安装浏览器。

### 5.4 口径说明

- 上表不含系统共享库（`/usr/lib` 下的 glib、gtk 等）的独立统计；PSS 已把它们
  按映射者分摊计入各进程。
- 旧托盘数字是**在临时配置下新起的进程**，不是那个已运行数日的在线实例
  （后者 `pid 420100` 当时 PSS 244,720 kB，含真实流量与缓存，不可比）。
- 未测 macOS / Windows。

---

## 6. 未验证项（不写成通过）

1. **macOS 与 Windows 未实测**。代码路径与构建清单已覆盖（HuxerUI 的
   `platform/` 三平台实现、自启目录按平台分支），但没有任何一台机器上跑过
   `mcpp build`，也没有截图。CI 配置为三平台构建，但本记录不据此声称通过。
2. **文件选择器**只在 Linux 上通过私有 portal 验证；macOS/Windows 的原生
   对话框未测。
3. **托盘**只在实现了 `StatusNotifierWatcher` 的会话中验证。GNOME 无扩展时
   走「无托盘 → 关窗即退出」分支，已测；其他桌面环境未逐一验证。
4. 旧 Web 控制台的**功能对等**是逐项人工对照 + 单测覆盖 + 真实窗口 E2E（重点操作均断言请求体），不是自动化差异测试；E2E 使用模拟网关、临时配置和私有显示，不访问真实凭据或上游。概览对等的截图来自 `ui_e2e.py`；`ui_config.py` 的截图只覆盖配置、日志和本地插件安装。
