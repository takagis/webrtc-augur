#include "call/multipath_gcc_coordinator.h"

#include <algorithm>
#include <limits>
#include <sstream>

#include "call/multipath_manager.h"
#include "rtc_base/logging.h"

namespace webrtc {

MultipathGccCoordinator::MultipathGccCoordinator(
    const Environment& env,
    MultipathManager* multipath_manager)
    : env_(env), multipath_manager_(multipath_manager) {
  RTC_LOG(LS_INFO) << "[Converge-GCC] MultipathGccCoordinator created";
}

MultipathGccCoordinator::~MultipathGccCoordinator() {
  gcc_instances_.clear();
  RTC_LOG(LS_INFO) << "[Converge-GCC] MultipathGccCoordinator destroyed";
}

void MultipathGccCoordinator::AddPath(uint8_t path_id) {
  if (gcc_instances_.count(path_id) > 0) {
    RTC_LOG(LS_WARNING) << "[Converge-GCC] Path " << static_cast<int>(path_id)
                        << " already has GCC instance";
    return;
  }
  
  GccInstance instance;
  instance.controller = std::make_unique<GoogCcNetworkController>(
      CreateDefaultConfig(), CreateDefaultGoogCcConfig());
  instance.current_rate = DataRate::KilobitsPerSec(300);  // 初始速率
  instance.last_update_time = env_.clock().CurrentTime();
  instance.is_active = true;
  
  gcc_instances_[path_id] = std::move(instance);
  
  RTC_LOG(LS_INFO) << "[Converge-GCC] Created GCC instance for path "
                   << static_cast<int>(path_id);
}

void MultipathGccCoordinator::RemovePath(uint8_t path_id) {
  auto it = gcc_instances_.find(path_id);
  if (it == gcc_instances_.end()) {
    RTC_LOG(LS_WARNING) << "[Converge-GCC] Path " << static_cast<int>(path_id)
                        << " GCC instance not found";
    return;
  }
  
  gcc_instances_.erase(it);
  
  RTC_LOG(LS_INFO) << "[Converge-GCC] Removed GCC instance for path "
                   << static_cast<int>(path_id);
}

void MultipathGccCoordinator::OnTransportPacketsFeedback(
    uint8_t path_id,
    const TransportPacketsFeedback& feedback) {
  auto it = gcc_instances_.find(path_id);
  if (it == gcc_instances_.end()) {
    RTC_LOG(LS_WARNING) << "[Converge-GCC] No GCC instance for path "
                        << static_cast<int>(path_id);
    return;
  }
  
  GccInstance& instance = it->second;
  
  // 调用 GCC 更新
  NetworkControlUpdate update =
      instance.controller->OnTransportPacketsFeedback(feedback);
  
  // 提取速率信息
  ExtractRateFromUpdate(path_id, update);
  
  instance.last_update_time = feedback.feedback_time;
  
  // 计算并更新 RTT
  if (!feedback.packet_feedbacks.empty() && feedback.feedback_time.IsFinite()) {
    TimeDelta max_rtt = TimeDelta::Zero();
    for (const auto& pkt : feedback.packet_feedbacks) {
      if (pkt.sent_packet.send_time.IsFinite()) {
        TimeDelta rtt = feedback.feedback_time - pkt.sent_packet.send_time;
        if (rtt.IsFinite() && rtt > TimeDelta::Zero()) {
          max_rtt = std::max(max_rtt, rtt);
        }
      }
    }
    if (max_rtt > TimeDelta::Zero()) {
      instance.rtt = max_rtt;
    }
  }
  
  // Converge: 定期输出每条路径的码率（每3秒）
  static std::atomic<uint32_t> feedback_count{0};
  static Timestamp last_bitrate_log = Timestamp::MinusInfinity();
  
  Timestamp now = env_.clock().CurrentTime();
  if (now - last_bitrate_log >= TimeDelta::Seconds(3)) {
    std::stringstream ss;
    ss << "[Converge-Bitrate] ";
    
    TimeDelta max_rtt = TimeDelta::Zero();
    TimeDelta min_rtt = TimeDelta::PlusInfinity();
    
    for (const auto& [pid, inst] : gcc_instances_) {
      if (inst.is_active) {
        ss << "Path" << static_cast<int>(pid) << "=" 
           << inst.current_rate.kbps() << "kbps(RTT=" << inst.rtt.ms() << "ms) ";
        
        // 追踪 RTT 范围（检测 bufferbloat）
        if (inst.rtt.IsFinite() && inst.rtt > TimeDelta::Zero()) {
          if (inst.rtt > max_rtt) max_rtt = inst.rtt;
          if (inst.rtt < min_rtt) min_rtt = inst.rtt;
        }
      }
    }
    DataRate total = GetTotalRate();
    ss << "| Total=" << total.kbps() << "kbps";
    
    // 检测 RTT 膨胀（Bufferbloat 指标）
    if (min_rtt.IsFinite() && max_rtt.IsFinite() && min_rtt > TimeDelta::Zero()) {
      int64_t rtt_inflation = max_rtt.ms() - min_rtt.ms();
      if (rtt_inflation > 30) {
        ss << " ⚠️ RTT-Inflation=" << rtt_inflation << "ms";
      }
    }
    
    RTC_LOG(LS_INFO) << ss.str();
    last_bitrate_log = now;
    
    // 同时输出快路径选择信息
    GetFastPath();  // 触发快路径日志输出
    
    // 输出包分配信息（假设一帧 30 个包）
    GetPathPacketAllocation(30);  // 触发包分配日志输出
  }
}

DataRate MultipathGccCoordinator::GetPathRate(uint8_t path_id) const {
  auto it = gcc_instances_.find(path_id);
  if (it == gcc_instances_.end()) {
    return DataRate::Zero();
  }
  return it->second.current_rate;
}

DataRate MultipathGccCoordinator::GetTotalRate() const {
  DataRate total = DataRate::Zero();
  
  for (const auto& [path_id, instance] : gcc_instances_) {
    if (instance.is_active) {
      total += instance.current_rate;
    }
  }
  
  RTC_LOG(LS_VERBOSE) << "[Converge-GCC] Total rate across "
                      << gcc_instances_.size() << " paths: "
                      << total.kbps() << " kbps";
  
  return total;
}

void MultipathGccCoordinator::UpdatePathConstraints(
    uint8_t path_id,
    const TargetRateConstraints& constraints) {
  auto it = gcc_instances_.find(path_id);
  if (it == gcc_instances_.end()) {
    RTC_LOG(LS_WARNING) << "[Converge-GCC] No GCC instance for path "
                        << static_cast<int>(path_id);
    return;
  }
  
  NetworkControlUpdate update =
      it->second.controller->OnTargetRateConstraints(constraints);
  
  ExtractRateFromUpdate(path_id, update);
  
  RTC_LOG(LS_INFO) << "[Converge-GCC] Updated constraints for path "
                   << static_cast<int>(path_id);
}

NetworkControllerConfig MultipathGccCoordinator::CreateDefaultConfig() {
  NetworkControllerConfig config(env_);
  config.constraints.at_time = env_.clock().CurrentTime();
  config.constraints.min_data_rate = DataRate::KilobitsPerSec(30);
  config.constraints.max_data_rate = DataRate::KilobitsPerSec(10000);
  config.constraints.starting_rate = DataRate::KilobitsPerSec(300);
  return config;
}

GoogCcConfig MultipathGccCoordinator::CreateDefaultGoogCcConfig() {
  GoogCcConfig config;
  config.feedback_only = false;  // 使用完整的 GCC（包括探测）
  return config;
}

void MultipathGccCoordinator::ExtractRateFromUpdate(
    uint8_t path_id,
    const NetworkControlUpdate& update) {
  auto it = gcc_instances_.find(path_id);
  if (it == gcc_instances_.end()) {
    return;
  }
  
  GccInstance& instance = it->second;
  
  // 从 update 中提取目标速率
  if (update.target_rate) {
    instance.current_rate = update.target_rate->target_rate;
    
    // 更新 MultipathManager 中的路径速率
    if (multipath_manager_) {
      multipath_manager_->SetPathSendRate(
          path_id, instance.current_rate.bps());
    }
    
    // Converge: 降低日志频率
    static std::atomic<uint32_t> rate_log_counter{0};
    uint32_t rate_count = rate_log_counter.fetch_add(1);
    if (rate_count < 3 || rate_count % 2000 == 0) {
      RTC_LOG(LS_INFO) << "[Converge-GCC] Path " << static_cast<int>(path_id)
                       << " rate updated to " << instance.current_rate.kbps()
                       << " kbps";
    }
  }
  
  // 从 pacer_config 中提取速率
  if (update.pacer_config) {
    DataRate pacing_rate = update.pacer_config->data_window /
                           update.pacer_config->time_window;
    
    // 如果没有 target_rate，使用 pacing_rate
    if (!update.target_rate && pacing_rate > DataRate::Zero()) {
      instance.current_rate = pacing_rate;
      
      if (multipath_manager_) {
        multipath_manager_->SetPathSendRate(path_id, pacing_rate.bps());
      }
      
      RTC_LOG(LS_INFO) << "[Converge-GCC] Path " << static_cast<int>(path_id)
                       << " rate from pacer: " << pacing_rate.kbps() << " kbps";
    }
  }
}

void MultipathGccCoordinator::RecordTransportSeqForPath(uint16_t transport_seq,
                                                         uint8_t path_id) {
  // 清理旧映射，防止无限增长
  if (transport_seq_to_path_.size() >= kMaxMappingSize) {
    // 清理最老的一半映射
    auto it = transport_seq_to_path_.begin();
    std::advance(it, kMaxMappingSize / 2);
    transport_seq_to_path_.erase(transport_seq_to_path_.begin(), it);
    RTC_LOG(LS_VERBOSE) << "[Converge-GCC-Mapping] Cleaned old mappings, "
                        << "now size=" << transport_seq_to_path_.size();
  }
  
  transport_seq_to_path_[transport_seq] = path_id;
  mapping_counter_++;
  
  // Log only first few mappings for debugging
  if (mapping_counter_ <= 5) {
    RTC_LOG(LS_INFO) << "[Converge-GCC-Mapping] Recorded transport_seq="
                     << transport_seq << " -> PathID="
                     << static_cast<int>(path_id)
                     << ", total_mappings=" << transport_seq_to_path_.size();
  }
}

std::optional<uint8_t> MultipathGccCoordinator::GetPathIdForTransportSeq(
    uint16_t transport_seq) const {
  auto it = transport_seq_to_path_.find(transport_seq);
  if (it != transport_seq_to_path_.end()) {
    return it->second;
  }
  return std::nullopt;
}

int MultipathGccCoordinator::GetAvailablePathCount() const {
  int count = 0;
  for (const auto& [path_id, gcc_instance] : gcc_instances_) {
    if (gcc_instance.is_active) {
      count++;
    }
  }
  return count;
}

uint8_t MultipathGccCoordinator::GetFastPath(int N, int k) const {
  // Algorithm 1: Selecting Fast Path
  // cpt_i = (N * k / rate_i) + (rtt_i / 2)
  
  // 使用传入的参数，如果为 0 则使用默认值
  const int kDefaultPacketsPerFrame = 20;  // 默认一帧 20 个包
  const int kMaxRtpPacketSize = 1200;       // RTP 包最大大小（字节）
  
  if (N <= 0) N = kDefaultPacketsPerFrame;
  if (k <= 0) k = kMaxRtpPacketSize;
  
  uint8_t fast_path = 0;
  double min_cpt = std::numeric_limits<double>::infinity();
  bool has_valid_path = false;
  
  // 【性能优化】先遍历一次计算 CPT，找到快路径
  for (const auto& [path_id, instance] : gcc_instances_) {
    if (!instance.is_active) {
      continue;
    }
    
    // 忽略没有有效 RTT 或速率的路径
    if (instance.rtt <= TimeDelta::Zero() || 
        instance.current_rate <= DataRate::Zero()) {
      continue;
    }
    
    // 计算 completion time
    double rate_bytes_per_sec = instance.current_rate.bps() / 8.0;
    double transmission_time = (N * k) / rate_bytes_per_sec;
    double rtt_half_sec = instance.rtt.seconds<double>() / 2.0;
    double cpt_i = transmission_time + rtt_half_sec;
    
    has_valid_path = true;
    
    if (cpt_i < min_cpt) {
      min_cpt = cpt_i;
      fast_path = path_id;
    }
  }
  
  // 【性能优化】只在需要日志时才构建字符串（避免每次都创建 stringstream）
  static std::atomic<uint32_t> log_count{0};
  bool should_log = (log_count.fetch_add(1) % 10 == 0);
  
  if (should_log) {
    if (has_valid_path) {
      std::stringstream path_details;
      for (const auto& [path_id, instance] : gcc_instances_) {
        if (!instance.is_active) continue;
        if (instance.rtt <= TimeDelta::Zero() || instance.current_rate <= DataRate::Zero()) {
          path_details << "Path" << static_cast<int>(path_id) << "=N/A ";
          continue;
        }
        
        double rate_bytes_per_sec = instance.current_rate.bps() / 8.0;
        double transmission_time = (N * k) / rate_bytes_per_sec;
        double rtt_half_sec = instance.rtt.seconds<double>() / 2.0;
        double cpt_i = transmission_time + rtt_half_sec;
        
        path_details << "Path" << static_cast<int>(path_id) 
                     << "={RTT:" << instance.rtt.ms() << "ms"
                     << ",Rate:" << instance.current_rate.kbps() << "kbps"
                     << ",CPT:" << (cpt_i * 1000.0) << "ms} ";
      }
      RTC_LOG(LS_INFO) << "[Converge-FastPath] " << path_details.str()
                       << "=> FastPath=Path" << static_cast<int>(fast_path);
    } else {
      RTC_LOG(LS_INFO) << "[Converge-FastPath] No valid path found, using default Path0";
    }
  }
  
  return fast_path;
}

uint8_t MultipathGccCoordinator::GetSlowPath(int N, int k) const {
  // 选择 completion time 最大的路径（用于 FEC 等低优先级包）
  const int kDefaultPacketsPerFrame = 20;
  const int kMaxRtpPacketSize = 1200;
  
  if (N <= 0) N = kDefaultPacketsPerFrame;
  if (k <= 0) k = kMaxRtpPacketSize;
  
  uint8_t slow_path = 0;
  double max_cpt = -std::numeric_limits<double>::infinity();
  
  for (const auto& [path_id, instance] : gcc_instances_) {
    if (!instance.is_active) {
      continue;
    }
    
    if (instance.rtt <= TimeDelta::Zero() || 
        instance.current_rate <= DataRate::Zero()) {
      continue;
    }
    
    double rate_bytes_per_sec = instance.current_rate.bps() / 8.0;
    double transmission_time = (N * k) / rate_bytes_per_sec;
    double rtt_half_sec = instance.rtt.seconds<double>() / 2.0;
    double cpt_i = transmission_time + rtt_half_sec;
    
    if (cpt_i > max_cpt) {
      max_cpt = cpt_i;
      slow_path = path_id;
    }
  }
  
  return slow_path;
}

TimeDelta MultipathGccCoordinator::GetPathRtt(uint8_t path_id) const {
  auto it = gcc_instances_.find(path_id);
  if (it == gcc_instances_.end()) {
    return TimeDelta::Zero();
  }
  return it->second.rtt;
}

std::map<uint8_t, int> MultipathGccCoordinator::GetPathPacketAllocation(
    int total_packets) const {
  std::map<uint8_t, int> allocation;
  
  if (total_packets <= 0) {
    RTC_LOG(LS_WARNING) << "[Converge-PacketAllocation] Invalid total_packets: " 
                        << total_packets;
    return allocation;
  }
  
  // 计算所有活跃路径的速率总和 Σ S_j
  DataRate total_rate = DataRate::Zero();
  std::map<uint8_t, DataRate> path_rates;
  
  for (const auto& [path_id, instance] : gcc_instances_) {
    if (instance.is_active && instance.current_rate > DataRate::Zero()) {
      path_rates[path_id] = instance.current_rate;
      total_rate += instance.current_rate;
    }
  }
  
  // 如果没有活跃路径，返回空
  if (total_rate <= DataRate::Zero()) {
    RTC_LOG(LS_WARNING) << "[Converge-PacketAllocation] No active paths with valid rate";
    return allocation;
  }
  
  // 计算每条路径的包分配数量 P_i = (S_i / Σ S_j) × N
  int allocated_packets = 0;
  std::stringstream log_ss;
  log_ss << "[Converge-PacketAllocation] TotalPackets=" << total_packets << ", ";
  
  for (const auto& [path_id, rate] : path_rates) {
    // 计算比例
    double ratio = rate.bps() / static_cast<double>(total_rate.bps());
    
    // 计算包数量
    int packet_count = static_cast<int>(ratio * total_packets);
    
    allocation[path_id] = packet_count;
    allocated_packets += packet_count;
    
    log_ss << "Path" << static_cast<int>(path_id) 
           << "={Rate:" << rate.kbps() << "kbps"
           << ",Ratio:" << (ratio * 100.0) << "%"
           << ",Packets:" << packet_count << "} ";
  }
  
  // 处理舍入误差：将剩余的包分配给速率最高的路径
  if (allocated_packets < total_packets) {
    int remaining = total_packets - allocated_packets;
    
    // 找到速率最高的路径
    uint8_t max_rate_path = 0;
    DataRate max_rate = DataRate::Zero();
    for (const auto& [path_id, rate] : path_rates) {
      if (rate > max_rate) {
        max_rate = rate;
        max_rate_path = path_id;
      }
    }
    
    allocation[max_rate_path] += remaining;
    allocated_packets += remaining;
    log_ss << "| Adjusted Path" << static_cast<int>(max_rate_path) 
           << " +" << remaining << " (rounding)";
  }
  
  // 验证总和（调试用）
  int total_check = 0;
  for (const auto& [path_id, count] : allocation) {
    total_check += count;
  }
  
  log_ss << " | ΣP_i=" << total_check << "/" << total_packets;
  
  if (total_check != total_packets) {
    RTC_LOG(LS_ERROR) << "[Converge-PacketAllocation] ERROR: Sum mismatch! "
                      << "Sum=" << total_check << ", Expected=" << total_packets;
  }
  
  // 输出日志（由调用方控制频率）
  RTC_LOG(LS_INFO) << log_ss.str();
  
  return allocation;
}

}  // namespace webrtc

