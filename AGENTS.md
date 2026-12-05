# AGENTS.md — literouter 项目 Agent 操作指南

本文件是任何 AI Agent（如 Claude, Pi, Codex, Cursor 等）在进入本仓库执行任务时的**最高优先级开发规范与操作守则**。在进行任何代码修改、构建或测试前，请务必完整阅读并严格遵守。

---

## 1. 项目定位与工程结构

`literouter` 是一个基于 C++23 和 `mcpp` 构建的本地 AI 中转站聚合器（API Relay Aggregator）。它对外提供单一的本地 OpenAI 兼容端点（`http://127.0.0.1:8787/v1`），对内将请求分发至多个中转站，支持模型重命名、优先级故障转移、熔断、SSE 流式透传以及遥测统计。

工程采用 `mcpp` 虚拟工作区（Virtual Workspace），划分为三个子成员（core、cli、tray）加一个随二进制内嵌的前端：

```text
literouter/
├── mcpp.toml                   # 虚拟工作区总清单，锁定工具链与第三方依赖
├── AGENTS.md                   # 【当前文件】Agent 操作指南；CLAUDE.md 是指向它的符号链接
├── README.md                   # 中文项目总览（默认）
├── README_en.md                # 英文项目总览
├── CHANGELOG.md                # ⚠️ 改动会触发自动发版，见规则 7
├── scripts/                    # 构建与校验脚本（check_config_docs.py 等）
├── docs/                       # 专题技术与使用文档
│   ├── zh/                     # 中文详细文档（configuration, routing-failover, protocols-api 等）
│   ├── en/                     # 英文详细文档
│   └── release-notes/          # ⚠️ 新增文件会触发自动发版，见规则 7
├── core/                       # 核心库：literouter.core（C++23 静态库模块）
│   ├── src/literouter_core.cppm# 唯一对外公开接口（契约层）
│   ├── src/*.cpp               # 内部实现单元（未导出第三方依赖），分工见下表
│   └── tests/                  # 测试套件（test_*.cpp，每文件编译成一个独立二进制）
│       └── lr_test_check.h     # 断言宏与 EnvGuard；命名为 .h 以免被当作测试构建
├── cli/                        # 命令行前端：literouter 可执行文件 (CLI11)
│   ├── src/                    # cli_main.cpp 及各类 cli_cmd_*.cpp
│   └── tests/                  # CLI 侧的纯函数单测（同 core/tests 的形态）
└── desktop/                    # 桌面应用（HuxerUI 原生窗口 + 托盘 + 进程内网关）
    ├── src/app.cppm            # 传输层：HTTP 客户端、页面状态、托盘与窗口生命周期
    ├── src/console.cppm        # 各页面与对话框的 UI 组合
    ├── src/console_logic.hpp   # 纯逻辑（可无显示测试）：模型、草稿、筛选、参数解析
    ├── src/autostart.hpp       # 用户级登录自启入口（只写用户目录，从不自注册）
    ├── src/main.cpp            # 唯一入口：configureDesktop → RunApplication
    └── tests/                  # test_console.cpp + 真实窗口/托盘 E2E 脚本
```

> ⚠️ 产品**只有一个 GUI**：`desktop`。旧 React 控制台（`web/`）与 eui-neo 托盘（`tray/`）已在功能对齐后删除，`/ui/` 路由与 `server.web_ui` 字段一并移除。不要重新引入浏览器界面或第二套托盘实现。

`core` 的实现单元分工：

| 单元 | 职责 |
|---|---|
| `lr_proxy.cpp` | 监听与路由注册、入站协议识别、响应头闸门、遥测环形缓冲、Admin API |
| `lr_protocol.cpp` | 四种协议的请求/响应双向转换与 `StreamProtocolAdapter` |
| `lr_router.cpp` | `candidatesFor()` 候选链推导与熔断器状态机（纯决策层，不持有 socket） |
| `lr_upstream.cpp` | 单次 `upstreamPost()` / `probeProvider()`、上游连接池（每线程每中转站一条，缓冲与流式共用），不含路由逻辑 |
| `lr_config.cpp` | `ConfigStore` 加载与原子保存、路径解析、`validate()` |
| `lr_json.cpp` | 配置与遥测的 JSON 编解码 |
| `lr_i18n.cpp` | C++ 侧 en/zh 字典（CLI 使用） |
| `lr_util.cpp` | 字符串、格式化、URL 拆分等小工具 |

