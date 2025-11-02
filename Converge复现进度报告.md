# Converge 多路径传输系统复现进度报告

## 📋 文档概述

**项目名称**：基于 WebRTC M125 的双链路视频传输系统  
**复现目标**：Converge 多路径视频传输核心功能  
**当前进度**：30% （基础架构完成，核心功能待实现）  
**最后更新**：2025-10-31

---

## ✅ 已完成模块（30%）

### 1. RTP/RTCP 多路径扩展（100%）

#### 1.1 RTP 扩展头
**实现文件**：`modules/rtp_rtcp/source/rtp_header_extensions.h`

**已实现功能**：
- ✅ PathID（1字节）：路径标识符
- ✅ MpSequence Number（4字节）：多路径序列号
- ✅ MpTransport Sequence Number（4字节）：多路径传输序列号

**实现方式**：
```cpp
struct MultiPathExtensionData {
  uint8_t path_id;
  uint32_t mp_sequence_number;
  uint32_t mp_transport_sequence_number;
};
```

#### 1.2 RTCP 反馈扩展
**实现文件**：`modules/congestion_controller/rtp/transport_feedback_adapter.cc`

**已实现功能**：
- ✅ 按 PathID 分组 RTCP 反馈
- ✅ 路由反馈到对应的 GCC 实例

**关键代码**：
```cpp
// 按 PathID 分组
std::map<uint8_t, std::vector<PacketResult>> path_packets;

// 为每个 PathID 提取独立的反馈
for (const auto& [path_id, packets] : path_packets) {
  multipath_gcc_coordinator_->OnTransportPacketsFeedback(path_id, feedback);
}
```

---

### 2. PathID 自动分配机制（100%）

**实现文件**：`p2p/base/p2p_transport_channel.cc`

**已实现功能**：
- ✅ 基于 `AdapterType` 自动分配 PathID
  - `ADAPTER_TYPE_WIFI` → PathID = 0
  - `ADAPTER_TYPE_CELLULAR` → PathID = 1
- ✅ 连接状态管理（只有 writable 连接才能使用）
- ✅ 连接动态替换（销毁时查找备用连接）

**分配规则**：
```cpp
uint8_t path_id;
if (adapter_type == rtc::ADAPTER_TYPE_CELLULAR) {
  path_id = 1;  // 蜂窝网络
} else {
  path_id = 0;  // WiFi、以太网等
}
```

---

### 3. 多路径管理器（100%）

**实现文件**：`call/multipath_manager.h/cc`

**已实现功能**：
- ✅ 路径注册与移除
- ✅ 路径状态维护（活跃/禁用）
- ✅ 路径统计信息（RTT、丢包率、速率）
- ✅ 路径查询接口

**核心数据结构**：
```cpp
struct PathInfo {
  uint8_t path_id;
  bool is_active;
  int64_t rtt_ms;
  DataRate current_rate;
  double loss_rate;
  uint64_t sent_packets;
  uint64_t received_packets;
};
```

---

### 4. 拥塞控制协调器（100%）

**实现文件**：`call/multipath_gcc_coordinator.h/cc`

**已实现功能**：
- ✅ 为每条路径创建独立的 GCC 实例
- ✅ 分别计算每条路径的发送速率 S_i
- ✅ 汇总总速率：ΣS_i = S_0 + S_1 + ...
- ✅ Transport Sequence 映射（transport_seq → PathID）
- ✅ 实时码率输出（每 3 秒）

**关键功能**：
```cpp
// 每条路径独立的 GCC
std::map<uint8_t, GccInstance> gcc_instances_;

// 计算总速率
DataRate GetTotalRate() const {
  DataRate total = DataRate::Zero();
  for (const auto& [path_id, instance] : gcc_instances_) {
    if (instance.is_active) {
      total += instance.current_rate;
    }
  }
  return total;
}
```

**日志输出**：
```
[Converge-Bitrate] Path0=2500kbps Path1=1500kbps Total=4000kbps
```

---

### 5. 传输层路由（100%）

**实现文件**：`pc/multipath_rtp_transport.cc`

**已实现功能**：
- ✅ 根据 PathID 路由 RTP/RTCP 包
- ✅ 动态适应单路径模式
- ✅ P2P 层 Connection 映射

