# Augur 总体实现细则

本文档从论文设计到代码落地，系统梳理 Augur 在本代码库中的完整实现。整体分为四个部分，每一部分都按照以下结构说明：

- **论文怎么做**
- **本实现怎么做**
- **核心代码路径与片段**

---

## 部分 1：环境准备与协议扩展设计

### 1.1 论文怎么做

论文中的整体假设与目标：

- **双路径环境**：终端同时拥有 Wi‑Fi 与蜂窝两条上行路径，用于视频上行传输。
- **底层传输**：在基础 RTP/RTCP/TCC（Transport-wide Congestion Control）协议之上扩展，实现帧级别时延与 stall 事件反馈。
- **关键能力**：
  - 能在发送端精准拿到**单帧发送时间**与**ACK 接收时间**，构建 `T_inflight`（in-flight delay）。
  - 能在接收端检测**端到端卡顿（stall）**并把“**卡顿标志 + 帧 ID + 卡顿发生时间**”反馈给发送端。
  - 能通过**TCC + 自定义 PING**获取 Wi‑Fi / 蜂窝 RTT 分布，为多路径决策提供 RTT CDF。

具体到协议扩展：

- **RTP 头扩展（Absolute Capture Time / 自定义扩展）**：携带“发送时间戳”，用于发送端/接收端统一度量帧的网络内在途时间与端到端时延。
- **RTCP TransportFeedback 扩展**：在原有 TCC 报文基础上增加：
  - `frame_id`：帧全局唯一标识（论文通常用 RTP timestamp）。
  - `stall_flag`：该帧是否发生端到端 stall。
  - `stall_timestamp`：stall 发生时刻（通常是渲染时间）。

### 1.2 本实现怎么做

本实现在 WebRTC 现有模块基础之上，做了三类改动：

1. **环境与模块梳理**：
   - 使用原生的 RTP/TCC 作为基础拥塞反馈通道。
   - 在 `RemoteEstimatorProxy` 中对接“端到端延迟回调”，收集捕获时间与渲染时间。
   - 在 `TransportFeedbackDemuxer` 中解析 TCC 并把帧级别反馈送入 `AugurLatencyStats`。

2. **协议扩展：在 RTCP TransportFeedback 上增加 Augur 扩展尾部**：

   - 定义了可选扩展区域（tail）：
     - **旧格式（单帧兼容）**：`Flags(1B) | FrameId(4B)`
     - **新格式（多帧，无时间戳）**：`Flags(1B) | FrameCount(1B) | [FrameId(4B) | StallFlag(1B)] * N`
     - **新格式（多帧，含时间戳）**：`Flags(1B) | FrameCount(1B) | [FrameId(4B) | StallFlag(1B) | StallTimestamp(8B)] * N`
   - `Flags` 的 bit0 用于指示是否包含 `StallTimestamp`。
   - 通过 `has_extension_`、`frame_feedbacks_`、`frame_feedbacks_with_timestamp_` 控制序列化/反序列化。

3. **RTT 获取：自定义 PING 机制**：

   - 在 `DualLinkStateManager` 内部为 Wi‑Fi / 蜂窝连接定期发送 8 字节的 PING 报文：
     - `Magic(1B) | LinkType(1B) | Seq(2B) | RelativeTimestamp(4B)`。
   - 使用**全局 `ping_sequence_`** 避免 Wi‑Fi / 蜂窝序列号冲突，分别维护 pending PING 列表，收到响应后更新 `wifi_rtt_ms` / `cell_rtt_ms`。

### 1.3 核心代码路径与片段

