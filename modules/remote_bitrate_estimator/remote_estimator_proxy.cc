/*
 *  Copyright (c) 2015 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include "modules/remote_bitrate_estimator/remote_estimator_proxy.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <memory>
#include <utility>

#include "absl/types/optional.h"
#include "api/units/data_size.h"
#include "api/units/time_delta.h"
#include "modules/rtp_rtcp/source/rtcp_packet/remote_estimate.h"
#include "modules/rtp_rtcp/source/rtcp_packet/transport_feedback.h"
#include "modules/rtp_rtcp/source/rtp_header_extensions.h"
#include "modules/remote_bitrate_estimator/e2e_latency_registry.h"
#include "api/rtp_headers.h"  // For AbsoluteCaptureTime
#include "rtc_base/checks.h"
#include "rtc_base/logging.h"
#include "rtc_base/numerics/safe_minmax.h"
#include "system_wrappers/include/clock.h"
#include "system_wrappers/include/ntp_time.h"  // For NtpTime

namespace webrtc {
namespace {

constexpr TimeDelta kBackWindow = TimeDelta::Millis(500);
constexpr TimeDelta kMinInterval = TimeDelta::Millis(50);
constexpr TimeDelta kMaxInterval = TimeDelta::Millis(250);
constexpr TimeDelta kDefaultInterval = TimeDelta::Millis(100);

TimeDelta GetAbsoluteSendTimeDelta(uint32_t new_sendtime,
                                   uint32_t previous_sendtime) {
  static constexpr uint32_t kWrapAroundPeriod = 0x0100'0000;
  RTC_DCHECK_LT(new_sendtime, kWrapAroundPeriod);
  RTC_DCHECK_LT(previous_sendtime, kWrapAroundPeriod);
  uint32_t delta = (new_sendtime - previous_sendtime) % kWrapAroundPeriod;
  if (delta >= kWrapAroundPeriod / 2) {
    // absolute send time wraps around, thus treat deltas larger than half of
    // the wrap around period as negative.
    delta = (previous_sendtime - new_sendtime) % kWrapAroundPeriod;
    return TimeDelta::Micros(int64_t{delta} * -1'000'000 / (1 << 18));
  }
  return TimeDelta::Micros(int64_t{delta} * 1'000'000 / (1 << 18));
}
}  // namespace

RemoteEstimatorProxy::RemoteEstimatorProxy(
    TransportFeedbackSender feedback_sender,
    NetworkStateEstimator* network_state_estimator)
    : feedback_sender_(std::move(feedback_sender)),
      last_process_time_(Timestamp::MinusInfinity()),
      network_state_estimator_(network_state_estimator),
      media_ssrc_(0),
      feedback_packet_count_(0),
      packet_overhead_(DataSize::Zero()),
      send_interval_(kDefaultInterval),
      send_periodic_feedback_(true),
      previous_abs_send_time_(0),
      abs_send_timestamp_(Timestamp::Zero()),
      last_arrival_time_with_abs_send_time_(Timestamp::MinusInfinity()) {
  RTC_LOG(LS_INFO)
      << "Maximum interval between transport feedback RTCP messages: "
      << kMaxInterval;
  // Augur: Register E2E latency callbacks so decoder can report times.
  E2ELatencyRegistry::Instance().SetCallbacks(
      [this](uint32_t rtp_timestamp, Timestamp capture_time) {
        this->SetFrameCaptureTime(rtp_timestamp, capture_time);
      },
      [this](uint32_t rtp_timestamp, Timestamp render_time) {
        this->SetFrameRenderTime(rtp_timestamp, render_time);
      });
}

RemoteEstimatorProxy::~RemoteEstimatorProxy() {}

void RemoteEstimatorProxy::MaybeCullOldPackets(int64_t sequence_number,
                                               Timestamp arrival_time) {
  if (periodic_window_start_seq_ >=
          packet_arrival_times_.end_sequence_number() &&
      arrival_time - Timestamp::Zero() >= kBackWindow) {
    // Start new feedback packet, cull old packets.
    packet_arrival_times_.RemoveOldPackets(sequence_number,
                                           arrival_time - kBackWindow);
  }
}

void RemoteEstimatorProxy::IncomingPacket(const RtpPacketReceived& packet) {
  // Defer setting capture time to avoid locking re-entrancy (SetFrameCaptureTime also locks).
  bool defer_set_capture_time = false;
  uint32_t defer_capture_rtp_timestamp = 0;
  int64_t defer_capture_time_local_ms = 0;
  if (packet.arrival_time().IsInfinite()) {
    RTC_LOG(LS_WARNING) << "Arrival time not set.";
    return;
  }

  uint16_t seqnum = 0;
  absl::optional<FeedbackRequest> feedback_request;
  if (!packet.GetExtension<TransportSequenceNumber>(&seqnum) &&
      !packet.GetExtension<TransportSequenceNumberV2>(&seqnum,
                                                      &feedback_request)) {
    // This function expected to be called only for packets that have
    // TransportSequenceNumber rtp header extension, however malformed RTP
    // packet may contain unparsable TransportSequenceNumber.
    RTC_DCHECK(packet.HasExtension<TransportSequenceNumber>() ||
               packet.HasExtension<TransportSequenceNumberV2>())
        << " Expected transport sequence number.";
    return;
  }

  {
    MutexLock lock(&lock_);
    send_periodic_feedback_ = packet.HasExtension<TransportSequenceNumber>();

    media_ssrc_ = packet.Ssrc();
    int64_t seq = unwrapper_.Unwrap(seqnum);

    // Augur: update ACT observation and packet counters
    total_packets_++;
    if (packet.HasExtension<AbsoluteCaptureTimeExtension>()) {
      packets_with_act_++;
      if (!act_observed_) {
        act_observed_ = true;
        RTC_LOG(LS_INFO) << "[Augur-ACT] ACT extension observed on incoming RTP. "
                         << "Treat as negotiated via SDP extmap.";
      }
    }

    if (send_periodic_feedback_) {
      MaybeCullOldPackets(seq, packet.arrival_time());

      if (!periodic_window_start_seq_ || seq < *periodic_window_start_seq_) {
        periodic_window_start_seq_ = seq;
      }
    }

    // We are only interested in the first time a packet is received.
    if (packet_arrival_times_.has_received(seq)) {
      return;
    }

    packet_arrival_times_.AddPacket(seq, packet.arrival_time());

    // Limit the range of sequence numbers to send feedback for.
    if (periodic_window_start_seq_ <
        packet_arrival_times_.begin_sequence_number()) {
      periodic_window_start_seq_ = packet_arrival_times_.begin_sequence_number();
    }

    if (feedback_request.has_value()) {
      // Send feedback packet immediately.
      SendFeedbackOnRequest(seq, *feedback_request);
    }

    absl::optional<uint32_t> absolute_send_time_24bits =
        packet.GetExtension<AbsoluteSendTime>();
    
    // Augur extension: Extract Absolute Capture Time from RTP extension
    // Re-enabled with performance monitoring and debugging
    // First check if extension exists to avoid unnecessary parsing
    absl::optional<AbsoluteCaptureTime> absolute_capture_time = absl::nullopt;
    if (packet.HasExtension<AbsoluteCaptureTimeExtension>()) {
      absolute_capture_time = packet.GetExtension<AbsoluteCaptureTimeExtension>();
    }
    
    // Augur extension: Track packet information for frame grouping and delay calculation
    PacketInfo packet_info;
    packet_info.sequence_number = seq;
    packet_info.arrival_time = packet.arrival_time();
    packet_info.rtp_timestamp = packet.Timestamp();
    packet_info.marker = packet.Marker();
    
    // Extract send time from abs-send-time extension
    if (absolute_send_time_24bits.has_value()) {
      if (packet.arrival_time() - last_arrival_time_with_abs_send_time_ <
          TimeDelta::Seconds(10)) {
        abs_send_timestamp_ += GetAbsoluteSendTimeDelta(
            *absolute_send_time_24bits, previous_abs_send_time_);
      } else {
        abs_send_timestamp_ = packet.arrival_time();
      }
      last_arrival_time_with_abs_send_time_ = packet.arrival_time();
      previous_abs_send_time_ = *absolute_send_time_24bits;
      packet_info.send_time = abs_send_timestamp_;
      packet_info.has_send_time = true;
    } else {
      packet_info.send_time = Timestamp::Zero();
      packet_info.has_send_time = false;
    }
    
    // Augur extension: Extract capture time from Absolute Capture Time extension.
    // NOTE: Do NOT call SetFrameCaptureTime() while holding lock_ to avoid deadlock.
    if (absolute_capture_time.has_value()) {
      // Performance monitoring: Track ACT extraction frequency
      static int64_t act_extraction_count = 0;
      static int64_t last_act_log_time_ms = 0;
      static Clock* cached_clock = nullptr;
      act_extraction_count++;
      
      // Cache clock instance to avoid repeated GetRealTimeClock() calls
      if (cached_clock == nullptr) {
        cached_clock = Clock::GetRealTimeClock();
      }
      
      // Validate ACT data
      if (absolute_capture_time->absolute_capture_timestamp == 0) {
        RTC_LOG(LS_WARNING) << "[Augur-ACT] Invalid ACT timestamp (0) for rtp_ts=" 
                            << packet_info.rtp_timestamp;
        // Skip processing invalid ACT
      } else {
        // Convert NTP timestamp (64-bit UQ32.32) to milliseconds
        // absolute_capture_timestamp is in NTP format (seconds in high 32 bits, fractional in low 32 bits)
        NtpTime ntp_capture_time(absolute_capture_time->absolute_capture_timestamp);
        int64_t capture_time_ntp_ms = ntp_capture_time.ToMs();
        
        // Convert NTP time to local time using clock offset
        // Note: We need to get the clock offset from RTCP SR, but for now we use a simple approach:
        // If we have RTCP SR synchronization, we can use ntp_offset_ similar to generic_decoder.cc
        // For now, we'll store the NTP time and convert it later when we have clock sync
        // Or we can use the current clock to estimate the offset
        int64_t current_ntp_ms = cached_clock->CurrentNtpInMilliseconds();
        int64_t current_local_ms = cached_clock->TimeInMilliseconds();
        int64_t ntp_offset_ms = current_ntp_ms - current_local_ms;
        
        // Convert sender's NTP capture time to receiver's local time
        // This is an approximation - ideally we should use RTCP SR to get accurate offset
        int64_t capture_time_local_ms = capture_time_ntp_ms - ntp_offset_ms;
        
        // Validate converted time (should be reasonable, not too far in past/future)
        int64_t time_diff_ms = current_local_ms - capture_time_local_ms;
        if (time_diff_ms < -60000 || time_diff_ms > 60000) {
          // Capture time is more than 1 minute away from current time - likely invalid
          RTC_LOG(LS_WARNING) << "[Augur-ACT] Suspicious capture time: rtp_ts=" 
                              << packet_info.rtp_timestamp
                              << ", capture_ms=" << capture_time_local_ms
                              << ", current_ms=" << current_local_ms
                              << ", diff_ms=" << time_diff_ms;
          // Still store it, but log warning
        }
        
        // Defer storing capture time after releasing lock_ to avoid re-locking.
        defer_set_capture_time = true;
        defer_capture_rtp_timestamp = packet_info.rtp_timestamp;
        defer_capture_time_local_ms = capture_time_local_ms;
        
        // Limit logging frequency: log every 30 frames (about 1 second at 30fps) or every 5 seconds
        int64_t now_ms = current_local_ms;
        if (now_ms - last_act_log_time_ms > 5000 || act_extraction_count % 30 == 0) {
          RTC_LOG(LS_INFO) << "[Augur-ACT] Extracted ACT: rtp_ts=" << packet_info.rtp_timestamp
                           << ", ntp_ms=" << capture_time_ntp_ms
                           << ", local_ms=" << capture_time_local_ms
                           << ", offset_ms=" << ntp_offset_ms
                           << ", count=" << act_extraction_count;
          last_act_log_time_ms = now_ms;
        }
      }
    }
    
    // Store packet information
    packet_info_map_[seq] = packet_info;
    
    // Clean up old entries (keep only recent packets, similar to packet_arrival_times_)
    if (packet_info_map_.size() > 1000) {  // Limit map size
      auto it = packet_info_map_.begin();
      while (it != packet_info_map_.end() && 
             it->first < seq - 1000) {
        it = packet_info_map_.erase(it);
      }
    }
    
    if (network_state_estimator_ && absolute_send_time_24bits.has_value()) {
      PacketResult packet_result;
      packet_result.receive_time = packet.arrival_time();
      packet_result.sent_packet.send_time = abs_send_timestamp_;
      packet_result.sent_packet.size =
          DataSize::Bytes(packet.size()) + packet_overhead_;
      packet_result.sent_packet.sequence_number = seq;
      network_state_estimator_->OnReceivedPacket(packet_result);
    }
  }  // end inner lock scope, lock_ released here

  // After releasing lock_, perform deferred operations that acquire lock_ internally.
  if (defer_set_capture_time) {
    SetFrameCaptureTime(defer_capture_rtp_timestamp,
                        Timestamp::Millis(defer_capture_time_local_ms));
  }

  // Periodic ACT stats logging (every 10 seconds)
  {
    MutexLock lock(&lock_);
    int64_t now_ms = Clock::GetRealTimeClock()->TimeInMilliseconds();
    if (last_act_stats_log_ms_ == 0) {
      last_act_stats_log_ms_ = now_ms;
    }
    if (now_ms - last_act_stats_log_ms_ > 10000) {
      double ratio = (total_packets_ > 0)
                         ? (100.0 * static_cast<double>(packets_with_act_) /
                            static_cast<double>(total_packets_))
                         : 0.0;
      RTC_LOG(LS_INFO) << "[Augur-ACT-Stats] packets_total=" << total_packets_
                       << ", packets_with_act=" << packets_with_act_
                       << " (" << ratio << "%)"
                       << ", capture_map_size=" << frame_capture_times_.size()
                       << ", render_map_size=" << frame_render_times_.size();
      last_act_stats_log_ms_ = now_ms;
      // Do not reset counters to observe cumulative; if needed, we can add windowed stats later.
    }
  }
}

TimeDelta RemoteEstimatorProxy::Process(Timestamp now) {
  MutexLock lock(&lock_);
  if (!send_periodic_feedback_) {
    // If TransportSequenceNumberV2 has been received in one packet,
    // PeriodicFeedback is disabled for the rest of the call.
    return TimeDelta::PlusInfinity();
  }
  Timestamp next_process_time = last_process_time_ + send_interval_;
  if (now >= next_process_time) {
    last_process_time_ = now;
    SendPeriodicFeedbacks();
    return send_interval_;
  }

  return next_process_time - now;
}

void RemoteEstimatorProxy::OnBitrateChanged(int bitrate_bps) {
  // TwccReportSize = Ipv4(20B) + UDP(8B) + SRTP(10B) +
  // AverageTwccReport(30B)
  // TwccReport size at 50ms interval is 24 byte.
  // TwccReport size at 250ms interval is 36 byte.
  // AverageTwccReport = (TwccReport(50ms) + TwccReport(250ms)) / 2
  constexpr DataSize kTwccReportSize = DataSize::Bytes(20 + 8 + 10 + 30);
  constexpr DataRate kMinTwccRate = kTwccReportSize / kMaxInterval;

  // Let TWCC reports occupy 5% of total bandwidth.
  DataRate twcc_bitrate = DataRate::BitsPerSec(0.05 * bitrate_bps);

  // Check upper send_interval bound by checking bitrate to avoid overflow when
  // dividing by small bitrate, in particular avoid dividing by zero bitrate.
  TimeDelta send_interval =
      twcc_bitrate <= kMinTwccRate
          ? kMaxInterval
          : std::max(kTwccReportSize / twcc_bitrate, kMinInterval);

  MutexLock lock(&lock_);
  send_interval_ = send_interval;
}

void RemoteEstimatorProxy::SetTransportOverhead(DataSize overhead_per_packet) {
  MutexLock lock(&lock_);
  packet_overhead_ = overhead_per_packet;
}

void RemoteEstimatorProxy::SendPeriodicFeedbacks() {
  // `periodic_window_start_seq_` is the first sequence number to include in
  // the current feedback packet. Some older may still be in the map, in case
  // a reordering happens and we need to retransmit them.
  if (!periodic_window_start_seq_)
    return;

  std::unique_ptr<rtcp::RemoteEstimate> remote_estimate;
  if (network_state_estimator_) {
    absl::optional<NetworkStateEstimate> state_estimate =
        network_state_estimator_->GetCurrentEstimate();
    if (state_estimate) {
      remote_estimate = std::make_unique<rtcp::RemoteEstimate>();
      remote_estimate->SetEstimate(state_estimate.value());
    }
  }

  int64_t packet_arrival_times_end_seq =
      packet_arrival_times_.end_sequence_number();
  while (periodic_window_start_seq_ < packet_arrival_times_end_seq) {
    auto feedback_packet = MaybeBuildFeedbackPacket(
        /*include_timestamps=*/true, *periodic_window_start_seq_,
        packet_arrival_times_end_seq,
        /*is_periodic_update=*/true);

    if (feedback_packet == nullptr) {
      break;
    }

    RTC_DCHECK(feedback_sender_ != nullptr);

    std::vector<std::unique_ptr<rtcp::RtcpPacket>> packets;
    if (remote_estimate) {
      packets.push_back(std::move(remote_estimate));
    }
    packets.push_back(std::move(feedback_packet));

    feedback_sender_(std::move(packets));
    // Note: Don't erase items from packet_arrival_times_ after sending, in
    // case they need to be re-sent after a reordering. Removal will be
    // handled by OnPacketArrival once packets are too old.
  }
}