### 1.1 请求生命周期与多协议网关

一次请求穿过四层，读懂这条链路才能安全改动 `core`：

```text
客户端 ──▶ lr_proxy.cpp ──▶ lr_router.cpp ──▶ lr_protocol.cpp ──▶ lr_upstream.cpp ──▶ 上游
            识别入站协议      推导候选链         仅在协议不一致时转换      单次 HTTP 调用
            响应头闸门        熔断器判定
```

**入站协议由请求路径决定**（`lr_proxy.cpp` 中的 `ingress_protocol` 判定，约 726 行起）：

| 入站路径 | `ingress_protocol` |
|---|---|
| `/v1/chat/completions`、`/v1/completions` | `openai` |
| `/v1/messages` | `anthropic` |
| `/v1beta/models/{model}:generateContent`（及 `streamGenerateContent`） | `gemini` |
| `/v1/responses` | `openai_responses` |

**出站协议**来自 `ProviderConfig::protocol`。报文同形时走 `same_protocol` 分支，不做协议转换、优先保留原始字节；路由/校验仍解析请求、流式使用有界队列，不是全链路零解析/拷贝。不同时才经双向适配器转换。

> ⚠️ Gemini 把模型名嵌在 URL path 而非请求体里。直通分支下做模型重命名时，Gemini 必须改 path，其余协议改 body。
>
> ⚠️ **是否转换要按「报文形态」判断，不能按协议名比较**（`wireShapeOf()`，`lr_protocol.cpp`）。有多个协议名共享同一种报文：`azure` 就是 OpenAI 的 JSON（只是路径/鉴权不同），`vertex` 就是 Gemini 的 JSON。用名字比较会把未转换的报文体发给读不懂它的中转站。新增出口协议时，先决定它属于哪种形态，再决定要不要写适配器。

---

## 2. 绝对不可违反的硬性规则 (Non-Negotiable Invariants)

以下规则是构建稳定性与架构纯洁性的基石，任何 Agent **均不得以任何理由破坏**：

### 规则 1：公开契约层严格受控 (`literouter_core.cppm`)
- `core/src/literouter_core.cppm` 是外界使用 `core` 的**唯一入口与契约定义**。
- **不得直接向外暴露任何第三方库类型**（包括 `httplib::*` 和 `nlohmann::json`）。所有第三方类型必须停留在 `core/src/*.cpp` 实现单元中。
- 未经明确的用户需求或架构升级指令，不要随意修改或删除公共函数签名。

### 规则 2：CLI 严禁创建 `src/main.cpp`
- 在 `cli` 的 `mcpp.toml` 中，已显式声明了 `[targets.*]` 目标文件（即 `cli_main.cpp`）。
- **千万不要在该目录下创建或重命名出 `src/main.cpp`**！`mcpp` 构建系统会自动推断 `src/main.cpp` 为另一个隐式二进制目标，从而引发符号重复和构建崩溃。
- `desktop/src/main.cpp` 是 desktop 清单显式声明的既有合法入口（`[targets.literouter-desktop] main = "src/main.cpp"`），不属于此禁令；不要误删。它同时是**唯一**的翻译单元入口，`desktop` 的其它逻辑必须留在 `console_logic.hpp` 这类头文件里——新增 `.cpp` 需要额外的链接配置。

### 规则 3：头文件包含与模块导入顺序
- 在所有消费 `literouter.core` 的编译单元中，必须遵循固定顺序：
  1. 先引入所有第三方 C/C++ 传统头文件（如 `#include <CLI/CLI.hpp>`）；
  2. 然后再导入 C++23 核心模块：`import literouter.core;`。
- `literouter.core` 已经导出了标准库（`export import std;`），因此消费代码无需重复导入 `std`。