- **RTCP TransportFeedback 扩展（协议层）：**
  - 头文件：`modules/rtp_rtcp/source/rtcp_packet/transport_feedback.h`
  - 实现：`modules/rtp_rtcp/source/rtcp_packet/transport_feedback.cc`

  核心数据结构：

  ```cpp
  // transport_feedback.h
  struct FrameFeedback {
    uint32_t frame_id;
    bool stall_flag;
    int64_t stall_timestamp_ms;  // 渲染时间，毫秒
  };

  void SetFrameFeedbackExtension(uint32_t frame_id, bool stall_flag);
  void SetFrameFeedbackExtensions(const std::vector<std::pair<uint32_t, bool>>& frame_feedbacks);
  void SetFrameFeedbackExtensionsWithTimestamp(
      const std::vector<FrameFeedback>& frame_feedbacks);
  bool HasFrameFeedbackExtension() const { return has_extension_; }
  const std::vector<std::pair<uint32_t, bool>>& frame_feedbacks() const;
  const std::vector<FrameFeedback>& frame_feedbacks_with_timestamp() const;
  ```

  序列化逻辑：

  ```cpp
  // transport_feedback.cc
  size_t TransportFeedback::BlockLength() const {
    size_t extension_size = 0;
    if (has_extension_) {
      if (frame_feedbacks_with_timestamp_.empty() && frame_feedbacks_.empty()) {
        extension_size = 5;  // Flags(1B) + FrameId(4B)
      } else if (has_timestamp_in_extension_) {
        extension_size = 2 + frame_feedbacks_with_timestamp_.size() * 13;
      } else {
        extension_size = 2 + frame_feedbacks_.size() * 5;
      }
    }
    size_t sz = size_bytes_ + extension_size;
    return (sz + 3) & (~static_cast<size_t>(3));
  }

  bool TransportFeedback::Create(...) const {
    ...
    if (include_timestamps_) { /* 写 delta 部分 */ }

    // Serialize optional extension tail.
    if (has_extension_) {
      if (frame_feedbacks_with_timestamp_.empty() && frame_feedbacks_.empty()) {
        uint8_t flags = stall_flag_ ? 0x01 : 0x00;
        packet[(*position)++] = flags;
        ByteWriter<uint32_t>::WriteBigEndian(&packet[*position], frame_id_);
        *position += 4;
      } else {
        uint8_t flags = has_timestamp_in_extension_ ? 0x01 : 0x00;
        packet[(*position)++] = flags;
        uint8_t frame_count_byte = static_cast<uint8_t>(frame_count);
        packet[(*position)++] = frame_count_byte;
        if (has_timestamp_in_extension_) {
          for (const auto& feedback : frame_feedbacks_with_timestamp_) {
            ByteWriter<uint32_t>::WriteBigEndian(&packet[*position], feedback.frame_id);
            *position += 4;
            packet[(*position)++] = feedback.stall_flag ? 0x01 : 0x00;
            ByteWriter<int64_t>::WriteBigEndian(&packet[*position], feedback.stall_timestamp_ms);
            *position += 8;
          }
        } else {
          for (const auto& feedback : frame_feedbacks_) {
            ByteWriter<uint32_t>::WriteBigEndian(&packet[*position], feedback.first);
            *position += 4;
            packet[(*position)++] = feedback.second ? 0x01 : 0x00;
          }
        }
      }
    }
  }
  ```

- **端到端延迟与帧反馈构造（接收端）：**

  - 文件：`modules/remote_bitrate_estimator/remote_estimator_proxy.cc`

  关键点：

  - 注册 E2E 延迟回调，使解码/渲染层可以把 `capture_time` 与 `render_time` 回填给发送端：

    ```cpp
    RemoteEstimatorProxy::RemoteEstimatorProxy(...) {
      ...
      E2ELatencyRegistry::Instance().SetCallbacks(
          [this](uint32_t rtp_timestamp, Timestamp capture_time) {
            this->SetFrameCaptureTime(rtp_timestamp, capture_time);
          },
          [this](uint32_t rtp_timestamp, Timestamp render_time) {
            this->SetFrameRenderTime(rtp_timestamp, render_time);
          });
    }
    ```

  - 在构造 TCC 反馈包时，根据内部缓存的帧信息，设置 `frame_feedbacks` 或 `frame_feedbacks_with_timestamp`：

    ```cpp
    std::unique_ptr<rtcp::TransportFeedback>
    RemoteEstimatorProxy::MaybeBuildFeedbackPacket(...) {
      ...
      std::vector<std::pair<uint32_t, bool>> frame_feedbacks;
      std::vector<rtcp::TransportFeedback::FrameFeedback> frame_feedbacks_with_timestamp;
      ...
      // 根据 d2d_delay_ms 是否可用，决定是否填充 stall_timestamp_ms
      // 并设置 has_extension_ / has_timestamp_in_extension_
      ...
    }
    ```

