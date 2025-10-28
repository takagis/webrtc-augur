#include "call/multipath_manager.h"

#include <algorithm>
#include <cmath>
#include "rtc_base/logging.h"
#include "rtc_base/time_utils.h"

namespace webrtc {

MultipathManager::MultipathManager() = default;

MultipathManager::~MultipathManager() = default;

bool MultipathManager::AddPath(uint8_t path_id, const std::string& network_interface) {
  if (paths_.count(path_id) > 0) {
    RTC_LOG(LS_WARNING) << "[Converge] Path " << static_cast<int>(path_id) 
                        << " already exists";
    return false;
  }
  
  PathInfo path_info;
  path_info.path_id = path_id;
  path_info.network_interface = network_interface;
  path_info.state = PathState::PATH_ACTIVE;
  
  paths_[path_id] = path_info;
  
  RTC_LOG(LS_INFO) << "[Converge] Added path " << static_cast<int>(path_id) 
                   << " on interface: " << network_interface;
  
  return true;
}

bool MultipathManager::RemovePath(uint8_t path_id) {
  auto it = paths_.find(path_id);
  if (it == paths_.end()) {
    return false;
  }
  
  paths_.erase(it);
  RTC_LOG(LS_INFO) << "[Converge] Removed path " << static_cast<int>(path_id);
  
  return true;
}

PathInfo* MultipathManager::GetPath(uint8_t path_id) {
  auto it = paths_.find(path_id);
  if (it == paths_.end()) {
    return nullptr;
  }
  return &it->second;
}

std::vector<uint8_t> MultipathManager::GetActivePaths() const {
  std::vector<uint8_t> active_paths;
  for (const auto& [path_id, path_info] : paths_) {
    if (path_info.state == PathState::PATH_ACTIVE) {
      active_paths.push_back(path_id);
    }
  }
  return active_paths;
}

std::vector<uint8_t> MultipathManager::GetDisabledPaths() const {
  std::vector<uint8_t> disabled_paths;
  for (const auto& [path_id, path_info] : paths_) {
    if (path_info.state == PathState::PATH_DISABLED) {
      disabled_paths.push_back(path_id);
    }
  }
  return disabled_paths;
}

std::vector<uint8_t> MultipathManager::GetAllPaths() const {
  std::vector<uint8_t> all_paths;
  for (const auto& [path_id, _] : paths_) {
    all_paths.push_back(path_id);
  }
  return all_paths;
}

void MultipathManager::UpdatePathStats(uint8_t path_id,
                                      int64_t rtt_ms,
                                      float loss_rate,
                                      int64_t jitter_us,
                                      uint32_t highest_mp_seq) {
  PathInfo* path = GetPath(path_id);
  if (!path) {
    return;
  }
  
  path->rtt_ms = rtt_ms;
  path->loss_rate = loss_rate;
  path->jitter_us = jitter_us;
  // highest_mp_seq 可以用于验证，但不直接存储
  
  // 重新计算 P_max（因为速率可能变化）
  CalculatePmax(path_id);
}

void MultipathManager::UpdatePathRTT(uint8_t path_id, int64_t rtt_ms) {
  PathInfo* path = GetPath(path_id);
  if (path) {
    path->rtt_ms = rtt_ms;
  }
}

void MultipathManager::UpdatePathRate(uint8_t path_id, int64_t rate_bps) {
  PathInfo* path = GetPath(path_id);
  if (path) {
    path->rate_bps = rate_bps;
    // 重新计算 P_max
    CalculatePmax(path_id);
  }
}

void MultipathManager::UpdatePathLossRate(uint8_t path_id, float loss_rate) {
  PathInfo* path = GetPath(path_id);
  if (path) {
    path->loss_rate = loss_rate;
  }
}

int MultipathManager::CalculatePmax(uint8_t path_id) {
  PathInfo* path = GetPath(path_id);
  if (!path) {
    return 0;
  }
  
  // 公式：P_max = ⌊(S_i × T) / L⌋
  // S_i: 路径发送速率（字节/秒）
  // T: 时间窗口（毫秒）
  // L: RTP 包平均大小（字节）
  
  if (path->send_rate_si <= 0) {
    path->max_packets_pmax = 0;
    return 0;
  }
  
  // 转换为字节/毫秒
  int64_t rate_per_ms = path->send_rate_si / 1000;
  
  // 计算窗口内的总字节数
  int64_t total_bytes = rate_per_ms * kTimeWindowMs;
  
  // 计算 P_max
  int pmax = static_cast<int>(total_bytes / kPacketSizeBytes);
  
  // 确保 P_max 至少为 1（如果速率 > 0）
  if (pmax == 0 && path->send_rate_si > 0) {
    pmax = 1;
  }
  
  path->max_packets_pmax = pmax;
  path->remaining_capacity = pmax;
  
  return pmax;
}

void MultipathManager::AdjustPathAllocation(uint8_t path_id, int16_t alpha) {
  PathInfo* path = GetPath(path_id);
  if (!path) {
    RTC_LOG(LS_WARNING) << "[Converge] AdjustPathAllocation: Invalid path " 
                        << static_cast<int>(path_id);
    return;
  }
  
  int old_pi = path->target_packets_pi;
  
  // 根据 α 调整 P_i
  if (alpha == 0) {
    // 无变化
    return;
  } else if (alpha > 0) {
    // 增加分配
    path->target_packets_pi = 
        std::min(path->max_packets_pmax, old_pi + alpha);
  } else {
    // 减少分配
    path->target_packets_pi = std::max(0, old_pi + alpha);
  }
  
  // 如果 P_i 变为 0，禁用路径
  if (path->target_packets_pi == 0 && old_pi > 0) {
    DisablePath(path_id, (alpha < 0));
  }
  
  RTC_LOG(LS_INFO) << "[Converge] Adjusted path " << static_cast<int>(path_id)
                   << " P_i: " << old_pi << " -> " << path->target_packets_pi
                   << " (α=" << alpha << ")";
}

void MultipathManager::ResetFrameCapacity() {
  for (auto& [path_id, path_info] : paths_) {
    if (path_info.state == PathState::PATH_ACTIVE) {
      path_info.remaining_capacity = path_info.max_packets_pmax;
    } else {
      path_info.remaining_capacity = 0;
    }
  }
}

void MultipathManager::SetPathSendRate(uint8_t path_id, int64_t send_rate_si) {
  PathInfo* path = GetPath(path_id);
  if (path) {
    path->send_rate_si = send_rate_si;
    // 重新计算 P_max
    CalculatePmax(path_id);
  }
}

int64_t MultipathManager::GetTotalSendRate() const {
  int64_t total = 0;
  for (const auto& [path_id, path_info] : paths_) {
    if (path_info.state == PathState::PATH_ACTIVE) {
      total += path_info.send_rate_si;
    }
  }
  return total;
}

void MultipathManager::DisablePath(uint8_t path_id, bool seriously_late) {
  PathInfo* path = GetPath(path_id);
  if (!path) {
    return;
  }
  
  if (path->state == PathState::PATH_ACTIVE) {
    path->state = PathState::PATH_DISABLED;
    path->target_packets_pi = 0;
    path->was_seriously_late = seriously_late;
    path->disable_time_ms = webrtc::TimeMillis();
    
    RTC_LOG(LS_INFO) << "[Converge] Disabled path " << static_cast<int>(path_id)
                     << " (seriously_late=" << seriously_late << ")";
  }
}

void MultipathManager::EnablePath(uint8_t path_id) {
  PathInfo* path = GetPath(path_id);
  if (!path) {
    return;
  }
  
  // 重新计算 P_max
  CalculatePmax(path_id);
  
  // 设置初始 P_i（保守策略）
  int initial_pi;
  if (path->was_seriously_late) {
    initial_pi = static_cast<int>(path->max_packets_pmax * 0.3);
  } else {
    initial_pi = static_cast<int>(path->max_packets_pmax * 0.5);
  }
  
  path->target_packets_pi = initial_pi;
  
  // 重置 FEC 参数
  path->fec_beta = 1.0f;
  path->nack_count = 0;
  
  path->state = PathState::PATH_ACTIVE;
  path->was_seriously_late = false;
  
  RTC_LOG(LS_INFO) << "[Converge] Enabled path " << static_cast<int>(path_id)
                   << " with initial P_i=" << initial_pi;
}

bool MultipathManager::IsPathActive(uint8_t path_id) const {
  const PathInfo* path = const_cast<MultipathManager*>(this)->GetPath(path_id);
  return path && path->state == PathState::PATH_ACTIVE;
}

bool MultipathManager::IsPathDisabled(uint8_t path_id) const {
  const PathInfo* path = const_cast<MultipathManager*>(this)->GetPath(path_id);
  return path && path->state == PathState::PATH_DISABLED;
}

int MultipathManager::GetActivePathCount() const {
  return GetActivePaths().size();
}

std::vector<PathInfo> MultipathManager::GetAllPathInfo() const {
  std::vector<PathInfo> result;
  for (const auto& [path_id, path_info] : paths_) {
    result.push_back(path_info);
  }
  return result;
}

bool MultipathManager::IsValidPathId(uint8_t path_id) const {
  return paths_.count(path_id) > 0;
}

}  // namespace webrtc

