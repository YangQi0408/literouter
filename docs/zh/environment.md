# 环境变量参考手册

本文档列出 `gale` 支持的所有环境变量、默认值及在不同操作系统下的推荐配置。

---

## 环境变量速查表

| 环境变量 | 作用说明 | 默认值 / 推荐格式 | 适用组件 |
|---|---|---|:---:|
| `GALE_CONFIG` | 覆盖读取与写入的配置文件绝对路径 | `~/.config/gale/config.json` | 核心 / CLI |
| `GALE_STATE_DIR` | 覆盖运行时状态目录（持久化遥测等） | `~/.local/state/gale` | 核心 / CLI |
| `GALE_LANG` | 强制指定终端输出语言（`auto`, `zh`, `en`） | `auto` (跟随系统) | CLI |
| `GALE_CA_BUNDLE` | 指定用于上游与管理客户端 HTTPS 校验的自定义 CA 根证书包绝对路径 | 自动探测系统 CA 信任库 | 核心 |
| `GALE_PROXY` | 指定上游请求经过的 HTTP 代理，优先级高于 `HTTPS_PROXY` / `HTTP_PROXY` | 未设置 (直连) | 核心 |
| `HTTPS_PROXY` / `HTTP_PROXY` 等 | 标准代理环境变量，`https` 上游走 `HTTPS_PROXY`，未设时回退 `HTTP_PROXY` | 未设置 (直连) | 核心 |
| `NO_PROXY` / `no_proxy` | 逗号分隔的直连名单（域名后缀、IP、CIDR），命中者不经过代理 | 未设置 (全部走代理) | 核心 |
| `NO_COLOR` | 遵循 no-color.org 规范，设为非空值时禁用终端彩色输出 | 未设置 (开启彩色) | CLI |
| `GALE_RELEASE_BASE` | 覆盖内置更新与安装脚本下载发布产物的镜像基址 | GitHub Releases 官方地址 | 核心 / 脚本 |
| `GALE_UPDATE_API` | 覆盖内置更新查询最新版本元数据所用的 API 基址 | `https://api.github.com/repos/YangQi0408/gale` | 核心 |
| `GALE_MIRRORS` | 设为 `on` / `1` / `cn` 时，为 GitHub 源启用兜底镜像前缀回退 | 未设置 (关闭) | 核心 |
| `GALE_GITHUB_MIRROR` | 配合 `GALE_MIRRORS=on` 使用的自定义 GitHub 镜像前缀 | `https://gh-proxy.com` | 核心 |
| `GALE_NO_UPDATE_CHECK` | 设为 `1` 时禁用桌面应用启动时的自动静默更新检查 | 未设置 (受 `server.check_updates` 控制) | 桌面端 |
| `GALE_PLUGIN_INDEX_URL` | 覆盖插件市场索引 `index.json` 的下载地址 | `https://raw.githubusercontent.com/YangQi0408/gale-plugins/dist/index.json` | 核心 |
| `GALE_PLUGIN_TAGGED_URL` | 覆盖插件市场 `tagged.json` 的下载地址 | `https://raw.githubusercontent.com/YangQi0408/gale-plugins/dist/tagged.json` | 核心 |
| `GALE_PLUGIN_DIST_BASE` | 覆盖 `dist_path` 的拼接基址（主要用于自建镜像与测试） | `https://raw.githubusercontent.com/YangQi0408/gale-plugins/dist/` | 核心 |
| `GALE_NO_PLUGIN_AUTO_UPDATE` | 设为任意值时，网关不再启动每小时一次的插件自动更新线程 | 未设置 (按插件策略自动更新) | 核心 |

上表中每个 `GALE_*` 变量也接受改名前的 `LITEROUTER_*` 拼写（`LITEROUTER_CONFIG`、`LITEROUTER_STATE_DIR`、`LITEROUTER_CA_BUNDLE`、`LITEROUTER_PROXY`、`LITEROUTER_LANG`、`LITEROUTER_UPDATE_API`、`LITEROUTER_RELEASE_BASE`、`LITEROUTER_MIRRORS`、`LITEROUTER_GITHUB_MIRROR`、`LITEROUTER_NO_UPDATE_CHECK`、`LITEROUTER_PLUGIN_INDEX_URL`、`LITEROUTER_PLUGIN_TAGGED_URL`、`LITEROUTER_NO_PLUGIN_AUTO_UPDATE`），旧的 shell 配置或 unit 文件无需改动即可继续工作；两者同时存在时 `GALE_*` 优先。

---

## 详细说明与平台差异

### 1. `GALE_CONFIG`
控制配置文件的读取与持久化位置。

- **默认行为**：
  - **Linux**：`$XDG_CONFIG_HOME/gale/config.json`（若环境变量未设则为 `~/.config/gale/config.json`）
  - **macOS**：与 Linux 相同（`$XDG_CONFIG_HOME` 未设时使用 `~/.config/gale/config.json`）
  - **Windows**：`%APPDATA%\gale\config.json`（通常为 `C:\Users\<User>\AppData\Roaming\gale\config.json`）
- **示例**：
  ```bash
  export GALE_CONFIG="/opt/etc/gale/prod_config.json"
  ```

### 2. `GALE_STATE_DIR`
存放遥测与实例信息的目录。

- **默认行为**：
  - **Linux / macOS**：`$XDG_STATE_HOME/gale`（若环境变量未设则为 `~/.local/state/gale`）
  - **Windows**：`%LOCALAPPDATA%\gale`
