# WebRTC M125 FEC基础设施调研报告

## 一、现有FEC架构

### 1. **FEC类型支持**
WebRTC M125同时支持两种FEC:
- **ULPFEC** (Uneven Level Protection FEC): 更通用，基于RFC 5109
- **FlexFEC**: 更灵活，基于RFC 8627

### 2. **核心组件**

#### **FecController** (`api/fec_controller.h`)
- 职责: 计算FEC参数（保护率、帧数等）
- 输入: 带宽估计、帧率、丢包率、RTT
- 输出: encoder target rate
- 关键方法:
```cpp
uint32_t UpdateFecRates(
    uint32_t estimated_bitrate_bps,
    int actual_framerate,
    uint8_t fraction_lost,        // 丢包率 0-255
    std::vector<bool> loss_mask_vector,
    int64_t round_trip_time_ms
);
```

#### **FecProtectionParams** (`modules/include/module_fec_types.h`)
```cpp
struct FecProtectionParams {
  int fec_rate = 0;              // FEC保护率 (0-255)
  int max_fec_frames = 0;        // 最大保护帧数
  FecMaskType fec_mask_type;     // kFecMaskRandom/kFecMaskBursty
};
```

#### **UlpfecGenerator** (`modules/rtp_rtcp/source/ulpfec_generator.h`)
- 职责: 根据FecProtectionParams生成FEC包
- 方法: `AddPacketAndGenerateFec()` - 添加媒体包并生成FEC
- 输出: `GetFecPackets()` - 获取生成的FEC包

### 3. **丢包率和NACK统计来源**

#### **丢包率** (`api/call/bitrate_allocation.h`)
```cpp
struct BitrateAllocationUpdate {
  DataRate target_bitrate;
  double packet_loss_ratio;     // ✓ 丢包率 (0.0-1.0)
  TimeDelta round_trip_time;
};
```
- 来源: GCC (Google Congestion Control) 通过RTCP RR计算
- 更新频率: 每次带宽估计更新时

#### **NACK统计**
- 在 `RtpVideoStreamReceiver2` 中统计
- 需要按路径ID分别统计（待实现）

### 4. **FEC在发送流程中的位置**

```
Video Encoder
    ↓
RtpVideoSender::OnBitrateUpdated()
    ↓ (获取packet_loss_ratio)
FecController::UpdateFecRates()
    ↓ (计算fec_rate)
UlpfecGenerator::SetProtectionParameters()
    ↓
RTPSenderVideo::SendVideo()
    ↓
UlpfecGenerator::AddPacketAndGenerateFec()
    ↓ (生成FEC包)
RtpSenderEgress::SendPacket()
```

---

## 二、Converge路径特异性FEC需求分析

### 论文公式

1. **FEC数据包数量**:
   ```
   FEC_i = l_i × P_i × β
   ```
   - `l_i`: 路径i的丢包率
   - `P_i`: 路径i的目标数据包数
   - `β`: 动态调整系数（默认=1）

2. **β的NACK驱动调整**:
   ```
   β = [1 + (NACK_i / (P_i - FEC_i))]
   ```

### 当前问题

❌ **现有FEC是全局的,不区分路径**
- FecController只有一个,为所有路径计算统一的FEC参数
- 无法实现"路径特异性"的FEC保护

✅ **已有的基础设施**
- 丢包率: `BitrateAllocationUpdate.packet_loss_ratio` ✓
- P_i: `MultipathGccCoordinator::GetPathPacketAllocation()` ✓
- NACK统计: 需要按路径统计 (待实现)

---

## 三、实现方案

### **方案A: 多FecController实例（推荐）**

#### 架构
```
MultipathGccCoordinator
    ├── Path0
    │   ├── GCC instance
    │   └── FecController instance  ← 新增
    └── Path1
        ├── GCC instance
        └── FecController instance  ← 新增
```

#### 优点
- 每条路径独立计算FEC参数
- 可以利用路径特异的丢包率 `l_i`
- 易于实现β的动态调整

#### 实现步骤
1. 在 `MultipathGccCoordinator` 中为每条路径创建 `FecController`
2. 从GCC反馈中提取路径特异的丢包率 `l_i`
3. 统计每条路径的NACK数 `NACK_i`
4. 计算β并更新FEC参数
5. 在发包时根据路径ID选择对应的FEC参数