**路由逻辑**：
```cpp
// 提取 PathID
uint8_t path_id = ExtractPathId(*packet);

// 获取对应的 transport
PacketTransportInternal* transport = GetTransportForPath(path_id);

// 发送
bool result = SrtpTransport::SendRtpPacket(packet, options, flags);
```

---

### 6. 异步网络兼容（方案C）（100%）

**实现文件**：`pc/multipath_rtp_transport.cc`

**已实现功能**：
- ✅ 双网 ↔ 单网互通
- ✅ 保持原始 PathID，使用可用 transport

**核心思想**：
```
场景：双网发送端 → 单网接收端

接收端收到 PathID=1 的包：
  ❌ 方案A：丢弃反馈 → Path1 无反馈
  ❌ 方案B：修改 PathID=1 → 0 → Path1 仍无反馈
  ✅ 方案C：使用 Path0 transport 发送，但保持 PathID=1 → 正确！
```

---

## ❌ 未完成模块（70%）

### 🔴 P0 级别：编码器速率连接（0%）⚠️ 最关键

**当前问题**：
```
MultipathGccCoordinator 计算：ΣS_i = 4000 kbps ✅
编码器实际使用：单路径 GCC ≈ 2800 kbps ❌
带宽浪费：~1200 kbps（30%）
```

**原因分析**：
```cpp
// call/rtp_transport_controller_send.cc:738-739
if (controller_)
  PostUpdates(controller_->OnTransportPacketsFeedback(feedback));
  // ↑ 这里使用的是单路径 GCC，无法识别 PathID
  // MultipathGccCoordinator 的总速率没有被使用！
```

**需要实现**：
1. 从 MultipathGccCoordinator 获取总速率
2. 构造 NetworkControlUpdate 消息
3. 通过 PostUpdates() 传递给编码器

**预期效果**：
- 编码器目标速率：4000 kbps（而非 2800 kbps）
- 视频质量显著提升

---

### 🟡 P1 级别：视频感知调度器（0%）

**Converge 文档要求**：

#### 7.1 包优先级分类
**需要实现**：
- ❌ 识别重传包（优先级 1）
- ❌ 识别 I 帧/关键帧（优先级 2）
- ❌ 识别 SPS 包（优先级 3）
- ❌ 识别 PPS 包（优先级 4）
- ❌ 识别 FEC 包（优先级 5）
- ❌ 普通媒体包（优先级 6）

**实现位置**：`call/multipath_scheduler.cc`（新增）

**识别方法**：
```cpp
ClassifyPacket(RtpPacketToSend* packet):
  1. IF packet->IsRetransmission() → 优先级 1
  2. ELSE IF packet->IsFec() → 优先级 5
  3. ELSE 解析 NAL type：
      NAL type = 5 (H.264 IDR) → 优先级 2
      NAL type = 7 (SPS) → 优先级 3
      NAL type = 8 (PPS) → 优先级 4
      其他 → 优先级 6
```

#### 7.2 快路径选择算法
**公式**：
```
cpt_i = (N × k) / rate_i + rtt_i / 2

N: 当前帧的 RTP 包总数
k: RTP 包最大大小（1200 字节）
rate_i: 路径 i 的实际吞吐量
rtt_i: 路径 i 的往返时延

fast_path_id = argmin(cpt_i)
```

**需要实现**：
```cpp
uint8_t SelectFastPath(size_t packet_count) {
  uint8_t fast_path_id = 0;
  double min_cpt = std::numeric_limits<double>::max();
  
  for (auto& [path_id, path] : paths_) {
    double cpt = (packet_count * 1200.0) / path.rate_bps + 
                 (path.rtt_ms / 2.0);
    if (cpt < min_cpt) {
      min_cpt = cpt;
      fast_path_id = path_id;
    }
  }
  return fast_path_id;
}
```

#### 7.3 P_max 计算
**公式**：
```
P_max = ⌊(S_i × T) / L⌋

S_i: 路径 i 的发送速率（字节/秒）
T: 时间窗口（建议 100ms）
L: RTP 包平均长度（1200 字节）
```

**需要实现**：
```cpp
size_t CalculatePmax(uint8_t path_id) {
  PathInfo* path = GetPath(path_id);
  const TimeDelta window = TimeDelta::Millis(100);
  const size_t packet_size = 1200;
  
  size_t max_packets = static_cast<size_t>(
      (path->current_rate.bps() / 8 * window.seconds()) / packet_size);
  
  return max_packets;
}
```

