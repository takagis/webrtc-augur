/*
 *  Converge Multipath Scheduler - QoE Feedback via RTCP APP
 */

#include "modules/rtp_rtcp/source/rtcp_packet/converge_qoe.h"

#include <string.h>

#include "modules/rtp_rtcp/source/byte_io.h"
#include "rtc_base/checks.h"
#include "rtc_base/logging.h"

namespace webrtc {
namespace rtcp {

// Converge QoE APP packet data format (8 bytes with padding):
// [0] version (1 byte)
// [1] path_id (1 byte)
// [2] alpha (1 byte, signed)
// [3] fcd_ms high byte
// [4] fcd_ms low byte
// [5-7] padding (0)

ConvergeQoe::ConvergeQoe() 
    : path_id_(0),
      alpha_(0),
      fcd_ms_(0),
      has_data_(false) {
  SetName(kName);
  SetSubType(kVersion);
}

void ConvergeQoe::SetQoeFeedback(uint8_t path_id, int8_t alpha, uint16_t fcd_ms) {
  path_id_ = path_id;
  alpha_ = alpha;
  fcd_ms_ = fcd_ms;
  has_data_ = true;
  
  // Encode data (pad to 8 bytes for 32-bit alignment)
  uint8_t data[8] = {0};
  data[0] = kVersion;
  data[1] = path_id;
  data[2] = static_cast<uint8_t>(alpha);  // signed to unsigned
  data[3] = (fcd_ms >> 8) & 0xFF;  // high byte
  data[4] = fcd_ms & 0xFF;         // low byte
  // data[5-7] = 0 (padding)
  
  SetData(data, sizeof(data));
  
  RTC_LOG(LS_VERBOSE) << "[Converge-QoE-Encode] Path" << static_cast<int>(path_id)
                      << " α=" << static_cast<int>(alpha)
                      << " FCD=" << fcd_ms << "ms";
}

bool ConvergeQoe::GetQoeFeedback(uint8_t* path_id, int8_t* alpha, uint16_t* fcd_ms) const {
  if (data_size() < kDataSize) {
    RTC_LOG(LS_WARNING) << "[Converge-QoE-Decode] Insufficient data: " << data_size();
    return false;
  }
  
  const uint8_t* data = App::data();
  
  // Check version
  uint8_t version = data[0];
  if (version != kVersion) {
    RTC_LOG(LS_WARNING) << "[Converge-QoE-Decode] Unsupported version: " << static_cast<int>(version);
    return false;
  }
  
  // Decode data
  *path_id = data[1];
  *alpha = static_cast<int8_t>(data[2]);  // unsigned to signed
  *fcd_ms = (data[3] << 8) | data[4];
  
  RTC_LOG(LS_VERBOSE) << "[Converge-QoE-Decode] Path" << static_cast<int>(*path_id)
                      << " α=" << static_cast<int>(*alpha)
                      << " FCD=" << *fcd_ms << "ms";
  
  return true;
}

}  // namespace rtcp
}  // namespace webrtc

