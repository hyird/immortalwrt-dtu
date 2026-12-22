# edgenode for OpenWrt

This directory contains a Linux-only C daemon and an OpenWrt package recipe. It has no C++
runtime, full protobuf runtime, or database dependency. This package repository is the
sole source location for the OpenWrt node implementation and its node-side tests.

## Modbus TCP 采集网关

平台连接待审批时仍可查询本网关及该平台的点位。节点只在审批通过后接受设置和排序请求，包括关闭网关；待审批期间发送的变更不会排队，获批后需重新提交。

支持的管理平台可通过“边缘节点 → Modbus 网关”读取和保存节点的开关、OpenWrt 逻辑接口、端口及从站 ID，无需重启。Hello 的 `supports_modbus_gateway = 42` 保留既有读取能力，`supports_modbus_gateway_config = 44` 同时声明逻辑接口配置与可配置从站 ID 能力；新增设置字段 `unit_id = 4`，消息字段 `91/92` 及协议版本不变，兼容旧平台与 0.3.70 的其他协议。旧平台省略 `unit_id`（线值 0）按 1 应用，非零必须为 1..247，不截断。设置先校验监听器和地址表，再持久化 UCI 并切换；失败保留旧配置。

平台还能分页读取自己已下发的全部点位信息及真实主映射，包括派生点、停用点及文本/图片点。主映射不存在时 `hasMapping=false`、`valueWords=0`、`registerType` 为空，不把内部持久身份展示成主地址。每页最多 8 项；不返回其他平台的点位，查询不触发采集或写入地址表。数值以字符串回传，保留 64 位整数精度。名称和单位来自当前已生效配置快照；页面按需读取，不新增轮询；网关关闭时仍保留点位列表及准确状态。

`supports_modbus_gateway_order = 43` 单独声明手动排序能力。支持的平台按寄存器区分组展示表格，组内拖放确认后保存目标顺序；节点按包含真实主地址的当前平台映射 SHA-256 拒绝旧快照，校验全部地址和布局后原子保存并切换，失败不切换且不丢缓存。排序请求仍用旧持久身份 token，只在同一寄存器区的参与身份槽位间排列，拒绝 Bool/数值混排；未参与身份的内部 token 不变，但两个连续数值视图会重新压紧，因此后续点位（包括其他平台）的主地址可能变化，旧摘要随之失效。缓存随身份移动。成功后关闭旧 Modbus 连接，PLC/组态需同步更新地址；普通页面排序与分组不改变映射。

0.3.87 起，`edgenode.node.modbus_gateway_interface` 只能保存已配置的 OpenWrt UCI 逻辑接口名（如 `lan`），不能提交物理设备名（如 `br-lan`、`eth0`），关闭网关时也执行相同校验。复用网络能力枚举的 static/dhcp 逻辑接口及设备解析，运行时通过 netifd ubus 的 `l3_device`/`device` 绑定真实设备；接口未上线、删除、改名或 UCI 与运行态设备尚不一致时停止监听，并返回具体原因。网络配置提交及 `network.interface`/`config.change` 事件驱动重新解析，不增加定时轮询；事件订阅断开时关闭监听，需重启服务恢复订阅。启动时，旧物理设备配置（包括旧的空值硬件 LAN 回退）仅在唯一已配置逻辑接口匹配时迁移，并以一次 UCI 提交原子保存，保留启停状态；未知或歧义配置保持原值并停止监听，绝不选择其他接口。新安装默认逻辑接口为 `lan`。端口 `modbus_gateway_port` 默认 `502`；从站 ID `modbus_gateway_unit_id` 默认 `1`，允许 `1..247`，非法 UCI 值拒绝加载。全部功能码均校验配置 ID，响应保留请求 ID；错误 ID 沿用关闭 TCP 连接的契约。切换 ID/映射会关闭旧连接和排队请求，在途命令完成后不得继续执行旧 PDU 的后续写点。默认关闭，不修改防火墙；03/04 映射紧凑数值，01/02 映射紧凑 Bool 数据值，图片及文本不转换为数值。

0.3.86 起，03/04 仅按配置类型为已启用、受支持的非 Bool 数值从零连续分配：Int16/UInt16 为 1 字，Int32/UInt32/Float32 为 2 字，Int64/UInt64/Double 为 4 字；多字高位在前，南向源字节序不影响网关输出，也不再作为网关展示列。01/02 单独为 Bool 从位地址 0 连续分配，不占数值寄存器，也没有数值区 Bool 镜像。没有整点预留区间，类型宽度由配置确定，不随首次采样或无效样本漂移。CSV `/tmp/edgenode-modbus.csv` 导出实际 `register_type,address,words`（零基地址，Bool 的 words=1 表示一位）。整数保留完整精度；有倍率换算的 16/32 位整数及十进制结果映射为 Double，防止小数截断；越界或浮点溢出标记无效。质量与采样时间仅作为平台点位信息，不占寄存器；质量 `0/1/2/3` 分别为未采集/有效/无效/超时，超时采用设备 `online_timeout_sec`，缺省 900 秒。

0.3.88 起，已启用设备与端点的合法派生点也参与上述连续分配、排序、导出及配置原子替换：数值派生固定为 Double（4 字），`boolean_result` 派生为离散输入位，不挤占数值区。直接复用采集 Worker 内现有表达式/窗口计算结果，经同一隔离平台的 sample 事件更新缓存；普通采集、写后回读、SL651 上报、外部 IO 及派生过期均使用这条链路，不向平台拉值，也不另算网关副本。原始上报模式仍保持原报文，仅在网关启用时本地计算并更新派生缓存，不额外发送派生过期报文。首次采集前、重启及配置替换后寄存器默认为零；计算失败、输入缺失或过期也清零并保持无效质量，不冒充有效零值。派生点始终只读，05/06/0F/10 忽略其写入但正常 ACK，不改变同一网关物理点及 DO 的真实可写行为。停用、删除、恢复及重排使用与物理/IO 点相同的持久身份与紧凑地址生命周期。沿用现有 `DerivedPointConfig` 与 `ModbusGatewayPoint` 字段，无协议字段或能力位变更，0.3.70 其他协议与升级链路不变。

0.3.89 起，Hello `supports_derived_output_types = 45` 声明派生输出类型能力；`DerivedPointConfig` 追加 `data_type = 14`、`rounding = 15`，旧字段编号不变。标准类型为 BOOL、INT8/UINT8、INT16/UINT16、INT32/UINT32、INT64/UINT64、FLOAT32、FLOAT64；省略类型仍按 `boolean_result` 使用 BOOL/FLOAT64，FLOAT64 内部沿用 Double 编码。整数默认 `round`（半值远离零），也可选 `truncate`（向零）；先舍入后校验范围，64 位采用排他上界避免转换溢出。BOOL 与 `boolean_result` 必须一致，未知类型、非法舍入及非整数附带舍入均拒绝配置，保留当前生效快照。表达式与窗口仍按 double 计算，转换后的真实 signed/unsigned/float 值用于上报、链式输入和网关；FLOAT32 真实量化到 binary32，越界为 `overflow` 无效质量，不钳位。网关按实际类型分配 1/2/4 字，INT8/UINT8 分别符号/零扩展到单个 16 位字，不打包；BOOL 独立位区。`sourceType` 保留标准名称，8 位 `valueType` 复用 Int16/UInt16。现有采样事件链、失效清零及只读写 ACK 行为不变。

