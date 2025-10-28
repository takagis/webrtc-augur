# 模块一 RTCP 部分待完成任务

## 📋 总体状态

### ✅ 已完成部分
- **RTP 扩展**：已完成发送端写入和接收端解析
  - PathID、MpSequenceNumber、MpTransportSequenceNumber 正常工作
  - 实机测试日志已验证功能正常

### ⏳ 待完成部分
- **RTCP 扩展**：数据结构已定义，但未集成到发送/接收流程

---

## 🎯 待完成任务清单

### 任务 1：接收端生成多路径 RTCP RR（预计 2-3 小时）

#### 文件位置
`modules/rtp_rtcp/source/rtcp_sender.cc`

#### 需要做的工作

**1.1 修改 `CreateReportBlocks()` 函数**

为每条路径生成独立的 `MultiPathReportBlock`，替代标准 `ReportBlock`。

```cpp
// 需要实现：
// 1. 收集每条路径的统计信息（path_id -> stats）
// 2. 为每条路径创建 MultiPathReportBlock
// 3. 设置 PathID 和 Extended Highest Mp-Seq Num

std::vector<rtcp::ReportBlock> RTCPSender::CreateReportBlocks(
    const FeedbackState& feedback_state) {
  std::vector<rtcp::ReportBlock> result;
  
  // 改为生成 MultiPathReportBlock
  for (auto& [path_id, path_stats] : multipath_stats_) {
    MultiPathReportBlock mp_block;
    mp_block.SetMediaSsrc(remote_ssrc_);
    mp_block.SetPathId(path_id);
    mp_block.SetFractionLost(path_stats.fraction_lost);
    mp_block.SetCumulativeLost(path_stats.cumulative_lost);
    mp_block.SetExtHighestMpSeqNum(path_stats.highest_mp_seq);  // 关键：使用MpSeq
    mp_block.SetJitter(path_stats.jitter);
    mp_block.SetLastSr(feedback_state.last_sr);
    mp_block.SetDelayLastSr(delay_since_last_sr);
    result.push_back(mp_block);
  }
  
  return result;
}
```

**1.2 维护路径统计信息**

需要添加成员变量存储每条路径的统计：
- `highest_mp_seq` - 多路径序列号（非 RTP 序列号）
- `fraction_lost` - 丢包率
- `cumulative_lost` - 累计丢包数
- `jitter` - 抖动

**关键难点**：
- 需要从接收端收到的包中提取 `MpSeq`（已在 `rtp_video_stream_receiver2.cc` 中记录）
- 需要累积每条路径的统计信息

**预计文件**：
- 修改：`modules/rtp_rtcp/source/rtcp_sender.cc`
- 可能需要修改：`modules/rtp_rtcp/source/rtcp_packet/receiver_report.cc`

---

### 任务 2：发送端解析多路径 RTCP RR（预计 1-2 小时）

#### 文件位置
`modules/rtp_rtcp/source/rtcp_receiver.cc`

#### 需要做的工作

**2.1 修改 `HandleReportBlock()` 函数**

识别并解析 `MultiPathReportBlock`，提取 `PathID` 字段。

```cpp
// 当前代码：
void RTCPReceiver::HandleReportBlock(const ReportBlock& report_block, ...) {
  // 标准处理逻辑
}

// 需要改为：
void RTCPReceiver::HandleReportBlock(const rtcp::ReportBlock& raw_block, ...) {
  // 检查是否为 MultiPathReportBlock
  if (IsMultiPathReportBlock(raw_block)) {
    // 解析为 MultiPathReportBlock
    MultiPathReportBlock mp_block(raw_block);
    uint8_t path_id = mp_block.path_id();
    uint32_t highest_mp_seq = mp_block.extended_highest_mp_seq_num();
    
    // 传递给对应路径的 GCC 实例
    GetGccInstance(path_id)->OnFeedback(...);
    
    // 更新 MultipathManager
    multipath_manager_->UpdatePathStats(path_id, ...);
  }
  // 其他逻辑保持不变
}
```

**2.2 识别 MultiPathReportBlock**

可能需要：
- 在 RTCP 包中添加标识字段
- 或通过长度判断（25字节 vs 24字节）

**预计文件**：
- 修改：`modules/rtp_rtcp/source/rtcp_receiver.cc`
- 可能修改：`modules/rtp_rtcp/source/rtcp_packet/receiver_report.cc`

---

### 任务 3：接收端生成 QoE SDES 反馈（预计 3-4 小时）

#### 文件位置
- 新增：`modules/video_coding/qoe_calculator.cc`
- 修改：`modules/rtp_rtcp/source/rtcp_sender.cc`

#### 需要做的工作

**3.1 创建 QoE Calculator 模块**

实现 QoE 指标计算：
- **FCD (Frame Construction Delay)** - 帧构建延迟
- **IFD (InterFrame Delay)** - 帧间延迟
- **α (Alpha)** - 早到/迟到包数量

```cpp
// qoe_calculator.h/cc
class QoeCalculator {
 public:
  struct QoeMetrics {
    uint16_t fcd_ms;        // 帧构建延迟
    uint16_t ifd_ms;        // 帧间延迟
    std::map<uint8_t, int16_t> path_alpha;  // 每条路径的 α 值
  };
  
  void OnFrameStart(uint32_t frame_id);
  void OnFrameComplete(uint32_t frame_id);
  void OnPacketReceived(uint32_t frame_id, uint8_t path_id, int64_t arrival_time);
  QoeMetrics CalculateMetrics(uint32_t frame_id);
};
```