### 规则 4：密钥持久化安全 (Secret Preservation)
- 配置文件中的 `api_key` 允许使用环境变量引用（如 `${OPENAI_API_KEY}`、`$RELAY_KEY` 或 `${VAR:-fallback}`）。
- 密钥**仅在实际发起网络请求瞬间调用 `resolveSecret()` 解析展开**。
- **绝对禁止将已解析的真实明文密钥写回配置文件**！`ConfigStore::save()` 和序列化函数必须保留原始占位符。

### 规则 5：流式故障转移的“响应头闸门 (Header Gate)”
- 流式请求（SSE）一旦向客户端下发了第一个字节或 HTTP 响应头，该请求生命周期即进入“已提交”状态，**此时绝对不能触发 failover 切换下一个中转站**（否则客户端会接收到两个混杂拼合的回答流）。
- 故障转移仅能在“首包响应头到达前”发生（如连接超时、连接拒绝、429、5xx）。

### 规则 6：多任务/并发 Agent 构建隔离
- `mcpp` 会在项目的 `target/` 目录下放置编译锁和对象缓存。
- 若有多个 Agent 正在并发修改/构建，**切勿直接在工作区根目录下并发执行构建**。应将代码复制到独立的沙盒（例如 `/tmp/lr-sandbox`）中进行编译与单测，验证全绿后再复制回本工程目录。

### 规则 7：产品发布与 API 分发是两件事
- `.github/workflows/release.yml` 会为每个人运行的本地单用户网关构建并发布 Linux、macOS、Windows 二进制；可通过 `workflow_dispatch` 指定版本手动触发，也可由 `CHANGELOG.md` 或 `docs/release-notes/**.md` 的 main 分支提交触发。
- 这里的 Release 是软件产品分发，不是 API 分发。不得因此恢复 `clients[]`、按账户密钥、权限组、配额账本或每日预算。
- `CHANGELOG.md` 与 `docs/release-notes/` 会触发真实发布；未经用户明确要求发布版本，不要修改这两处。常规功能与修复说明写在提交信息里即可。
- 常规的功能与修复说明写在提交信息里即可。

### 规则 8：用户可见字符串必须补齐对应字典
- 本项目存在**两套彼此独立**的 i18n 实现，共三份字典：
  1. **CLI**：使用 C++ 侧的 `literouter::i18n::tr()`，中文字典是 `core/src/lr_i18n.cpp` 的 `kZhTranslations`（英文即源码里的原文，无需单独字典）；
  2. **桌面控制台**：`desktop/src/console_logic.hpp` 里的 `Label{en, zh}` 成对出现，由 `tr(Label, bool use_chinese)` 取值，两边都要写。
- **缺失翻译会静默回退英文原文**（`lr_i18n.cpp` 中 `tr()` 直接 `return text;`），既不报错也不构建失败，只会在界面上露出一句英文。
- 因此新增任何用户可见字符串，都必须同步补上对应字典条目；改动桌面文案时 `Label` 的 `en` 与 `zh` 两个字段都要填。`desktop/tests/test_console.cpp` 有一组「每个可见标签都有中文列」的守护测试。

---

## 3. 标准命令与操作速查

所有命令在项目根目录执行：

### 3.1 构建命令
```bash
# 全局全量构建 (core + cli + tray)
mcpp build --workspace

# 独立构建某个成员
mcpp build -p core
mcpp build -p cli
```

### 3.2 运行测试

`mcpp` 把各成员 `tests/**/*.cpp` 中每个文件编译成一个独立二进制，以退出码判定成败，因此没有外部测试框架。

```bash
# 运行 core 全部测试套件（必须全部 PASS）
mcpp test -p core

# 只列出套件名，不构建不运行
mcpp test -p core --list

# 只跑单个套件（位置参数即模式匹配，调试时优先用这个）
mcpp test -p core test_proxy

# test_proxy 会绑定真实端口并起线程，慢机器上可放宽超时（默认 300 秒）
mcpp test -p core test_proxy --timeout 600

# CLI 侧的单测（纯函数，秒级）
mcpp test -p cli
```

当前套件：

- `core/tests/`：`test_media`、`test_config`、`test_i18n`、`test_json_api`、`test_malformed`、`test_protocol`、`test_proxy`、`test_router`、`test_secrets`、`test_tls`、`test_util`、`test_auth`、`test_gates`；
- 新增的 `test_upstream` / `test_management` 覆盖重定向凭据边界、无效地址、动态端口、完整状态读取和 inline 协议探测，必须一起运行。
- `cli/tests/`：`test_ui`。

