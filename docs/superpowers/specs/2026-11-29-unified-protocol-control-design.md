# Axent 统一协议控制面设计草案

基线为 Axent `19ae0743b2`。本期目标是让命令行和 AXTP WebSocket 调用方操作同一组设备能力，并支持一台设备由多个协议适配器协同服务。

## 源码目录与构建边界

两个可执行程序各有应用目录，跨产品复用的客户端能力有自己的库目录。下图为目标布局，其中 `apps/axentd/`、`apps/axctl/`、`client/` 已实现首条回环只读调用。其余能力的交付状态见[实现计划](../plans/2026-11-29-axctl-device-control.md)。

```text
apps/
  axentd/                    daemon 入口、命令行配置、服务就绪和退出、端点与设备装配
    main.cpp
  axctl/                     CLI 入口、命令、JSON / JSONL 输入输出与退出码
client/
  include/axent/client/      axctl 和 NearSync 共用的客户端公开头文件
  src/                       本机实例发现与按需启动、AXTP 出站连接、请求关联
adapters/<protocol>/         按需接入的新设备后端，以独立 CMake 目标封装 SDK
providers/<provider>/        新增的音视频流或传输实现，按平台和依赖独立构建
include/axent/               现有公开头文件与嵌入式 Host API
src/                         现有库与工具源码，按各 CMake 目标显式编译
tests/                       既有测试，新应用与客户端测试按 axentd/、axctl/、client/ 归档
packaging/{macos,windows}/   各平台已有的服务注册与发布模板
docs/dev/                    随版本发布的 CLI 手册与 JSONL schema 源文件
```

| 构建目标 | 允许的依赖与职责 |
| --- | --- |
| `axctl` | 私有链接 `axent::client`。提供设备与方法目录、单次调用和单连接 JSONL 管道。 |
| `axent::client` | 可单独构建并供 NearSync 链接。客户端头文件只暴露调用契约，AXTP runtime、出站 WS 都是私有依赖。`connect_local` 负责本地发现与按需启动，`connect` 只连接明确指定的地址。 |
| `axentd` | 作为宿主向下依赖 `axent::libaxent`，保留现有管理 WS。新增 AXTP 模式组合已有 `axent::axtp_control_endpoint` 和选定的适配器。daemon 专属的空闲回收策略、服务状态与参数留在应用目录。 |
| `axent::libaxent` | 继续提供 NearCast 进程内 Host。库的源码列表、公开头文件、传递链接与启动路径独立于两个应用及客户端库。 |

**已有代码的归属。** `src/cli/options.cpp` 已经编进 libaxent，因此新 CLI 或 daemon 的专属选项写在各自的应用目录。`src/cli/main.cpp`、`src/cli/axtpctl_main.cpp`、`src/tooling/` 继续承载已有命令。同一协议的每项设备方法只在对应的适配器实现一次，daemon 和嵌入式 Host 按需装配同一实现。现有 AXDP/TEA 骨架若需保留，则保持不可用状态或委托给该实现。每个 Host 对同一个协议绑定只注册一个可执行后端。设备路由与进程内租约复用 libaxent 的逻辑，daemon 仅增加进程寿命和热会话保留策略。确需扩展通用的 Host 或 Adapter 契约时，单独说明嵌入式需求及兼容性，并在该变更中验证现有调用方。

**CMake 与发布。** 各模块在自己的 `CMakeLists.txt` 中列举源码和依赖，根构建通过 `add_subdirectory` 选择模块。`AXENT_BUILD_AXCTL` 在具备 WebSocket 依赖的独立构建中默认开启，作为子项目时默认关闭。NearSync 可使用 `AXENT_BUILD_CLIENT=ON` 单独选择客户端库。既有 `axentd` 和 `axtpctl` 沿用各自的构建条件，NearCast 的脚本工具包继续按原目标取 `axtpctl` 产物。独立构建可安装 `AxentControl` 组件，随包提供调用手册、schema、固定协议注册表与 mock 回放样例。平台服务模板由部署者按系统单独配置。

