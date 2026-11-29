# axctl 调用手册

**当前支持的调用。** 在安装了 `axctl` 和 `axentd` 的上位机执行 `axctl info endpoint/mock-primary --json` 即可读取内置模拟设备。成功时 stdout 输出 DeviceInfo，错误时输出含 `ok: false` 和 `error` 的 JSON。两种输出均为单个 JSON 对象，诊断文字在 stderr。

## 连接上位机

- 默认连接 `127.0.0.1:6061`。客户端通过无设备副作用的 AXTP 私有方法 `axent.getHostInfo` 检查服务名、API 版本、实例 ID 和运行模式。这是本地部署的兼容性检查。端点类型不匹配或权限不足时，返回结构化错误。
- 已有前台、系统服务或普通后台实例时，复用其端点。确认端口空闲时，普通查询启动与客户端位于同一目录的 `axentd`。并发启动的客户端等待同一实例就绪。按需后台启用内置 mock 和现有 AXTP HID 筛选器，实际设备在被选择时打开。不同安装目录的 NearSync 可以通过 `LocalOptions::daemon_executable` 指定已安装 daemon 的绝对路径。
- 设备会话默认空闲 30 秒归还，普通后台在最后一个连接与在途操作结束后默认再等 60 秒退出。新活动会取消退出。CLI 环境变量 `AXENT_LOCAL_PORT` 选择本地端口，`AXENT_DAEMON_IDLE_MS` 配置本次新启动实例的进程宽限期，单位毫秒。现有实例保留原配置。
- `axctl service start --json` 显式激活预先安装的 AXTP 系统服务，已就绪的系统服务直接返回 Host 信息。若此端点由普通后台或前台进程使用，返回 `endpoint_in_use`。服务模式持续运行，所查端口须与已安装的服务配置一致。普通查询不会注册或启动系统服务。
- `--connect <ws-url>` 始终只连接给定地址，连接失败返回错误。新 daemon 的 AXTP 设备控制入口目前只监听回环。NearCast 的进程内 AxentHost 可独立使用同一设备，能否同时打开取决于设备及驱动。

手动前台联调示例（两个终端）：

```sh
axentd --foreground --control axtp-ws --bind 127.0.0.1 --port 6061 --session-idle-ms 30000
axctl --connect ws://127.0.0.1:6061 info endpoint/mock-primary --json
```

### 配置上位机的设备扫描

`axentd` 启动时扫描一次，此后按部署配置的间隔继续扫描，默认 2000 毫秒。macOS 的 USB 插入和移除通知还会提前唤醒扫描，Windows 和 Linux 通过定时扫描发现变化。按需启动时可在调用 `axctl` 前设置 `AXENT_DISCOVERY_CONFIG` 为配置文件的绝对路径。使用已运行的服务时，由服务进程的配置决定扫描行为。手动部署可执行：

```sh
axentd --foreground --control axtp-ws --axtp-real --config /path/to/axent.toml
```

```toml
[discovery]
scan_interval_ms = 2000

[discovery.axdp]
devices_csv = "catalogs/axdp/devices.csv"
```

CSV 路径相对于 TOML 文件，列名为 `vendorId`、`productId`，值使用十进制。部署方提供对应设备的名单。扫描失败时沿用上次成功的设备清单，日志会记录适配器错误及恢复。看到设备只表示找到了匹配接口。当前发行配置支持 AXDP 发现，AXDP 真机读写安排在阶段 E。设备侧明确拒绝已注册的 AXTP 方法时，调用结果为 `not_supported`。

**后续随包契约。** 以下设计中的设备与方法枚举、通用调用、远程授权及 JSONL 会话待实现。部署时应记录程序、CLI 契约及 AXTP registry 的版本。

## 找到设备和可调用的方法

以下命令中的 `<endpoint>` 替换为当前设备清单里的目标 Endpoint，`<method>` 替换为目标绑定适配器公布的方法全名。

| 命令 | 如何使用输出 |
| --- | --- |
| `axctl devices --json` | 读取 daemon 后台扫描的最新设备快照，按在线状态和 Endpoint 选择具体实例；多台同款设备可有相同 VID/PID。 |
| `axctl methods <endpoint> --json` | 读取所选目标绑定的适配器及其候选方法，核对定义来源、作用域与权限。 |
| `axctl describe <method> --json` | 读取该版本的方法说明、参数和结果 schema、读写副作用及幂等性。 |
| `axctl info <endpoint> --json` | 对支持标准 `device.getInfo` 的 Endpoint 读取设备信息。结果按该版本的方法 schema 解释。 |
| `axctl call <endpoint> <method> --params-file <file> --json` | 从 UTF-8 文件读取一个 JSON 参数对象，通过校验后提交。 |

先检查目标的 `methods`，再用 `describe` 确认必填项、类型、枚举和单位。设备重连或切换目标时重新查询能力。若 `device.getInfo` 已公布且参数 schema 接受空对象，将 `{}` 写入 `params.json`，即可执行 `axctl call "$endpoint" device.getInfo --params-file params.json --json`。`$endpoint` 取刚才选定的目标。标准方法与扩展方法均保留目录中的完整名称。

候选方法按适配器确定。AXTP 使用协议注册表，AXDP 使用适配器已接入的 SDK 接口。具体设备可以不支持目录中的某个方法。AXTP 设备答复不支持，或 AXDP SDK 调用报错、未在截止时间内返回所需结果时，对外均为 `not_supported`（设备不支持）。该次结果不应让自动化永久屏蔽同型号设备的这个方法。已下发的写入遇到无回包时，保留结果未知，禁止自动补发。