`cli/tests/` 的用例只覆盖**不需要服务端**的部分——表格与 `KeyValue` 渲染、ANSI 剥离、东亚宽度计算、`baseUrlOf` / `describeApiKey` / `tr()` 这类纯函数。断言宏复用 `core/tests/lr_test_check.h`（`cli/mcpp.toml` 的 `include_dirs` 把 `../core/tests` 加了进来），不另存一份。

`desktop/tests/` 分两层：

```bash
# 纯逻辑单测（无显示，秒级）
mcpp test -p desktop

# 真实窗口 + 托盘生命周期（需要 X 显示；脚本自己起私有 Xwayland 与私有 D-Bus）
DISPLAY=:0 python3 desktop/tests/tray_lifecycle.py <literouter-desktop 路径>
DISPLAY=:1 python3 desktop/tests/ui_e2e.py <literouter-desktop 路径> --shots /tmp/lr-shots
```

`tray_lifecycle.py` 断言的是打包后才暴露的那类问题：`--port 0` 记录内核分配的真实端口、托盘注册、`--quiet` 隐藏启动、激活图标显示窗口、**关窗只隐藏且网关继续服务**、托盘退出停网关并删 pid 文件、无托盘会话关窗即退出。
`ui_e2e.py` 用一个模拟管理 API 驱动真实窗口，逐页验证概览/中转站/路由/日志/插件/设置与配置回写。两者都只用临时配置、独立端口和模拟上游。

### 3.3 运行 CLI
```bash
# 查看帮助
mcpp run -p cli -- --help

# 环境体检
mcpp run -p cli -- doctor

# 指定端口启动前台代理
mcpp run -p cli -- serve --port 8787

# 查看当前运行中实例的状态
mcpp run -p cli -- status

# 以 JSON 格式输出状态
mcpp run -p cli -- status --json

# 管理命令示例
mcpp run -p cli -- providers list
mcpp run -p cli -- routes list
mcpp run -p cli -- config validate

# 对比同一模型在各中转站的延迟与花费（会真的发请求、真的花钱）
mcpp run -p cli -- bench --model gpt-4o --runs 3

# 把保存好的请求体重放给策略首选站或指定站
mcpp run -p cli -- replay --file request.json --show
```

### 3.5 开发期常用环境变量

完整清单见 `docs/{zh,en}/environment.md`，以下是改代码时最常用的几个：

| 环境变量 | 用途 |
|---|---|
| `LITEROUTER_CONFIG` | 指向临时配置文件，**避免污染真实 `~/.config/literouter/config.json`**，测试套件正是靠它隔离 |
| `LITEROUTER_STATE_DIR` | 指向状态目录（`server.persist_telemetry` 开启时其中的 `telemetry-<port>.json` 保存计数器与请求日志，`literouter-<port>.pid` 记录当前监听者） |
| `LITEROUTER_CA_BUNDLE` | 指定上游 HTTPS 校验用的 CA 包；上游报"证书被拒"时先查这个 |
| `LITEROUTER_LANG` | 强制 CLI 语言，验证 i18n 时用（见规则 8） |

### 3.6 编辑器：clangd 必须用 mcpp 自带的那一份

C++ 模块的 `std.pcm` 与编译器构建**严格绑定**，系统 clangd 会以 `ast_file_different_branch` 拒绝加载。必须指向 mcpp 工具链内的 clangd 并开启模块支持：

```jsonc
{
  "clangd.path": "<mcpp registry>/data/xpkgs/xim-x-llvm-tools/22.1.8/bin/clangd",
  "clangd.arguments": ["--experimental-modules-support"]
}
```

`compile_commands.json` 由 `mcpp build` 生成（也可用 `mcpp build --configure-only` 只生成不编译），它与 `.vscode/` 均已被 gitignore，需各自在本地配置。

---

## 4. 编码规范与实现指引

