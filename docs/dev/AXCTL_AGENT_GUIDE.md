# axctl 调用手册

在上位机执行以下命令，可以从零发现模拟设备并调用一个已注册的方法。示例使用随包内置的 `endpoint/mock-primary`，实际部署请从第一条命令的清单中选择 `online: true` 且 `addressable: true` 的 Endpoint。

```sh
axctl devices --json
axctl methods endpoint/mock-primary --json
axctl describe device.getInfo --target endpoint/mock-primary --json
axctl call endpoint/mock-primary device.getInfo --json
```

一次命令在 stdout 输出一个 JSON 对象。`call` 成功时直接返回设备结果；失败时返回 `ok: false` 和 `error`。可用专用命令 `axctl info <endpoint> --json` 调用标准 AXTP `device.getInfo`。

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

CSV 路径相对于 TOML 文件，列名为 `vendorId`、`productId`，值使用十进制。部署方提供对应设备的名单。扫描失败时沿用上次成功的设备清单，日志会记录适配器错误及恢复。看到设备只表示找到了匹配接口。启用 AXDP 名单后，daemon 通过随包 Alpha/Beta SDK 执行设备身份、提示音量及人体检测屏蔽的读写。身份查询是只读方法。设备侧明确拒绝已注册的 AXTP 方法时，调用结果为 `not_supported`。

同一回环端点服务本机原生 WebSocket 客户端，拒绝浏览器页面发来的 Origin。默认权限为设备读取。部署者可在显式启动 `axentd --control axtp-ws` 时加 `--allow-device-writes`，对该端点所有获准连接的本机程序开放适配器已登记的普通写方法。固件维护及需要专属流会话的操作保留各自入口。远程认证和加密入口属于后续部署工作。

## 同一设备使用多个适配器

随包 manifest 与运行中的 `axent.getHostInfo` 均提供 `deviceRoutingVersion: 1`。旧版 daemon 缺少此字段；需要精确限定适配器时请连接支持该版本的 daemon。

`devices[].endpointId` 是发起调用的逻辑地址。`bindings[]` 中的 `adapter`、`deviceId` 和原生 `endpointId` 标识具体接口，每个绑定单独报告在线状态和扫描状态。`groupingSource` 为 `configuration`、`verified_physical_id` 或 `adapter_endpoint`。保留原生地址的绑定仍可独立寻址，并与其逻辑地址共用设备队列。

部署者可以把同一设备的多个接口映射到一个逻辑地址。先用 `axctl devices --json` 取得两个绑定的 `deviceId`。在 TOML 添加 `[routing]` 表和 `devices_file = "device-bindings.json"`，文件路径相对于 TOML。下面是该 JSON 文件的完整结构，尖括号中的文本需替换为观测值。

```json
{
  "devices": [{
    "endpointId": "endpoint/room-a",
    "bindings": [
      {"adapter": "axtp", "deviceId": "<AXTP 绑定的 deviceId>"},
      {"adapter": "axdp", "deviceId": "<AXDP 绑定的 deviceId>"}
    ],
    "preferredAdapters": {"device.getInfo": "axtp"}
  }]
}
```

映射在启动时生效。显式映射优先于适配器提供的物理身份。同一轮完整 USB 枚举中，只有非空序列号与 VID/PID 对应唯一 HID 路径时，两种 USB 适配器才据此报告共享身份。同型设备、匿名接口、重复序列号或多路径复合设备应按各绑定记录核对；需合并时采用部署映射。

```sh
axctl methods endpoint/room-a --json
axctl info endpoint/room-a --json
axctl info endpoint/room-a --adapter axdp --json
axctl call endpoint/room-a axdp.getPromptToneVolume --json
```

`methods` 在每条方法上列出 `adapter`、`callable` 和 `selected`。同名方法可能出现多条；`selected` 说明按本次限定或部署偏好会选到哪条。显式限定、方法偏好、唯一在线候选依次用于选路。仍有歧义或已知契约不兼容时，通用调用返回 `ambiguous_route`、`not_sent` 以及 `error.candidates`。用 `describe <method> --target <endpoint> --adapter <name>` 对照定义，确认后发出明确限定的新调用。已提交的写入不会因超时、断连或其他协议可用而自动重发。

启用写入的测试 Host 可以用 `axctl call endpoint/room-a axdp.setPromptToneVolume --params-file volume.json --json` 设置提示音量。参数文件形如 `{"volume":20}`。写入成功需收到 SDK 确认，实际值可以再读回。AXDP 协议的回复没有独立调用 ID。已发送的操作丢失回包后，该连接上的同一操作码会被阻止再次发送，即使空闲句柄已经重开。观察到设备拔出、重新接入后才开始新一代连接；其它操作码和其它设备仍可调用。已收到的 SDK 错误、SDK 等候期满及客户端先达到端到端期限是不同的状态。SDK 的默认响应等待上限为 2000 毫秒，且受本次调用剩余期限约束。遇到 `delivery: "unknown"` 时先核实设备状态。