- **RTT PING 机制（p2p 层 DualLink）：**

  - 头文件：`p2p/base/dual_link_state_manager.h`
  - 实现：`p2p/base/dual_link_state_manager.cc`

  关键逻辑（发送 PING）：

  ```cpp
  void DualLinkStateManager::SendPing(LinkType link_type) {
    CleanupExpiredPings();
    ping_sequence_++;
    uint32_t sequence = ping_sequence_;
    int64_t timestamp_us = rtc::TimeMicros();
    std::vector<uint8_t> ping_data = CreatePingMessage(link_type, sequence, timestamp_us);
    PendingPing pending(link_type, timestamp_us);
    pending_pings_[sequence] = pending;
    state->last_ping_sent_time_us = timestamp_us;
    bool sent = state->connection->SendCustomPing(ping_data.data(), ping_data.size());
    ...
  }
  ```

  响应与 RTT 更新：

  ```cpp
  void DualLinkStateManager::OnPingResponse(LinkType link_type,
                                            uint32_t sequence,
                                            int64_t rtt_us) {
    auto it = pending_pings_.find(sequence);
    if (it == pending_pings_.end()) { ... }
    if (it->second.link_type != link_type) { ... }
    int64_t now_us = rtc::TimeMicros();
    int64_t send_time_us = it->second.send_time_us;
    int64_t actual_rtt_us = now_us - send_time_us;
    int64_t rtt_ms = actual_rtt_us / 1000;
    UpdateRttStats(link_type, rtt_ms);
    pending_pings_.erase(it);
  }
  ```

---

## 部分 2：状态管理器实现（维护 U₁ / U₂ 状态）

### 2.1 论文怎么做

论文中的核心状态定义：

- **U₁（单帧在途时间）**：
  - 定义：某一帧从发送端发出到接收到 ACK 的时间（单帧 in-flight delay）。
  - 作用：用于评估单帧网络延迟分布，并为“重传触发（X₁）”提供风险指标。

- **U₂（最早未确认帧在途时间）**：
  - 定义：系统当前所有未确认帧中，**发送时间最早那一帧**的 in-flight 时间。
  - 作用：用于描述 send buffer / in-flight backlog 的“尾部压力”，为“主路径切换（X₂）”提供拥塞程度指标。

- **状态离散化**：
  - 将 `[0, T_max]`（例如 `[0, 400ms)`）等分为若干状态区间，如 S₁=[0,25ms)，S₂=[25,50ms) ... S₁₆=[375,400ms)。
  - 每个状态 i 对应一个中心点 `t_i`，用来与 RTT CDF 结合做决策。

- **定时记录**：
  - 论文中通常是以固定周期（如 10ms）采样当前 U₁/U₂ 的状态，把 `(状态, 是否stall)` 作为统计点积累到一个时间窗口内（例如 5 分钟）。

- **帧队列维护**：
  - 发送端维护一个按发送时间排序的未确认队列，ACK 到达时移除对应帧。
  - 队列头就是 U₂ 对应的帧。

### 2.2 本实现怎么做

本实现将上述逻辑集中在 `AugurLatencyStats` 中：

- **离散化与状态映射**：

  - 常量：

    ```cpp
    // augur_latency_stats.h
    static constexpr int kNumStates = 16;
    static constexpr int64_t kStateBinSizeMs = 25;   // 每个状态 25ms
    static constexpr int64_t kMaxInFlightMs = 400;   // U1/U2 状态空间 [0,400ms)
    ```

  - 映射函数：

    ```cpp
    int AugurLatencyStats::MapToState(int64_t in_flight_ms) const {
      if (in_flight_ms < 0) return 0;
      if (in_flight_ms >= kMaxInFlightMs) return kNumStates - 1;
      int state_index = static_cast<int>(in_flight_ms / kStateBinSizeMs);
      return std::min(state_index, kNumStates - 1);
    }
    ```

- **未确认帧队列与 U₂ 计算**：

  - 使用两个结构同步维护：
    - `unconfirmed_frames_by_time_`：按 `send_time` 排序的有序集合。
    - `unconfirmed_frames_by_id_`：从 `frame_id` 到前者迭代器的 hashmap，用于 O(1) 删除。

  - 帧发送时入队：

    ```cpp
    void AugurLatencyStats::OnFrameSent(uint32_t frame_id, Timestamp send_time) {
      MutexLock lock(&lock_);
      auto id_it = unconfirmed_frames_by_id_.find(frame_id);
      if (id_it != unconfirmed_frames_by_id_.end()) {
        unconfirmed_frames_by_time_.erase(id_it->second);
        unconfirmed_frames_by_id_.erase(id_it);
      }
      UnconfirmedFrame frame(frame_id, send_time);
      auto time_it = unconfirmed_frames_by_time_.insert(frame).first;
      unconfirmed_frames_by_id_[frame_id] = time_it;
    }
    ```

  - 获取当前 U₂ 对应的 in-flight 时间：

    ```cpp
    int64_t AugurLatencyStats::GetOldestInFlightMs() {
      MutexLock lock(&lock_);
      if (unconfirmed_frames_by_time_.empty()) return -1;
      Timestamp now = Clock::GetRealTimeClock()->CurrentTime();
      const UnconfirmedFrame& oldest_frame = *unconfirmed_frames_by_time_.begin();
      return (now - oldest_frame.send_time).ms();
    }
    ```

