默认 M125、单 transport、双连接（Wi-Fi 主/蜂窝备）已在 Day 1 跑通。

Day 2：数据采集与反馈链路（ACK/RTT）工程实现
0) 目标（落地口径）

发送端：对每帧赋 frame_id，建立 unacked_frames: frame_id → send_ts_ms；收到反馈计算 T_inflight。

接收端：用 Δt > 1/fps 的规则观测 stall；以批量 ACK 形式回传 {frame_id, recv_ts_ms, stall_flag, stall_ts_ms}。

蜂窝 RTT：在 未必选中的蜂窝连接上每 50ms 发送 8B 探测，形成连续 RTT_cell 曲线。

日志：帧级 in-flight、stall 标记、连续蜂窝 RTT 采样可见。

1) 帧标识与发送时间
1.1 frame_id 生成与携带

位置：video/encoder/video_stream_encoder.cc（编码完成后给本帧分配 frame_id，避免因重编码导致 ID 重复）。

携带：定义一个 RTP 头扩展（简单无状态），在 RtpVideoSender（或 RtpPayloadParams）把 frame_id 写入 RTP。

线程：Worker 线程（编码→打包→发送）。

1.2 send_ts 记录与未确认表

时机：该帧首个 RTP 分片入 pacer 时记录（或最后一个分片发出，二选一，保持一致）。

结构：flat_hash_map<uint32_t frame_id, int64_t send_ts_ms>（unacked_frames）。

清理：滑窗 5min 或容量上限（例如 60k）触发 GC。

2) 接收端观测：fps 估计 + stall 判定 + ACK 批量
2.1 “当前 fps”稳健估计

参考时点：以“渲染呈现回调时间”优先（最贴合用户感知）；若暂时难取，用“解码完成时间”近似。

估计方法（防抖动）：

维护最近 W=1~2s 的帧时间戳序列 R = {t_k}；

计算窗口内有效帧数 N，估计 fps_est = clamp(N / W, [5, 60])（给出上下限，防极端值）；

也可用 EMA：fps_ema = 0.2*inst + 0.8*fps_ema（每 200ms 更新一次）。

动态阈值：T_stall_thresh_ms = 1000.0 / fps_est。
例：30fps → 33.33ms；60fps → 16.67ms。

说明：这个阈值是“理想帧周期”。在弱网时 jitter 大，可加安全系数 α（如 α=1.5，阈值 = α/fps）。你要求的是 > 1/fps 判 stall；若后续误报多，建议把 α 打开为可配。

2.2 stall 判定与时间戳

对每一对相邻帧（按渲染/解码完成顺序）：

Δt = t_k - t_{k-1}；

若 Δt > 1000/fps_est 则 stall_flag=1，stall_ts_ms = t_k（或取 t_k - Δt/2，保持一致即可）。

与帧绑定：

将 stall_flag / stall_ts_ms 绑定在当前帧的 frame_id 上（在 RTP 头扩展解析处即可拿到 frame_id）。

2.3 ACK 批量上报（DataChannel 优先）

通道：DataChannel（SCTP，ordered=true，reliable=true），label="augur-ack"。

批量策略：

时间阈：每 33ms flush 一次；

数量阈：≥10 条立即 flush；

丢包复传：每批携带最近 1s 的记录（去重靠 frame_id），保证 ACK 丢失时仍能被后批次补上。

负载结构（建议 CBOR/Protobuf，小而紧）：

batch_seq: uint32
acks: [
  {frame_id: uint32, recv_ts_ms: int64, stall_flag: bool, stall_ts_ms: int64}
  ...
]
]


备选：RTCP APP。若你想完全走 RTP/RTCP 栈，可在 RTCP 解析处分发给 Augur 模块，消息体保持一致。

3) 发送端 ACK 消费与 T_inflight 采样
3.1 处理路径与时钟

入口：DataChannel 回调（或 RTCP APP 解析）→ 投递到 AugurStateManager。

时钟：全部以发送端本地时钟为准；无需端对端时钟同步。

计算：

查 send_ts_ms = unacked_frames[frame_id]；

now_ms = clock->TimeInMilliseconds()；

T_inflight_ms = now_ms - send_ts_ms；

