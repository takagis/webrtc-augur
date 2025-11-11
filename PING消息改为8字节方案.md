# PING 消息改为 8 字节方案

## 当前格式（16 字节）

```
+------------------+------------------+--------+--------+------------------+
| Type (2 bytes)   | Length (2 bytes) | LinkType| Seq  | Timestamp (8)    |
|                  |                  | (1 byte)| (3)  |                  |
+------------------+------------------+--------+--------+------------------+
| 0x0001           | 0x0010 (16)      | 0x01/0x02| 24bit| microseconds    |
+------------------+------------------+--------+--------+------------------+
```

## 新格式（8 字节）- 方案

### 方案 1：精简版（推荐）

```
+--------+--------+------------------+----------------------------------+
| Magic  |LinkType| Sequence (2)     | Timestamp (4 bytes, ms)          |
| (1 byte)|(1 byte)|                  |                                  |
+--------+--------+------------------+----------------------------------+
| 0x01   | 0x01/02| 16-bit           | 32-bit relative timestamp       |
+--------+--------+------------------+----------------------------------+
```

**字段说明**：
- **Magic (1 byte)**: `0x01` - 消息类型标识（简化版）
- **LinkType (1 byte)**: `0x01`=WiFi, `0x02`=Cellular
- **Sequence (2 bytes)**: 16 位序列号（0-65535，足够使用）
- **Timestamp (4 bytes)**: 32 位相对时间戳（毫秒精度）
  - 从会话开始时间或某个基准时间开始计算
  - 范围：约 49 天（2^32 毫秒）

**总长度：1 + 1 + 2 + 4 = 8 字节** ✅

### 方案 2：保留 Magic 标识（2 字节）

```
+------------------+--------+------------------+------------------------+
| Magic (2 bytes)  |LinkType| Sequence (2)     | Timestamp (3 bytes)    |
+------------------+--------+------------------+------------------------+
| 0x0001           | 0x01/02| 16-bit           | 24-bit relative (ms)  |
+------------------+--------+------------------+------------------------+
```

**总长度：2 + 1 + 2 + 3 = 8 字节** ✅

**缺点**：时间戳只有 24 位，范围约 4.7 小时，可能不够用。

## 推荐方案 1 的原因

1. **时间戳精度足够**：32 位毫秒时间戳，范围约 49 天
2. **序列号足够**：16 位序列号（65535），对于周期性 PING（50ms 间隔）足够
3. **识别简单**：Magic 字节 0x01 足够识别（如果担心冲突，可以用更特殊的值如 0xA1）

## 修改点清单

### 1. 修改常量定义

**文件**: `p2p/base/dual_link_state_manager.h`

```cpp
// 修改前
static constexpr uint16_t kPingMessageType = 0x0001;
static constexpr uint16_t kPingMessageSize = 16;

// 修改后
static constexpr uint8_t kPingMessageMagic = 0x01;  // 或 0xA1 更特殊
static constexpr uint16_t kPingMessageSize = 8;
```

### 2. 修改 CreatePingMessage()

**文件**: `p2p/base/dual_link_state_manager.cc`

需要：
- 使用相对时间戳（从基准时间开始）
- 序列号改为 16 位
- 时间戳改为 32 位毫秒

### 3. 修改 ParsePingMessage()

**文件**: `p2p/base/dual_link_state_manager.cc`

需要：
- 读取 Magic 字节（1 字节）
- 读取 LinkType（1 字节）
- 读取 Sequence（2 字节）
- 读取 Timestamp（4 字节）
- 将相对时间戳转换为绝对时间戳

### 4. 修改 IsPingMessage()

**文件**: `p2p/base/dual_link_state_manager.cc`

需要：
- 检查第一个字节是否为 Magic 值
- 检查长度是否为 8 字节

### 5. 添加时间戳基准管理

需要维护一个基准时间，用于相对时间戳的转换。

## 修改难度评估

### ✅ 容易修改的部分

1. **常量定义**：简单，只需改几个数字
2. **消息创建**：中等，需要处理相对时间戳
3. **消息解析**：中等，需要处理相对时间戳转换
4. **消息识别**：简单，只需检查第一个字节

### ⚠️ 需要注意的问题

1. **时间戳基准**：
   - 需要确定基准时间（会话开始时间？）
   - 需要处理时间戳回绕（49 天后）
   - 需要同步发送端和接收端的时间基准

2. **序列号回绕**：
   - 16 位序列号在 65535 后会回绕
   - 需要处理回绕逻辑（但 50ms 间隔下，65535 个序列号可用约 54 分钟）

3. **向后兼容**：
   - 如果已有部署，需要考虑兼容性
   - 可以通过 Magic 值区分新旧格式

## 实现建议

### 时间戳处理方案

**方案 A：使用会话开始时间作为基准**

```cpp
class DualLinkStateManager {
  int64_t session_start_time_ms_;  // 会话开始时间（毫秒）
  
  // 在构造函数或 StartPeriodicPing() 时初始化
  session_start_time_ms_ = rtc::TimeMillis();
  
  // 创建消息时使用相对时间戳
  int32_t relative_timestamp_ms = 
      static_cast<int32_t>(rtc::TimeMillis() - session_start_time_ms_);
  
  // 解析时转换为绝对时间戳
  int64_t absolute_timestamp_ms = 
      session_start_time_ms_ + relative_timestamp_ms;
};
```

**方案 B：使用固定基准时间（如 2024-01-01）**

```cpp
static constexpr int64_t kPingTimestampBase = 1704067200000;  // 2024-01-01 00:00:00 UTC

int32_t relative_timestamp_ms = 
    static_cast<int32_t>(rtc::TimeMillis() - kPingTimestampBase);
```

**推荐方案 A**，因为：
- 避免时间戳过大
- 减少回绕问题
- 更灵活

## 修改步骤

1. ✅ 修改常量定义（`kPingMessageSize = 8`）
2. ✅ 修改 `CreatePingMessage()` - 使用 8 字节格式
3. ✅ 修改 `ParsePingMessage()` - 解析 8 字节格式
4. ✅ 修改 `IsPingMessage()` - 检查 8 字节格式
5. ✅ 添加时间戳基准管理
6. ✅ 更新文档
7. ✅ 测试验证

## 风险评估

- **低风险**：格式修改本身
- **中风险**：时间戳处理（需要仔细测试）
- **低风险**：序列号回绕（16 位足够）

## 总结

**修改难度：中等** ⭐⭐⭐

- 代码修改量：约 100-150 行
- 主要工作量：时间戳处理逻辑
- 测试工作量：需要验证时间戳转换正确性

**建议**：如果论文明确要求 8 字节，建议修改。如果只是建议，当前 16 字节也足够小，可以保持。

