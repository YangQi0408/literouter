# literouter-desktop

literouter 唯一的图形界面：HuxerUI 原生窗口 + 系统托盘，网关可选地在同一个进程里托管。

一个进程同时持有网关（`literouter.core` 的 `ProxyServer`）、窗口和托盘图标。关窗只是隐藏，网关继续服务；从托盘退出才停止网关。没有托盘面板的会话里，关窗直接退出，不会留下无窗口无图标的进程。

## 运行

在 `desktop/` 目录构建，需 mcpp 2026.11.27.1 或更新版本：

```sh
mcpp run -- --port 8787
```

| 参数 | 作用 |
|---|---|
| `--serve` | 在本进程内启动网关。不给这个参数时窗口连接已在监听的网关，且不会停止它 |
| `--port N` | 网关的回环端口。配 `--serve` 时 `0` 让内核分配，并把实际端口打印出来 |
| `--https` | 网关走 TLS；只改变窗口使用的 scheme，证书校验保持开启 |
| `--quiet` | 静默启动：有托盘时不显示窗口（登录自启用） |
| `--config PATH` / `--state-dir PATH` | 指定配置与状态目录，写进自启动入口以便复现 |
| `--autostart` / `--no-autostart` / `--autostart-status` | 注册、移除、查询用户级登录自启 |

密钥只在进程内存里，不落盘。配置文件里的 `${VAR}` 引用原样保留，界面不会把它展开成明文。

## 功能

概览、中转站、路由、日志、插件（含市场）和设置六页，中英双语。可以编辑并保存配置、探测中转站、预览并应用模型自动映射、登录与取消插件授权、安装与移除市场插件、切换插件启用状态。

设置页的文本行按草稿累积、一次保存；开关和分段选项即时保存。所有写操作都走本机管理 API（`/__literouter/*`），读取时依赖服务端的密钥脱敏。

## 测试

```sh
# 纯逻辑单测，无需显示
mcpp test -p desktop

# 真实窗口，逐页驱动一个模拟管理 API
DISPLAY=:1 python3 tests/ui_e2e.py /path/to/literouter-desktop --shots /tmp/lr-shots

# 真实窗口 + 托盘生命周期：私有 Xwayland 与私有 D-Bus，不动操作员的桌面会话
DISPLAY=:1 python3 tests/tray_lifecycle.py /path/to/literouter-desktop
```

`ui_e2e.py` 覆盖鉴权提示、连接、重命名中转站、取消写入、映射应用、日志筛选、插件登录取消与市场安装、设置保存与放弃、网关失联的错误态。
`tray_lifecycle.py` 覆盖 `--port 0` 记录内核端口、托盘注册、`--quiet` 隐藏启动、激活图标显示窗口、关窗隐藏而网关继续服务、托盘退出停网关并删 pid 文件、无托盘时关窗即退出。