- **U₁ 记录（OnFrameAcked 路径）**：

  - 当收到某帧第一次 ACK（TCC/扩展）时：

    ```cpp
    bool AugurLatencyStats::OnFrameAcked(uint32_t frame_id, bool stall_flag) {
      Timestamp now = Clock::GetRealTimeClock()->CurrentTime();
      int64_t in_flight_ms = 0;
      bool found = false;
      Timestamp send_time = Timestamp::MinusInfinity();
      {
        MutexLock lock(&lock_);
        auto id_it = unconfirmed_frames_by_id_.find(frame_id);
        if (id_it != unconfirmed_frames_by_id_.end()) {
          auto time_it = id_it->second;
          send_time = time_it->send_time;
          in_flight_ms = (now - send_time).ms();
          found = true;
          unconfirmed_frames_by_time_.erase(time_it);
          unconfirmed_frames_by_id_.erase(id_it);
        }
      }
      if (found) {
        RecordU1Direct(in_flight_ms, stall_flag, frame_id);
      }
      return found;
    }
    ```

  - `RecordU1Direct` 会把 `in_flight_ms` 映射到 U₁ 状态，并记录是否 stall：

    ```cpp
    void AugurLatencyStats::RecordU1Direct(int64_t in_flight_ms,
                                           bool stall_flag,
                                           uint32_t frame_id) {
      MutexLock lock(&lock_);
      int state_index = MapToState(in_flight_ms);
      Timestamp now = Clock::GetRealTimeClock()->CurrentTime();
      DataPoint point(now, state_index, stall_flag, true, frame_id);
      u1_data_points_.push_back(point);
    }
    ```

- **U₂ 记录（周期性处理）**：

  - 在 `ProcessPeriodic` 中定期检查 `unconfirmed_frames_by_time_`，取队首计算 U₂ 并写入 `u2_data_points_`：

    ```cpp
    void AugurLatencyStats::RecordU2(int64_t in_flight_ms, bool stall_flag) {
      MutexLock lock(&lock_);
      int state_index = MapToState(in_flight_ms);
      Timestamp now = Clock::GetRealTimeClock()->CurrentTime();
      DataPoint point(now, state_index, stall_flag, false);
      u2_data_points_.push_back(point);
    }
    ```

  - U₂ 的 `stall_flag` 默认由“应用层 stall 回溯”写入（见下一部分），普通周期性采样时 `stall_flag=false`。

- **超时清理（>5000ms 的帧认为长堵塞并从队列移除）**：

  - 在定期处理函数中，超过 `kTimeoutMs` 的未确认帧会被视为卡顿并清理，避免队列无限膨胀，同时为统计提供“长期超时”的 stall 样本。

### 2.3 核心代码路径

- 状态定义与数据结构：`modules/remote_bitrate_estimator/augur_latency_stats.h`
- 实现与逻辑：`modules/remote_bitrate_estimator/augur_latency_stats.cc`

---

## 部分 3：卡顿反馈处理与状态关联

### 3.1 论文怎么做

论文中的 stall 处理流程大致为：

1. **接收端侧：卡顿判定**
   - 对每一帧计算端到端延迟 `D2D = render_time - capture_time`。
   - 若 `D2D > T_stall`（如 200ms / 350ms），判定该帧发生 stall。

2. **反馈机制**
   - 接收端在 RTCP ACK（如 TransportFeedback）中携带：
     - 帧唯一 ID `frame_id`（RTP timestamp）。
     - `stall_flag`（该帧是否 stall）。
     - 可选：`stall_timestamp`（渲染时刻或 stall 检测时刻）。

3. **发送端状态关联与回溯**
   - 收到 ACK 时立即根据 `send_time` 与 ACK 时间算出 U₁ 的 in-flight，并记录一个 `(U₁状态, stall_flag)` 样本。
   - 对于 stall 事件（U₁ 或 U₂）：
     - 根据 `stall_timestamp` 在状态日志时间轴上找到最接近的记录，把该记录的 `is_stall` 置为 true：
       - **U₁ 维度**：给“该帧所在的 U₁ 状态”加一次 stall。
       - **U₂ 维度**：给“该时间点的 U₂ 状态（oldest-in-flight）”加一次 stall。
   - 这样实现“应用层 stall 事件投影到网络状态空间”。

