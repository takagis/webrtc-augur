# 如何检查 RTP 包是否包含扩展头

本文档说明如何检查 RTP 包是否包含 `abs-send-time` 和 `transport-wide-cc-02` 扩展头。

## 方法 1：在代码中检查（C++）

### 1.1 检查发送端的 RTP 包

在发送端，可以使用 `RtpPacketToSend` 或 `RtpPacket` 类来检查：

```cpp
#include "modules/rtp_rtcp/source/rtp_packet_to_send.h"
#include "modules/rtp_rtcp/source/rtp_header_extensions.h"

void CheckRtpExtensions(const RtpPacketToSend& packet) {
  // 检查 abs-send-time 扩展
  if (packet.HasExtension<AbsoluteSendTime>()) {
    uint32_t abs_send_time_24 = 0;
    if (packet.GetExtension<AbsoluteSendTime>(&abs_send_time_24)) {
      RTC_LOG(LS_INFO) << "[Augur] RTP packet has abs-send-time: " 
                       << abs_send_time_24;
    }
  } else {
    RTC_LOG(LS_WARNING) << "[Augur] RTP packet missing abs-send-time extension";
  }

  // 检查 transport-wide-cc-02 扩展
  if (packet.HasExtension<TransportSequenceNumberV2>()) {
    uint16_t transport_seq = 0;
    if (packet.GetExtension<TransportSequenceNumberV2>(&transport_seq)) {
      RTC_LOG(LS_INFO) << "[Augur] RTP packet has transport-wide-cc-02: " 
                       << transport_seq;
    }
  } else if (packet.HasExtension<TransportSequenceNumber>()) {
    // 也检查 V1 版本
    uint16_t transport_seq = 0;
    if (packet.GetExtension<TransportSequenceNumber>(&transport_seq)) {
      RTC_LOG(LS_INFO) << "[Augur] RTP packet has transport-wide-cc (V1): " 
                       << transport_seq;
    }
  } else {
    RTC_LOG(LS_WARNING) << "[Augur] RTP packet missing transport-wide-cc extension";
  }
}
```

### 1.2 检查接收端的 RTP 包

在接收端，使用 `RtpPacketReceived` 类：

```cpp
#include "modules/rtp_rtcp/source/rtp_packet_received.h"
#include "modules/rtp_rtcp/source/rtp_header_extensions.h"

void CheckReceivedRtpExtensions(const RtpPacketReceived& packet) {
  // 检查 abs-send-time
  if (packet.HasExtension<AbsoluteSendTime>()) {
    absl::optional<uint32_t> abs_send_time = 
        packet.GetExtension<AbsoluteSendTime>();
    if (abs_send_time.has_value()) {
      Timestamp send_time = AbsoluteSendTime::ToTimestamp(*abs_send_time);
      RTC_LOG(LS_INFO) << "[Augur] Received RTP packet abs-send-time: " 
                       << send_time.us() << " us";
    }
  }

  // 检查 transport-wide-cc-02
  if (packet.HasExtension<TransportSequenceNumberV2>()) {
    absl::optional<uint16_t> transport_seq = 
        packet.GetExtension<TransportSequenceNumberV2>();
    if (transport_seq.has_value()) {
      RTC_LOG(LS_INFO) << "[Augur] Received RTP packet transport-seq: " 
                       << *transport_seq;
    }
  }
}
```

### 1.3 在关键位置添加检查

#### 发送端：在 RTP 发送时检查

在 `modules/rtp_rtcp/source/rtp_sender_egress.cc` 的 `SendPacket()` 方法中添加：

```cpp
void RTPSenderEgress::SendPacket(RtpPacketToSend* packet, 
                                  const PacedPacketInfo& pacing_info) {
  // ... 现有代码 ...
  
  // 检查扩展头（调试用）
  #ifdef DEBUG_RTP_EXTENSIONS
  CheckRtpExtensions(*packet);
  #endif
  
  // ... 继续发送 ...
}
```

#### 接收端：在 RTP 接收时检查

在接收端处理 RTP 包的地方（如 `RtpVideoStreamReceiver` 或 `RtpAudioStreamReceiver`）添加：

```cpp
void OnRtpPacket(const RtpPacketReceived& packet) {
  // ... 现有代码 ...
  
  // 检查扩展头（调试用）
  #ifdef DEBUG_RTP_EXTENSIONS
  CheckReceivedRtpExtensions(packet);
  #endif
  
  // ... 继续处理 ...
}
```

## 方法 2：通过日志检查

### 2.1 查看自动启用日志

当扩展被自动启用时，会记录日志：

```bash
# 查看自动启用日志
adb logcat | grep "Augur.*Auto-enabled"

# 示例输出：
# [Augur] Auto-enabled abs-send-time extension with ID 3
# [Augur] Auto-enabled transport-wide-cc-02 extension with ID 4
```

### 2.2 添加详细的扩展检查日志

在代码中添加日志输出扩展信息：