#### 7.4 数据包调度策略
**需要实现**：

**步骤 1**：调度高优先级包（优先级 1-4）
```cpp
// 优先分配到快路径，直到 P_max
// 溢出部分按优先级分配到其他路径
for (auto& packet : high_priority_packets) {
  if (fast_path_count < P_max) {
    packet.assigned_path_id = fast_path_id;
    fast_path_count++;
  } else {
    // 分配到其他路径
    packet.assigned_path_id = FindBestAlternatePath();
  }
}
```

**步骤 2**：调度 FEC 包（优先级 5）
```cpp
// FEC 包分配到原路径（其保护的媒体包所属路径）
for (auto& fec_packet : fec_packets) {
  fec_packet.assigned_path_id = fec_packet.original_path_id;
}
```

**步骤 3**：调度媒体包（优先级 6）
```cpp
// 按 S_i / ΣS_i 比例分配
for (uint8_t path_id : active_paths) {
  double ratio = S_i / total_rate;
  size_t allocation = media_packet_count * ratio;
  
  // 分配对应数量的媒体包到该路径
  for (size_t j = 0; j < allocation; j++) {
    media_packets[idx++].assigned_path_id = path_id;
  }
}
```

**工作量估计**：~500 行代码

---

### 🟡 P1 级别：QoE 监控与反馈（0%）

**Converge 文档要求**：

#### 8.1 FCD（帧构建延迟）计算
**公式**：
```
FCD = t_end - t_start

t_start: 接收端收到该帧第一个 RTP 包的时间
t_end: 接收端收集完该帧所有必需包的时间
```

**实现位置**：`modules/video_coding/frame_buffer2.cc`

**需要实现**：
```cpp
void FrameBuffer::OnPacketReceived(const RtpPacket& packet) {
  int64_t frame_id = packet.frame_id;
  
  if (!frame_start_time_.count(frame_id)) {
    frame_start_time_[frame_id] = clock_->CurrentTime();  // t_start
  }
  
  if (IsFrameComplete(frame_id)) {
    Timestamp t_end = clock_->CurrentTime();
    TimeDelta fcd = t_end - frame_start_time_[frame_id];
    
    // 记录 FCD
    frame_fcd_[frame_id] = fcd;
  }
}
```

#### 8.2 IFD（帧间延迟）计算
**公式**：
```
IFD = t_render_current - t_render_previous

IFD_expected = 1000ms / framerate
例如：30fps → IFD_expected = 33.33ms
```

**触发条件**：
```
IF IFD > IFD_expected:
  生成 QoE 反馈
```

**需要实现**：
```cpp
void OnFrameReadyForDecode(Frame* frame) {
  Timestamp t_current = clock_->CurrentTime();
  
  if (last_frame_time_.IsFinite()) {
    TimeDelta ifd = t_current - last_frame_time_;
    TimeDelta ifd_expected = TimeDelta::Millis(1000.0 / current_framerate_);
    
    if (ifd > ifd_expected) {
      // 触发 QoE 反馈
      GenerateQoeFeedback(frame);
    }
  }
  
  last_frame_time_ = t_current;
}
```

#### 8.3 α（早到/迟到包数量）计算
**定义**：
```
α = 早到包数量 - 迟到包数量

判定标准：
  快路径基准时间 = 快路径上该帧最后一个包的到达时间
  
  早到包：慢路径包的到达时间 < 快路径基准时间
  迟到包：慢路径包的到达时间 > 快路径基准时间
```

**需要实现**：
```cpp
int CalculateAlpha(const Frame& frame, uint8_t fast_path_id) {
  // 找到快路径最后一个包的到达时间
  Timestamp fast_path_last_time = Timestamp::MinusInfinity();
  for (const auto& packet : frame.packets) {
    if (packet.path_id == fast_path_id) {
      fast_path_last_time = std::max(fast_path_last_time, packet.arrival_time);
    }
  }
  
  // 统计慢路径的早到/迟到包
  int early_count = 0;
  int late_count = 0;
  
  for (const auto& packet : frame.packets) {
    if (packet.path_id != fast_path_id) {
      if (packet.arrival_time < fast_path_last_time) {
        early_count++;
      } else {
        late_count++;
      }
    }
  }
  
  return early_count - late_count;
}
```

