m125 单 Transport、双 Connection（Wi-Fi + 蜂窝）需求说明：

只改 C++/native，不改 SDP/上层/Java。目标：在同一套 ICE/DTLS/SRTP 传输栈内，同时长期保活两条连接并支持受控切换，切换时自动上报路由变更触发 BWE 重估。不含实现代码（仅需求、注意点、修改位置与验收）。

0) 背景与范围

范围内

单 transport、双 connection（Wi-Fi 与蜂窝）同时可写且不被剪枝

受控切换 selected connection（瞬时切到蜂窝/再切回）

切换自动上报 NetworkRouteChanged → 发送侧 BWE 重置与探测

运行时开关（Field Trial）与日志可观测性


1) 功能需求（FR）

FR-1｜双连接长期保活
在同一 transport 内，保持一条 Wi-Fi 与一条蜂窝 Connection 处于 writable/receiving，非 selected 的那条不得被剪枝。

FR-2｜可控瞬时切换 selected
支持在网络线程触发“正宗切换”至目标连接（建议蜂窝），窗口结束后切回；切换路径必须走 P2PTransportChannel 现有切换流程。

FR-2.1｜切换锁定窗口（新增）
提供“锁定窗口”能力：在指定时间窗口内，将选路锁定到指定适配器（Wi‑Fi/蜂窝），拒绝自动改选回其它适配器；窗口到期自动解除。

FR-3｜自动上报 Route Change → BWE 重估
每次切换都要通过既有链路冒泡到 RtpTransportControllerSend::OnNetworkRouteChanged，使 BWE 重置到起始/最小码率并触发探测。

FR-4｜运行时开关
新增 Field Trial：WebRTC-AUGUR-Multipath/Enabled/（默认关闭）。开启后启用双保活与受控切换逻辑；关闭即回滚官方行为。

FR-5｜稳态与退化
备路短时不可写时自动退回单链路；备路恢复 writable 后自动回到双保活。兼容直连/双 TURN 场景；保持 TURN consent 新鲜度。

FR-6｜日志与可观测性
统一日志前缀（建议 [AUGUR-LINK]），输出每条连接的 adapter_type、writable/receiving、rtt、selected 状态、切换原因/窗口。

2) 非功能需求（NFR）

兼容性：关闭开关与官方一致；开启不改变媒体管线/解码时序。

性能/功耗：非 selected 连接心跳频率控制在约 1s；切换窗口内可临时加快。

内存/生命周期：每个适配器仅维护一条最佳且可写连接引用，避免连接数膨胀。

线程安全：连接状态维护与切换均在网络线程完成。

3) 实施注意要点

剪枝策略
默认 PruneConnections() 会清理非最优连接；AUGUR 模式需对白名单（Wi-Fi/Cellular 各保留 1 条最佳）放宽或跳过剪枝，否则备路会被回收。

Keep-alive 频率
MaybeStartPinging() 对非 selected 但 writable 的连接也需持续 STUN ping，维持 writable 与 TURN consent。

Route 变更的“相关性”
上层仅在 adapter_id/network_id/uses_turn 等关键字段变化时重置 BWE；正宗 selected 切换天然满足（Wi-Fi↔蜂窝、直连↔TURN）。

开销/MTU 差异
切至 TURN/蜂窝后 overhead 变化由 NetworkRoute 承载，BWE 重估会考虑；无需手动调 MTU，但日志需记录 uses_turn/overhead 便于排障。

直连/双 TURN 混合
两条连接可能都经由 TURN（不同本地接口）或一条直连一条 TURN，均需保持 writable。

退化处理
连接降为非写或销毁时，及时清理/替换引用并降级到单链路；恢复后回到双保活。

功耗策略
生产可根据 U₁/U₂ 健康度调大 ping 周期；验收阶段保持默认以保证可观测性。

不改上层 API
不新增/变更 SDP 与 Java/ObjC；所有逻辑封装在 native 层。

4) 源码修改位置清单（m125，仅 C++，无实现代码）

仅列“改哪里 + 改什么”。