### 4.1 C++23 特性与代码风格
- 编译器标准：Clang `llvm@22.1.8`，开启 `-std=c++23` 与 libc++。
- 命名规范：
  - 类与结构体：`PascalCase`（如 `ProxyServer`, `AppConfig`）
  - 函数与方法：`camelCase`（如 `resolveSecret()`, `boundPort()`）
  - 常量：`kCamelCase`（如 `kVersion`, `kAdminPrefix`）
  - 成员变量：带下划线后缀 `name_`, `config_`
- 错误处理：
  - 优先使用 C++23 的 `std::expected<T, std::string>` 表示可能失败的操作，不要使用大范围 C++ 异常穿透。
  - 对于网络通信和状态抓取，返回带有 `bool reachable` 和 `std::string error` 的轻量结构体（如 `AdminStatus`）。
- 内存与生命周期：
  - 坚持 RAII 原则，严禁裸 `new`/`delete`。使用 `std::unique_ptr` 管理 Pimpl 实现（如 `ProxyServer::Impl`）。
- 本工具链特有的两条禁用项：
  - **不要使用 `std::jthread` / `<stop_token>`**：这份 libc++ 把 `stop_token` 的辅助符号导出在链接器匹配不到的 ABI 标签下，会以 `undefined hidden symbol … atomic_unique_lock::__set_locked_bit` 链接失败。统一改用 `std::thread` + `std::atomic<bool>` + `std::condition_variable`。
  - **`std::regex` 用的是 ECMAScript 语法**，内联标志 `(?i)` 不生效；需要忽略大小写时传构造参数 `std::regex_constants::icase`。

### 4.2 结构化绑定避坑
- 遍历 `nlohmann::json` 对象时，不要使用跨模块的结构化绑定（`for (auto [k, v] : obj.items())` 在 clang modules 下会缺少 `std::tuple_size` 特化）。
- 请始终使用显式迭代器：
  ```cpp
  for (auto it = obj.begin(); it != obj.end(); ++it) {
      const std::string& key = it.key();
      const auto& val = it.value();
  }
  ```

### 4.3 单元测试开发准则 (`core/tests/`)
- 核心测试位于 `core/tests/test_*.cpp`。
- 每个测试文件必须包含头文件 `#include "lr_test_check.h"`。
- 使用统一的断言宏：
  - `LR_GROUP("分组描述")`：输出测试子分组；
  - `LR_CHECK(expr)`：通用真值断言；
  - `LR_CHECK_EQ(actual, expected)`：相等断言，在失败时会自动打印期望值与实际值；
  - `LR_SUMMARY("测试名")`：返回退出码（0 表示成功，1 表示有失败）。
- 涉及环境变量修改的测试，必须使用 `lr_test::EnvGuard guard("VAR_NAME");`，确保无论测试成功或失败，环境变量均能被自动还原，不影响其他测试。
- **流式请求的记账是异步的**：服务端 `finish()` 可能晚于客户端读完 body。断言前必须轮询（参考 `test_proxy.cpp` 里的 `waitForRequests`），不要写完就读。
- 新增测试分组时用 `LR_CHECK_MSG` 带上失败时的实际值，不要只写裸 `LR_CHECK`。
- `test_config.cpp` 含一组“逐字段比对 JSON 读取器默认值 vs 契约默认值”的守护测试。新增带默认值的字段后它必须仍然通过——历史上 `connect_timeout_sec` 就因契约写 5、读取器写 15 而漂移过。
- `test_proxy.cpp` 第 21 组是 **no-field-lies**：跑真实流量后断言控制台展示的每个字段都确实有人写入。**改控制台字段时请扩这一组**（它自己抓出过 `logFailover` 条目缺耗时/上游模型）。

### 4.4 构建陷阱：契约变更后可能拿到陈旧产物
- 改动 `literouter_core.cppm`（结构体字段、函数签名）后，`mcpp` 的**增量构建偶尔会给出陈旧产物**，症状是莫名其妙的测试失败（例如某个分组计数异常）。
- 遇到这种情况**先怀疑构建，再怀疑代码**：删掉该 member 的 `target/` 后重编（或 `mcpp build -p <member> --cache=off`，该参数会清空构建目录），再跑一次测试。
- 编辑器侧的同类问题见 §3.6：clangd 必须用 mcpp 自带那份，否则 `std.pcm` 会以 `ast_file_different_branch` 被拒绝。

