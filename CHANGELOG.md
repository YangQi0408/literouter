# 更新日志 (Changelog)

所有重要的版本更新将在此处和 `docs/release-notes/` 专题文档中记录。
本项目遵循 [Semantic Versioning](https://semver.org/lang/zh-CN/) 语义化版本规范。

---

## [0.8.3] - 2026-12-12

详细说明见 [docs/release-notes/v0.8.3.md](docs/release-notes/v0.8.3.md)。

### Fixed
- **桌面端「发现模型」HTTP 422 修复**：修正 `inlineProbeRequest()` 多包一层 `"provider"` 导致的请求格式错位；`POST /__gale/probe` 现在同时兼容平铺 provider 对象与 `{"provider": {...}}` 包装格式，并在显式传入已有中转站 `id` 且字段脱敏置空时自动回填服务端保存的 `api_key`、AWS 凭据与敏感请求头；`formatProbe()` 在非 200 响应时透出校验问题或服务端错误原因。
- **桌面端中转站卡片高度自适应修复**：双列中转站网格由 `CrossAxisAlignment::Stretch` 改为 `CrossAxisAlignment::Start`，并将协议/分组标签行改为 `Flow`，避免模型标签或分组徽章折行时卡片高度被外层锁死导致底部「探测 / 复制 / 编辑 / 删除」按钮溢出卡片边界，同时更新文档示例截图。
- **桌面端插件安装 201 状态码兼容**：`Reply::ok()` 接受所有 HTTP 2xx 响应（兼容服务端安装接口返回的 `201 Created`），修复本地上传与插件市场安装成功后误报失败且不自动刷新的问题。
- **Linux 打包脚本重试**：为 `scripts/stage_runtime_sources.py` 的上游源码包拉取补充网络错误重试机制。

---

## [0.8.2] - 2026-12-12

详细说明见 [docs/release-notes/v0.8.2.md](docs/release-notes/v0.8.2.md)。

### Changed
- **迁移至 `gale-labs` 组织**：将自更新端点、GitHub SLSA 构建证明校验仓库、插件市场源（`gale-labs/gale-plugins`）、jsDelivr 可信仓库白名单、Docker 镜像（`ghcr.io/gale-labs/gale`）、macOS Bundle ID / LaunchAgent 标识（`io.github.gale-labs.gale`）以及安装/打包脚本与文档全面切换至 `gale-labs`。
- **桌面依赖升级与 CI 优化**：桌面端升级 HuxerUI 至 `v0.6.0` 并移除临时 MSVC STL 补丁；CI 合并工作区构建并跳过纯文档改动的无效构建。

### Docs
- **补充桌面端截图与首次启动说明**：在 `README.md` / `README_en.md` 中新增桌面控制台截图，以及 macOS quarantine 与 Windows SmartScreen 的首次运行指引。

---

## [0.8.1] - 2026-12-12

详细说明见 [docs/release-notes/v0.8.1.md](docs/release-notes/v0.8.1.md)。

### Fixed
- **桌面端路由分组与表单状态修复**：修复新增/编辑路由时将目标类型切换为 `group` 或 `route` 会回弹并报错的问题；`ModelPriceRow` 与 `PluginMapRow` 改用稳定唯一 ID 作为 `.Key(...)`，避免删除中间行串改其它行数据；编辑中转站改按 `id` 匹配。
- **桌面端错误反馈与交互修复**：自动映射 Apply、插件开关/更新、插件市场安装与设置行全部捕获并展示服务端拒绝原因；日志详情「开启请求体记录」正确跳转 Settings → Telemetry；「重置筛选」同步清空搜索框；OAuth 登录弹窗按 `provider:id` 设 Key 避免跨插件残留 callback。
- **自更新安全加固与跨平台重启**：`verifySignedSumsIfPresent` 仅允许明确 `HTTP 404` 兼容旧版无签名发布，非 404 错误一律拒绝；未验签模式下 `.sha256` 获取失败不再跳过校验；Windows/macOS 桌面自更新重启正确保留 `relaunch_args`；POSIX CLI `chmod(0755)` 移至 `rename` 之后。
- **插件生命周期与脚本/CI 修复**：离线内置安装补写 `.gale-meta.json`，`updatePlugin` 校验元数据写入结果；`ProxyServer::start()` 复位插件后台更新停止标志并确保析构安全 join；`install.sh --uninstall` 仅在目标目录不可写时要求 root；`channels.yml` 定时任务同步刷新 `stable.json`；`release.yml` 强制要求配置 `RELEASE_SIGNING_KEY` 并加入 Windows Defender 排除与发布构建树缓存。

---

## [0.8.0] - 2026-12-11

详细说明见 [docs/release-notes/v0.8.0.md](docs/release-notes/v0.8.0.md)。

### Changed
- **品牌与工程正式更名为 `gale`（Gale）**：可执行文件更名为 `gale` / `gale-desktop`，核心模块更名为 `gale.core`（`gale::`），管理端点更名为 `/__gale/*`，配置与状态目录默认使用 `~/.config/gale/config.json` 与 `~/.local/state/gale`，环境变量统一使用 `GALE_*`，仓库迁移至 `YangQi0408/gale` 与 `YangQi0408/gale-plugins`。

### Added
- **内置自更新引擎（CLI + Desktop）**：新增 `gale update`（`--check`、`--channel`、`--source`、`--mirror`、`--china-mirror`、`--version`、`--force`、`--json`）与桌面端 Settings → Updates 面板，支持原位安全升级与重启。
- **双重密码学发布校验**：发布流水线自动生成统一 `SHA256SUMS`、Ed25519 签名 `SHA256SUMS.sig` 与 GitHub SLSA Build Attestation（`actions/attest-build-provenance`）；客户端内置公钥与 Sigstore Fulcio 信任根，严格校验后才允许安装。
- **更新通道、国内镜像与 504 回退**：新增 `server.china_mirror`、`update_channel`（`every` / `stable` / `daily`，通过 `channels` 分支驱动）、`update_source`（`auto` / `github`）与 `update_mirror`（自定义 GitHub 下载代理前缀）；GitHub Releases 下载遇 502/503/504 时自动切至 GitHub Asset API。
- **独立插件仓库与按插件粒度自动更新**：动态拉取 `YangQi0408/gale-plugins` `dist` 分支的 `index.json` / `tagged.json`（开启 `china_mirror` 时优先走 jsDelivr，离线回退内置目录），逐文件校验 SHA-256 与路径白名单；支持 `.gale-meta.json`、`auto_update`（`""` / `"on"` / `"off"`）按插件开关、后台每小时检查、以及 `POST /__gale/plugins/check-updates` 与 `POST /__gale/plugins/update`。

---

## [0.7.0] - 2026-12-10

详细说明见 [docs/release-notes/v0.7.0.md](docs/release-notes/v0.7.0.md)。

### Added
- **桌面控制台全面重构为 Material Design 3**：基于 HuxerUI 原生主题系统与 Cobalt-Indigo 配色方案重做六大页面（Overview / Providers / Routes / Logs / Plugins / Settings），提供四层表面阶梯、五级排版、描边容器与 24dp 线性图标。
- **运行期明暗主题与双语切换**：应用内常驻 **Light（浅色） / Dark（深色）** 主题切换与 **EN / 中文** 运行期语言切换，无需重启即可生效。
- **即时保存与工作流完善**：
  - Overview 新增 Canvas 小时流量与失败率趋势图（支持桶选中）、中转站 inline 探测并跳转该站日志、`model_stats` 与 `/v1` 端点卡；
  - Providers 提供双列卡片墙、状态/分组筛选、启用开关即时保存、含条件云字段的四标签页编辑器与上游模型自动发现；
  - Routes 提供可视化上游链、结构化目标编辑器、环路校验与带搜索/重命名/逐项勾选的自动映射建议弹窗；
  - Logs 支持按序列游标 `since=` 增量轮询、多维过滤与耗时明细弹窗；
  - Plugins 支持已安装/市场双标签、`ui.fields` 结构化表单及统一表单/JSON 文档编辑；
  - Settings 采用六分区侧边导航，开关与分段选项即时保存，文本项统一由草稿栏保存，并提供 Admin Key 生成/显隐/复制与原生文件选择。
- 侧边栏网关状态卡（Online / Offline / Auth required）直接同步页面真实响应，不再在无响应时误报 Online；服务控制弹窗支持重新填写管理密钥。

### Fixed
- 修复 HuxerUI 列表/条件子视图调和导致的 Settings 表单重置与输入丢失问题：`SettingRow`、`SettingFileRow`、`AdminKeyCard`、校验提示与页头统一改用 `Views` + `.Key(...)` 绑定并同步草稿状态，刷新期间保持已加载页面不闪切为 `Busy`。
- 修复 Linux 下 `XDG_DATA_DIRS` 被预先覆盖（如 `mcpp run` 注入不含已编译 schema 的目录）时导致 GLib/GTK 触发 `No GSettings schemas are installed on the system` 中止启动的问题：在 `GSETTINGS_SCHEMA_DIR` 未设置且现有目录缺少 `gschemas.compiled` 时自动追加标准的 `/usr/local/share`、`/usr/share`。
- 修复 Windows 桌面端编译冲突：`desktop/src/autostart.hpp` 引入 `<windows.h>` / `<shlobj.h>` 后清理泄露的 Win32 SDK 宏（如 `<rpcndr.h>` 的 `small` 与 `<winuser.h>` 的 `DrawText`），避免破坏 `app.cppm` 中的 `ThemeShapes::small`、`ThemeSpacing::small` 与 `PaintContext::DrawText`。

---

## [0.6.0] - 2026-12-06

详细说明见 [docs/release-notes/v0.6.0.md](docs/release-notes/v0.6.0.md)。

### Added
- `server.compact_after_turns` / `compaction_model` / `compaction_keep_recent` /
  `compaction_timeout_sec`：按轮数把旧对话交给指定模型写事实摘要，替代插件的
  确定性摘录。摘要模型走正常路由，额外调用的 token 与花费计入该中转站；失败或
  超时回退到摘录，不影响原请求。四种入站报文均支持，`tool_calls` 与其结果不会
  被切开。
- 桌面控制台新增「上下文压缩」设置组。

### Fixed
- Linux 发布包现在真的装得上桌面应用：`install.sh` 安装整包到
  `PREFIX/lib/literouter/` 并写入应用菜单项，`--cli-only` 保留旧行为，`--service`
  隐含 `--cli-only`。此前 Linux 只下载裸命令行二进制，菜单里什么都没有。
- 打包时补上 `libgcc_s.so.1`。GIO 用 `dlopen` 加载 dconf/gvfs 模块，`ldd`
  看不到这些依赖，缺了会静默失败，导致设置不持久化、输入法不可用。
- 发布产物增加不带版本号的 `literouter-<platform>.tar.gz`，`latest` 无需查版本。

---

## [0.5.1] - 2026-10-26

详细说明见 [docs/release-notes/v0.5.1.md](docs/release-notes/v0.5.1.md)。

### Fixed
- 上游缓冲、流式和探测请求一致拒绝自动重定向，避免专用/自定义凭据及提示词被重放到其它地址；流式鉴权失败不再继续发送未签名请求。
- 管理客户端校验地址有效性；配置端口为 `0` 时发现并验证对应实例，拒绝歧义和 HTTPS 降级，修复 CLI/tray 空客户端崩溃。
- 首次启动创建缺失配置，检查/打印命令保持只读；坏配置不被覆盖，非法手动/自动重载保留当前可用配置。
- 状态读取补齐缓存、模型统计、流量桶和费用；修复费用重启恢复、inline 探测协议、代理端口连接池键及遥测锁边界。
- TLS PEM 通过原生文件路径读取，支持 Windows 非 ASCII 路径，保留链/主机名验证并拒绝坏中间证书。
- 修复跨平台 socket 测试和测试夹具关闭竞态；桌面 URL、网关归属、Windows 自启 COM、macOS 自启路径/XML 同步修正。
- 修复 Windows 本地 socket 取消不能及时唤醒阻塞等待的问题，请求期限可在首包前返回 504；补充底层回归，保留提交后的流式读取超时。
- Linux tray 分发配套运行库及加载器；Windows 安装器显式包含 tray，按 scope 管理 PATH 且不停止其它实例或递归删除用户文件；macOS 包版本和最低系统要求修正。

### Changed
- `providers[].models` 仅为模型目录，**不再作为隐式模型回退链**；替代模型必须写入 `routes[].targets`。
- 三平台发布构建必须通过测试并包含桌面产物；CI 精确选择 CLI，避免误启动 tray。
- Linux 包附带运行库对应源码与完整许可证清单；升级 Vite/Vitest 构建工具补丁，修正文档中不实的零解析/零拷贝/零泄露保证。

### Upgrade Notes
- 配置 schema 未变。若上游依赖 HTTP 重定向，请填写最终 Base URL；若需要跨模型回退，请显式配置候选。
- Linux CLI 要求 glibc 2.38+；tray 需保留整个解压目录和 `lib/tray/`，并使用支持 StatusNotifierWatcher 的桌面。
- macOS Apple Silicon 最低 14.0，签名不代表公证；Windows 默认用户级安装。
- 本版不自动升级或重启现有网关。先备份配置，在维护窗口中手动切换版本；旧 v0.5.0 下载文件不会被覆盖。

## [0.5.0] - 2026-10-25

详细说明见 [docs/release-notes/v0.5.0.md](docs/release-notes/v0.5.0.md)。

### Added
- **桌面应用**：双击启动 → 网关在同一进程内启动 → 浏览器自动打开 Web 控制台 → 驻留系统托盘。程序没有自己的窗口，控制台就是界面。托盘菜单为 **Show**（打开控制台）与 **Exit**（停止网关并退出）。
- **macOS `.app` 应用包**：解压拖入「应用程序」即可双击运行，拥有独立 Dock 图标与可单独授权的 Gatekeeper 身份。
- **Windows 安装程序**：安装到 `Program Files`、生成开始菜单项、可从「应用和功能」卸载。
- **登录自启（显式 opt-in）**：`literouter-tray --autostart` / `--no-autostart` / `--autostart-status`。只写用户级位置（XDG autostart、`~/Library/LaunchAgents`、Windows 启动文件夹），可手工删除、无需提权，不写系统服务。
- 网关已在运行时，桌面应用**接管**该实例而非退出：打开它的控制台、驻留托盘，退出时不停止非自己启动的网关。

### Fixed
- **流式响应受 Nagle 算法拖慢**：服务端与上游两条 socket 均未设置 `TCP_NODELAY`（httplib 默认关闭）。本机回环实测，上游 0.1 ms 应答下缓冲式请求 42 ms → 0.7 ms，流式应答 42.15 ms → 0.90 ms。
- **TLS 证书路径以 UTF-8 字节传给 OpenSSL**：配置存 UTF-8，而 OpenSSL 的 PEM 加载在 Windows 上按 ANSI 代码页解码，导致非 ASCII 目录下的证书在绑定时失败且错误信息不含路径与原因。新增 `pathFromUtf8` / `pathForCApi` 区分两种转换。
- **Windows 上 stdout 处于 CRT 文本模式**：`--json` 输出中的 `
` 会被改写为 `\r\n`，破坏机器可读性。现两个标准流均设为二进制模式。

### Changed
- **裸 socket 测试分组在 Windows 上启用**：分组 12（悬挂连接）、23（请求超时）、20（连接复用）此前因依赖 POSIX socket 而被跳过，而这三条正是故障转移与连接池路径。新增 `core/tests/lr_test_socket.h` 提供跨平台 socket 词汇。
- `tray` 成为虚拟工作区成员（因其链接 `core`，而 `core` 使用 `workspace = true` 锁定依赖）。`mcpp build -p core -p cli` 仍只构建无界面部分。

### Notes
- 配置 schema 未变，无需迁移；已有 `config.json` 行为完全一致。
- 命令行网关与桌面应用相互独立，可分别安装，共用同一份配置。
- macOS Intel 仍未发布，`install.sh` 会明确拒绝并提示使用 Rosetta 或自行编译。
- 托盘菜单仅两项受限于 EUI-NEO 的托盘 API（三个后端均硬编码 Show/分隔线/Exit）。

## [0.4.0] - 2026-10-23

详细说明见 [docs/release-notes/v0.4.0.md](docs/release-notes/v0.4.0.md)。

### Added
- 新增中转站选项 `strip_responses_state`（默认关闭）：转发 `/v1/responses` 请求前剥离 Responses 的服务端状态——`input` 中每个 item 的 `id`、item 上任何 `encrypted*` 字段（加密思维链）以及顶层 `previous_response_id`。用于在多个 Azure OpenAI 资源间轮转且无会话粘性的中转站，避免会话落到其他资源时被拒为 400（`The requested item was created under a different Azure OpenAI resource`）。
- 剥离生效时请求日志记录剥离字段数（`… · stripped N Responses state fields`），缓冲与流式路径一致。
- 该选项在非 Responses 报文形态的中转站上会得到一条 `config validate` 告警，而不是静默无效。
- CLI 新增 `providers add --strip-responses-state`；`providers list --json` 输出该字段。
- Web 控制台在 `openai_responses` 中转站的编辑器中提供「无状态 Responses 请求」开关，中英文文案齐备。

### Changed
- 无字段可剥离的请求仍按客户端原始字节转发，同协议直通的零解析、零拷贝性质不变。

### Notes
- 该实现移植自 [codex-strip-proxy](https://github.com/AnnaofArendelle/codex-strip-proxy)（作者 AnnaofArendelle），署名见 `NOTICE`。
- 开启后模型不再跨轮接续隐藏思维链，每轮重新推理；对话内容与工具调用不受影响。

## [0.3.1] - 2026-09-27

详细说明见 [docs/release-notes/v0.3.1.md](docs/release-notes/v0.3.1.md)。

### Added
- Web 控制台的请求活动页新增请求路径、入站/出站协议、客户端 IP 与 User-Agent、请求与响应大小、输入/输出 Token、预估费用及本地缓存命中状态。
- 活动列表支持按缓存命中、故障转移和错误筛选，并汇总当前筛选结果中的 Token、预估费用与缓存命中数。
- 日志详情按请求、路由和用量分区展示，模型重命名、上游协议、三阶段耗时、故障转移和请求正文仍可完整追踪。

### Changed
- 核心日志条目新增 `method`、`path`、`ingress_protocol`、`client_ip`、`user_agent`、`upstream_protocol`、`request_bytes`、`prompt_tokens`、`completion_tokens`、`cost_usd` 与 `cache_status` 字段；管理 API 与 CLI 的 JSON 输出同步扩展，旧日志仍可读取。

## [0.3.0] - 2026-09-26

详细说明见 [docs/release-notes/v0.3.0.md](docs/release-notes/v0.3.0.md)。

### Added
- 新增 `routing_policy: "round_robin"` 平均分流策略，按请求在候选链的中转站之间轮换首选站，长期流量可自然接近均分。
- 同一中转站的模型回退链保持连续；熔断站仍排在健康站之后，会话亲和继续优先于轮换。
- Web 控制台增加“平均分流”路由策略选项和中英文说明。

### Fixed
- 修复同一中转站的多个模型回退候选在代理层可能被拆散的问题，并覆盖单站多模型回退的回归测试。
- 修复流式转换、请求转发和控制台工作流中的若干边界问题。

## [0.2.0] - 2026-09-25

详细说明见 [docs/release-notes/v0.2.0.md](docs/release-notes/v0.2.0.md)。

### Added
- 完整的个人本地聚合网关：Provider 路由、模型别名、故障转移、熔断、限流与本地响应缓存。
- 内置 Web 控制台继续随服务提供，支持遥测、Provider/路由管理、探测、日志和配置编辑。
- 支持 OpenAI、Anthropic、Gemini、Responses、Azure、Vertex、Bedrock 与 Ollama 协议组合。
- 提供跨平台 GitHub Release、Linux 安装脚本、Docker、Compose 与 systemd 部署方式。

### Changed
- 项目定位为每个人独立运行的单用户本地聚合器，仅使用一个 `server.api_key`。
- 移除桌面 GUI、客户端账户、按账户密钥、权限组、配额账本和每日预算等 API 分发功能。

## [0.1.0] - 2026-09-13

详细说明见 [docs/release-notes/v0.1.0.md](docs/release-notes/v0.1.0.md)。

### Added
- 初版发布：支持 OpenAI、Anthropic Claude、Google Gemini 多协议双向转换网关。
- 响应头闸门 (Header Gate) 流式无感故障转移机制与熔断自愈保护。
- 基于 React 19 + TypeScript + Vite + Tailwind CSS v4 + shadcn/ui 的内置 Web 控制台，支持概览看板、中转站健康探测、路由候选链调序、实时日志流与配置在线安全保存。
- 原生跨平台 CLI 命令行工具（支持前台 `serve`、实时看板 `status`、日志流跟踪 `logs`、配置工具 `config` 与环境体检 `doctor`）。
- 原生跨平台桌面 GUI 控制台（基于 EUI-NEO 与 OpenGL 硬件加速）。
- 环境变量占位符解析与密钥防泄漏持久化保障。
- 跨平台二进制分发：支持 Linux (x86_64)、macOS (Apple Silicon)、Windows (x86_64)，Linux 产物自动适配系统标准动态链接器与 GUI 运行时动态依赖库。