4.1 p2p/base/p2p_transport_channel.{h,cc}（核心）

运行时开关状态
在构造/初始化读取 Field Trial，落地布尔 augur_multipath_enabled_。

维护两条连接引用
在 OnConnectionAdded / OnConnectionStateChange / OnConnectionDestroyed 链路中，按 connection->port()->Network()->type() 区分 ADAPTER_TYPE_WIFI 与 ADAPTER_TYPE_CELLULAR：

缓存各自最优且可写连接为 wifi_conn_、cell_conn_；

连接降级/销毁时及时替换/清空，确保每适配器仅 1 条有效引用。

放宽剪枝 & 保活

MaybeStartPinging()：AUGUR 模式对非 selected 但 writable 的 Wi-Fi/蜂窝连接也持续 ping。

PruneConnections()：AUGUR 模式对 Wi-Fi/蜂窝各保留一条最佳连接（或跳过剪枝）。

SortConnectionsAndUpdateState()：保持原排序，但不要将另一条可用连接标记为 PRUNED。

受控切换 selected（正宗切换）

暴露一个网络线程可调用的“按适配器切换”入口，内部调用现有 SwitchSelectedConnection(...) 流程；

切换必须记录“切换原因”并自动触发 SignalNetworkRouteChanged（既有流程的一部分）。

切换锁定窗口（新增）

新增 API：

- P2PTransportChannel::AugurSwitchSelectedByAdapter(rtc::AdapterType)
  - 功能：立即按适配器执行正宗切换（需要 `writable()`）。
  - 线程：网络线程。
  - 日志：[AUGUR-LINK] Force switch to adapter=…

- P2PTransportChannel::AugurForceSwitchWithWindow(rtc::AdapterType, int window_ms)
  - 功能：执行一次按适配器切换，并在 window_ms 期间“锁定”所选适配器；在锁定窗口内，来自 ICE 控制器/常规事件的自动切换会被拒绝，除非目标仍是同一适配器。
  - 门控点：SwitchSelectedConnectionInternal(...) 入口处校验 AugurIsSwitchAllowed(...)；若处于锁定窗口且目标适配器与锁定不一致，则放弃切换。
  - 线程：网络线程。
  - 日志：
    - 开启锁：[AUGUR-LINK] Lock enabled adapter=… window_ms=…
    - 拒绝切换：[AUGUR-LINK] Switch blocked by lock window. reason=…
    - 锁到期（window_ms>0）：[AUGUR-LINK] Lock expired
  - 永久锁：当 window_ms<=0 时表示“永久锁定”，不会自动解锁；需调用 AugurClearLock() 手动解锁。

- P2PTransportChannel::AugurClearLock()
  - 功能：清除当前锁定，恢复正常自动选路。
  - 线程：网络线程。
  - 日志：[AUGUR-LINK] Lock cleared

内部字段（仅描述，不暴露）：

- wifi_conn_ / cell_conn_：各自适配器的“最佳且可写”连接引用（优先可写、其次低 RTT）。
- augur_lock_until_ms_：锁定窗口的到期时间戳（ms）。
- augur_locked_adapter_：被锁定的适配器类型。

日志增强
在排序/切换/状态变化路径打印：每条连接的 adapter_type、writable/receiving、rtt、selected 标志、切换原因；统一前缀 [AUGUR-LINK]。

函数细则（主要入口与行为约束）

- AugurEnabled()
  - 受 Field Trial 控制，关闭时全部 AUGUR 逻辑短路，行为与官方一致。

- AugurMaybeUpdateBestAdapterConn(Connection*)
  - 在新增/状态变化时更新 wifi_conn_/cell_conn_。

- AugurIsBestAdapterConn(const Connection*)
  - 用于剪枝放宽：最佳且可写的适配器连接不被剪枝。

- AugurIsSwitchAllowed(Connection* target, IceSwitchReason)
  - 锁定窗口门控：若当前在锁定窗口且目标适配器与 augur_locked_adapter_ 不同，则拒绝切换；目标为空时亦拒绝。