## 上位机部署与调用路径

设备接在上位机上。NearSync 和 `axctl` 共用 Axent 客户端库，均通过 AXTP over WebSocket 访问同一个独立的 `axentd` 进程。客户端库处理本地服务发现、按需启动、连接和协议版本协商。远端客户端直接连接指定的受权端点。在这条调用路径中，daemon 管理自己的设备目录、SDK 会话和句柄。NearSync 的 UI、用户偏好和业务流程归产品层，Axent 提供可独立构建和发布的客户端及设备服务。

```mermaid
flowchart LR
    agent["上位机 Codex 或脚本"] --> cli["axctl 单命令或 session"]
    cli --> client["Axent 客户端库"]
    nearSync["NearSync 客户端"] --> client
    client -->|"本机回环 AXTP WS"| daemon["axentd · 共享设备 Host"]
    remote["远程 axctl 或 AXTP 客户端"] -->|"受权 AXTP WS"| daemon
    daemon --> router["设备目录、按设备调度、租约"]
    router --> axtp["AXTP Adapter"]
    router --> axdp["AXDP Adapter"]
    router --> tea["TEA Adapter"]
    router --> usbAv["UVC / UAC 控制与流提供者（规划）"]
    axtp --> devA["设备 A"]
    embedded["NearCast 进程内 AxentHost 与适配器"] --> devA
    axdp --> devA
    tea --> devB["设备 B"]
    usbAv --> devB
```

| 使用方式 | 客户端生命周期 | 设备生命周期 |
| --- | --- | --- |
| 偶尔执行 `axctl devices --json` 或 `axctl info <endpoint> --json` | 每条命令短连接，退出后释放客户端资源 | 设备句柄由 daemon 复用 |
| Codex 运行 `axctl session --jsonl` | 一次启动、一个 AXTP 连接，stdin/stdout 每行一个请求或结果，可有多个在途请求 | 同一个 Host 管理多台设备的句柄 |
| 远程应用或远程 axctl | 同一 AXTP profile；高频调用复用长连接 | 实际下发总在设备所在上位机 |

### 默认本地连接与进程寿命

1. 首次需要设备的本地操作先发现该本地服务端点上正在运行的系统服务或当前用户的普通后台实例。通过就绪、身份和协议版本握手确认可复用；服务注册记录不代表实例在运行，探测也不能触发系统服务激活。实例正在启动时等待就绪。`--help` 等纯本地操作直接返回。
2. 确认两种实例均未运行时，默认以当前用户启动普通后台 `axentd`。即使系统服务已经安装但处于停止状态，普通设备命令也遵循此规则。只有显式服务管理操作（`axctl service start`）或管理员选定的系统启动策略才通过服务管理器启动系统服务。两种启动方式按本地服务端点协调，同一端点的并发冷启动只产生一个 axentd。显式启动系统服务时如普通实例已使用该端点，报告端点占用。认证失败、版本不匹配、端口冲突或就绪超时均返回明确错误。`--connect <url>` 仅连接指定端点。
3. `axctl` 退出只释放自己的连接和已结束的请求。按需实例在最后一个客户端离开后继续运行，空闲宽限期内可以承接下一条命令。仅当客户端、在途操作、有效外部租约、流和后台任务全部归零时才开始计时，新活动取消计时。到期后在同一份实例所有权保护下停止接收、释放空闲设备会话并退出；退出过程中到来的客户端等待交接再连接。系统服务由服务管理器管理，空闲仅触发设备资源回收。

### 产品内嵌模式

保留第二条调用路径：`NearCast → axent::libaxent → 进程内 AxentHost → Adapter → 设备`。产品显式创建和停止 Host，沿用现有会话、控制和媒体 API。这条路径独立于 daemon 的安装、发现、自启动和 AXTP WS 监听。后台实例探测仅适用于采用服务端点的客户端；本地连接错误不能触发切换到嵌入模式。本期允许 NearCast 和 axentd 同时打开并持有同一台物理设备，两者各自管理自己的会话、句柄和租约。设备打开由各自的适配器正常执行；仅因另一进程已打开设备而隐藏设备、跳过打开或返回 Busy，都属于不符合设计的行为。如果驱动或 SDK 拒绝本次打开，适配器按实际错误返回，另一进程可继续使用自己的会话。

