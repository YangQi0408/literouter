# 插件

## JavaScript 插件

Linux、macOS 和 Windows 使用同一套 Magpie 风格的 ES 模块接口。QuickJS-ng 随程序构建，不需要额外安装 Node.js、Bun 或 QuickJS。Web 控制台和 CLI 都可安装 UTF-8 编码的本地 `.js` / `.mjs` 文件或插件目录。安装不会执行脚本，也不会覆盖同 ID 的插件，请审查源码后手动启用。

在 Web 控制台选择 **插件 → 安装插件**，选取单个脚本或解压后的插件目录。安装后插件会立即出现在列表中，无需重新加载。只上传 JavaScript 和根目录的插件清单；每个文件最多 512 KiB，整个插件最多 128 个文件及 4 MiB。不支持直接安装压缩包、npm 包名或远程地址。

```bash
literouter plugin add ./examples/plugins/alias.middleware.js
# 在另一个终端运行 literouter serve；与下列命令使用同一份配置
literouter plugin reload
literouter plugin options alias '{"mapping":{"fast":"gpt-4o"}}'
literouter plugin on alias
literouter plugin list
literouter plugin off alias
```

插件位于配置文件同级的 `plugins/<id>/`。Web 控制台的「插件」页可重新加载、启停和编辑 JSON 参数。加载变更对新请求生效；执行中的请求保留原插件版本。包入口来自 `literouter.json` 的 `entry`，或 Magpie 包 `package.json` 的 `magpie.middleware` / `magpie.gateway`；支持包内相对 ES 模块导入，不支持 CommonJS、Node/Bun API 或直接安装 npm/GitHub 地址。可用 `plugin add <本地包目录>` 安装社区中间件，例如 `@magpie-community/middleware-model-map` 的源码目录；这不是对整个 Magpie/OpenCode 插件生态的兼容承诺。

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

插件可在 `literouter.json` 的 `providers` 数组里声明一个或多个中转站预设。每项包含 `id`、`base_url`，以及可选的 `name`、`models`、`supports_stream`。预设不能声明密钥、请求头或覆盖协议名。启用插件后，到 Web 控制台的「中转站 → 从插件添加」选择预设，检查地址、填写凭据，再保存；启用插件本身不会自动添加中转站。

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

插件协议适用于聊天请求，包括从 Responses、Anthropic、Gemini 转换的聊天请求，不适用于 Embeddings、旧版 `/v1/completions`、音频或图片。HTTP 请求仍由 literouter 向配置中的 `base_url` 发出，沿用密钥、熔断和流式闸门。CLI 直连探测、`bench` 和 `replay` 不执行插件。不包含 Magpie 的订阅、OAuth 登录或 OpenCode Provider ABI。
