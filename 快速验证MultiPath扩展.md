# 快速验证 MultiPath 扩展 - 临时方案

## 问题

看不到日志的原因：MultiPath 扩展未在 SDP 中协商，导致：
- `packet->IsRegistered<MultiPathExtension>()` 返回 `false`
- 扩展不会被写入/解析
- 看不到日志

## 🚀 快速验证方案（临时）

### 方案：强制启用扩展（绕过注册检查）

**修改发送端**：强制写入扩展，即使未注册

```cpp
// rtp_sender_video.cc - AddRtpHeaderExtensions 函数中

// 原代码：
if (packet->IsRegistered<MultiPathExtension>()) {
  // ... 写入扩展
}

// 临时修改为（强制写入）：
// Converge: 临时方案 - 强制写入 MultiPath 扩展用于测试
{
  MultiPathExtensionData mp_data;
  mp_data.path_id = current_path_id_;
  mp_data.mp_sequence_number = mp_sequence_number_++;
  
  // ... 其他代码
  
  // 强制设置扩展（即使未注册）
  // 注意：这只是临时验证方案！
  if (!packet->IsRegistered<MultiPathExtension>()) {
    // 手动注册扩展 ID（使用一个未被占用的ID，例如 13）
    packet->IdentifyExtensions(RtpHeaderExtensionMap::kMinId);  // 临时
  }
  packet->SetExtension<MultiPathExtension>(mp_data);
  
  RTC_LOG(LS_INFO) << "[Converge-SEND-FORCE] ...";
}
```

## ⚠️ 重要提示

这个方案**仅用于快速验证日志是否能正常输出**，不是最终方案！

原因：
- 扩展 ID 可能冲突
- 接收端仍然无法解析（因为不知道扩展格式）
- 违反了 RTP 标准

## ✅ 正确的完整方案

我建议采用以下正确方案：

### 1. 找到默认扩展配置文件

需要修改的文件可能是：
- `pc/media_session.cc` - SDP 协商时的默认扩展
- `pc/channel_manager.cc` - 媒体通道配置
- 或者在 PeerConnection 创建时的配置

### 2. 在 WebRTC 配置中默认启用

建议位置：`pc/peer_connection.cc` 或 `pc/media_session.cc`

添加类似：
```cpp
// 在默认视频扩展列表中添加
extensions.emplace_back(RtpExtension::kMultiPathUri, kMultiPathExtensionId);
```

## 📋 下一步行动

**选择一：快速验证（不推荐但可以快速看到效果）**
1. 临时修改发送端强制写入
2. 查看日志验证功能
3. 然后回退代码

**选择二：正确实现（推荐）**
1. 我帮您找到默认扩展配置位置
2. 添加 MultiPath 到默认扩展列表
3. 重新编译测试

您想采用哪种方案？或者我可以继续搜索正确的配置位置。