**3.2 计算 α 值**

参考文档中的算法：
```cpp
// 对每条慢路径计算 α
for (auto& path_id : slow_paths) {
  int early_count = 0, late_count = 0;
  int64_t fast_path_last_time = GetFastPathLastPacketTime(frame_id);
  
  for (auto& packet : GetPathPackets(frame_id, path_id)) {
    if (packet.arrival_time < fast_path_last_time)
      early_count++;
    else
      late_count++;
  }
  
  path_alpha[path_id] = early_count - late_count;
}
```

**3.3 在 RTCP Sender 中生成 QoE SDES**

```cpp
// rtcp_sender.cc
void RTCPSender::MaybeSendQoEFeedback() {
  QoeMetrics metrics = qoe_calculator_->CalculateMetrics();
  
  if (metrics.ifd_ms > ifd_expected_ms) {
    // 生成 RTCP SDES
    QoeFeedback qoe_feedback;
    qoe_feedback.SetSenderSsrc(local_ssrc_);
    
    for (auto& [path_id, alpha] : metrics.path_alpha) {
      qoe_feedback.AddPathQoE(path_id, alpha, metrics.fcd_ms);
    }
    
    // 添加到复合 RTCP 包
    AppendPacket(qoe_feedback);
  }
}
```

**预计文件**：
- 新建：`modules/video_coding/qoe_calculator.h`
- 新建：`modules/video_coding/qoe_calculator.cc`
- 修改：`modules/rtp_rtcp/source/rtcp_sender.cc`

---

### 任务 4：发送端解析 QoE SDES（预计 1 小时）

#### 文件位置
`modules/rtp_rtcp/source/rtcp_receiver.cc`

#### 需要做的工作

**4.1 识别 SDES 类型**

在 `RTCPReceiver::HandleSdes()` 中：
- 识别 Item Type = 10 (`kQoeFeedbackType`)
- 解析 PathID、α、FCD

**4.2 调用 MultipathManager 调整路径**

```cpp
void RTCPReceiver::HandleQoeFeedback(const QoeFeedback& feedback) {
  for (auto& path_qoe : feedback.path_qoe_list()) {
    uint8_t path_id = path_qoe.path_id;
    int16_t alpha = path_qoe.alpha;
    uint16_t fcd = path_qoe.fcd_ms;
    
    // 调整路径分配
    multipath_manager_->AdjustPathAllocation(path_id, alpha);
    
    // 记录日志
    RTC_LOG(LS_INFO) << "[Converge-QoE] PathID=" << path_id 
                      << ", α=" << alpha << ", FCD=" << fcd;
  }
}
```

**预计文件**：
- 修改：`modules/rtp_rtcp/source/rtcp_receiver.cc`

---

## 📊 总体工作量估计

| 任务 | 预计时间 | 文件数 | 复杂度 |
|------|---------|--------|--------|
| 任务1：接收端生成 MultiPath RR | 2-3 小时 | 1-2 | 中等 |
| 任务2：发送端解析 MultiPath RR | 1-2 小时 | 1-2 | 简单 |
| 任务3：接收端生成 QoE SDES | 3-4 小时 | 3 | 复杂 |
| 任务4：发送端解析 QoE SDES | 1 小时 | 1 | 简单 |
| **总计** | **7-10 小时** | **6-8** | - |

---

## 🔗 依赖关系

### 任务依赖图
```
任务3 (QoE生成) → 任务4 (QoE解析)
     ↓
任务1 (RR生成) → 任务2 (RR解析)
```

**建议实现顺序**：
1. 先实现任务1和任务2（RTCP RR）- 优先级高，为拥塞控制提供基础
2. 再实现任务3和任务4（QoE 反馈）- 依赖路径管理器和调度器

---

## ⚠️ 关键注意事项

### 1. 数据格式兼容性
- `MultiPathReportBlock` 比标准 `ReportBlock` 多1字节（PathID）
- 需要在 RTCP 包头部适当调整 Length 字段

### 2. 路径统计收集
- 接收端需要维护每条路径的统计信息
- 当前 `rtp_video_stream_receiver2.cc` 已记录 `PathID` 和 `MpSeq`，需要扩展到完整统计

### 3. QoE 计算精度
- 使用单调时钟 `rtc::TimeMicros()` 确保时间戳准确
- 需要明确记录帧的各个关键时间点

### 4. 触发条件
- QoE 反馈只在 `IFD > IFD_expected` 时触发
- 避免频繁发送 QoE 反馈造成开销

---

## 🎯 下一步行动

**当前状态**：模块一 RTP 部分已完成 ✅

**建议**：
1. **先实现模块二**（MultipathManager + GCC Coordinator）- 建立多路径基础架构
2. **再回来完成模块一的 RTCP 集成** - 在完整框架上验证 RTCP 反馈

**原因**：
- 模块二的实现将为 RTCP 反馈提供必要的接口（如 `AdjustPathAllocation()`）
- 可以同时验证 RTP 扩展和多路径调度是否正常工作

---

**创建时间**：2025-01-28  
**当前进度**：RTCP 集成 0% （数据结构已定义，代码未集成）