这是对旧 03/02/04 外部地址布局的明确变更，旧 04 十字类型/质量/时间视图已移除，不再作为迁移寄存器区保留。升级前导出映射，并按升级后节点实际返回的 `valueAddress/valueWords/registerType` 更新 PLC/组态；不要按旧 `address+2`、`address/10` 或统一 64 位推算。内部 `address/words` 的十字数值仅兼容已部署排序协议的身份 token，不是实际从站区间。旧 0.3.70 的其他设备协议保持原样。

01、02、03、04 在完整 `0..65535` 范围内，所有合法的未映射、禁用、删除范围均成功返回零；允许跨已映射区末尾/空区读取，空表也如此。03/04 每次 1–125 字，01/02 每次 1–2000 位；起址加数量大于 65536 返回异常 02，零数量、超量或错误 PDU 长度返回异常 03。不能仅凭零值判断采集质量。

支持 05/06/0F/10 写入，与 Bool/数值紧凑地址对应。只读点及未映射地址忽略写入并正常响应，原样本/零值不变；可写点经节点真实命令与回读链完成后响应，不能改缓存冒充成功。05 只接受 0000/FF00，0F 每次 1–1968 位，10 每次 1–123 字，字节数必须精确匹配。部分字写使用有效的已采样原生值合成其余字；没有有效历史样本则异常 04，完整覆盖不要求历史样本，NaN/Inf 异常 03。整个 PDU 先验证，再逐点执行真实写入；多点写不承诺原子回滚，不自动重放已提交写入。真实执行失败异常 04，资源/队列忙异常 06，未知功能异常 01。网关缓存始终只跟随实际采集/回读样本更新。

同一平台、同一设备的可写点位 ID 必须唯一。旧配置仍可加载和采集；有歧义的可写映射显示 `ambiguous_write`，涉及该映射的写请求在整包预验证时返回异常 04。请为不同物理地址分配独立 ID。部分字写在预验证和实际执行时均检查样本时效，排队期间已超时的样本也不能用于合成。

网关写值与读值使用相同工程单位：按现有采集解码规则反向换算为南向原始值，再走原命令与回读链。例如 UINT16、`scale=0.1` 写入 Double `12.5`，南向写入 `125`。零倍率、越界及不能按配置精度读回的值在整个 PDU 的预验证阶段拒绝（异常 03），不会先写前面的合法点。8/64 位整数沿用解码器不应用倍率的既有语义，BCD 沿用自身 `digits` 定点格式；平台原有 `CommandRequest` 原始值写入接口不变。

`/etc/edgenode-modbus.map` 持久化内部排序身份并列入包配置保留清单，最多保留 6553 个身份；删除后恢复相同身份可重用内部 token。不要删除或手工重排该文件。实际主映射按当前启用、受支持身份顺序重新压紧，配置增删、停启、类型宽度变化及重排可能改变后续主地址；没有主映射的身份不制造空洞。文件损坏、写入失败、容量耗尽或与南向监听端口冲突时拒绝新配置。重启或配置切换后重新采集值缓存；配置未变时重算的主地址保持一致。采集进程异常退出会使已有值失效；本地样本事件受阻会记录错误，旧值按超时规则失效。

寄存器读取在主事件循环完成，只读缓存，不触发南向请求，也不另设每秒刷新。普通采集读取间隔优先使用非零 `io_interval_ms`，否则使用平台下发的 `report_interval_sec * 1000`；每次真实采集完成后经本地样本事件立即更新网关，写后回读及快读窗口的真实样本同样更新缓存，窗口结束恢复普通周期。最多 8 条连接，支持分包及连续请求，30 秒未完成请求/响应时关闭连接。原始上报模式复用固件解码器更新缓存，平台报文保持原格式。主机测试入口为 `edge_modbus_gateway`；发布前还需 Linux 网络测试及实际固件验收。

客户端发送完整 ADU 后可 `shutdown(SHUT_WR)` 并继续接收响应；FIN 不取消已接收的完整请求，缓冲中的完整请求按序处理后关闭，不完整 ADU 遇 EOF 直接关闭。普通 `close()` 与写半关闭在 TCP FIN 上无法区分，因此不能依赖 FIN 撤销已提交写入；RST、明确连接错误及请求截止仍会阻止后续写点。

Linux 主机测试在 CMake 配置时增加 `-DEDGENODE_GATEWAY_NETWORK_TESTS=ON`（需要 libev、libuci、libubus、libubox 开发文件和 Python），随后运行 `ctest --output-on-failure -R 'edge_modbus_gateway|edge_acquisition|edge_protocol|edge_derived'`。网关回归覆盖混合原生宽度、01/02 与 03/04 数值镜像、空表与跨尾部零值、65535 边界、停用/删除/重启/重排、旧快照与保存失败、写 PDU/类型/部分字预验证、实际 TCP 分包及只读忽略写入；派生回归复用现有 native、TCP fixture 及真实采集写入链，覆盖数值/布尔与物理/IO 连续地址、实际计算及回读变化、失败/过期清零、原始报文隔离、只读写 ACK、元数据快照和生命周期。另含实际 MBAP ID 247 各功能码响应、错误 ID 断连、非法 ID 不截断、真实 UCI 默认值/持久化回读/物理名拒绝/唯一迁移/歧义/逻辑删除改名边界，以及 ID 切换时排队与在途写不重放。真实可写点还须经过 TCP→采集命令→南向写及回读链路。发布前仍需三个 profile 的完整固件构建和实际设备验收。

修复回归另覆盖真实 libuci 的网络备份覆盖恢复、导入/提交/reload 失败保留备份，工程值逆换算及真实南向写后回读、批量非法值零执行、TCP 半关闭和 RST 取消。`edge_runtime` 使用可控单调时钟模拟确定性的 I/O/入队耗时，检查默认和显式读取周期不会丢掉本应上报的新样本。

## 可用性与故障恢复

- 平台心跳、网络确认和网关设置不再同步等待 ubus 或连接流量查询。ubus 重启后自动重新订阅并核对网关绑定；查询期间接口变化时拒绝旧设置，请重新提交。
- 启动和重载时后台读取 UCI 和 DTU 检查点。采集配置按平台排队，网关映射与配置保存完成后才启用新任务并回复平台；保存失败则恢复旧任务。
- 外部 IO 订阅变化通知，保留设备指定的采样周期和写后回读。断连时按点位采样期限使旧值失效，不等重连；旧服务无通知时随心跳按需刷新。重连平台时重新识别外设服务。VPN 流量在心跳和升级前按需读取。
- 网络回滚写入超时会终止本次尝试；恢复失败保留备份。每个平台可保留 8 笔网络变更记录，断线后重连按序补发。队列满时只限制该平台发起变更；作为观察方时保留已有记录，新通知无法入队会记日志，不阻塞其他平台。看门狗的启动和重启动作不等待日志服务。
- 配置提交期间重连，重发同版本、同摘要的提交即可接收结果，不会重复执行。发送拥塞时，配置和网关应答按连接暂存，最多 32 条、合计 64 KiB；超限时关闭该连接，重连后可查询网关或重发配置确认状态。
- GPIO 读写异常后自动重读，不重放输出操作。终端输入持续堵塞时只关闭对应终端，不影响其他平台。
- 重启时分批恢复积压消息，并核对临时配置和持久化检查点。升级分块写完才请求下一块；校验超时或交接前异常退出时，保留交接保护期并恢复已移走的覆盖版程序。
- 运行状态按变化合并写入，LuCI 与看门狗按快照时间补算消息年龄。主循环独立报告健康状态，平台空闲时不依赖状态文件反复更新。
- 采集切换先排空已接收的写任务和待提交样本。超时则恢复原任务；禁用外部 IO 不丢弃待提交样本。SL651 内容无效的报文不予确认，也不阻止同链路后续报文。
- 日志被占用时跳过本次写入，查询返回忙。升级前检查临时空间，空间不足则拒绝升级，不靠批量删除遥测腾出空间。服务重载后重新跟踪正在校验的升级。

