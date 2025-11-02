/*
 *  Copyright (c) 2025 The WebRTC project authors. All Rights Reserved.
 *
 *  Converge: Multipath Video Scheduler
 *  实现 5 级优先级的视频感知调度策略
 */

#ifndef CALL_MULTIPATH_SCHEDULER_H_
#define CALL_MULTIPATH_SCHEDULER_H_

#include <cstdint>
#include <map>
#include "api/video/video_frame_type.h"

namespace webrtc {

class MultipathGccCoordinator;

// Converge: 5 级包优先级（数字越小优先级越高）
enum class PacketPriority {
  PRIORITY_1_RETRANSMIT = 1,  // 重传包（NACK 响应）
  PRIORITY_2_KEYFRAME = 2,    // I 帧（关键帧）
  PRIORITY_3_SPS = 3,         // SPS 参数集
  PRIORITY_4_PPS = 4,         // PPS 参数集
  PRIORITY_5_FEC = 5,         // FEC 冗余包
  PRIORITY_MEDIA = 6          // 普通媒体包（无优先级）
};

// Converge: RTP 包的调度元数据
struct RtpPacketSchedulingInfo {
  VideoFrameType frame_type = VideoFrameType::kEmptyFrame;
  bool is_first_packet = false;   // 是否是帧的第一个包（可能含 SPS/PPS）
  bool is_retransmission = false;  // 是否是重传包
  bool is_fec = false;              // 是否是 FEC 包
  uint8_t original_path_id = 0;     // FEC 包生成时的原路径
  
  // 分类为优先级
  PacketPriority GetPriority() const;
};

// Converge: 多路径视频调度器
// 负责根据 5 级优先级和路径容量选择最优路径
class MultipathScheduler {
 public:
  explicit MultipathScheduler(MultipathGccCoordinator* gcc_coordinator);
  ~MultipathScheduler();

  MultipathScheduler(const MultipathScheduler&) = delete;
  MultipathScheduler& operator=(const MultipathScheduler&) = delete;

  // 为 RTP 包选择路径
  // 返回 PathID
  uint8_t SelectPathForPacket(const RtpPacketSchedulingInfo& info);

  // 通知调度器新的一帧开始（重置计数器）
  void OnFrameStart(int estimated_packets);

 private:
  // 根据优先级和路径容量选择路径
  uint8_t SelectPathByPriority(PacketPriority priority, 
                                uint8_t original_path_id);
  
  // 为普通媒体包选择路径（按 P_i 比例分配）
  uint8_t SelectPathForMediaPacket();
  
  // 检查路径是否还有容量
  bool HasCapacity(uint8_t path_id) const;

  MultipathGccCoordinator* gcc_coordinator_;  // 不持有所有权
  
  // 当前帧的包分配计数器
  std::map<uint8_t, int> allocated_packets_;   // 已分配的包数
  std::map<uint8_t, int> capacity_;            // 每条路径的容量 P_i
  int estimated_total_packets_ = 0;            // 当前帧预估总包数
  
  // 媒体包轮询计数器（用于按比例分配）
  uint32_t media_packet_counter_ = 0;
};

}  // namespace webrtc

#endif  // CALL_MULTIPATH_SCHEDULER_H_

