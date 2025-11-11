### ACT 扩展引发卡顿问题的原因与修复

本文档记录在启用 Absolute Capture Time（ACT）RTP 扩展后，接收端出现“画面卡住”的问题根因、排查过程、修复方案与最佳实践。


#### 背景
- 为实现端到端（D2D）延迟：render_time - capture_time，需要在接收端获取每帧的捕获时间。
- 按计划在接收端通过 `AbsoluteCaptureTimeExtension` 从 RTP 包头扩展读取捕获时间（ACT），并将其存储用于 D2D 计算。
- 启用 ACT（最初为 SendRecv，后改 RecvOnly）后，出现通话“卡住/冻结”。完全禁用接收端 ACT 解析后即恢复，表明卡顿与接收端解析路径相关。


#### 现象
- 启用 ACT 后，通话很快停止输出新画面（无崩溃日志），应用仍在线。
- 禁用接收端 ACT 解析后恢复正常；重新启用后再次卡住。
- 日志在首次打印 ACT 提取后停止推进（如 `count=1`），显示线程被阻塞而非偶发性能抖动。


#### 根因
根因是接收端在 `IncomingPacket()` 内部发生自锁式死锁（re-entrant deadlock）：
- `IncomingPacket()` 获取 `lock_` 后，曾在持锁状态下直接或间接调用了会再次获取同一把 `lock_` 的方法（`SetFrameCaptureTime()`）。
- 由于 `SetFrameCaptureTime()` 内部也使用 `MutexLock lock(&lock_)`，同线程重复加锁导致阻塞，进而“卡住”。

注：期间还排除了其他干扰因素（如 SDP 扩展ID冲突、日志过量、NTP 转换计算量等），最终确认死锁为主因。


#### 复现条件（典型路径）
1) 启用 ACT 扩展并在 `IncomingPacket()` 中解析 ACT；
2) 在持有 `lock_` 的代码路径中，调用会再次加锁的函数（如 `SetFrameCaptureTime()`）；
3) 在高帧率/高包率下极易稳定复现卡死。


#### 修复方案
1) 彻底避免持锁调用再次加锁的函数（解耦时序）：
   - 将 `IncomingPacket()` 中需要 `lock_` 的逻辑包裹在内层作用域，确保作用域结束后释放 `lock_`；
   - 将 `SetFrameCaptureTime()` 的调用延后到锁释放之后执行（使用局部变量暂存 `rtp_timestamp` 与换算后的本地毫秒时间）。

2) 强化解析路径的健壮性与轻量化：
   - 在解析前先 `HasExtension<AbsoluteCaptureTimeExtension>()` 再 `GetExtension`，避免不必要工作；
   - 缓存 `Clock::GetRealTimeClock()` 指针，减少重复获取；
   - 校验 `absolute_capture_timestamp != 0`，并对转换后的本地时间做“合理性检查”（与当前本地时间的差值阈值，例如 60s）；
   - 对日志限频（每N帧或每若干秒），防止 I/O 压力；
   - 使用 `insert_or_assign` 替代 `operator[]`，避免 `webrtc::Timestamp` 默认构造被误用导致编译问题；
   - 对存储 map 的清理采用低频、限次扫描，设置“紧急”清理阈值，避免内存膨胀。

3) 非功能性辅助优化（便于观测与定位）：
   - 增加 `[Augur-ACT-Perf]` 性能日志（调用次数、map 大小、清理行为）；
   - D2D 计算时若当前反馈选择的帧尚未渲染，则尝试回退到最近“既有 capture 又有 render”的帧，确保能看到 D2D 日志（不改变匹配原则：严格以同一 RTP timestamp 匹配）。


#### 关键改动位置（文件）
- `modules/remote_bitrate_estimator/remote_estimator_proxy.cc`
  - `IncomingPacket(...)`：
    - 将涉及 `lock_` 的主体放入内层作用域，结束后再执行 `SetFrameCaptureTime(...)`；
    - ACT 解析加入 `HasExtension` 预检查、时钟缓存、数据校验与日志限频；
  - `SetFrameCaptureTime(...)` / `SetFrameRenderTime(...)`：
    - 使用 `insert_or_assign`；
    - 限频日志、定期/紧急清理机制；
  - D2D 输出路径：
    - 当反馈选中帧未就绪时，尝试使用最近已渲染且有捕获时间的帧进行 D2D 统计输出（仅用于观测，不改变精确匹配的计算逻辑）。


#### 验证
- 重新启用 ACT 解析后，卡顿消失；
- `[Augur-ACT]` 与 `[Augur-ACT-Perf]` 日志稳定推进；
- 可持续输出 D2D 延迟（render - capture）；
- 网络延迟日志与 D2D 延迟数值合理（D2D 明显大于网络延迟，符合包含端侧缓冲/解码/渲染等环节的预期）。


#### 最佳实践与防回归建议
- 原则：在任何持锁上下文，避免调用任何会再次尝试获取同一把锁的函数；如需跨层调用，使用“解锁后延后执行”的方式传递必要数据。
- 解析/打点路径必须轻量：加入存在性检查、日志限频、数据校验与资源清理上限。
- 时间基换算建议优先基于 RTCP SR/解码器维护的 `ntp_offset_`，避免系统时钟误差带来的长期偏移。
- 建议保留可开关的“安全模式”与“详细日志模式”，用于快速 A/B 验证与线上定位。


#### 结论
此次卡顿由接收端 ACT 解析路径中的自锁式死锁引发。通过在 `IncomingPacket()` 中释放锁后再调用 `SetFrameCaptureTime()`、并对解析路径进行一系列健壮性与性能优化，问题得到彻底解决。上述实践可作为后续新增扩展/统计打点的通用安全指引。*** End Patch*** }``` ***!


