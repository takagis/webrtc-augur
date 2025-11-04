/*
 *  Converge Multipath Scheduler - QoE Feedback via RTCP APP
 *
 *  This file implements the RTCP APP packet for Converge QoE feedback.
 *  The receiver sends alpha (slow path performance) and FCD (Frame Construction Delay)
 *  back to the sender for dynamic packet allocation adjustment.
 */

#ifndef MODULES_RTP_RTCP_SOURCE_RTCP_PACKET_CONVERGE_QOE_H_
#define MODULES_RTP_RTCP_SOURCE_RTCP_PACKET_CONVERGE_QOE_H_

#include <stddef.h>
#include <stdint.h>

#include "modules/rtp_rtcp/source/rtcp_packet/app.h"

namespace webrtc {
namespace rtcp {

// Converge QoE feedback packet
// Format: APP packet with name "CVQE"
// Data: [version(1) | path_id(1) | alpha(1) | fcd_ms_high(1) | fcd_ms_low(1)]
class ConvergeQoe : public App {
 public:
  static constexpr uint32_t kName = NameToInt("CVQE");
  static constexpr uint8_t kVersion = 1;
  static constexpr size_t kDataSize = 5;  // version + path_id + alpha + fcd(2 bytes)

  ConvergeQoe();
  ~ConvergeQoe() override = default;

  // Set QoE feedback data
  // path_id: slow path ID (0 or 1)
  // alpha: early/late packet count (positive = early, negative = late)
  // fcd_ms: Frame Construction Delay in milliseconds
  void SetQoeFeedback(uint8_t path_id, int8_t alpha, uint16_t fcd_ms);

  // Get QoE feedback data
  // Returns true if data is valid
  bool GetQoeFeedback(uint8_t* path_id, int8_t* alpha, uint16_t* fcd_ms) const;

 private:
  uint8_t path_id_;
  int8_t alpha_;
  uint16_t fcd_ms_;
  bool has_data_;
};

}  // namespace rtcp
}  // namespace webrtc

#endif  // MODULES_RTP_RTCP_SOURCE_RTCP_PACKET_CONVERGE_QOE_H_