完整主机恢复回归启用 `EDGENODE_WS_TRANSPORT_TESTS=ON` 和 `EDGENODE_GATEWAY_NETWORK_TESTS=ON`，
需要 libev、libwebsockets、libuci、libubus、libubox、mbedTLS 开发文件及与生成版本一致的 nanopb。
新增 `edge_ws_vpn`、`edge_ws_vpn_report`、`edge_firmware_transfer` 分别覆盖作业阻塞/超时/代际清理/
全局变更互斥、能力补报背压恢复，以及真实文件锁/断线偏移/离线超时/校验失败后的升级恢复。

- 采集看门狗单独读取主采集 Worker 的进度时间戳；业务 IPC 积压不会掩盖新进度，独立 DTU 流量也不能掩盖停滞。
  120 秒无进度时恢复 Worker，单轮父进程业务 IPC 最多处理 64 个事件。
  TCP Server 每轮可清理最多 32 个心跳帧或 20 ms；耗尽预算时延后尚未发送的请求，不误报设备无响应。
- Modbus 网关遇到短时 accept 资源不足保留监听 socket，按 100 ms 至 5 s 退避恢复；
  监听器损坏时按原接口和端口重建，同一接口的网络事件不会中断退避重试。
  关闭时取消旧恢复任务；重新绑定与映射替换不重放已提交的真实写命令。
- 网络变更只有在系统 reload 成功后，才由发起平台回复本次探测确认。reload 失败或未确认则回滚；
  后台回滚失败会重试并报告，最终失败时保留原备份供恢复，但不再把升级和 VPN 永久标记为忙。
- VPN 的恢复、能力查询、配置、停机和流量查询改为单并发的独立进程组作业，
  不在主事件循环等待外部命令。作业最多 60 秒，排队配置最多 120 秒；
  卡住时取消整个作业进程组，清理后恢复服务。reload 在父进程先保留 OFD 清理屏障，
  新一代作业必须等待旧清理完成，避免迟到清理删除新配置。平台会话及流量 ACK 状态仍各自隔离；
  子进程仅合并新计数，不覆盖等待期间已处理的 ACK。VPN 公钥异步缓存就绪后补报，
  发送背压时保留待报状态，在连接恢复可写时重试。
  恢复保留各平台上次生效的隧道配置，排队的新配置被拒绝时不会妨碍正常隧道恢复；
  首次生成的 VPN 密钥只在完整写入后发布。
  VPN 全局变更与网络应用/确认窗口、固件升级互斥；忙时返回明确失败或保留有界排队，
  不允许后台 VPN 作业并发修改升级或网络恢复所依赖的系统状态。
- Linux 随机数获取使用非阻塞 getrandom；熵未就绪时密钥生成安全失败并重试，不使用未就绪随机池降级生成密钥。
  采集报文 ID 的非密钥回退使用 PID 和递增序号，避免同毫秒及 Worker 切换时重复。
- 平台上报保留原 outbox ACK、重连补发及容量限制；WS 传输回归验证暂停子进程、填满包数/字节队列、
  恢复后完整排空并成功发送新消息。终端每轮输入 flush 最多四次写调用，满队列仅暂停本会话，
  读端恢复后继续并确认，保留既有 15 秒输出 ACK 截止。
  发送信用归还和 Worker 进度不占业务消息配额，但每轮 IPC 总事件仍有上限，
  避免双向流量与队列恢复时信用通知挤占接收预算、误触发 IPC 过载断线。
- 固件 WS 下载保持认证平台通道、有界分块和背压，重连从已有偏移继续。发起平台离线时仍检查既有
  30 分钟无进展超时，失败状态保留，释放全局升级锁后其他平台可以发起升级。
  最终状态在 WebSocket 队列满时保留并重试。
  HTTP/WS、HTTPS/WSS、协议字段、旧平台升级兼容路径和 TLS 策略不变。

这些机制不代表绝对 100% 可用：断电、内核/存储故障、平台不可达及无限期离线超出软件隔离边界；
有限 outbox 不能保证无限期无损缓存。真正刷写固件和重启必然存在服务中断，终端不可跨系统重启存活。
本次主机验证不等于三个设备 profile 的完整固件构建或实机刷写验收。

## 平台传输故障隔离（0.3.80）

- 每个平台使用独立网络子进程运行 DNS、TCP、TLS、WebSocket 和压缩处理。
  子进程卡住或退出只触发对应平台的断线／重连，不在主事件循环内执行库连接或销毁。
  主进程退出时，内核同时终止网络子进程；正常停止及重连使用非阻塞回收。
- 主进程与每个平台通过独立的非阻塞 `SOCK_SEQPACKET` 通道通信。
  发送队列端到端限制为 256 KiB／256 条，只有网络子进程完成 LWS 写入后才归还额度，
  IPC 转交不提前释放额度；原有 64 KiB 业务节流继续生效。IPC 内核发送缓冲分别设置为 64 KiB
  （Linux 实际计账会加倍）；单条业务消息仍限制为 16 KiB。
  主进程每 10 ms 最多处理每个平台的四条入站消息，避免消息洪泛独占分发。
  入站通道过载会断开对应平台；已入 outbox 的可靠消息继续按原 ACK／重连机制补发。
- 子进程每秒报告自身事件循环进度。连接阶段 30 秒、已连接阶段 10 秒没有进度时，
  只终止该平台的网络子进程并通知既有重连机制；这不替代平台握手、ACK 和 WS 保活。
- HTTP/WS、HTTPS/WSS、permessage-deflate、平台协议、终端及固件分块接口保持兼容；当前 TLS 证书策略见下文。
  IPC 增加约一个至两个 10 ms 调度周期的传输延迟；额外进程和缓冲需要在目标设备验证内存余量。
- 入站消息独立解码和释放，不再复用全局出站缓冲区，避免异常文本／空消息释放旧出站数据，
  也避免发送回复时覆盖仍在处理的请求。流量统计通过仅在连接回调期间借用的 socket FD
  获取真实连接信息；回调结束立即关闭副本，不保留失效连接。
- 隔离边界是平台连接和消息状态。采集调度器、物理 I/O、设备网络、固件升级及系统资源
  按设计继续共享，所有业务处理仍由主进程协调；不承诺整机资源耗尽或设备变更无全局影响。
- `edge_ws_isolation` 使用同一应用进程同时连接健康与故障平台，验证同步连接卡住、
  SIGSTOP、SIGKILL、队列满、回调内销毁、消息洪泛、超大消息、子进程进度超时、
  WSS 在自签名、主机名不符、已过期及尚未生效证书下的实际收发；测试还启用 libev 子进程回收以覆盖与主程序的兼容性。
- `edge_ws_application_compile` 同时编译真实主程序接入代码。
  `tests/edge_platform_e2e.py` 在独立网络／挂载命名空间中运行最终固件的 EdgeNode，
  同时对接 HTTP 和 HTTPS 模拟平台并打开两个真实 PTY。故障平台被冻结、崩溃、发送文本、
  空消息和错误平台身份时，验证健康平台不重连、终端 PID／变量不变、上报持续正常。
  使用最终解包 rootfs 的一次性副本运行；测试只修改副本配置和信任库，不连接生产平台或刷机。

## 本地故障诊断（0.3.68）

