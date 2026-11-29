# Axent 统一协议控制面设计草案

基线为 Axent `19ae0743b2`。本期目标是让命令行和 AXTP WebSocket 调用方操作同一组设备能力，并支持一台设备由多个协议适配器协同服务。

## 上位机部署与调用路径

设备接在安装了 Codex 的上位机上。`axentd` 由用户或系统服务显式启动一次，在分配给它的设备范围内持有一个长期运行的 Host。本机 `axctl` 默认连接其回环端点。远端的 `axctl --connect <url>` 和第三方 AXTP 客户端连接同一宿主开放的受权端点。CLI 的依赖只包括命令行、协议客户端和出站传输。适配器、SDK 和设备句柄归 daemon 所有。

```mermaid
flowchart LR
    agent["上位机 Codex 或脚本"] --> cli["axctl 单命令或 session"]
    cli -->|"本机回环 AXTP WS"| daemon["axentd · 常驻 Host"]
    remote["远程 axctl 或 AXTP 客户端"] -->|"受权 AXTP WS"| daemon
    daemon --> router["设备目录、按设备调度、租约"]
    router --> axtp["AXTP Adapter"]
    router --> axdp["AXDP Adapter"]
    router --> tea["TEA Adapter"]
    axtp --> devA["设备 A"]
    axdp --> devA
    tea --> devB["设备 B"]
```

| 使用方式 | 客户端生命周期 | 设备生命周期 |
| --- | --- | --- |
| 偶尔执行 `axctl devices --json` 或 `axctl info <endpoint> --json` | 每条命令短连接，退出后释放客户端资源 | 设备句柄由 daemon 复用 |
| Codex 运行 `axctl session --jsonl` | 一次启动、一个 AXTP 连接，stdin/stdout 每行一个请求或结果，可有多个在途请求 | 同一个 Host 管理多台设备的句柄 |
| 远程应用或远程 axctl | 同一 AXTP profile；高频调用复用长连接 | 实际下发总在设备所在上位机 |

本地端点由上位机安装配置提供，也可通过 `--connect` 显式选择。服务未启动或连接失败时，CLI 返回结构化错误；自动启动另一个所有者或退回本机直连会产生设备争用。既有 `axtpctl` 的直连诊断功能独立使用，真机须分配给一个实际所有者。旧 NearCast 的进程内租约无法和独立 daemon 自动仲裁。

## 会话、并发与资源所有权

- **一次设备打开，多次调用。** daemon 按需为选定的协议绑定打开 SDK 会话。同一绑定的并发首次调用共用一次打开与握手。区分请求活动租约、客户端 WS 会话、Host 持有的设备句柄；CLI 退出仅结束前两者对应的活动。设备会话在可配置空闲期内复用，通过有界缓存、空闲回收、拔出、显式释放和停服管理。整机维护可阻止新调用，等待在途操作结束后释放空闲句柄。
- **独立设备并行。** 首版对同一逻辑设备按接收顺序排队执行操作，整机写入与维护互斥覆盖它的所有绑定。不同设备使用独立队列；跨设备共享一个物理接口或仅允许串行访问的 SDK 时，另按这项资源协调。设置每连接、每设备和全局的有界在途数。队列已满返回忙；排队期限包含在调用总期限内。
- **断连与重连。** 队列中仍能证明未下发的操作可撤销；已交给 SDK 的写入若失去确认，返回结果未知。重连后重新握手，再查询设备状态或任务状态。连接与设备重连各自生成新代次，迟到回包只能匹配到原请求。daemon 重启会清空缓存并重新发现设备。
- **当前代码落点。** daemon 已构造 `AxentHost`，现有 `AxentHost::acquire_session` 的打开流程使用 Host 级分派锁，`release_session` 会在最后租约释放后重置 AXTP 会话。新 daemon 路径需在设备级协调首次打开、跨命令保留可回收的会话，并验证慢设备握手不会阻塞其他设备。保留嵌入式调用方显式释放租约的既有语义。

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

和程序一起离线分发[上位机调用手册](../../dev/AXCTL_AGENT_GUIDE.md)、[会话行格式](../../dev/axctl-session-v1.schema.json)、与构建版本一致的方法目录、各方法的参数与结果 schema 及可回放样例。CLI 将 `axctl methods <endpoint> --json` 的实际可用能力与 `axctl describe <method> --json` 的静态定义分开。Codex 先发现目标、核对副作用及参数，再发出调用。CLI 将 JSONL 的字符串 id 映射为该连接的 AXTP 整型请求 ID；请求结果可乱序，设备执行状态和重试条件应体现在机器可读字段中。

## 一台设备的多个协议绑定

对外暴露一个稳定的逻辑设备身份，对内维护任意多个绑定。每个绑定带有适配器、适配器内设备 ID、传输资源、在线状态及其实际支持的方法。旧设备可保留单绑定。已有 Endpoint 的单绑定唯一性仍由原表校验；新的设备聚合层持有绑定集合和对外 Endpoint，解析后把明确的适配器与其本地 ID 一起传递给路由器。

1. **归并。** 只有设备提供可跨协议验证的硬件身份，或部署显式配置了绑定关系时，才将两个发现结果归入同一设备。仅 VID/PID、相似名称或孤立的相同序列号均不足以证明同一性。热插拔分别更新绑定的可用状态，保留设备身份。
2. **选择。** 路由键为目标设备与方法。优先采用设备配置明确指定且在线的绑定，其次采用唯一可用绑定。多个候选无确定策略时返回歧义和候选协议。高级调用方可限定协议，仍需经过相同的能力及租约校验。已提交的写入超时后返回结果未知，避免另一协议重复执行。
3. **资源。** 写入互斥和固件维护租约覆盖整个设备。传输占用按真实句柄或接口协调。若同一 HID 接口需要收发两种协议，需验证帧可区分且两个 SDK 均接受外部收发，再由一个所有者分发。SDK 各自强制打开同一接口时，将绑定标记为互斥并返回忙或在显式释放后切换。一个绑定离线时，其余独立绑定继续提供各自能力。

例如一台会议设备可通过 AXTP 获取身份，通过 AXDP 读写提示音量；如果 TEA 也声明音频控制，目录应说明作用域是整机、主机还是指定子设备。只有目标、参数和副作用一致的方法才可作为同一操作的候选绑定。

阶段、交付物和验收条件见[实现计划](../plans/2026-11-29-axctl-device-control.md)。