`--json` 的 stdout 只输出一个 JSON 结果或结构化错误。将 stdout 和 stderr 分开采集，日志和诊断从 stderr 读取。每次单独执行命令会建立一次连接。连续调用可使用长会话。

## 单连接并发调用

启动 `axctl session --jsonl`，保持子进程的 stdin 和 stdout 打开。该进程复用一条 AXTP WebSocket 连接。JSON Lines 定义调用方与子进程之间的本地管道格式。直接连接 WebSocket 的客户端使用随包 AXTP profile。v1 会话内部处理 AXTP 事件，stdout 只交付请求的终态。`$defs.request`、`$defs.success`、`$defs.failure` 分别描述请求、成功和失败行。[随包 v1 JSON Schema](axctl-session-v1.schema.json)

stdin 的每行是一个 UTF-8 JSON 对象，以换行结束。请求含 `id`、`target`、`method`、`params`，其中 `id` 是调用方生成的非空字符串，在整个会话中唯一。为每个请求保存待处理记录，再写入并刷新管道。可以连续发出多个独立读请求。例中的两个目标代表夹具清单中不同的 Endpoint。

```jsonl
{"id":"read-1","target":"ep_left","method":"device.getInfo","params":{}}
{"id":"read-2","target":"ep_right","method":"device.getInfo","params":{}}
```

stdout 每条终态按请求 `id` 关联。成功行含 `id`、`ok: true`、`result`，其中 `result` 满足已公布的结果 schema。以下为设备信息成功回包的独立示例。

```jsonl
{"id":"read-1","ok":true,"result":{"identity":{"deviceId":"device-a"},"product":{"productType":"unknown","model":"Demo A"}}}
```

下面是另一种执行结果。错误夹具令第二个请求先遇到权限拒绝，第一个请求提交后丢失回复。

```jsonl
{"id":"read-2","ok":false,"error":{"code":"forbidden","delivery":"not_sent","retryable":false}}
{"id":"read-1","ok":false,"error":{"code":"timeout","delivery":"unknown","retryable":false}}
```

收到一行就按 `id` 取回原请求，保存结果。健康管道上每个已接收的唯一 ID 对应一行终态。带有效唯一 ID 的参数错误也逐行返回，后续请求可继续。stdin 正常 EOF 表示停止接收新请求，进程在各自截止时间内等候已接收请求，并输出全部终态后退出。

无法解析 JSON、ID 缺失或重复时，进程停止接收新行，在 stderr 给出行号和原因，然后排空已接收的请求并以输入错误退出。若管道中断、进程被终止或致命连接故障导致终态缺失，把所有尚未取得终态且无法证明未下发的请求记为 `unknown`。恢复连接后重新握手、查询设备和能力，使用新会话和新 ID。

## 错误处理和退出码

| `error.delivery` | 确定的交付状态 | 调用方处理 |
| --- | --- | --- |
| `not_sent` | 可以证明设备操作尚未下发。 | 根据错误码处理参数、权限或占用。仅在授权仍然有效且 `retryable` 为真时考虑有限重试。 |
| `completed` | 已取得服务或设备对该操作的确定终态。 | 处理返回的业务错误，依据方法说明判断是否有已生效的副作用。 |
| `unknown` | 请求可能已生效，缺少确定终态。 | 此状态固定 `retryable: false`。记录原请求与目标。需要重新查询时，为只读操作生成新 ID 并发起新请求。对写入先读回状态或查询已公布的操作状态。 |

`retryable` 表示故障是否可能通过重试恢复。重发还取决于方法幂等性、原请求的交付状态和调用者授权。遇到结果未知的非幂等写入，保留“结果未知”并交由操作者核实。自动化不得重放、换协议或换宿主补发。JSONL 的 `id` 用于匹配响应。只有方法契约明确公布服务端去重键及其有效范围时，才可依赖该键处理重复提交。

| 退出码 | 单次命令或会话进程的结束原因 |
| --- | --- |
| 0 | 单次命令成功，或会话正常排空。会话内的业务结果逐行检查 `ok`。 |
| 2 | 用法、输入或参数错误。 |
| 3 | 连接或协议握手失败。 |
| 4 | 身份验证或权限拒绝。 |
| 5 | 宿主或设备返回其他确定的操作失败。 |
| 6 | 无法确认操作结果。 |

会话中可关联的请求错误只影响对应行。会话级错误使用上述非零退出码。单个请求的交付状态以已收到的终态行为准。调用方从机器输出读取稳定的 `error.code`，stderr 的诊断文本供人排查。

## 随包内容与离线验收

发行包应附版本清单、本手册、启动上位机服务的配置示例、匹配的机器可读方法与错误 schema、可离线启动的模拟设备夹具，以及输入和预期输出样例。夹具需列明 Endpoint、可见能力、测试身份、模拟的拒绝与断连条件。运维人员用发行包提供的启动命令运行夹具模式的服务一次，调用方即可在无源码、无互联网、无真机的环境执行下列验收。

1. 用 `devices`、`methods`、`describe` 从零发现只读方法及参数。用 `info` 和 `call` 获取同一目标的结果，按随包 schema 校验。在回环与显式 `--connect` 下重复。
2. 对一个 `session` 连发两条查询，用夹具控制响应顺序。核对全部 ID 和终态、stdout 的逐行可解析性、stderr 日志，以及 EOF 排空退出码。
3. 注入鉴权拒绝、非法输入，以及“写入已经执行但回复丢失”。分别核对结构化错误、交付状态和进程退出码，通过夹具执行计数确认丢失回复的写入只发生一次。