- SwitchSelectedConnectionInternal(Connection*, IceSwitchReason)
  - 保持官方切换流程不变：更新 selected、配置 NetworkRoute、SignalNetworkRouteChanged → 上抛到 RtpTransportControllerSend 触发 BWE 重置与探测。

4.2 事件上抛链（确认畅通，通常无需改动）

pc/dtls_transport.{h,cc}：确认 ice_transport_->SignalNetworkRouteChanged 绑定到 DtlsTransport::OnNetworkRouteChanged 并继续上抛。

pc/rtp_transport.{h,cc}：确认 RtpTransport::OnNetworkRouteChanged 正常转发至 BaseChannel/MediaChannel（可加 INFO 日志记录新路由）。

pc/channel/*（BaseChannel/voice/video）：确认能打印 “Network route changed for {mid: …}”。

call/rtp_transport_controller_send.cc：确认 OnNetworkRouteChanged 在相关变更下执行“码率重置 + 探测”；如分支有 reset_bwe_on_adapter_id_change_ 等开关，确保默认开启或与 Field Trial 对齐。

4.3 字段/开关对齐（如你们分支有定制）

若定制了 IceController，确保不会强制 PRUNE 非 selected 连接，或在 AUGUR 模式下跳过该路径。

若新增了路由相关阈值或门限判断，保证 Wi-Fi↔蜂窝/直连↔TURN 的切换被视为“相关变更”。

5) 运行时配置与线程约束

线程：连接选择、状态维护、切换等操作必须在网络线程执行；跨线程决策需 PostTask 投递到网络线程。

锁定窗口：AugurForceSwitchWithWindow(...) 必须在网络线程调用；window_ms 到期自动清锁。

开关：运行时通过 --force-fieldtrials=WebRTC-AUGUR-Multipath/Enabled/ 开启（移动端按项目方式注入）；关闭即恢复官方行为。

TURN/直连：两条连接可能均经 TURN（不同本地接口）或一条直连一条 TURN；均需保持 writable 与 consent 新鲜。

6) 自测与验收流程（推荐先走 TURN）

环境

端 A：Android（同时开启 Wi-Fi 与蜂窝）

端 B：任意平台；优先经同一 TURN（最稳定）

可选：在 Wi-Fi 侧注入损伤（路由器限速、tc 或 mahimahi）

步骤

启动通话并开启 Field Trial。

观察 p2p 日志：Wi-Fi 与蜂窝各 1 条 writable 连接长期存在（≥2–3 分钟），无剪枝。

触发一次切到蜂窝（示例窗口 600 ms）：AugurForceSwitchWithWindow(ADAPTER_TYPE_CELLULAR, 600)，窗口到期后再切回 Wi‑Fi；重复两次。

预期：New selected connection …（p2p） → Network route changed for {mid: …}（pc） → Network route changed … Reset bitrates … / probing …（call/BWE）。

锁定期内可见：
- 如有自动切回尝试，将出现 `[AUGUR-LINK] Switch blocked by lock window. reason=…`，selected 不变；
- 锁到期后出现 `[AUGUR-LINK] Lock expired`，恢复正常自动选路。

长时间稳态：非 selected 连接持续收到 ping 回应（writable/receiving 维持）。

抗抖动：对 Wi-Fi 注入高 RTT/丢包，重复切换验证稳定性与可逆性。

7) 验收标准（必须全部满足）

双保活：通话 2–3 分钟，Wi-Fi 与蜂窝各 1 条 writable 连接，未被剪枝/回收。

正宗切换 & 上报：切换与切回均看到完整日志链（p2p → pc → call/BWE），BWE 确认重置并触发探测。

退化稳定：拔掉蜂窝或 Wi-Fi 后自动退回单链路；恢复后回到双保活。

回滚有效：关闭 Field Trial 后行为与官方一致。

8) 风险控制与回滚

风控指标：统计“非 selected 连接心跳开销/分钟”“切换频率/小时”；异常时降低 ping 频率或临时关闭开关。

回滚策略：仅需关闭 Field Trial；代码路径常驻但不生效。