## 会话、并发与资源所有权

- **一次设备打开，多次调用。** daemon 按需为选定的协议绑定打开 SDK 会话。同一绑定的并发首次调用共用一次打开与握手。区分请求活动租约、客户端 WS 会话、Host 持有的设备句柄；CLI 退出仅结束前两者对应的活动。设备会话在可配置空闲期内复用，通过有界缓存、空闲回收、拔出、显式释放和停服管理。Host 内的整机维护租约可阻止该 Host 的新调用，等待在途操作结束后释放空闲句柄。
- **独立设备并行。** 每个 Host 内部对同一逻辑设备按接收顺序排队执行操作，写入与维护互斥覆盖该 Host 管理的所有绑定。不同设备使用独立队列；跨设备共享一个物理接口或仅允许串行访问的 SDK 时，另按这项资源协调。设置每连接、每设备和全局的有界在途数。队列已满返回忙；排队期限包含在调用总期限内。
- **断连与重连。** 队列中仍能证明未下发的操作可撤销；已交给 SDK 的写入若失去确认，返回结果未知。重连后重新握手，再查询设备状态或任务状态。连接与设备重连各自生成新代次，迟到回包只能匹配到原请求。daemon 重启会清空缓存并重新发现设备。
- **当前代码落点。** 独立控制设备的打开和归还使用按设备的互斥锁，并在操作期间固定 Host 生命周期。嵌入式调用方继续显式释放租约。daemon 默认保留设备会话 30 秒、按需进程空闲宽限 60 秒。服务通过 `axent.getHostInfo`（Axent 私有方法 `0x7FA0`，空参数，无设备目标）报告 `service`、`apiVersion`、`instanceId` 与 `mode`，供客户端判断是否能复用。

## AXTP WebSocket 协议

新端点复用 `AxtpControlEndpoint` 及固定版本的 cpp-runtime。现有 daemon 的兼容管理入口独立保留。默认部署只监听回环；允许远程访问的部署需明确配置经认证、加密的入口和方法权限。服务端将身份及授权绑定到实际连接，并对设备目录和最终调用分别校验权限。现有端点允许多个连接共享 SID，不能以 SID 或请求中的来源 Endpoint 证明身份。

| 顺序 | 方向 | AXTP 消息 | 行为 |
| --- | --- | --- | --- |
| 1 | Host → 客户端 | Hello，op 0 | 读取协议版本 |
| 2 | 客户端 → Host → 客户端 | Identify，op 2；Identified，op 3 | 使用 Identified 返回的 sid |
| 3 | 客户端 → Host | Request，op 7 | 用 `m.dst` 选逻辑设备，用非零 uint32 `d.id` 标识请求 |
| 4 | Host → 客户端 | RequestResponse，op 8 | 以本地连接代次、sid 和 d.id 关联；status.code 为 0 表示该 RPC 成功 |
| 异步 | Host → 客户端 | Event，op 6 | 与响应分开处理，按连接的权限和订阅投递 |

下例为一次已完成握手的只读调用，sid 和 Endpoint 均为示例值。目标设备支持固定 registry 中的 `device.getInfo`。

```json
{"sid":"12345678","op":7,"m":{"src":"ep_controller","dst":"ep_device_a"},"d":{"id":1,"method":"device.getInfo","params":{}}}
```

```json
{"sid":"12345678","op":8,"m":{"src":"ep_device_a","dst":"ep_controller"},"d":{"id":1,"status":{"ok":true,"code":0},"result":{"identity":{"deviceId":"device-a"},"product":{"productType":"unknown","model":"Demo A"}}}}
```

