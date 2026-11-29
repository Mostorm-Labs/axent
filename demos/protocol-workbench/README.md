# Axent 协议工作台

桌面调试工具。选择设备后，可以查看它绑定的适配器、搜索方法、查阅请求和响应契约，并发送调用。方法和权限来自当前 `axentd` 返回的设备目录与方法描述。可调试 Mock、AXTP 及已配置的 AXDP 设备。将来接入 UVC、UAC 或 TEA 时，工作台可用相同入口显示适配器注册的方法。

## 运行

在 Axent 仓库根目录执行以下命令。需要 Node.js 20.19+（20.x）或 22.12+、Rust/Cargo、CMake 3.21+ 和本机 C++ 工具链。macOS 使用 Xcode Command Line Tools，Windows 和 Linux 的 WebView、编译环境见 [Tauri 平台依赖](https://v2.tauri.app/start/prerequisites/)。

```sh
git submodule update --init --recursive
cd demos/protocol-workbench
npm ci
npm run tauri -- dev
```

应用默认复用本机 `127.0.0.1:6061` 的 AXTP 控制服务。端口空闲时，客户端会启动随应用打包的 `axentd` 后台进程。关闭工作台会释放客户端连接，按需启动的 Host 在所有客户端断开后按配置空闲退出。可以通过 `AXENT_LOCAL_PORT` 指定本机端口，通过 `AXENT_DAEMON_IDLE_MS` 配置新启动进程的空闲时间。

在“连接设置”中选择“指定地址”，填入已有 Host 的 `ws://` 地址，即可切换服务。此模式只连接填写的端点。当前 `axentd --control axtp-ws` 监听回环地址，调试另一台主机时可填写已转发至本机的端口。

## 用模拟设备跑通一次

1. 默认 Host 启用模拟设备。选择 **MockCam**，左侧会显示它的协议绑定。
2. 在方法目录中选择 `device.getInfo`，打开“方法契约”查看参数、返回结构和可调用状态。
3. 回到“请求参数”，输入 `{}` 并点击“发送请求”。在响应中查看 `product.model` 的值 `MockCam`。切换到 `status.get` 再次发送，可在“调用记录”中分别查看两次结果。

同一设备绑定多个适配器时，可以使用自动选路，或在右上角指定某个适配器并查看该路由的方法。遇到 `ambiguous_route` 时按返回的候选项选择适配器。调用记录只保存在当前窗口内，最多保留最近 100 条。写操作在发送前要求确认。发送后若回报 `delivery: unknown`，可先查询设备状态，工作台不会自动重发。

## 调试真实设备

AXTP HID 由 Host 发现。启用 AXDP USB 时，在部署 TOML 的 `[discovery.axdp]` 中，将 `devices_csv` 指向部署使用的 VID/PID 名单。路径相对于 TOML 文件。按需启动时可将 `AXENT_DISCOVERY_CONFIG` 设为配置的绝对路径。已有 Host 使用其启动配置。扫描完成后点击设备列表右侧的刷新按钮即可更新目录。[设备发现、路由和权限配置](../../docs/dev/AXCTL_AGENT_GUIDE.md)

默认 Host 开放读取。需要调试已注册的普通写方法时，可另启一个调试端口。以下命令使用构建生成的 `axentd` 或应用内同名可执行文件，运行后在工作台连接 `ws://127.0.0.1:6062`。

```sh
axentd --foreground --control axtp-ws --port 6062 --axtp-real \
  --config /absolute/path/axent.toml --allow-device-writes
```

## 构建与验证

在 demo 目录运行。构建脚本从当前 checkout 编译客户端和 daemon，并按本机 Rust 目标架构打包。

```sh
npm run tauri -- build --bundles app    # macOS .app
npm run tauri -- build                 # 当前平台的默认安装包
```

macOS 应用在 `src-tauri/target/release/bundle/macos/Axent Workbench.app`，构建目标为 macOS 13.0 及以上。前端、字体和两个原生程序均随包分发。

```sh
npm test                          # 状态模型与可用 Chrome/Chromium 上的界面回归
npm run prepare:native            # 为 Tauri 准备原生程序
npm run build                     # 生成内嵌前端资源
cargo test --locked --manifest-path src-tauri/Cargo.toml
```

## 调用路径

```text
src/                Tauri WebView，负责设备、方法、请求和响应界面
  ↓ Tauri IPC
src-tauri/          管理当前连接、请求 ID 和子进程生命周期
  ↓ 本地 JSONL
native/             常驻客户端进程，链接 axent::client
  ↓ AXTP over WebSocket
axentd              AxentHost → Broker → 设备适配器 → 设备
```

一次连接复用一个原生客户端，连续调用或切换目标设备均可复用 Host 中的设备会话。JSONL 仅用于工作台内部进程通信。设备发现、权限检查、协议编码和选路由既有 Axent 组件负责。仓库根 CMake 与 NearCast 的嵌入式构建独立于此 demo。
