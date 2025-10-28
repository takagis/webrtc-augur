#ifndef CALL_MULTIPATH_MANAGER_H_
#define CALL_MULTIPATH_MANAGER_H_

#include <cstdint>
#include <map>
#include <string>
#include <vector>
#include <memory>

namespace webrtc {

// 路径状态枚举
enum class PathState {
  PATH_ACTIVE,    // 路径活跃，正在使用
  PATH_DISABLED,  // 路径被禁用（P_i = 0）
  PATH_PROBING    // 路径处于探测状态
};

// 路径信息结构体
struct PathInfo {
  // 基础属性
  uint8_t path_id = 0;                        // 路径标识符 (0-255)
  PathState state = PathState::PATH_ACTIVE;   // 路径状态
  std::string network_interface;              // 绑定的网络接口 (WiFi/4G/etc)
  
  // 网络特性（由 RTCP 反馈更新）
  int64_t rtt_ms = 0;                         // 往返时延（毫秒）
  int64_t rate_bps = 0;                       // 实际可用速率（字节/秒）
  float loss_rate = 0.0f;                     // 丢包率 (0.0-1.0)
  int64_t jitter_us = 0;                      // 抖动（微秒）
  
  // 调度参数（由调度器使用）
  int64_t send_rate_si = 0;                   // GCC 计算的发送速率（字节/秒）
  int target_packets_pi = 0;                  // 目标数据包分配数量
  int max_packets_pmax = 0;                   // 最大允许数据包数量
  int remaining_capacity = 0;                 // 当前帧剩余容量
  
  // FEC 参数
  int fec_count = 0;                          // FEC 数据包数量
  float fec_beta = 1.0f;                      // FEC 调整系数（默认 1.0）
  int nack_count = 0;                         // NACK 请求累计数量
  
  // 统计信息
  int64_t sent_packets = 0;                   // 已发送数据包总数
  int64_t received_packets = 0;               // 已确认接收数据包数
  int64_t last_update_time_ms = 0;            // 上次更新时间
  
  // 恢复相关
  bool was_seriously_late = false;            // 是否因严重迟到被禁用
  int64_t disable_time_ms = 0;                // 禁用时间
};

// 多路径管理器类
class MultipathManager {
 public:
  MultipathManager();
  ~MultipathManager();

  // 路径注册与移除
  bool AddPath(uint8_t path_id, const std::string& network_interface);
  bool RemovePath(uint8_t path_id);
  
  // 路径状态查询
  PathInfo* GetPath(uint8_t path_id);
  std::vector<uint8_t> GetActivePaths() const;
  std::vector<uint8_t> GetDisabledPaths() const;
  std::vector<uint8_t> GetAllPaths() const;
  
  // 路径统计更新
  void UpdatePathStats(uint8_t path_id, 
                       int64_t rtt_ms,
                       float loss_rate,
                       int64_t jitter_us,
                       uint32_t highest_mp_seq);
  void UpdatePathRTT(uint8_t path_id, int64_t rtt_ms);
  void UpdatePathRate(uint8_t path_id, int64_t rate_bps);
  void UpdatePathLossRate(uint8_t path_id, float loss_rate);
  
  // 调度参数管理
  int CalculatePmax(uint8_t path_id);
  void AdjustPathAllocation(uint8_t path_id, int16_t alpha);
  void ResetFrameCapacity();
  
  // GCC 速率管理
  void SetPathSendRate(uint8_t path_id, int64_t send_rate_si);
  int64_t GetTotalSendRate() const;
  
  // 路径控制
  void DisablePath(uint8_t path_id, bool seriously_late = false);
  void EnablePath(uint8_t path_id);
  bool IsPathActive(uint8_t path_id) const;
  bool IsPathDisabled(uint8_t path_id) const;
  
  // 统计信息
  int GetActivePathCount() const;
  std::vector<PathInfo> GetAllPathInfo() const;
  
 private:
  std::map<uint8_t, PathInfo> paths_;  // 路径 ID 到路径信息的映射
  
  // 内部辅助函数
  bool IsValidPathId(uint8_t path_id) const;
  
  // P_max 计算参数
  static constexpr int kTimeWindowMs = 100;  // 时间窗口（与 RTCP 周期一致）
  static constexpr int kPacketSizeBytes = 1200;  // RTP 包平均大小
};

}  // namespace webrtc

#endif  // CALL_MULTIPATH_MANAGER_H_