#### 8.4 RTCP SDES QoE 反馈
**需要实现**：
- ❌ 构造 RTCP SDES 包（PT=202）
- ❌ 添加自定义 Item "qoe_feedback"
- ❌ 包含：PathID、α、FCD

**实现位置**：`modules/rtp_rtcp/source/rtcp_sender.cc`

```cpp
void RtcpSender::SendQoeFeedback(uint8_t path_id, int alpha, TimeDelta fcd) {
  rtcp::Sdes sdes;
  sdes.AddCName("qoe_feedback");
  
  // 编码 QoE 数据
  std::vector<uint8_t> data;
  data.push_back(path_id);                    // 1 字节
  data.push_back((alpha >> 8) & 0xFF);        // α 高字节
  data.push_back(alpha & 0xFF);               // α 低字节
  data.push_back((fcd.ms() >> 8) & 0xFF);     // FCD 高字节
  data.push_back(fcd.ms() & 0xFF);            // FCD 低字节
  
  sdes.AddItem(rtcp::Sdes::Item::kPriv, data);
  
  SendRtcp(sdes);
}
```

#### 8.5 P_i 动态调整
**公式**：
```
P_i = {
  P_i,                        α == 0 (无反馈)
  min(P_max, P_i + α),       α > 0  (正反馈，增加)
  max(0, P_i + α),           α < 0  (负反馈，减少)
}

IF P_i == 0:
  禁用路径
```

**需要实现**：
```cpp
void AdjustPathAllocation(uint8_t path_id, int alpha) {
  PathInfo* path = GetPath(path_id);
  
  if (alpha == 0) {
    return;  // 无变化
  } else if (alpha > 0) {
    path->target_packets = std::min(path->max_packets, 
                                     path->target_packets + alpha);
  } else {
    path->target_packets = std::max(0, path->target_packets + alpha);
  }
  
  if (path->target_packets == 0) {
    DisablePath(path_id);
  }
}
```

**工作量估计**：~400 行代码

---

### 🟢 P2 级别：路径特异性 FEC（0%）

**Converge 文档要求**：

#### 9.1 FEC 计算公式
```
FEC_i = l_i × P_i × β

l_i: 路径 i 的丢包率（0.0-1.0）
P_i: 路径 i 的目标数据包数量
β: 动态调整系数（默认 1.0）
```

#### 9.2 β 动态调整
```
β = 1 + (NACK_i / (P_i - FEC_i))

β ≤ 1.5  （上限保护）
```

**需要实现**：
```cpp
void UpdateFecBeta(uint8_t path_id, size_t nack_count) {
  PathInfo* path = GetPath(path_id);
  path->nack_count += nack_count;
  
  size_t media_count = path->target_packets - path->fec_count;
  if (media_count > 0) {
    double new_beta = 1.0 + (path->nack_count / static_cast<double>(media_count));
    path->fec_beta = std::min(new_beta, 1.5);
  }
  
  // 重新计算 FEC 数量
  path->fec_count = static_cast<size_t>(
      path->loss_rate * path->target_packets * path->fec_beta);
}
```

**工作量估计**：~300 行代码

---

### 🟢 P2 级别：路径探测与恢复（0%）

**Converge 文档要求**：

#### 10.1 路径禁用机制
```
触发条件：P_i == 0

行为：
  - 路径状态：ACTIVE → DISABLED
  - 调度器：不再分配数据包
  - GCC 算法：继续运行（保持 S_i 更新）✅ 已支持
  - 探测器：定期发送探测包
```

#### 10.2 路径探测机制
```
探测频率：1-2 秒/次
探测包来源：从快路径复制一个数据包
```

**需要实现**：
```cpp
void ProbeDisabledPaths() {
  for (auto& [path_id, path] : disabled_paths_) {
    Timestamp now = clock_->CurrentTime();
    
    if (now - path.last_probe_time > TimeDelta::Seconds(2)) {
      // 复制快路径的一个包作为探测包
      RtpPacket probe_packet = CopyFromFastPath();
      probe_packet.path_id = path_id;
      
      SendProbePacket(probe_packet, path_id);
      path.last_probe_time = now;
    }
  }
}
```

