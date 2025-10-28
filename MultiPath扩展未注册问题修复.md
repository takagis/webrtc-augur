# MultiPath 扩展未注册问题 - 修复方案

## 🔍 问题诊断

### 当前状态
- ✅ SDP 中有扩展：`a=extmap:12 http://www.webrtc.org/experiments/rtp-hdrext/converge-multipath`
- ✅ 扩展已在 `IsSupportedForVideo` 中注册
- ✅ 扩展已在 `GetRtpHeaderExtensions()` 中列出
- ❌ **但 RTP 包中没有注册扩展**

### 根本原因

从日志看：
```
W  [Converge-DEBUG] MultiPath extension NOT registered!
```

这说明在 `RtpPacketToSend` 创建时，`rtp_header_extension_map_` 中**没有**包含 MultiPath 扩展的映射。

## 📋 已实施的修复

### 修复 1: 添加到默认扩展列表 ✅
**文件**: `media/engine/webrtc_video_engine.cc`

```cpp
for (const auto& uri :
     {webrtc::RtpExtension::kTimestampOffsetUri,
      ...
      webrtc::RtpExtension::kMultiPathUri}) {  // ← 已添加
  result.emplace_back(uri, id++, RtpTransceiverDirection::kSendRecv);
}
```

### 修复 2: 标记为支持的视频扩展 ✅
**文件**: `api/rtp_parameters.cc`

```cpp
bool RtpExtension::IsSupportedForVideo(absl::string_view uri) {
  return uri == webrtc::RtpExtension::kTimestampOffsetUri ||
         ...
         uri == webrtc::RtpExtension::kMultiPathUri;  // ← 已添加
}
```

### 修复 3: 预留扩展空间 ✅  
**文件**: `modules/rtp_rtcp/source/rtp_sender.cc`

```cpp
// Reserve extensions, if registered, RtpSender set in SendToNetwork.
packet->ReserveExtension<AbsoluteSendTime>();
packet->ReserveExtension<TransmissionOffset>();
packet->ReserveExtension<TransportSequenceNumber>();
packet->ReserveExtension<MultiPathExtension>();  // ← 刚添加
```

---

## 🔨 立即测试

### 1. 重新编译
```bash
cd /home/root1/workspace/webrtc_android/src
ninja -C out/Debug
```

### 2. 完全重装应用
- 在设备上**卸载旧应用**
- 在 Android Studio 中 **Clean + Rebuild**
- **Run** 重新安装

### 3. 查看日志
在 Logcat 过滤框输入：`Converge`

**预期看到**（两种情况之一）：

#### ✅ 成功情况
```
I  [Converge-SEND] Added MultiPath extension: PathID=0, MpSeq=0, ...
I  [Converge-RECV] Received packet with MultiPath extension: ...
```

#### ⚠️ 仍然失败
```
W  [Converge-DEBUG] MultiPath extension NOT registered! Count: 1
```

---

## 🔧 如果仍然失败的备选方案

如果上面的修复还不够，说明问题可能在 **RTP 扩展注册时机**。

### 备选方案 A: 强制注册扩展

在 `AllocatePacket` 中强制注册：

```cpp
// modules/rtp_rtcp/source/rtp_sender.cc
std::unique_ptr<RtpPacketToSend> RTPSender::AllocatePacket(...) {
  MutexLock lock(&send_mutex_);
  
  // Converge: 确保 MultiPath 扩展已注册
  if (!rtp_header_extension_map_.IsRegistered(kRtpExtensionMultiPath)) {
    rtp_header_extension_map_.RegisterByUri(12, RtpExtension::kMultiPathUri);
    RTC_LOG(LS_WARNING) << "[Converge-FIX] Manually registered MultiPath extension";
  }
  
  auto packet = std::make_unique<RtpPacketToSend>(&rtp_header_extension_map_,
                                                  max_packet_size_);
  ...
}
```

### 备选方案 B: 在 AppRTC 应用层配置

修改 AppRTC 应用代码，手动添加扩展：

```java
// Android AppRTC 代码
PeerConnection.RTCConfiguration rtcConfig = new PeerConnection.RTCConfiguration(...);

// 添加 MultiPath 扩展
List<RtpExtension> extensions = new ArrayList<>();
extensions.add(new RtpExtension("http://www.webrtc.org/experiments/rtp-hdrext/converge-multipath", 12));

// 应用到 transceiver
transceiver.setRtpHeaderExtensions(extensions);
```

---

## 🎯 调试检查点

### 检查点 1: 确认 SDP 包含扩展
在 Logcat 输入：`converge-multipath`

应该看到：
```
a=extmap:12 http://www.webrtc.org/experiments/rtp-hdrext/converge-multipath
```

### 检查点 2: 确认扩展被过滤
在 Logcat 输入：`Unsupported RTP extension`

应该**不**看到关于 converge-multipath 的警告。

### 检查点 3: 确认视频在传输
在 Logcat 输入：`SendVideo`

应该看到：
```
I/rtp_sender_video.cc: SendVideo(...
```

### 检查点 4: 确认扩展注册状态
添加临时调试日志查看 `rtp_header_extension_map_` 的内容：

```cpp
// 在 AllocatePacket 中添加
RTC_LOG(LS_WARNING) << "[Converge-DEBUG-MAP] Extension map has "
                    << rtp_header_extension_map_.GetTotalLengthInBytes()
                    << " bytes, MultiPath registered: "
                    << rtp_header_extension_map_.IsRegistered(kRtpExtensionMultiPath);
```

---

## 📊 常见问题

### Q: 为什么 SDP 中有扩展，但 RTP 包中没有？

**A**: SDP 只是**协商**，真正使用需要：
1. SDP 协商（✅ 已完成）
2. 注册到 `rtp_header_extension_map_`（❌ 缺失）
3. 在 RTP 包创建时设置（✅ 代码已添加）

### Q: ReserveExtension 有什么作用？

**A**: `ReserveExtension` 会预分配头部空间，但如果扩展未在 map 中注册，它是 no-op（什么都不做）。

### Q: 为什么其他扩展（如 TransportSequenceNumber）能工作？

**A**: 因为它们在**多个地方**被注册：
- 默认扩展列表
- MediaEngine 配置
- RTP sender 初始化时

---

## ⏭️ 下一步

### 立即执行
1. **编译**: `ninja -C out/Debug`
2. **完全重装应用**
3. **测试并查看日志**
4. **报告结果**

### 根据结果
- ✅ **如果成功**: 继续模块一的 RTCP 部分
- ⚠️ **如果失败**: 使用备选方案 A（强制注册）

---

## 📝 参考

- SDP 协商位置: `media/engine/webrtc_video_engine.cc:878`
- 扩展支持检查: `api/rtp_parameters.cc:179`
- RTP 包创建: `modules/rtp_rtcp/source/rtp_sender.cc:520`
- 扩展设置: `modules/rtp_rtcp/source/rtp_sender_video.cc:392`

