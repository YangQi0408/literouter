# 插件

`literouter plugin list` 显示钩子失败次数，并区分加载错误与禁用状态。计数属于当前加载实例，重新加载后归零。桌面控制台可点击「刷新状态」读取诊断信息，不重新加载插件。

`model-map` 参数编辑器支持对未保存规则「预览映射」，覆盖精确名称、正则、捕获替换、链式映射与环路（最多 16 步）。预览遵循市场固定版本；本地改写过的插件代码可能表现不同。预览在桌面控制台本地按固定规则计算，不发送推理请求。

OAuth 插件显示本地凭据状态。「本地凭据可用」不代表已验证上游接受该令牌。过期但可刷新的令牌在下次使用时尝试刷新；没有刷新凭据的过期令牌需重新登录。读取状态不会刷新或暴露令牌。

literouter 的插件设计参考 [Magpie](https://github.com/yetone/magpie)：区分网关中间件与上游 Provider，并将「已安装」与「发现」分开。中间件支持 Magpie 的 `magpie.middleware` / `magpie.gateway` 清单入口和常用钩子，但不是完整的 Magpie/OpenCode 插件兼容层。

## 插件市场

打开 **插件 → 发现**，可按名称搜索、按类型筛选、查看版本和源码，再确认安装。目录由 literouter 维护并随程序内置，不是 Magpie 市场的实时镜像。当前包括 [Magpie 社区](https://github.com/magpie-community/plugins) 的 `model-map`、`system-prompt`、`word-guard`、`think-tags` 和 `param-override`，以及支持嵌入资源的构建自带的 `codex-subscription`（实验性）、`context-compactor` 和 `example-provider`（开发示例）。自带插件可离线安装，订阅授权和模型调用需要联网。

社区脚本仅在确认安装时由服务端通过 HTTPS 下载，固定到指定 Git 提交并校验 SHA-256。市场不接受任意 URL、不运行 npm 安装脚本，也不会自动更新或覆盖同名插件。新插件安装后默认禁用，可到「已安装」配置参数并启用。网关仍只支持单用户，不兼容 Magpie 或 OpenCode 的订阅 Provider ABI。

```bash
literouter plugin market
literouter plugin install model-map
```

这两个命令使用运行中代理的市场目录；请指定与代理相同的配置文件。

## 开发与分享插件

从仓库中的示例开始：要改写请求或响应，参考 [alias.middleware.js](../../examples/plugins/alias.middleware.js)；要接入非标准聊天 API，参考 [example-provider](../../examples/plugins/example-provider/)，其中 `literouter.json` 声明入口和中转站预设，`index.mjs` 实现模型列表、请求编码、响应解码和流式转换。上游已支持 literouter 内置协议时，日常自用直接配置中转站即可，不必为它另写一个协议插件。

1. 在自己的仓库保存 `literouter.json`、JavaScript ES 模块、README 和许可证。README 写明所需版本、如何取得凭据、支持哪些接口、模型如何发现，以及哪些行为用真实服务验证过。用包内相对路径导入，不能依赖 Node.js 或 Bun API。
2. 运行 `literouter plugin add ./my-provider --id my-provider`，再对使用同一份配置的运行中代理执行 `literouter plugin reload`。安装默认禁用，审查源码后启用；Provider 插件启用后到 **中转站 → 从插件添加** 选预设。
3. 用本地模拟上游验证模型发现、普通响应、SSE 和错误处理，再按服务商支持的方式做真实测试。插件 `options` 是普通配置，不要放 API Key 或订阅令牌；普通 API Key 由 literouter 的中转站配置管理，OAuth 令牌由宿主托管。脚本不能直接访问凭据、网络或文件。
4. 可以直接发布带版本号的源码包，其他用户解压后安装。希望进入「发现」页，可向 [literouter](https://github.com/YangQi0408/literouter) 提交 PR，附固定版本的源码、许可证、中文和英文说明及验证结果。当前市场随 literouter 构建发布，不会自动抓取用户仓库，也没有自助上架入口。

Magpie 的做法可参考 [社区源码 `packages/`](https://github.com/magpie-community/plugins/tree/main/packages)、[市场清单 `registry.json`](https://github.com/magpie-community/plugins/blob/main/registry.json) 和 [发布分支 `dist`](https://github.com/magpie-community/plugins/tree/dist)：源码与市场索引分开，安装包发布到 npm 和 `dist`（后者带 SHA-512 校验）。Magpie 也会搜索 npm 和带 `magpie-plugin` topic 的独立 GitHub 仓库，列表不全来自一个仓库。这里参考的是开发、审核与发布流程，不是 Magpie 的插件运行接口。

## 供应商授权与管理操作

从 [OAuth Provider 示例](../../examples/plugins/example-oauth-provider/) 开始。示例使用保留的 `.test` 域名，不是可直接使用的供应商。服务商需要允许第三方客户端注册 OAuth 公共客户端，并支持授权码流程、PKCE S256 和 Bearer 令牌。`login` 声明包含：

| 字段 | 用途 |
|---|---|
| `type` | 固定为 `oauth2_pkce`。 |
| `authorize_url`、`token_url` | 服务商的固定 HTTPS 授权和令牌端点。 |
| `client_id`、`scope` | 已注册的公共客户端 ID 和申请的权限；`scope` 可省略。不支持客户端密钥。 |
| `redirect_uri` | 已注册的 HTTP 回环回调地址，包含端口和路径。授权后用户粘贴完整回调 URL；literouter 不监听此端口。 |
| `base_url`、`chat_path` | 固定的 HTTPS 上游及聊天路径。所有 `providers` 预设都必须使用该 `base_url`，`encode` 返回的路径必须等于 `chat_path`。可另声明根级 `models_path` 探测模型列表。 |

安装、启用后，在原生插件行点 **登录** 或 **重新登录**。登录对话框显示授权地址，并提供「复制地址」；在外部浏览器完成授权后，把回调 URL 粘回对话框并点 **完成**。授权前核对授权页、令牌接口和接收凭据的上游地址。完成登录后在 **中转站 → 从插件添加** 选预设，保留上游地址，不填自定义密钥或请求头。每个插件保存一份内存凭据；服务商返回刷新令牌时，宿主在访问令牌将过期时刷新。更改登录声明、禁用或卸载插件、停止代理都会使该凭据失效。取消登录时点 **取消登录**，不会写入凭据。

插件可在 `ui` 中声明 `actions`，每项包含 `key`、`label`、`method`（`GET` 或 `POST`）、固定相对 `path` 及可选的 `results`（顶层字段的 `key` 和 `label`）。原生插件行会为每项声明显示按钮；按钮不会发送表单参数，`POST` 先把按钮切换为 **确认**，再发送空 JSON 对象。宿主仅展示声明的数字或布尔字段，不返回原始上游正文。路径不允许查询参数、转义或跳转，管理界面输入与插件脚本都不能替换操作目的地。这套接口不实现 WorkBuddy 私有授权、设备登录、客户端伪装或账号池。

## Codex 订阅登录（实验性）

`codex-subscription` 由 literouter 直接完成浏览器 OAuth 授权、按需刷新令牌、模型探测和 Responses 请求。**不需要安装 CLIProxyAPI、Magpie、Codex CLI 或其他网关。**

1. 安装并启用 `codex-subscription`。没有嵌入市场资源的构建可用 CLI 安装 `plugins-market/codex-subscription` 目录。
2. 在插件页点 **登录** 或 **重新登录**；原生登录对话框会显示并允许复制授权地址。在外部浏览器授权后，将地址栏中的完整 `http://localhost:1455/auth/callback?...` 网址粘回对话框，再点 **完成**。literouter 不监听该回调端口，即使浏览器显示页面无法打开，也可以使用地址栏中的网址。不要把该网址分享给别人。要中止当前授权，在对话框里点 **取消登录**。
3. 在 **中转站 → 从插件添加** 选择 Codex / ChatGPT Subscription。保留固定的上游地址，不填 API Key 或自定义请求头。保存后发现并选择实际可用的模型。

订阅令牌只保存在 literouter 进程内，重启后需重新授权。JavaScript 插件、管理接口和配置文件都不会收到令牌。登录不会自动发起推理或修改路由；模型工具调用仅转发给客户端，不在网关执行。

**参考与验证范围：** 插件结构参考 Magpie；OAuth / PKCE 和 Responses 请求参考 [Pi 1.6.1](https://github.com/earendil-works/pi)、[OpenCode `e1d864a`](https://github.com/anomalyco/opencode/blob/e1d864a24dec1507160e430597eae53487358c21/packages/core/src/plugin/provider/openai.ts) 和 [CLIProxyAPI `dbe641f`](https://github.com/router-for-me/CLIProxyAPI/blob/dbe641f286a489ecb39e3c041c554371e6add864/internal/runtime/executor/codex_executor_stream.go)；模型目录请求参考 [Magpie `3cc0813`](https://github.com/yetone/magpie/blob/3cc08138e8bd591cd9f3b1966677d58864f13825/internal/provider/codex_models.go)。这些工具只作源码参考，不是运行依赖。**开发时没有可用的订阅账号，测试使用模拟令牌和 Responses 事件，未验证真实账号登录、模型列表或推理。** 订阅接口并非公共 OpenAI API，可能随上游变化。

## 上下文压缩（内置中间件）

`context-compactor` 统计请求里的模型回复轮次，超过预算时把较早的对话压成一条摘要消息再发往上游，用来绕开上游的「单会话轮次上限」错误。它不调用模型，也不联网：摘要由被丢弃消息的片段拼接而成，属于有损但不改写原文的确定性压缩。

| 选项 | 默认 | 含义 |
|---|---|---|
| `max_turns` | 40 | 助手轮次超过该值才压缩。 |
| `keep_recent` | 8 | 原样保留的最近消息条数。 |
| `digest_chars` | 160 | 摘要中每条消息的字符上限。 |
| `digest_budget` | 12000 | 整段摘要的字符总上限。 |

四种入站报文都支持：OpenAI/Anthropic 的 `messages`、Responses 的 `input`、Gemini 的 `contents`。system/developer 指令与最近 `keep_recent` 条消息保持原样；`tool_calls` 与其结果不会被切开。带 `previous_response_id` 的 Responses 请求不改写，因为历史保存在上游，改写会脱离原来的链。

插件是**摘录模式**：免费、即时，但会丢失文件路径和工具输出。literouter 另有**服务端模型摘要模式**（`server.compact_after_turns` 加 `server.compaction_model`），会额外调用一次模型写事实摘要，把这些细节保留下来；超时自动回退到摘录，额外调用的 token 与花费计入摘要中转站。见[配置文档](configuration.md)。

启用后在 **插件 → 已安装** 配置参数。压缩是全局的：所有走该网关的会话都按同一套预算处理，不按会话分别计数。

## JavaScript 插件

Linux、macOS 和 Windows 使用同一套 Magpie 风格的 ES 模块接口。QuickJS-ng 随程序构建，不需要额外安装 Node.js、Bun 或 QuickJS。CLI 可安装 UTF-8 编码的本地 `.js` / `.mjs` 文件或插件目录。安装不会执行脚本，也不会覆盖同 ID 的插件，请审查源码后手动启用。

运行 `literouter plugin add <路径>` 选取单个脚本或解压后的插件目录。安装后插件会立即出现在列表中，无需重新加载。只上传 JavaScript 和根目录的插件清单；每个文件最多 512 KiB，整个插件最多 128 个文件及 4 MiB。不支持直接安装压缩包、npm 包名或远程地址。

```bash
literouter plugin add ./examples/plugins/alias.middleware.js
# 在另一个终端运行 literouter serve；与下列命令使用同一份配置
literouter plugin reload
literouter plugin options alias '{"mapping":{"fast":"gpt-4o"}}'
literouter plugin on alias
literouter plugin list
literouter plugin off alias
literouter plugin remove alias
```

在 **插件 → 已安装** 点垃圾桶并确认，即可删除安装文件和插件设置。若还有启用的中转站引用它，先禁用这些中转站并应用配置。卸载不会删除中转站或路由，也不会从市场下架插件。删除 `codex-subscription` 会清除本进程中的订阅凭据。

插件位于配置文件同级的 `plugins/<id>/`。在「已安装」点参数按钮可编辑插件的 `options`，也可使用 `literouter plugin options <id> '<JSON 对象>'`。加载变更对新请求生效；执行中的请求保留原插件版本。包入口来自 `literouter.json` 的 `entry`，或 Magpie 包 `package.json` 的 `magpie.middleware` / `magpie.gateway`；支持包内相对 ES 模块导入，不支持 CommonJS、Node/Bun API 或直接安装 npm/GitHub 地址。可用 `plugin add <本地包目录>` 安装社区中间件，例如 `@magpie-community/middleware-model-map` 的源码目录；这不是对整个 Magpie/OpenCode 插件生态的兼容承诺。

### 配置表单与页面面板

插件可在 `literouter.json` 中声明 `ui`。下面用映射插件举例：

```json
{
  "ui": {
    "title": { "en": "Model map", "zh": "模型映射" },
    "page": true,
    "panels": ["routes"],
    "fields": [
      { "key": "mapping", "type": "string-map", "label": { "en": "Model mappings", "zh": "模型映射" } },
      { "key": "keep_upstream_name", "type": "boolean", "label": "Keep upstream name" }
    ]
  }
}
```

`page: true` 在插件管理内打开独立配置页；不设置则使用对话框。面板插槽可选 `routes`（路由）、`providers`（中转站）和 `settings`（设置），只在插件启用且加载成功时显示。字段支持 `text`、`number`、`boolean` 和 `string-map`。`title` 与 `label` 可用纯文本，或含 `en` 和可选 `zh` 的对象。表单、面板与高级 JSON 都写入同一份参数；未声明的字段仍可通过 JSON 编辑，不要在参数里保存密钥。控制台自行渲染界面，不执行插件提供的脚本，也不允许插件替换内置页面。

**什么时候用 `model-map`？** 固定模型别名、通配符映射和按中转站故障转移，优先用 literouter 内置路由。`model-map` 适合迁移旧客户端名：例如在选路前把 `legacy-coder` 改成已有路由 `coding`，响应中仍返回 `legacy-coder`（除非开启保留上游名）。它支持正则映射，但不会把别名自动加到 `/v1/models`；希望客户端能发现别名时，用内置路由。literouter 为未改动的 `model-map` 内置了表单和路由面板。

| 导出 | 行为 |
|---|---|
| `onRequest(body, ctx)` | 鉴权后、选路前处理客户端原协议 JSON。返回对象替换正文，或调用 `ctx.reject(status, message)` 拒绝请求。 |
| `onProvider(body, ctx)` | 每次尝试前处理正文；不会改动已选模型或流式模式，改写不带到下一个尝试。 |
| `onResponse(body, ctx)` | 转换成客户端协议后的缓冲 JSON；返回对象可替换。 |
| `onEvent(event, ctx)` | 处理输出 SSE 中的 JSON 对象；返回对象替换，`null` 丢弃，`undefined` 原样保留。可导出 `events` 数组按事件名过滤。 |
| `strategies` | `name: (pool, seats, options) => order` 或含 `order` 的对象。配置 `插件 ID/策略名` 后，在同一故障转移层内返回完整的 **0 起始**索引排列。 |
| `onUsage(row, options)` | 从有界后台队列接收状态、耗时和 token 等元数据，不接收正文。队列满时丢弃。 |

`ctx` 提供 `protocol`（`chat`、`responses`、`anthropic`、`gemini`）、`model`、`path`、`stream`、`options`、请求内共享的 `state`；发往上游后可有 `provider`，响应时可有 `status` 或 `event`。网关钩子失败或超时会保留原数据；插件生效的聊天请求绕过应答缓存。插件没有文件、网络、进程或环境变量 API，也不会收到鉴权头；脚本仍能读取发给钩子的提示词和返回内容，**只启用可信插件**。

### JavaScript Provider

插件可在 `literouter.json` 的 `providers` 数组里声明一个或多个中转站预设。每项包含 `id`、`base_url`，以及可选的 `name`、`models`、`supports_stream`。预设不能声明密钥、请求头或覆盖协议名。启用插件后，运行 `literouter provider add --from-plugin <插件 ID> --preset <预设 ID>` 选择预设，再检查地址、填写凭据并保存；启用插件本身不会自动添加中转站。

也可以通过 CLI 添加。下面假设代理已用同一份配置启动，且 `127.0.0.1:9000` 上有符合 [示例](../../examples/plugins/example-provider/) 报文约定的服务：

```bash
literouter plugin add ./examples/plugins/example-provider
literouter plugin reload
literouter plugin on example-provider
literouter providers add my-demo --from-plugin example-provider/demo
```

`--from-plugin` 从运行中的代理读取预设，仍把结果写入普通配置文件。用控制台的配置重载应用改动，或重启代理。可用 `--base-url`、`--name` 或 `--model` 覆盖预设；需要密钥时用 `--key-env` 或 `--key-stdin`。手动配置也可继续选用 `plugin:js-example-provider`。

Provider 钩子的第一个参数包含 `request_id`、`kind`、`ingress_protocol`、`model`、`stream`、`provider`、`upstream_model` 和 `chat_path`：

| 导出 | 输入与返回值 |
|---|---|
| `encode(ctx)` | 必须实现。接收已设为上游模型的 OpenAI Chat `body`，返回 `{path: "/generate", body: {...}}`。路径必须指向已配置的上游。 |
| `decode(ctx)` | 必须实现。接收上游成功响应的 `status` 和 JSON `body`，返回 OpenAI Chat completion 对象；代理再转成客户端所用协议。 |
| `stream(ctx)` | 支持流式转发时必须实现。接收 SSE 的 `event`、`data` 字符串、上次保存的 `state`（若有）和 `eof`。返回 `null`，或包含可选 `chunk`（OpenAI Chat chunk）与 `state`（传给下一事件的 JSON 值）的对象。正常结束时代理发送终止标记；转换失败会中断已提交的流，不切换上游。 |
| `models(provider, ctx)` | 可选。返回模型 ID 数组供管理探测，`provider.provider` 是中转站 ID，`provider.model_ids` 是已配置的模型。也可以在清单里声明 `models_path`，用于探测 OpenAI 形态的模型列表。 |

插件协议适用于聊天请求，包括从 Responses、Anthropic、Gemini 转换的聊天请求，不适用于 Embeddings、旧版 `/v1/completions`、音频或图片。HTTP 请求仍由 literouter 发出，沿用熔断和流式闸门。CLI 直连探测、`bench` 和 `replay` 不执行插件。Codex 订阅插件通过专用 `codexRequest` 钩子调整 Responses 请求；通用 OAuth 插件使用上述声明。两者都不向 JavaScript 提供令牌。
