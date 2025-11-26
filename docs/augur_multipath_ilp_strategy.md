# Augur 多路径 ILP 策略实现方案

本文档给出如何在现有 Augur 实现基础上，落地论文中基于 ILP 的备份路径（蜂窝）利用策略。目标是：

- 利用 U1/U2 状态概率模型 \(\hat M_1, \hat M_2\)；
- 利用蜂窝 RTT 分布估计 \(P_{backup}(S_i)\)；
- 在给定蜂窝使用预算 \(\delta\) 的前提下，得到一个**简单的阈值策略**，用于：
  - U1：决定哪些在途帧可以重传到蜂窝；
  - U2：决定何时从 Wi-Fi 切主路径到蜂窝。

---

## 1. 记号与目标回顾

### 1.1 状态空间

- 状态空间 \(U = \{S_1, S_2, \dots, S_{40}\}\)：
  - 每个状态对应一个 in-flight 时间区间，宽度为 50ms：
    - \(S_1: [0,50)\)ms, \(S_2: [50,100)\)ms, …, \(S_{40}: [1950,2000)\)ms。
- 对 U1（单帧 in-flight）和 U2（最早未确认帧 in-flight）各自维护一份状态模型：
  - \(\hat M_1\) 用于重传决策；
  - \(\hat M_2\) 用于主路径切换决策。

### 1.2 状态概率模型

对每个状态 \(S_i\)：

- \(P(S_i)\)：状态出现概率；
- \(P(stall \mid S_i)\)：在状态 \(S_i\) 条件下发生 stall 的概率。