void RemoteEstimatorProxy::SendFeedbackOnRequest(
    int64_t sequence_number,
    const FeedbackRequest& feedback_request) {
  if (feedback_request.sequence_count == 0) {
    return;
  }

  int64_t first_sequence_number =
      sequence_number - feedback_request.sequence_count + 1;

  auto feedback_packet = MaybeBuildFeedbackPacket(
      feedback_request.include_timestamps, first_sequence_number,
      sequence_number + 1, /*is_periodic_update=*/false);

  // Even though this is called when a packet has just been added,
  // no feedback may be produced when that new packet is too old.
  if (feedback_packet == nullptr) {
    return;
  }

  // Clear up to the first packet that is included in this feedback packet.
  packet_arrival_times_.EraseTo(first_sequence_number);

  RTC_DCHECK(feedback_sender_ != nullptr);
  std::vector<std::unique_ptr<rtcp::RtcpPacket>> packets;
  packets.push_back(std::move(feedback_packet));
  feedback_sender_(std::move(packets));
}

std::unique_ptr<rtcp::TransportFeedback>
RemoteEstimatorProxy::MaybeBuildFeedbackPacket(
    bool include_timestamps,
    int64_t begin_sequence_number_inclusive,
    int64_t end_sequence_number_exclusive,
    bool is_periodic_update) {
  RTC_DCHECK_LT(begin_sequence_number_inclusive, end_sequence_number_exclusive);

  int64_t start_seq =
      packet_arrival_times_.clamp(begin_sequence_number_inclusive);

  int64_t end_seq = packet_arrival_times_.clamp(end_sequence_number_exclusive);

  // Create the packet on demand, as it's not certain that there are packets
  // in the range that have been received.
  std::unique_ptr<rtcp::TransportFeedback> feedback_packet;

  int64_t next_sequence_number = begin_sequence_number_inclusive;

  for (int64_t seq = start_seq; seq < end_seq; ++seq) {
    PacketArrivalTimeMap::PacketArrivalTime packet =
        packet_arrival_times_.FindNextAtOrAfter(seq);
    seq = packet.sequence_number;
    if (seq >= end_seq) {
      break;
    }

    if (feedback_packet == nullptr) {
      feedback_packet =
          std::make_unique<rtcp::TransportFeedback>(include_timestamps);
      feedback_packet->SetMediaSsrc(media_ssrc_);

      // It should be possible to add `seq` to this new `feedback_packet`,
      // If difference between `seq` and `begin_sequence_number_inclusive`,
      // is too large, discard reporting too old missing packets.
      static constexpr int kMaxMissingSequenceNumbers = 0x7FFE;
      int64_t base_sequence_number = std::max(begin_sequence_number_inclusive,
                                              seq - kMaxMissingSequenceNumbers);

      // Base sequence number is the expected first sequence number. This is
      // known, but we might not have actually received it, so the base time
      // shall be the time of the first received packet in the feedback.
      feedback_packet->SetBase(static_cast<uint16_t>(base_sequence_number),
                               packet.arrival_time);
      feedback_packet->SetFeedbackSequenceNumber(feedback_packet_count_++);

      if (!feedback_packet->AddReceivedPacket(static_cast<uint16_t>(seq),
                                              packet.arrival_time)) {
        // Could not add a single received packet to the feedback.
        RTC_DCHECK_NOTREACHED()
            << "Failed to create an RTCP transport feedback with base sequence "
               "number "
            << base_sequence_number << " and 1st received " << seq;
        periodic_window_start_seq_ = seq;
        return nullptr;
      }
    } else {
      if (!feedback_packet->AddReceivedPacket(static_cast<uint16_t>(seq),
                                              packet.arrival_time)) {
        // Could not add timestamp, feedback packet might be full. Return and
        // try again with a fresh packet.
        break;
      }
    }

    next_sequence_number = seq + 1;
  }
  if (is_periodic_update) {
    periodic_window_start_seq_ = next_sequence_number;
  }
  
  // Augur extension: Set frame feedback extension if feedback packet was created
  // Group packets by frame and set extension for each frame
  if (feedback_packet != nullptr && next_sequence_number > begin_sequence_number_inclusive) {
    // Collect all packet information in this feedback
    std::vector<PacketInfo> all_packets;
    int64_t last_seq = next_sequence_number - 1;
    
    // Collect all packets in this feedback
    for (int64_t seq = start_seq; seq < end_seq && seq <= last_seq; ++seq) {
      if (packet_arrival_times_.has_received(seq)) {
        // Get packet info from map
        auto info_it = packet_info_map_.find(seq);
        if (info_it != packet_info_map_.end()) {
          all_packets.push_back(info_it->second);
        } else {
          // Fallback: create basic info if not in map
          PacketInfo info;
          info.sequence_number = seq;
          info.arrival_time = packet_arrival_times_.get(seq);
          info.send_time = Timestamp::Zero();
          info.has_send_time = false;
          info.rtp_timestamp = 0;
          info.marker = false;
          all_packets.push_back(info);
        }
      }
    }
    
    if (!all_packets.empty()) {
      // Group packets by frame (using RTP timestamp)
      std::map<uint32_t, std::vector<PacketInfo>> frames = GroupPacketsByFrame(all_packets);
      
      // For each frame, set extension fields
      // Note: Currently we set extension for the last frame in the feedback
      // In the future, we might need to send multiple feedback packets for multiple frames
      if (!frames.empty()) {
        // Get the last frame (most recent)
        auto last_frame_it = frames.rbegin();
        uint32_t frame_id = last_frame_it->first;  // RTP timestamp as frame_id
        const std::vector<PacketInfo>& frame_packets = last_frame_it->second;
        
        // Debug: Show all frame RTP timestamps in this feedback and packet details
        std::string frame_ids_str;
        int frame_idx = 0;
        for (auto it = frames.rbegin(); it != frames.rend() && frame_idx < 5; ++it, ++frame_idx) {
          if (frame_idx > 0) frame_ids_str += ", ";
          frame_ids_str += std::to_string(it->first);
        }
        // Show packet RTP timestamps in the selected frame
        std::string packet_rtp_str;
        for (size_t i = 0; i < frame_packets.size() && i < 3; ++i) {
          if (i > 0) packet_rtp_str += ", ";
          packet_rtp_str += std::to_string(frame_packets[i].rtp_timestamp);
        }
        RTC_LOG(LS_INFO) << "[Augur] Feedback frames: total=" << frames.size() 
                            << ", selected_frame_id=" << frame_id
                            << ", frame_rtp_timestamps=[" << frame_ids_str << "]"
                            << ", selected_frame_packets=" << frame_packets.size()
                            << ", packet_rtp_timestamps=[" << packet_rtp_str << "]";
        
        // Calculate network transmission delay for this frame
        // NOTE: This is network delay, not true end-to-end delay
        // True E2E delay = capture_time + encode_time + network_delay + decode_time + render_time
        int64_t network_delay_ms = CalculateFrameDelay(frame_packets);
        
        // Calculate D2D (Device-to-Device) delay: render_time - capture_time
        // Try the selected frame first, but if it's not rendered yet, try to find a rendered frame
        int64_t d2d_delay_ms = CalculateEndToEndDelay(frame_id);
        uint32_t d2d_frame_id = frame_id;
        bool has_capture = (frame_capture_times_.find(frame_id) != frame_capture_times_.end());
        bool has_render = (frame_render_times_.find(frame_id) != frame_render_times_.end());
        
        // If selected frame doesn't have both capture and render time, try to find a recent rendered frame
        if (d2d_delay_ms < 0 && !frame_render_times_.empty()) {
          // Look for the most recent rendered frame that also has capture time
          for (auto it = frame_render_times_.rbegin(); it != frame_render_times_.rend(); ++it) {
            uint32_t candidate_rtp = it->first;
            if (frame_capture_times_.find(candidate_rtp) != frame_capture_times_.end()) {
              // Found a frame with both capture and render time
              d2d_delay_ms = CalculateEndToEndDelay(candidate_rtp);
              d2d_frame_id = candidate_rtp;
              has_capture = true;
              has_render = true;
              RTC_LOG(LS_VERBOSE) << "[Augur] Using alternative frame for D2D: rtp_ts=" << candidate_rtp;
              break;
            }
          }
        }
        
        // Debug: Show sample RTP timestamps from maps to help diagnose mismatch
        std::string capture_samples, render_samples;
        int sample_count = 0;
        for (auto it = frame_capture_times_.rbegin(); 
             it != frame_capture_times_.rend() && sample_count < 3; ++it, ++sample_count) {
          if (sample_count > 0) capture_samples += ", ";
          capture_samples += std::to_string(it->first);
        }
        sample_count = 0;
        for (auto it = frame_render_times_.rbegin(); 
             it != frame_render_times_.rend() && sample_count < 3; ++it, ++sample_count) {
          if (sample_count > 0) render_samples += ", ";
          render_samples += std::to_string(it->first);
        }
        
        RTC_LOG(LS_INFO) << "[Augur] D2D lookup: selected_frame_id=" << frame_id
                            << ", d2d_frame_id=" << d2d_frame_id
                            << ", has_capture=" << has_capture 
                            << ", has_render=" << has_render
                            << ", capture_map_size=" << frame_capture_times_.size()
                            << ", render_map_size=" << frame_render_times_.size()
                            << ", recent_capture_rtp=[" << capture_samples << "]"
                            << ", recent_render_rtp=[" << render_samples << "]";
        
        // stall_flag is fixed to 0 for now (as per user's requirement)
        bool stall_flag = false;
        
        // Set extension fields
        feedback_packet->SetFrameFeedbackExtension(frame_id, stall_flag);
        
        RTC_LOG(LS_INFO) << "[Augur] Set frame feedback extension: frame_id=" 
                            << frame_id << " (RTP timestamp)"
                            << ", stall_flag=" << stall_flag
                            << ", network_delay_ms=" << network_delay_ms;
        if (d2d_delay_ms >= 0) {
          RTC_LOG(LS_INFO) << "[Augur]   D2D delay (render_time - capture_time): " << d2d_delay_ms << "ms"
                           << " [frame_rtp=" << d2d_frame_id << "]";
        } else {
          RTC_LOG(LS_INFO) << "[Augur]   D2D delay: N/A (missing capture_time or render_time)"
                           << " [selected_frame=" << frame_id 
                           << ", has_capture=" << has_capture << ", has_render=" << has_render << "]";
        }
        RTC_LOG(LS_VERBOSE) << "[Augur]   packets=" << frame_packets.size()
                            << ", total_frames=" << frames.size();
      }
    }
  }
  
  return feedback_packet;
}

