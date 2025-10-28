# 模块三：Transport 层多路径传输设计

## 📋 目标

实现真正的双路径传输，让 RTP 数据包根据 PathID 通过不同的网络接口（WiFi 和 4G）同时发送。

---

## 🏗️ WebRTC Transport 架构分析

### 当前数据发送路径
```
Call
  ↓
RtpVideoSender
  ↓
RTPSenderVideo
  ↓
RtpRtcp (ModuleRtpRtcpImpl2)
  ↓
Transport (接口)
  ↓
RtpTransport (pc/rtp_transport.cc)
  ↓
SrtpTransport (加密)
  ↓
PacketTransportInternal (p2p/base/packet_transport_internal.h)
  ↓
DtlsTransport
  ↓
P2PTransportChannel (ICE)
  ↓
UdpPort
  ↓
AsyncUdpSocket
  ↓
物理网络（WiFi 或 4G）
```

### 关键接口

**1. api/call/transport.h**
```cpp
class Transport {
  virtual bool SendRtp(rtc::ArrayView<const uint8_t> packet,
                       const PacketOptions& options) = 0;
  virtual bool SendRtcp(rtc::ArrayView<const uint8_t> packet) = 0;
};
```

**2. pc/rtp_transport.h**
```cpp
class RtpTransport : public RtpTransportInternal {
  bool SendRtpPacket(rtc::CopyOnWriteBuffer* packet,
                     const rtc::PacketOptions& options,
                     int flags);
  
  PacketTransportInternal* rtp_packet_transport_;  // 底层传输
};
```

---

## 🎯 设计方案

### 方案选择：在 RtpTransport 层实现多路径路由

**优点：**
- ✅ 可以复用现有的 PeerConnection
- ✅ 在 C++ 层实现，性能好
- ✅ 可以精确控制每个包的路径
- ✅ 对上层透明

**缺点：**
- ⚠️ 需要修改 WebRTC 核心代码
- ⚠️ 需要管理多个 PacketTransport

---

## 🔧 实现步骤

### 步骤 1：创建 MultipathRtpTransport 类

创建新文件：`pc/multipath_rtp_transport.h/cc`

```cpp
// 继承自 SrtpTransport，添加多路径支持
class MultipathRtpTransport : public SrtpTransport {
 public:
  MultipathRtpTransport(...);
  
  // 重写发送方法，根据 PathID 路由
  bool SendRtpPacket(rtc::CopyOnWriteBuffer* packet,
                     const rtc::PacketOptions& options,
                     int flags) override;
  
  // 多路径管理
  void RegisterPath(uint8_t path_id, PacketTransportInternal* transport);
  void UnregisterPath(uint8_t path_id);
  
 private:
  // 从 RTP 包中提取 PathID
  uint8_t ExtractPathId(const rtc::CopyOnWriteBuffer& packet);
  
  // 路径映射：PathID -> PacketTransportInternal
  std::map<uint8_t, PacketTransportInternal*> path_transports_;
  
  // 默认路径（PathID=0）
  PacketTransportInternal* default_transport_ = nullptr;
};
```

### 步骤 2：实现 PathID 提取逻辑

```cpp
uint8_t MultipathRtpTransport::ExtractPathId(
    const rtc::CopyOnWriteBuffer& packet) {
  // 解析 RTP 头
  RtpPacketReceived rtp_packet(&header_extension_map_);
  if (!rtp_packet.Parse(packet)) {
    return 0;  // 默认路径
  }
  
  // 提取 MultiPath 扩展
  MultiPathExtensionData mp_data;
  if (rtp_packet.GetExtension<MultiPathExtension>(&mp_data)) {
    return mp_data.path_id;
  }
  
  return 0;  // 默认路径
}
```

### 步骤 3：实现多路径路由

```cpp
bool MultipathRtpTransport::SendRtpPacket(
    rtc::CopyOnWriteBuffer* packet,
    const rtc::PacketOptions& options,
    int flags) {
  // 提取 PathID
  uint8_t path_id = ExtractPathId(*packet);
  
  // 查找对应的 Transport
  auto it = path_transports_.find(path_id);
  PacketTransportInternal* transport = 
      (it != path_transports_.end()) ? it->second : default_transport_;
  
  if (!transport) {
    RTC_LOG(LS_WARNING) << "[Converge-Transport] No transport for path " 
                        << static_cast<int>(path_id);
    return false;
  }
  
  // 通过选定的路径发送
  int result = transport->SendPacket(
      packet->cdata<char>(), packet->size(), options, flags);
  
  if (result > 0) {
    RTC_LOG(LS_VERBOSE) << "[Converge-Transport] Sent " << result 
                        << " bytes via path " << static_cast<int>(path_id);
    return true;
  }
  
  return false;
}
```

### 步骤 4：在 Android 上绑定 Socket 到网络接口

**Java 层：**
```java
// 获取网络接口
Network wifiNetwork = connectivityManager.getActiveNetwork(TYPE_WIFI);
Network cellNetwork = connectivityManager.getActiveNetwork(TYPE_MOBILE);

// 通过 JNI 传递给 C++ 层
nativeRegisterNetworkPath(0, wifiNetwork.getNetworkHandle());
nativeRegisterNetworkPath(1, cellNetwork.getNetworkHandle());
```