### 3.2 本实现怎么做

本实现中，stall 的产生与反馈路径跨越以下模块：

- 解码/渲染侧通过 `E2ELatencyRegistry` 把 `capture_time` / `render_time` 上报给 `RemoteEstimatorProxy`。
- `RemoteEstimatorProxy` 根据 `D2D` 计算 stall_flag，并在构造 TCC RTCP feedback 时写入 `TransportFeedback` 的扩展尾部。
- 发送端的 `TransportFeedbackDemuxer::OnTransportFeedback` 解析 extension：
  - 第一阶段：当某帧首次被 ACK（无论是否有 stall 信息），调用 `AugurLatencyStats::OnFrameAcked(frame_id, stall_flag)` → 产出 U₁ 样本。
  - 第二阶段：当后续更新反馈（带时间戳）到来时，调用 `UpdateFrameStallFlag` 做“状态回溯”，在 U₁/U₂ 的时间序列上补标 stall。

### 3.3 核心代码路径与片段

- **接收端：构造带 stall 的帧反馈（RemoteEstimatorProxy）**

  - 文件：`modules/remote_bitrate_estimator/remote_estimator_proxy.cc`

  关键逻辑（简化描述）：

  ```cpp
  // 构造 TransportFeedback 前，RemoteEstimatorProxy 持有每帧的 capture/render 时间

  std::unique_ptr<rtcp::TransportFeedback>
  RemoteEstimatorProxy::MaybeBuildFeedbackPacket(...) {
    ...
    std::vector<std::pair<uint32_t, bool>> frame_feedbacks;  // 无时间戳
    std::vector<rtcp::TransportFeedback::FrameFeedback>
        frame_feedbacks_with_timestamp;  // 含渲染时间

    // 遍历已完成 D2D 统计的帧，按帧粒度设置 stall_flag / stall_timestamp_ms
    // 然后调用 TransportFeedback::SetFrameFeedbackExtensions[WithTimestamp]

    ...
  }
  ```

- **发送端：解析 RTCP TransportFeedback 并驱动 AugurLatencyStats**

  - 文件：`modules/congestion_controller/rtp/transport_feedback_demuxer.cc`

  核心入口：

  ```cpp
  void TransportFeedbackDemuxer::OnTransportFeedback(
      const rtcp::TransportFeedback& feedback) {
    ...
    bool use_extension = false;
    if (augur_latency_stats_ && feedback.HasFrameFeedbackExtension()) {
      const auto& frame_feedbacks_with_timestamp = feedback.frame_feedbacks_with_timestamp();
      const auto& frame_feedbacks = feedback.frame_feedbacks();
      bool has_timestamps = !frame_feedbacks_with_timestamp.empty();
      ...
      // 处理带时间戳的扩展反馈
      if (has_timestamps) {
        for (const auto& frame_feedback : frame_feedbacks_with_timestamp) {
          uint32_t frame_id = frame_feedback.frame_id;
          bool stall_flag = frame_feedback.stall_flag;
          int64_t stall_ts_ms = frame_feedback.stall_timestamp_ms;
          // 1) OnFrameAcked: 产生 U1 样本
          bool acked = augur_latency_stats_->OnFrameAcked(frame_id, stall_flag);
          // 2) UpdateFrameStallFlag: 根据 stall_ts_ms 在 U1/U2 时间轴上回溯打点
          if (stall_ts_ms > 0) {
            augur_latency_stats_->UpdateFrameStallFlag(
                frame_id, stall_flag, stall_ts_ms);
          }
        }
      } else {
        // 仅有 frame_id + stall_flag，无时间戳时，只能在 OnFrameAcked 里记录 U1 stall
        for (const auto& fb : frame_feedbacks) {
          uint32_t frame_id = fb.first;
          bool stall_flag = fb.second;
          augur_latency_stats_->OnFrameAcked(frame_id, stall_flag);
        }
      }
      use_extension = true;
    }
    ...
  }
  ```

  同时，为了兼容没有扩展的情况，还会从 TCC 报文中按 `transport_sequence_number -> rtp_timestamp` 聚合 ACK，调用 `OnFrameAcked(frame_id, false)` 提供 U₁ 样本。