```cpp
void LogRtpExtensions(const RtpPacket& packet) {
  std::string extensions_info = "[Augur] RTP extensions: ";
  
  if (packet.HasExtension<AbsoluteSendTime>()) {
    uint32_t abs_send_time = 0;
    if (packet.GetExtension<AbsoluteSendTime>(&abs_send_time)) {
      extensions_info += "abs-send-time=" + std::to_string(abs_send_time) + " ";
    }
  } else {
    extensions_info += "NO-abs-send-time ";
  }
  
  if (packet.HasExtension<TransportSequenceNumberV2>()) {
    uint16_t seq = 0;
    if (packet.GetExtension<TransportSequenceNumberV2>(&seq)) {
      extensions_info += "transport-cc-v2=" + std::to_string(seq) + " ";
    }
  } else if (packet.HasExtension<TransportSequenceNumber>()) {
    uint16_t seq = 0;
    if (packet.GetExtension<TransportSequenceNumber>(&seq)) {
      extensions_info += "transport-cc-v1=" + std::to_string(seq) + " ";
    }
  } else {
    extensions_info += "NO-transport-cc ";
  }
  
  RTC_LOG(LS_INFO) << extensions_info;
}
```

## 方法 3：使用抓包工具（Wireshark）

### 3.1 抓取 RTP 包

1. 使用 Wireshark 抓取网络包
2. 过滤 RTP 包：`rtp`
3. 查看 RTP 头部扩展

### 3.2 查看扩展头

在 Wireshark 中：
1. 选择一个 RTP 包
2. 展开 "RTP" 协议层
3. 查看 "Header Extension" 部分
4. 查找：
   - `abs-send-time` (URI: `http://www.webrtc.org/experiments/rtp-hdrext/abs-send-time`)
   - `transport-wide-cc-02` (URI: `http://www.webrtc.org/experiments/rtp-hdrext/transport-wide-cc-02`)

### 3.3 Wireshark 过滤规则

```bash
# 只显示包含 abs-send-time 的 RTP 包（需要自定义解析器）
rtp && rtp.hdr_ext

# 显示所有 RTP 包
rtp
```

## 方法 4：使用 WebRTC 内置工具

### 4.1 使用 rtp_to_text 工具

WebRTC 提供了 `rtp_to_text` 工具来解析 RTP 包：

```bash
# 编译工具（如果还没有）
cd modules/remote_bitrate_estimator/tools
# 使用工具解析 RTP dump 文件
./rtp_to_text input.rtp > output.txt

# 在输出中查找扩展头信息
grep -i "abs-send-time\|transport-wide" output.txt
```

### 4.2 使用 event_log_visualizer

如果启用了 event log，可以使用可视化工具：

```bash
# 生成 event log 可视化
./event_log_visualizer --input event_log.txt --output output.html

# 在 HTML 输出中查看 RTP 包信息，包括扩展头
```

## 方法 5：在 Android 上实时检查

### 5.1 添加调试代码

在 Android 应用中添加调试代码：

```java
// 在 JNI 层添加检查
public native void checkRtpExtensions(long nativePtr, byte[] rtpPacket);
```

### 5.2 使用 logcat 过滤

```bash
# 查看所有 Augur 相关日志
adb logcat | grep "Augur"

# 只查看扩展相关日志
adb logcat | grep "Augur.*extension\|Augur.*RTP"
```

## 方法 6：单元测试验证

创建单元测试来验证扩展头：

```cpp
#include "modules/rtp_rtcp/source/rtp_packet_to_send.h"
#include "modules/rtp_rtcp/source/rtp_header_extensions.h"

TEST(RtpExtensionTest, VerifyRequiredExtensions) {
  RtpHeaderExtensionMap extension_map;
  extension_map.Register<AbsoluteSendTime>(3);
  extension_map.Register<TransportSequenceNumberV2>(4);
  
  RtpPacketToSend packet(&extension_map);
  packet.SetPayloadType(96);
  packet.SetSequenceNumber(1);
  packet.SetSsrc(12345);
  
  // 设置扩展
  uint32_t abs_send_time = AbsoluteSendTime::To24Bits(Timestamp::Micros(1000000));
  packet.SetExtension<AbsoluteSendTime>(abs_send_time);
  
  uint16_t transport_seq = 1;
  packet.SetExtension<TransportSequenceNumberV2>(transport_seq);
  
  // 验证扩展存在
  EXPECT_TRUE(packet.HasExtension<AbsoluteSendTime>());
  EXPECT_TRUE(packet.HasExtension<TransportSequenceNumberV2>());
  
  // 验证扩展值
  uint32_t read_abs_send_time = 0;
  EXPECT_TRUE(packet.GetExtension<AbsoluteSendTime>(&read_abs_send_time));
  EXPECT_EQ(abs_send_time, read_abs_send_time);
  
  uint16_t read_transport_seq = 0;
  EXPECT_TRUE(packet.GetExtension<TransportSequenceNumberV2>(&read_transport_seq));
  EXPECT_EQ(transport_seq, read_transport_seq);
}
```

## 快速检查清单

- [ ] 查看日志确认扩展被自动启用
- [ ] 在发送端代码中添加扩展检查
- [ ] 在接收端代码中添加扩展检查
- [ ] 使用 Wireshark 抓包验证
- [ ] 编写单元测试验证

## 常见问题

### Q: 扩展没有被自动启用？

A: 检查以下几点：
1. 确认 `EnsureRequiredRtpExtensions()` 被调用
2. 检查是否有可用的扩展 ID（1-14 范围内）
3. 查看日志是否有错误信息

### Q: 扩展 ID 冲突？

A: 系统会自动查找未使用的 ID，但如果所有 ID 都被占用，扩展将无法添加。检查日志中的警告信息。

### Q: 如何确认扩展在 SDP 中？

A: 查看 SDP 中的 `a=extmap:` 行：
```
a=extmap:3 http://www.webrtc.org/experiments/rtp-hdrext/abs-send-time
a=extmap:4 http://www.webrtc.org/experiments/rtp-hdrext/transport-wide-cc-02
```