- `/tmp/edgenode/logs/acquisition.log` 默认记录全部六种采集协议：SL651、Modbus RTU/TCP、S7、MC、FINS、DLT645。记录配置应用、连接和握手、帧解析、测点不完整、读错误、报告构造和 Worker IPC、父进程 outbox 入队／发送及 ACK 超时；写命令失败仅记录结果及“已开始／已确认”标志，不把超时记成确定未执行。被动 SL651 收帧损坏、缓冲区溢出、拼包与发送失败也记脱敏原因码。DTU、VPN、固件升级、蜂窝模块及网络配置的可观测操作失败另有固定事件码。不会为了记日志增加 PLC 请求、自动重发写或更改协议行为。
- TSV 字段依次为毫秒时间戳、平台 UUID、设备 UUID、协议码（0=非设备事件，1=SL651，2=Modbus，3=S7，4=MC，5=FINS，6=DLT645，7=外部 IO）、固定事件、原因码、点数、帧数。`io-*` 原因码为 0 正常、1 无响应、2 离线、3 协议错误、4 写命令开始超时；`report-*` 原因码为 0 Worker 已入队、1 帧数超限、2 内存分配失败、3 空记录、4 入队失败、5 无法解码；`config-applied` 的后三列为扫描间隔（毫秒）、上报间隔（秒）、传输码（1=以太网，2=串口，3=外部 IO）；Modbus 可据此区分 TCP 与 RTU。`parent-outbox` 原因码 0 表示节点本地 outbox 已接收，1/2/3 分别为无效遥测、封装失败、落盘入队失败，4/5/6 分别为命令结果无效、封装失败、落盘入队失败；它不代表平台已持久化或已 ACK。`sample-incomplete` 的原因码是缺失点数；`protocol-decode` 对 Modbus/S7 读响应保留 `(解析结果 << 8) | 异常码`，工业协议 1/2 表示无效响应／长度超限，3 为 Modbus 点提取失败，4/5 为 S7 COTP／握手响应无效，7 为写点不存在。`capture-failed` 的 1/2 为帧长度超限／内存不足。
- `sl651-frame`、`sl651-buffer`、`sl651-report` 的原因码为 1 帧无效、2 缓冲区溢出、3 分配失败、4 报文内容无效、5 发送失败、6 等待超时。`network-failed` 的 1/2/3 为平台连接／应用握手／ACK 超时，4 为 SL651 链路断开，5/6 为采集 Worker 异常退出／看门狗重启，8 为串口配置失败；WebSocket 关闭则记录标准关闭码。`outbox-send` 的 1 为发送失败、2 为 ACK 超时，`outbox-corrupt` 的 1 为本地消息无法解码，`outbox-evicted` 的 1 为容量上限下丢弃旧消息。`command-failed` 的原因码高位为内部写结果编号、低两位分别表示是否已发起南向写和是否收到写 ACK，**不能**由超时推断 PLC 未执行。
- 仅写节点本地日志，不自动上传，也不由节点日志 API 读取。记录不含 PLC 原始报文、测点值、地址、设备名、网络端点或凭据。同一设备和原因的持续失败及连续的成功快报最多每分钟记一次（故障恢复立即记录，合并重复事件，不保证逐次计数）；单文件不超过 256 KiB、最多四份。`/tmp` 余量不足时停止写入，重启会清空，因此无法承诺记录内核故障、异常断电或设备尚未升级前的历史错误。节点已入队、平台收到和数据库确认须分别以本地 outbox 和平台证据验证。

## 到期报告持续尝试（0.3.66）

- 主动采集到达普通上报期限后，只有本轮读到完整新点集并成功写入节点上报队列，才上报一次并从该成功时刻重新计算 `report_interval_sec`；本轮读取失败、写任务占用或入队失败时保留到期状态，下一采集轮继续尝试，不发送残缺或缓存的旧点集，不累积补报次数。
- 快读窗口内的到期轮同样只在完整新点集成功入队后从成功时刻计下一次快读间隔；窗口结束后不继续补发过期快读。持续无法读取或入队时无法承诺定时成功上报，需结合节点故障与队列状态排查。
- 节点上报队列的成功入队不等于平台已经确认：断线后的持久化、重发与确认仍按原 outbox 协议执行；写指令优先、不重放写及已部署固件的兼容协议不变。旧 0.3.65 仍可能在到期读失败后跳过当轮上报，必须使用本版本固件才能获得新调度行为。

## 命令启动截止与 S7 采集修复（0.3.64）

- S7 TCP 读取超时后立即重连并完成握手，在同一采集周期最多重读一次；重读失败或点集不完整时不发布该轮点集，留待下一主动读取周期。
- `command_attempt.deadline` 原值作为启动截止，不因节点接收或排队而续期。只采用 nonce 关联且 RTT 不超过 2 秒的数据库时钟样本；样本缺失、映射满 330 秒、关联不符或观测到样本跳变即失效关闭。换算仅在样本间数据库时钟稳定（相对单调时钟速率误差不超过 1000 ppm）时成立，不能保证未观测到的时钟跳变或设备实际执行时刻。
- 未发送且已过期或无法验证的命令拒绝（`REJECTED`）；可能已发送但无 ACK、或已获 ACK 而回读失败均记为 `UNKNOWN`，不自动重放。
- 启用该能力前须先升级平台。保留 `0.3.44` 兼容路径，但该旧固件不提供新截止保证。

## 主动轮询与首次遥测调度（0.3.86）

- 主动 Modbus RTU/TCP、S7、FINS、MC、DLT645 普通读取间隔优先采用设备非零 `io_interval_ms`，否则采用 `report_interval_sec * 1000`，不再固定每秒读取。平台常规下发 `io_interval_ms=0`，此时读取跟随平台读取间隔。该值是调度目标，不是严格实时承诺；超时、共享物理链路和平台优先级会造成延迟。迟到调度跳过过期轮次，不补跑堆积读取。
- `report_interval_sec` 独立控制普通遥测。配置应用后，首次完整新点集在本轮立即尝试入队；不会仅因收到配置应用确认、单独主动采集或已有旧样本而上报。首次读取失败、写命令占用或遥测入队失败时保留首次待报状态，每个后续采集轮只在读到完整新点集后重试；普通遥测成功入队后，以同一完成时刻重新起算普通读取间隔和 `report_interval_sec`，避免同步 I/O 与入队耗时使读取落在上报截止前、再额外空等整轮。快读上报不重置普通读取计划。
- Worker 在每次开始下一项读取前先有限量消费控制队列，并按既有平台优先级顺序优先执行已入队写任务；每轮最多插队 4 项写任务，随后仍处理当前扫描索引（同一设备刚执行过写时跳过该设备的重复普通读），不会因写任务跳过其他设备或被动 SL651 收帧。预算耗尽时，仍有待写命令的设备不执行普通读。单 Worker 的同步协议交换不可抢占：已发出的请求必须先完成或超时，之后才能写入；写请求只发送一次，不自动重放。共享物理资源仍由同一 Worker 串行操作，SL651 被动确认、DTU 透传及平台优先级规则不变。
- 经验证的写命令可以启动快读窗口；快窗口到期会实际读取，不因较慢普通周期推迟到普通轮。仅在 fast due 轮成功取得新样本后上报，窗口结束恢复普通周期且不补跑迟到轮。写入仍即时返回命令结果，不因写后回读额外发送自动遥测，也不会把写入占用到期轮的旧遥测补报。网关只发布这些真实读取产生的缓存，不自行加快采集。
- 静默扫描不发自动 RawPacket、解析值或报文 debug；必要故障状态和命令结果即时上报，到期轮和显式人工调试按原路径处理。S7 TCP Client 持连及断线重连、共享串口资源和平台优先级保持原机制。
- 被动 SL651 的确认、分包和主动上送，DTU 透传及串口监听不属于主动轮询；其既有行为不变、不受此扫描节奏约束，不丢帧。协议字段、固件身份及 0.3.44 升级兼容路径保持不变。
- 行为变化：首次完整点集在配置应用后的首个成功采集轮立即尝试入队，普通后续周期从首次成功入队时起算；入队失败或采集失败时继续逐轮重试。快读窗口仍按原有到期规则运行；本版本保持协议字段、固件身份和 0.3.44 兼容升级路径。