这两项已经由当前 [AugurLatencyStats](cci:2://file:///data/ch/rtc/augur/webrtc_android/src/modules/remote_bitrate_estimator/augur_latency_stats.h:25:0-159:1) 在 5 分钟滑动窗口内统计并打印日志：
- `prob_state` ≈ \(P(S_i)\)  
- `prob_stall_given_state` ≈ \(P(stall \mid S_i)\)

### 1.3 蜂窝备份路径能力模型

论文 Eqn. (8) 定义：

\[
P_{backup}(S_i) = P\left(RTT_{cell} \le T_{thresh} - S_i\right)
\]

- \(RTT_{cell}\)：蜂窝路径 RTT；
- \(T_{thresh}\)：端到端延迟阈值。论文中采用 \(T_{thresh}=200\)ms，因为超过 200ms 的帧延迟大概率导致 stall。

在实现中，\(S_i\) 可以用该档位的“代表 in-flight 时间”近似（例如区间中心）。

### 1.4 ILP 目标和约束（论文 Eqn. (7)）

ILP 的形式为：

\[
\text{Maximize } \sum_{S_i \in U} P(stall \mid S_i)\, P(S_i)\, P_{backup}(S_i)\, x_i
\]

\[
\text{Subject to } \sum_{S_i \in U} P(S_i)\, x_i \le \delta \sum_{S_i \in U} P(stall \mid S_i)\, P(S_i)
\]

其中：

- \(x_i \in \{0,1\}\)：在状态 \(S_i\) 是否使用蜂窝路径；
- 目标：最大化“被备份路径覆盖到的延迟帧（stall）的比例”（T1）；
- 约束：限制蜂窝使用量不超过 stall 量的某个比例 \(\delta\)（T2）。

论文指出，在我们这种一维状态空间 + RTT-based 能力模型下，这个 ILP 可以简化为**在状态空间上找一个阈值**的问题。

---

## 2. 从状态模型到 ILP 系数的构造

### 2.1 从 [AugurLatencyStats](cci:2://file:///data/ch/rtc/augur/webrtc_android/src/modules/remote_bitrate_estimator/augur_latency_stats.h:25:0-159:1) 获取 \(\hat M_1, \hat M_2\)

在 [AugurLatencyStats](cci:2://file:///data/ch/rtc/augur/webrtc_android/src/modules/remote_bitrate_estimator/augur_latency_stats.h:25:0-159:1) 中，我们已经对 U1 和 U2 分别计算了：

```cpp
struct StateStats {
  int64_t total_count;            // count(S_i)
  int64_t stall_count;            // stall_count(S_i)
  double prob_state;              // P(S_i)
  double prob_stall_given_state;  // P(stall | S_i)
  double prob_stall_overall;      // P(stall) overall
};
```_
可新增接口（示意）：

cpp
// 返回 40 维 U1 状态模型
std::vector<StateStats> GetU1StateModel();

// 返回 40 维 U2 状态模型
std::vector<StateStats> GetU2StateModel();
multipath agent 周期性（例如每 10 秒）调用这些接口，拿到当前估计的 (\hat M_1, \hat M_2)。

2.2 估计蜂窝 RTT CDF
在蜂窝路径发送端，维护一个 RTT 统计模块，记录最近 5 分钟（或最近 N 个）的 RTT 样本。实现示例：

维护一个环形缓冲区 std::deque<double> rtts_ms;
每次 RTT 更新：
把新样本 push_back；
若长度超过上限（如 1000），pop_front。
为了快速近似 CDF，可将 RTT 按桶聚合，例如 10ms 为粒度：

hist[k] 统计落在 ([10k, 10(k+1)))ms 的 RTT 个数；
预先计算累积分布 cdf[k] = (Σ_{j ≤ k} hist[j]) / total_samples。_
暴露接口：

cpp
double P_RTT_leq(double t_ms) {
  if (t_ms <= 0) return 0.0;
  if (no_samples) return 0.0; // 或者返回一个保守值
  int k = floor(t_ms / bucket_ms);
  k = clamp(k, 0, max_bucket_index);
  return cdf[k];
}
2.3 对每个状态 (S_i) 计算 ILP 用到的三项
记状态索引 (i = 0 .. 39)，对应 (S_{i+1})，区间：_

([i \cdot 50, (i+1) \cdot 50))ms
可以用档位中心近似状态 in-flight 时间：
(t_i = i \cdot 50 + 25)ms](cascade:incomplete-link)
对每个 (i) 计算：

(a_i = P(S_i))：
即 prob_state；
(b_i = P(stall \mid S_i))：
即 prob_stall_given_state；
(c_i = P_{backup}(S_i))：
若 (T_{thresh} - t_i \le 0)，则 (c_i = 0)；
否则 [ c_i = P\left(RTT_{cell} \le T_{thresh} - t_i\right) = P_RTT_leq(T_{thresh} - t_i) ]_
再计算总 stall 概率：

[ P_{\text{stall,total}} = \sum_i b_i a_i ]_

蜂窝使用上限：

[ \text{usage_limit} = \delta \cdot P_{\text{stall,total}} ]_

其中 (\delta) 是配置参数（例如 0.1、0.2），表示允许蜂窝使用量不超过 stall 总量的一定比例。

3. 将 ILP 简化为阈值搜索
3.1 阈值形式的策略假设
为了使策略简单可实现，采用阈值形式策略：

对于某个阈值 (k)：
当状态索引 (i \ge k) 时使用蜂窝；(i < k) 时使用 Wi-Fi： [ x_i = \begin{cases} 1, & i \ge k \ 0, & i < k \end{cases} ]
这样 ILP 搜索空间从 (2^{40}) 种组合简化为仅 40 种阈值。

3.2 对每个阈值 (k) 计算“使用量”和“收益”
记：

使用量（蜂窝开销）： [ U(k) = \sum_{i \ge k} a_i ]
覆盖收益（覆盖到的延迟帧）： [ V(k) = \sum_{i \ge k} b_i a_i c_i ]
ILP 约束与目标变为：

约束：( U(k) \le \text{usage_limit} )
目标：最大化 ( V(k) )
3.3 线性时间求解过程
实现时可以从最高状态往低扫一遍做后缀和：

cpp
struct ThresholdCandidate {
  int k;            // 阈值状态索引
  double usage;     // U(k)
  double gain;      // V(k)
};

double P_stall_total = 0;
for (int i = 0; i < 40; ++i) {
  P_stall_total += b[i] * a[i];
}
double usage_limit = delta * P_stall_total;

double cum_usage = 0.0;
double cum_gain = 0.0;
std::vector<ThresholdCandidate> candidates;

for (int i = 39; i >= 0; --i) {
  cum_usage += a[i];
  cum_gain  += b[i] * a[i] * c[i];
  candidates.push_back({i, cum_usage, cum_gain});
}

// 找到满足 usage <= usage_limit 中 gain 最大的 k*
int best_k = 39;
double best_gain = -1.0;
for (const auto& cand : candidates) {
  if (cand.usage <= usage_limit && cand.gain > best_gain) {
    best_gain = cand.gain;
    best_k = cand.k;
  }
}
得到的 best_k 就是当前最优策略的状态阈值索引。
在日志中可以打印：

text
[Augur-Policy] U2 threshold: S{best_k+1}, usage=..., gain=..., delta=...
4. 策略更新与实际应用
4.1 策略更新周期
multipath agent 周期性（例如每 10 秒或 30 秒）执行：

从 
AugurLatencyStats
 获取最新的 U1 / U2 状态模型；
从蜂窝 RTT 模块获取最新 CDF，计算 (P_{backup}(S_i))；
分别对 U1 / U2 执行一遍阈值搜索，得到：
k1*：用于 U1 重传；
k2*：用于 U2 主路径切换；
将阈值缓存在 multipath agent 内，并打 debug 日志。_
4.2 在 U1 上应用阈值（重传策略）
当 multipath agent 考虑是否将某个在途帧重传到蜂窝时：

计算该帧当前的 U1 in-flight 时间： [ d_{U1} = \text{now} - \text{send_time(frame)} ]
映射到 U1 状态索引 i：
cpp
int i = clamp(static_cast<int>(d_U1_ms / 50), 0, 39);
判断：
若 i >= k1* 且 P_backup(S_i) > 0，则允许在蜂窝上重传；
否则仅在 Wi-Fi 上等待 / 重传。
这样保证：

优先用蜂窝去“盖住”那些已经在 Wi-Fi 上飞了很久、stall 风险高的帧；
同时通过 delta 控制整体蜂窝使用量不超过预算。
4.3 在 U2 上应用阈值（主路径切换策略）
multipath agent 周期性获取当前 U2 状态（最早未确认帧 in-flight 时间）：

利用 
AugurLatencyStats::ProcessPeriodic()
 中 U2 的 in-flight 时间：
或额外暴露一个 GetCurrentU2InFlightMs() 接口；
映射到 U2 状态索引 j：
cpp
int j = clamp(static_cast<int>(d_U2_ms / 50), 0, 39);
判断是否触发主路径切换：
若 j >= k2* 且 P_backup(S_j) > 0，则将主路径从 Wi-Fi 切到蜂窝；
若 j < k2* 或长期 P_backup 很小（蜂窝能力不足），则保持 Wi-Fi 为主。
通过这种方式：

当 Wi-Fi U2 状态“偏高”（在高 S 处停留时间变多），说明 Wi-Fi 路径能力退化，ILP 推导出的阈值会引导我们更早切到蜂窝；
当蜂窝 RTT 变差（(P_{backup}(S_i)) 降低）时，阈值会自动向更高状态移动，减少蜂窝使用。_
5. 增量实现建议
为了降低改动风险，可以按以下步骤迭代实现：

统计与接口层：
在 
AugurLatencyStats
 暴露 U1/U2 状态模型的 getter；
实现蜂窝 RTT CDF 模块和 P_RTT_leq(t_ms) 接口。
策略计算（仅日志）：
在 multipath agent 中实现阈值搜索逻辑；
周期性计算 k1* / k2*，暂时只打日志，不影响实际发送。
灰度启用策略：
先只在某个实验 flag 下，对 U2 采用 k2* 阈值控制主路径切换；
验证 U2 状态分布和切换行为是否符合预期；
再逐步在 U1 上启用基于 k1* 的蜂窝重传策略。
调参与验证：
调整 (\delta)（蜂窝预算）；
观察：
stall 分布；
蜂窝流量占比；
D2D 延迟尾部（如 P95/P99）是否改善。
6. 总结
我们利用 
AugurLatencyStats
 已有的 U1/U2 状态模型 (\hat M_1, \hat M_2)；
结合蜂窝 RTT 分布，构造 (P_{backup}(S_i))；
将论文的 ILP 问题简化成“在离散状态空间上寻找一个阈值”的线性时间算法；
最终得到两个简单可实现的策略：
U1：以 U1 状态为输入的重传阈值；
U2：以 U2 状态为输入的主路径切换阈值。_