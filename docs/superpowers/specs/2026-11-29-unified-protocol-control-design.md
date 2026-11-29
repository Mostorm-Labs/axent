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
| `axctl` | 私有链接 `axent::client`。目前支持 `info` 的 JSON 输出，JSONL 管道计划在后续阶段交付。 |
| `axent::client` | 可单独构建并供 NearSync 链接。客户端头文件只暴露调用契约，AXTP runtime、出站 WS 都是私有依赖。`connect_local` 负责本地发现与按需启动，`connect` 只连接明确指定的地址。 |
| `axentd` | 作为宿主向下依赖 `axent::libaxent`，保留现有管理 WS。新增 AXTP 模式组合已有 `axent::axtp_control_endpoint` 和选定的适配器。daemon 专属的空闲回收策略、服务状态与参数留在应用目录。 |
| `axent::libaxent` | 继续提供 NearCast 进程内 Host。库的源码列表、公开头文件、传递链接与启动路径独立于两个应用及客户端库。 |

**已有代码的归属。** `src/cli/options.cpp` 已经编进 libaxent，因此新 CLI 或 daemon 的专属选项写在各自的应用目录。`src/cli/main.cpp`、`src/cli/axtpctl_main.cpp`、`src/tooling/` 继续承载已有命令。同一协议的每项设备方法只在对应的适配器实现一次，daemon 和嵌入式 Host 按需装配同一实现。现有 AXDP/TEA 骨架若需保留，则保持不可用状态或委托给该实现。每个 Host 对同一个协议绑定只注册一个可执行后端。设备路由与进程内租约复用 libaxent 的逻辑，daemon 仅增加进程寿命和热会话保留策略。确需扩展通用的 Host 或 Adapter 契约时，单独说明嵌入式需求及兼容性，并在该变更中验证现有调用方。

**CMake 与发布。** 各模块在自己的 `CMakeLists.txt` 中列举源码和依赖，根构建通过 `add_subdirectory` 选择模块。`AXENT_BUILD_AXCTL` 在具备 WebSocket 依赖的独立构建中默认开启，作为子项目时默认关闭。NearSync 可使用 `AXENT_BUILD_CLIENT=ON` 单独选择客户端库。既有 `axentd` 和 `axtpctl` 沿用各自的构建条件，NearCast 的脚本工具包继续按原目标取 `axtpctl` 产物。工具发行包的手册、schema 和平台服务模板在后续发布阶段组装。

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

## 面向 Codex 的交付

和程序一起离线分发[上位机调用手册](../../dev/AXCTL_AGENT_GUIDE.md)、[会话行格式](../../dev/axctl-session-v1.schema.json)、与构建版本一致的方法目录、各方法的参数与结果 schema 及可回放样例。CLI 将 `axctl methods <endpoint> --json` 的实际可用能力与 `axctl describe <method> --json` 的静态定义分开。Codex 先发现目标、核对副作用及参数，再发出调用。CLI 只将 JSONL 字符串 id 关联到客户端库返回的调用句柄。共享客户端库使用 runtime 的请求分配与匹配机制，按连接代次跟踪在途调用；NearSync 和 CLI 共用这一条实现路径。本地和远程仅在选择端点及本地启动策略上有区别。方法参数、结果和静态描述由同一份版本化契约生成，客户端可预检，Host 依同一契约校验并按实时设备能力及权限决定是否执行。

## 一台设备的多个协议绑定

对外暴露一个稳定的逻辑设备身份，对内维护任意多个绑定。每个绑定带有适配器、适配器内设备 ID、传输资源、在线状态及其实际支持的方法。旧设备可保留单绑定。已有 Endpoint 的单绑定唯一性仍由原表校验；新的设备聚合层持有绑定集合和对外 Endpoint，解析后把明确的适配器与其本地 ID 一起传递给路由器。

1. **归并。** 只有设备提供可跨协议验证的硬件身份，或部署显式配置了绑定关系时，才将两个发现结果归入同一设备。仅 VID/PID、相似名称或孤立的相同序列号均不足以证明同一性。热插拔分别更新绑定的可用状态，保留设备身份。
2. **选择。** 路由键为目标设备与方法。优先采用设备配置明确指定且在线的绑定，其次采用唯一可用绑定。多个候选无确定策略时返回歧义和候选协议。高级调用方可限定协议，仍需经过相同的能力及租约校验。已提交的写入超时后返回结果未知，避免另一协议重复执行。
3. **资源。** 同一 Host 内，写入互斥和固件维护租约按逻辑设备覆盖其绑定。传输占用按真实句柄或接口协调。若同一 HID 接口需要收发两种协议，需验证帧可区分且两个 SDK 均接受外部收发，再由一个所有者分发。SDK 各自强制打开同一接口时，将绑定标记为互斥并返回忙或在显式释放后切换。一个绑定离线时，其余独立绑定继续提供各自能力。

例如一台会议设备可通过 AXTP 获取身份，通过 AXDP 读写提示音量；如果 TEA 也声明音频控制，目录应说明作用域是整机、主机还是指定子设备。只有目标、参数和副作用一致的方法才可作为同一操作的候选绑定。

UVC、UAC 按设备实际支持情况接入。摄像头控制、音量和静音可映射为设备能力。视频帧和 PCM 样本由流提供者交付；控制面只协商打开、格式和关闭。这样 NearSync 可以通过同一控制契约选择设备、设置参数和打开流，音视频吞吐不会占用普通控制消息队列。

阶段、交付物和验收条件见[实现计划](../plans/2026-11-29-axctl-device-control.md)。
