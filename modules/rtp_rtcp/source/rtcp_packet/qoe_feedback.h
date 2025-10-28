/*
 *  Copyright (c) 2024 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#ifndef MODULES_RTP_RTCP_SOURCE_RTCP_PACKET_QOE_FEEDBACK_H_
#define MODULES_RTP_RTCP_SOURCE_RTCP_PACKET_QOE_FEEDBACK_H_

#include <cstddef>
#include <cstdint>
#include <vector>

#include "modules/rtp_rtcp/source/rtcp_packet.h"

namespace webrtc {
namespace rtcp {

class CommonHeader;

// Converge: QoE Feedback Extension using RTCP SDES
// 
// This packet carries QoE (Quality of Experience) feedback from receiver
// to sender, including Frame Construction Delay (FCD) and early/late packet
// count (alpha) for each path.
//
// Wire format (RTCP SDES format):
//  0                   1                   2                   3
//  0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
// +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
// |V=2|P|   SC    |  PT=SDES=202  |             length            |
// +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
// |                          SSRC                                 |
// +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
// |  QOEFB=10     |   length=5    |   PathID (8)  |  Alpha (16)   |
// +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
// |            FCD (16)           |          padding (8)          |
// +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//
class QoeFeedback : public RtcpPacket {
 public:
  // Single path QoE feedback data
  struct PathQoE {
    uint8_t path_id;      // 路径标识符
    int16_t alpha;        // 早到/迟到包数量 (有符号)
    uint16_t fcd_ms;      // 帧构建延迟 (毫秒)
  };

  static constexpr uint8_t kPacketType = 202;  // SDES packet type
  static constexpr uint8_t kQoeFeedbackType = 10;  // Custom SDES item type
  static constexpr size_t kQoeFeedbackItemLength = 5;  // PathID(1) + Alpha(2) + FCD(2)
  
  QoeFeedback();
  ~QoeFeedback() override;

  // Parse assumes header is already parsed and validated.
  bool Parse(const CommonHeader& packet);

  // Add QoE feedback for a path
  bool AddPathQoE(uint8_t path_id, int16_t alpha, uint16_t fcd_ms);

  // Remove all path QoE data
  void ClearPathQoE() { path_qoe_list_.clear(); }

  // Getters
  const std::vector<PathQoE>& path_qoe_list() const { return path_qoe_list_; }
  uint32_t sender_ssrc() const { return sender_ssrc_; }

  // Setters
  void SetSenderSsrc(uint32_t ssrc) { sender_ssrc_ = ssrc; }

  size_t BlockLength() const override;

  bool Create(uint8_t* packet,
              size_t* index,
              size_t max_length,
              PacketReadyCallback callback) const override;

 private:
  static constexpr size_t kMaxPathQoEItems = 8;  // 最多支持8条路径

  uint32_t sender_ssrc_;
  std::vector<PathQoE> path_qoe_list_;
  size_t block_length_;
};

}  // namespace rtcp
}  // namespace webrtc
#endif  // MODULES_RTP_RTCP_SOURCE_RTCP_PACKET_QOE_FEEDBACK_H_

