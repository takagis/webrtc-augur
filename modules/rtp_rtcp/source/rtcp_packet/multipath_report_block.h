/*
 *  Copyright (c) 2024 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 *
 */

#ifndef MODULES_RTP_RTCP_SOURCE_RTCP_PACKET_MULTIPATH_REPORT_BLOCK_H_
#define MODULES_RTP_RTCP_SOURCE_RTCP_PACKET_MULTIPATH_REPORT_BLOCK_H_

#include <stddef.h>
#include <stdint.h>

namespace webrtc {
namespace rtcp {

// Converge: Multi-path Report Block
// Extension of standard RTCP Report Block to support multi-path transmission.
// 
// Wire format (25 bytes):
//  0                   1                   2                   3
//  0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
// +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
// |                         SSRC (32 bits)                        |
// +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
// |   PathID (8)  | fraction lost |      cumulative lost (24)     |
// +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
// |        extended highest Mp-sequence number received           |
// +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
// |                      jitter (32 bits)                         |
// +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
// |                   last SR timestamp (32 bits)                 |
// +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
// |            delay since last SR (32 bits)                      |
// +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//
class MultiPathReportBlock {
 public:
  // 原标准ReportBlock是24字节，添加PathID后变为25字节
  static constexpr size_t kLength = 25;

  MultiPathReportBlock();
  ~MultiPathReportBlock() {}

  bool Parse(const uint8_t* buffer, size_t length);

  // Fills buffer with the MultiPathReportBlock.
  // Consumes MultiPathReportBlock::kLength bytes.
  void Create(uint8_t* buffer) const;

  // Setters
  void SetMediaSsrc(uint32_t ssrc) { source_ssrc_ = ssrc; }
  void SetPathId(uint8_t path_id) { path_id_ = path_id; }
  void SetFractionLost(uint8_t fraction_lost) {
    fraction_lost_ = fraction_lost;
  }
  bool SetCumulativeLost(int32_t cumulative_lost);
  void SetExtHighestMpSeqNum(uint32_t ext_highest_mp_seq_num) {
    extended_highest_mp_seq_num_ = ext_highest_mp_seq_num;
  }
  void SetJitter(uint32_t jitter) { jitter_ = jitter; }
  void SetLastSr(uint32_t last_sr) { last_sr_ = last_sr; }
  void SetDelayLastSr(uint32_t delay_last_sr) {
    delay_since_last_sr_ = delay_last_sr;
  }

  // Getters
  uint32_t source_ssrc() const { return source_ssrc_; }
  uint8_t path_id() const { return path_id_; }
  uint8_t fraction_lost() const { return fraction_lost_; }
  int32_t cumulative_lost() const { return cumulative_lost_; }
  uint32_t extended_highest_mp_seq_num() const {
    return extended_highest_mp_seq_num_;
  }
  uint32_t jitter() const { return jitter_; }
  uint32_t last_sr() const { return last_sr_; }
  uint32_t delay_since_last_sr() const { return delay_since_last_sr_; }

 private:
  uint32_t source_ssrc_;     // 32 bits
  uint8_t path_id_;          // 8 bits - Converge: Path identifier
  uint8_t fraction_lost_;    // 8 bits representing a fixed point value 0..1
  int32_t cumulative_lost_;  // Signed 24-bit value
  uint32_t extended_highest_mp_seq_num_;  // 32 bits - 多路径序列号
  uint32_t jitter_;                       // 32 bits
  uint32_t last_sr_;                      // 32 bits
  uint32_t delay_since_last_sr_;          // 32 bits, units of 1/65536 seconds
};

}  // namespace rtcp
}  // namespace webrtc
#endif  // MODULES_RTP_RTCP_SOURCE_RTCP_PACKET_MULTIPATH_REPORT_BLOCK_H_