#### 10.3 路径恢复机制
**恢复条件**：
```
(rtt_fast - rtt_i) / 2 ≤ FCD
```

**需要实现**：
```cpp
void OnProbeResponse(uint8_t path_id, TimeDelta rtt) {
  PathInfo* path = GetPath(path_id);
  path->rtt_ms = rtt.ms();
  
  TimeDelta rtt_fast = GetFastPath()->rtt_ms;
  TimeDelta avg_fcd = GetAverageFCD();
  
  TimeDelta rtt_diff = (rtt_fast - rtt) / 2;
  
  if (rtt_diff <= avg_fcd) {
    EnablePath(path_id);  // 恢复路径
  }
}
```

**工作量估计**：~250 行代码

---

## 📋 复现顺序与详细计划

### 阶段一：修复核心问题（1-2天）

#### Task 1.1：连接编码器速率 ⚠️ 最关键
**优先级**：P0  
**工作量**：~100 行代码  
**预期效果**：编码器使用 4000 kbps（而非 2800 kbps）

**实现步骤**：

1. **修改 `call/rtp_transport_controller_send.cc`**：
```cpp
// 第 738-739 行附近
void RtpTransportControllerSend::OnTransportPacketsFeedback(...) {
  // ... 现有代码 ...
  
  // ✅ 新增：使用多路径总速率
  if (multipath_gcc_coordinator_) {
    DataRate total_rate = multipath_gcc_coordinator_->GetTotalRate();
    
    if (total_rate > DataRate::Zero()) {
      NetworkControlUpdate update;
      update.target_rate = TargetTransferRate();
      update.target_rate->target_rate = total_rate;
      update.target_rate->at_time = feedback.feedback_time;
      update.target_rate->network_estimate.at_time = feedback.feedback_time;
      update.target_rate->network_estimate.bandwidth = total_rate;
      
      PostUpdates(update);
      return;  // 使用多路径速率，不再使用单路径 GCC
    }
  }
  
  // 回退到单路径 GCC
  if (controller_)
    PostUpdates(controller_->OnTransportPacketsFeedback(feedback));
}
```

2. **验证效果**：
- 查看日志：`[Converge-Bitrate] Total=4000kbps`
- 检查编码器：视频质量应有明显提升
- 监控带宽：应能充分利用双链路带宽

**成功标准**：
- ✅ 编码器目标速率 = MultipathGccCoordinator 的总速率
- ✅ 视频码率从 ~2800 kbps 提升到 ~4000 kbps
- ✅ 视频质量明显改善

---

### 阶段二：实现视频感知调度（1-2周）

#### Task 2.1：创建调度器框架
**文件**：`call/multipath_scheduler.h/cc`（新增）

**类定义**：
```cpp
class MultipathScheduler {
 public:
  MultipathScheduler(MultipathManager* manager);
  
  // 调度一帧的所有 RTP 包
  void ScheduleFrame(std::vector<RtpPacketToSend*>& packets);
  
 private:
  // 包分类
  uint8_t ClassifyPacket(const RtpPacketToSend& packet);
  
  // 快路径选择
  uint8_t SelectFastPath(size_t packet_count);
  
  // 调度策略
  void ScheduleHighPriorityPackets(std::vector<RtpPacketToSend*>& packets);
  void ScheduleFecPackets(std::vector<RtpPacketToSend*>& packets);
  void ScheduleMediaPackets(std::vector<RtpPacketToSend*>& packets);
  
  MultipathManager* multipath_manager_;
};
```

#### Task 2.2：实现包分类
**工作量**：~100 行

```cpp
uint8_t MultipathScheduler::ClassifyPacket(const RtpPacketToSend& packet) {
  // 重传包
  if (packet.IsRetransmission()) {
    return 1;
  }
  
  // FEC 包
  if (packet.packet_type() == RtpPacketMediaType::kForwardErrorCorrection) {
    return 5;
  }
  
  // 解析 NAL type
  const uint8_t* payload = packet.payload().data();
  if (packet.payload_size() > 0) {
    uint8_t nal_type = payload[0] & 0x1F;
    
    if (nal_type == 5) return 2;  // I 帧
    if (nal_type == 7) return 3;  // SPS
    if (nal_type == 8) return 4;  // PPS
  }
  
  return 6;  // 普通媒体包
}
```

