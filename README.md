# gale

<p align="center">
  <strong>基于 C++23 与 mcpp 构建的本地高性能 AI 中转站聚合器与多协议网关</strong><br>
  单本地端点 · 故障转移 · 响应头闸门 · 熔断恢复 · 同形报文透传 · 环境变量密钥 · 无头 CLI 与原生桌面控制台
</p>

<p align="center">
  <a href="README_en.md">English</a> | <strong>简体中文</strong>
</p>

---

## 界面预览

| 概览（实时遥测与流量趋势） | 中转站管理 |
|---|---|
| ![Gale Overview](docs/assets/overview.png) | ![Gale Providers](docs/assets/providers.png) |

| 插件市场（动态索引、国内镜像与在线更新） |
|---|
| ![Gale Plugins](docs/assets/plugins.png) |

---

## 什么是 gale？

`gale` 是一个面向个人开发者的本地 AI 网关。它对外提供统一的本地端点（默认 `http://127.0.0.1:8787`），对内根据你配置的策略将请求分发至各个上游模型中转站与官方 API。它是单用户工具：同一把 `server.api_key` 保护模型与管理接口，不提供账户、权限组或配额分发。

将支持自定义 API 地址、且协议匹配的 AI 客户端、编程扩展或 Python/Node.js SDK 指向 `gale`，即可集中配置模型别名、候选上游、限流与故障转移策略。具体客户端和厂商扩展仍需按场景验证；价格来自你填写的价目表，不会自动获取官方账单。

```text
┌──────────────┐        ┌──────────────────────────────────────────────┐        ┌─────────────────────┐
│ 客户端        │  ───▶  │  gale :8787                            │  ───▶  │ 中转站 A (优先/官方) │
│ (Cursor/     │  ◀───  │                                              │  ◀───  │                     │
│  Claude/     │        │  多协议适配 · 响应头闸门 · 熔断自愈保护        │        ├─────────────────────┤
│  OpenAI SDK) │        │  流式转发 · 模型价目表 · 请求遥测           │  ───▶  │ 中转站 B (低价/备用) │
└──────────────┘        └──────────────────────────────────────────────┘  ◀───  └─────────────────────┘
```

---

## 🚀 安装

`gale` 有两种形态，先选一种再装：

| 形态 | 适合谁 | 长什么样 |
|---|---|---|
| **桌面应用** | 日常自己用 | 双击图标 → 自动起网关 + 打开原生控制台窗口 → 驻留系统托盘 |
| **命令行网关** | 服务器 / 脚本 / 容器 | `gale serve` 前台运行，供 systemd、Docker 或其他程序调用 |

两者共用同一份配置和同一套核心，装哪个都不影响另一个。

### 方式 1：桌面应用（推荐给个人用户）

