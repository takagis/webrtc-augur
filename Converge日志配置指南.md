# Converge 多路径传输 - 日志配置与调试指南

## 📋 已添加的日志点

### 1. RTP 扩展日志

#### 发送端（TX）
**位置**: `modules/rtp_rtcp/source/rtp_header_extensions.cc`

```
[Converge-TX] Writing MultiPath extension: PathID=X, MpSeq=Y, MpTransportSeq=Z
```

**示例输出**:
```
[INFO:rtp_header_extensions.cc(889)] [Converge-TX] Writing MultiPath extension: PathID=1, MpSeq=12345, MpTransportSeq=67890
```

**含义**:
- `PathID`: 该包被分配到的路径（0=WiFi, 1=4G等）
- `MpSeq`: 全局多路径序列号（用于重排序）
- `MpTransportSeq`: 传输序列号

#### 接收端（RX）
**位置**: `modules/rtp_rtcp/source/rtp_header_extensions.cc`

```
[Converge-RX] Parsed MultiPath extension: PathID=X, MpSeq=Y, MpTransportSeq=Z
```

**示例输出**:
```
[VERBOSE:rtp_header_extensions.cc(873)] [Converge-RX] Parsed MultiPath extension: PathID=1, MpSeq=12345, MpTransportSeq=67890
```

### 2. RTCP 多路径报告块日志

#### 发送端（生成报告块）
**位置**: `modules/rtp_rtcp/source/rtcp_packet/multipath_report_block.cc`

```
[Converge-TX] Creating MultiPathReportBlock: SSRC=X, PathID=Y, FractionLost=Z, CumulativeLost=W, HighestMpSeq=V
```

**示例输出**:
```
[INFO:multipath_report_block.cc(82)] [Converge-TX] Creating MultiPathReportBlock: SSRC=123456, PathID=1, FractionLost=5, CumulativeLost=10, HighestMpSeq=12500
```

**含义**:
- `FractionLost`: 丢包率（0-255，表示 0-100%）
- `CumulativeLost`: 累计丢包数
- `HighestMpSeq`: 该路径收到的最高多路径序列号

#### 接收端（解析报告块）
**位置**: `modules/rtp_rtcp/source/rtcp_packet/multipath_report_block.cc`

```
[Converge-RX] Parsed MultiPathReportBlock: SSRC=X, PathID=Y, FractionLost=Z, CumulativeLost=W, HighestMpSeq=V, Jitter=J
```

### 3. QoE 反馈日志

#### 发送端（生成 QoE 反馈）
**位置**: `modules/rtp_rtcp/source/rtcp_packet/qoe_feedback.cc`

```
[Converge-TX] Added QoE feedback: PathID=X, Alpha=Y (early-late packets), FCD=Zms
```

**示例输出**:
```
[INFO:qoe_feedback.cc(103)] [Converge-TX] Added QoE feedback: PathID=1, Alpha=-5 (early-late packets), FCD=25ms
```

**含义**:
- `Alpha`: 早到包数 - 迟到包数
  - 正数：该路径表现好（早到包多）→ 应增加分配
  - 负数：该路径表现差（迟到包多）→ 应减少分配
  - 零：平衡状态
- `FCD`: 帧构建延迟（毫秒）

#### 接收端（解析 QoE 反馈）
**位置**: `modules/rtp_rtcp/source/rtcp_packet/qoe_feedback.cc`

```
[Converge-RX] Parsed QoE feedback #N: PathID=X, Alpha=Y, FCD=Zms
[Converge-RX] Total QoE feedback items parsed: N
```

**示例输出**:
```
[INFO:qoe_feedback.cc(80)] [Converge-RX] Parsed QoE feedback #1: PathID=1, Alpha=-5, FCD=25ms
[INFO:qoe_feedback.cc(80)] [Converge-RX] Parsed QoE feedback #2: PathID=2, Alpha=3, FCD=15ms
[INFO:qoe_feedback.cc(94)] [Converge-RX] Total QoE feedback items parsed: 2
```

---

## 🔧 如何启用日志

### Android 平台

#### 方法 1: 通过 logcat 过滤

```bash
# 实时查看所有 Converge 相关日志
adb logcat | grep -E "\[Converge"

# 只看 RTP 扩展相关
adb logcat | grep -E "\[Converge-(TX|RX)\].*MultiPath extension"

# 只看 QoE 反馈
adb logcat | grep -E "\[Converge.*QoE"

# 只看特定路径（例如 PathID=1）
adb logcat | grep -E "\[Converge.*PathID=1"
```

#### 方法 2: 设置日志级别

在应用启动时设置 WebRTC 日志级别：