记录样本：(frame_id, T_inflight_ms, stall_flag, stall_ts_ms)；

从 unacked_frames 移除该条。

3.2 U₁ 与 U₂ 的原始数据通路

U₁（已确认帧的在途时间）：把上述 T_inflight_ms, stall_flag 放入 5min 滑窗直方图（Day 3 继续统计成 P(S_i), P(stall|S_i)）。

U₂（最早未确认帧在途时间，Day 2 先打基础曲线）：

每 100ms 扫描 unacked_frames 找到最早 send_ts；

记 T_head_ms = now_ms - min_send_ts_ms（只是曲线与日志，Day 3 再统计）。

4) 蜂窝 RTT 主动探测（50ms，8B）
4.1 调度器与连接选择

组件：AugurProbeScheduler（挂在 P2PTransportChannel）。

连接：选定蜂窝连接 conn_cell（即便它不是 selected，也要保持可 ping）。

定时：每 50ms 触发 conn_cell->Ping()（STUN Binding Request，或自定义 8B 回显包均可，优先复用 ICE ping）。

4.2 RTT 曲线与平滑

数据：从 Connection 拉取最近一次 RT T（原生有记录），或在 OnConnectionStateChange/OnReadPacket 时测量回写。

平滑：EMA（ema = 0.2*sample + 0.8*ema）与原始值一起存。

缓冲：ring buffer（长度≥5min/50ms ≈ 6000 点）。

日志：可每 1s 聚合打印一次均值/分位；必要时也可 50ms 打点（注意日志量）。

5) 线程/背压/健壮性

unacked_frames 写入：Worker 线程（发送路径），通过 task-queue 与 AugurStateManager 同步。

ACK 接收：Network/Signaling 线程 → 投递到 AugurStateManager。

50ms Probe：Network 线程（贴近 ICE/Connection 层）。

背压：

DataChannel 拥塞：允许 ACK 批量延迟到 100–200ms；批次带最近 1s 冗余，确保可靠。

去重：发送端对重复 frame_id 直接忽略。

GC/泄漏：5min 滑窗 + 显式容量上限；定时清理过期 frame_id。

6) 配置项（Field Trial / k-v 开关）

WebRTC-AUGUR-Multipath/Enabled/（你已有）。

子开关（从 KeyValueConfig 读取）：

augur.ack_channel = datachannel|rtcp-app

augur.ack_batch_ms = 33

augur.ack_batch_size = 10

augur.rtt_probe_cell_ms = 50

augur.fps_window_ms = 1000（fps 统计窗口）

augur.fps_min = 5, fps_max = 60

augur.stall_alpha = 1.0（你的当前规则是 1/fps；若要更保守，可设 1.5）

augur.window_u_ms = 300000（5 分钟）

augur.log_flush_sec = 1

7) 日志规范（建议格式）
7.1 帧级 ACK（收到 ACK 立刻打印）
[AUGUR-ACK] fid=912345 send_ts=72639123 ack_ts=72639288 Tinflight_ms=165 stall=0 stall_ts=-1
[AUGUR-ACK] fid=912346 send_ts=72639157 ack_ts=72639590 Tinflight_ms=433 stall=1 stall_ts=372639230

7.2 fps 与 stall 判定（每 200ms）
[AUGUR-FPS] fps_est=29.7 thr_ms=33.7 last_dt_ms=41.2 stall=1 at=372639230

7.3 U₁/U₂ 心跳（每 10s）
[AUGUR-U1] win=300s samples=18450 bucket(ms):0-20:0.08 20-40:0.19 40-60:0.27 ... 300-400:0.06
[AUGUR-U1] P(stall|S):0-20:0.01 20-40:0.03 40-60:0.05 ... 300-400:0.21
[AUGUR-U2] T_head_ms=210 head_hist(ms):0-100:0.43 100-200:0.37 200-300:0.20

7.4 蜂窝 RTT（每 1s 聚合或每 50ms 直接打印）
[AUGUR-RTT] cell_rtt_ms=38 ema=41.2 selected=0

7.5 通道状态
[AUGUR-ACK-CH] type=datachannel label=augur-ack ordered=1 reliable=1 batch_tx=7 rx_ok