// Augur extension: Helper functions for frame feedback

std::map<uint32_t, std::vector<RemoteEstimatorProxy::PacketInfo>>
RemoteEstimatorProxy::GroupPacketsByFrame(const std::vector<PacketInfo>& packets) {
  std::map<uint32_t, std::vector<PacketInfo>> frames;
  
  // Group packets by RTP timestamp (same timestamp = same frame)
  for (const auto& packet : packets) {
    frames[packet.rtp_timestamp].push_back(packet);
  }
  
  return frames;
}

int64_t RemoteEstimatorProxy::CalculateFrameDelay(
    const std::vector<PacketInfo>& frame_packets) {
  if (frame_packets.empty()) {
    return -1;
  }
  
  // Calculate network transmission delay for the frame
  // NOTE: This is NOT true end-to-end delay!
  // 
  // True end-to-end delay = capture_time + encode_time + network_delay + decode_time + render_time
  // Current calculation: network_delay = arrival_time - send_time
  //
  // Where:
  // - send_time: packet sent to network (from abs-send-time extension)
  //   This does NOT include capture/encode time at sender
  // - arrival_time: packet arrived at receiver
  //   This does NOT include decode/render time at receiver
  //
  // To calculate true end-to-end delay, we need:
  // 1. capture_time: when frame was captured at sender (not available in current implementation)
  // 2. render_time: when frame was rendered at receiver (not available in current implementation)
  // 3. True E2E delay = render_time - capture_time
  //
  // See 端到端延迟计算说明.md for details on how to implement true end-to-end delay.
  
  int64_t max_delay_ms = -1;
  int64_t min_delay_ms = -1;
  
  for (const auto& packet : frame_packets) {
    if (packet.has_send_time) {
      // Calculate network transmission delay: arrival_time - send_time
      TimeDelta delay = packet.arrival_time - packet.send_time;
      int64_t delay_ms = delay.ms();
      
      if (max_delay_ms < 0 || delay_ms > max_delay_ms) {
        max_delay_ms = delay_ms;
      }
      if (min_delay_ms < 0 || delay_ms < min_delay_ms) {
        min_delay_ms = delay_ms;
      }
    }
  }
  
  // Return max delay (worst case network transmission delay)
  if (max_delay_ms >= 0) {
    return max_delay_ms;
  }
  
  return -1;  // Cannot calculate (no send time available)
}

