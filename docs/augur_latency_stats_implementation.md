# Augur 延迟统计实现方案

## 概述

本模块实现了基于 U1/U2 状态空间的延迟统计和卡顿概率计算，用于分析端到端（D2D）延迟和识别卡顿事件。

## 核心概念

### 1. U1（单帧在途时间 - Frame Retransmission State Space）

**定义**：从帧发送到收到 ACK 的时间间隔

**计算公式**：
```
U1 = ACK接收时间 - 帧发送时间
```

**用途**：反映帧的往返时间（RTT），用于帧重传决策的状态空间

**数据收集**：
- 触发时机：收到 TransportFeedback（TCC 反馈）时
- 数据来源：`OnFrameAcked(frame_id, stall_flag)`
- 存储：`u1_data_points_` 向量

### 2. U2（最早未确认帧在途时间 - Main Path Switching State Space）

**定义**：从最早未确认帧发送到当前时间的时间间隔

**计算公式**：
```
U2 = 当前时间 - 最早未确认帧的发送时间
```

**用途**：反映主路径切换的状态空间，用于路径选择决策

**数据收集**：
- 触发时机：周期性采样（每 50ms）
- 采样对象：`unconfirmed_frames_` 中最老的帧
- 存储：`u2_data_points_` 向量

### 3. 状态空间（S1-S40）

**定义**：将 0-2000ms 的 in-flight 时间离散化为 40 个状态

**状态映射规则**：
```cpp
// 状态索引计算
state_index = in_flight_ms / 50ms
// S1: [0, 50ms)   -> index 0
// S2: [50, 100ms) -> index 1
// ...
// S40: [1950, 2000ms] -> index 39
```

**配置参数**：
- `kNumStates = 40`：状态数量
- `kStateBinSizeMs = 50`：每个状态的时间间隔（50ms）
- `kMaxInFlightMs = 2000`：最大在途时间（2000ms）

## 数据流

### 发送端（Sender）

#### 1. 帧发送记录

**位置**：`RtpTransportControllerSend::NotifyBweOfPacedSentPacket()`

**逻辑**：
```cpp
// 当视频帧的第一个包发送时
if (packet.is_first_packet_of_frame() && 
    packet.packet_type() == RtpPacketMediaType::kVideo) {
  uint32_t frame_id = packet.Timestamp();  // RTP timestamp 作为 frame_id
  Timestamp send_time = Timestamp::Millis(env_.clock().TimeInMilliseconds());
  latency_stats_->OnFrameSent(frame_id, send_time);
}
```

**存储**：
- `unconfirmed_frames_`：未确认帧队列（按 `send_time` 排序）
- 键：`Timestamp send_time`
- 值：`UnconfirmedFrame{frame_id, send_time, has_stall_from_ack}`

#### 2. ACK 处理

**位置**：`TransportFeedbackDemuxer::OnTransportFeedback()`

**逻辑流程**：

**方法1：使用扩展（优先）**
```cpp
// 从 TransportFeedback 扩展中获取多帧反馈
const auto& frame_feedbacks = feedback.frame_feedbacks();

// 对每个帧，在 2000ms 窗口内使用最新的 stall_flag
for (const auto& frame_feedback : frame_feedbacks) {
  uint32_t frame_id = frame_feedback.first;
  bool stall_flag = frame_feedback.second;
  
  // 如果帧已 ACK，更新 stall_flag
  // 如果帧未 ACK，调用 OnFrameAcked
  augur_latency_stats_->OnFrameAcked(frame_id, stall_flag);
  // 或
  augur_latency_stats_->UpdateFrameStallFlag(frame_id, stall_flag);
}
```

**方法2：从 TCC 包反馈聚合（fallback）**
```cpp
// 如果没有扩展，从 TCC 包反馈中按 RTP timestamp 聚合
// 将多个包的 ACK 聚合为帧级别的 ACK
std::map<uint32_t, std::set<int64_t>> frame_acks;
// ... 聚合逻辑 ...
for (const auto& frame_ack : frame_acks) {
  augur_latency_stats_->OnFrameAcked(frame_id, false);  // 无 stall_flag
}
```

**stall_flag 更新机制**：
- **窗口大小**：2000ms（`kStallFlagUpdateWindowMs`）
- **更新策略**：在窗口内，使用**最后一次**（最准确的）`stall_flag`
- **原因**：第一份 TCC 反馈时帧可能未渲染（`d2d_delay_ms = -1`，`stall_flag = false`），后续反馈时已渲染（`d2d_delay_ms > threshold`，`stall_flag = true`）

#### 3. U1 记录

**位置**：`AugurLatencyStats::OnFrameAcked()`

**逻辑**：
```cpp
bool OnFrameAcked(uint32_t frame_id, bool stall_flag) {
  // 1. 从 unconfirmed_frames_ 中查找并移除帧
  // 2. 计算 in_flight_ms = now - send_time
  // 3. 调用 RecordU1Direct(in_flight_ms, stall_flag, frame_id)
}
```