**C++ 层（通过 JNI）：**
```cpp
// 在创建 Socket 时绑定到网络
void BindSocketToNetwork(int socket_fd, int64_t network_handle) {
#ifdef WEBRTC_ANDROID
  // Android 特有的 API
  int result = android_setsocknetwork(network_handle, socket_fd);
  if (result != 0) {
    RTC_LOG(LS_ERROR) << "Failed to bind socket to network: " 
                      << strerror(errno);
  }
#endif
}
```

---

## 🔄 集成流程

### 1. 修改 PeerConnection 创建流程

在 `pc/peer_connection.cc` 中，创建 `MultipathRtpTransport` 替代 `SrtpTransport`。

### 2. 注册多条路径

```cpp
// 在 Call 初始化时
void Call::RegisterNetworkPath(uint8_t path_id, int64_t network_handle) {
  // 创建新的 PacketTransport
  auto transport = CreatePacketTransport(network_handle);
  
  // 注册到 MultipathRtpTransport
  multipath_rtp_transport_->RegisterPath(path_id, transport.get());
  
  // 同时注册到 MultipathManager
  multipath_manager_->AddPath(path_id, GetNetworkInterfaceName(network_handle));
}
```

### 3. RTP 发送流程

```
RtpSenderVideo::SendPacket()
  ↓
[PathID=0 已写入 RTP 扩展头]
  ↓
MultipathRtpTransport::SendRtpPacket()
  ↓
提取 PathID (0 或 1)
  ↓
选择对应的 PacketTransport
  ↓
transport_0 (WiFi) 或 transport_1 (4G)
  ↓
通过对应网络发送
```

---

## 📊 预期效果

### 单路径（当前）
```
所有数据 → WiFi (PathID=0)
带宽：~1200 kbps
```

### 双路径（目标）
```
PathID=0 数据 → WiFi  (~700 kbps)
PathID=1 数据 → 4G    (~500 kbps)
总带宽：~1200 kbps (聚合)
```

### 日志示例
```
I [Converge-Transport] Sent 1200 bytes via path 0 (WiFi)
I [Converge-Transport] Sent 800 bytes via path 1 (4G)
I [Converge-GCC] Path 0 rate: 700 kbps
I [Converge-GCC] Path 1 rate: 500 kbps
I [Converge-GCC] Total rate: 1200 kbps
```

---

## ⚠️ 技术挑战

### 1. Socket 绑定到网络接口
- Android 需要使用 `android_setsocknetwork()`
- 需要适当的权限（`CHANGE_NETWORK_STATE`）
- iOS 需要不同的 API

### 2. ICE 和 DTLS 处理
- 每条路径需要独立的 ICE candidate
- DTLS 握手需要在每条路径上完成
- 可能需要修改信令流程

### 3. 路径切换和故障恢复
- 如果某条路径断开，需要重新路由
- 需要心跳检测机制

### 4. 包乱序处理
- 不同路径的延迟不同，可能导致乱序
- 需要依赖接收端的 jitter buffer

---

## 🚀 简化方案（MVP）

对于第一版实现，我们可以采用**简化方案**：

### 在 Java 层创建两个 PeerConnection

```java
// WiFi PeerConnection (PathID=0)
PeerConnectionFactory factory1 = ...;
PeerConnection pc1 = factory1.createPeerConnection(...);

// 4G PeerConnection (PathID=1)  
PeerConnectionFactory factory2 = ...;
PeerConnection pc2 = factory2.createPeerConnection(...);

// 绑定到不同网络
pc1.setConfiguration(config_with_wifi_network);
pc2.setConfiguration(config_with_4g_network);

// 复制视频流到两个 PeerConnection
VideoTrack videoTrack = ...;
pc1.addTrack(videoTrack, streamIds);
pc2.addTrack(videoTrack, streamIds);
```

**优点：**
- ✅ 实现简单，无需修改 WebRTC 核心代码
- ✅ ICE 和 DTLS 自动处理
- ✅ 快速验证概念

**缺点：**
- ⚠️ 资源占用高（两个完整的 PeerConnection）
- ⚠️ 编码器会被调用两次
- ⚠️ 无法精确控制每个包的路径

---

## 💡 建议

**第一阶段：Java 层双 PeerConnection（1-2 小时）**
- 快速验证多路径可行性
- 测试 Socket 绑定和网络切换
- 验证 GCC 是否为每条路径独立工作

**第二阶段：C++ 层 MultipathRtpTransport（4-6 小时）**
- 实现真正的包级路由
- 优化资源占用
- 实现精确的路径控制

---

## ❓ 你的选择？

1. **简化方案** - Java 层双 PeerConnection（推荐先做）
2. **完整方案** - C++ 层 MultipathRtpTransport（更优雅）
3. **混合方案** - 先简化再重构

**我建议：先实现简化方案，验证可行性后再优化到完整方案。**