## 临时日志级别

- 节点启动、进程重启默认 `silent`；不产生新的 EdgeNode 应用日志，既有日志仍可按需查询。
- 设置 `debug`、`info`、`warn`、`error` 后，使用单调时钟授权 300 秒；重复设置相同级别也重新计时。
- 到期后的每次写入检查均拒绝新日志，级别查询返回 `silent`，不依赖平台、网络、心跳或浏览器存活。
- 设置按节点生效，多个平台最后一次成功设置为准。主进程原子发布 `/tmp/edgenode/log-level`，采集子进程通过本地 tmpfs 获取同一期限；级别变更传播最多约 1 秒，读取设置不会延长截止时间。
- 级别通过已有 Hello/Heartbeat 上报，平台不会在浏览器中猜测已恢复；界面可能要等下一次心跳才显示 `silent`。不为日志到期另建网络轮询。
- 仅升级后的固件支持自动静默；旧固件的四种日志级别、请求及响应继续保留，设置其不支持的 `silent` 会返回失败，不伪装成功。
- 静默不删除遥测、原始采集报文、命令结果、终端及串口调试数据，也不修改系统其他进程的日志策略。

## 平台连接节流

- 0.3.98 起，每次首次获批或重连收到有效 HelloAck 后立即上报一次 Heartbeat，携带时钟探测 nonce 和可用的流量样本。
  首次上报遇到发送队列背压时，等队列可写再发；从首次成功入队起按协商周期上报（新平台为 900 秒）。
  同一会话的重复 HelloAck 不触发额外上报，也不重置周期。能力上报仍独立发送。
  没有应用 Ping 或连接后的应用心跳超时；现有 Heartbeat/HeartbeatAck 字段保留为报告与确认，兼容旧平台。
- libwebsockets 原生 WS Ping/Pong 在空闲 300 秒后探活，360 秒内没有有效流量则断开。
  首次 Hello 握手仍有截止时间；未声明新能力的旧固件保留服务端原有保活时序。
- 连续失败指数退避至 300 秒（若配置初始间隔更长则保留），稳定通信 300 秒后复位。
  待审批响应结束初始握手等待，后续按五分钟心跳等待原连接获批。
- WG `persistent_keepalive` 为 30 秒，重新应用 VPN 配置后生效；移动 NAT 的空闲入站
  可达性需要现场验证。采样、原始报文、单记录 ACK 和必要失败重传保持不变。

## VPN 按需启用及平台隔离（0.3.65）

- 平台 Web 开启的是 VPN 能力：提前分配节点地址和虚拟网段。只有已授权的 Windows 客户端开启 VPN 并选中节点，平台才下发启用任务；最后一个客户端停止使用后下发关闭任务，分配结果保留。
- 每个平台拥有独立 network namespace、WireGuard 密钥、配置版本、路由、nftables/conntrack 及流量确认状态，允许不同平台使用相同的 Overlay 和虚拟网段。平台 UUID 使用完整 128 位标识，最多四个平台。
- WireGuard UDP socket 在物理网络 namespace 创建后把接口移入所属平台，以共享物理 WAN；通过独立 veth /30 和平台专属源地址连接 LAN。命名空间内先做虚拟网段映射，再做中转 SNAT，物理网络最终使用 LAN 接口地址访问设备，避免多个平台的相同客户端地址混淆返回路径。
- 关闭或失去平台连接只回收所属平台的隧道和防火墙配置，保留密钥。进程启动清理自身遗留 namespace/veth，并迁移旧的受管共享 wg 配置；旧密钥保留用于回退。需要内核 NET_NS、kmod-veth 和 ip-full，必须使用完整新固件镜像。
- 中转 SNAT 对 NAT 和 routed 两种映射均生效；routed 不做网段前缀转换。LAN 设备看到的是节点 LAN 地址，无法直接区分平台客户端。

## WebSocket 压缩

- `0.3.59` 的种子配置开启 `CONFIG_MBEDTLS_ECP_DP_SECP521R1_ENABLED`，用于解析系统
  CA 包中的 P-521 根证书；该历史版本未关闭证书或主机名校验，当前策略见下文。`0.3.58` 存在 CA 包加载失败问题，
  不应继续用于升级。主机验证中，原配置解析 120 张、失败 1 张；开启后 121 张全部成功。

- 使用官方 feeds 的 `libwebsockets-mbedtls`，通过 `scripts/libwebsockets-edgenode.patch`
  开启 zlib、permessage-deflate 和内置 libev；不继续扩展 libuwsc。