一个连接可流水发送多个 op 7，以 d.id 分别取回结果。AXTP 调用失败用非零状态码；任务型方法收到成功的受理回包时，应按该方法契约提取任务 ID、查询最终结果。设备清单和方法目录等扩展须在固定的 registry 或显式注册的 Axent 私有方法中有定义。CLI 中的 `devices` 等命令名不能直接推导出线上方法名。

## 适配器注册与方法目录

**首版按选中的适配器公布候选方法，实际调用决定本次设备结果。** 配置或设备上报用于建立“设备支持哪些协议”的绑定，例如同一台会议终端可以绑定 AXTP 和 AXDP。设备能提供逐方法能力信息时可随绑定记录其来源；旧设备只要有配置绑定，也可以直接调用。枚举方法不会向设备发送探测性写入。

### 后台发现与 USB 支持名单

axentd 在启动时做首次扫描，随后在整个运行期间持续发现设备。常驻普通后台进程和系统服务均应在零客户端时监测插拔。沿用阶段 C 的按需进程寿命，扫描定时器和仅仅插着的设备不计作客户端活动；按需实例退出后，由下一次启动立即扫描恢复清单。无人值守、需要随时记录插拔的部署选择常驻模式。

AXDP 模块通过部署配置读取 CSV 支持名单，在内存中按数值 `(VID, PID)` 建索引。文件路径随模块或部署提供。已核对的格式参考是 NearSync `fa23df8` 的 `config/devices.csv`：匹配列为十进制 `vendorId`、`productId`，例如 A20 为 `8137,33387`（`0x1FC9,0x826B`）；当前 Axent 的 AXDP 供应商快照未附该 CSV。NearSync 各版本的附加列会变化，读取时按列名而非列位置识别必需字段。参考文件含跨品牌重复的 VID/PID，以及 `-1,-1` 占位行。忽略占位行，按 ID 对去重匹配；同一对 ID 存在多份型号描述时，保留候选或使用部署指定的品牌配置。CSV 中的产品 UI 列不参与方法注册。

部署配置由 `axentd --config <file>` 读取。按需启动可以在父进程设置绝对路径 `AXENT_DISCOVERY_CONFIG`。CSV 路径相对于配置文件所在目录解析。

```toml
[discovery]
scan_interval_ms = 2000

[discovery.axdp]
devices_csv = "catalogs/axdp/devices.csv"
```

1. **枚举。** 由 axentd 调度已启用适配器的发现。在支持的平台上，USB 插拔事件触发提前扫描，定时扫描负责补漏。每轮取得一次 USB 描述符快照，与 CSV 索引匹配；同一时间最多一轮，避免按 CSV 每一行重复枚举总线。AXDP 再按 SDK 需要的 HID usage page、usage 和接口信息选择控制接口。发现只读描述符；SDK 打开、握手和命令下发仍在选定设备后执行。[AXDP 接口筛选](../../../third_party/axdp/src/axdp_api.cpp)
2. **识别实例。** VID/PID 表明这类产品可作为 AXDP 候选。两台同款设备必须分别列出；优先用设备序列号或经核实的持久标识区分，没有可靠标识时只在本次连接内寻址。复合设备可以同时公布 AXDP、AXTP、UVC 或 UAC 绑定，按各适配器自己的接口证据确认。匹配 CSV 不代表设备已实现 AXDP 的每个函数。
3. **更新清单。** 完整扫描成功后按适配器对比上一份快照，原子发布新增、更新及离线绑定。重复扫描不重复注册。拔出时退役对应绑定及旧会话；同设备的其他在线接口仍可用。枚举失败与成功枚举到零台设备分别处理：失败时保留上次快照并标示陈旧，成功扫空才将缺失绑定标为离线。读 `devices` 使用最新快照。配置或名单更新在完整校验后替换上一份有效索引。

