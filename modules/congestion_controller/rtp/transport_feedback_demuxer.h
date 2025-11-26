/*
 *  Copyright (c) 2019 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */
#ifndef MODULES_CONGESTION_CONTROLLER_RTP_TRANSPORT_FEEDBACK_DEMUXER_H_
#define MODULES_CONGESTION_CONTROLLER_RTP_TRANSPORT_FEEDBACK_DEMUXER_H_

#include <map>
#include <utility>
#include <vector>

#include "api/sequence_checker.h"
#include "api/units/timestamp.h"
#include "modules/include/module_common_types_public.h"
#include "modules/rtp_rtcp/include/rtp_rtcp_defines.h"
#include "rtc_base/numerics/sequence_number_unwrapper.h"
#include "rtc_base/system/no_unique_address.h"

namespace webrtc {
// Forward declaration
class AugurLatencyStats;

// Implementation of StreamFeedbackProvider that provides a way for
// implementations of StreamFeedbackObserver to register for feedback callbacks
// for a given set of SSRCs.
// Registration methods need to be called from the same execution context
// (thread or task queue) and callbacks to
// StreamFeedbackObserver::OnPacketFeedbackVector will be made in that same
// context.
// TODO(tommi): This appears to be the only implementation of this interface.
// Do we need the interface?
class TransportFeedbackDemuxer final : public StreamFeedbackProvider {
 public:
  TransportFeedbackDemuxer();

  // Implements StreamFeedbackProvider interface
  void RegisterStreamFeedbackObserver(
      std::vector<uint32_t> ssrcs,
      StreamFeedbackObserver* observer) override;
  void DeRegisterStreamFeedbackObserver(
      StreamFeedbackObserver* observer) override;
  void AddPacket(const RtpPacketSendInfo& packet_info);
  void OnTransportFeedback(const rtcp::TransportFeedback& feedback);
  
  // Augur: Set latency stats for U1 calculation
  void SetAugurLatencyStats(AugurLatencyStats* latency_stats);

 private:
  RTC_NO_UNIQUE_ADDRESS SequenceChecker observer_checker_;
  RtpSequenceNumberUnwrapper seq_num_unwrapper_
      RTC_GUARDED_BY(&observer_checker_);
  std::map<int64_t, StreamFeedbackObserver::StreamPacketInfo> history_
      RTC_GUARDED_BY(&observer_checker_);

  // Maps a set of ssrcs to corresponding observer. Vectors are used rather than
  // set/map to ensure that the processing order is consistent independently of
  // the randomized ssrcs.
  std::vector<std::pair<std::vector<uint32_t>, StreamFeedbackObserver*>>
      observers_ RTC_GUARDED_BY(&observer_checker_);
  
  // Augur: Latency stats for U1 calculation (optional)
  // Note: Set once in constructor/initialization, then only read (thread-safe for reads)
  AugurLatencyStats* augur_latency_stats_ = nullptr;
  
  // Augur: Map transport_sequence_number (unwrapped) -> rtp_timestamp (frame_id)
  // This allows us to extract frame_id from TCC packet feedback without extension
  std::map<int64_t, uint32_t> transport_seq_to_rtp_timestamp_
      RTC_GUARDED_BY(&observer_checker_);
  
  // Augur: Accumulate frame feedbacks across multiple TCC feedbacks
  // Map: frame_id -> (stall_flag, has_been_acked, last_update_time)
  // This allows us to use the LAST (most accurate) stall_flag for each frame
  // Key: frame_id (RTP timestamp)
  // Value: tuple of (stall_flag, has_been_acked, last_update_time)
  // - stall_flag: the most recent stall_flag for this frame
  // - has_been_acked: whether OnFrameAcked has been called for this frame
  // - last_update_time: timestamp when this frame was last seen in a TCC feedback
  // We stop updating stall_flag after a timeout (2000ms) to avoid infinite updates
  struct PendingFrameFeedback {
    bool stall_flag;
    bool has_been_acked;
    Timestamp last_update_time;
    // Default constructor: initialize with default values
    // Note: Timestamp doesn't have default constructor, so we use MinusInfinity
    PendingFrameFeedback()
        : stall_flag(false), has_been_acked(false), last_update_time(Timestamp::MinusInfinity()) {}
    PendingFrameFeedback(bool stall, bool acked, Timestamp time)
        : stall_flag(stall), has_been_acked(acked), last_update_time(time) {}
  };
  std::map<uint32_t, PendingFrameFeedback> pending_frame_feedbacks_
      RTC_GUARDED_BY(&observer_checker_);
};
}  // namespace webrtc

#endif  // MODULES_CONGESTION_CONTROLLER_RTP_TRANSPORT_FEEDBACK_DEMUXER_H_
