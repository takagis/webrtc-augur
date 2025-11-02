/*
 *  Copyright (c) 2025 The WebRTC project authors. All Rights Reserved.
 *
 *  Converge: Multipath Video Scheduler Implementation
 */

#include "call/multipath_scheduler.h"

#include "call/multipath_gcc_coordinator.h"
#include "rtc_base/logging.h"

namespace webrtc {

PacketPriority RtpPacketSchedulingInfo::GetPriority() const {
  // 优先级 1：重传包（NACK 响应）
  if (is_retransmission) {
    return PacketPriority::PRIORITY_1_RETRANSMIT;
  }
  
  // 优先级 2：关键帧（I 帧）
  if (frame_type == VideoFrameType::kVideoFrameKey) {
    return PacketPriority::PRIORITY_2_KEYFRAME;
  }
  
  // 优先级 3/4：SPS/PPS（通常在帧首包）
  // 注意：这里简化处理，实际需要解析 NAL 单元类型
  if (is_first_packet) {
    // 帧首包可能包含 SPS/PPS，统一按优先级 3 处理
    return PacketPriority::PRIORITY_3_SPS;
  }
  
  // 优先级 5：FEC 包
  if (is_fec) {
    return PacketPriority::PRIORITY_5_FEC;
  }
  
  // 优先级 6：普通媒体包
  return PacketPriority::PRIORITY_MEDIA;
}

MultipathScheduler::MultipathScheduler(MultipathGccCoordinator* gcc_coordinator)
    : gcc_coordinator_(gcc_coordinator) {
  RTC_LOG(LS_INFO) << "[Converge-Scheduler] MultipathScheduler created";
}

MultipathScheduler::~MultipathScheduler() {
  RTC_LOG(LS_INFO) << "[Converge-Scheduler] MultipathScheduler destroyed";
}

void MultipathScheduler::OnFrameStart(int estimated_packets) {
  estimated_total_packets_ = estimated_packets;
  allocated_packets_.clear();
  
  if (!gcc_coordinator_) {
    return;
  }
  
  // 获取每条路径的容量 P_i
  capacity_ = gcc_coordinator_->GetPathPacketAllocation(estimated_packets);
  
  // 初始化已分配计数器
  for (const auto& [path_id, cap] : capacity_) {
    allocated_packets_[path_id] = 0;
  }
  
  static uint32_t frame_count = 0;
  if (++frame_count % 100 == 0) {
    RTC_LOG(LS_INFO) << "[Converge-Scheduler] Frame#" << frame_count 
                     << " started, estimated_packets=" << estimated_packets;
  }
}

uint8_t MultipathScheduler::SelectPathForPacket(
    const RtpPacketSchedulingInfo& info) {
  if (!gcc_coordinator_) {
    return 0;  // 默认路径
  }
  
  PacketPriority priority = info.GetPriority();
  return SelectPathByPriority(priority, info.original_path_id);
}

uint8_t MultipathScheduler::SelectPathByPriority(PacketPriority priority,
                                                   uint8_t original_path_id) {
  // 优先级 1-4：高优先级包，优先走快路径
  if (priority <= PacketPriority::PRIORITY_4_PPS) {
    uint8_t fast_path = gcc_coordinator_->GetFastPath();
    
    // 如果快路径有容量，使用快路径
    if (HasCapacity(fast_path)) {
      allocated_packets_[fast_path]++;
      
      static uint32_t high_prio_count = 0;
      if (++high_prio_count % 50 == 0) {
        RTC_LOG(LS_INFO) << "[Converge-Scheduler] High priority packet#" 
                         << high_prio_count << " (priority=" 
                         << static_cast<int>(priority) 
                         << ") -> FastPath" << static_cast<int>(fast_path);
      }
      return fast_path;
    }
    
    // 快路径满了，尝试其他路径
    for (auto& [path_id, cap] : capacity_) {
      if (path_id != fast_path && HasCapacity(path_id)) {
        allocated_packets_[path_id]++;
        RTC_LOG(LS_WARNING) << "[Converge-Scheduler] FastPath full, "
                            << "high priority packet (priority=" 
                            << static_cast<int>(priority) 
                            << ") overflow to Path" << static_cast<int>(path_id);
        return path_id;
      }
    }
    
    // 所有路径都满了，仍然使用快路径（超出容量）
    allocated_packets_[fast_path]++;
    RTC_LOG(LS_WARNING) << "[Converge-Scheduler] All paths full, "
                        << "forcing high priority packet to FastPath";
    return fast_path;
  }
  
  // 优先级 5：FEC 包，特殊处理
  if (priority == PacketPriority::PRIORITY_5_FEC) {
    // 优先在原路径发送
    if (HasCapacity(original_path_id)) {
      allocated_packets_[original_path_id]++;
      return original_path_id;
    }
    
    // 原路径满了，尝试其他路径
    for (auto& [path_id, cap] : capacity_) {
      if (path_id != original_path_id && HasCapacity(path_id)) {
        allocated_packets_[path_id]++;
        return path_id;
      }
    }
    
    // 所有路径都满了，继续在原路径发送
    allocated_packets_[original_path_id]++;
    RTC_LOG(LS_VERBOSE) << "[Converge-Scheduler] FEC packet forced to original path";
    return original_path_id;
  }
  
  // 优先级 6：普通媒体包，按 P_i 比例分配
  return SelectPathForMediaPacket();
}

uint8_t MultipathScheduler::SelectPathForMediaPacket() {
  // 按 P_i 比例轮询分配
  // 策略：每条路径轮流分配，直到达到 P_i 上限
  
  // 找到还有容量的路径
  for (auto& [path_id, cap] : capacity_) {
    if (HasCapacity(path_id)) {
      allocated_packets_[path_id]++;
      return path_id;
    }
  }
  
  // 所有路径都满了，使用轮询
  uint8_t path = (media_packet_counter_ % capacity_.size());
  media_packet_counter_++;
  
  if (allocated_packets_.count(path)) {
    allocated_packets_[path]++;
  }
  
  return path;
}

bool MultipathScheduler::HasCapacity(uint8_t path_id) const {
  auto cap_it = capacity_.find(path_id);
  auto alloc_it = allocated_packets_.find(path_id);
  
  if (cap_it == capacity_.end() || alloc_it == allocated_packets_.end()) {
    return false;
  }
  
  return alloc_it->second < cap_it->second;
}

}  // namespace webrtc