D0 中，`discover_devices()` 读取缓存，`refresh_devices()` 触发发现源枚举。每个适配器单独发布本轮结果。枚举出错时，`discovery_errors()` 给出陈旧快照的适配器名和错误原因；错误状态变化和恢复写入 daemon 日志。macOS 通过 IOKit 插拔通知提前唤醒扫描，Windows 和 Linux 使用定时扫描。内置 mock 在启动时登记。部署配置在进程启动时读取，已配置的 CSV 可原位替换。设备拔插之间至少须有一次成功扫描才能观察到断开。

### 注册与调用

| 谁提供信息 | 注册什么 | 谁负责执行 |
| --- | --- | --- |
| 安装配置或设备发现 | 目标 Endpoint、协议、该协议下的设备标识及绑定来源 | axentd 将绑定连接到已启用的适配器。只有声明、没有已安装适配器时，保留为不可用绑定。 |
| AXTP 适配器 | 从本版本 AXTP 的生成注册表读取设备侧可转发方法的名称、协议 ID、参数和结果 schema | 复用 runtime 的通用 RPC 转发。标准 `device.getInfo` 是方法，`device.info` 是对应的协议能力名。 |
| AXDP 适配器 | 从自身接入的 SDK 接口导出可调用方法、参数、结果及完成条件 | 由适配器将方法映射到实际 SDK 函数，关联返回值或设备回调。SDK 的 C++ 接口映射只在这个适配器维护。 |
| UVC、UAC、TEA 或后续厂商适配器 | 由各自模块导出方法描述和执行入口，例如摄像头属性或音频静音 | 模块可由独立仓库或安装包交付；设备 SDK 和协议编解码留在模块中。 |

axentd 装配已启用的适配器，取得版本化的方法描述与调用入口，向当前 Host 的 Broker 发布一份运行时注册快照。Broker 按 `目标 Endpoint + 方法 + 可选适配器限定` 查表，将请求交给选中绑定的适配器。配置引用已安装模块的标识，设备上报引用协议标识；两者都无需提供可执行代码。首版在启动时从部署提供的适配器工厂注册。仓库外的模块可在构建该发行版时链接进宿主，配置选择其中启用的模块；新协议不需要修改 Broker 或 CLI。已有适配器能按名称或协议 ID 转发的操作可以只增加描述，新的编码、传输或原生 SDK 函数仍由适配器实现。设备上下线只更新绑定。后续若要求安装新模块后无需重新链接宿主，可再引入进程外加载或稳定的插件 ABI。

**对外结果按调用边界定义：**

| 情况 | 对外行为 |
| --- | --- |
| AXTP 注册方法已发往设备，设备答复方法不存在、未实现或不支持 | 返回“设备不支持”，复用现有 `ControlStatus::NotSupported` 映射。其他 AXTP 错误沿用各自的处理。 |
| AXDP SDK 调用返回错误、回调报告错误，或截止时间内没有取得该接口约定的有效结果 | 统一返回“设备不支持”。SDK 原始错误或等候回调超时的原因留在适配器诊断中。 |
| AXDP 收到有效值或接口约定的成功确认 | 按方法的结果 schema 返回。音量 `0`、静音 `false` 都是有效值。对异步读，提交成功后仍需等待对应结果回调。 |
| 调用尚未进入适配器，例如目标不存在、适配器未安装、参数错误或权限拒绝 | 分别按目标、可用性、参数和权限返回错误，便于客户端采取相应操作。 |

“设备不支持”使用已有 AXTP 响应码 `0x0003`，CLI 机器码为 `not_supported`。它描述本次对外结果。AXDP 写入已下发但没有确认时，客户端应保留“是否已生效未知”，禁止自动重发或换协议再写。一次无回包不能作为永久删除方法的依据。示例：读取提示音量时，适配器调用 `getPromptToneVolume()`，收到 `onGetPromptToneVolume(0)` 即成功返回零；SDK 报错或回调超时均返回 `not_supported`。[AXDP SDK 接口](../../../third_party/axdp/include/axdp_api.h)