### 调用 AXDP SDK 目录

原生 AXDP USB 适配器登记一个通用方法 `axdp.exchange`。先用 `axctl describe axdp.exchange --target <endpoint> --adapter axdp --json` 检查当前 Host 的权限。该方法涵盖读写两类设备命令，需要显式启用 `--allow-device-writes`。请求参数可直接从工作台的 **AXDP 接口目录 → 请求预览** 复制。

```json
{"api":"DeviceAccessor.setPromptToneVolume(int32_t)","args":{"volume":20}}
```

将参数保存为 `params.json` 后，调用 `axctl call <endpoint> axdp.exchange --adapter axdp --params-file params.json --json`。完整签名用于区分重载。`args` 使用 SDK 的参数名，配对的长度由调用端绑定按字节数计算；超过 JavaScript 整数精度的参数使用目录指定的十进制字符串表示。另可传 `{"command":535,"payloadHex":""}` 直接读取提示音量，或用 `destination` 指定 AXDP 设备地址。通用交换的结果包含响应操作码 `command` 和匹配且通过校验的原始 `payloadHex`。回包的业务状态由对应的设备协议定义。未知交付结果禁止自动重发。[完整接口目录及核对说明](../../demos/protocol-workbench/README.md)

## 找到设备和可调用的方法

以下命令中的 `<endpoint>` 替换为当前设备清单里的目标 Endpoint，`<method>` 替换为目标绑定适配器公布的方法全名。

| 命令 | 如何使用输出 |
| --- | --- |
| `axctl devices --json` | 读取 daemon 后台扫描的最新设备快照，按在线状态和 Endpoint 选择具体实例；多台同款设备可有相同 VID/PID。 |
| `axctl methods <endpoint> --json` | 读取目标各在线绑定的候选方法，可用 `--adapter <name>` 限定适配器，核对定义来源、作用域与权限。 |
| `axctl describe <method> --json` | 读取该版本的方法说明、参数和结果 schema、读写副作用及幂等性。可加 `--target <endpoint>` 选择该设备的定义；同名但契约冲突时必须指定目标。 |
| `axctl info <endpoint> --json` | 对支持标准 `device.getInfo` 的 Endpoint 读取设备信息。结果按该版本的方法 schema 解释。 |
| `axctl call <endpoint> <method> --params-file <file> --json` | 从 UTF-8 文件读取一个 JSON 参数对象，通过校验后提交。 |

清单中的 `bindingSource`、`adapter` 和 `version` 标明绑定与方法的来源。`scanStale` 表示该适配器上次扫描失败。方法条目包含 `callable`、`permission`、`sideEffect`、`idempotent` 和 `completion`。只提交 `callable: true` 的方法。`idempotent: null` 表示适配器没有声明幂等性。`describe` 返回标准 AXTP 方法的 `schemaFormat: "axtp-object-v1"`；从 `requestSchema.name`、`responseSchema.name` 开始查各自的 `definitions`，按字段的 `type`、`required`、`enum`、`min` 和 `max` 理解嵌套结构。自定义方法可返回 `schemaFormat: "json-schema"` 和模块提供的两个 JSON Schema。固定 runtime 无法校验一部分仅用 `schema` 指定元素类型的数组字段。这些字段带有 `codecSupported: false`。如果请求或结果必须包含这样的字段（例如 `network.getInterfaces` 的结果），目录给出 `callable: false` 和 `unavailableReason: "unsupported_schema"`。可选字段省略时仍可校验。

先检查目标的 `methods`，再用 `describe` 确认必填项、类型、枚举和单位。设备重连或切换目标时重新查询能力。若 `device.getInfo` 已公布且参数 schema 接受空对象，将 `{}` 写入 `params.json`，即可执行 `axctl call "$endpoint" device.getInfo --params-file params.json --json`。`$endpoint` 取刚才选定的目标。标准方法与扩展方法均保留目录中的完整名称。

候选方法按适配器确定。AXTP 使用协议注册表，AXDP 使用适配器已接入的 SDK 接口。具体设备可以不支持目录中的某个方法。AXTP 设备答复不支持，或 AXDP SDK 调用报错、未在截止时间内返回所需结果时，对外均为 `not_supported`（设备不支持）。该次结果不应让自动化永久屏蔽同型号设备的这个方法。已下发的写入遇到无回包时，保留结果未知，禁止自动补发。

