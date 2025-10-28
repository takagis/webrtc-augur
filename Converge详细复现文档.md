# Converge 多路径视频传输系统详细复现文档

## 目录
- [系统概述](#系统概述)
- [整体架构与数据流](#整体架构与数据流)
- [模块一：RTP/RTCP 协议扩展](#模块一rtprtcp-协议扩展)
- [模块二：多路径管理器](#模块二多路径管理器)
- [模块三：拥塞控制协调器](#模块三拥塞控制协调器)
- [模块四：视频感知调度器](#模块四视频感知调度器)
- [模块五：QoE 监控与反馈](#模块五qoe-监控与反馈)
- [模块六：FEC 保护机制](#模块六fec-保护机制)
- [模块七：路径探测与恢复](#模块七路径探测与恢复)
- [完整工作流程](#完整工作流程)
- [关键参数汇总](#关键参数汇总)
- [实现要点与注意事项](#实现要点与注意事项)

---

## 系统概述

### 核心目标
Converge 是一个基于 WebRTC 的多路径视频传输系统，通过**视频感知调度**在多条网络路径上智能分配数据包，优化接收端的视频体验质量（QoE）。

### 核心思想
1. **视频感知**：识别数据包的类型（I帧、SPS/PPS、FEC、普通帧）、重要性和依赖关系
2. **动态调度**：根据路径特性（RTT、速率、丢包率）将数据包分配到最优路径
3. **QoE 驱动**：基于接收端的实际体验（帧延迟、帧率）反馈调整调度策略
4. **路径自适应**：动态启用/禁用/恢复路径，适应网络变化

### 技术基础
- **平台**：WebRTC M125
- **语言**：C++（Native 层实现）
- **测试环境**：Android 实机多网卡（如 WiFi + 4G/5G）
- **修改范围**：主要在 WebRTC Native 层，不涉及 Java 上层

---

## 整体架构与数据流

### 系统架构图

```
┌─────────────────────────────────────────────────────────────────┐
│                        发送端 (Sender)                            │
├─────────────────────────────────────────────────────────────────┤
│                                                                   │
│  摄像头 → 编码器 → RTP打包 → [视频感知调度器] → 多路径发送      │
│            ↑                        ↓                             │
│            │                   [路径1: WiFi]                      │
│      [速率控制]               [路径2: 4G]                         │
│            ↑                   [路径N: ...]                       │
│            │                        ↓                             │
│    [拥塞控制协调器] ← [RTCP接收器] ← [QoE反馈处理]              │
│       (GCC算法)                                                   │
│                                                                   │
└─────────────────────────────────────────────────────────────────┘
                                 ↓
                       多条网络路径并行传输
                                 ↓
┌─────────────────────────────────────────────────────────────────┐
│                       接收端 (Receiver)                           │
├─────────────────────────────────────────────────────────────────┤
│                                                                   │
│  [路径1] → [RTP接收] → [包重排序] → [帧缓冲区] → 解码 → 渲染    │
│  [路径2] →      ↓            ↓            ↓                       │
│  [路径N] →  [包分类]    [帧组装]   [QoE监控]                     │
│                 ↓                         ↓                       │
│          [RTCP标准反馈]          [RTCP QoE反馈]                  │
│          (丢包/RTT/抖动)         (FCD/IFD/α)                      │
│                 └─────────────────┴──────→ 发送端                │
│                                                                   │
└─────────────────────────────────────────────────────────────────┘
```

### 核心数据流

#### 发送端主流程
```
视频帧 
  → [编码器] 根据总速率(ΣS_i)编码
  → [RTP打包] 分割为N个RTP包，添加多路径扩展头
  → [包分类] 识别包类型并标记优先级
  → [快路径选择] 计算cpt_i，选择最快路径
  → [调度器] 
      ├─ 高优先级包 → 快路径（直到P_max）
      ├─ 溢出包 → 其他路径（按优先级）
      ├─ FEC包 → 原路径
      └─ 媒体包 → 按S_i比例分配
  → [多路径发送] 每个包带PathID发往对应路径
```

#### 接收端主流程
```
多路径接收 
  → [RTP接收] 解析PathID/MpSequence
  → [包重排序] 按MpSequence排序
  → [帧组装] 
      ├─ 记录第一个包到达时间
      ├─ 记录快路径最后包到达时间
      └─ 记录帧完成时间
  → [QoE监控]
      ├─ 计算FCD = 帧完成时间 - 第一个包到达时间
      ├─ 计算IFD = 本帧渲染时间 - 上帧渲染时间
      ├─ 计算α = 早到包数 - 迟到包数（相对快路径）
      └─ IF IFD > IFD_expected → 生成QoE反馈
  → [RTCP反馈]
      ├─ 标准RTCP RR（每路径：丢包/RTT/抖动）
      └─ RTCP SDES（QoE：PathID/α/FCD）
  → 发回发送端
```

#### 控制循环

**拥塞控制循环（持续运行）**：
```
RTCP RR反馈(路径i) 
  → GCC算法更新 
  → S_i(发送速率) 
  → 计算ΣS_i 
  → min(ΣS_i, 应用最大速率) 
  → 编码器目标速率
  → 编码下一帧
```

**QoE反馈循环（按需触发）**：
```
IFD > IFD_expected 
  → 生成QoE反馈(PathID, α, FCD)
  → 发送端接收 
  → 调整P_i:
      α > 0 → P_i增加（路径表现好）
      α < 0 → P_i减少（路径表现差）
      P_i = 0 → 禁用路径
  → 影响下一帧调度
```

### WebRTC M125 修改位置

| 组件 | 文件位置 | 修改内容 |
|------|---------|---------|
| RTP发送 | `modules/rtp_rtcp/source/rtp_sender.cc` | 添加多路径扩展头写入 |
| RTP接收 | `modules/rtp_rtcp/source/rtp_rtcp_impl.cc` | 解析多路径扩展头 |
| RTCP发送 | `modules/rtp_rtcp/source/rtcp_sender.cc` | 生成多路径RTCP + QoE SDES |
| RTCP接收 | `modules/rtp_rtcp/source/rtcp_receiver.cc` | 解析多路径RTCP + QoE SDES |
| 调度器 | **新增** `call/multipath_scheduler.cc` | 实现视频感知调度逻辑 |
| Transport | `call/call.cc` | 暴露多路径统计接口 |
| 拥塞控制 | `modules/congestion_controller/goog_cc/` | 为每条路径创建GCC实例 |

---

## 模块一：RTP/RTCP 协议扩展

### 模块目标
扩展 RTP/RTCP 协议以支持多路径标识和 QoE 反馈。

### 1.1 RTP 头部扩展

#### 扩展字段设计

在标准 RTP 头部（12字节）之后添加扩展：

```
标准RTP头（12字节）
  + 设置 X 位 = 1（启用扩展）

扩展头（遵循 RFC 5285）
  + Profile-specific extension (0xBEDE)
  + Length（扩展长度/4）

多路径扩展字段（共9字节）
  + PathID (1字节)              - 路径标识符（0-255）
  + MpSequence Number (4字节)   - 多路径流级序列号（全局递增）
  + MpTransport Sequence Number (4字节) - 多路径传输序列号
```

#### 实现步骤

**步骤 1.1.1**：定义多路径扩展数据结构
- 位置：`modules/rtp_rtcp/source/rtp_packet.h`
- 操作：添加 `MultiPathExtension` 结构体，包含 PathID、MpSeq、MpTransportSeq

**步骤 1.1.2**：注册扩展 ID
- 位置：`api/rtp_parameters.h`
- 操作：在 `RtpExtension` 中注册新的扩展 URI（如 "urn:ietf:params:rtp-hdrext:multipath"）

**步骤 1.1.3**：实现扩展写入逻辑（发送端）
- 位置：`modules/rtp_rtcp/source/rtp_sender.cc`
- 操作：
  1. 在创建 RtpPacket 时设置 X=1
  2. 调用 `SetExtension()` 写入 PathID、MpSeq、MpTransportSeq
  3. PathID 由调度器决定，MpSeq 全局递增

**步骤 1.1.4**：实现扩展解析逻辑（接收端）
- 位置：`modules/rtp_rtcp/source/rtp_rtcp_impl.cc`
- 操作：
  1. 检查 X 位是否为 1
  2. 调用 `GetExtension()` 提取 PathID、MpSeq、MpTransportSeq
  3. 将 PathID 传递给重排序模块
  4. 使用 MpSeq 进行全局排序

### 1.2 RTCP 头部扩展

#### 扩展设计

**标准 RTCP RR 扩展**（每条路径独立报告）：

```
标准RTCP RR头
  + Report Count (RC) = 路径数量

每条路径的Report Block
  + SSRC (4字节)
  + PathID (1字节) ← 新增
  + Fraction Lost (1字节)
  + Cumulative Packets Lost (3字节)
  + Extended Highest Mp-Sequence Number (4字节) ← 修改（原为Sequence Number）
  + Jitter (4字节)
  + LSR (4字节)
  + DLSR (4字节)
  
Length字段 = 原值 + 8（适配新增字段）
```

**QoE 反馈 RTCP SDES 扩展**：

```
RTCP SDES (PT=202)
  + SSRC
  + Custom Item "qoe_feedback"
      + PathID (1字节)
      + α (2字节有符号整数)  - 早到/迟到包数量
      + FCD (2字节)           - 帧构建延迟（毫秒）
```

#### 实现步骤

**步骤 1.2.1**：扩展 RTCP RR 生成（接收端）
- 位置：`modules/rtp_rtcp/source/rtcp_sender.cc`
- 操作：
  1. 为每条活跃路径生成独立的 Report Block
  2. 在 Report Block 中添加 PathID 字段
  3. 使用 Extended Highest Mp-Sequence Number（而非单路径序列号）
  4. 调整 Length 字段（+8）

**步骤 1.2.2**：实现 QoE SDES 生成（接收端）
- 位置：`modules/rtp_rtcp/source/rtcp_sender.cc`（新增函数）
- 操作：
  1. 当 IFD > IFD_expected 时触发
  2. 创建 RTCP SDES 包（PT=202）
  3. 添加自定义 Item "qoe_feedback"，包含 PathID、α、FCD
  4. 随标准 RTCP RR 一起发送

**步骤 1.2.3**：解析多路径 RTCP RR（发送端）
- 位置：`modules/rtp_rtcp/source/rtcp_receiver.cc`
- 操作：
  1. 解析 RTCP RR 的每个 Report Block
  2. 提取 PathID 字段
  3. 将统计信息（丢包、抖动、RTT）按 PathID 分类
  4. 传递给对应路径的 GCC 实例

**步骤 1.2.4**：解析 QoE SDES（发送端）
- 位置：`modules/rtp_rtcp/source/rtcp_receiver.cc`（新增函数）
- 操作：
  1. 识别 RTCP SDES 类型（PT=202）
  2. 查找 "qoe_feedback" Item
  3. 提取 PathID、α、FCD
  4. 调用路径管理器的 `AdjustPathAllocation(PathID, α)`

---

## 模块二：多路径管理器

### 模块目标
维护所有路径的状态、统计信息和调度参数，提供统一的路径查询和管理接口。

### 2.1 路径状态模型

#### 路径状态转换

```
[PATH_ACTIVE]  ────────────────────> [PATH_DISABLED]
    ↑          当 P_i = 0 时禁用           │
    │                                      │
    │          恢复条件满足时               │
    │          (RTT差值 ≤ FCD)             ↓
    └───────── [PATH_PROBING] <───────────┘
              (定期发送探测包)
```

#### 路径信息结构

每条路径维护以下信息：

**基础属性**：
- `path_id`：路径标识符（uint8_t，0-255）
- `state`：路径状态（ACTIVE/DISABLED/PROBING）
- `network_interface`：绑定的网络接口（如 WiFi、4G）

**网络特性**（由 RTCP 反馈更新）：
- `rtt_ms`：往返时延（毫秒）
- `rate_bps`：实际可用速率（字节/秒，GCC 计算得出）
- `loss_rate`：丢包率（0.0-1.0）
- `jitter_ms`：抖动（毫秒）

**调度参数**（由调度器使用）：
- `send_rate_Si`：GCC 计算的发送速率（字节/秒）
- `target_packets_Pi`：目标数据包分配数量
- `max_packets_Pmax`：最大允许数据包数量
- `remaining_capacity`：当前帧剩余容量

**FEC 参数**：
- `fec_count`：FEC 数据包数量
- `fec_beta`：FEC 调整系数（默认 1.0）
- `nack_count`：NACK 请求累计数量

**统计信息**：
- `sent_packets`：已发送数据包总数
- `received_packets`：已确认接收数据包数
- `last_update_time_ms`：上次更新时间

### 2.2 核心功能

#### 功能列表

1. **路径注册与移除**
   - `AddPath(path_id, network_interface)`：注册新路径
   - `RemovePath(path_id)`：移除路径

2. **路径状态查询**
   - `GetPath(path_id)`：获取路径信息
   - `GetActivePaths()`：获取所有活跃路径列表
   - `GetDisabledPaths()`：获取所有禁用路径列表

3. **路径统计更新**
   - `UpdatePathStats(path_id, rtcp_report)`：根据 RTCP 反馈更新路径统计
   - `UpdatePathRTT(path_id, rtt_ms)`：更新 RTT
   - `UpdatePathRate(path_id, rate_bps)`：更新速率

4. **调度参数管理**
   - `CalculatePmax(path_id)`：计算路径的 P_max
   - `AdjustPathAllocation(path_id, alpha)`：根据 QoE 反馈调整 P_i
   - `ResetFrameCapacity()`：每帧开始时重置所有路径的剩余容量

5. **路径控制**
   - `DisablePath(path_id)`：禁用路径
   - `EnablePath(path_id)`：恢复路径

### 2.3 实现步骤

**步骤 2.1**：创建多路径管理器类
- 文件：**新增** `call/multipath_manager.h` 和 `call/multipath_manager.cc`
- 内容：定义 `PathInfo` 结构体和 `MultipathManager` 类

**步骤 2.2**：集成到 Call 对象
- 位置：`call/call.cc`
- 操作：
  1. 在 `Call` 类中添加成员 `multipath_manager_`
  2. 在 `CreateVideoSendStream()` 时初始化管理器
  3. 将管理器指针传递给调度器和拥塞控制协调器

**步骤 2.3**：实现路径注册接口
- 位置：`call/call.cc`（新增 API）
- 操作：
  1. 添加 `RegisterNetworkPath(path_id, interface)` 接口
  2. Android 层通过 JNI 调用该接口注册多个网卡
  3. 每个路径绑定到一个 `PacketTransportInterface`

**步骤 2.4**：实现统计更新逻辑
- 位置：`call/multipath_manager.cc`
- 操作：
  1. 实现 `UpdatePathStats()`，从 RTCP Report Block 提取统计信息
  2. 更新路径的 RTT、丢包率、抖动
  3. 触发 GCC 算法更新 send_rate_Si

**步骤 2.5**：实现 P_max 计算
- 位置：`call/multipath_manager.cc`
- 操作：
  - 公式：`P_max = ⌊(S_i × T) / L⌋`
    - `S_i`：路径发送速率（字节/秒）
    - `T`：时间窗口（建议 100ms，与 RTCP 反馈周期一致）
    - `L`：RTP 包平均长度（建议 1200 字节）
  - 每次 S_i 更新时重新计算

---

## 模块三：拥塞控制协调器

### 模块目标
为每条路径运行独立的 GCC 算法，计算各路径的发送速率 S_i，并协调编码器的总速率。

### 3.1 多路径 GCC 架构

#### 架构设计

```
每条路径独立运行 GCC：

路径1 RTCP反馈 → GCC实例1 → S_1
路径2 RTCP反馈 → GCC实例2 → S_2
路径N RTCP反馈 → GCC实例N → S_N
                    ↓
              [拥塞控制协调器]
                    ↓
          计算 ΣS_i = S_1 + S_2 + ... + S_N
                    ↓
          min(ΣS_i, 应用最大速率)
                    ↓
              编码器目标速率
```

#### 关键点
- **独立性**：每条路径的 GCC 实例完全独立，基于各自的 RTCP 反馈运行
- **持续性**：即使路径被禁用，GCC 仍继续运行，保持 S_i 更新（便于快速恢复）
- **协调性**：总速率由协调器统一管理，避免超过应用层限制

### 3.2 实现步骤

**步骤 3.1**：确认 WebRTC M125 的 GCC 位置
- 位置：`modules/congestion_controller/goog_cc/goog_cc_network_control.cc`
- 确认：`GoogCcNetworkController` 是 GCC 的主要实现类

**步骤 3.2**：创建多路径 GCC 协调器
- 文件：**新增** `call/multipath_gcc_coordinator.h/cc`
- 内容：
  - 为每条路径创建独立的 `GoogCcNetworkController` 实例
  - 维护 `std::map<path_id, GoogCcNetworkController*>` 映射

**步骤 3.3**：路径 RTCP 反馈分发
- 位置：`call/multipath_gcc_coordinator.cc`
- 操作：
  1. 接收 RTCP Receiver 解析的多路径反馈
  2. 根据 PathID 分发到对应的 GCC 实例
  3. 调用 `OnTransportPacketsFeedback()` 更新 GCC 状态

**步骤 3.4**：计算总速率并更新编码器
- 位置：`call/multipath_gcc_coordinator.cc`
- 操作：
  ```
  流程：
  1. 遍历所有活跃路径，调用 GCC 的 GetTargetRate()
  2. 累加：total_rate = ΣS_i
  3. 应用限制：target_rate = min(total_rate, max_app_rate)
  4. 调用 video_encoder_->SetRates(target_rate)
  ```

**步骤 3.5**：集成到 Call 流程
- 位置：`call/call.cc`
- 操作：
  1. 在 `OnReceivedRtcp()` 中调用协调器的 `ProcessRtcpFeedback()`
  2. 周期性（每 100ms）调用协调器的 `UpdateEncoderRate()`
  3. 将更新后的 S_i 同步到 MultipathManager

**步骤 3.6**：处理路径禁用场景
- 位置：`call/multipath_gcc_coordinator.cc`
- 操作：
  - 路径禁用时：继续运行 GCC，但不将其 S_i 计入总速率
  - 路径恢复时：立即从 GCC 获取 S_i，快速恢复发送

---

## 模块四：视频感知调度器

### 模块目标
根据视频包的类型、优先级和路径特性，智能地将数据包分配到最优路径。

### 4.1 数据包优先级体系

#### 优先级定义

| 优先级 | 类型 | 说明 | 调度策略 |
|--------|------|------|----------|
| 1（最高）| 重传包 | 响应 NACK 请求的包 | 优先快路径 |
| 2 | I帧/关键帧 | Keyframe RTP 包 | 优先快路径 |
| 3 | SPS 包 | H.264/H.265 SPS | 优先快路径 |
| 4 | PPS 包 | H.264/H.265 PPS | 优先快路径 |
| 5 | FEC 包 | 前向纠错包 | 原路径发送 |
| 6（最低）| 普通媒体包 | P帧等 | 按比例分配 |

#### 数据包类型识别方法

**识别时机**：发送端在 RTP 打包阶段（`modules/rtp_rtcp/source/rtp_sender_video.cc`）

**识别方法**：
1. **重传包**：通过 `RtpPacketToSend::IsRetransmission()` 标志位
2. **I帧/关键帧**：
   - 检查 RTP 头的 Marker bit
   - 或解析 payload 的 NAL unit type = 5 (H.264 IDR)
3. **SPS/PPS 包**：
   - 解析 RTP payload 的第一个字节（NAL unit header）
   - NAL type = 7 → SPS
   - NAL type = 8 → PPS
4. **FEC 包**：通过 `RtpPacketToSend::packet_type()` 检查是否为 FEC 类型
5. **普通媒体包**：默认类型

### 4.2 快路径选择算法

#### 算法原理

选择能最快完成所有数据包传输的路径作为"快路径"。

**完成时间公式**：
```
cpt_i = (N × k) / rate_i + rtt_i / 2
```

- `N`：当前帧的 RTP 数据包总数
- `k`：RTP 包最大大小（建议 1200 字节）
- `rate_i`：路径 i 的实际吞吐量（字节/秒）
- `rtt_i`：路径 i 的往返时延（毫秒）

**选择逻辑**：
```
fast_path_id = argmin(cpt_i)  // 选择 cpt 最小的路径
```

#### 实现步骤

**步骤 4.2.1**：实现快路径选择函数
- 位置：`call/multipath_scheduler.cc`
- 操作：
  ```
  流程：
  1. 获取当前帧的包数量 N
  2. 遍历所有活跃路径
  3. 对每条路径计算 cpt_i = (N × 1200) / rate_i + rtt_i / 2
  4. 选择 cpt_i 最小的路径
  5. 返回 fast_path_id
  ```

**步骤 4.2.2**：更新时机
- 操作：每个新视频帧编码完成后，调度器开始调度前，重新计算快路径

### 4.3 数据包调度策略

#### 调度流程

```
输入：一帧的 N 个 RTP 数据包

[步骤1] 数据包分类
  → 遍历所有包，调用 ClassifyPacket()
  → 标记每个包的优先级（1-6）
  → 将包加入优先级队列

[步骤2] 选择快路径
  → 调用 SelectFastPath(N)
  → 得到 fast_path_id

[步骤3] 调度优先级 1-4 的包（高优先级）
  → 按优先级顺序从队列取包
  → 分配到快路径，直到达到 P_max
  → 若快路径已满：
      - 遍历其他活跃路径，按优先级分配
      - 若所有路径都满，继续分配到快路径（超出 P_max）

[步骤4] 调度优先级 5 的包（FEC）
  → 取出所有 FEC 包
  → 每个 FEC 包分配到"其保护的媒体包所属路径"
  → 若该路径已满，仍在原路径发送

[步骤5] 调度优先级 6 的包（普通媒体包）
  → 计算每条路径的分配比例：
      ratio_i = S_i / ΣS_i
      allocation_i = P_i × ratio_i
  → 按比例将媒体包分配到各路径
  → 根据 QoE 反馈调整 P_i：
      P_i = min(P_max, P_i + α)  （α > 0 时增加）
      P_i = max(0, P_i + α)       （α < 0 时减少）

[步骤6] 发送所有已调度的包
  → 遍历所有包
  → 根据包的 assigned_path_id 发送到对应 transport
  → 在 RTP 扩展头写入 PathID
```

#### 实现步骤

**步骤 4.3.1**：创建调度器类
- 文件：**新增** `call/multipath_scheduler.h/cc`
- 内容：定义 `MultipathScheduler` 类，实现上述调度流程

**步骤 4.3.2**：实现包分类逻辑
- 位置：`call/multipath_scheduler.cc`
- 操作：
  ```
  ClassifyPacket(RtpPacketToSend* packet):
    1. IF packet->IsRetransmission() → 优先级 1
    2. ELSE IF packet->IsFec() → 优先级 5
    3. ELSE 解析 payload NAL type：
        NAL type = 5 → 优先级 2（I帧）
        NAL type = 7 → 优先级 3（SPS）
        NAL type = 8 → 优先级 4（PPS）
        其他 → 优先级 6（普通媒体包）
  ```

**步骤 4.3.3**：实现高优先级包调度
- 位置：`call/multipath_scheduler.cc`
- 操作：
  ```
  ScheduleHighPriorityPackets():
    1. 获取快路径和其 P_max
    2. 计数器 assigned_count = 0
    3. 遍历优先级 1-4 的所有包：
        IF assigned_count < P_max:
          分配到快路径
          assigned_count++
        ELSE:
          查找其他路径（按剩余容量排序）
          分配到容量最大的路径
    4. 更新快路径剩余容量
  ```

**步骤 4.3.4**：实现 FEC 包调度
- 位置：`call/multipath_scheduler.cc`
- 操作：
  ```
  ScheduleFecPackets():
    1. 遍历所有 FEC 包
    2. 获取该 FEC 包关联的路径 ID（由 FEC 生成器标记）
    3. 分配到原路径（忽略容量限制）
  ```

**步骤 4.3.5**：实现媒体包按比例分配
- 位置：`call/multipath_scheduler.cc`
- 操作：
  ```
  ScheduleMediaPackets():
    1. 计算总速率 total_rate = ΣS_i（仅活跃路径）
    2. 对每条路径计算分配数量：
        allocation_i = media_packet_count × (S_i / total_rate)
    3. 按顺序分配媒体包到各路径
    4. 若有剩余包，分配到快路径
  ```

**步骤 4.3.6**：集成到发送流程
- 位置：`call/call.cc` 或 `modules/rtp_rtcp/source/rtp_sender_video.cc`
- 操作：
  1. 在帧编码完成、RTP 打包后，调用调度器的 `ScheduleFrame(packets)`
  2. 调度器返回每个包的 `assigned_path_id`
  3. 根据 `assigned_path_id` 将包发送到对应的 transport

---

## 模块五：QoE 监控与反馈

### 模块目标
在接收端监控视频体验质量（QoE），计算关键指标（FCD、IFD、α），并通过 RTCP SDES 反馈给发送端，驱动调度策略调整。

### 5.1 QoE 关键指标

#### 指标定义

**1. 帧构建延迟（FCD - Frame Construction Delay）**

**定义**：
```
FCD = t_end - t_start

t_start：接收端收到该帧第一个 RTP 包的本地时间戳
t_end：  接收端收集完该帧所有必需 RTP 包（含 SPS/PPS、媒体包，不含冗余 FEC）
         并完成帧组装的本地时间戳
```

**物理意义**：反映了多路径传输导致的数据包到达时间差异，FCD 越大说明慢路径拖慢了帧组装。

**2. 帧间延迟（IFD - InterFrame Delay）**

**定义**：
```
IFD = t_render_current - t_render_previous

t_render_current：  当前帧进入解码/渲染的时间
t_render_previous： 上一帧进入解码/渲染的时间
```

**期望值**：
```
IFD_expected = 1 / current_framerate

例如：30fps → IFD_expected = 33.33ms
      25fps → IFD_expected = 40ms
```

**触发条件**：
```
IF IFD > IFD_expected:
  说明当前帧延迟了，需要生成 QoE 反馈
```

**3. 早到/迟到包数量（α）**

**定义**：
```
α = 早到包数量 - 迟到包数量

判定标准（相对于快路径基准时间）：
  快路径基准时间 = 快路径上该帧最后一个包的到达时间

  早到包：慢路径包的到达时间 < 快路径基准时间
  迟到包：慢路径包的到达时间 > 快路径基准时间 
         或 到达时间 > 当前帧的 FCD
```

**符号含义**：
- `α > 0`：该慢路径的早到包多，说明路径性能好，应增加分配
- `α < 0`：该慢路径的迟到包多，说明路径性能差，应减少分配
- `α = 0`：无反馈或平衡状态

**示例**：
```
假设快路径（WiFi）最后一个包到达时间：100ms
慢路径（4G）的包到达时间：
  - 包1：80ms  → 早到（80 < 100）
  - 包2：90ms  → 早到（90 < 100）
  - 包3：120ms → 迟到（120 > 100）
  
α = 2 - 1 = 1 （正反馈，4G 路径表现不错）
```

### 5.2 接收端监控流程

#### 实现步骤

**步骤 5.1**：在帧缓冲区添加 QoE 监控
- 位置：`modules/video_coding/frame_buffer2.cc` 或类似
- 操作：
  ```
  流程：
  1. 当帧的第一个包到达时：
     记录 t_start = GetCurrentTimeMs()
  
  2. 当帧的所有必需包到达时：
     记录 t_end = GetCurrentTimeMs()
     计算 FCD = t_end - t_start
  
  3. 当帧进入解码器时：
     记录 t_render_current = GetCurrentTimeMs()
     IF 存在上一帧：
       计算 IFD = t_render_current - t_render_previous
       IF IFD > IFD_expected:
         触发 QoE 反馈生成
     更新 t_render_previous = t_render_current
  ```

**步骤 5.2**：计算 α 值
- 位置：新增函数 `CalculateAlpha(frame_stats, fast_path_id)`
- 操作：
  ```
  流程：
  1. 获取快路径上该帧最后一个包的到达时间 t_fast_last
  2. 遍历该帧的所有非快路径包：
     FOR each packet in frame.packets:
       IF packet.path_id != fast_path_id:
         IF packet.arrival_time < t_fast_last:
           early_count++
         ELSE IF packet.arrival_time > t_fast_last:
           late_count++
  3. α = early_count - late_count
  4. 记录每条路径的 α 值（可能有多条慢路径）
  ```

**步骤 5.3**：生成 RTCP SDES QoE 反馈
- 位置：`modules/rtp_rtcp/source/rtcp_sender.cc`（新增函数）
- 操作：
  ```
  流程：
  1. 触发条件：IFD > IFD_expected
  2. 构造 RTCP SDES 包（PT=202）：
     - SSRC
     - Custom Item "qoe_feedback"
       FOR each path (除快路径外):
         + PathID (1字节)
         + α (2字节有符号整数)
         + FCD (2字节，毫秒)
  3. 将 SDES 包加入 RTCP 复合包
  4. 随标准 RTCP RR 一起发送
  ```

**步骤 5.4**：记录当前帧率
- 位置：`modules/video_coding/` 相关模块
- 操作：
  ```
  1. 统计最近 N 帧的平均帧间隔
  2. 计算 current_framerate = 1000ms / avg_IFD
  3. 周期性通过 RTCP SDES 标准字段发送给发送端
  ```

### 5.3 发送端反馈处理

#### 实现步骤

**步骤 5.3.1**：解析 QoE SDES
- 位置：`modules/rtp_rtcp/source/rtcp_receiver.cc`（新增解析逻辑）
- 操作：
  ```
  流程：
  1. 识别 RTCP SDES (PT=202)
  2. 遍历 SDES Items，查找 "qoe_feedback"
  3. 解析每条路径的 QoE 数据：
     - PathID
     - α
     - FCD
  4. 调用 MultipathManager 的 AdjustPathAllocation(PathID, α)
  ```

**步骤 5.3.2**：调整路径分配 P_i
- 位置：`call/multipath_manager.cc`
- 操作：
  ```
  AdjustPathAllocation(path_id, alpha):
    1. 获取路径信息 path = GetPath(path_id)
    2. 获取旧值 old_Pi = path->target_packets_Pi
    3. 根据 α 调整：
       IF α == 0:
         new_Pi = old_Pi  （无变化）
       ELSE IF α > 0:
         new_Pi = min(path->max_packets_Pmax, old_Pi + α)
       ELSE (α < 0):
         new_Pi = max(0, old_Pi + α)
    4. 更新 path->target_packets_Pi = new_Pi
    5. IF new_Pi == 0:
         调用 DisablePath(path_id)
    6. 记录日志：路径调整信息
  ```

---

## 模块六：FEC 保护机制

### 模块目标
为每条路径生成差异化的前向纠错（FEC）数据包，根据路径的丢包情况动态调整 FEC 强度。

### 6.1 FEC 计算公式

#### 基础公式

**FEC 包数量**：
```
FEC_i = l_i × P_i × β
```

- `l_i`：路径 i 的丢包率（0.0-1.0，例如 5% 丢包 → l_i = 0.05）
- `P_i`：路径 i 的目标媒体数据包数量
- `β`：动态调整系数（默认 1.0）

**β 动态调整公式**：
```
β = 1 + (NACK_i / (P_i - FEC_i))
```

- `NACK_i`：路径 i 收到的 NACK 请求数量（在统计周期内）
- 物理意义：NACK 越多说明 FEC 不足，增大 β 以提高 FEC 强度

**β 上限**：
```
β ≤ 1.5  （避免 FEC 开销超过媒体包的 50%，导致吞吐量下降）
```

### 6.2 FEC 算法选择

**算法类型**：基于 XOR 的 FEC 算法（与 WebRTC 默认 FEC 一致）

**扩展**：Converge 采用"路径特定的 XOR-FEC"
- 针对单条路径的媒体包单独生成 FEC 矩阵
- 而非全局统一生成
- FEC 包只能恢复同一路径上丢失的媒体包

**WebRTC 中的 FEC 实现**：
- 位置：`modules/rtp_rtcp/source/forward_error_correction.h/cc`
- 主要类：`ForwardErrorCorrection`（FlexFEC 或 ULPFEC）

### 6.3 实现步骤

**步骤 6.1**：创建 FEC 管理器
- 文件：**新增** `call/multipath_fec_manager.h/cc`
- 内容：为每条路径维护独立的 FEC 生成器和参数

**步骤 6.2**：计算每条路径的 FEC 数量
- 位置：`call/multipath_fec_manager.cc`
- 操作：
  ```
  CalculateFecCount(path_id):
    1. 获取路径信息 path = GetPath(path_id)
    2. 获取参数：
       - l_i = path->loss_rate
       - P_i = path->target_packets_Pi
       - β = path->fec_beta
    3. 计算：
       fec_count = l_i × P_i × β
       fec_count = min(fec_count, P_i / 2)  （上限保护）
    4. 更新 path->fec_count = fec_count
    5. 返回 fec_count
  ```

**步骤 6.3**：更新 β 系数
- 位置：`call/multipath_fec_manager.cc`
- 触发时机：每次收到 NACK 请求时
- 操作：
  ```
  UpdateFecBeta(path_id, nack_count):
    1. 获取路径信息 path = GetPath(path_id)
    2. 累计 NACK：path->nack_count += nack_count
    3. 计算媒体包数量：media_count = path->target_packets_Pi - path->fec_count
    4. IF media_count > 0:
         新 β = 1.0 + (path->nack_count / media_count)
         新 β = min(新 β, 1.5)  （应用上限）
         path->fec_beta = 新 β
    5. 重新计算 FEC 数量：CalculateFecCount(path_id)
  ```

**步骤 6.4**：生成 FEC 包（每帧）
- 位置：`call/multipath_fec_manager.cc`
- 触发时机：调度器分配完媒体包到各路径后
- 操作：
  ```
  GenerateFecForPaths(scheduled_packets):
    FOR each path in active_paths:
      1. 提取分配到该路径的媒体包：
         media_packets = FilterByPathID(scheduled_packets, path_id)
      
      2. 获取 FEC 数量：
         fec_count = path->fec_count
      
      3. 调用 WebRTC FEC 生成器：
         fec_generator = GetFecGenerator(path_id)
         fec_packets = fec_generator.GenerateFec(media_packets, fec_count)
      
      4. 标记 FEC 包的关联路径：
         FOR each fec_pkt in fec_packets:
           fec_pkt->SetAssociatedPathId(path_id)
      
      5. 将 FEC 包添加到调度队列（优先级 5）
  ```

**步骤 6.5**：处理 NACK 请求
- 位置：`modules/rtp_rtcp/source/rtcp_receiver.cc`（扩展现有 NACK 处理）
- 操作：
  ```
  OnNackReceived(path_id, nack_list):
    1. 记录 NACK 数量：nack_count = nack_list.size()
    2. 通知 FEC 管理器：
       fec_manager->UpdateFecBeta(path_id, nack_count)
    3. 处理重传：
       FOR each seq_num in nack_list:
         重传包 → 标记优先级 1 → 分配到快路径
  ```

**步骤 6.6**：周期性重置 NACK 计数
- 位置：`call/multipath_fec_manager.cc`
- 操作：
  ```
  每隔一定时间（建议 5 秒）：
    FOR each path:
      path->nack_count = 0  （重置计数器）
      path->fec_beta = 1.0  （恢复默认值）
  ```

---

## 模块七：路径探测与恢复

### 模块目标
动态管理路径的启用/禁用/恢复，适应网络变化，确保系统的鲁棒性。

### 7.1 路径禁用机制

#### 禁用条件
```
IF P_i == 0:
  DisablePath(path_id)
```

**触发场景**：
- QoE 反馈中 α 持续为负，P_i 逐步减少到 0
- 路径持续出现严重迟到包，拖慢帧组装

#### 禁用后行为
- 路径状态：`PATH_ACTIVE` → `PATH_DISABLED`
- 调度器：不再向该路径分配数据包
- GCC 算法：**继续运行**，保持 S_i 更新（关键！）
- 探测器：定期发送探测包，监测恢复条件

### 7.2 路径探测机制

#### 探测策略

**探测频率**：1-2 秒/次（避免高频探测占用带宽，同时确保及时感知恢复）

**探测包来源**：从快路径复制一个数据包作为探测包

**探测包发送**：
```
流程：
1. 获取禁用路径列表
2. FOR each disabled_path:
     IF 距上次探测时间 > 探测间隔:
       从快路径复制一个包（复用已发送的包）
       标记为探测包（可选：添加特殊标识）
       在 disabled_path 上发送
       记录发送时间
       路径状态：DISABLED → PROBING
```

**RTT 测量**：
- 探测包携带发送时间戳
- 接收端收到后通过 RTCP 反馈
- 发送端计算 RTT = 当前时间 - 发送时间戳

### 7.3 路径恢复机制

#### 恢复条件

**公式**：
```
(rtt_fast - rtt_i) / 2 ≤ FCD

说明：
  rtt_fast：快路径的 RTT
  rtt_i：   被禁用路径的 RTT（通过探测包测得）
  FCD：     当前平均帧构建延迟（或最近一帧的 FCD）
```

**物理意义**：
- 若禁用路径的 RTT 与快路径相差不大（差值的一半 ≤ FCD）
- 说明该路径不会显著拖慢帧组装，可以恢复使用

#### 恢复后初始化

**P_i 初始值**（保守策略）：
```
IF 路径因严重迟到被禁用:
  初始 P_i = 30% × P_max
ELSE IF 路径因临时波动被禁用:
  初始 P_i = 50% × P_max
```

**后续调整**：通过 QoE 反馈逐步调整 P_i，最终达到 P_max

### 7.4 实现步骤

**步骤 7.1**：实现路径禁用
- 位置：`call/multipath_manager.cc`
- 操作：
  ```
  DisablePath(path_id):
    1. 获取路径信息 path = GetPath(path_id)
    2. IF path->state == ACTIVE:
         path->state = DISABLED
         path->target_packets_Pi = 0
         记录禁用原因（严重迟到 / 临时波动）
         记录禁用时间
         日志输出
    3. 注意：不停止该路径的 GCC 算法
  ```

**步骤 7.2**：创建路径探测器
- 文件：**新增** `call/path_prober.h/cc`
- 内容：
  ```
  class PathProber:
    成员：
      - multipath_manager_
      - last_probe_time_[path_id]
      - probe_interval_ms_（建议 1000-2000ms）
    
    方法：
      - ProbeDisabledPaths()  （周期性调用）
      - OnProbeResponse(path_id, rtt_ms)
  ```

**步骤 7.3**：实现探测逻辑
- 位置：`call/path_prober.cc`
- 操作：
  ```
  ProbeDisabledPaths():
    1. 获取所有禁用路径：disabled_paths = GetDisabledPaths()
    2. 当前时间：now_ms = GetCurrentTimeMs()
    3. FOR each path in disabled_paths:
         IF (now_ms - last_probe_time_[path_id]) > probe_interval_ms_:
           创建探测包：
             从快路径复制最近发送的一个 RTP 包
             或创建空探测包（仅包含时间戳）
           在 path_id 上发送探测包
           更新：last_probe_time_[path_id] = now_ms
           更新：path->state = PROBING
  ```

**步骤 7.4**：处理探测响应
- 位置：`call/path_prober.cc`
- 操作：
  ```
  OnProbeResponse(path_id, rtt_ms):
    1. 获取路径信息 path = GetPath(path_id)
    2. IF path->state != PROBING:
         返回（忽略）
    3. 更新路径 RTT：path->rtt_ms = rtt_ms
    4. 获取快路径 RTT：rtt_fast = fast_path->rtt_ms
    5. 获取当前平均 FCD：avg_fcd = GetAverageFCD()
    6. 计算 RTT 差值：rtt_diff = (rtt_fast - rtt_ms) / 2
    7. IF rtt_diff <= avg_fcd:
         恢复路径：EnablePath(path_id)
       ELSE:
         继续探测（状态保持 PROBING）
  ```

**步骤 7.5**：实现路径恢复
- 位置：`call/multipath_manager.cc`
- 操作：
  ```
  EnablePath(path_id):
    1. 获取路径信息 path = GetPath(path_id)
    2. 基于 GCC 维护的 S_i 重新计算 P_max：
       CalculatePmax(path_id)
    3. 设置初始 P_i（保守策略）：
       IF 禁用原因 == "严重迟到":
         path->target_packets_Pi = 0.3 × path->max_packets_Pmax
       ELSE:
         path->target_packets_Pi = 0.5 × path->max_packets_Pmax
    4. 重置 FEC 参数：
       path->fec_beta = 1.0
       path->nack_count = 0
    5. 更新状态：path->state = ACTIVE
    6. 日志输出：路径恢复信息
  ```

**步骤 7.6**：集成到主循环
- 位置：`call/call.cc`
- 操作：
  ```
  在 Call 的周期性任务中（建议每 500ms）：
    path_prober_->ProbeDisabledPaths()
  ```

---

## 完整工作流程

### 发送端完整流程（单帧）

```
[1] 帧编码
    摄像头输入 → 编码器编码（目标速率 = min(ΣS_i, 最大速率)）
    → 生成编码帧

[2] RTP 打包
    编码帧 → 分割为 N 个 RTP 包
    → 每个包添加标准 RTP 头（12字节）
    → 预留扩展头空间（X=1）

[3] 包分类
    FOR each packet:
      识别类型（重传/I帧/SPS/PPS/FEC/媒体）
      标记优先级（1-6）
      加入优先级队列

[4] 快路径选择
    遍历所有活跃路径，计算 cpt_i = (N × 1200) / rate_i + rtt_i / 2
    选择 cpt_i 最小的路径作为快路径

[5] 数据包调度
    [5.1] 调度高优先级包（优先级 1-4）
          → 优先分配到快路径（直到 P_max）
          → 溢出部分按优先级分配到其他路径
    
    [5.2] 调度 FEC 包（优先级 5）
          → 分配到原路径（忽略容量限制）
    
    [5.3] 调度媒体包（优先级 6）
          → 计算每条路径分配比例：ratio_i = S_i / ΣS_i
          → 按比例分配到各路径
          → 根据 QoE 反馈调整 P_i

[6] 生成 FEC 包
    FOR each path:
      提取该路径的媒体包
      根据 FEC_i = l_i × P_i × β 计算 FEC 数量
      生成 FEC 包并标记关联路径

[7] 写入 RTP 扩展头
    FOR each packet:
      写入 PathID（调度器分配的路径 ID）
      写入 MpSequence Number（全局递增）
      写入 MpTransport Sequence Number

[8] 多路径发送
    FOR each packet:
      根据 PathID 发送到对应的 transport（WiFi/4G）
      记录发送时间和序列号

[9] 等待反馈
    持续接收 RTCP RR（标准反馈）和 RTCP SDES（QoE 反馈）
```

### 接收端完整流程（单帧）

```
[1] 多路径接收
    路径1（WiFi）接收包 → 
    路径2（4G）接收包 →  RTP 接收器
    路径N 接收包 →

[2] 解析 RTP 扩展
    FOR each received packet:
      解析扩展头，提取 PathID、MpSeq
      记录到达时间 arrival_time
      存储到帧缓冲区

[3] 包重排序
    根据 MpSequence Number 对包进行全局排序
    （而非每条路径独立排序）

[4] 帧组装与 QoE 监控
    [4.1] 第一个包到达
          记录 t_start = arrival_time
    
    [4.2] 快路径最后一个包到达
          记录 t_fast_last = arrival_time
    
    [4.3] 所有必需包到达
          记录 t_end = arrival_time
          计算 FCD = t_end - t_start
    
    [4.4] 计算 α（对每条慢路径）
          FOR each slow_path:
            遍历该路径的包：
              IF arrival_time < t_fast_last: early_count++
              ELSE: late_count++
            α[slow_path] = early_count - late_count
    
    [4.5] 帧完成，准备解码
          记录 t_render_current = GetCurrentTimeMs()
          IF 存在上一帧:
            计算 IFD = t_render_current - t_render_previous
            IF IFD > IFD_expected:
              触发 QoE 反馈生成

[5] 生成 RTCP 反馈
    [5.1] 标准 RTCP RR（每条路径）
          FOR each path:
            统计丢包数、抖动、最高序列号
            创建 Report Block（含 PathID）
            计算 RTT（基于 RTCP SR/RR 交互）
    
    [5.2] QoE RTCP SDES（按需）
          IF IFD > IFD_expected:
            FOR each slow_path:
              添加 QoE Item（PathID, α, FCD）

[6] 发送反馈
    将 RTCP RR 和 RTCP SDES 复合包发回发送端
```

### 控制循环（发送端）

```
[循环A] 拥塞控制循环（持续运行，约 100ms 周期）

  接收 RTCP RR（多路径）
    ↓
  FOR each path:
    提取 Report Block（PathID, 丢包, RTT, 抖动）
    调用对应的 GCC 实例：gcc_instances_[path_id]->OnFeedback()
    GCC 更新 S_i
    ↓
  计算总速率：total_rate = ΣS_i（仅活跃路径）
    ↓
  应用限制：target_rate = min(total_rate, max_app_rate)
    ↓
  设置编码器：video_encoder_->SetRates(target_rate)
    ↓
  更新 P_max：FOR each path: CalculatePmax(S_i)

[循环B] QoE 反馈循环（事件驱动，按需触发）

  接收 RTCP SDES（QoE 反馈）
    ↓
  FOR each QoE Item:
    提取 PathID, α, FCD
    ↓
  调整路径分配：
    IF α == 0:
      P_i 不变
    ELSE IF α > 0:
      P_i = min(P_max, P_i + α)  （增加）
    ELSE (α < 0):
      P_i = max(0, P_i + α)       （减少）
    ↓
  IF P_i == 0:
    禁用路径：DisablePath(path_id)
    ↓
  影响下一帧的调度决策

[循环C] 路径探测循环（周期运行，约 1-2 秒）

  获取所有禁用路径
    ↓
  FOR each disabled_path:
    IF 距上次探测 > 间隔:
      发送探测包
      等待 RTCP 反馈
      测量 RTT
      ↓
      IF (rtt_fast - rtt_i) / 2 <= FCD:
        恢复路径：EnablePath(path_id)
        设置初始 P_i = 30%-50% × P_max
```

---

## 关键参数汇总

### 路径相关参数

| 参数 | 符号 | 说明 | 计算/更新方式 | 典型值 |
|------|------|------|--------------|--------|
| 路径标识符 | path_id | 唯一标识每条路径 | 手动分配 | 0-255 |
| 往返时延 | rtt_i | 路径的 RTT | RTCP RR 反馈 | 20-200ms |
| 发送速率 | S_i | GCC 计算的速率 | GCC 算法 | 100kbps-10Mbps |
| 丢包率 | l_i | 路径丢包率 | RTCP RR 反馈 | 0.0-0.3 |
| 实际吞吐量 | rate_i | 有效传输速率 | S_i × (1 - l_i) | - |
| 最大包数 | P_max | 路径容量上限 | (S_i × T) / L | 5-100 |
| 目标包数 | P_i | 实际分配包数 | QoE 反馈调整 | 0-P_max |

### 调度相关参数

| 参数 | 符号 | 说明 | 计算方式 | 典型值 |
|------|------|------|---------|--------|
| 完成时间 | cpt_i | 路径传输完成时间 | (N×k)/rate_i + rtt_i/2 | 50-500ms |
| 时间窗口 | T | P_max 计算窗口 | 与 RTCP 周期一致 | 100ms |
| 包大小 | k 或 L | RTP 包最大大小 | MTU 限制 | 1200 字节 |
| 包数量 | N | 单帧 RTP 包总数 | 编码器输出 | 10-100 |

### QoE 相关参数

| 参数 | 符号 | 说明 | 计算方式 | 典型值 |
|------|------|------|---------|--------|
| 帧构建延迟 | FCD | 帧组装耗时 | t_end - t_start | 10-100ms |
| 帧间延迟 | IFD | 帧到帧的时间间隔 | t_current - t_previous | 33ms (30fps) |
| 期望帧间延迟 | IFD_expected | 基于帧率的理想值 | 1000 / framerate | 33-40ms |
| 早到/迟到包 | α | 慢路径包的时间偏差 | 早到数 - 迟到数 | -10 到 +10 |

### FEC 相关参数

| 参数 | 符号 | 说明 | 计算方式 | 典型值 |
|------|------|------|---------|--------|
| FEC 包数量 | FEC_i | 路径的 FEC 包数 | l_i × P_i × β | 1-20 |
| FEC 调整系数 | β | 动态调整强度 | 1 + NACK/(P_i-FEC_i) | 1.0-1.5 |
| NACK 计数 | NACK_i | 路径的重传请求数 | 累计统计 | 0-50 |

### 路径恢复参数

| 参数 | 说明 | 典型值 |
|------|------|--------|
| 探测间隔 | 禁用路径的探测频率 | 1-2 秒 |
| 恢复阈值 | (rtt_fast - rtt_i) / 2 | ≤ FCD |
| 初始 P_i（严重） | 恢复后保守初始值 | 30% × P_max |
| 初始 P_i（临时） | 恢复后正常初始值 | 50% × P_max |

### 应用层参数

| 参数 | 说明 | 配置位置 | 典型值 |
|------|------|----------|--------|
| 最大编码速率 | 应用层速率上限 | PeerConnection Config | 1-5 Mbps |
| 目标帧率 | 视频帧率 | 编码器配置 | 25-30 fps |
| 分辨率 | 视频分辨率 | 编码器配置 | 720p/1080p |

---

## 实现要点与注意事项

### 实现优先级（建议顺序）

**阶段一：基础协议扩展**（必须先完成）
1. RTP 扩展头实现（PathID、MpSeq、MpTransportSeq）
2. RTCP 扩展实现（多路径 RR、QoE SDES）
3. 验证：能正确写入和解析扩展字段

**阶段二：多路径管理与拥塞控制**
1. 多路径管理器（路径注册、状态管理）
2. 多路径 GCC 协调器（为每条路径运行 GCC）
3. 验证：能根据多路径反馈正确更新速率

**阶段三：核心调度逻辑**
1. 数据包分类（优先级识别）
2. 快路径选择算法
3. 调度器实现（高优先级、FEC、媒体包）
4. 验证：数据包能正确分配到多条路径

**阶段四：QoE 监控与反馈**
1. 接收端 QoE 监控（FCD、IFD、α）
2. RTCP SDES 生成和解析
3. 发送端路径调整（P_i 动态调整）
4. 验证：能根据 QoE 反馈调整路径分配

**阶段五：FEC 保护**
1. FEC 管理器（计算 FEC_i 和 β）
2. 路径特定 FEC 生成
3. NACK 处理与 β 调整
4. 验证：丢包场景下 FEC 能有效恢复

**阶段六：路径探测与恢复**
1. 路径禁用机制
2. 探测器实现（周期性探测）
3. 路径恢复逻辑
4. 验证：路径能动态禁用和恢复

### 关键实现难点

**难点 1：多路径 RTP 扩展的兼容性**
- 问题：标准 WebRTC 不支持多路径扩展，接收端可能无法解析
- 解决：
  1. 发送端和接收端必须都是 Converge 版本
  2. 在 SDP 协商时声明自定义扩展 URI
  3. 添加兼容性检查，非 Converge 接收端回退到单路径

**难点 2：包重排序的复杂性**
- 问题：多路径导致包严重乱序，影响解码
- 解决：
  1. 使用全局 MpSequence Number 而非各路径独立序列号
  2. 增大 Jitter Buffer 容量（建议 200-500ms）
  3. 实现超时机制：等待超时后强制解码（允许部分包丢失）

**难点 3：GCC 算法的多路径适配**
- 问题：GCC 原本假设单路径，多路径可能导致估计不准
- 解决：
  1. 每条路径完全独立的 GCC 实例，避免相互干扰
  2. 使用 MpTransport Sequence Number 辅助 GCC 计算
  3. 禁用路径时不影响其 GCC 运行

**难点 4：QoE 监控的精度**
- 问题：时间戳测量不准确，α 计算错误
- 解决：
  1. 统一使用单调时钟（`rtc::TimeMicros()`）
  2. 在帧缓冲区明确记录关键时间点
  3. 对 α 计算添加滤波（避免单帧波动影响决策）

**难点 5：路径探测的开销**
- 问题：频繁探测占用带宽，影响正常传输
- 解决：
  1. 控制探测频率（1-2 秒/次）
  2. 复用已发送的包作为探测包（减少额外开销）
  3. 仅在禁用路径上探测，活跃路径无需探测

### 调试建议

**日志记录**（关键信息）：
1. 每帧的包分配情况（各路径分配了多少包）
2. 快路径选择结果（cpt_i、fast_path_id）
3. QoE 指标（FCD、IFD、α）
4. 路径状态变化（启用/禁用/恢复）
5. GCC 速率更新（S_i、ΣS_i、编码器速率）

**性能指标**（需持续监控）：
1. **帧率稳定性**：目标帧率 vs 实际帧率
2. **端到端延迟**：发送到接收的总延迟
3. **带宽利用率**：ΣS_i vs 实际网络容量
4. **丢包率**：各路径的丢包率
5. **NACK 率**：重传请求占比

**测试场景**（逐步验证）：
1. **单路径模式**：禁用多路径，验证基础功能
2. **双路径静态**：WiFi + 4G，网络条件稳定
3. **双路径动态**：人为引入丢包、延迟变化
4. **路径切换**：禁用一条路径，验证恢复机制
5. **极端场景**：高丢包（20%+）、高 RTT（200ms+）

### Android 实机测试注意事项

**多网卡绑定**：
- Android 需通过 `ConnectivityManager` 同时保活 WiFi 和移动网络
- 使用 `Network.bindSocket()` 将不同 socket 绑定到不同网卡
- 需要 `CHANGE_NETWORK_STATE` 权限

**路径标识**：
- PathID 0：WiFi
- PathID 1：4G/5G
- 根据 `NetworkCapabilities` 动态识别网络类型

**电池与流量**：
- 多路径传输会显著增加电量和流量消耗
- 建议添加策略：WiFi 优先，移动网络作为辅助

### 与标准 WebRTC 的兼容性

**兼容策略**：
1. **协商阶段**：通过 SDP 声明 Converge 扩展支持
2. **降级机制**：若对方不支持，自动回退到单路径模式
3. **扩展标识**：使用自定义 URI（如 `urn:ietf:params:rtp-hdrext:converge-multipath`）

**代码隔离**：
- 将 Converge 相关代码封装在独立模块
- 通过编译选项（如 `ENABLE_CONVERGE`）控制是否启用
- 不影响标准 WebRTC 功能

---

## 总结

本文档提供了 Converge 多路径视频传输系统的完整复现方案，涵盖 7 个核心模块：

1. **RTP/RTCP 协议扩展**：支持多路径标识和 QoE 反馈
2. **多路径管理器**：维护路径状态和调度参数
3. **拥塞控制协调器**：为每条路径运行独立 GCC，协调总速率
4. **视频感知调度器**：根据视频特性和路径状态智能分配数据包
5. **QoE 监控与反馈**：接收端监控体验质量，反馈驱动调度优化
6. **FEC 保护机制**：为每条路径提供差异化前向纠错
7. **路径探测与恢复**：动态管理路径，适应网络变化

关键创新点：
- **视频感知**：区分关键帧/SPS/PPS 等重要包，优先传输
- **QoE 驱动**：基于实际体验（而非网络指标）动态调整
- **路径自适应**：自动禁用/恢复路径，鲁棒性强

实现建议：
- 按阶段逐步实现，先完成协议扩展和基础管理
- 重点调试包重排序和 QoE 监控的精度
- 在实机环境充分测试各种网络条件

如有具体实现问题，请随时提问！