去 [GitHub Releases](https://github.com/gale-labs/gale/releases) 下载对应平台的文件：

| 平台 | 下载 | 怎么用 |
|---|---|---|
| **macOS** (Apple Silicon，14+) | `gale-<版本>-macos-arm64-app.zip` | 解压，把 `gale.app` 拖进「应用程序」；因未做 Apple 公证，首次打开前在终端执行 `xattr -dr com.apple.quarantine /Applications/gale.app` 即可双击运行 |
| **Windows** (x86_64) | `gale-<版本>-windows-x86_64-setup.exe` | 运行安装程序（若出现 SmartScreen 提示，点「更多信息 → 仍要运行」），安装后从开始菜单启动 |
| **Linux** (x86_64) | `gale-<版本>-linux-x86_64.tar.gz` | 一键安装：`curl -fsSL https://raw.githubusercontent.com/gale-labs/gale/main/scripts/install.sh \| bash -s -- --prefix ~/.local`，或解压后运行 `gale-desktop` |

启动后，网关在**同一进程内**起跑，控制台就是应用自己的原生窗口，图标同时进入系统托盘。默认监听 `http://127.0.0.1:8787`；端口 `0` 与 HTTPS 使用实际端口及协议。**不需要浏览器**，也不再有网页界面。

**关掉窗口不等于关掉网关**：窗口只是隐藏，网关继续服务（客户端不会断）。要真正停止，用托盘菜单的 **退出**。

Linux 发布包的 `gale-desktop` 是启动器，使用 `lib/desktop/` 下配套的加载器与共享库；请保留整个解压目录，不要只拷贝一个可执行文件。托盘图标需要 StatusNotifierWatcher（KDE，或 GNOME AppIndicator 扩展/支持托盘的面板）；没有托盘时关窗即退出进程。CLI 仍是独立可执行文件，不链接任何图形库，要求 glibc 2.38+。macOS 签名与公证是两件事，项目不把 ad-hoc/Developer ID 签名宣称为已公证。

`v0.8.3` 基于 Material Design 3 原生桌面控制台，内置 Ed25519 签名 + GitHub SLSA 构建证明校验的自更新引擎（支持 `every`/`stable`/`daily` 通道、自定义镜像前缀与 504 回退）、一键「国内镜像」（jsDelivr）、以及由 [`gale-labs/gale-plugins`](https://github.com/gale-labs/gale-plugins) 驱动的动态插件市场与按插件粒度自动更新，并将仓库与更新/插件源统一迁移至 `gale-labs` 组织。详见 [v0.8.3](docs/release-notes/v0.8.3.md)，验证步骤见[构建和打包手册](scripts/README.md)。

托盘菜单只有两项：

- **显示窗口** — 把控制台窗口调回前台
- **退出** — 停止网关并退出进程

> **首次运行**会在默认路径生成配置模板，无需手动创建。
>
> **如果网关已经在跑**（比如你自己开了一个 `gale serve`），用 `--port` 指向它即可连上，桌面应用只做客户端、退出时**不会**停掉那个不是它启动的网关。

#### 设为开机自启（可选，默认关闭）

桌面应用**不会**自己注册启动项。需要时显式执行：

```bash
gale-desktop --autostart         # 添加登录自启，然后继续运行
gale-desktop --no-autostart      # 移除
gale-desktop --autostart-status  # 只查询
```

登录自启会加上 `--quiet`，只启动网关与托盘、不弹窗口；需要界面时点托盘 **显示窗口**。
手动启动默认显示窗口，关窗只是隐藏、中转继续跑。自启项会保存实际配置和状态目录的绝对路径，
也支持 `--config 路径 --state-dir 路径` 指定；无需注册系统服务。

它只写**用户级**位置，你可以手工删除、无需管理员权限：

| 平台 | 位置 |
|---|---|
| Linux | `~/.config/autostart/gale.desktop` |
| macOS | `~/Library/LaunchAgents/io.github.gale-labs.gale.plist` |
| Windows | `%APPDATA%\Microsoft\Windows\Start Menu\Programs\Startup\gale.lnk` |

**不写系统服务、不改 PATH、不开防火墙、不动注册表 Run 键。**

### 方式 2：命令行安装脚本（Linux / macOS）

适合服务器或习惯命令行的用户。脚本安装的是 `gale` CLI：

```bash
# 装到 /usr/local/bin（需要 sudo）
curl -fsSL https://raw.githubusercontent.com/gale-labs/gale/main/scripts/install.sh | bash

# 装到当前用户目录，不需要 root
curl -fsSL https://raw.githubusercontent.com/gale-labs/gale/main/scripts/install.sh | bash -s -- --prefix ~/.local

# 同时注册为 systemd 系统服务（Linux）
curl -fsSL https://raw.githubusercontent.com/gale-labs/gale/main/scripts/install.sh | sudo bash -s -- --service -y

# 卸载（保留配置与遥测数据）
curl -fsSL https://raw.githubusercontent.com/gale-labs/gale/main/scripts/install.sh | sudo bash -s -- --uninstall
```

**支持平台**：Linux x86_64、macOS Apple Silicon。Intel Mac 会被明确拒绝（提示用 Rosetta 或自行编译）。

> ⚠️ 脚本**不安装**桌面应用。想两者都要，用方式 1 装应用 + 方式 2 装 CLI。

### 方式 3：Windows 命令行安装（PowerShell）

```powershell
# 装到 %LOCALAPPDATA%\gale
& ([scriptblock]::Create((irm https://raw.githubusercontent.com/gale-labs/gale/main/scripts/install-windows.ps1)))

# 同时注册为计划任务（登录自启）
& ([scriptblock]::Create((irm https://raw.githubusercontent.com/gale-labs/gale/main/scripts/install-windows.ps1))) -Service
```

如果你已经装了桌面应用，`--service` 这条路径仍然独立可用——它适合「不要托盘、开机就跑」的场景。

### 方式 4：Docker / Docker Compose

```bash
# 官方镜像，发布时由 CI 打包，秒级完成
docker pull ghcr.io/gale-labs/gale:latest

# 一行命令拉起（端口绑回环，配置与状态持久化）
docker compose up -d
```

> 镜像用当次发布的 Linux 二进制构建，不需要本地编译。若改用 `docker compose build` 从源码构建，需要下载完整 LLVM 工具链，冷构建约 12 分钟。

### 方式 5：从源码编译

```bash
# 全部构建：core 库 + CLI + 桌面应用
mcpp build --workspace --release

# 只要无界面的部分（快得多，不拉图形依赖）
mcpp build -p core -p cli --release
```

> 桌面应用依赖 HuxerUI，会连带编译 GLFW、OpenGL、freetype、libpng、glib 一整套图形库，冷缓存下需要几分钟。只跑网关的话用第二条命令——`core` 与 `cli` 不链接任何图形库。

构建产物位置：

```text
target/<平台三元组>/<构建哈希>/bin/cli/gale                # 命令行
target/<平台三元组>/<构建哈希>/bin/desktop/gale-desktop  # 桌面应用
```

---

## ⚡ 3 步极速上手

### 第 1 步：启动网关

**装了桌面应用**：双击图标即可。网关会在同一进程内启动，控制台窗口直接打开，图标进入托盘——直接跳到第 2 步。

**装的命令行版本**：
```bash
gale serve
```
> 服务将在 `http://127.0.0.1:8787` 启动监听。如果是首次运行，它会自动在默认路径创建配置模板（Linux/macOS 为 `~/.config/gale/config.json`，Windows 为 `%APPDATA%\gale\config.json`）。

### 第 2 步：在桌面控制台里配置中转站

装了桌面应用，控制台窗口已经开着。只用 CLI 的话，配置可以全部用命令完成（见本节末尾）。

在原生控制台中，你可以：
- ➕ **界面化增删中转站**：输入上游名称、Base URL、API Key（支持环境变量占位符 `${KEY}`）、协议类型（OpenAI / Anthropic / Gemini / Azure / Vertex / Bedrock / Ollama）；
- 💰 **配置计费与模型定价**：可设定全局默认输入/输出单价，更支持**为每个模型单独指定单价**；
- 🔄 **管理路由与映射**：指定请求模型（如 `gpt-4o`）优先使用哪个站，并在失败时自动切到备用站；
- 🩺 **一键连通性探测**：即时测试各个上游中转站的连通性与可用模型。

> 💡 *偏好命令行的用户也可以完全通过 CLI 完成配置：`gale providers add <id> --base-url <url> --key-env <VAR>`。*

Token 数以 `K/M/B/T` 简写（`B` 为十亿）。在总览、模型表、中转站指标或日志中，悬停或键盘聚焦带点状下划线的数字即可查看总计、输入与输出的千分位完整值；点击可固定展开，手机上点按查看。每行的复制按钮提供不带逗号的整数。按 Esc、关闭按钮或点击外部收起浮层；键盘可用 Tab 或下方向键进入浮层操作。

### 第 3 步：发送测试请求
```bash
curl http://127.0.0.1:8787/v1/chat/completions \
  -H "Content-Type: application/json" \
  -d '{"model":"gpt-4o","messages":[{"role":"user","content":"Hello!"}]}'
```
看到模型应答，说明网关已成功调度并完成了中转！

---

## 🔌 常用客户端与 AI 工具接入指南

下表是支持自定义地址时的接入参考，不是所有客户端版本均通过实测的保证。设置了 `server.api_key` 时必须填写它；只有本地访问密钥为空时才可填任意占位符。

| 客户端 / 工具 | 端点类型 | Base URL / 接口地址 | API Key 说明 |
|---|---|---|---|
| **Cursor** | OpenAI 兼容 | `http://127.0.0.1:8787/v1` | 填任意字符或 `server.api_key` |
| **VS Code (Continue)** | OpenAI / Anthropic | `http://127.0.0.1:8787/v1` | 填任意字符或 `server.api_key` |
| **VS Code (Cline / Roo Code)** | OpenAI Compatible | `http://127.0.0.1:8787/v1` | 填任意字符或 `server.api_key` |
| **支持自定义地址的 Anthropic SDK / 工具** | 原生 Anthropic | `http://127.0.0.1:8787` | `/v1/messages`；依客户端支持配置 |
| **NextChat / Chatbox** | OpenAI 兼容 | `http://127.0.0.1:8787` | 填任意字符或 `server.api_key` |
| **沉浸式翻译 / Cherry Studio** | OpenAI 兼容 | `http://127.0.0.1:8787/v1` | 填任意字符或 `server.api_key` |
| **Python / Node.js SDK** | OpenAI 官方库 | `http://127.0.0.1:8787/v1` | 参见下文代码示例 |

### Python OpenAI SDK 示例
```python
from openai import OpenAI

client = OpenAI(
    base_url="http://127.0.0.1:8787/v1",
    api_key="none",  # 若 server.api_key 为空则可填任意非空字符串
)

response = client.chat.completions.create(
    model="gpt-4o",
    messages=[{"role": "user", "content": "你好！"}],
    stream=True,
)
for chunk in response:
    print(chunk.choices[0].delta.content or "", end="")
```

### Continue (VS Code 扩展) `config.yaml` 示例
```yaml
models:
  - name: GPT-4o
    provider: openai
    model: gpt-4o
    apiBase: http://127.0.0.1:8787/v1
    apiKey: none
  - name: Claude 3.5 Sonnet
    provider: anthropic
    model: claude-3-5-sonnet
    apiBase: http://127.0.0.1:8787
    apiKey: none
```

---

## 💰 灵活计费与按模型价格管理

在大模型调用中，不同中转站、同一中转站下的不同模型（如 `gpt-4o` 与 `gpt-4o-mini`，或 `claude-3-5-sonnet` 与 `claude-3-5-haiku`）价格往往差异极大。

`gale` 提供了细粒度的**全局兜底定价**与**特定模型独立定价**机制：
- **全局默认单价**：在中转站上配置 `price_in_per_million` 与 `price_out_per_million`，作为该中转站所有模型的基准单价；
- **按模型单独定价 (`model_prices`)**：可为该站下的特定模型单独设置输入/输出单价；未单独配置的模型自动回退到全局默认单价；
- **最便宜路由策略 (`routing_policy: "cheapest"`)**：根据当前模型在各候选中转站的已配置单价排序，不自动获取账单；会话亲和优先。
- **平均分流策略 (`routing_policy: "round_robin"`)**：平级中转站轮换首选；显式配置的同站模型回退链保持连续。`providers[].models` 仅是目录，不会隐式更换模型。
- **可视化设置**：在桌面应用的「中转站」页为模型填写单价，结合上游报告的用量查看费用估算；未上报/未填价的部分不计入。

---

## 🛡️ 核心特性深析

- 🛡️ **响应头闸门 (Header Gate)**：向客户端提交响应前发生超时、网络故障、429 或可重试 5xx 时尝试后续候选；一旦响应开始下发，不再切换上游，避免拼接两个回答。
- 🔄 **多协议网关与同形报文透传**：**入站**支持 OpenAI、Claude Messages、Google Gemini 与 OpenAI Responses；**出口**支持 `openai`、`azure`、`anthropic`、`gemini`、`vertex`、`bedrock`、`ollama`、`openai_responses`。同报文形态不做协议转换，但路由/校验仍解析请求、SSE 使用有界队列；不是全链路零解析或零拷贝。
- 🧠 **本地应答缓存**：对**非流式**请求提供本地精准匹配缓存（TTL + LRU 淘汰），命中直接从内存秒返，不消耗上游 token，真金白银省钱。
- 🚦 **中转站侧频控与熔断保护**：支持每中转站设置在途并发上限与 RPM 限制。达到上限的节点自动跳过尝试下一个，避免打崩上游；连续失败自动熔断并在冷却后探针探测自愈。
- 🔐 **密钥引用与脱敏**：支持 `${OPENAI_API_KEY}` 引用，保存保留原始引用，管理接口隐藏已保存的专用凭据。允许用户直接保存明文密钥，因此不承诺所有配置/日志“零泄露”。上游重定向默认拒绝，请填写最终 Base URL。
- 💻 **双前端协同**：
  - **CLI 命令行**：支持前台运行、`tail -f` 风格实时日志跟踪、状态看板与环境体检 (`doctor`)；
  - **桌面控制台**：基于 HuxerUI 的原生窗口，概览、中转站、路由、日志、插件与设置全在其中；进程内直连网关，不经浏览器。

---

## 🛠️ 常用 CLI 命令速查

```bash
gale serve                 # 启动前台网关代理服务（默认端口 8787）
gale status                # 查看当前网关状态与健康看板
gale logs -f               # 实时跟踪请求日志（类似 tail -f）
gale doctor                # 运行环境、网络连通性与配置深度体检
gale models                # 查看聚合后对外提供的所有模型与路由拓扑
gale providers list        # 列出所有已配置的上游中转站
gale providers add <id>    # 添加新中转站（支持 --model-price 等参数）
gale routes add <model>    # 配置显式模型路由与候选链路
gale bench --model gpt-4o  # 对比各中转站在同一模型上的真实延迟与费用
gale config validate       # 深度校验配置文件的正确性与安全性
```

### 桌面应用（托盘版）

`desktop/` 是 **gale 的桌面形态**：双击打开 → 网关在**同一进程内**启动 →
原生控制台窗口出现 → 程序驻留系统托盘。界面是 C++ 直接绘制的窗口，不是网页。

```bash
mcpp build -p desktop
./target/*/*/bin/desktop/gale-desktop
```

托盘菜单只有 **显示窗口** 与 **退出** 两项。关窗只是隐藏，网关继续服务；
**退出**才停止网关并结束进程——与旧版托盘的停机语义一致。

**自启动是可选的，且默认不写入。** 需要时显式执行 `gale-desktop --autostart`，
它只写**用户级**位置（Linux `~/.config/autostart`、macOS `~/Library/LaunchAgents`、
Windows 启动文件夹），可手工删除、无需提权，不碰系统服务：

```bash
gale-desktop --autostart         # 添加登录自启，然后继续运行
gale-desktop --no-autostart      # 移除，然后继续运行
gale-desktop --autostart-status  # 只查询状态
```

> 想要**无界面常驻**（开机即起、不依赖登录会话），那是 CLI 的显式选项：
> `install.sh --service`（Linux）或 `install-windows.ps1 -Service`（Windows）。
> 两条路径互相独立。

细节、跨平台实现与限制见 [`desktop/README.md`](desktop/README.md)。

---

## 📚 详细专题文档导航

| 专题文档 | 内容概述 |
|---|---|
| 📖 [**配置文件与密钥管理**](docs/zh/configuration.md) | 完整 JSON 字段表、多模型定价、安全占位符语法与热重载 |
| 📦 [**部署与运维指南**](docs/zh/deployment.md) | 一键脚本参数、systemd 系统/用户服务、macOS launchd、Docker 与 Nginx 反代 |
| 🛡️ [**路由与故障转移机制**](docs/zh/routing-failover.md) | 候选链推导、响应头闸门原理、会话粘性、熔断器状态机 |
| 🔄 [**接口与协议规范**](docs/zh/protocols-api.md) | 各种客户端端点、上游协议适配、同协议直通与 Admin API |
| [**插件**](docs/zh/plugins.md) | Magpie 风格的 JavaScript 中间件、Provider 预设与插件管理 |
| 💻 [**命令行工具 (CLI) 手册**](docs/zh/cli.md) | 所有 CLI 子命令参数、实时看板监控与脚本自动化 |
| ⚙️ [**环境变量参考手册**](docs/zh/environment.md) | 系统环境变量完整列表及跨平台路径解析 |

---

## 贡献与源码构建

本项目采用 C++23 与 [mcpp](https://github.com/mcpp-community/mcpp) 构建。虚拟工作区包含三个成员：`core`（库）、`cli`（命令行）、`desktop`（桌面应用）。

```bash
# 全量构建（三者都构建）
mcpp build --workspace

# 只构建无界面部分，跳过图形依赖
mcpp build -p core -p cli

# 运行全套单元测试
mcpp test -p core
mcpp test -p cli
mcpp test -p desktop
```

> `desktop` 依赖 HuxerUI，会连带编译 GLFW / OpenGL / freetype / libpng / glib。只改核心逻辑时用 `-p core -p cli` 能省下几分钟。

## 开源许可

本项目采用 [Apache-2.0 License](LICENSE) 协议开源。
第三方依赖及其许可证详见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)。