- **状态回溯与 U₂ stall 计数（AugurLatencyStats 内部）**

  - `UpdateFrameStallFlag` 会：
    - 根据 `stall_timestamp_ms` 找到时间上最接近的 U₁ / U₂ 采样点。
    - 把对应 `DataPoint` 的 `is_stall` 置为 true，使该状态的 `stall_count` 增加。

  伪代码示例（实际实现包含更多日志与清理逻辑）：

  ```cpp
  void AugurLatencyStats::UpdateFrameStallFlag(uint32_t frame_id,
                                               bool stall_flag,
                                               int64_t stall_timestamp_ms) {
    MutexLock lock(&lock_);
    Timestamp stall_ts = Timestamp::Millis(stall_timestamp_ms);
    // 遍历 u1_data_points_ / u2_data_points_，找到时间最接近 stall_ts 的点
    // 并将其 is_stall |= stall_flag
    ...
  }
  ```

---

## 部分 4：概率模型与多路径决策实现

### 4.1 论文怎么做

在论文中，Augur 基于 U₁ / U₂ 的状态统计，构建概率模型并做两类决策：

1. **概率模型**

   - 对给定时间窗口（例如 5 分钟）内的状态序列，统计：
     - 每个状态 `Sᵢ` 的出现概率：`P(Sᵢ)`。
     - 每个状态下的 stall 概率：`P(stall | Sᵢ)`。
   - U₁ 用于“单帧重传”问题，U₂ 用于“主路径切换”问题。

2. **重传决策（X₁，基于 U₁）**

   - 目标：在蜂窝使用预算约束下（`δ₁`），选择一个阈值 `k₁`，当当前 U₁ 状态 `≥ S_{k₁}` 时，允许走蜂窝重传。
   - 数学上通常是一个“增益最大化 + 使用约束”的 ILP 近似：

     - `a_i = P(Sᵢ)`，`b_i = P(stall|Sᵢ)`，`c_i = P(RTT_cell <= deadline_i)`。
     - 使用预算：`usage_limit = δ₁ * P(stall)`。
     - 从高状态往低状态（S_max → S₁）累加，找到在 `累计使用 <= usage_limit` 下，`累计增益 Σ a_i * b_i * c_i` 最大的那个 k。

3. **主路径切换决策（X₂，基于 U₂）**

   - 类似地，使用 U₂ 的状态模型与另一个预算 `δ₂`：
     - 选出阈值 `k₂`，当当前 U₂ 状态 `≥ S_{k₂}` 时，考虑把主路径从 Wi‑Fi 切到蜂窝。
   - 同时要满足：
     - 蜂窝 RTT 优于 Wi‑Fi：`RTT_cell < RTT_wifi`。
     - 应有某种关系保证 U₂ 的策略不比 U₁ 更激进（例如 `k₂ ≥ k₁`）。

### 4.2 本实现怎么做

实现中将“概率模型 + ILP 决策”拆分到两个模块：

- **统计模块：AugurLatencyStats**：负责在 5 分钟滑动窗口内构建 U₁ / U₂ 的 `StateStats`：

  ```cpp
  struct StateStats {
    int64_t total_count = 0;
    int64_t stall_count = 0;
    double prob_state = 0.0;             // P(S)
    double prob_stall_given_state = 0.0; // P(stall|S)
    double prob_stall_overall = 0.0;     // P(stall)
  };
  ```

  - U₁ 模型：`GetU1StateModel()`
  - U₂ 模型：`GetU2StateModel()` / `ComputeU2BackupThreshold()`

- **策略模块：AugurMultipathAgent + DualLinkStateManager**：
  - `AugurMultipathAgent`：给出 U₁ / U₂ 阈值 `u1_threshold_state_` / `u2_threshold_state_`，以及在线决策函数：
    - `ShouldUseCellularForRetransmission(u1_inflight_ms)`
    - `ShouldSwitchPrimaryToCellular(u2_inflight_ms)`
  - `DualLinkStateManager`：在 p2p 层利用上述接口 + PING RTT 实现主路径切换（Wi‑Fi ↔ 蜂窝）。

#### 4.2.1 U₁ 模型与重传决策（X₁）

- 统计 U₁ 状态：

  ```cpp
  std::vector<AugurLatencyStats::StateStats> u1_model = latency_stats_->GetU1StateModel();

  double p_stall_total = 0.0;
  std::vector<double> a(kNumStates, 0.0);
  std::vector<double> b(kNumStates, 0.0);

  for (int i = 0; i < kNumStates; ++i) {
    const StateStats& s = u1_model[i];
    a[i] = s.prob_state;
    b[i] = s.prob_stall_given_state;
    p_stall_total += a[i] * b[i];
  }
  ```