#### Task 2.3：实现快路径选择
**工作量**：~50 行

#### Task 2.4：实现三种调度策略
**工作量**：~250 行

#### Task 2.5：集成到发送流程
**位置**：`call/call.cc` 或 `modules/rtp_rtcp/source/rtp_sender_video.cc`

**工作量**：~100 行

**成功标准**：
- ✅ I帧、SPS、PPS 优先发送到快路径
- ✅ 媒体包按比例分配到各路径
- ✅ FEC 包发送到原路径

---

### 阶段三：实现 QoE 监控与反馈（1-2周）

#### Task 3.1：接收端 FCD/IFD/α 计算
**位置**：`modules/video_coding/frame_buffer2.cc`

**工作量**：~200 行

#### Task 3.2：RTCP SDES 扩展
**位置**：`modules/rtp_rtcp/source/rtcp_sender.cc`

**工作量**：~100 行

#### Task 3.3：发送端 P_i 调整
**位置**：`call/multipath_manager.cc`

**工作量**：~100 行

**成功标准**：
- ✅ 接收端正确计算 FCD、IFD、α
- ✅ 通过 RTCP SDES 发送 QoE 反馈
- ✅ 发送端根据 α 动态调整 P_i

---

### 阶段四：优化功能（可选）

#### Task 4.1：路径特异性 FEC
**工作量**：~300 行

#### Task 4.2：路径探测与恢复
**工作量**：~250 行

---

## 📊 总工作量估计

| 阶段 | 模块 | 工作量 | 优先级 | 预期时间 |
|------|------|--------|--------|---------|
| **阶段一** | 编码器速率连接 | 100 行 | P0 | 1-2 天 |
| **阶段二** | 视频感知调度器 | 500 行 | P1 | 1-2 周 |
| **阶段三** | QoE 监控与反馈 | 400 行 | P1 | 1-2 周 |
| **阶段四** | FEC + 路径恢复 | 550 行 | P2 | 1-2 周 |
| **总计** | - | **1550 行** | - | **3-6 周** |

---

## 🎯 里程碑

### 里程碑 1：基础双链路传输（已完成）✅
- ✅ 多路径基础架构
- ✅ 独立 GCC 实例
- ✅ PathID 路由
- ✅ 异步网络兼容

### 里程碑 2：编码器速率优化（阶段一）
- ⏳ 编码器使用双链路总带宽
- ⏳ 视频质量提升 30%

### 里程碑 3：智能调度（阶段二）
- ⏳ 视频感知调度器
- ⏳ 关键帧优先传输

### 里程碑 4：自适应优化（阶段三）
- ⏳ QoE 监控与反馈
- ⏳ 动态路径调整

### 里程碑 5：完整 Converge（阶段四）
- ⏳ 路径特异性 FEC
- ⏳ 路径探测与恢复

---

## 📈 性能预期

### 当前状态（阶段一前）
```
双链路带宽：4000 kbps
编码器使用：2800 kbps
带宽利用率：70%
视频质量：中等
```

### 阶段一后
```
双链路带宽：4000 kbps
编码器使用：4000 kbps ✅
带宽利用率：100% ✅
视频质量：良好 ✅
```

### 阶段二后
```
+ 关键帧优先传输
+ 减少关键帧丢失
+ 视频启动更快
```

### 阶段三后
```
+ 动态路径调整
+ 自适应网络变化
+ 更稳定的帧率
```

---

## 🔧 开发建议

### 1. 代码组织
- 每个模块独立文件
- 清晰的接口定义
- 充分的日志输出

### 2. 测试策略
- 单元测试：每个算法独立测试
- 集成测试：双网实机测试
- 压力测试：网络波动场景

### 3. 调试工具
- 实时码率监控（已实现）
- 路径状态可视化（待实现）
- 包调度统计（待实现）

---

## 📚 参考资料

1. **Converge 论文**：Converge: QoE-driven Multipath Video Conferencing over WebRTC
2. **WebRTC 官方文档**：https://webrtc.org/
3. **GCC 算法**：https://datatracker.ietf.org/doc/html/draft-ietf-rmcat-gcc

---

**文档版本**：v1.0  
**创建日期**：2025-10-31  
**最后更新**：2025-10-31  
**维护人员**：WebRTC 多路径传输团队

