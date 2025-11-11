# 如何查看 PING 包内容（即使数据包被加密）

## 问题

PING 消息通过 `Connection::Send()` 发送，如果连接使用了 DTLS/SRTP 加密，数据包会被加密，无法直接在 Wireshark 中查看明文内容。

## 解决方案

### 方案 1：在代码中添加日志输出（推荐）

在发送和接收 PING 消息时添加详细的日志，直接输出包内容。

#### 1.1 在发送时添加日志

修改 `dual_link_state_manager.cc` 的 `SendPing()` 方法：

```cpp
void DualLinkStateManager::SendPing(LinkType link_type) {
  // ... 现有代码 ...
  
  // Create PING message
  std::vector<uint8_t> ping_data = CreatePingMessage(link_type, sequence, timestamp_us);
  
  // 添加日志：输出 PING 包内容（十六进制）
  std::string hex_dump;
  for (size_t i = 0; i < ping_data.size(); ++i) {
    char buf[4];
    snprintf(buf, sizeof(buf), "%02X ", ping_data[i]);
    hex_dump += buf;
  }
  RTC_LOG(LS_INFO) << "[DualLink-PING] Sending PING packet (hex): " << hex_dump
                   << " (length=" << ping_data.size() << ")";
  
  // ... 继续发送 ...
}
```

#### 1.2 在接收时添加日志

修改 `p2p_transport_channel.cc` 的 `HandleCustomPingMessage()` 方法：

```cpp
void P2PTransportChannel::HandleCustomPingMessage(const uint8_t* data,
                                                    size_t length,
                                                    Connection* connection) {
  // ... 现有代码 ...
  
  // 添加日志：输出接收到的 PING 包内容（十六进制）
  std::string hex_dump;
  for (size_t i = 0; i < length; ++i) {
    char buf[4];
    snprintf(buf, sizeof(buf), "%02X ", data[i]);
    hex_dump += buf;
  }
  RTC_LOG(LS_INFO) << "[DualLink-PING] Received PING packet (hex): " << hex_dump
                   << " (length=" << length << ")";
  
  // ... 继续处理 ...
}
```

#### 1.3 解析并输出字段值

更详细的日志，解析每个字段：

```cpp
void LogPingPacket(const uint8_t* data, size_t length, const char* prefix) {
  if (length < 8) {
    RTC_LOG(LS_WARNING) << prefix << "Invalid PING packet length: " << length;
    return;
  }
  
  uint8_t magic = data[0];
  uint8_t link_type = data[1];
  uint16_t sequence = (static_cast<uint16_t>(data[2]) << 8) | data[3];
  uint32_t timestamp = (static_cast<uint32_t>(data[4]) << 24) |
                       (static_cast<uint32_t>(data[5]) << 16) |
                       (static_cast<uint32_t>(data[6]) << 8) |
                       static_cast<uint32_t>(data[7]);
  
  RTC_LOG(LS_INFO) << prefix << "PING packet: "
                   << "magic=0x" << std::hex << static_cast<int>(magic) << std::dec
                   << ", link_type=" << (link_type == 0x01 ? "WiFi" : "Cellular")
                   << ", sequence=" << sequence
                   << ", timestamp_ms=" << timestamp
                   << ", length=" << length;
}
```

### 方案 2：使用 tcpdump/wireshark 在 DTLS 之前抓包

如果 PING 消息在 DTLS 加密之前发送，可以在本地网络接口上抓包：

```bash
# 在 Android 设备上使用 tcpdump
adb shell tcpdump -i any -s 0 -w /sdcard/ping_capture.pcap

# 或者使用 Wireshark 在 PC 上抓包（如果设备通过 USB 连接）
adb forward tcp:5555 tcp:5555
# 然后在 Wireshark 中监听 localhost:5555
```

### 方案 3：在 TURN 服务器上抓包

如果使用 TURN 服务器，PING 消息会通过 TURN ChannelData 发送。在 TURN 服务器上抓包可以看到未加密的 ChannelData：

```bash
# 在 TURN 服务器上
tcpdump -i any -s 0 -w turn_capture.pcap port 3478
```

然后在 Wireshark 中查看：
- 过滤：`stun && stun.type == 0x0040` (ChannelData)
- 查看 ChannelData 的 Application Data 部分

### 方案 4：添加调试接口输出

创建一个调试函数，在应用层输出 PING 包信息：

```cpp
// 在 dual_link_state_manager.h 中添加
void DumpPingPacketInfo() const;

// 在 dual_link_state_manager.cc 中实现
void DualLinkStateManager::DumpPingPacketInfo() const {
  RTC_DCHECK_RUN_ON(&network_thread_checker_);
  RTC_LOG(LS_INFO) << "[DualLink-PING] Session start time: " 
                   << session_start_time_ms_ << " ms";
  RTC_LOG(LS_INFO) << "[DualLink-PING] Pending pings: " << pending_pings_.size();
  // ... 输出更多信息 ...
}
```

### 方案 5：使用 WebRTC Event Log

如果启用了 WebRTC Event Log，可以查看日志文件：

```bash
# 查看 event log
./event_log_visualizer --input event_log.txt --output output.html

# 在 HTML 输出中查找 PING 相关的日志
```

## 快速实现：添加日志

最简单的办法是在代码中添加日志。让我为你添加：

### 修改点 1：发送时日志

在 `dual_link_state_manager.cc` 的 `SendPing()` 方法中添加：

```cpp
// 在 CreatePingMessage 之后
std::vector<uint8_t> ping_data = CreatePingMessage(link_type, sequence, timestamp_us);

// 添加日志
RTC_LOG(LS_INFO) << "[DualLink-PING] Sending PING: link_type=" 
                 << (link_type == LinkType::kCellular ? "Cellular" : "WiFi")
                 << ", sequence=" << sequence
                 << ", timestamp_us=" << timestamp_us
                 << ", packet_size=" << ping_data.size();
```

### 修改点 2：接收时日志

在 `p2p_transport_channel.cc` 的 `HandleCustomPingMessage()` 方法中添加：

```cpp
// 在 ParsePingMessage 之后
if (!DualLinkStateManager::ParsePingMessage(data, length, &link_type, 
                                              &sequence, &sent_timestamp_us)) {
  // ...
}

// 添加日志
RTC_LOG(LS_INFO) << "[DualLink-PING] Received PING: link_type=" 
                 << (link_type == LinkType::kCellular ? "Cellular" : "WiFi")
                 << ", sequence=" << sequence
                 << ", sent_timestamp_us=" << sent_timestamp_us
                 << ", packet_size=" << length;
```

## 查看日志

```bash
# 查看所有 PING 相关日志
adb logcat | grep "DualLink-PING"

# 只查看发送的 PING
adb logcat | grep "DualLink-PING.*Sending"

# 只查看接收的 PING
adb logcat | grep "DualLink-PING.*Received"
```

## 验证 8 字节格式

通过日志可以验证：
1. `packet_size` 应该是 8
2. `sequence` 应该是 0-65535 范围内的值
3. `timestamp_us` 应该是相对时间戳（毫秒转换为微秒）

需要我帮你添加这些日志吗？