---

## 5. 常见任务实战指南

### 任务 A：在 Core 中新增配置字段

一个配置字段要真正可用，扇面横跨 core、CLI 与桌面控制台。只改 core 的话字段能存能读，但两处界面都看不到它——这是最容易漏的一类改动。完整清单如下：

**Core（必做）**
1. `core/src/literouter_core.cppm`：在 `ServerConfig` / `ProviderConfig` / `RouteConfig` 中添加**带默认值**的字段，并补一行注释说明它的取值含义；
2. `core/src/lr_json.cpp`：同步序列化与反序列化（缺失时必须回落到默认值，旧配置文件不能因此加载失败）；
3. `core/src/lr_config.cpp`：按需补 `validate()` 规则，路径写成 `providers[2].base_url` 这种可定位形式；
4. `core/tests/test_config.cpp`：补默认值断言与 round-trip 单测。

**前端（凡是用户需要看见或修改的字段，都要做）**

5. `desktop/src/console_logic.hpp`：在 `PageData` / `Setting` 里带上该字段，并在 `settingsFrom()` 的 `settings` 列表里加一行（`Setting{key,label,group,kind,value,minimum,maximum,choices,hint}`，`kind` 决定控件是开关、分段还是文本框），`label` 与 `hint` 用 `Label{en, zh}` 双语；
6. `desktop/src/console.cppm`：若该字段需要独立控件或影响页面布局；
7. `cli/src/cli_cmd_serve.cpp`：若该字段需要命令行开关覆盖；
8. `docs/{zh,en}/configuration.md`：样例 JSON 与字段表都要补——`scripts/check_config_docs.py` 会逐字段比对，漏写 CI 直接红。

**若字段影响服务端行为**

10. `core/src/lr_proxy.cpp`：实现实际行为；
11. `core/tests/test_proxy.cpp`：补行为断言。

最后执行 `mcpp test -p core` 与 `mcpp build --workspace` 确认全绿。

### 任务 B：在 CLI 中增加一个新的子命令
1. 在 `cli/src/` 下创建 `cli_cmd_<name>.cpp`；
2. 包含头文件与上下文声明：
   ```cpp
   #include <CLI/CLI.hpp>
   #include "cli_context.hpp"
   #include "cli_ui.hpp"
   import literouter.core;
   ```
3. 实现子命令注册函数 `void register_<name>(CLI::App &app, Context &ctx);`；
4. 在 `cli_context.hpp` 中声明该函数；
5. 在 `cli/src/cli_main.cpp` 中调用注册函数；
6. 运行 `mcpp run -p cli -- <name> --help` 验证命令注册与选项解析。

### 任务 C：修改桌面控制台（`desktop/`）
1. 界面基于 **HuxerUI**（`import huxerui;`）开发。`src/app.cppm` 是传输层与页面状态，`src/console.cppm` 是 UI 组合，纯逻辑一律放 `src/console_logic.hpp` 以便无显示测试；
2. **一个进程**同时持有网关（`literouter::ProxyServer`）、窗口和托盘图标。不要拆成两个进程：那样每个平台都要自己写 `posix_spawn`/`CreateProcessW`、`kill`/`GenerateConsoleCtrlEvent`、`waitpid`/`WaitForSingleObject`；
3. 数据只来自本机管理 API（`/__literouter/*`）与 `/v1/models`，走 HuxerUI 自带 HTTP 客户端（GLib TLS + 系统 CA）。**明文密钥只在进程内存里**，不落盘、不进日志。配置视图依赖 `GET /__literouter/config` 的脱敏规则，全量回写通过 `PUT /__literouter/config`（空密钥保留服务端原值，`api_key_clear: true` 清空）；新增管理端点时同步更新 `docs/{zh,en}/protocols-api.md`；
4. 不要给 `/__literouter/*` 添加 CORS 头（请求日志含提示词）；
5. 改完跑 `mcpp test -p desktop` 与 `desktop/tests/ui_e2e.py`；涉及窗口/托盘生命周期的改动还要跑 `desktop/tests/tray_lifecycle.py`。

**几条硬约定（都是踩过的坑）**