`--json` 的 stdout 只输出一个 JSON 结果或结构化错误。将 stdout 和 stderr 分开采集，日志和诊断从 stderr 读取。单次命令默认期限为 5000 毫秒，`--timeout-ms` 接受 1–60000 毫秒。`call` 省略 `--params-file` 时发送空对象。每次单独执行命令会建立一次连接。连续调用可使用长会话。

## 直接使用 AXTP over WebSocket

复用现有 AXTP Hello、Identify、Identified 握手。请求使用 op 7，每条请求在同一连接有独立的 `d.id`，响应以 op 8 和相同 ID 返回。以下方法已经在控制端点登记。

| 方法 | 私有 ID | 路由与参数 |
| --- | --- | --- |
| `axent.listDevices` | `0x7fa1` | 省略 `m`，`params={}`。返回 `devices` 数组。 |
| `axent.listMethods` | `0x7fa2` | 省略 `m`，传 `target` 和可选的 `adapter`。返回 `methods` 数组。 |
| `axent.describeMethod` | `0x7fa3` | 省略 `m`，传 `method` 和可选的 `target`、`adapter`。|
| `axent.call` | `0x7fa4` | 在 `m.src`、`m.dst` 指定调用方和目标；传方法名、参数对象、剩余毫秒数（1–60000），可在外层 `d.params.adapter` 指定适配器。 |

```json
{"sid":"<协商的 SID>","op":7,"m":{"src":"ep_agent","dst":"endpoint/mock-primary"},"d":{"id":42,"method":"axent.call","params":{"method":"status.get","params":{},"timeoutMs":3000}}}
```

先检查 AXTP 的 `d.status.code`。对 `axent.call`，外层成功表示已取得调用报告，继续检查 `d.result.ok`。为真时，设备数据在 `d.result.result`；为假时，`d.result.error` 给出业务码、交付状态和可重试性。启动时已注册且具有完整开放契约的标准设备方法也可直接作为 `d.method` 发送，保留 `m.src`、`m.dst`，`d.params` 直接传业务参数。它们共用设备队列、校验和权限，返回标准 AXTP 结果与错误码。`device.getInfo` 保留原生兼容入口。自动化需要区分“未下发”和“结果未知”时使用 `axent.call`。运行期间新增的适配器方法也可通过该入口调用。调用方提供的 `m.src` 用于路由。

## 单连接并发调用

启动 `axctl session --jsonl`，保持子进程的 stdin 和 stdout 打开。该进程复用一条 AXTP WebSocket 连接。JSON Lines 定义调用方与子进程之间的本地管道格式。直接连接 WebSocket 的客户端使用随包 AXTP profile。v1 会话内部处理 AXTP 事件，stdout 只交付请求的终态。`$defs.request`、`$defs.success`、`$defs.failure` 分别描述请求、成功和失败行。[随包 v1 JSON Schema](axctl-session-v1.schema.json)

stdin 的每行是一个 UTF-8 JSON 对象，以换行结束。请求含 `id`、`target`、`method`、`params`，其中 `id` 是调用方生成的非空字符串，在整个会话中唯一。可选字符串 `adapter` 只限定本行的协议绑定。可选 `timeoutMs` 覆盖本行期限，取值 1–60000，从 CLI 接收整行开始计时。进程最多同时处理 8 条请求，满载时暂停读入。daemon 的设备操作还受限于每条真实 WS 连接 8 个在途请求、全局 64 个在途请求，以及每个设备 32 个排队请求。服务端准入已满时返回 `busy`。单行和参数文件各限 1 MiB，JSON 最深 128 层；单会话最多保存 65536 个唯一 ID，ID 文本最多共 8 MiB。为每个请求保存待处理记录，再写入并刷新管道。可以连续发出多个独立请求。同一设备按 Host 收到请求的顺序执行。后一项写入依赖前一项结果时，应等到前一条终态再提交。例中的两个目标代表夹具清单中不同的 Endpoint。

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

## 安装与离线验收

从独立构建目录执行 `cmake --install build --component AxentControl --prefix <安装目录>`。安装目录下的 `bin` 包含两个程序，`share/axctl` 包含本手册、版本清单、发现配置、JSONL schema、固定版本的协议方法与错误注册表及示例。安装后的上位机无需源码或网络即可执行以下命令（从安装目录运行）。

```sh
bin/axctl devices --json
bin/axctl methods endpoint/mock-primary --json
bin/axctl session --jsonl < share/axctl/examples/mock.requests.jsonl
```

按 `id` 将终态与 `share/axctl/examples/mock.expected.jsonl` 比较。包内注册表描述固定版本协议，正在运行的 Host 的 `methods` 和 `describe` 决定当前设备、模块和权限可用的子集。Windows 调用对应的 `.exe`。C++ 上位机从同一版头文件重新编译后可直接链接 `axent::client`，在同一连接并发调用 `Client::call`。
