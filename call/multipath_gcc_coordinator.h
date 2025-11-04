#ifndef CALL_MULTIPATH_GCC_COORDINATOR_H_
#define CALL_MULTIPATH_GCC_COORDINATOR_H_

#include <cstdint>
#include <map>
#include <memory>
#include <optional>

#include "api/environment/environment.h"
#include "api/transport/network_control.h"
#include "api/units/data_rate.h"
#include "api/units/time_delta.h"
#include "api/units/timestamp.h"
#include "modules/congestion_controller/goog_cc/goog_cc_network_control.h"

namespace webrtc {

class MultipathManager;

// Converge 多路径 GCC 协调器
// 为每条路径运行独立的 GCC 实例，计算各路径的发送速率 S_i
class MultipathGccCoordinator {
 public:
  explicit MultipathGccCoordinator(const Environment& env,
                                    MultipathManager* multipath_manager);
  ~MultipathGccCoordinator();

  // 为新路径创建 GCC 实例
  void AddPath(uint8_t path_id);
  
  // 移除路径的 GCC 实例
  void RemovePath(uint8_t path_id);
  
  // 处理路径的传输层反馈（来自 RTCP RR）
  // feedback: 包含丢包、延迟等信息
  void OnTransportPacketsFeedback(uint8_t path_id,
                                   const TransportPacketsFeedback& feedback);
  
  // 获取路径的当前估计速率
  DataRate GetPathRate(uint8_t path_id) const;
  
  // 获取所有活跃路径的总速率
  DataRate GetTotalRate() const;
  
  // 更新路径的目标速率约束
  void UpdatePathConstraints(uint8_t path_id,
                              const TargetRateConstraints& constraints);

  // Converge: 记录 transport_seq 到 PathID 的映射
  void RecordTransportSeqForPath(uint16_t transport_seq, uint8_t path_id);
  
  // Converge: 查询 transport_seq 对应的 PathID
  // 返回 std::nullopt 如果未找到
  std::optional<uint8_t> GetPathIdForTransportSeq(uint16_t transport_seq) const;

  // Converge: 获取当前可用路径数量（用于动态路径选择）
  int GetAvailablePathCount() const;

  // Converge QoE: 接收来自接收端的 QoE 反馈（α, FCD）
  void OnQoeFeedback(uint8_t path_id, int8_t alpha, uint16_t fcd_ms);

  // Converge QoE: 路径状态管理
  void DisablePath(uint8_t path_id);   // 禁用路径
  void EnablePath(uint8_t path_id);    // 启用路径
  bool IsPathDisabled(uint8_t path_id) const;  // 检查路径是否被禁用
  void CheckPathReenabling();          // 检查并重新启用满足条件的路径

  // Converge: 根据 Algorithm 1 计算快路径（completion time 最小的路径）
  // cpt_i = (N * k / rate_i) + (rtt_i / 2)
  // N: 待发送的包数量（如果为 0 则使用默认估算值 20）
  // k: RTP 包大小（字节，如果为 0 则使用默认值 1200）
  uint8_t GetFastPath(int N = 0, int k = 0) const;
  
  // Converge: 获取慢路径（completion time 最大的路径）
  uint8_t GetSlowPath(int N = 0, int k = 0) const;
  
  // Converge: 获取指定路径的 RTT
  TimeDelta GetPathRtt(uint8_t path_id) const;

  // Converge: 计算每条路径的包分配数量 P_i
  // P_i = (S_i / Σ S_j) × N
  // 返回 map<path_id, packet_count>
  std::map<uint8_t, int> GetPathPacketAllocation(int total_packets);

 private:
  // Converge QoE: 路径状态
  enum class PathState {
    kActive,      // 活跃状态：正常发送数据
    kDisabled,    // 禁用状态：P=0，只发送探测包
    kProbing      // 探测状态：发送探测包中
  };

  // GCC 实例信息
  struct GccInstance {
    std::unique_ptr<GoogCcNetworkController> controller;
    DataRate current_rate = DataRate::Zero();
    Timestamp last_update_time = Timestamp::MinusInfinity();
    TimeDelta rtt = TimeDelta::Zero();  // 路径的 RTT
    bool is_active = true;
    
    // Converge QoE: 路径状态管理
    PathState state = PathState::kActive;
    Timestamp disable_time = Timestamp::MinusInfinity();  // 禁用时间
    int probing_packet_count = 0;  // 已发送的探测包数量
  };

  // Converge QoE: 路径反馈数据
  struct PathFeedback {
    int8_t alpha = 0;           // α 值：正值表示早到，负值表示迟到
    uint16_t fcd_ms = 0;        // FCD (Frame Construction Delay) 毫秒
    Timestamp last_feedback_time = Timestamp::MinusInfinity();  // 最后一次反馈时间
  };

  const Environment env_;
  MultipathManager* const multipath_manager_;
  
  // path_id -> GCC 实例
  std::map<uint8_t, GccInstance> gcc_instances_;
  
  // Converge QoE: path_id -> 反馈数据
  std::map<uint8_t, PathFeedback> path_feedback_;
  
  // Converge: transport_seq -> PathID 映射表
  // 使用环形缓冲区，最多保存最近 10000 个映射（覆盖约 60 秒的数据）
  mutable std::map<uint16_t, uint8_t> transport_seq_to_path_;
  mutable size_t mapping_counter_ = 0;
  static constexpr size_t kMaxMappingSize = 10000;
  
  // 创建 GCC 实例的默认配置
  NetworkControllerConfig CreateDefaultConfig();
  GoogCcConfig CreateDefaultGoogCcConfig();
  
  // 从 NetworkControlUpdate 提取速率信息
  void ExtractRateFromUpdate(uint8_t path_id,
                              const NetworkControlUpdate& update);
};

}  // namespace webrtc

#endif  // CALL_MULTIPATH_GCC_COORDINATOR_H_