- **服务端写入器对处于默认值的字段不写**（`headers` / `protocol` / `price_*` / `note` 等），界面因此会读到缺失键。`console_logic.hpp` 的读取函数一律用 `value("key", fallback)` 或 `?? []` / `?? {}` 防御，不要假设键存在。
- **组合函数里的参数必须拥有自己的 `std::string`**。曾用 `std::string_view` 接临时串，界面渲染时读到的已经是释放后的内存。
- **这套工具链的 X11 路径上 `OnSubmitted` 到不了**，所以任何「按回车提交」的输入都不可靠：文本框一律走草稿 + 显式保存按钮（`SettingDrafts` / `saveDrafts`），开关与分段按钮则即时保存。
- **关窗不等于停网关**：`WindowHandle::OnCloseRequest` 在有托盘时返回 `true` 并隐藏窗口；没有托盘时必须返回 `false`，否则会留下一个既无窗口又无图标的进程。
- `PUT` 的请求体不要重复包一层 `config`：`putBody()` 已经做过提升。

**用真实窗口验证桌面界面**

排查渲染问题时直接驱动 X11 比截图猜坐标可靠。脚本自己起私有 Xwayland，**不要动用户自己的桌面会话**：

```bash
nohup google-chrome-stable --headless=new --remote-debugging-port=9222 \
  --user-data-dir=/tmp/lr-chrome --no-first-run --no-default-browser-check \
  --disable-gpu about:blank &
```

`desktop/tests/ui_e2e.py` 已经封装好了这件事：`start_display()` 起私有 Xwayland，`X11(display).click/type/key` 用 `libX11`/`libXtst` 派发真实事件，`screenshot`/`frame_mean` 抓**应用窗口**（不是根窗口——无合成器的私有 Xwayland 上根窗口会留着过期像素，这是曾经误判"界面没变"的原因），`Mock()` 提供模拟管理 API，`navigate()`/`press()` 对点击做最多 3 次重试。

新增页面或改动控件坐标时，扩展这个脚本而不是另写一个。⚠️ `desktop` 的产物是**编译期**生成的（HuxerUI rules 转换源码），改完源码必须 `mcpp build -p desktop` 才会生效。

### 任务 E：新增或修改一种上游协议

先读 §1.1 弄清入站/出站协议的判定与直通分支，再动手。改动集中在 `core/src/lr_protocol.cpp`，需要成对补齐：

1. `resolveChatPath()` / `resolveModelsPath()`：该协议的上游路径推导；
2. **请求方向** `adaptXToChat()`：把入站请求归一成 OpenAI Chat Completion；
3. **响应方向** `adaptChatToX()`：把 OpenAI 响应转回该协议的形态。两个方向必须同时存在，否则非流式路径会一头通一头断；
4. `StreamProtocolAdapter::Impl`：流式增量转换（同协议时保持零转换透传）；
5. 若新增的是**入站**协议，还要在 `lr_proxy.cpp` 注册路由并扩展 `ingress_protocol` 判定；
6. `core/tests/test_protocol.cpp` 补 round-trip 断言，`core/tests/test_proxy.cpp` 的 14 号分组补入站与直通断言。

> ⚠️ 两处易错：Gemini 的模型名在 URL path 里（见 §1.1 的警示）；流式转换是有状态的，不能假设一个 chunk 恰好是一个完整 SSE 事件。

---

## 6. CI 会卡住的地方

`.github/workflows/ci.yml` 在 Linux / macOS / Windows 三平台跑同一套流程。本地自查时优先覆盖以下几处——它们是最常见的 CI 失败原因：

1. **桌面成员构建**：`mcpp build -p desktop` 是独立一步。它链接 `core`，也拉 HuxerUI 的图形闭包，冷缓存下最慢；失败时先看是图形依赖还是自身代码。
2. **CLI 冒烟**：`--version` → `config init --force` → `config validate` 三连。注意 `--force` 会覆写配置文件，所以本地跑之前先设好 `LITEROUTER_CONFIG`。
3. **配置文档校验**：仅 Linux，`scripts/check_config_docs.py` 会把 `docs/{zh,en}/configuration.md` 的样例 JSON 与字段表同 `config init` / `serve --print-config` 的真实输出逐字段比对（字段缺失、多出字段、默认值不符都会失败）。**新增或改名任何配置字段后，必须同步文档**，否则 CI 直接红——这是上一轮 `log_capacity` 文档写 400、代码是 200 之类漂移的专用护栏。