- `scripts/libwebsockets-pmd-final.patch` 回移上游 `f41c8e66b0989c60c22af68d294cea9509b7f9fa`
  的 11 行库修复，解决 [#3660](https://github.com/warmcat/libwebsockets/issues/3660)
  中解压未完成却提前报告消息结束的问题；由 feeds 安装脚本接入标准 OpenWrt 补丁阶段。
  libwebsockets 包版本为 `4.5.8-r2`。未经修复的 `0.3.57-r2` 固件不应升级使用。
- 通过 `LWS_SERVER_OPTION_LIBEV` 与 `foreign_loops` 复用 EdgeNode 已有事件循环；
  不另建线程或事件循环，不维护 external poll 桥接，也不增加定时调用 `lws_service` 的驱动。
  库负责自身 socket、TLS、压缩及超时调度，应用保持采集、ACK、重连等原有职责。
- 握手提供标准 `permessage-deflate`，不要求 `no_context_takeover`；发送压缩级别为 9。
  字典仅在各平台各连接内部复用，断线销毁，无固定字典、定期轮换或业务消息白名单。
- 压缩遵守服务端协商结果：服务端禁用上下文复用时不能擅自复用；未协商扩展则使用原协议。
  要实现双向 level 9 和跨消息复用，平台也必须支持对应协商及编码策略。
- 所有业务消息经同一压缩路径；Ping/Pong/Close 控制帧不压缩。接收分片先有界重组再解码。
- 每个平台拥有独立 LWS context、256 KiB 有界待发队列及接收缓冲；网络写入仅发生在 writable
  回调内。outbox 仍以应用 ACK 确认，入队不代表服务端确认，断线按原规则重放。
- 压缩策略不改变采集间隔、原始数据、协议字段、升级流及平台配置；当前 TLS 证书策略见下文。

### 传输回归测试

主机测试开启 `EDGENODE_WS_TRANSPORT_TESTS=ON`，需要带压缩和原生 libev 的 libwebsockets、
libev 开发文件、Python 3 及用于生成隔离 TLS 测试证书的 OpenSSL；交叉编译固件不能替代运行该测试。
`ctest --test-dir <主机测试构建目录> -R '^edge_ws_transport$' --output-on-failure`
验证真实 TCP 线帧：未协商压缩、禁止字典复用、允许字典复用，逐字节对比 level 9 编码，
压缩分片重组、穿插 Ping/Pong、Close 不压缩和外部事件循环销毁边界。
测试不访问生产平台，不刷机；WS 线帧通过不代表 WSS、应用 ACK/outbox 或实机验收完成。

## 采集上报按编码大小分片

- 普通采集报告不超过 14,000 字节时仍整条发送；超过后按实际 Protobuf 编码大小装入分片，不再固定每 8 个点或每 2 条原始帧拆包。每片不超过 14,000 字节，保留 Envelope 的传输空间，最多 256 片。
- 先预检整个报告，再开始入队；单项无法装入或分片数量超限时失败，不截断。所有点值、名称、单位、原始帧、帧身份及各自顺序保留；不改变采集周期、存储策略、ACK、outbox 和重传语义。
- 使用原有 `report_id`、`part_index`、`part_count` 重组契约，不新增协议字段，不改旧固件路径。分片只借用原报告内存，编码入队后释放的职责不变。
- 合成测试：96 个字符串点值与 32 条原始帧，共 30,079 字节，从旧算法 28 片减少到 3 片；新分片记录共 30,283 字节（不含 Envelope、ACK、WS/TCP 等开销）。这不是线上总流量节省比例，也不代表当前小报告会减少流量。
- Windows Release 主机测试 17/17 通过，覆盖分片编解码、逐项无损比较、边界、旧记录无帧 ID、超大单项拒绝。MIPS 对象检查：协议文件通过 `-Wall -Wextra -Werror`；采集文件在未改动的 `NLMSG_OK` 处触发符号比较警告，禁用该项警告后对象编译通过。完整 OpenWrt 镜像、平台实际重组、断线回放及真实网络节流效果仍待验证；尚未发布。

## 全链路冗余抑制

- `edge_report.c` 只缓存能力、设备状态及不含 trace 的 DTU 状态，比较实际 Protobuf 内容，不因 Envelope 的 UUID、时间、序号变化重复发送；不使用结构体 `memcmp` 或有碰撞风险的摘要替代内容比较。
- 缓存按平台会话隔离，传输接受后才更新；重连、明确补报强制发送。保留每会话首次配置后的能力兼容补报，后续配置及网络确认仅补发改变的能力。
- 设备活动时间、DTU 字节计数变化仍立即发送；含 trace 的状态、原始报文、遥测、心跳、ACK、命令及升级结果不参与快照去重。遥测可能更新设备状态，所以发送遥测后清除独立设备状态缓存，避免状态回退被错误抑制。
- 单条 outbox ACK 超时先只补发该记录，原记录 ID 和载荷不变；最多在原连接重试两次，每次仍等待 60 秒。耗尽后恢复连接，不删除未确认记录，也不重发未超时的其他记录。
- WS 写缓冲达到 64 KiB 时暂停继续填充 outbox；已有本地采集计时器在缓冲疏通后继续排空，没有待发记录时不产生网络包。
- 相同活动配置版本与摘要的重放不重新应用、不重启采集、不重复关闭调试；收到 commit 补回 `ConfigApplied`。同版本不同摘要拒绝，新版本仍完整校验、落盘并应用。
- 升级重复分块或跳号不再强制立即重复拉块，按既有重试期限恢复；收到真正推进 offset 的块才立即请求下一块。分块大小、校验、回滚、旧固件下载路径不变。
- 日志按需查询，串口与终端保留活动会话、续租、顺序和背压。采集报文调试仍由显式 `debug_enabled` 控制，不把配置开启的持续抓取误删为重复数据；第三方 DTU/S7/Modbus 等协议的注册、心跳及重传保持原契约。

Implemented foundations:

工业协议（0.3.46）：新增 MC/SLMP 二进制 3E/4E、FINS/TCP 和 DL/T645 1997/2007。
MC、FINS 使用以太网；DL/T645 支持串口及 TCP 透传。协议共用原有物理 I/O 调度、
一秒采集周期、按设备类型配置的上报周期、单点写入与回读比较、命令结果及报文追踪。
FINS 在建立连接时协商节点地址；超时后重建连接，迟到报文不用于确认下一条命令。

点位数据类型与平台保持一致。DL/T645 支持有符号/无符号 BCD、HEX、后续帧读取，
BCD 使用精确十进制字段上报，避免浮点舍入；写入认证字节从配置下发，发送日志隐藏
密码及操作者代码。一次点位读取累计报文最多 4096 字节，一轮原始报文最多 512 帧，
超限拒绝上报，不截断数值。DL/T645 地址为 12 位十进制表号，数据标识为 4/8 位十六进制。

独立外部 IO 设备使用 `PROTOCOL_EXTERNAL_IO` 和 `TRANSPORT_EXTERNAL_IO`，
只配置节点 IO 方案，不设置 IP、端口或串口。平台需同时检查协议声明与外部 IO 能力，
旧固件继续使用原有采集设备附加 IO 路径。两种方式共用 IO 采样、派生计算与输出控制生命周期。

`CapabilityReport.supported_protocols` 声明实际支持的七种协议（含 `ExternalIO`）；新增字段及枚举保留旧编号，
协议版本仍为 6，保留 0.3.44 升级兼容路径。平台应依据能力声明下发新协议。
主机测试覆盖 MC 3E/4E、FINS 节点协商、DL/T645 两个版本的真实 TCP 读取与写后回读，
以及畸形报文、校验和、BCD 精度及越界拒绝。实际 PLC、电表和串口硬件互通仍需现场验收。

SL651（0.3.45）：串口及 TCP Client/Server 接入支持 HEX/BCD M1–M4；M2 的
ETB/ETX 分别返回 ACK/EOT，M3 按 SYN 序号重组、逐个 NAK 请求缺包，M4 支持
ENQ 查询与连续应答。确认须晚于本平台 tmpfs outbox 写入成功，最终 EOT 还须
等待命令结果入队。tmpfs 不提供断电持久性，空间不足时仍遵循既有 outbox 淘汰策略。
网卡掉线时，已收齐但尚未入箱的报文会保留并重试，不向新连接发送旧连接的确认。

要素支持引导符和固定位置。`fixed_position=true` 时 `byte_offset` 从重组后正文
的流水号首字节算起（0 基），偏移 8 跳过流水号和发报时间；固定位置必须有正长度，
不要求引导符。混合配置先放固定字段区，再放引导符区。下行固定字段不得覆盖偏移
0–7，字段不能重叠；空隙填 0。普通及 FF 扩展引导符校验长度和小数位，名称及业务
功能码不设白名单。`response_element` 是查询应答的解析配置，不决定 ACK/EOT。

同一物理测站只发一份确认，各平台分别解析、入队，全部成功后确认。共享测站必须
使用一致模式；SL651 被动串口不能与轮询协议或不同串口参数混用。查询超时重试两次，
随后隔离该连接的同一测站，重连恢复；已确认响应不完成后续新查询。

运行上限：每帧正文 4095 字节，4095 个分包，重组正文 64 KiB；单个二进制 HEX/JPEG
要素 8 KiB，单次解析二进制总量 64 KiB，最多 128 个出站记录。大要素按二进制字段
上传，平台还原 HEX 或 JPEG data URL；超限不截断、不发送成功确认。ASCII 及非纯 BCD
站址未实现，完整标准的所有业务语义不等同于此传输实现。协议版本仍为 6；新增字段均为
可选扩展，不修改 0.3.44 原字段编号，也不移除旧固件下载和升级路径。

本地主机验证包含 Linux 19 项、Windows Release 14 项；真实 TCP 测试覆盖入队失败不
确认、命令结果提交边界、8 KiB 图片三包重组；协议测试覆盖 CRC、缺包 NAK、重复包、
超时隔离以及配置默认值和越界拒绝。实际测站互通仍需用目标设备验收。

- the node registers independently with up to four platforms using its 15-digit IMEI;
- an HTTP or HTTPS platform base address is upgraded internally to a binary WS or WSS
  session carrying one nanopb `Envelope` per message; HTTP/WS is unencrypted and intended
  only for trusted or temporary networks;
- WSS remains encrypted, but EdgeNode deliberately does not verify the server's
  certificate chain, hostname, or validity dates. Self-signed, expired, and not-yet-valid
  certificates are accepted, so an unsynchronized device clock does not block TLS.
  EdgeNode no longer requires loading a CA bundle for these connections; TLS
  initialization and protocol/handshake failures still fail closed.
- This policy removes TLS server authentication and permits platform impersonation
  and man-in-the-middle attacks. Application enrollment, platform isolation, firmware
  size/SHA-256 checks and `sysupgrade -T` remain mandatory, but do not replace TLS
  server authentication. System-wide and other services' certificate policies are unchanged.
- every platform has isolated registration, config, reconnect, heartbeat, and outbox state;
  failed connections retry forever; a 30-second application handshake deadline, an
  enrolled-session watchdog, and a 60-second outbox ACK deadline break half-open sessions;
- config and outbox files are raw nanopb messages under
  `/tmp/edgenode/<platform_id>/`; process restarts recover them, device reboots do not;
- before every tmpfs write, the daemon preserves 15% free space by rolling the oldest
  outbox message across all platforms; active and staging config are never rolled;
- 主动 Modbus RTU/TCP、S7、FINS、MC、DLT645 普通读取优先使用非零 `io_interval_ms`，否则使用 `report_interval_sec * 1000`；迟到轮次跳过且不追赶。快读窗口到期仍实际读取，结束后恢复普通周期。普通遥测遵循 `report_interval_sec`：配置应用后首个完整新点集立即尝试入队，成功入队后才开始计算后续周期；失败时逐轮重试，不用旧样本补报。命令结果即时返回。IPC 由 `ev_io` 就绪事件消费，每次实际采集完成即更新 Modbus 网关缓存，无独立刷新间隔；设备 I/O 不阻塞 WebSocket 事件循环；
- platforms may share a physical serial channel and use different baud/parity settings;
  the worker drains the prior request, applies the next task's serial settings, clears
  stale input, observes the RTU quiet interval, and then performs that task. TCP Server
  endpoints sharing a listen port use one listener. Lower numeric platform priority is
  scheduled first, while every platform task remains active;
- Modbus TCP/RTU and S7 request/response codecs implement reads and writes. Command results
  (including write readback) are reported immediately; a verified command then reports only
  newly sampled data at the configured fast-read interval for the configured window before
  returning to the regular interval. A successful command requires readback equality;
- S7 读取超时后立即关闭 TCP，重新连接并完成 COTP、S7 Setup Communication，
  在同一采集周期重读一次；重连或握手失败、重读再次超时或断线时清理连接状态，等待下一配置采集周期。
  每周期最多立即重读一次，不改变原采集周期，不自动重发写入命令；其他协议行为不变。
- network and serial capabilities are reported automatically; the built-in PTY bridge
  exposes an authenticated remote terminal without a separate terminal daemon;
- 平台可为节点创建、修改或删除逻辑接口，设置 DHCP 获取地址或静态 IPv4。静态 IPv4 接口可开启 DHCPv4 服务；关闭时不修改 IPv6 RA 或 DHCPv6。已有地址池设置保留；旧固件仍支持网络管理，但不显示 DHCP 服务开关。
- 0.3.99 起，网络上报保留配置的地址模式，IPv4、前缀和网关只反映实际运行状态。静态地址未生效时不再用配置值补报；DHCP 等待租约时允许地址为空。两者均不改写本地配置。
- 网络变化静默 250 毫秒后上报，连续变化最多合并 2 秒。采集失败后从 1 秒起加倍重试，最长间隔 30 秒，成功后停止重试。配置准备、确认或回滚期间不发布中间状态；相同快照不重复发送。
- 0.3.101 起，网络配置写入后即使 EdgeNode 服务重载，未确认的配置也会自动回滚。发起平台在配置准备期间重连，仍可通过新会话确认。
- 受保护的 4G 管理接口及其下层设备不能远程修改。只有发起平台可以确认下发；未确认则自动恢复原网络、地址分配服务和上联策略。应用、确认和回滚结果发送给所有已注册平台。
- 保留配置升级会清理相同的重复网桥定义，例如三条成员一致的 `br-lan`。同名但配置不同的定义保留，需核对后手动处理。
- IT692、IT694 和 ECM30 通过 mwan3 主动探测 IPv4 上联。每条受管上联只需一个探测地址可达；默认使用 `223.5.5.5`、`223.6.6.6`。在平台「边缘节点 → 管理网络接口」可选择 4G 优先（默认）或有线优先，无需进入 LuCI。所有上联都不可用时，不回退到残留的故障默认路由。
- mwan3 确认上联恢复后，等待重试的平台注册连接立即重拨，不中断已经在线的平台连接；重拨失败仍按原策略退避。
- 属于上联的自动 IPv6 子接口归父接口所在的防火墙区域，不因此开启已禁用的 IPv6。这里的 mwan3 切换策略只用于 IPv4。
- 交换机模式不会在保留配置升级时自动启用。请先将任一有线口接入提供 DHCP 的上游，再从平台「管理网络接口」选择交换机模式预设并核对端口。预设将板载有线口加入 `br-lan`，关闭原独立 WAN 和 LAN 本机的 DHCPv4、IPv6 RA/DHCPv6/NDP 服务，4G 不入桥。LAN 获得上游分配的管理 IPv4 且发起平台确认后才保留变更，否则超时回滚。mwan3 切换设备自身的上联；同桥客户端仍使用上游网关。已有配置与预设冲突时不自动覆盖。
- any enrolled platform can stream verified firmware through its authenticated WS/WSS
  session and invoke `sysupgrade`; network and firmware mutations are serialized.
  Bootstrap-only modem and terminal privileges remain unchanged.
- the node advertises kernel WireGuard capability and keeps its private key in
  `/etc/edgenode/vpn.key`; an enrolled platform can apply a versioned Edge VPN
  configuration over the existing authenticated WS/WSS control channel. The data
  plane stays in the kernel, while nftables provides the declared LAN DNAT and
  MASQUERADE rules.

The active-config-to-physical-endpoint binding is kept separate from the wire/session
layer. The current code provides the tested protocol codecs and scheduler that binding
uses; actual target hardware is still required before declaring a target deployable.

## Firmware transfer trust

The platform sends firmware in bounded chunks over the node's existing authenticated
WS/WSS session. The node pulls one offset at a time, rejects gaps and overlaps, retries
the current offset after reconnects, and never receives or opens a direct firmware URL.
The requested size, SHA-256 digest, and `sysupgrade -T` image validation remain mandatory.
The platform keeps its tokenized direct-download route for deployed legacy firmware;
only new builds advertising WS firmware streaming use this transfer path.

## Edge VPN

The VPN control messages are additive protobuf fields, so older platforms and nodes
continue to use the existing payloads. A capable node creates the `wg` logical
interface and its `iot_server` peer through OpenWrt UCI/netifd, assigns its `/32`
overlay address, adds the `wg` network to the existing `lan` firewall zone, and
loads the subnet mapping rules through firewall4 nftables includes. Only enabled, equal-prefix
private-LAN mappings are accepted; no `0.0.0.0/0` route or inner packet is sent over
the WebSocket. The device private key is generated from `/dev/urandom`, stored with
mode `0600`, and never included in protobuf or logs.

The package depends on `kmod-wireguard` and `wireguard-tools`. It does not install
`wireguard-go`, `wg-quick`, a second VPN daemon, or a separate LuCI VPN page; VPN controls
remain on the Edge Node page in the platform UI.

## Runtime observability

The node separates operational events from continuously changing state:

- the runtime event log contains lifecycle changes, configuration outcomes, transport
  changes, and failures; it is not a per-cycle activity journal;
- successful polling and telemetry enqueue operations do not create log entries;
- current delivery pressure is reported by the heartbeat `outbox_records` and
  `outbox_bytes` fields instead of repeated success messages;
- command, configuration, network, and firmware outcomes remain in their typed protocol
  results and platform task history;
- raw protocol packets are available only at `debug` level.

## Configure

Platform addresses are not compiled into the daemon. Every connection comes from a
`config platform` UCI section. A fresh install creates the default platform
`https://i.a-z.xin`; it can be edited in LuCI or with UCI, and up to four platforms can
be enabled at the same time. The daemon maps `http://` to `ws://`, maps `https://` to
`wss://`, and derives the internal upgrade path `/edge/v1/connect` for each base address.
Do not append that path to the configured URL. HTTP/WS sends credentials and telemetry
without transport encryption.

The default IMEI and model are empty. The modem monitor reads the IMEI and the
configuration worker reads `/tmp/sysinfo/model` after service startup. To override either
value explicitly, use UCI and restart the service:

```sh
uci set edgenode.node.imei='your-15-digit-imei'
uci set edgenode.node.model='your-model'
uci commit edgenode
/etc/init.d/edgenode restart
```

The default platform is ordinary persistent UCI configuration:

```sh
uci set edgenode.bootstrap.url='https://i.a-z.xin'
uci commit edgenode
/etc/init.d/edgenode reload
```

Install `luci-app-edgenode` from the companion LuCI feed to add, edit, enable, disable,
order, or remove platform sections in **Services → Edge Node**. LuCI generates the
internal connection ID and never asks the user to enter it. The default ID
`00000000-0000-7000-8000-000000000001` remains the bootstrap platform for modem and
terminal privileges, but network management and firmware upgrade are available to every
enrolled platform.

Network rollback replaces the failed UCI package with the saved export and checks
both the commit and network reload. A failed restore retains its backup and blocks
new network changes; rollback is reported only after restoration succeeds.

New nodes enter the platform's manual approval flow by IMEI. Approval upgrades that
connection to an enrolled session. A connection that never receives approval is
closed at the application handshake deadline and retried, so a half-open or stale
pending session cannot stop reconnection.
Additional platform sections may be managed locally through LuCI/UCI or by authenticated
commands from the default platform; the node applies remote changes through
`uci set/delete` and `uci commit`.

The LuCI page also provides a read-only runtime dashboard. It reports both procd
instances, each platform's WS enrollment and heartbeat age, outbox pressure, active and
staging revisions, recent platform tasks, and the complete active acquisition snapshot
(endpoints, devices, read/report intervals, fast-read windows, and Modbus/S7 points).
Runtime status is written atomically to tmpfs and contains no platform credentials or
command payload values.

## Build an IPK

`net/edgenode` is a complete OpenWrt package directory. Copy or link this whole
directory into the selected SDK as `package/edgenode`; do not copy only its `Makefile`:

```sh
ln -s /path/to/openwrt-dtu-packages/net/edgenode /path/to/openwrt/package/edgenode
make menuconfig
make package/edgenode/compile V=s
```

The package is self-contained apart from dependencies fetched by the OpenWrt build
system: `Makefile`, `files/`, `proto/`, and `src/` stay together.
`proto/edge.proto` is the node-side wire-contract source and must stay byte-identical
to the platform copy in `iot-engine/service/features/edge/edge.proto`.
The OpenWrt SDK uses the committed nanopb C sources when compiling.
The recipe downloads nanopb `0.4.9.1`, compiles only its three C runtime files, enables
`-Os`, LTO, function sections, and linker garbage collection, and dynamically uses
OpenWrt's mbedTLS-backed libwebsockets.

The package, daemon, init service, UCI configuration, and runtime paths are all named
`edgenode`.

The nanopb C files generated from `proto/edge.proto` are committed under `generated/`.
This keeps the OpenWrt 18.06 build independent of host Python and protobuf packages.
Regenerate both files with nanopb 0.4.9.1 whenever the protocol changes.

```sh
python3 "$NANOPB_ROOT/generator/nanopb_generator.py" -I proto -D generated proto/edge.proto
```

需使用已安装 `protobuf`、`grpcio-tools` 的 Python 环境；`NANOPB_ROOT` 指向 0.4.9.1。三个固件 profile 的现有入口分别为 `configs/tastek-mt76x8.config`、`configs/it-694-s3.config`、`configs/ebyte-ecm30.config`：在 OpenWrt 根目录将所选文件复制为 `.config`，运行 `make defconfig`，再运行 `make package/network/services/edgenode/compile V=s`（包构建）或 `make -j$(nproc)`（完整固件）；切换不同 target 前按现有发布流程清理目标产物。

Node-side protocol, runtime, and configuration tests are kept under `tests/` beside
the implementation instead of in the platform repository. They can be run on a host
with the exact nanopb source used for generation:

主机网关测试还需要 mbedTLS 开发文件；也可通过 `-DMBEDTLS_ROOT=/path/to/mbedtls` 指定源码目录，构建与固件相同的 SHA-256 实现。

```sh
cmake -S tests -B build/tests -DNANOPB_ROOT=/path/to/nanopb-0.4.9.1
cmake --build build/tests
ctest --test-dir build/tests --output-on-failure
```

Hardware paths, interface names, bridge mode, modem USB ID, AT port, status path, and
monitor interval are UCI settings rather than compiled constants. The TAS-682 package
defaults describe its single field serial port and Ethernet port plus the LierdaComm
modem. The service initializes the model from `/tmp/sysinfo/model`, initializes IMEI and
ICCID from the modem, and keeps registration and signal status in tmpfs without
repeatedly writing flash.

The resulting package must be cross-compiled and installed on the actual target. A host
binary is not an OpenWrt deliverable.

## 原始业务报文上报

新平台通过 HelloAck.raw_telemetry 启用原文格式后，采集遥测只包含时间、设备 ID 与成对的业务请求和响应，不上传测点解析值和派生值。raw_requests 与 raw_payloads 按下标对应；SL651 主动上报的请求为空，查询响应保留实际业务请求。握手、注册、心跳和异常包仅在调试开启后使用 RawPacket 上报。Modbus、S7、MC、FINS、DLT645 的正常轮询跳过数值转换，协议匹配和校验继续在节点执行。旧平台未启用新格式时，保持原有上报；不同平台独立协商。

推送前已合并最新 `origin/main`，保留命令时限、状态上报、libwebsockets 与平台 VPN 隔离实现。Windows Release 主机测试 17/17、Linux 六项协议与采集相关测试 6/6 通过；`edge_protocol.c`、`edge_acquisition.c`、`edge_ws.c` 使用指定 MIPS 工具链完成对象编译。对象检查沿用包的 `-Wno-strict-aliasing`，另抑制既有 `NLMSG_OK` 符号比较与升级状态日志格式截断警告；完整镜像、刷机及真实硬件联调仍未覆盖。