### **方案B: 扩展现有FecController**

在现有单一FecController基础上添加路径感知逻辑:
```cpp
class PathAwareFecController : public FecController {
  std::map<uint8_t, FecProtectionParams> path_fec_params_;
  // 为每条路径计算独立的FEC参数
};
```

#### 缺点
- 需要大量修改现有FecController接口
- 与WebRTC原有架构耦合度高

---

## 四、数据收集需求

### 1. **路径丢包率 l_i**
- **来源**: GCC feedback中的 `fraction_lost`
- **位置**: `MultipathGccCoordinator::OnTransportPacketsFeedback()`
- **状态**: ✓ 已有，需要存储

### 2. **路径NACK数 NACK_i**
- **来源**: RTCP NACK请求
- **位置**: `RtpVideoStreamReceiver2::OnReceivedNack()`
- **状态**: ❌ 需要实现按路径统计

### 3. **路径目标包数 P_i**
- **来源**: `MultipathGccCoordinator::GetPathPacketAllocation()`
- **状态**: ✓ 已有

---

## 五、实现优先级

### Phase 1: 基础数据收集 ⭐⭐⭐
1. 在 `MultipathGccCoordinator` 中存储每条路径的丢包率 `l_i`
2. 实现按路径统计NACK数 `NACK_i`

### Phase 2: β动态调整 ⭐⭐
1. 根据公式计算β: `β = [1 + (NACK_i / (P_i - FEC_i))]`
2. 为每条路径维护β值

### Phase 3: 路径特异性FEC生成 ⭐⭐⭐
1. 为每条路径创建独立的FecController
2. 根据 `l_i × P_i × β` 计算每条路径的FEC包数
3. 在发包调度时应用路径特异的FEC

### Phase 4: 测试与优化 ⭐
1. 验证FEC在不同丢包率下的效果
2. 优化β的调整策略
3. 性能测试

---

## 六、关键代码位置

| 功能 | 文件 | 关键方法/结构 |
|------|------|--------------|
| FEC控制器 | `api/fec_controller.h` | `FecController::UpdateFecRates()` |
| FEC参数 | `modules/include/module_fec_types.h` | `FecProtectionParams` |
| FEC生成 | `modules/rtp_rtcp/source/ulpfec_generator.h` | `UlpfecGenerator` |
| 丢包率来源 | `api/call/bitrate_allocation.h` | `BitrateAllocationUpdate::packet_loss_ratio` |
| 多路径协调器 | `call/multipath_gcc_coordinator.h` | `MultipathGccCoordinator` |
| 包分配 | `call/multipath_gcc_coordinator.cc` | `GetPathPacketAllocation()` |
| NACK处理 | `video/rtp_video_stream_receiver2.cc` | `OnReceivedNack()` |

---

## 七、建议

### 🎯 **推荐实现路径**

**采用方案A（多FecController实例）**，原因：
1. ✅ 架构清晰，每条路径完全独立
2. ✅ 易于调试和测试
3. ✅ 符合Converge论文的设计理念
4. ✅ 代码侵入性小

### 🔧 **实现顺序**

1. **先实现数据收集**（1-2天）
   - 存储路径丢包率 `l_i`
   - 统计路径NACK数 `NACK_i`

2. **实现β计算**（1天）
   - 简单的公式实现
   - 默认β=1，观察效果

3. **集成FecController**（2-3天）
   - 为每条路径创建FecController
   - 计算 `FEC_i = l_i × P_i × β`
   - 在发包时应用

4. **测试与优化**（1-2周）
   - 不同网络条件下的测试
   - β调整策略优化

---

## 八、风险与挑战

### 风险
1. ⚠️ FEC增加带宽开销，可能影响视频质量
2. ⚠️ β的调整策略需要careful tuning
3. ⚠️ 不同路径的FEC可能导致解码复杂度增加

### 缓解措施
1. ✓ 实现可配置的FEC开关
2. ✓ β的调整设置上下限（如β ∈ [0.5, 2.0]）
3. ✓ 在接收端验证FEC解码效果

---

**调研完成日期**: 2025-11-04  
**调研人**: AI Assistant  
**状态**: ✅ 已完成，可开始实现