`release.yml` 是独立的产品发布流水线；CI 只负责构建与测试。`core` 与 `cli` 不链接任何图形库，`desktop` 是唯一拉图形依赖的成员——这条边界由 `Dockerfile` 只构建 `-p core -p cli` 体现，改动时不要破坏。

---

## 7. 提交信息规范

严格遵循 Conventional Commits，scope 可多值逗号分隔，与仓库现有历史保持一致：

```text
feat(desktop): host the gateway in-process and hide the window on close
fix(desktop): lift the nested config object in PUT bodies
test(desktop): drive the real window through the admin API
refactor(core,cli): retire the embedded web console and its config field
docs: replace the browser console with the native desktop console
ci: build the desktop member and drop the Node toolchain
```

常用 type：`feat` / `fix` / `docs` / `test` / `ci` / `chore` / `refactor`。常用 scope：`core` / `cli` / `desktop` / `build` / `release` / `test`。描述用英文小写祈使句，不加句号。

---

## 8. 完成定义 (Definition of Done - DoD)

任何 Agent 在声称任务完成或提交代码前，必须对照以下清单进行自查：

- [ ] `mcpp test -p core` 执行无误，全部测试套件通过（0 failures）；
- [ ] 涉及 `cli/src/cli_ui.cpp`、`cli/src/cli_core.cpp` 或 `cli/tests/` 的，`mcpp test -p cli` 全部通过；
- [ ] 涉及 `desktop/src` 的，`mcpp test -p desktop` 全部通过，且 `desktop/tests/ui_e2e.py` 跑通（改窗口/托盘生命周期的还要跑 `tray_lifecycle.py`）；
- [ ] `mcpp build --workspace` 执行无误，全工作区无 warning、无 error；
- [ ] 涉及 CLI 修改的，手动运行一次对应子命令确认控制台输出无乱码、对齐正常；
- [ ] 涉及配置变动的，确认环境变量密钥引用未被意外展开成明文；
- [ ] 涉及新增配置字段的，CLI / 桌面控制台 / 文档均已同步，见任务 A 的完整清单；
- [ ] 涉及新增用户可见字符串的，C++ 字典与桌面 `Label{en, zh}` 均已补齐（规则 8）；
- [ ] 涉及 `core` 或 `cli` 改动的，确认它们仍然不链接任何图形库；
- [ ] 未擅自改动 `CHANGELOG.md` 或 `docs/release-notes/`（规则 7）；
- [ ] 未在 CLI 中新增隐式 `src/main.cpp`，未遗留临时测试垃圾文件（desktop 的既有显式入口保留）；
- [ ] 提交信息符合第 7 节的 Conventional Commits 规范；
- [ ] 保持代码风格整洁，保留所有既有注释和文档。

## 9. 个人自用约束

`literouter` 是**单用户个人聚合器**：只保留一个 `server.api_key` 作为访问凭据，同时用于模型接口与管理接口。不存在客户端账户、按账户的密钥、权限模型（模型/中转站组）、配额账本与每日预算——这些属于已移除的 API 分发功能，**不要重新引入**：

- 不要新增 `clients[]` 之类的账户或按账户密钥结构，也不要在鉴权之上叠加权限过滤。鉴权就是 `authorized()` 对 `server.api_key` 的一次比较。
- 不要为配额、用量账本或每日预算引入持久化文件（`clients-config-*.json`、`.json.lock` 等）与统计维度。
- 配置里出现 `clients` / `client_keys` / `providers[].groups` 一律视为旧版遗留：加载时由 schema 迁移丢弃并记录一条说明，而不是报错。

其余约束：

- 管理 API 不返回明文密钥，也不能暴露 `${VAR:-fallback}` 中的默认凭据；回写空密钥时保留原始引用。
- TLS 默认关闭，证书与私钥成对配置，监听变更重启生效；管理客户端保持证书及主机名验证。