// Augur extension: End-to-end delay calculation

void RemoteEstimatorProxy::SetFrameCaptureTime(uint32_t rtp_timestamp,
                                               Timestamp capture_time) {
  // Performance monitoring: Track call frequency and map size
  static int64_t set_capture_time_count = 0;
  static int64_t last_perf_log_time_ms = 0;
  set_capture_time_count++;
  
  {
    MutexLock lock(&lock_);
    
    // Check if this RTP timestamp already exists (avoid unnecessary map operations)
    auto existing_it = frame_capture_times_.find(rtp_timestamp);
    if (existing_it != frame_capture_times_.end()) {
      // Update existing entry (cheaper than insert_or_assign)
      existing_it->second = capture_time;
    } else {
      // Insert new entry
      frame_capture_times_.insert_or_assign(rtp_timestamp, capture_time);
    }
    
    size_t map_size = frame_capture_times_.size();
    
    // Performance monitoring: Log map size periodically
    int64_t now_ms = Clock::GetRealTimeClock()->TimeInMilliseconds();
    if (now_ms - last_perf_log_time_ms > 10000) {  // Every 10 seconds
      RTC_LOG(LS_INFO) << "[Augur-ACT-Perf] SetFrameCaptureTime: count=" 
                       << set_capture_time_count
                       << ", map_size=" << map_size;
      last_perf_log_time_ms = now_ms;
    }
    
    // Clean up old entries periodically (every 200 frames to reduce overhead)
    // Only cleanup if map is getting large
    static int cleanup_counter = 0;
    if (++cleanup_counter % 200 == 0 && map_size > 1000) {
      // Remove entries older than 10 seconds
      // Note: map is ordered by key (rtp_timestamp), not by value (time)
      // So we need to check all entries, but limit iterations
      Timestamp cutoff =
          Clock::GetRealTimeClock()->CurrentTime() - TimeDelta::Seconds(10);
      auto it = frame_capture_times_.begin();
      size_t checked = 0;
      size_t removed = 0;
      const size_t max_check = 500;  // Increased limit for more thorough cleanup
      while (it != frame_capture_times_.end() && checked < max_check) {
        if (it->second < cutoff) {
          it = frame_capture_times_.erase(it);
          removed++;
        } else {
          ++it;
        }
        ++checked;
      }
      
      // Log cleanup if significant
      if (removed > 0) {
        RTC_LOG(LS_VERBOSE) << "[Augur-ACT] Cleaned up " << removed 
                            << " old capture time entries, remaining=" 
                            << frame_capture_times_.size();
      }
    }
    
    // Emergency cleanup: if map grows too large, aggressively clean
    if (map_size > 5000) {
      RTC_LOG(LS_WARNING) << "[Augur-ACT] Map size too large (" << map_size 
                          << "), performing emergency cleanup";
      Timestamp cutoff =
          Clock::GetRealTimeClock()->CurrentTime() - TimeDelta::Seconds(5);
      auto it = frame_capture_times_.begin();
      while (it != frame_capture_times_.end() && frame_capture_times_.size() > 1000) {
        if (it->second < cutoff) {
          it = frame_capture_times_.erase(it);
        } else {
          ++it;
        }
      }
    }
  }  // Release lock early
  
  // Limit verbose logging: only log every 100th call
  static int64_t verbose_log_counter = 0;
  if (++verbose_log_counter % 100 == 0) {
    RTC_LOG(LS_VERBOSE) << "[Augur] Set frame capture time: rtp_timestamp=" 
                        << rtp_timestamp << ", capture_time=" << capture_time.ms() << "ms";
  }
}