```cpp
// 在 Android JNI 层或应用初始化时
#include "rtc_base/logging.h"

// 设置日志级别为 INFO（推荐用于实机测试）
rtc::LogMessage::LogToDebug(rtc::LS_INFO);

// 或者设置为 VERBOSE（查看所有 RTP 扩展细节）
rtc::LogMessage::LogToDebug(rtc::LS_VERBOSE);

// 或者设置为 WARNING（只看警告和错误）
rtc::LogMessage::LogToDebug(rtc::LS_WARNING);
```

#### 方法 3: 保存日志到文件

```cpp
#include "rtc_base/logging.h"

// 将日志保存到文件
std::string log_file = "/sdcard/converge_debug.log";
rtc::LogMessage::LogToDebug(rtc::LS_INFO);
rtc::LogMessage::AddLogToStream(
    new rtc::FileRotatingLogSink(log_file, 10 * 1024 * 1024, 5),
    rtc::LS_INFO);
```

---

## 📊 日志级别说明

| 级别 | 宏定义 | 用途 | Converge 日志内容 |
|------|--------|------|-------------------|
| ERROR | `LS_ERROR` | 错误 | 致命错误（无） |
| WARNING | `LS_WARNING` | 警告 | 缓冲区错误、参数范围错误 |
| INFO | `LS_INFO` | 信息 | **RTCP 报告块、QoE 反馈**（推荐） |
| VERBOSE | `LS_VERBOSE` | 详细 | **每个 RTP 包的扩展信息** |

### 推荐配置

**实机测试（性能影响较小）**:
```cpp
rtc::LogMessage::LogToDebug(rtc::LS_INFO);
```
- ✅ 能看到 RTCP 反馈和 QoE 调整
- ✅ 能看到多路径报告块统计
- ❌ 不会记录每个 RTP 包（避免日志过多）

**详细调试（日志量大）**:
```cpp
rtc::LogMessage::LogToDebug(rtc::LS_VERBOSE);
```
- ✅ 能看到每个 RTP 包的 PathID 和序列号
- ⚠️ 日志量巨大（30fps × N个包/帧 = 大量日志）
- 建议：只在需要详细追踪包流向时使用

---

## 📝 典型日志输出示例

### 场景：双路径传输（WiFi + 4G）

```
# 发送端 - 编码并发送一帧
[VERBOSE] [Converge-TX] Writing MultiPath extension: PathID=0, MpSeq=1000, MpTransportSeq=5000
[VERBOSE] [Converge-TX] Writing MultiPath extension: PathID=0, MpSeq=1001, MpTransportSeq=5001
[VERBOSE] [Converge-TX] Writing MultiPath extension: PathID=1, MpSeq=1002, MpTransportSeq=5002
[VERBOSE] [Converge-TX] Writing MultiPath extension: PathID=1, MpSeq=1003, MpTransportSeq=5003

# 接收端 - 收到包并重排序
[VERBOSE] [Converge-RX] Parsed MultiPath extension: PathID=0, MpSeq=1000, MpTransportSeq=5000
[VERBOSE] [Converge-RX] Parsed MultiPath extension: PathID=1, MpSeq=1002, MpTransportSeq=5002
[VERBOSE] [Converge-RX] Parsed MultiPath extension: PathID=0, MpSeq=1001, MpTransportSeq=5001
[VERBOSE] [Converge-RX] Parsed MultiPath extension: PathID=1, MpSeq=1003, MpTransportSeq=5003

# 接收端 - 生成多路径 RTCP RR（每条路径一个报告块）
[INFO] [Converge-TX] Creating MultiPathReportBlock: SSRC=123456, PathID=0, FractionLost=0, CumulativeLost=0, HighestMpSeq=1001
[INFO] [Converge-TX] Creating MultiPathReportBlock: SSRC=123456, PathID=1, FractionLost=10, CumulativeLost=5, HighestMpSeq=1003

# 发送端 - 收到 RTCP 反馈
[INFO] [Converge-RX] Parsed MultiPathReportBlock: SSRC=123456, PathID=0, FractionLost=0, CumulativeLost=0, HighestMpSeq=1001, Jitter=5
[INFO] [Converge-RX] Parsed MultiPathReportBlock: SSRC=123456, PathID=1, FractionLost=10, CumulativeLost=5, HighestMpSeq=1003, Jitter=20

# 接收端 - 检测到帧延迟，生成 QoE 反馈
[INFO] [Converge-TX] Added QoE feedback: PathID=1, Alpha=-8 (early-late packets), FCD=35ms

# 发送端 - 收到 QoE 反馈，调整路径分配
[INFO] [Converge-RX] Parsed QoE feedback #1: PathID=1, Alpha=-8, FCD=35ms
[INFO] [Converge-RX] Total QoE feedback items parsed: 1

# 这意味着：
# - PathID=0 (WiFi): 表现良好，无丢包，抖动低
# - PathID=1 (4G): 有丢包(10%)，迟到包多(Alpha=-8)，应减少分配
```

