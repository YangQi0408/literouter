module;

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#endif

module literouter.core;

import std;

namespace literouter::i18n {

namespace {

const std::unordered_map<std::string_view, const char*> kZhTranslations = {
    {"upstream redirects are disabled; configure the final base_url", "禁止上游重定向；请配置最终 base_url"},
    {"dynamic port discovery needs a config path", "动态端口发现需要配置文件路径"},
    {"multiple running instances use this config; use a fixed port", "多个运行实例使用此配置；请指定固定端口"},
    {"no running instance found for this config's dynamic port", "未找到使用此配置动态端口的运行实例"},
    {"created the initial configuration", "已创建初始配置"},
    {"base_url must have a valid host and port, without embedded credentials", "base_url 必须包含有效主机和端口，且不能嵌入凭据"},
    {"config reload refused; keeping the active config", "拒绝重载配置；继续使用当前配置"},
    {"config changed on disk but failed validation; keeping the active config", "磁盘配置变化但校验失败；继续使用当前配置"},
    {"missing value for desktop path argument", "桌面路径参数缺少值"},
    {"cannot set desktop path environment", "无法设置桌面路径环境变量"},
    {"no StatusNotifierWatcher is running; enable a tray panel or use the CLI gateway", "未运行 StatusNotifierWatcher；请启用托盘面板或使用命令行网关"},
    {"cannot allocate TLS certificate store", "无法分配 TLS 证书存储"},
    {"no dynamic instance found; serve will allocate a port", "未找到动态端口实例；启动时将分配端口"},
    {"cannot initialize upstream client", "无法初始化上游客户端"},
    {"expected a 32-bit integer", "应为 32 位整数"},
    {"prices must be finite numbers", "价格必须是有限数值"},
    {"HTTPS proxy transport is not supported; use an http:// proxy URL (HTTPS upstreams still use CONNECT)", "不支持到代理服务器的 HTTPS 连接；请使用 http:// 代理地址（HTTPS 上游仍通过 CONNECT 隧道访问）"},
    {"values below 1 disable failure-count circuit breaking; Retry-After is still honored", "小于 1 时禁用按失败次数熔断；仍遵守 Retry-After"},
    {"cross-origin management writes are not allowed", "不允许跨源写入管理接口"},
    {"legacy completions require an OpenAI or Azure provider", "传统补全接口需要 OpenAI 或 Azure 中转站"},
    {"configured server.api_key resolves to empty; authentication remains closed", "配置的 server.api_key 解析为空；鉴权将保持拒绝访问"},
    {"PEM certificate chain absolute path for HTTPS", "HTTPS 的 PEM 证书链绝对路径"},
    {"Unencrypted PEM private key absolute path for HTTPS", "HTTPS 的未加密 PEM 私钥绝对路径"},
    {"tls_cert_file and tls_key_file must both be set, or both empty for HTTP", "tls_cert_file 与 tls_key_file 必须同时填写，或同时留空使用 HTTP"},
    {"TLS file must be an existing regular file with an absolute path", "TLS 路径必须是已存在的普通文件绝对路径"},
    {"cannot load the PEM certificate chain", "无法加载 PEM 证书链"},
    {"TLS certificate is expired, not yet valid, or has invalid dates", "TLS 证书已过期、尚未生效或有效期无效"},
    {"cannot load an unencrypted PEM private key matching the certificate", "无法加载与证书匹配的未加密 PEM 私钥"},
    {"cannot initialize HTTPS listener from TLS files", "无法使用 TLS 文件初始化 HTTPS 监听"},
    // Relay-side protection.
    {"relay concurrency and rate limits cannot be negative", "中转站并发与速率限制不可为负数"},
    {"no relay for this model supports streaming", "该模型没有支持流式请求的中转站"},
    // The traffic trend's window.
    {"a trend needs at least two buckets to show a shape", "趋势图至少需要两个桶才能显示出形状"},
    {"(read-only)", "(只读)"},
    // The local response cache.
    {"the entry count cannot be negative", "缓存条目数不可为负数"},
    // Observability.
    {"otlp_endpoint must start with http:// or https://", "otlp_endpoint 必须以 http:// 或 https:// 开头"},
    // The protocols that need more than a base_url and a key.
    {"a Vertex relay needs `project` (and `credentials_file`)",
     "Vertex 中转站需要 `project`（以及 `credentials_file`）"},
    {"credentials_file is not a readable regular file", "credentials_file 不是可读取的普通文件"},
    {"Bedrock signs every request against a region and cannot guess one",
     "Bedrock 的每个请求都要按区域签名，无法自行推断区域"},
    {"invalid plugin protocol name; expected plugin:js-<plugin-id>",
     "插件协议名称无效，应为 plugin:js-<插件 ID>"},
    {"Protocol plugins require the running proxy", "协议插件只能在运行中的代理内使用"},
    {"Plugin protocol is not loaded", "插件协议未加载"},
    {"Plugin model discovery failed", "插件模型发现失败"},
    {"Invalid plugin provider presets", "插件中转站预设无效"},
    {"Provider plugin must export encode and decode", "中转站插件必须导出 encode 和 decode"},
    {"Cannot read provider presets from the running proxy", "无法从运行中的代理读取中转站预设"},
    {"Plugin provider preset is not available; load and enable its plugin first", "中转站预设不可用，请先加载并启用对应插件"},
    {"Specify --base-url or --from-plugin", "请指定 --base-url 或 --from-plugin"},
    {"Use a loaded provider preset (plugin-id/preset-id)", "使用已加载的中转站预设（插件 ID/预设 ID）"},
    {"Manage JavaScript plugins", "管理 JavaScript 插件"},
    {"Install a local JavaScript file or package (disabled)", "安装本地 JavaScript 文件或插件包（默认禁用）"},
    {"Local JavaScript file or package directory", "本地 JavaScript 文件或插件包目录"},
    {"Plugin id", "插件 ID"},
    {"List installed plugins", "列出已安装的插件"},
    {"Reload local plugins", "重新加载本地插件"},
    {"Enable a plugin", "启用插件"},
    {"Disable a plugin", "禁用插件"},
    {"Set a plugin's JSON options", "设置插件的 JSON 参数"},
    {"JSON object", "JSON 对象"},
    {"Plugin options must be a JSON object", "插件参数必须是 JSON 对象"},
    {"Plugin package has no JavaScript entry", "插件包没有 JavaScript 入口"},
    {"Invalid plugin entry point", "插件入口无效"},
    {"Invalid plugin id; use lowercase letters, digits, underscores and hyphens", "插件 ID 无效，只能使用小写字母、数字、下划线和连字符"},
    {"Plugin is already installed", "插件已安装"},
    {"Cannot create plugin directory", "无法创建插件目录"},
    {"Invalid plugin package files or size", "插件包的文件或大小无效"},
    {"Plugin installation requires a config path", "安装插件需要配置文件路径"},
    {"Plugin installation requires a loopback listener or an API key", "安装插件需要回环监听地址或 API 密钥"},
    {"Cannot reserve plugin installation directory", "无法为插件安装预留目录"},
    {"Cannot read plugin directory", "无法读取插件目录"},
    {"Cannot read plugin package", "无法读取插件包"},
    {"Plugin install limit reached", "已达到插件安装数量上限"},
    {"Expected a JSON plugin upload", "插件上传必须使用 JSON"},
    {"Cannot copy plugin package", "无法复制插件包"},
    {"Cannot save plugin settings", "无法保存插件设置"},
    {"Cannot install plugin", "无法安装插件"},
    {"Plugin installed disabled; reload plugins and enable it after reviewing its code", "插件已安装且默认禁用；检查源码后重新加载并启用"},
    {"Plugin operation failed", "插件操作失败"},
    {"HOOK FAILURES", "钩子失败次数"},
    {"DETAIL", "详情"},
    {"load error", "加载错误"},
    {"Sign in to the Codex subscription first", "请先登录 Codex 订阅"},
    {"Codex subscription requires its fixed endpoint and no custom credentials or headers", "Codex 订阅必须使用固定地址，且不接受自定义密钥或请求头"},
    {"Browse the plugin marketplace", "浏览插件市场"},
    {"Install a marketplace plugin (disabled)", "安装市场插件（默认禁用）"},
    {"Cannot download marketplace plugin", "无法从 GitHub 下载插件"},
    {"Marketplace plugin integrity check failed", "插件文件校验失败"},
    {"Unknown marketplace plugin", "插件市场中没有此插件"},
    {"Expected a marketplace plugin ID", "请提供市场插件 ID"},
    {"middleware", "中间件"},
    {"provider", "上游"},
    {"TYPE", "类型"},
    {"VERSION", "版本"},
    {"This build does not include JavaScript plugins", "当前构建不支持 JavaScript 插件"},
    {"Disable the relays that use this plugin first", "请先禁用仍在使用此插件的中转站"},
    {"Unknown plugin", "未知插件"},
    {"Invalid plugin UI manifest", "插件界面声明无效"},
    {"Invalid plugin OAuth manifest", "插件 OAuth 声明无效"},
    {"Invalid plugin callback URL or state", "回调网址与当前登录会话不匹配"},
    {"Invalid plugin OAuth token response", "供应商返回了无效的 OAuth 令牌响应"},
    {"Plugin OAuth token exchange failed", "令牌交换失败"},
    {"OAuth provider requires its declared endpoint and no custom credentials or headers", "请使用声明的中转站地址，不要添加自定义密钥或请求头"},
    {"Sign in to the provider plugin first", "请先登录该供应商"},
    {"Plugin actions require OAuth", "插件操作需要 OAuth"},
    {"Invalid plugin action request", "插件操作请求无效"},
    {"Unknown plugin action", "该插件操作不可用"},
    {"Plugin action failed", "供应商未完成该操作"},
    {"Plugin options do not match the declared fields", "插件参数不符合已声明的字段类型"},
    {"Remove an installed plugin", "删除已安装的插件"},
    {"Plugin removed, but some files could not be cleaned up", "插件已卸载，但部分文件未能清理"},
    {"Cannot remove plugin directory", "无法删除插件目录"},
    {"Expected a JSON plugin removal request", "删除插件需要 JSON 请求"},
    {"Plugin removal requires a loopback listener or an API key", "删除插件需要使用回环监听地址或 API 密钥"},
    {"Invalid plugin settings", "插件设置无效"},
    {"Cannot read plugin settings", "无法读取插件设置"},
    {"Plugin settings are too large", "插件设置过大"},
    {"Plugin entry is empty, unreadable or too large", "插件入口为空、不可读或过大"},
    {"Cannot create JavaScript runtime", "无法创建 JavaScript 运行时"},
    {"Cannot create JavaScript context", "无法创建 JavaScript 上下文"},
    {"Cannot compile JavaScript plugin", "无法编译 JavaScript 插件"},
    {"JavaScript plugin initialization failed", "JavaScript 插件初始化失败"},
    {"Cannot read JavaScript exports", "无法读取 JavaScript 导出"},
    {"PLUGIN", "插件"},
    // The Responses-state strip, which only one wire shape can honour.
    {"only a relay speaking the Responses wire shape (`protocol: openai_responses`) "
     "carries the state this option strips; it has no effect here",
     "只有 `protocol: openai_responses` 的中转站才携带该选项要剥离的状态；在此站无效"},
    {"Strip Responses server-side state (item ids, encrypted reasoning, "
     "previous_response_id) before forwarding",
     "转发前剥离 Responses 的服务端状态（item id、加密思维链、previous_response_id）"},
    // ── Navigation & Shell ──────────────────────────────────────────────────
    {"Test", "测试"},

    // ── Overview & Metrics ──────────────────────────────────────────────────
    {"TOKENS", "Token 数"},
    {"wait", "等待"},
    {"stream", "流式"},
    {"healthy", "正常"},
    {"degraded", "降级"},
    {"open", "熔断"},
    {"unknown", "未知"},

    // ── Providers ───────────────────────────────────────────────────────────
    {"MODELS", "模型"},
    {"REQUESTS", "请求数"},
    {"SUCCESS", "成功数"},
    {"disabled", "已禁用"},
    {"enabled", "已启用"},

    // ── Routes ─────────────────────────────────────────────────────────────
    {"route", "条路由"},
    {"routes", "条路由"},
    {"missing", "中转站不存在"},

    // ── Logs ────────────────────────────────────────────────────────────────
    {"TIME", "时间"},
    {"LEVEL", "级别"},
    {"KIND", "类型"},
    {"STATUS", "状态"},
    {"LATENCY", "延迟"},
    {"MODEL", "模型"},
    {"RELAY", "中转站"},
    {"COST", "花费"},
    {"BEST", "最快"},
    {"MESSAGE", "详细信息"},

    // ── Settings ────────────────────────────────────────────────────────────

    // ── Overlays & Modals ───────────────────────────────────────────────────
    {"BYTES", "流量"},

    // ── CLI & Diagnostics ───────────────────────────────────────────────────
    {"literouter — one local endpoint that fans a request out across your configured relays",
     "literouter — 将本地请求智能分发至多个 AI 中转站的聚合网关"},
    {"Emit machine-readable JSON", "以机器可读的 JSON 格式输出"},
    {"Never emit ANSI colour", "禁用 ANSI 彩色输出"},
    {"Suppress non-essential output", "仅输出必要信息"},
    {"Language (auto, en, zh)", "界面语言 (auto, en, zh)"},
    {"Run the proxy in the foreground", "在前台运行代理服务"},
    {"Query a running instance for its telemetry", "查询正在运行的实例状态与遥测数据"},
    {"List every logical model and the ordered relays that can serve it",
     "列出所有逻辑模型及可提供服务的候选链路"},
    {"Manage relays (edits the config file, no server needed)",
     "管理中转站配置（直接编辑文件，无需运行服务）"},
    {"Manage routes (edits the config file, no server needed)",
     "管理模型路由规则（直接编辑文件，无需运行服务）"},
    {"Inspect and edit the config file", "检查与管理配置文件"},
    {"Diagnose the config and the environment", "诊断配置与运行环境健康状态"},
    {"Read (and optionally follow) the request log", "查看（或持续跟踪）代理请求日志"},
    {"Explain how a model is routed", "解释模型的实际路由顺序"},
    {"Logical model name to inspect", "要查看的逻辑模型名称"},
    {"could not explain route", "无法解释模型路由"},
    {"start the matching literouter instance", "请启动对应配置的 literouter 实例"},
    {"the server returned an invalid route explanation", "服务端返回了无效的路由说明"},
    {"model", "模型"},
    {"routing policy", "路由策略"},
    {"attempt limit", "尝试上限"},
    {"all candidates", "全部候选站"},
    {"no relay can serve this model", "没有中转站可以提供此模型"},
    {"ORDER", "顺序"},
    {"UPSTREAM MODEL", "上游模型"},
    {"WEIGHT", "权重"},
    {"REASON", "排序原因"},
    {"deferred", "延后"},
    {"first choice", "首选"},
    {"failover", "故障转移"},
    {"breaker open; deferred", "熔断中，已延后"},
    {"ordered by measured p95", "按实测 p95 延迟排序"},
    {"ordered by configured price", "按配置价格排序"},
    {"not measured yet", "尚无测量数据"},
    {"unpriced", "未配置价格"},
    {"weighted round-robin selection", "按权重轮询选中"},
    {"declared candidate order", "按配置候选顺序"},
    {"preview does not advance round-robin state or apply conversation affinity",
     "预览不会推进轮询状态，也不包含会话亲和"},
    {"config file", "配置文件"},
    {"validation", "配置校验"},
    {"secret references", "密钥引用"},
    {"enabled relays", "已启用的中转站"},
    {"route table", "路由表"},
    {"listener", "监听服务"},
    {"at least one hop is disabled and will be skipped",
     "至少有一个中继处于禁用状态，将被跳过"},
    {"run `literouter config init` to write the seed",
     "运行 `literouter config init` 写入初始配置"},
    {"run `literouter config validate` to see the warnings",
     "运行 `literouter config validate` 查看警告详情"},
    {"doctor found at least one FAIL", "环境体检发现至少一项失败"},
    {"all checks passed", "所有体检项均通过"},
    {"STATE", "状态"},
    {"AVG", "平均"},
    {"Send a saved request body to one relay", "把保存好的请求体发给指定中转站重放"},
    {"FAILOVER", "故障转移"},
    {"requests", "请求总数"},
    {"avg latency", "平均延迟"},
    {"tokens", "Token 总数"},
    {"bytes out", "下发流量"},
    {"breakers", "熔断器"},
    // ── provider editor, protocol pane ───────────────────────────────────
    {"Vertex project id", "Vertex 项目 ID"},

    // ── CLI option descriptions ─────────────────────────────────────────────
    {"A model id this relay advertises (repeatable)",
     "该中转站对外声明的模型 ID（可重复）"},
    {"Add a relay to the config file",
     "向配置文件添加中转站"},
    {"Add a route, or append hops to an existing one",
     "新增路由，或为已有路由追加候选链路"},
    {"Add the route disabled",
     "新增时先禁用该路由"},
    {"Ask every relay that serves a model the same question",
     "向所有可提供该模型的中转站发送同一个问题"},
    {"Azure: the api-version query; Vertex: the API version segment",
     "Azure：api-version 查询参数；Vertex：API 版本路径段"},
    {"Bedrock STS session token, for temporary credentials",
     "Bedrock STS 会话令牌，用于临时凭证"},
    {"Bedrock SigV4 access key id (a ${VAR} reference is stored as written)",
     "Bedrock SigV4 访问密钥 ID（${VAR} 引用按原样存储）"},
    {"Bedrock SigV4 secret access key",
     "Bedrock SigV4 私密访问密钥"},
    {"Bedrock region (required there), or the Vertex location",
     "Bedrock 区域（该协议必填），或 Vertex 位置"},
    {"Chat completions path (default /chat/completions)",
     "Chat completions 路径（默认 /chat/completions）"},
    {"Destination file; omit or `-` for stdout",
     "目标文件；省略或写 `-` 则输出到标准输出"},
    {"Disable a route",
     "禁用一条路由"},
    {"Do not persist counters and the request log for this run only",
     "仅本次运行不持久化计数器与请求日志"},
    {"Dump the effective config JSON and exit",
     "输出生效后的配置 JSON 并退出"},
    {"Embeddings path (default /embeddings)",
     "Embeddings 路径（默认 /embeddings）"},
    {"Enable a route",
     "启用一条路由"},
    {"Enable the relay (default)",
     "启用该中转站（默认）"},
    {"Extra upstream header, `Name: value` (repeatable)",
     "附加的上游请求头，`名称: 值`（可重复）"},
    {"Free-form note",
     "自由备注"},
    {"Human label (defaults to the id)",
     "显示名称（默认与 id 相同）"},
    {"Include unrouted provider models in pass-through mode",
     "在透传模式下包含未配置路由的中转站模型"},
    {"Input price in dollars per million tokens (0 = unknown)",
     "输入价格，美元/百万 Token（0 表示未知）"},
    {"List configured relays",
     "列出已配置的中转站"},
    {"List the route table",
     "列出路由表"},
    {"Literal API key",
     "直接填写 API 密钥"},
    {"Load a whole config, or merge named entries into the current one",
     "加载整份配置，或把文件中点名的条目合并进当前配置"},
    {"Load and validate, then exit without binding",
     "加载并校验后退出，不绑定端口"},
    {"Lower wins (default 100)",
     "数值越小优先级越高（默认 100）"},
    {"Mark a relay disabled",
     "禁用该中转站"},
    {"Mark a relay enabled",
     "启用该中转站"},
    {"Maximum entries to fetch (default 50)",
     "最多获取的条目数（默认 50）"},
    {"Model price override, `model=in:out` or `model=price` (repeatable)",
     "模型价格覆盖，`model=in:out` 或 `model=price`（可多次指定）"},
    {"Model to ask for (default: the body's own)",
     "请求使用的模型（默认沿用请求体中的）"},
    {"Model to benchmark (required)",
     "要压测的模型（必填）"},
    {"Most requests literouter sends this relay at once; 0 is unlimited",
     "literouter 同时发往该中转站的请求上限；0 表示不限"},
    {"Most requests literouter starts on this relay per minute; 0 is unlimited",
     "literouter 每分钟在该中转站发起的请求上限；0 表示不限"},
    {"Only entries at this level",
     "仅显示该级别的条目"},
    {"Output price in dollars per million tokens (0 = unknown)",
     "输出价格，美元/百万 Token（0 表示未知）"},
    {"Override server.host for this run only",
     "仅本次运行覆盖 server.host"},
    {"Override server.port for this run only",
     "仅本次运行覆盖 server.port"},
    {"Overwrite an existing file",
     "覆盖已存在的文件"},
    {"Path to the config file (default: $LITEROUTER_CONFIG, else ~/.config/literouter/config.json)",
     "配置文件路径（默认取 $LITEROUTER_CONFIG，否则 ~/.config/literouter/config.json）"},
    {"Per-request timeout in seconds (default 120)",
     "单次请求超时秒数（默认 120）"},
    {"Per-request timeout in seconds (default 30)",
     "单次请求超时秒数（默认 30）"},
    {"Per-request timeout in seconds (default: the relay's own)",
     "单次请求超时秒数（默认沿用中转站自身的设置）"},
    {"Persist counters and the request log for this run only",
     "仅本次运行持久化计数器与请求日志"},
    {"Poll every 250ms and print new entries until Ctrl-C",
     "每 250ms 轮询并打印新条目，直到按 Ctrl-C"},
    {"Print the answer body",
     "打印响应正文"},
    {"Print the config file as it is on disk",
     "原样打印磁盘上的配置文件"},
    {"Print the outcome as JSON",
     "以 JSON 格式输出结果"},
    {"Print the resolved config path",
     "打印解析后的配置路径"},
    {"Print the whole config, or write it to a file",
     "打印整份配置，或写入文件"},
    {"Probe relays with GET {base_url}/models",
     "用 GET {base_url}/models 探测中转站"},
    {"Prompt to send (default: a one-word request)",
     "发送的提示词（默认是一个单词的请求）"},
    {"Read one line from stdin",
     "从标准输入读取一行"},
    {"Relay id",
     "中转站 id"},
    {"Relay id (used by routes and logs)",
     "中转站 id（供路由与日志引用）"},
    {"Relay ids to probe (default: every enabled relay)",
     "要探测的中转站 id（默认探测所有已启用的）"},
    {"Relay to send it to (default: the first the policy would try)",
     "发送目标中转站（默认取路由策略的首选）"},
    {"Remove a relay from the config file",
     "从配置文件中删除中转站"},
    {"Remove a route",
     "删除路由"},
    {"Remove even while a route still targets it",
     "即使仍有路由指向它也强制删除"},
    {"Replace only the relays and routes the file names",
     "只替换文件中点名的中转站与路由"},
    {"Request body to replay (OpenAI chat JSON)",
     "要重放的请求体（OpenAI chat JSON）"},
    {"Requests per relay (default 1)",
     "每个中转站的请求次数（默认 1）"},
    {"Rewrite an older config onto this build's schema",
     "把旧版配置改写到当前构建的 schema"},
    {"Run even when validate() reports errors",
     "即使 validate() 报错也照常运行"},
    {"Source file; `-` reads standard input",
     "源文件；写 `-` 表示从标准输入读取"},
    {"Start after this sequence number (0 = newest)",
     "从该序号之后开始（0 表示最新）"},
    {"Store ${VAR}; the key is read at request time",
     "存为 ${VAR}；请求时再读取密钥"},
    {"The model name a client sends",
     "客户端发送的模型名称"},
    {"The route's model name",
     "路由的模型名称"},
    {"Tie-break weight within a priority (default 1)",
     "同一优先级内的权重（默认 1）"},
    {"Upstream API protocol: openai, anthropic, gemini, openai_responses, azure, vertex, "
     "bedrock, ollama, plugin:js-<plugin-id> (default openai)",
     "上游 API 协议：openai、anthropic、gemini、openai_responses、azure、vertex、bedrock、"
     "ollama、plugin:js-<插件 ID>（默认 openai）"},
    {"Upstream root, e.g. https://api.openai.com/v1",
     "上游根地址，例如 https://api.openai.com/v1"},
    {"Validate and report without writing",
     "只校验并报告，不写入"},
    {"Validate the config and print every issue",
     "校验配置并打印全部问题"},
    {"Vertex service-account JSON key path",
     "Vertex 服务账号 JSON 密钥路径"},
    {"Write the seed config",
     "写入初始配置"},
    {"max_tokens to ask for (default 16)",
     "请求使用的 max_tokens（默认 16）"},
    {"provider[:upstream-model] (repeatable, order = failover order)",
     "provider[:upstream-model]（可重复，顺序即故障转移顺序）"},
    // ── Groups, wildcard routes & route forwarding ─────────────────────────
    {"GROUPS", "分组"},
    {"POLICY", "策略"},
    {"SOURCE", "来源"},
    {"matched route", "匹配路由"},
    {"Relay pool group tag (repeatable)", "中转站分组标签（可重复）"},
    {"Update a relay's group tags", "更新中转站的分组标签"},
    {"Group tag to add (repeatable)", "要添加的分组标签（可重复）"},
    {"Group tag to remove (repeatable)", "要移除的分组标签（可重复）"},
    {"Clear all group tags on this relay", "清空该中转站的所有分组标签"},
    {"The model name or wildcard pattern (e.g. claude-*) a client sends",
     "客户端发送的模型名称或通配符模式（如 claude-*）"},
    {"provider[:model], @group[:model], or route:<name>[:model] (repeatable, optional |policy)",
     "provider[:model]、@group[:model] 或 route:<name>[:model]（可重复，可选 |policy）"},
    {"Override routing policy for this route (priority, fastest, cheapest, round_robin, or plugin/strategy)",
     "覆盖此路由的调度策略（priority、fastest、cheapest、round_robin 或 插件/策略）"},
    {"target has no provider id, group, or route", "候选目标缺少 provider、group 或 route"},
    {"target must specify only one of provider, group, or route",
     "每个候选目标只能指定 provider、group 或 route 中的一项"},
    {"group name must not be empty", "分组名称不能为空"},
    {"direct", "直连"},
    // ── Built-in self-update ────────────────────────────────────────────────
    {"Check for updates and upgrade literouter in place", "检查新版本并原地升级 literouter"},
    {"Only check for a newer release without downloading or installing", "仅检查是否有新版本，不下载也不安装"},
    {"Install a specific release tag (e.g. v0.8.0)", "安装指定版本标签（如 v0.8.0）"},
    {"Reinstall even if already on the target version", "即使已在目标版本也强制重新安装"},
    {"Override the release download mirror base URL", "覆盖发布产物下载镜像基址"},
    {"Current version", "当前版本"},
    {"Latest version", "最新版本"},
    {"Platform", "当前平台"},
    {"Status", "状态"},
    {"Release URL", "发布页"},
    {"Asset", "安装包"},
    {"Up to date", "已是最新版本"},
    {"Update available", "发现新版本"},
    {"Downloading and verifying SHA-256...", "正在下载并校验 SHA-256…"},
    {"SHA-256 verified", "SHA-256 校验通过"},
    {"Updated successfully", "更新成功"},
    {"No prebuilt release asset is available for this platform", "当前平台没有可用的预编译发布产物"},
    {"Restart any running literouter service to use the new version", "如有正在运行的 literouter 服务，请重启以生效"},
    {"Channel", "更新通道"},
    {"Signature", "签名校验"},
    {"Ed25519 verified", "Ed25519 已验证"},
    {"Ed25519 signature verified", "Ed25519 签名校验通过"},
    {"SLSA build attestation verified", "SLSA 构建证明校验通过"},
    {"Release channel: every, stable, or daily", "发布通道：every、stable 或 daily"},
    {"Update metadata source: auto or github", "更新元数据来源：auto 或 github"},
    {"GitHub download mirror prefix (e.g. https://gh-proxy.com/, or off)",
     "GitHub 下载镜像前缀（如 https://gh-proxy.com/，或 off 关闭）"},
    {"Override the release download base URL directly", "直接覆盖发布产物下载基址"},
    {"Prefer jsDelivr China mirror for metadata", "优先通过 jsDelivr 国内镜像获取元数据"},
};

std::atomic<Lang> g_current_lang{Lang::Auto};

} // namespace

Lang parseLang(std::string_view code) {
    std::string lower;
    lower.reserve(code.size());
    for (char c : code) {
        lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    if (lower == "zh" || lower.starts_with("zh_") || lower.starts_with("zh-") ||
        lower == "chinese" || lower == "cn") {
        return Lang::Zh;
    }
    if (lower == "en" || lower.starts_with("en_") || lower.starts_with("en-") ||
        lower == "english" || lower == "us" || lower == "uk") {
        return Lang::En;
    }
    return Lang::Auto;
}

std::string_view langCode(Lang lang) {
    switch (lang) {
        case Lang::Auto: return "auto";
        case Lang::En: return "en";
        case Lang::Zh: return "zh";
    }
    return "auto";
}

std::string_view langDisplayName(Lang lang) {
    switch (lang) {
        case Lang::Auto: return "Auto (System)";
        case Lang::En: return "English";
        case Lang::Zh: return "简体中文";
    }
    return "Auto (System)";
}

namespace {

// "zh-CN", "zh_CN.UTF-8", "ZH" — anything whose primary subtag is the one we
// know. Returns Auto for a language this build has no dictionary for, so the
// caller can keep looking rather than settling on English.
Lang langFromTag(std::string_view tag) {
    if (tag.starts_with("zh") || tag.starts_with("ZH")) {
        return Lang::Zh;
    }
    if (tag.starts_with("en") || tag.starts_with("EN")) {
        return Lang::En;
    }
    return Lang::Auto;
}

#if defined(_WIN32)
// The locale a Windows user actually configured. The POSIX variables below are
// not set there — a shell may export LANG, but nothing else does — so without
// this branch `--lang auto` is always English on Windows, which is not what
// docs/environment.md promises.
//
// GetUserDefaultUILanguage() is the display language of the user's account and
// is the closest match to "what language does this person read"; the lower ten
// bits are the LANGID, and 0x0804 is zh-CN, 0x0404 zh-TW, 0x0C04 zh-HK, 0x1004
// zh-SG — every Chinese LANGID has 0x04 as its primary language.
Lang detectWindowsLang() {
    const LANGID langid = GetUserDefaultUILanguage();
    if (PRIMARYLANGID(langid) == LANG_CHINESE) {
        return Lang::Zh;
    }
    return Lang::Auto;
}
#endif

} // namespace

Lang detectSystemLang() {
    for (const char* var : {"LC_ALL", "LC_MESSAGES", "LANG"}) {
        if (const char* val = std::getenv(var); val != nullptr && *val != '\0') {
            if (const Lang found = langFromTag(val); found != Lang::Auto) {
                return found;
            }
        }
    }
#if defined(_WIN32)
    if (const Lang found = detectWindowsLang(); found != Lang::Auto) {
        return found;
    }
#endif
    return Lang::En;
}

Lang resolveLang(Lang lang) {
    if (lang == Lang::Auto) {
        return detectSystemLang();
    }
    return lang;
}

void setLang(Lang lang) {
    g_current_lang.store(lang, std::memory_order_relaxed);
}

Lang getLang() {
    return g_current_lang.load(std::memory_order_relaxed);
}

std::string_view tr(std::string_view text, Lang lang) {
    Lang effective = (lang == Lang::Auto) ? resolveLang(Lang::Auto) : lang;
    if (effective == Lang::En) {
        return text;
    }
    auto it = kZhTranslations.find(text);
    if (it != kZhTranslations.end()) {
        return it->second;
    }
    return text;
}

std::string_view tr(std::string_view text) {
    return tr(text, getLang());
}

const char* tr(const char* text, Lang lang) {
    Lang effective = (lang == Lang::Auto) ? resolveLang(Lang::Auto) : lang;
    if (effective == Lang::En) {
        return text;
    }
    auto it = kZhTranslations.find(std::string_view{text});
    if (it != kZhTranslations.end()) {
        return it->second;
    }
    return text;
}

const char* tr(const char* text) {
    return tr(text, getLang());
}

} // namespace literouter::i18n