- ILP 式阈值搜索：

  ```cpp
  int u1_best_k = -1;
  double u1_best_gain = -1.0;

  if (p_stall_total > 0.0) {
    double usage_limit = config_.delta_u1 * p_stall_total;
    double cum_usage = 0.0;
    double cum_gain = 0.0;

    for (int i = kNumStates - 1; i >= 0; --i) {
      double state_center_ms = i * kStateBinSizeMs + 0.5 * kStateBinSizeMs;
      double deadline_ms = config_.t_thresh_ms - state_center_ms;
      double c_i = 0.0;
      if (deadline_ms > 0.0) {
        c_i = rtt_provider_->GetCellularRttCdf(deadline_ms);
      }

      cum_usage += a[i];
      cum_gain += a[i] * b[i] * c_i;

      if (cum_usage <= usage_limit && cum_gain > u1_best_gain) {
        u1_best_gain = cum_gain;
        u1_best_k = i;
      }
    }
  }

  u1_threshold_state_ = u1_best_k;
  ```

- 在线重传决策：

  ```cpp
  bool AugurMultipathAgent::ShouldUseCellularForRetransmission(
      int64_t u1_inflight_ms) const {
    if (u1_threshold_state_ < 0) return false;
    int state_index = MapToStateFromMs(u1_inflight_ms);
    if (state_index < u1_threshold_state_) return false;

    double state_center_ms = state_index * kStateBinSizeMs + 0.5 * kStateBinSizeMs;
    double deadline_ms = config_.t_thresh_ms - state_center_ms;
    if (deadline_ms <= 0.0) return false;
    double p_backup = rtt_provider_->GetCellularRttCdf(deadline_ms);
    return p_backup > 0.0;
  }
  ```

#### 4.2.2 U₂ 模型与主路径切换决策（X₂）

- 统计 U₂ 状态并计算 `P(S)` / `P(stall|S)`：

  ```cpp
  int AugurLatencyStats::ComputeU2BackupThreshold(
      const std::vector<double>& p_backup, double delta) {
    ...
    std::vector<StateStats> u2_stats(kNumStates);
    int64_t total_count = 0;
    int64_t total_stall = 0;
    for (const auto& point : u2_data_points_) {
      int idx = point.state_index;
      ...
      u2_stats[idx].total_count++;
      total_count++;
      if (point.is_stall) {
        u2_stats[idx].stall_count++;
        total_stall++;
      }
    }
    ...
    double p_stall_total = 0.0;
    for (int i = 0; i < kNumStates; ++i) {
      StateStats& stats = u2_stats[i];
      if (stats.total_count > 0) {
        stats.prob_state = static_cast<double>(stats.total_count) /
                           static_cast<double>(total_count);
        stats.prob_stall_given_state =
            static_cast<double>(stats.stall_count) /
            static_cast<double>(stats.total_count);
      } else {
        stats.prob_state = 0.0;
        stats.prob_stall_given_state = 0.0;
      }
      p_stall_total += stats.prob_state * stats.prob_stall_given_state;
    }

    double usage_limit = delta * p_stall_total;

    double cum_usage = 0.0;
    double cum_gain = 0.0;
    int best_k = -1;
    double best_gain = -1.0;

    for (int i = kNumStates - 1; i >= 0; --i) {
      double a_i = u2_stats[i].prob_state;
      double b_i = u2_stats[i].prob_stall_given_state;
      double c_i = p_backup[i];

      cum_usage += a_i;
      cum_gain += a_i * b_i * c_i;

      if (cum_usage <= usage_limit && cum_gain > best_gain) {
        best_gain = cum_gain;
        best_k = i;
      }
    }

    return best_k;
  }
  ```

- `AugurMultipathAgent` 中的 U₂ 阈值更新：

  ```cpp
  void AugurMultipathAgent::UpdatePolicy() {
    ...
    std::vector<double> u2_p_backup(kNumStates, 0.0);
    for (int i = 0; i < kNumStates; ++i) {
      double state_center_ms = i * kStateBinSizeMs + 0.5 * kStateBinSizeMs;
      double deadline_ms = config_.t_thresh_ms - state_center_ms;
      if (deadline_ms > 0.0) {
        u2_p_backup[i] = rtt_provider_->GetCellularRttCdf(deadline_ms);
      } else {
        u2_p_backup[i] = 0.0;
      }
    }

    int u2_best_k = latency_stats_->ComputeU2BackupThreshold(
        u2_p_backup, config_.delta_u2);
    u2_threshold_state_ = u2_best_k;

    if (u2_best_k >= 0) {
      RTC_LOG(LS_INFO) << "[Augur-Policy] U2 threshold: S" << (u2_best_k + 1)
                       << ", delta=" << config_.delta_u2
                       << ", T_thresh=" << config_.t_thresh_ms;
    } else {
      RTC_LOG(LS_INFO) << "[Augur-Policy] U2 threshold: not available";
    }

    // U1 阈值更新略，同前小节
  }
  ```