---

## 🔍 调试技巧

### 1. 验证多路径是否工作

```bash
# 查找是否有不同 PathID 的包
adb logcat | grep -E "\[Converge-TX\].*PathID=" | head -20

# 预期看到：PathID=0 和 PathID=1 交替出现
```

### 2. 检查路径统计

```bash
# 查看每条路径的丢包情况
adb logcat | grep -E "MultiPathReportBlock.*PathID=0"
adb logcat | grep -E "MultiPathReportBlock.*PathID=1"

# 比较两条路径的 FractionLost 和 Jitter
```

### 3. 监控 QoE 反馈

```bash
# 持续监控 Alpha 值变化
adb logcat | grep -E "QoE feedback.*Alpha="

# Alpha 变化趋势：
# 正值 → 路径好 → 系统应增加该路径的包分配
# 负值 → 路径差 → 系统应减少该路径的包分配
```

### 4. 统计日志

```bash
# 统计每个 PathID 发送的包数
adb logcat | grep -E "\[Converge-TX\].*PathID=0" | wc -l
adb logcat | grep -E "\[Converge-TX\].*PathID=1" | wc -l

# 理想情况：两个路径的包数应该大致按速率比例分配
```

---

## 🎯 实机测试检查清单

### 启动前检查
- [ ] 已设置日志级别为 `LS_INFO` 或 `LS_VERBOSE`
- [ ] 已连接 adb，能看到 logcat 输出
- [ ] （可选）已启用日志文件保存

### 运行中检查
- [ ] 能看到 `[Converge-TX]` 日志（发送端工作）
- [ ] 能看到 `[Converge-RX]` 日志（接收端工作）
- [ ] PathID 有不同的值（多路径生效）
- [ ] MpSeq 递增（序列号正常）
- [ ] 能看到 MultiPathReportBlock（RTCP 反馈工作）
- [ ] （如果有帧延迟）能看到 QoE feedback（QoE 反馈工作）

### 异常检查
- [ ] 如果看到 `[Converge] ... failed`，检查错误原因
- [ ] 如果只有一个 PathID，检查是否只注册了一条路径
- [ ] 如果没有任何 Converge 日志，检查扩展是否被注册和启用

---

## 📱 Android Logcat 完整示例

```bash
# 清除旧日志
adb logcat -c

# 开始实时监控（推荐）
adb logcat | grep --line-buffered -E "\[Converge" | tee converge.log

# 或者只看关键信息（INFO 级别）
adb logcat *:S DEBUG:I INFO:I | grep -E "\[Converge"

# 保存到文件
adb logcat | grep -E "\[Converge" > converge_$(date +%Y%m%d_%H%M%S).log
```

---

## 🐛 常见问题排查

### 问题 1: 没有任何 Converge 日志

**可能原因**:
1. 日志级别设置过高（只设置了 `LS_ERROR`）
2. 多路径扩展未被注册或启用
3. 应用未使用修改后的 WebRTC 代码

**解决方法**:
```cpp
// 确认日志级别
rtc::LogMessage::LogToDebug(rtc::LS_VERBOSE);

// 确认扩展已注册（在 SDP offer/answer 中）
RtpExtension mp_ext(RtpExtension::kMultiPathUri, ext_id);
```

### 问题 2: 只看到 TX 日志，没有 RX 日志

**可能原因**:
- 发送端有日志，但接收端没收到包
- 网络问题或防火墙阻挡

**解决方法**:
- 检查网络连接
- 使用单路径测试先验证基础通信

### 问题 3: PathID 始终为 0

**可能原因**:
- 只注册了一条路径
- 调度器未正确分配 PathID

**解决方法**:
- 确认多路径注册代码（模块二实现后）
- 检查调度器逻辑

---

## 📈 性能影响

| 日志级别 | CPU 开销 | 日志量（30fps视频） | 推荐场景 |
|----------|----------|---------------------|----------|
| WARNING | < 0.1% | 极少 | 生产环境 |
| INFO | < 1% | 中等（RTCP周期） | **实机测试** |
| VERBOSE | 5-10% | 巨大（每包） | 详细调试 |

**建议**：实机测试使用 `LS_INFO`，只在需要追踪特定包时临时切换到 `LS_VERBOSE`。

---

✅ **日志已全部添加，可以开始实机测试！**

使用 `adb logcat | grep "\[Converge"` 即可看到所有多路径传输的运行状态。