void RemoteEstimatorProxy::SetFrameRenderTime(uint32_t rtp_timestamp,
                                              Timestamp render_time) {
  {
    MutexLock lock(&lock_);
    frame_render_times_.insert_or_assign(rtp_timestamp, render_time);
    
    // Clean up old entries periodically (every 100 frames to reduce overhead)
    static int cleanup_counter = 0;
    if (++cleanup_counter % 100 == 0 && frame_render_times_.size() > 500) {
      // Remove entries older than 10 seconds
      // Note: map is ordered by key (rtp_timestamp), not by value (time)
      // So we need to check all entries, but limit iterations
      Timestamp cutoff =
          Clock::GetRealTimeClock()->CurrentTime() - TimeDelta::Seconds(10);
      auto it = frame_render_times_.begin();
      size_t checked = 0;
      const size_t max_check = 200;  // Limit cleanup iterations
      while (it != frame_render_times_.end() && checked < max_check) {
        if (it->second < cutoff) {
          it = frame_render_times_.erase(it);
        } else {
          ++it;
        }
        ++checked;
      }
    }
    // Try to calculate D2D delay if we have both capture and render time
    int64_t d2d_delay = CalculateEndToEndDelay(rtp_timestamp);
    if (d2d_delay >= 0) {
      RTC_LOG(LS_INFO) << "[Augur] D2D delay (render_time - capture_time): rtp_timestamp=" 
                       << rtp_timestamp << ", delay_ms=" << d2d_delay;
    }
  }  // Release lock after calculation
  
  RTC_LOG(LS_INFO) << "[Augur] Set frame render time: rtp_timestamp=" 
                      << rtp_timestamp << ", render_time=" << render_time.ms() << "ms";
}