- 在线主路径切换判断：

  ```cpp
  bool AugurMultipathAgent::ShouldSwitchPrimaryToCellular(
      int64_t u2_inflight_ms) const {
    if (u2_threshold_state_ < 0) return false;
    int state_index = MapToStateFromMs(u2_inflight_ms);
    if (state_index < u2_threshold_state_) return false;

    double state_center_ms = state_index * kStateBinSizeMs + 0.5 * kStateBinSizeMs;
    double deadline_ms = config_.t_thresh_ms - state_center_ms;
    if (deadline_ms <= 0.0) return false;
    double p_backup = rtt_provider_->GetCellularRttCdf(deadline_ms);
    return p_backup > 0.0;
  }
  ```

#### 4.2.3 路径切换控制（DualLinkStateManager）

- 文件：`p2p/base/dual_link_state_manager.cc`

- 主路径从 Wi‑Fi → 蜂窝：

  ```cpp
  void DualLinkStateManager::MaybeUpdatePrimaryPath() {
    ...
    int64_t oldest_inflight_ms = latency_stats->GetOldestInFlightMs();
    bool u2_triggers_switch =
        multipath_agent_->ShouldSwitchPrimaryToCellular(oldest_inflight_ms);

    int64_t wifi_rtt_ms = GetWiFiRtt();
    int64_t cell_rtt_ms = GetCellularRtt();

    if (primary_link_ == LinkType::kWiFi) {
      bool rtt_gate_ok = (wifi_rtt_ms > 0 && cell_rtt_ms > 0 &&
                          cell_rtt_ms < wifi_rtt_ms);
      if (u2_triggers_switch && HasCellularConnection() && rtt_gate_ok) {
        primary_link_ = LinkType::kCellular;
        RTC_LOG(LS_INFO) << "[Augur-Policy] Primary path switched to Cellular: "
                         << "oldest_inflight_ms=" << oldest_inflight_ms
                         << ", wifi_rtt_ms=" << wifi_rtt_ms
                         << ", cell_rtt_ms=" << cell_rtt_ms;
      }
    } else {
      bool wifi_available = HasWiFiConnection();
      // 论文式恢复策略：当 U2 不再触发、WiFi 可用且 RTT 不劣于蜂窝时回切
      int wifi_state_index = map_ms_to_state(wifi_rtt_ms);
      bool wifi_good = wifi_available &&
                       (wifi_rtt_ms > 0) &&
                       (u2_threshold_state >= 0) &&
                       (wifi_state_index >= 0) &&
                       (wifi_state_index < u2_threshold_state);
      bool wifi_recovered = wifi_good;

      if (wifi_recovered) {
        primary_link_ = LinkType::kWiFi;
        RTC_LOG(LS_INFO) << "[Augur-Policy] Primary path switched back to WiFi: "
                         << "oldest_inflight_ms=" << oldest_inflight_ms
                         << ", wifi_rtt_ms=" << wifi_rtt_ms
                         << ", cell_rtt_ms=" << cell_rtt_ms;
      }
    }
  }
  ```

- 这里的钥匙是：
  - **Wi‑Fi → 蜂窝**：必须满足 `U2 触发 + HasCellularConnection + RTT_cell < RTT_wifi`。
  - **蜂窝 → Wi‑Fi**：当 Wi‑Fi 对应的“状态桶”低于 U₂ 阈值（即 backlog 压力缓解）时回切。

### 4.3 小结

- **论文视角**：用 U₁ / U₂ 构建 `P(S)` 与 `P(stall|S)`，并在蜂窝使用预算约束下解一个简单的 ILP 近似，得到重传与主路径切换的状态阈值。
- **实现视角**：
  - `AugurLatencyStats` 负责采样、记录、统计 U₁/U₂ 状态与 stall 计数。
  - `RemoteEstimatorProxy + TransportFeedback + TransportFeedbackDemuxer` 负责把应用层的端到端 stall 事件投影到这些状态上。
  - `AugurMultipathAgent` 用 RTT CDF 与状态模型解出阈值并提供在线决策接口。
  - `DualLinkStateManager` 在 p2p 层真正执行“Wi‑Fi / 蜂窝切换”与 ping‑RTT 监控。
