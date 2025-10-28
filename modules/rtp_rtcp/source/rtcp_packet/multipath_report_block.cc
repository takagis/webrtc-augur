/*
 *  Copyright (c) 2024 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include "modules/rtp_rtcp/source/rtcp_packet/multipath_report_block.h"

#include "modules/rtp_rtcp/source/byte_io.h"
#include "rtc_base/checks.h"
#include "rtc_base/logging.h"

namespace webrtc {
namespace rtcp {

// Wire format:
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

MultiPathReportBlock::MultiPathReportBlock()
    : source_ssrc_(0),
      path_id_(0),
      fraction_lost_(0),
      cumulative_lost_(0),
      extended_highest_mp_seq_num_(0),
      jitter_(0),
      last_sr_(0),
      delay_since_last_sr_(0) {}

bool MultiPathReportBlock::Parse(const uint8_t* buffer, size_t length) {
  RTC_DCHECK(buffer != nullptr);
  if (length < kLength) {
    RTC_LOG(LS_WARNING) << "[Converge] MultiPathReportBlock: Buffer too small ("
                        << length << " < " << kLength << ")";
    return false;
  }

  source_ssrc_ = ByteReader<uint32_t>::ReadBigEndian(&buffer[0]);
  path_id_ = buffer[4];
  fraction_lost_ = buffer[5];
  cumulative_lost_ = ByteReader<uint32_t, 3>::ReadBigEndian(&buffer[6]);
  // Convert 24-bit signed value to 32-bit signed value
  if (cumulative_lost_ >= 0x800000) {  // If top bit is set
    cumulative_lost_ -= 0x1000000;     // Sign extend
  }
  extended_highest_mp_seq_num_ = ByteReader<uint32_t>::ReadBigEndian(&buffer[9]);
  jitter_ = ByteReader<uint32_t>::ReadBigEndian(&buffer[13]);
  last_sr_ = ByteReader<uint32_t>::ReadBigEndian(&buffer[17]);
  delay_since_last_sr_ = ByteReader<uint32_t>::ReadBigEndian(&buffer[21]);

  RTC_LOG(LS_INFO) << "[Converge-RX] Parsed MultiPathReportBlock: "
                   << "SSRC=" << source_ssrc_
                   << ", PathID=" << static_cast<int>(path_id_)
                   << ", FractionLost=" << static_cast<int>(fraction_lost_)
                   << ", CumulativeLost=" << cumulative_lost_
                   << ", HighestMpSeq=" << extended_highest_mp_seq_num_
                   << ", Jitter=" << jitter_;

  return true;
}

void MultiPathReportBlock::Create(uint8_t* buffer) const {
  RTC_DCHECK(buffer != nullptr);
  
  RTC_LOG(LS_INFO) << "[Converge-TX] Creating MultiPathReportBlock: "
                   << "SSRC=" << source_ssrc_
                   << ", PathID=" << static_cast<int>(path_id_)
                   << ", FractionLost=" << static_cast<int>(fraction_lost_)
                   << ", CumulativeLost=" << cumulative_lost_
                   << ", HighestMpSeq=" << extended_highest_mp_seq_num_;
  
  // SSRC (32 bits)
  ByteWriter<uint32_t>::WriteBigEndian(&buffer[0], source_ssrc_);
  
  // PathID (8 bits)
  buffer[4] = path_id_;
  
  // Fraction lost (8 bits)
  buffer[5] = fraction_lost_;
  
  // Cumulative lost (24 bits, signed)
  // Convert to unsigned for writing
  uint32_t unsigned_cumulative_lost = cumulative_lost_ >= 0 
      ? cumulative_lost_ 
      : (cumulative_lost_ + 0x1000000);
  ByteWriter<uint32_t, 3>::WriteBigEndian(&buffer[6], unsigned_cumulative_lost);
  
  // Extended highest Mp-sequence number (32 bits)
  ByteWriter<uint32_t>::WriteBigEndian(&buffer[9], 
                                        extended_highest_mp_seq_num_);
  
  // Jitter (32 bits)
  ByteWriter<uint32_t>::WriteBigEndian(&buffer[13], jitter_);
  
  // Last SR timestamp (32 bits)
  ByteWriter<uint32_t>::WriteBigEndian(&buffer[17], last_sr_);
  
  // Delay since last SR (32 bits)
  ByteWriter<uint32_t>::WriteBigEndian(&buffer[21], delay_since_last_sr_);
}

bool MultiPathReportBlock::SetCumulativeLost(int32_t cumulative_lost) {
  // Check if value is within 24-bit signed range
  if (cumulative_lost < -0x800000 || cumulative_lost > 0x7FFFFF) {
    RTC_LOG(LS_WARNING) << "Cumulative lost value out of 24-bit range: " 
                        << cumulative_lost;
    return false;
  }
  cumulative_lost_ = cumulative_lost;
  return true;
}

}  // namespace rtcp
}  // namespace webrtc