int64_t RemoteEstimatorProxy::CalculateEndToEndDelay(uint32_t rtp_timestamp) {
  // Calculate D2D (Device-to-Device) delay: render_time - capture_time
  // This is the true end-to-end delay from capture to render
  // NOTE: We require EXACT RTP timestamp match - no tolerance matching
  
  auto capture_it = frame_capture_times_.find(rtp_timestamp);
  auto render_it = frame_render_times_.find(rtp_timestamp);
  
  if (capture_it == frame_capture_times_.end() || 
      render_it == frame_render_times_.end()) {
    // Exact match not found - log detailed info for debugging
    if (capture_it == frame_capture_times_.end() && render_it == frame_render_times_.end()) {
      RTC_LOG(LS_VERBOSE) << "[Augur] D2D calculation failed: exact RTP timestamp " 
                          << rtp_timestamp << " not found in both capture and render maps";
    } else if (capture_it == frame_capture_times_.end()) {
      RTC_LOG(LS_VERBOSE) << "[Augur] D2D calculation failed: exact RTP timestamp " 
                          << rtp_timestamp << " not found in capture map (render found)";
    } else {
      RTC_LOG(LS_VERBOSE) << "[Augur] D2D calculation failed: exact RTP timestamp " 
                          << rtp_timestamp << " not found in render map (capture found)";
    }
    return -1;  // Cannot calculate (missing capture_time or render_time)
  }
  
  Timestamp capture_time = capture_it->second;
  Timestamp render_time = render_it->second;
  
  // Calculate D2D delay: render_time - capture_time
  TimeDelta d2d_delay = render_time - capture_time;
  int64_t d2d_delay_ms = d2d_delay.ms();
  
  if (d2d_delay_ms < 0) {
    RTC_LOG(LS_WARNING) << "[Augur] Negative D2D delay: rtp_timestamp=" 
                        << rtp_timestamp << ", delay_ms=" << d2d_delay_ms
                        << " (capture_time=" << capture_time.ms() 
                        << ", render_time=" << render_time.ms() << ")";
    return -1;
  }
  
  return d2d_delay_ms;
}

}  // namespace webrtc

