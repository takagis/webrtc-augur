/*
 *  Copyright (c) 2024 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include "modules/rtp_rtcp/source/rtcp_packet/qoe_feedback.h"

#include "modules/rtp_rtcp/source/byte_io.h"
#include "modules/rtp_rtcp/source/rtcp_packet/common_header.h"
#include "rtc_base/checks.h"
#include "rtc_base/logging.h"

namespace webrtc {
namespace rtcp {

// RTCP SDES packet format with custom QoE feedback item:
//  0                   1                   2                   3
//  0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
// +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
// |V=2|P|   SC=1  |  PT=SDES=202  |             length            |
// +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
// |                          SSRC                                 |
// +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
// |  QOEFB=10     |   length=5    |   PathID (8)  |  Alpha (16)   |
// +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
// |            FCD (16)           |          padding (8)          |
// +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+

constexpr uint8_t QoeFeedback::kPacketType;
constexpr uint8_t QoeFeedback::kQoeFeedbackType;
constexpr size_t QoeFeedback::kQoeFeedbackItemLength;

QoeFeedback::QoeFeedback() : sender_ssrc_(0), block_length_(0) {}

QoeFeedback::~QoeFeedback() = default;

bool QoeFeedback::Parse(const CommonHeader& packet) {
  RTC_DCHECK_EQ(packet.type(), kPacketType);
  
  const uint8_t* const payload = packet.payload();
  const size_t payload_length = packet.payload_size_bytes();

  if (payload_length < 4) {  // At least SSRC
    RTC_LOG(LS_WARNING) << "[Converge] QoeFeedback: Packet too short ("
                        << payload_length << " bytes)";
    return false;
  }

  sender_ssrc_ = ByteReader<uint32_t>::ReadBigEndian(&payload[0]);
  
  size_t offset = 4;  // Skip SSRC
  path_qoe_list_.clear();
  int qoe_count = 0;

  while (offset + 2 <= payload_length) {
    uint8_t item_type = payload[offset];
    uint8_t item_length = payload[offset + 1];

    if (item_type == 0) {  // End of chunk
      break;
    }

    if (item_type == kQoeFeedbackType && 
        item_length == kQoeFeedbackItemLength &&
        offset + 2 + item_length <= payload_length) {
      
      PathQoE qoe;
      qoe.path_id = payload[offset + 2];
      qoe.alpha = static_cast<int16_t>(
          ByteReader<uint16_t>::ReadBigEndian(&payload[offset + 3]));
      qoe.fcd_ms = ByteReader<uint16_t>::ReadBigEndian(&payload[offset + 5]);
      
      path_qoe_list_.push_back(qoe);
      
      RTC_LOG(LS_INFO) << "[Converge-RX] Parsed QoE feedback #" << (++qoe_count)
                       << ": PathID=" << static_cast<int>(qoe.path_id)
                       << ", Alpha=" << qoe.alpha
                       << ", FCD=" << qoe.fcd_ms << "ms";
    }

    offset += 2 + item_length;
    // Align to 32-bit boundary
    while (offset % 4 != 0 && offset < payload_length) {
      offset++;
    }
  }
  
  if (qoe_count > 0) {
    RTC_LOG(LS_INFO) << "[Converge-RX] Total QoE feedback items parsed: " << qoe_count;
  }

  return true;
}

bool QoeFeedback::AddPathQoE(uint8_t path_id, int16_t alpha, uint16_t fcd_ms) {
  if (path_qoe_list_.size() >= kMaxPathQoEItems) {
    RTC_LOG(LS_WARNING) << "[Converge] QoeFeedback: Max path QoE items reached ("
                        << kMaxPathQoEItems << ")";
    return false;
  }

  PathQoE qoe;
  qoe.path_id = path_id;
  qoe.alpha = alpha;
  qoe.fcd_ms = fcd_ms;
  
  path_qoe_list_.push_back(qoe);
  
  RTC_LOG(LS_INFO) << "[Converge-TX] Added QoE feedback: "
                   << "PathID=" << static_cast<int>(path_id)
                   << ", Alpha=" << alpha
                   << " (early-late packets)"
                   << ", FCD=" << fcd_ms << "ms";
  
  return true;
}

size_t QoeFeedback::BlockLength() const {
  if (path_qoe_list_.empty()) {
    return 0;
  }

  // RTCP header (4 bytes) + SSRC (4 bytes)
  size_t length = 4 + 4;
  
  // For each path QoE item:
  // Type (1) + Length (1) + Data (5) = 7 bytes
  // Need to align to 32-bit boundary
  for (const auto& qoe : path_qoe_list_) {
    length += 2 + kQoeFeedbackItemLength;  // 7 bytes
    // Align to 32-bit
    if (length % 4 != 0) {
      length += (4 - (length % 4));
    }
  }
  
  // End marker (1 byte) + align to 32-bit
  length += 1;
  if (length % 4 != 0) {
    length += (4 - (length % 4));
  }

  return length;
}

bool QoeFeedback::Create(uint8_t* packet,
                          size_t* index,
                          size_t max_length,
                          PacketReadyCallback callback) const {
  if (path_qoe_list_.empty()) {
    return false;
  }

  size_t length = BlockLength();
  if (*index + length > max_length) {
    RTC_LOG(LS_WARNING) << "QoeFeedback: Buffer too small";
    return false;
  }

  size_t start_index = *index;
  
  // RTCP header
  // V=2, P=0, SC=1 (source count)
  packet[(*index)++] = 0x81;  // V=2, P=0, SC=1
  packet[(*index)++] = kPacketType;
  // Length in 32-bit words minus 1
  size_t length_field = (length / 4) - 1;
  ByteWriter<uint16_t>::WriteBigEndian(&packet[*index], 
                                       static_cast<uint16_t>(length_field));
  *index += 2;

  // SSRC
  ByteWriter<uint32_t>::WriteBigEndian(&packet[*index], sender_ssrc_);
  *index += 4;

  // QoE feedback items
  for (const auto& qoe : path_qoe_list_) {
    packet[(*index)++] = kQoeFeedbackType;
    packet[(*index)++] = kQoeFeedbackItemLength;
    
    // PathID (1 byte)
    packet[(*index)++] = qoe.path_id;
    
    // Alpha (2 bytes, signed)
    ByteWriter<uint16_t>::WriteBigEndian(&packet[*index], 
                                         static_cast<uint16_t>(qoe.alpha));
    *index += 2;
    
    // FCD (2 bytes)
    ByteWriter<uint16_t>::WriteBigEndian(&packet[*index], qoe.fcd_ms);
    *index += 2;
    
    // Align to 32-bit boundary
    while ((*index - start_index) % 4 != 0) {
      packet[(*index)++] = 0;  // Padding
    }
  }

  // End marker
  packet[(*index)++] = 0;
  
  // Final alignment
  while ((*index - start_index) % 4 != 0) {
    packet[(*index)++] = 0;
  }

  RTC_DCHECK_EQ(*index - start_index, length);
  
  return true;
}

}  // namespace rtcp
}  // namespace webrtc