**存储**：
```cpp
DataPoint {
  timestamp: now,
  state_index: MapToState(in_flight_ms),  // 0-39
  is_stall: stall_flag,
  is_u1: true,
  frame_id: frame_id  // 用于后续更新 stall_flag
}
u1_data_points_.push_back(point);
```

### 接收端（Receiver）

#### 1. D2D 延迟计算

**位置**：`RemoteEstimatorProxy::CalculateEndToEndDelay()`

**逻辑**：
```cpp
int64_t CalculateEndToEndDelay(uint32_t rtp_timestamp) {
  // D2D delay = render_time - capture_time
  auto capture_it = frame_capture_times_.find(rtp_timestamp);
  auto render_it = frame_render_times_.find(rtp_timestamp);
  
  if (capture_it != end && render_it != end) {
    TimeDelta d2d_delay = render_time - capture_time;
    return d2d_delay.ms();
  }
  return -1;  // 无法计算
}
```

#### 2. Stall 标志设置

**位置**：`RemoteEstimatorProxy::MaybeBuildFeedbackPacket()`

**逻辑**：
```cpp
// 对每个帧计算 D2D 延迟
int64_t d2d_delay_ms = CalculateEndToEndDelay(frame_id);

// 判断是否卡顿（阈值：1200ms）
static const int64_t kStallThresholdMs = 1200;
bool stall_flag = (d2d_delay_ms > kStallThresholdMs);

// 收集所有帧的反馈
frame_feedbacks.emplace_back(frame_id, stall_flag);
```

#### 3. 多帧反馈扩展

**位置**：`TransportFeedback::SetFrameFeedbackExtensions()`

**格式**：
```
Flags(1B) | FrameCount(1B) | [FrameId(4B) | StallFlag(1B)] * FrameCount
```

**序列化**：
```cpp
// 新格式（多帧）
uint8_t flags = 0x00;  // 保留字段
packet[position++] = flags;
uint8_t frame_count = frame_feedbacks.size();
packet[position++] = frame_count;
for (const auto& feedback : frame_feedbacks) {
  ByteWriter<uint32_t>::WriteBigEndian(&packet[position], feedback.first);  // frame_id
  position += 4;
  packet[position++] = feedback.second ? 0x01 : 0x00;  // stall_flag
}
```

### 周期性处理

**位置**：`AugurLatencyStats::ProcessPeriodic()`

**调用时机**：建议每 50ms 调用一次

**逻辑**：

1. **U2 采样**（每 50ms）：
   ```cpp
   if (now - last_process_time_ >= 50ms) {
     // 采样最老的未确认帧
     auto oldest_it = unconfirmed_frames_.begin();
     int64_t in_flight_ms = (now - oldest_frame.send_time).ms();
     
     // 判断是否超时（>5000ms）
     bool stall_flag = (in_flight_ms > kTimeoutMs) ? true : oldest_frame.has_stall_from_ack;
     
     // 记录 U2
     RecordU2(in_flight_ms, stall_flag);
   }
   ```

2. **数据清理**（滑动窗口）：
   ```cpp
   // 移除超过 5 分钟的数据点
   Timestamp cutoff = now - TimeDelta::Millis(300000);  // 5 分钟
   u1_data_points_.erase(remove_if(..., timestamp < cutoff), ...);
   u2_data_points_.erase(remove_if(..., timestamp < cutoff), ...);
   
   // 移除超时的未确认帧（>5000ms）
   // 移除超过 5 分钟的未确认帧
   ```

3. **统计计算和日志**（每 10 秒）：
   ```cpp
   if (now - last_log_time_ >= 10000ms) {
     UpdateAndLogU1Statistics();
     UpdateAndLogU2Statistics();
   }
   ```

## 统计概率计算

### 1. P(stall) - 整体卡顿概率

**定义**：所有数据点中卡顿的比例

**计算公式**：
```cpp
P(stall) = total_stall_count / total_count
```

**示例**：
```
U1 P(stall) overall: 0.0000 (stalls=0, total=5041)
```

### 2. P(Si) - 状态出现概率

**定义**：状态 Si 在所有数据点中出现的比例

**计算公式**：
```cpp
P(Si) = count(Si) / total_count
```

**示例**：
```
U1-S1 [0-50ms): P(S)=0.8796, ... (count=4434, stalls=0)
U1-S2 [50-100ms): P(S)=0.1204, ... (count=607, stalls=0)
```

### 3. P(stall|Si) - 条件卡顿概率

**定义**：给定状态 Si 下，发生卡顿的条件概率

**计算公式**：
```cpp
P(stall|Si) = stall_count(Si) / count(Si)
```

**示例**：
```
U1-S1 [0-50ms): ..., P(stall|S)=0.0000 (count=4434, stalls=0)
```

### 统计更新逻辑

**位置**：`AugurLatencyStats::UpdateAndLogU1Statistics()` 和 `UpdateAndLogU2Statistics()`

**步骤**：

