# Augur 延迟统计模块验证指南

## 验证改动是否生效

### 1. 接收端 Stall 标记验证

**检查日志：**
```bash
# 查看 stall 标记是否被设置（当 D2D 延迟 > 1200ms 时）
adb logcat | grep "Frame marked as stall"

# 预期输出示例：
# [Augur] Frame marked as stall: frame_id=1234567890, d2d_delay_ms=1500, threshold_ms=1200
```

**检查帧反馈扩展：**
```bash
# 查看帧反馈扩展设置日志
adb logcat | grep "Set frame feedback extension"

# 预期输出示例：
# [Augur] Set frame feedback extension: frame_id=1234567890 (RTP timestamp), stall_flag=1, network_delay_ms=50
```

### 2. 发送端 U1 统计验证

**检查 ACK 处理日志：**
```bash
# 查看是否收到带 stall_flag 的反馈（发送端）
adb logcat | grep "Received frame feedback via TCC"

# 预期输出示例（如果启用了详细日志）：
# [Augur] Received frame feedback via TCC: frame_id=1234567890 (RTP timestamp), stall_flag=1
```

**注意：** 默认情况下这个日志是 `LS_VERBOSE` 级别，可能不会显示。如果需要查看，可以临时改为 `LS_INFO`。

### 3. 发送端 U2 统计验证

**检查帧发送记录：**
- U2 统计依赖于未确认帧队列
- 帧发送时会在 `NotifyBweOfPacedSentPacket` 中记录
- 可以通过统计日志间接验证（见下方）

### 4. 统计模块输出验证（最重要）

**检查统计日志输出（每 10 秒）：**
```bash
# 查看延迟统计输出
adb logcat | grep "Augur-LatencyStats"

# 预期输出示例（运行一段时间后）：
# [Augur-LatencyStats] === Statistics (5min window) ===
# [Augur-LatencyStats] U1 data points: 150, U2 data points: 300, Unconfirmed frames: 5
# [Augur-LatencyStats] Top-5 states by stall contribution:
# [Augur-LatencyStats]   S15 [700-750ms): P(S)=0.1250, P(stall|S)=0.0500, P(stall_i)=0.2000 (count=20, stalls=1)
# [Augur-LatencyStats]   S20 [950-1000ms): P(S)=0.0800, P(stall|S)=0.2500, P(stall_i)=0.4000 (count=12, stalls=3)
# ...
```

**关键指标：**
- `U1 data points`: 应该 > 0（表示有 ACK 到达并记录了 U1）
- `U2 data points`: 应该 > 0（表示定期采样了 U2）
- `Unconfirmed frames`: 当前未确认的帧数量
- `Top-N states`: 显示按 stall 贡献排序的前 N 个状态

### 5. 完整验证流程

#### 步骤 1: 启动应用并建立连接
```bash
# 启动应用，建立 WebRTC 连接
# 确保视频流正常传输
```

#### 步骤 2: 观察初始日志（前 10 秒）
```bash
# 查看是否有帧发送和 ACK 处理
adb logcat | grep -E "Augur|Frame marked as stall"
```

#### 步骤 3: 等待统计输出（10 秒后）
```bash
# 每 10 秒会输出一次统计信息
adb logcat | grep "Augur-LatencyStats"
```

#### 步骤 4: 验证数据收集（运行 1-2 分钟）
```bash
# 应该看到：
# 1. U1 data points 逐渐增加（每收到一个 ACK 增加 1）
# 2. U2 data points 逐渐增加（每 50ms 采样一次，约每 10 秒增加 200 个）
# 3. 如果有 stall，会看到 Top-N states 输出
```

### 6. 验证检查清单

- [ ] **接收端 stall 标记**：当 D2D 延迟 > 1200ms 时，看到 "Frame marked as stall" 日志
- [ ] **帧反馈扩展**：看到 "Set frame feedback extension" 日志，且 `stall_flag` 值正确
- [ ] **U1 数据收集**：统计日志中 `U1 data points` > 0
- [ ] **U2 数据收集**：统计日志中 `U2 data points` > 0
- [ ] **定期统计输出**：每 10 秒看到一次 `[Augur-LatencyStats]` 日志
- [ ] **状态统计**：如果有 stall 事件，看到 Top-N states 输出
- [ ] **数据增长**：运行一段时间后，数据点数量应该持续增长

### 7. 常见问题排查

#### 问题 1: 没有看到统计日志
**可能原因：**
- 统计模块未初始化（检查 `latency_stats_` 是否创建）
- `ProcessPeriodic` 未被调用（检查 `UpdateControllerWithTimeInterval` 是否被调用）

**排查方法：**
```bash
# 检查是否有其他 Augur 相关日志
adb logcat | grep "Augur"
```

#### 问题 2: U1 data points 始终为 0
**可能原因：**
- 没有收到 ACK（检查网络连接）
- `OnFrameAcked` 未被调用（检查 `OnTransportFeedback` 中的逻辑）

**排查方法：**
```bash
# 检查是否有 TransportFeedback 处理
adb logcat | grep "TransportFeedback"
```

#### 问题 3: U2 data points 始终为 0
**可能原因：**
- `ProcessPeriodic` 未被调用
- 没有未确认的帧（所有帧都立即被确认）

**排查方法：**
```bash
# 检查 Unconfirmed frames 数量
# 如果为 0，说明所有帧都立即被确认，U2 采样时队列为空
```

#### 问题 4: 没有看到 stall 标记
**可能原因：**
- D2D 延迟始终 < 1200ms
- D2D 延迟计算失败（检查 capture_time 和 render_time 是否都有值）

**排查方法：**
```bash
# 检查 D2D 延迟日志
adb logcat | grep "D2D delay"

# 检查是否有 capture_time 和 render_time
adb logcat | grep -E "capture_time|render_time"
```

### 8. 性能验证

**检查内存使用：**
- 数据点应该自动清理（5 分钟窗口）
- 如果运行时间很长，数据点数量应该稳定在合理范围

**检查 CPU 使用：**
- 统计计算每 10 秒执行一次，应该对性能影响很小
- 如果发现性能问题，可以增加采样间隔或减少数据点保留时间

### 9. 测试场景建议

1. **正常网络场景**：验证基本功能是否正常
2. **高延迟场景**：模拟网络延迟，验证 stall 标记是否正确设置
3. **丢包场景**：验证未确认帧队列和超时处理
4. **长时间运行**：验证 5 分钟滑动窗口和数据清理

### 10. 快速验证命令

```bash
# 一键查看所有相关日志
adb logcat | grep -E "Augur|stall|LatencyStats" | head -100

# 持续监控统计输出
adb logcat | grep "Augur-LatencyStats"

# 检查是否有错误
adb logcat | grep -i "error\|fail" | grep -i "augur"
```

## 预期行为总结

1. **启动后 10 秒内**：应该看到第一次统计输出（可能数据较少）
2. **运行 1-2 分钟后**：U1 和 U2 数据点应该明显增加
3. **如果有高延迟**：应该看到 stall 标记和对应的状态统计
4. **每 10 秒**：定期输出统计信息，包括 Top-N states（如果有 stall）

如果以上验证点都通过，说明改动已成功生效！