**D0 实现入口。** 独立模块以 `AdapterRegistration` 提供适配器实例、版本和方法描述。运行中的 `AxentHost::register_adapter()` 接受注册并触发首扫。宿主可用 `registered_adapters()` 检查已安装模块和 `binding_source`（例如 `usb_vid_pid_catalog`），用 `candidate_methods(endpoint)` 读取当前绑定的候选，设备真实响应决定调用结果。AXTP 描述中的参数和结果 schema 名引用固定版本的 registry。AXDP 生产工厂提供 USB 发现及实际 Alpha/Beta SDK 调用。阶段 E 的模拟 HID 验收覆盖 SDK 发包、回调和设备级归组。阶段 D 已通过 AXTP 将设备与方法查询发布给客户端。线上方法、权限和调用报告示例见[上位机调用手册](../../dev/AXCTL_AGENT_GUIDE.md)。[公共注册契约](../../../include/axent/core/adapter_registration.hpp) · [Host 接口](../../../include/axent/host/axent_host.hpp) · [AXDP 模块](../../../adapters/axdp)

## 面向 Codex 的交付

和程序一起离线分发[上位机调用手册](../../dev/AXCTL_AGENT_GUIDE.md)、[会话行格式](../../dev/axctl-session-v1.schema.json)、与模块版本一致的方法目录、参数与结果 schema 及可回放样例。`axctl methods <endpoint> --json` 列出绑定适配器可尝试的方法及其来源，`axctl describe <method> --json` 给出方法定义。Codex 先选目标和方法、核对参数及副作用，再以实际调用结果判断设备响应。CLI 只关联 JSONL 字符串 id 与本地调用句柄；AXTP 请求关联由共享客户端库与 runtime 负责。Host 校验同一版本的契约、目标绑定和权限。

## 一台设备的多个协议绑定

对外暴露一个稳定的逻辑设备身份，对内维护任意多个绑定。每个绑定带有适配器、适配器内设备 ID、传输资源、在线状态及其适配器提供的候选方法。旧设备可保留单绑定。已有 Endpoint 的单绑定唯一性仍由原表校验；新的设备聚合层持有绑定集合和对外 Endpoint，解析后把明确的适配器与其本地 ID 一起传递给路由器。

1. **归并。** 只有设备提供可跨协议验证的硬件身份，或部署显式配置了绑定关系时，才将两个发现结果归入同一设备。仅 VID/PID、相似名称或孤立的相同序列号均不足以证明同一性。热插拔分别更新绑定的可用状态，保留设备身份。
2. **选择。** 路由键为目标设备与方法。优先采用设备配置明确指定且在线的绑定，其次采用唯一可用绑定。多个候选无确定策略时返回歧义和候选协议。高级调用方可限定协议，仍需经过相同的能力及租约校验。已提交的写入超时后返回结果未知，避免另一协议重复执行。
3. **资源。** 同一 Host 内，写入互斥和固件维护租约按逻辑设备覆盖其绑定。传输占用按真实句柄或接口协调。若同一 HID 接口需要收发两种协议，需验证帧可区分且两个 SDK 均接受外部收发，再由一个所有者分发。SDK 各自强制打开同一接口时，将绑定标记为互斥并返回忙或在显式释放后切换。一个绑定离线时，其余独立绑定继续提供各自能力。

例如一台会议设备可通过 AXTP 获取身份，通过 AXDP 读写提示音量；如果 TEA 也声明音频控制，目录应说明作用域是整机、主机还是指定子设备。只有目标、参数和副作用一致的方法才可作为同一操作的候选绑定。

UVC、UAC 按设备实际支持情况接入。摄像头控制、音量和静音可映射为设备能力。视频帧和 PCM 样本由流提供者交付；控制面只协商打开、格式和关闭。这样 NearSync 可以通过同一控制契约选择设备、设置参数和打开流，音视频吞吐不会占用普通控制消息队列。

阶段、交付物和验收条件见[实现计划](../plans/2026-11-29-axctl-device-control.md)。