1. **计数**：
   ```cpp
   for (const auto& point : u1_data_points_) {
     int idx = point.state_index;
     u1_stats[idx].total_count++;
     if (point.is_stall) {
       u1_stats[idx].stall_count++;
     }
   }
   ```

2. **计算概率**：
   ```cpp
   // P(stall) overall
   double prob_stall_overall = total_stall_count / total_count;
   
   for (int i = 0; i < kNumStates; ++i) {
     // P(Si)
     stats.prob_state = stats.total_count / total_count;
     
     // P(stall|Si)
     if (stats.total_count > 0) {
       stats.prob_stall_given_state = stats.stall_count / stats.total_count;
     }
     
     stats.prob_stall_overall = prob_stall_overall;
   }
   ```

3. **日志输出**（所有 40 个状态）：
   ```cpp
   for (int state_idx = 0; state_idx < kNumStates; ++state_idx) {
     if (stats.total_count == 0) continue;  // 跳过无数据的状态
     
     RTC_LOG(LS_INFO) << "[Augur-LatencyStats]   U1-S" << (state_idx + 1) 
                      << " [" << state_start_ms << "-" << state_end_ms << "ms): "
                      << "P(S)=" << prob_state
                      << ", P(stall|S)=" << prob_stall_given_state
                      << " (count=" << stats.total_count 
                      << ", stalls=" << stats.stall_count << ")";
   }
   ```

## 关键配置参数

| 参数 | 值 | 说明 |
|------|-----|------|
| `kNumStates` | 40 | 状态数量（S1-S40） |
| `kStateBinSizeMs` | 50 | 每个状态的时间间隔（50ms） |
| `kMaxInFlightMs` | 2000 | 最大在途时间（2000ms） |
| `kTimeoutMs` | 5000 | 帧超时阈值（5000ms） |
| `kWindowSizeMs` | 300000 | 滑动窗口大小（5 分钟） |
| `kLogIntervalMs` | 10000 | 日志输出间隔（10 秒） |
| `kStallThresholdMs` | 1200 | D2D 延迟卡顿阈值（1200ms） |
| `kStallFlagUpdateWindowMs` | 2000 | stall_flag 更新窗口（2000ms） |

## 数据存储结构

### DataPoint（数据点）

```cpp
struct DataPoint {
  Timestamp timestamp;      // 记录时间（用于滑动窗口清理）
  int state_index;         // 状态索引（0-39）
  bool is_stall;           // 是否卡顿
  bool is_u1;              // true=U1, false=U2
  uint32_t frame_id;       // 帧 ID（用于更新 stall_flag）
};
```

### UnconfirmedFrame（未确认帧）

```cpp
struct UnconfirmedFrame {
  uint32_t frame_id;              // RTP timestamp
  Timestamp send_time;            // 发送时间
  bool has_stall_from_ack;        // 从 ACK 中获得的 stall 标志
};
```

### StateStats（状态统计）

```cpp
struct StateStats {
  int64_t total_count;            // 状态出现次数
  int64_t stall_count;            // 状态中卡顿次数
  double prob_state;              // P(Si)
  double prob_stall_given_state;  // P(stall|Si)
  double prob_stall_overall;      // P(stall)
};
```

## 线程安全

- 所有数据访问都通过 `Mutex lock_` 保护
- 使用 `RTC_GUARDED_BY(&lock_)` 和 `RTC_EXCLUSIVE_LOCKS_REQUIRED(&lock_)` 注解

## 日志输出示例

```
[Augur-LatencyStats] === Statistics (5min window) ===
[Augur-LatencyStats] U1 data points: 5041, U2 data points: 6077, Unconfirmed frames: 55
[Augur-LatencyStats] === U1 Statistics (Frame Retransmission State Space) ===
[Augur-LatencyStats] U1 P(stall) overall: 0.0000 (stalls=0, total=5041)
[Augur-LatencyStats]   U1-S1 [0-50ms): P(S)=0.8796, P(stall|S)=0.0000 (count=4434, stalls=0)
[Augur-LatencyStats]   U1-S2 [50-100ms): P(S)=0.1204, P(stall|S)=0.0000 (count=607, stalls=0)
...
[Augur-LatencyStats] === U2 Statistics (Main Path Switching State Space) ===
[Augur-LatencyStats] U2 P(stall) overall: 0.0000 (stalls=0, total=6077)
[Augur-LatencyStats]   U2-S1 [0-50ms): P(S)=0.8234, P(stall|S)=0.0000 (count=5001, stalls=0)
...
```

## 总结

1. **U1**：基于 ACK 反馈，反映帧的往返时间，用于重传决策
2. **U2**：基于周期性采样，反映最早未确认帧的在途时间，用于路径切换决策
3. **状态空间**：40 个状态（S1-S40），每个状态 50ms，覆盖 0-2000ms
4. **统计概率**：P(stall)、P(Si)、P(stall|Si)，每 10 秒计算和输出一次
5. **滑动窗口**：5 分钟窗口，自动清理旧数据
6. **stall_flag 更新**：2000ms 窗口内使用最新的 stall_flag，确保准确性