- **内容**：
  - **`telemetry-<port>.json`**：开启 `server.persist_telemetry` 时，全局计数器、逐中转站及逐模型统计、最近的请求日志与最近 24 小时的小时趋势写入此处（权限 `0600`，临时文件 + 原子重命名），供下一次启动读回；关闭该开关则不会创建该文件。文件名以实例实际绑定的端口区分——每个实例一份历史，不会互相覆盖。详见[配置文件与密钥管理](configuration.md)；
  - **`gale-<port>.pid`**：记录监听实例的 PID、端口、启动时间与配置路径，停止时删除。监听套接字禁止共享同一地址与端口；PID 文件用于在启动冲突时显示占用者。
    新记录还包含实际 `base_url`；配置端口为 0 时，管理命令只使用配置路径匹配且经管理状态验证的记录，多个匹配实例时拒绝猜测。
- **示例**：
  ```bash
  export GALE_STATE_DIR="/var/lib/gale"
  ```

### 3. `GALE_LANG`
控制 CLI 终端输出的语言。

- **可选值**：
  - `zh`：简体中文
  - `en`：英文
  - `auto`：依次读取 `LC_ALL`、`LC_MESSAGES`、`LANG`；都不含 `zh`/`en` 时，Windows 上再看账户的显示语言（`GetUserDefaultUILanguage`）。仍然无法判定时回退英文。

### 4. `GALE_CA_BUNDLE`
在企业内网、透明代理或使用自建自签名证书的中转服务时，通过该变量注入根证书。

- **默认行为**：自动扫描系统标准位置（`/etc/ssl/certs/ca-certificates.crt`, Windows 证书分发目录等）。
- **示例**：
  ```bash
  export GALE_CA_BUNDLE="/etc/corp-pki/enterprise-ca.pem"
  ```

### 5. 插件市场与自动更新（`GALE_PLUGIN_*` / `GALE_NO_PLUGIN_AUTO_UPDATE`）

```bash
# 指向自建镜像或测试用 mock 索引（索引仍必须是 version:1 的同一结构）
export GALE_PLUGIN_INDEX_URL="https://mirror.example/plugins/index.json"
export GALE_PLUGIN_TAGGED_URL="https://mirror.example/plugins/tagged.json"
# 索引里 dist_path 的拼接基址
export GALE_PLUGIN_DIST_BASE="https://mirror.example/plugins/"

# 完全关闭每小时一次的插件自动更新
export GALE_NO_PLUGIN_AUTO_UPDATE=1
```

- 索引只接受 `version: 1`；版本不符视为拉取失败，回落到内置快照。
- 下载只允许 `raw.githubusercontent.com`、`cdn.jsdelivr.net` 以及回环 `127.0.0.1` / `localhost`（后者仅用于测试）。每个文件都会校验 `sha256`，不匹配即拒绝安装。
- `server.china_mirror` 为真时先走 jsDelivr，失败再回退官方地址。
- 自动更新默认只作用于官方（`official: true` 或 `source: "gale"`）、未 `pinned`、且已启用的插件；显式 `auto_update: "on"/"off"` 会覆盖默认，`pinned` 永远优先。

### 6. 代理环境变量（`GALE_PROXY` / `HTTPS_PROXY` / `NO_PROXY`）

内网部署下中转站往往只能经企业代理访问，gale 因此按 curl 的习惯读取标准代理环境变量。代理是**机器与启动它的 shell 的属性**，不是某个中转站的属性，所以它只从环境变量读取，不放进配置文件——一份在多台机器之间拷贝的配置文件，在每台机器上都会是错的。

**解析顺序（命中即止）：**

1. `GALE_PROXY`
2. `HTTPS_PROXY`，其次 `https_proxy`
3. `HTTP_PROXY`，其次 `http_proxy`（curl 对 https 目标的回退行为）

值可以是 `http://` URL 或裸的 `host:port`，默认端口 `8080`。HTTPS **目标站点**仍通过 CONNECT 隧道进行 TLS 校验，但不支持到**代理自身**的 TLS 连接（`https://proxy...`）：此配置下请求明确失败，不发送凭据，也不回退直连。不支持 SOCKS5。凭据按 `http://user:pass@proxy:3128` 书写，特殊字符需百分号转义（`p%40ss` 表示 `p@ss`）；Basic `Proxy-Authorization` 在 HTTP 代理连接上发送，仅在可信网络使用。

```bash
# 企业代理，带凭据
export HTTPS_PROXY="http://user:p%40ss@proxy.corp:3128"

# 或只覆盖 gale，不影响同一 shell 里的其他工具
export GALE_PROXY="proxy.corp:3128"

# 本地中转站与 OTLP collector 不要经过代理
export NO_PROXY="localhost,127.0.0.1,.corp.example"
```

**行为要点：**

- **本地回环永远直连**：`serve` 启动时的实例探测与 `gale status` 面向本机实例，不会走代理，因此这两个命令在代理环境下仍可用。
- **`NO_PROXY` 支持域名后缀、IP 字面量与 CIDR**（如 `10.0.0.0/8`、`[::1]`），`*` 表示全部直连。
- **代理配置变更需要重启**：连接池按代理配置分桶，但只在建立连接时读取；改完环境变量请重启 `gale`。
- **值非法时直连并告警**：无法解析的代理值（例如 `socks5://...`、端口非法）不会被猜测使用，而是回退直连并在 stderr 打印一条说明，避免把请求悄悄送到非预期的代理上。

### 7. 上游密钥环境变量
任何在配置文件中以 `${VAR_NAME}` 或 `${VAR:-fallback}` 声明的环境变量，均应在运行 `gale` 之前在系统或 Shell 中导出：

```bash
export OPENAI_API_KEY="sk-..."
export ANTHROPIC_API_KEY="sk-ant-..."
export DEEPSEEK_API_KEY="sk-..."
```
