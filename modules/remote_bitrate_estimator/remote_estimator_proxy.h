/*
 *  Copyright (c) 2015 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#ifndef MODULES_REMOTE_BITRATE_ESTIMATOR_REMOTE_ESTIMATOR_PROXY_H_
#define MODULES_REMOTE_BITRATE_ESTIMATOR_REMOTE_ESTIMATOR_PROXY_H_

#include <deque>
#include <functional>
#include <memory>
#include <vector>

#include "absl/types/optional.h"
#include "api/field_trials_view.h"
#include "api/rtp_headers.h"
#include "api/transport/network_control.h"
#include "api/units/data_size.h"
#include "api/units/time_delta.h"
#include "api/units/timestamp.h"
#include "modules/remote_bitrate_estimator/packet_arrival_map.h"
#include "modules/rtp_rtcp/source/rtcp_packet.h"
#include "modules/rtp_rtcp/source/rtcp_packet/transport_feedback.h"
#include "modules/rtp_rtcp/source/rtp_packet_received.h"
#include "rtc_base/numerics/sequence_number_unwrapper.h"
#include "rtc_base/synchronization/mutex.h"
#include <map>
#include <vector>

namespace webrtc {

// Class used when send-side BWE is enabled: This proxy is instantiated on the
// receive side. It buffers a number of receive timestamps and then sends
// transport feedback messages back too the send side.
class RemoteEstimatorProxy {
 public:
  // Used for sending transport feedback messages when send side
  // BWE is used.
  using TransportFeedbackSender = std::function<void(
      std::vector<std::unique_ptr<rtcp::RtcpPacket>> packets)>;
  RemoteEstimatorProxy(TransportFeedbackSender feedback_sender,
                       NetworkStateEstimator* network_state_estimator);
  ~RemoteEstimatorProxy();

  void IncomingPacket(const RtpPacketReceived& packet);

  // Sends periodic feedback if it is time to send it.
  // Returns time until next call to Process should be made.
  TimeDelta Process(Timestamp now);

  void OnBitrateChanged(int bitrate);
  void SetTransportOverhead(DataSize overhead_per_packet);

 private:
  void MaybeCullOldPackets(int64_t sequence_number, Timestamp arrival_time)
      RTC_EXCLUSIVE_LOCKS_REQUIRED(&lock_);
  void SendPeriodicFeedbacks() RTC_EXCLUSIVE_LOCKS_REQUIRED(&lock_);
  void SendFeedbackOnRequest(int64_t sequence_number,
                             const FeedbackRequest& feedback_request)
      RTC_EXCLUSIVE_LOCKS_REQUIRED(&lock_);

  // Returns a Transport Feedback packet with information about as many packets
  // that has been received between [`begin_sequence_number_incl`,
  // `end_sequence_number_excl`) that can fit in it. If `is_periodic_update`,
  // this represents sending a periodic feedback message, which will make it
  // update the `periodic_window_start_seq_` variable with the first packet that
  // was not included in the feedback packet, so that the next update can
  // continue from that sequence number.
  //
  // If no incoming packets were added, nullptr is returned.
  //
  // `include_timestamps` decide if the returned TransportFeedback should
  // include timestamps.
  std::unique_ptr<rtcp::TransportFeedback> MaybeBuildFeedbackPacket(
      bool include_timestamps,
      int64_t begin_sequence_number_inclusive,
      int64_t end_sequence_number_exclusive,
      bool is_periodic_update) RTC_EXCLUSIVE_LOCKS_REQUIRED(&lock_);

  const TransportFeedbackSender feedback_sender_;
  Timestamp last_process_time_;

  Mutex lock_;
  //  `network_state_estimator_` may be null.
  NetworkStateEstimator* const network_state_estimator_
      RTC_PT_GUARDED_BY(&lock_);
  uint32_t media_ssrc_ RTC_GUARDED_BY(&lock_);
  uint8_t feedback_packet_count_ RTC_GUARDED_BY(&lock_);
  SeqNumUnwrapper<uint16_t> unwrapper_ RTC_GUARDED_BY(&lock_);
  DataSize packet_overhead_ RTC_GUARDED_BY(&lock_);

  // The next sequence number that should be the start sequence number during
  // periodic reporting. Will be absl::nullopt before the first seen packet.
  absl::optional<int64_t> periodic_window_start_seq_ RTC_GUARDED_BY(&lock_);

  // Packet arrival times, by sequence number.
  PacketArrivalTimeMap packet_arrival_times_ RTC_GUARDED_BY(&lock_);

  TimeDelta send_interval_ RTC_GUARDED_BY(&lock_);
  bool send_periodic_feedback_ RTC_GUARDED_BY(&lock_);

  // Unwraps absolute send times.
  uint32_t previous_abs_send_time_ RTC_GUARDED_BY(&lock_);
  Timestamp abs_send_timestamp_ RTC_GUARDED_BY(&lock_);
  Timestamp last_arrival_time_with_abs_send_time_ RTC_GUARDED_BY(&lock_);

  // Augur ACT/SDP verification and stats
  int64_t total_packets_ RTC_GUARDED_BY(&lock_) = 0;
  int64_t packets_with_act_ RTC_GUARDED_BY(&lock_) = 0;
  int64_t last_act_stats_log_ms_ RTC_GUARDED_BY(&lock_) = 0;
  bool act_observed_ RTC_GUARDED_BY(&lock_) = false;
  
  // Augur: D2D delay statistics for periodic reporting
  int64_t last_d2d_stats_log_ms_ RTC_GUARDED_BY(&lock_) = 0;
  int64_t d2d_delay_sum_ms_ RTC_GUARDED_BY(&lock_) = 0;  // Sum of all D2D delays
  int64_t d2d_delay_count_ RTC_GUARDED_BY(&lock_) = 0;   // Count of D2D delay calculations
  int64_t d2d_stall_count_ RTC_GUARDED_BY(&lock_) = 0;   // Count of D2D delays > 1200ms (for comparison with U1 P(stall))

  // Augur extension: Frame-level feedback tracking
  // Track packet information for frame grouping and delay calculation
  struct PacketInfo {
    int64_t sequence_number = 0;
    Timestamp arrival_time = Timestamp::Zero();
    Timestamp send_time = Timestamp::Zero();  // From abs-send-time if available
    bool has_send_time = false;
    uint32_t rtp_timestamp = 0;  // RTP timestamp for frame grouping
    bool marker = false;  // RTP marker bit (indicates end of frame)
  };
  
  // Map: sequence_number -> PacketInfo
  // Used to track packet information for frame grouping and delay calculation
  std::map<int64_t, PacketInfo> packet_info_map_ RTC_GUARDED_BY(&lock_);
  
  // Augur extension: End-to-end delay tracking
  // Map: rtp_timestamp -> capture_time (from sender)
  // This is populated when we receive RTP packets with capture time information
  std::map<uint32_t, Timestamp> frame_capture_times_ RTC_GUARDED_BY(&lock_);
  
  // Map: rtp_timestamp -> render_time (at receiver)
  // This is populated when frames are rendered
  std::map<uint32_t, Timestamp> frame_render_times_ RTC_GUARDED_BY(&lock_);
  
  // CRITICAL FIX: Map to store ACT capture times by packet RTP timestamp
  // Key: packet.Timestamp() (from ACT extension)
  // Value: capture_time from ACT extension
  // This allows us to match ACT capture times with decodedImage.rtp_timestamp()
  // when generic_decoder reports capture time, ensuring RTP timestamp consistency
  std::map<uint32_t, Timestamp> act_capture_times_by_packet_ts_ RTC_GUARDED_BY(&lock_);
  
  // Augur: Track frames that have been feedbacked but may need stall_flag update
  // Key: frame_id (RTP timestamp)
  // Value: (stall_flag, marker_arrival_time)
  // Used to check if we need to send an update when d2d_delay_ms is calculated
  struct FeedbackedFrame {
    FeedbackedFrame() = delete;
    FeedbackedFrame(bool stall, Timestamp arrival_time)
        : stall_flag(stall), marker_arrival_time(arrival_time) {}
    bool stall_flag;  // The stall_flag that was sent in the first feedback
    Timestamp marker_arrival_time;  // When marker bit packet arrived
  };
  std::map<uint32_t, FeedbackedFrame> feedbacked_frames_ RTC_GUARDED_BY(&lock_);
  
  // Public API to set frame capture time (called from sender side)
  // This should be called when encoding a frame, with the RTP timestamp
  void SetFrameCaptureTime(uint32_t rtp_timestamp, Timestamp capture_time);
  
  // Public API to set frame render time (called from receiver side)
  // This should be called when rendering a frame, with the RTP timestamp
  void SetFrameRenderTime(uint32_t rtp_timestamp, Timestamp render_time);
  
  // Helper function to group packets by frame (using RTP timestamp)
  // Returns a map: frame_id (RTP timestamp) -> list of packets in that frame
  std::map<uint32_t, std::vector<PacketInfo>> GroupPacketsByFrame(
      const std::vector<PacketInfo>& packets)
      RTC_EXCLUSIVE_LOCKS_REQUIRED(&lock_);
  
  // Helper function to calculate network transmission delay for a frame
  // NOTE: This is NOT true end-to-end delay!
  // True E2E delay = capture_time + encode_time + network_delay + decode_time + render_time
  // Current: network_delay = arrival_time - send_time
  // Returns delay in milliseconds, or -1 if cannot calculate
  // See 端到端延迟计算说明.md for details on true end-to-end delay calculation
  int64_t CalculateFrameDelay(const std::vector<PacketInfo>& frame_packets)
      RTC_EXCLUSIVE_LOCKS_REQUIRED(&lock_);
  
  // Helper function to calculate true end-to-end delay for a frame
  // Returns delay in milliseconds, or -1 if cannot calculate
  // True E2E delay = render_time - capture_time
  int64_t CalculateEndToEndDelay(uint32_t rtp_timestamp)
      RTC_EXCLUSIVE_LOCKS_REQUIRED(&lock_);

  // Helper function to log detailed D2D timeline breakdown for a single frame.
  // This is purely for debugging high D2D latency and does not affect behavior.
  // It logs:
  //  - capture/render timestamps and total D2D delay (render - capture)
  //  - first/last packet arrival times for the frame and their span
  //  - network delay estimates using abs-send-time if available
  void LogFrameD2DTimeline(uint32_t frame_id,
                           const std::vector<PacketInfo>& frame_packets,
                           int64_t d2d_delay_ms)
      RTC_EXCLUSIVE_LOCKS_REQUIRED(&lock_);
};

}  // namespace webrtc

#endif  //  MODULES_REMOTE_BITRATE_ESTIMATOR_REMOTE_ESTIMATOR_PROXY_H_
