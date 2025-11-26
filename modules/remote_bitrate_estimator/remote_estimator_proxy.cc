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
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iterator>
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
constexpr int64_t kAugurD2DStallThresholdMs = 200;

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
  // Debug: Log function entry to verify IncomingPacket is being called
  // Always log first 20 calls, then every 50 calls to catch issues early
  static int incoming_packet_log_counter = 0;
  bool should_log = (++incoming_packet_log_counter <= 20 || incoming_packet_log_counter % 50 == 0);
  if (should_log) {
    uint16_t seqnum = 0;
    packet.GetExtension<TransportSequenceNumber>(&seqnum);
    RTC_LOG(LS_INFO) << "[Augur-Debug] IncomingPacket called: seq=" << seqnum
                    << ", rtp_ts=" << packet.Timestamp()
                    << ", has_act=" << (packet.HasExtension<AbsoluteCaptureTimeExtension>() ? "yes" : "no")
                    << ", marker=" << (packet.Marker() ? "yes" : "no")
                    << ", count=" << incoming_packet_log_counter;
  }
  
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

  // Declare ACT logging variables outside the lock so they can be used after lock release
  bool act_fallback_used = false;
  uint32_t act_fallback_rtp_timestamp = 0;
  int64_t act_fallback_capture_ms = 0;
  bool act_skipped_due_to_validation = false;
  uint32_t act_skipped_rtp_timestamp = 0;
  uint64_t act_skipped_ntp_timestamp = 0;
  bool act_absent = false;
  uint32_t act_absent_rtp_timestamp = 0;
  bool act_absent_marker = false;
  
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
      // Debug: Log when we skip duplicate packets (to verify OnReceivedPacket is being called)
      static int duplicate_packet_log_counter = 0;
      if (++duplicate_packet_log_counter <= 5) {
        RTC_LOG(LS_INFO) << "[Augur-Debug] Duplicate packet skipped: seq=" << seq
                        << ", count=" << duplicate_packet_log_counter;
      }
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
    } else {
      act_absent = true;
    }
    
    const uint32_t packet_rtp_timestamp = packet.Timestamp();
    const bool packet_marker = packet.Marker();

    // Augur extension: Track packet information for frame grouping and delay calculation
    PacketInfo packet_info;
    packet_info.sequence_number = seq;
    packet_info.arrival_time = packet.arrival_time();
    packet_info.rtp_timestamp = packet_rtp_timestamp;
    packet_info.marker = packet_marker;
    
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
                            << packet_rtp_timestamp;
        // Skip processing invalid ACT
        defer_set_capture_time = false;
        act_skipped_due_to_validation = true;
        act_skipped_rtp_timestamp = packet_rtp_timestamp;
        act_skipped_ntp_timestamp = 0;
      } else {
        // Convert NTP timestamp (64-bit UQ32.32) to milliseconds
        // absolute_capture_timestamp is in NTP format (seconds in high 32 bits, fractional in low 32 bits)
        NtpTime ntp_capture_time(absolute_capture_time->absolute_capture_timestamp);
        int64_t capture_time_ntp_ms = ntp_capture_time.ToMs();
        
        // Convert NTP time to local time using clock offset
        // NOTE: This conversion is INACCURATE because we don't have the correct NTP offset.
        // The correct offset should come from RTCP SR synchronization (like generic_decoder.cc uses).
        // Using current_ntp_ms - current_local_ms is only an approximation and can be wrong.
        // 
        // However, if RTCP SR hasn't synchronized yet (ntp_time_ms=-1 in generic_decoder),
        // we can use ACT extension as a fallback. The SetFrameCaptureTime function will
        // prefer accurate values from generic_decoder over ACT values.
        // 
        // Strategy:
        // 1. If RTCP SR is synchronized, generic_decoder will set accurate capture_time
        // 2. If RTCP SR is NOT synchronized, use ACT extension as fallback
        // 3. SetFrameCaptureTime will prevent ACT from overwriting accurate generic_decoder values
        
        int64_t current_ntp_ms = cached_clock->CurrentNtpInMilliseconds();
        int64_t current_local_ms = cached_clock->TimeInMilliseconds();
        int64_t ntp_offset_ms = current_ntp_ms - current_local_ms;
        
        // CRITICAL: This ntp_offset_ms is an approximation and may be incorrect!
        // It's calculated as current_ntp_ms - current_local_ms, but this assumes
        // the local clock and NTP clock are perfectly synchronized, which may not be true.
        // The correct offset should come from RTCP SR synchronization.
        // This approximation can cause D2D delay to be incorrect if clocks are not synchronized.
        
        // Convert sender's NTP capture time to receiver's local time
        // This is an approximation - ideally we should use RTCP SR to get accurate offset
        int64_t capture_time_local_ms = capture_time_ntp_ms - ntp_offset_ms;
        
        // Validate converted time (should be reasonable, not too far in past/future)
        int64_t time_diff_ms = current_local_ms - capture_time_local_ms;
        if (time_diff_ms < -60000 || time_diff_ms > 60000) {
          // Capture time is more than 1 minute away from current time - likely invalid
          static int act_validation_failed_counter = 0;
          if (++act_validation_failed_counter <= 10 || act_validation_failed_counter % 50 == 0) {
            RTC_LOG(LS_WARNING) << "[Augur-ACT-ClockSync] Suspicious capture time (validation failed):"
                                << " rtp_ts=" << packet_rtp_timestamp
                                << ", capture_ms=" << capture_time_local_ms
                                << ", current_ms=" << current_local_ms
                                << ", diff_ms=" << time_diff_ms
                                << ", ntp_offset_ms=" << ntp_offset_ms
                                << ", capture_ntp_ms=" << capture_time_ntp_ms
                                << " (ntp_offset_ms may be incorrect - RTCP SR may not be synchronized)"
                                << ", count=" << act_validation_failed_counter;
          }
          // Skip this one
          defer_set_capture_time = false;
          act_skipped_due_to_validation = true;
          act_skipped_rtp_timestamp = packet_rtp_timestamp;
          act_skipped_ntp_timestamp = absolute_capture_time->absolute_capture_timestamp;
        } else {
          // Use ACT extension as fallback (will be overwritten by generic_decoder if RTCP SR syncs)
          defer_set_capture_time = true;
          defer_capture_rtp_timestamp = packet_rtp_timestamp;
          defer_capture_time_local_ms = capture_time_local_ms;
          act_fallback_used = true;
          act_fallback_rtp_timestamp = packet_rtp_timestamp;
          act_fallback_capture_ms = capture_time_local_ms;

          RTC_LOG(LS_VERBOSE) << "[Augur-ACT] Using ACT as fallback (RTCP SR may not be synced): rtp_ts=" 
                              << packet_rtp_timestamp
                              << ", capture_ms=" << capture_time_local_ms
                              << ", ntp_ms=" << capture_time_ntp_ms;
        }
        
        // Limit logging frequency: log every 30 frames (about 1 second at 30fps) or every 5 seconds
        int64_t now_ms = cached_clock->TimeInMilliseconds();
        if (now_ms - last_act_log_time_ms > 5000 || act_extraction_count % 30 == 0) {
          RTC_LOG(LS_INFO) << "[Augur-ACT] Extracted ACT: rtp_ts=" 
                           << packet_rtp_timestamp
                           << ", ntp_ms=" << capture_time_ntp_ms
                           << ", using_as_fallback=" << (defer_set_capture_time ? "yes" : "no")
                           << ", count=" << act_extraction_count;
          last_act_log_time_ms = now_ms;
        }
      }
    }
    
    if (act_absent) {
      act_absent_rtp_timestamp = packet_rtp_timestamp;
      act_absent_marker = packet_marker;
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
  // CRITICAL FIX: ACT extension uses packet.Timestamp() which may not match decodedImage.rtp_timestamp()
  // used by generic_decoder. Instead of directly setting capture time with packet.Timestamp(),
  // we store it in act_capture_times_by_packet_ts_ and let generic_decoder use it with the correct
  // decodedImage.rtp_timestamp() to ensure RTP timestamp consistency.
  if (defer_set_capture_time) {
    // Store ACT capture time by packet.Timestamp() for later matching
    {
      MutexLock lock(&lock_);
      act_capture_times_by_packet_ts_.insert_or_assign(
          defer_capture_rtp_timestamp, 
          Timestamp::Millis(defer_capture_time_local_ms));
      
      // Clean up old entries (keep only recent ones)
      if (act_capture_times_by_packet_ts_.size() > 1000) {
        auto it = act_capture_times_by_packet_ts_.begin();
        while (it != act_capture_times_by_packet_ts_.end() && 
               it->first < defer_capture_rtp_timestamp - 1000) {
          it = act_capture_times_by_packet_ts_.erase(it);
        }
      }
    }
    
    // Debug: Log when we store ACT capture time
    static int defer_set_capture_time_log_counter = 0;
    if (++defer_set_capture_time_log_counter <= 20 || defer_set_capture_time_log_counter % 50 == 0) {
      RTC_LOG(LS_INFO) << "[Augur-Debug] Stored ACT capture_time (will be used by generic_decoder with correct RTP timestamp):"
                      << " packet_rtp_ts=" << defer_capture_rtp_timestamp
                      << ", capture_ms=" << defer_capture_time_local_ms
                      << ", count=" << defer_set_capture_time_log_counter
                      << " (NOTE: generic_decoder will use decodedImage.rtp_timestamp() to match this)";
    }
  }

  // Debug logging for ACT handling (log more frequently for debugging)
  if (act_fallback_used) {
    static int act_fallback_log_counter = 0;
    if (++act_fallback_log_counter <= 10 || act_fallback_log_counter % 20 == 0) {
      RTC_LOG(LS_INFO) << "[Augur-Debug] ACT fallback used: rtp_ts="
                      << act_fallback_rtp_timestamp
                      << ", capture_ms=" << act_fallback_capture_ms
                      << ", count=" << act_fallback_log_counter;
    }
  }

  if (act_skipped_due_to_validation) {
    static int act_skipped_log_counter = 0;
    if (++act_skipped_log_counter <= 10 || act_skipped_log_counter % 20 == 0) {
      RTC_LOG(LS_WARNING) << "[Augur-Debug] ACT skipped: rtp_ts="
                          << act_skipped_rtp_timestamp
                          << ", ntp_timestamp=" << act_skipped_ntp_timestamp
                          << ", count=" << act_skipped_log_counter;
    }
  }

  if (act_absent) {
    static int no_act_log_counter = 0;
    if (++no_act_log_counter <= 10 || no_act_log_counter % 50 == 0) {
      RTC_LOG(LS_INFO) << "[Augur-Debug] No ACT extension: rtp_ts="
                      << act_absent_rtp_timestamp
                      << ", marker=" << (act_absent_marker ? "yes" : "no")
                      << ", count=" << no_act_log_counter;
    }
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
    
    // Augur: Periodic D2D delay statistics logging (every 10 seconds)
    if (last_d2d_stats_log_ms_ == 0) {
      last_d2d_stats_log_ms_ = now_ms;
    }
    if (now_ms - last_d2d_stats_log_ms_ > 10000) {
      if (d2d_delay_count_ > 0) {
        double avg_d2d_delay_ms = static_cast<double>(d2d_delay_sum_ms_) / static_cast<double>(d2d_delay_count_);
        
        // Calculate actual stall ratio from D2D delays (for comparison with U1 statistics)
        double d2d_stall_ratio = 0.0;
        if (d2d_delay_count_ > 0) {
          d2d_stall_ratio = static_cast<double>(d2d_stall_count_) / static_cast<double>(d2d_delay_count_);
        }
        
        // CRITICAL DIAGNOSTIC: Log clock synchronization status
        // If D2D delays are consistently very low or very high, it may indicate clock sync issues
        static int d2d_stats_log_counter = 0;
        bool is_suspicious = (avg_d2d_delay_ms < 50 || avg_d2d_delay_ms > 3000);
        
        RTC_LOG(LS_INFO) << "[Augur-D2D] avg_d2d_delay_ms=" << avg_d2d_delay_ms
                         << ", count=" << d2d_delay_count_
                         << ", sum_ms=" << d2d_delay_sum_ms_
                         << ", stall_count=" << d2d_stall_count_
                         << ", d2d_stall_ratio=" << d2d_stall_ratio
                         << ", capture_map_size=" << frame_capture_times_.size()
                         << ", render_map_size=" << frame_render_times_.size()
                         << " (compare d2d_stall_ratio with U1 P(stall) to verify stall detection)";
        
        if (is_suspicious && (++d2d_stats_log_counter <= 10 || d2d_stats_log_counter % 10 == 0)) {
          RTC_LOG(LS_WARNING) << "[Augur-ClockSync] WARNING: Suspicious average D2D delay: " << avg_d2d_delay_ms
                              << "ms (expected range: 50-3000ms)"
                              << " (this may indicate clock synchronization issues between capture_time and render_time)"
                              << " - Check if RTCP SR is synchronized and ntp_offset_ is correct"
                              << ", log_count=" << d2d_stats_log_counter;
        }
        
        // Warn if stall ratio from D2D doesn't match expected
        if (avg_d2d_delay_ms > kAugurD2DStallThresholdMs && d2d_stall_ratio < 0.3) {
          RTC_LOG(LS_WARNING) << "[Augur-D2D] WARNING: Average D2D delay (" << avg_d2d_delay_ms
                              << "ms) is above stall threshold (" << kAugurD2DStallThresholdMs
                              << "ms), but stall ratio (" << d2d_stall_ratio
                              << ") is low. This suggests many high delays are not being detected as stalls.";
        }
        
        // Warn if average is suspiciously low or high
        if (avg_d2d_delay_ms < 10) {
          RTC_LOG(LS_WARNING) << "[Augur-D2D] Suspiciously low average D2D delay: " << avg_d2d_delay_ms
                              << "ms (possible timestamp mismatch or clock sync issue)";
        } else if (avg_d2d_delay_ms > 2000) {
          RTC_LOG(LS_WARNING) << "[Augur-D2D] Suspiciously high average D2D delay: " << avg_d2d_delay_ms
                              << "ms (possible network issue or timestamp mismatch)";
        }
        
        // Reset counters for next period (sliding window)
        d2d_delay_sum_ms_ = 0;
        d2d_delay_count_ = 0;
        d2d_stall_count_ = 0;
      } else {
        RTC_LOG(LS_INFO) << "[Augur-D2D] avg_d2d_delay_ms=N/A (no D2D calculations in this period)"
                         << ", capture_map_size=" << frame_capture_times_.size()
                         << ", render_map_size=" << frame_render_times_.size();
      }
      last_d2d_stats_log_ms_ = now_ms;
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
  // Declare frame_feedbacks at outer scope so it can be used for both immediate and update feedbacks
  std::vector<std::pair<uint32_t, bool>> frame_feedbacks;  // Backward compatibility
  std::vector<rtcp::TransportFeedback::FrameFeedback> frame_feedbacks_with_timestamp;
  
  // Augur: Check for stall_flag updates (when d2d_delay_ms is calculated after initial feedback)
  // This allows us to update stall_flag without affecting U1's in-flight delay measurement
  // This check is done for all feedbacked frames, regardless of whether there are new packets
  Timestamp now = Clock::GetRealTimeClock()->CurrentTime();
  static const int64_t kMaxUpdateWindowMs = 2000;  // Update window: 2000ms after marker arrival
  
  std::vector<std::pair<uint32_t, bool>> update_feedbacks;
  auto feedbacked_it = feedbacked_frames_.begin();
  static int total_feedbacked_frames_checked = 0;
  static int total_update_feedbacks_generated = 0;
  
  while (feedbacked_it != feedbacked_frames_.end()) {
    uint32_t frame_id = feedbacked_it->first;
    FeedbackedFrame& feedbacked_frame = feedbacked_it->second;
    int64_t elapsed_ms = (now - feedbacked_frame.marker_arrival_time).ms();
    total_feedbacked_frames_checked++;
    
    // Only check for updates within the update window
    if (elapsed_ms > kMaxUpdateWindowMs) {
      // Outside update window, remove from tracking
      feedbacked_it = feedbacked_frames_.erase(feedbacked_it);
      continue;
    }
    
    // Calculate current D2D delay
    int64_t d2d_delay_ms = CalculateEndToEndDelay(frame_id);
    
    // Debug: Log when D2D delay calculation fails for frames in update window
    static int d2d_failed_in_window_counter = 0;
    if (d2d_delay_ms < 0 && elapsed_ms < kMaxUpdateWindowMs) {
      if (++d2d_failed_in_window_counter % 50 == 0 || d2d_failed_in_window_counter <= 10) {
        auto capture_it = frame_capture_times_.find(frame_id);
        auto render_it = frame_render_times_.find(frame_id);
        bool has_capture = (capture_it != frame_capture_times_.end());
        bool has_render = (render_it != frame_render_times_.end());
        
        // Check if frame_id exists in packet_info_map_ (to see if we received the packet)
        bool found_in_packet_info = false;
        for (const auto& [seq, pkt_info] : packet_info_map_) {
          if (pkt_info.rtp_timestamp == frame_id) {
            found_in_packet_info = true;
            break;
          }
        }
        
        RTC_LOG(LS_WARNING) << "[Augur-Debug] D2D delay calculation failed in update window: frame_id=" << frame_id
                            << ", elapsed_ms=" << elapsed_ms
                            << ", has_capture=" << (has_capture ? "yes" : "no")
                            << ", has_render=" << (has_render ? "yes" : "no")
                            << ", found_in_packet_info=" << (found_in_packet_info ? "yes" : "no")
                            << ", capture_map_size=" << frame_capture_times_.size()
                            << ", render_map_size=" << frame_render_times_.size()
                            << ", packet_info_map_size=" << packet_info_map_.size();
        
        // If missing, check nearby RTP timestamps (in case of timestamp mismatch)
        if (!has_capture && !has_render) {
          // Check if there are any nearby timestamps in the maps
          auto capture_lower = frame_capture_times_.lower_bound(frame_id);
          auto capture_upper = frame_capture_times_.upper_bound(frame_id);
          auto render_lower = frame_render_times_.lower_bound(frame_id);
          auto render_upper = frame_render_times_.upper_bound(frame_id);
          
          uint32_t nearest_capture = 0;
          uint32_t nearest_render = 0;
          int64_t capture_diff = 0;
          int64_t render_diff = 0;
          
          if (capture_lower != frame_capture_times_.begin()) {
            nearest_capture = std::prev(capture_lower)->first;
            capture_diff = static_cast<int64_t>(frame_id) - static_cast<int64_t>(nearest_capture);
          }
          if (capture_upper != frame_capture_times_.end()) {
            int64_t upper_diff = static_cast<int64_t>(capture_upper->first) - static_cast<int64_t>(frame_id);
            if (nearest_capture == 0 || std::abs(upper_diff) < std::abs(capture_diff)) {
              nearest_capture = capture_upper->first;
              capture_diff = upper_diff;
            }
          }
          if (render_lower != frame_render_times_.begin()) {
            nearest_render = std::prev(render_lower)->first;
            render_diff = static_cast<int64_t>(frame_id) - static_cast<int64_t>(nearest_render);
          }
          if (render_upper != frame_render_times_.end()) {
            int64_t upper_diff = static_cast<int64_t>(render_upper->first) - static_cast<int64_t>(frame_id);
            if (nearest_render == 0 || std::abs(upper_diff) < std::abs(render_diff)) {
              nearest_render = render_upper->first;
              render_diff = upper_diff;
            }
          }
          
          // Always log when timestamps are missing, with nearby timestamp info
          RTC_LOG(LS_WARNING) << "[Augur-Debug] Missing timestamps for frame_id=" << frame_id
                              << ", nearest_capture_ts=" << nearest_capture
                              << " (diff=" << capture_diff << ")"
                              << ", nearest_render_ts=" << nearest_render
                              << " (diff=" << render_diff << ")"
                              << ", capture_map_size=" << frame_capture_times_.size()
                              << ", render_map_size=" << frame_render_times_.size();
          
          // Check if the difference is suspiciously large (possible timestamp mismatch)
          if (std::abs(capture_diff) > 1000000 || std::abs(render_diff) > 1000000) {
            RTC_LOG(LS_ERROR) << "[Augur-Debug] LARGE timestamp difference detected! Possible RTP timestamp mismatch:"
                              << " frame_id=" << frame_id
                              << ", capture_diff=" << capture_diff
                              << ", render_diff=" << render_diff
                              << " (This suggests capture/render times are being set with wrong RTP timestamps)";
          }
        }
      }
    }
    
    if (d2d_delay_ms >= 0) {
        // D2D delay is now available, check if stall_flag needs update
        bool new_stall_flag = (d2d_delay_ms > kAugurD2DStallThresholdMs);
        
        // Debug: Always log when D2D delay is calculated in update check
        static int d2d_update_log_counter = 0;
        if (++d2d_update_log_counter % 100 == 0 || new_stall_flag || d2d_delay_ms > 1000) {
          RTC_LOG(LS_INFO) << "[Augur-Debug] D2D delay update check: frame_id=" << frame_id
                          << ", d2d_delay_ms=" << d2d_delay_ms
                          << ", threshold=" << kAugurD2DStallThresholdMs
                          << ", new_stall_flag=" << (new_stall_flag ? "true" : "false")
                          << ", old_stall_flag=" << (feedbacked_frame.stall_flag ? "true" : "false")
                          << ", elapsed_ms=" << elapsed_ms;
        }
        
        if (new_stall_flag != feedbacked_frame.stall_flag) {
          // Stall flag changed, send update
          update_feedbacks.emplace_back(frame_id, new_stall_flag);
          feedbacked_frame.stall_flag = new_stall_flag;
          total_update_feedbacks_generated++;
          
          // Debug logging - always log when stall_flag changes to true
          static int update_log_counter = 0;
          if (++update_log_counter % 50 == 0 || new_stall_flag) {
            RTC_LOG(LS_INFO) << "[Augur-Debug] Stall flag update: frame_id=" << frame_id
                            << ", d2d_delay_ms=" << d2d_delay_ms
                            << ", old_stall=" << !new_stall_flag
                            << " -> new_stall=" << new_stall_flag
                            << ", elapsed_ms=" << elapsed_ms
                            << ", total_updates_generated=" << total_update_feedbacks_generated;
          }
        } else if (new_stall_flag) {
          // D2D delay > threshold but stall_flag already true, log for debugging
          static int already_stall_counter = 0;
          if (++already_stall_counter % 100 == 0) {
            RTC_LOG(LS_INFO) << "[Augur-Debug] Frame already marked as stall: frame_id=" << frame_id
                            << ", d2d_delay_ms=" << d2d_delay_ms
                            << ", elapsed_ms=" << elapsed_ms;
          }
        }
      } else {
        // D2D delay not available yet, log for debugging
        static int d2d_not_available_counter = 0;
        if (++d2d_not_available_counter % 200 == 0) {
          // Check which timestamp is missing
          auto capture_it = frame_capture_times_.find(frame_id);
          auto render_it = frame_render_times_.find(frame_id);
          bool has_capture = (capture_it != frame_capture_times_.end());
          bool has_render = (render_it != frame_render_times_.end());
          
          RTC_LOG(LS_INFO) << "[Augur-Debug] D2D delay not available: frame_id=" << frame_id
                          << ", elapsed_ms=" << elapsed_ms
                          << ", has_capture=" << (has_capture ? "yes" : "no")
                          << ", has_render=" << (has_render ? "yes" : "no")
                          << ", capture_map_size=" << frame_capture_times_.size()
                          << ", render_map_size=" << frame_render_times_.size();
        }
      }
    
    ++feedbacked_it;
  }
  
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
      
      // Augur: Set extension fields for frames that have marker bit (last packet)
      // Only feedback frames when their last packet (marker bit = 1) is confirmed
      // This ensures U1 is calculated based on the last packet arrival time
      if (!frames.empty()) {
        
        // Debug: Show all frame RTP timestamps in this feedback
        std::string frame_ids_str;
        int frame_idx = 0;
        
        for (const auto& frame_pair : frames) {
          uint32_t frame_id = frame_pair.first;  // RTP timestamp as frame_id
          const std::vector<PacketInfo>& frame_packets = frame_pair.second;
          
          // Check if this frame has marker bit (last packet)
          bool has_marker = false;
          for (const auto& packet : frame_packets) {
            if (packet.marker) {
              has_marker = true;
              break;
            }
          }
          
          // Only feedback frames with marker bit (last packet confirmed)
          if (!has_marker) {
            continue;
          }
          
          // Augur: Feedback immediately when marker bit is detected
          // This ensures U1 statistics reflect true in-flight delay
          // Find the marker bit packet arrival time
          Timestamp marker_arrival_time = Timestamp::MinusInfinity();
          for (const auto& packet : frame_packets) {
            if (packet.marker) {
              marker_arrival_time = packet.arrival_time;
              break;
            }
          }
          
          if (marker_arrival_time.IsFinite()) {
            // Calculate D2D delay (may not be available yet)
            int64_t d2d_delay_ms = CalculateEndToEndDelay(frame_id);
            
            // Determine stall_flag based on current d2d_delay_ms (if available)
            // If not available, use false (will be updated later when d2d is calculated)
            bool stall_flag = false;
            if (d2d_delay_ms >= 0) {
              stall_flag = (d2d_delay_ms > kAugurD2DStallThresholdMs);
              // Debug: Log when D2D delay is calculated and stall_flag is determined
              static int d2d_log_counter = 0;
              if (++d2d_log_counter % 100 == 0 || stall_flag || d2d_delay_ms > 1000) {
                RTC_LOG(LS_INFO) << "[Augur-Debug] D2D delay calculated: frame_id=" << frame_id
                                << ", d2d_delay_ms=" << d2d_delay_ms
                                << ", threshold=" << kAugurD2DStallThresholdMs
                                << ", stall_flag=" << (stall_flag ? "true" : "false");
              }

              // Augur: Log detailed per-frame D2D timeline breakdown for debugging.
              // This uses existing capture/render timestamps and frame packet
              // information (arrival/send times) to help diagnose high D2D.
              LogFrameD2DTimeline(frame_id, frame_packets, d2d_delay_ms);
            }
 else {
              // D2D delay not available - log for debugging
              static int d2d_unavailable_counter = 0;
              if (++d2d_unavailable_counter % 100 == 0) {
                auto capture_it = frame_capture_times_.find(frame_id);
                auto render_it = frame_render_times_.find(frame_id);
                bool has_capture = (capture_it != frame_capture_times_.end());
                bool has_render = (render_it != frame_render_times_.end());
                RTC_LOG(LS_INFO) << "[Augur-Debug] D2D delay unavailable for immediate feedback: frame_id=" << frame_id
                                << ", has_capture=" << (has_capture ? "yes" : "no")
                                << ", has_render=" << (has_render ? "yes" : "no")
                                << ", capture_map_size=" << frame_capture_times_.size()
                                << ", render_map_size=" << frame_render_times_.size();
              }
            }
            
            // Record this frame as feedbacked (for potential later update)
            // Use insert to avoid default constructor requirement
            // If frame_id already exists, update it; otherwise insert new
            auto it = feedbacked_frames_.find(frame_id);
            if (it != feedbacked_frames_.end()) {
              // Already exists, update it
              it->second.stall_flag = stall_flag;
              it->second.marker_arrival_time = marker_arrival_time;
            } else {
              // New entry, insert it
              feedbacked_frames_.emplace(frame_id, FeedbackedFrame(stall_flag, marker_arrival_time));
            }
            
            // Add to frame_feedbacks for immediate feedback (backward compatibility)
            frame_feedbacks.emplace_back(frame_id, stall_flag);
            
            // Add to frame_feedbacks_with_timestamp (Week 3: include render_time for state backtracking)
            rtcp::TransportFeedback::FrameFeedback frame_fb;
            frame_fb.frame_id = frame_id;
            frame_fb.stall_flag = stall_flag;
            // Get render_time for state backtracking (Week 3 requirement)
            auto render_it = frame_render_times_.find(frame_id);
            if (render_it != frame_render_times_.end()) {
              frame_fb.stall_timestamp_ms = render_it->second.ms();  // render_time in milliseconds
            } else {
              frame_fb.stall_timestamp_ms = 0;  // Not available yet
              // Log when render_time is missing for stall frames (this prevents state backtracking)
              if (stall_flag) {
                static int missing_render_time_counter = 0;
                if (++missing_render_time_counter % 10 == 0) {  // Log more frequently for stall frames
                  RTC_LOG(LS_WARNING) << "[Augur-Debug] Missing render_time for stall frame: frame_id=" << frame_id
                                  << ", stall_flag=true"
                                  << ", render_map_size=" << frame_render_times_.size()
                                  << " (this will prevent state backtracking)";
                }
              }
            }
            frame_feedbacks_with_timestamp.push_back(frame_fb);
            
            // Debug logging
            static int immediate_log_counter = 0;
            if (++immediate_log_counter % 100 == 0 || stall_flag) {
              RTC_LOG(LS_INFO) << "[Augur-Debug] Immediate frame feedback: frame_id=" << frame_id
                              << ", d2d_delay_ms=" << d2d_delay_ms
                              << ", stall_flag=" << (stall_flag ? "true" : "false")
                              << ", render_time_ms=" << frame_fb.stall_timestamp_ms
                              << " (immediate feedback for U1 in-flight delay)";
            }
            
            if (frame_idx < 5) {
              if (frame_idx > 0) frame_ids_str += ", ";
              frame_ids_str += std::to_string(frame_id);
              frame_idx++;
            }
          }
        }
      }
    }
    
    // Merge update feedbacks with immediate feedbacks
    // Note: If a frame_id appears in both immediate and update feedbacks in the same TCC packet,
    // we keep both entries. The sender will process them in order:
    // 1. First entry (immediate): OnFrameAcked(frame_id, false) - records U1 with initial stall_flag
    // 2. Second entry (update): UpdateFrameStallFlag(frame_id, true) - updates the recorded stall_flag
    // This ensures U1 reflects true in-flight delay, while stall_flag is updated accurately.
    if (!update_feedbacks.empty()) {
      if (frame_feedbacks.empty()) {
        // No immediate feedbacks, use update feedbacks only
        frame_feedbacks = update_feedbacks;
        // Also add to frame_feedbacks_with_timestamp
        for (const auto& update_fb : update_feedbacks) {
          rtcp::TransportFeedback::FrameFeedback frame_fb;
          frame_fb.frame_id = update_fb.first;
          frame_fb.stall_flag = update_fb.second;
          // Get render_time for state backtracking (Week 3 requirement)
          auto render_it = frame_render_times_.find(update_fb.first);
          if (render_it != frame_render_times_.end()) {
            frame_fb.stall_timestamp_ms = render_it->second.ms();
          } else {
            frame_fb.stall_timestamp_ms = 0;
          }
          frame_feedbacks_with_timestamp.push_back(frame_fb);
          
          // Debug: Log when sending update feedback (especially for stall frames)
          static int update_send_log_counter = 0;
          if (++update_send_log_counter % 50 == 0 || update_fb.second) {
            RTC_LOG(LS_INFO) << "[Augur-Debug] Sending update feedback: frame_id=" << update_fb.first
                            << ", stall_flag=" << (update_fb.second ? "true" : "false")
                            << ", stall_timestamp_ms=" << frame_fb.stall_timestamp_ms;
          }
        }
      } else {
        // Merge with existing frame_feedbacks
        // Keep both immediate and update feedbacks, even if frame_id is duplicated
        // The sender will handle duplicates correctly (first = OnFrameAcked, second = UpdateFrameStallFlag)
        frame_feedbacks.insert(frame_feedbacks.end(), 
                               update_feedbacks.begin(), 
                               update_feedbacks.end());
        // Also merge to frame_feedbacks_with_timestamp
        for (const auto& update_fb : update_feedbacks) {
          rtcp::TransportFeedback::FrameFeedback frame_fb;
          frame_fb.frame_id = update_fb.first;
          frame_fb.stall_flag = update_fb.second;
          auto render_it = frame_render_times_.find(update_fb.first);
          if (render_it != frame_render_times_.end()) {
            frame_fb.stall_timestamp_ms = render_it->second.ms();
          } else {
            frame_fb.stall_timestamp_ms = 0;
          }
          frame_feedbacks_with_timestamp.push_back(frame_fb);
          
          // Debug: Log when sending update feedback (especially for stall frames)
          static int update_send_log_counter2 = 0;
          if (++update_send_log_counter2 % 50 == 0 || update_fb.second) {
            RTC_LOG(LS_INFO) << "[Augur-Debug] Sending update feedback (merged): frame_id=" << update_fb.first
                            << ", stall_flag=" << (update_fb.second ? "true" : "false")
                            << ", stall_timestamp_ms=" << frame_fb.stall_timestamp_ms;
          }
        }
      }
    }
    
    // Set extension fields (immediate + updates)
    // Week 3: Use SetFrameFeedbackExtensionsWithTimestamp to include render_time for state backtracking
    if (!frame_feedbacks_with_timestamp.empty()) {
      feedback_packet->SetFrameFeedbackExtensionsWithTimestamp(frame_feedbacks_with_timestamp);
      
      size_t immediate_count = frame_feedbacks_with_timestamp.size() - update_feedbacks.size();
      static int extension_set_counter = 0;
      if (++extension_set_counter % 50 == 0 || !update_feedbacks.empty()) {
        RTC_LOG(LS_INFO) << "[Augur] Set frame feedback extensions with timestamp: frame_count=" 
                            << frame_feedbacks_with_timestamp.size()
                            << " (immediate=" << immediate_count
                            << ", updates=" << update_feedbacks.size() << ")"
                            << ", feedbacked_frames_checked=" << total_feedbacked_frames_checked
                            << ", total_updates_generated=" << total_update_feedbacks_generated;
      }
    }
  } else if (feedback_packet != nullptr && !update_feedbacks.empty()) {
    // We have update feedbacks but no immediate feedbacks (no new packets with marker bit)
    // Still send the updates using the existing feedback packet
    feedback_packet->SetFrameFeedbackExtensions(update_feedbacks);
    
    RTC_LOG(LS_INFO) << "[Augur] Set frame feedback extensions (updates only): frame_count=" 
                        << update_feedbacks.size();
  } else if (feedback_packet == nullptr && !update_feedbacks.empty()) {
    // We have update feedbacks but no feedback packet (no new packets at all)
    // This is a problem - we can't send updates without a feedback packet
    // Log a warning
    static int no_packet_warning_counter = 0;
    if (++no_packet_warning_counter % 50 == 0) {
      RTC_LOG(LS_WARNING) << "[Augur] Cannot send update feedbacks: feedback_packet is nullptr, "
                          << "update_count=" << update_feedbacks.size();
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
  
  // Debug: Log when capture_time is set (especially for frames that later fail D2D calculation)
  static int capture_time_log_counter = 0;
  if (++capture_time_log_counter <= 10 || capture_time_log_counter % 50 == 0) {
    RTC_LOG(LS_INFO) << "[Augur-Debug] SetFrameCaptureTime called: rtp_ts=" << rtp_timestamp
                    << ", capture_ms=" << capture_time.ms()
                    << ", total_calls=" << set_capture_time_count
                    << ", log_count=" << capture_time_log_counter;
  }
  
  {
    MutexLock lock(&lock_);
    
    // CRITICAL FIX: generic_decoder calls this with decodedImage.rtp_timestamp() which matches render time.
    // If we have ACT capture time stored by packet.Timestamp(), we should check if it matches.
    // However, since packet.Timestamp() may differ from decodedImage.rtp_timestamp(), we prioritize
    // the value from generic_decoder (which uses the correct RTP timestamp that matches render time).
    
    // Check if we have ACT capture time for this RTP timestamp (exact match)
    auto act_it = act_capture_times_by_packet_ts_.find(rtp_timestamp);
    bool has_act_for_this_ts = (act_it != act_capture_times_by_packet_ts_.end());
    
    // Check if capture time already exists (from previous call or ACT)
    auto existing_it = frame_capture_times_.find(rtp_timestamp);
    if (existing_it != frame_capture_times_.end()) {
      // Entry already exists - check if it's from ACT or generic_decoder
      Timestamp existing_time = existing_it->second;
      int64_t time_diff_ms = (capture_time - existing_time).ms();
      
      // If the new value is significantly different, log it
      if (std::abs(time_diff_ms) > 100) {
        static int capture_conflict_counter = 0;
        if (++capture_conflict_counter <= 10 || capture_conflict_counter % 50 == 0) {
          RTC_LOG(LS_WARNING) << "[Augur-Debug] Capture time conflict:"
                              << " rtp_ts=" << rtp_timestamp
                              << ", existing=" << existing_time.ms() << "ms"
                              << ", new=" << capture_time.ms() << "ms"
                              << ", diff=" << time_diff_ms << "ms"
                              << ", has_act=" << (has_act_for_this_ts ? "yes" : "no")
                              << ", count=" << capture_conflict_counter;
        }
      }
      
      // CRITICAL: Always use the value from generic_decoder (this call) because it uses
      // decodedImage.rtp_timestamp() which matches render time, ensuring RTP timestamp consistency
      frame_capture_times_.insert_or_assign(rtp_timestamp, capture_time);
      
      // Clean up ACT entry if it was used
      if (has_act_for_this_ts) {
        act_capture_times_by_packet_ts_.erase(act_it);
      }
    } else {
      // No existing entry - this is from generic_decoder with correct RTP timestamp
      frame_capture_times_.insert_or_assign(rtp_timestamp, capture_time);
      
      // If we have ACT data for this RTP timestamp, use it (but log if there's a difference)
      if (has_act_for_this_ts) {
        Timestamp act_time = act_it->second;
        int64_t act_diff_ms = (capture_time - act_time).ms();
        if (std::abs(act_diff_ms) > 100) {
          static int act_match_diff_counter = 0;
          if (++act_match_diff_counter <= 10 || act_match_diff_counter % 50 == 0) {
            RTC_LOG(LS_INFO) << "[Augur-Debug] ACT capture time matched but differs:"
                            << " rtp_ts=" << rtp_timestamp
                            << ", act_capture_ms=" << act_time.ms()
                            << ", generic_decoder_capture_ms=" << capture_time.ms()
                            << ", diff=" << act_diff_ms << "ms"
                            << " (using generic_decoder value for RTP timestamp consistency)"
                            << ", count=" << act_match_diff_counter;
          }
        }
        // Clean up ACT entry
        act_capture_times_by_packet_ts_.erase(act_it);
      }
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
    
    // Debug: Log when render_time is set (always log first 20, then every 50)
    static int render_time_log_counter = 0;
    if (++render_time_log_counter <= 20 || render_time_log_counter % 50 == 0) {
      RTC_LOG(LS_INFO) << "[Augur-Debug] SetFrameRenderTime called: rtp_ts=" << rtp_timestamp
                      << ", render_ms=" << render_time.ms()
                      << ", render_map_size=" << frame_render_times_.size()
                      << ", log_count=" << render_time_log_counter;
      
      // Check if this timestamp is near the problematic ones we've seen
      if (rtp_timestamp >= 250971637 && rtp_timestamp <= 250971637 + 1000000) {
        RTC_LOG(LS_WARNING) << "[Augur-Debug] SetFrameRenderTime: Found timestamp near problematic value:"
                            << " rtp_ts=" << rtp_timestamp
                            << ", diff_from_250971637=" << static_cast<int64_t>(rtp_timestamp) - 250971637;
      }
    }
    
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
  
  // CRITICAL DIAGNOSTIC: Log when exact match is found (to verify calculation works)
  static int exact_match_found_counter = 0;
  if (capture_it != frame_capture_times_.end() && render_it != frame_render_times_.end()) {
    if (++exact_match_found_counter <= 20 || exact_match_found_counter % 100 == 0) {
      RTC_LOG(LS_INFO) << "[Augur-Diagnostic] CalculateEndToEndDelay: EXACT match found:"
                       << " rtp_timestamp=" << rtp_timestamp
                       << ", capture_time.ms()=" << capture_it->second.ms()
                       << ", render_time.ms()=" << render_it->second.ms()
                       << ", will_calculate_d2d=yes"
                       << ", count=" << exact_match_found_counter;
    }
  }
  
  if (capture_it == frame_capture_times_.end() || 
      render_it == frame_render_times_.end()) {
    // Exact match not found - log detailed info for debugging
    static int missing_log_counter = 0;
    if (++missing_log_counter <= 20 || missing_log_counter % 50 == 0) {  // Log more frequently for debugging
      if (capture_it == frame_capture_times_.end() && render_it == frame_render_times_.end()) {
        RTC_LOG(LS_INFO) << "[Augur] D2D calculation failed: exact RTP timestamp " 
                        << rtp_timestamp << " not found in both capture and render maps"
                        << " (capture_map_size=" << frame_capture_times_.size()
                        << ", render_map_size=" << frame_render_times_.size() << ")";
      } else if (capture_it == frame_capture_times_.end()) {
        // Check if there are nearby timestamps in capture map
        auto lower = frame_capture_times_.lower_bound(rtp_timestamp);
        auto upper = frame_capture_times_.upper_bound(rtp_timestamp);
        uint32_t nearest_capture = 0;
        if (lower != frame_capture_times_.begin()) {
          --lower;
          nearest_capture = lower->first;
        } else if (upper != frame_capture_times_.end()) {
          nearest_capture = upper->first;
        }
        RTC_LOG(LS_INFO) << "[Augur] D2D calculation failed: exact RTP timestamp " 
                        << rtp_timestamp << " not found in capture map (render found)"
                        << ", nearest_capture_rtp=" << nearest_capture
                        << ", diff=" << (nearest_capture > 0 ? 
                            static_cast<int64_t>(rtp_timestamp) - static_cast<int64_t>(nearest_capture) : 0);
      } else {
        // Check if there are nearby timestamps in render map
        auto lower = frame_render_times_.lower_bound(rtp_timestamp);
        auto upper = frame_render_times_.upper_bound(rtp_timestamp);
        uint32_t nearest_render = 0;
        if (lower != frame_render_times_.begin()) {
          --lower;
          nearest_render = lower->first;
        } else if (upper != frame_render_times_.end()) {
          nearest_render = upper->first;
        }
        RTC_LOG(LS_INFO) << "[Augur] D2D calculation failed: exact RTP timestamp " 
                        << rtp_timestamp << " not found in render map (capture found)"
                        << ", nearest_render_rtp=" << nearest_render
                        << ", diff=" << (nearest_render > 0 ? 
                            static_cast<int64_t>(rtp_timestamp) - static_cast<int64_t>(nearest_render) : 0);
      }
    }
    return -1;  // Cannot calculate (missing capture_time or render_time)
  }
  
  Timestamp capture_time = capture_it->second;
  Timestamp render_time = render_it->second;
  
  // Validate timestamps before calculation
  // Check if timestamps are reasonable (not zero or infinity)
  if (!capture_time.IsFinite() || !render_time.IsFinite()) {
    RTC_LOG(LS_WARNING) << "[Augur] Invalid timestamps for D2D calculation: rtp_timestamp=" 
                        << rtp_timestamp
                        << ", capture_time=" << (capture_time.IsFinite() ? capture_time.ms() : -1)
                        << ", render_time=" << (render_time.IsFinite() ? render_time.ms() : -1);
    return -1;
  }
  
  // CRITICAL DIAGNOSTIC: Log actual timestamp values before D2D calculation
  static int d2d_calc_diagnostic_counter = 0;
  if (++d2d_calc_diagnostic_counter <= 20 || d2d_calc_diagnostic_counter % 100 == 0) {
    int64_t capture_ms = capture_time.ms();
    int64_t render_ms = render_time.ms();
    Timestamp now = Clock::GetRealTimeClock()->CurrentTime();
    int64_t current_unix_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    
    RTC_LOG(LS_INFO) << "[Augur-Diagnostic] D2D calculation diagnostic:"
                    << " rtp_timestamp=" << rtp_timestamp
                    << ", capture_time.ms()=" << capture_ms
                    << ", render_time.ms()=" << render_ms
                    << ", now.ms()=" << now.ms()
                    << ", current_unix_ms=" << current_unix_ms
                    << ", capture_is_unix=" << (capture_ms > 1000000000000LL ? "yes" : "no")
                    << ", render_is_unix=" << (render_ms > 1000000000000LL ? "yes" : "no")
                    << ", capture_age_from_now=" << (now.ms() - capture_ms)
                    << ", render_age_from_now=" << (now.ms() - render_ms)
                    << ", time_base_match=" << ((capture_ms > 1000000000000LL) == (render_ms > 1000000000000LL) ? "yes" : "no")
                    << ", log_count=" << d2d_calc_diagnostic_counter;
  }
  
  // Calculate D2D delay: render_time - capture_time
  TimeDelta d2d_delay = render_time - capture_time;
  int64_t d2d_delay_ms = d2d_delay.ms();
  
  // CRITICAL DIAGNOSTIC: Log successful D2D calculation
  static int d2d_success_counter = 0;
  if (++d2d_success_counter <= 20 || d2d_success_counter % 100 == 0) {
    RTC_LOG(LS_INFO) << "[Augur-Diagnostic] D2D delay calculated successfully:"
                     << " rtp_timestamp=" << rtp_timestamp
                     << ", d2d_delay_ms=" << d2d_delay_ms
                     << ", capture_time.ms()=" << capture_time.ms()
                     << ", render_time.ms()=" << render_time.ms()
                     << ", will_add_to_stats=" << (d2d_delay_ms >= 0 && d2d_delay_ms < 60000 ? "yes" : "no")
                     << ", count=" << d2d_success_counter;
  }
  
  // CRITICAL DIAGNOSTIC: Log clock synchronization issues
  // If D2D delay is negative or suspiciously large, it may indicate clock sync problems
  static int d2d_negative_counter = 0;
  
  if (d2d_delay_ms < 0) {
    // Negative delay indicates a problem - likely clock synchronization issue
    // Log detailed information to help diagnose
    int64_t capture_ms = capture_time.ms();
    int64_t render_ms = render_time.ms();
    int64_t time_diff = render_ms - capture_ms;
    
    d2d_negative_counter++;
    if (d2d_negative_counter <= 10 || d2d_negative_counter % 50 == 0) {
      RTC_LOG(LS_WARNING) << "[Augur-ClockSync] Negative D2D delay detected: rtp_timestamp=" 
                          << rtp_timestamp << ", delay_ms=" << d2d_delay_ms
                          << " (capture_time=" << capture_ms 
                          << ", render_time=" << render_ms << ", diff=" << time_diff << "ms)"
                          << ", count=" << d2d_negative_counter
                          << " (likely clock synchronization issue - capture_time or render_time may be incorrect)";
      
      // Additional diagnostics: check if this might be a clock sync issue
      Timestamp now = Clock::GetRealTimeClock()->CurrentTime();
      int64_t capture_age_ms = (now - capture_time).ms();
      int64_t render_age_ms = (now - render_time).ms();
      
      RTC_LOG(LS_WARNING) << "[Augur-ClockSync] Timestamp ages: capture_age=" << capture_age_ms 
                          << "ms, render_age=" << render_age_ms << "ms"
                          << " (if both are recent, likely clock sync issue)";
    }
    
    // Remove the invalid entry to prevent it from being used again
    // This helps if there's a corrupted entry in the map
    frame_capture_times_.erase(capture_it);
    frame_render_times_.erase(render_it);
    
    return -1;
  }
  
  // Augur: Accumulate D2D delay statistics for periodic reporting
  // CRITICAL: Include only D2D delays that are large enough to be meaningful at
  // the device-to-device timescale. Extremely small values (e.g., <10ms) are
  // typically artifacts of local fallback or timestamp quantization and would
  // otherwise dominate the average.
  if (d2d_delay_ms >= 0 && d2d_delay_ms < 60000) {  // Reasonable range: 0-60 seconds
    static const int64_t kMinD2DForStatsMs = 10;    // Ignore <10ms in stats
    if (d2d_delay_ms >= kMinD2DForStatsMs) {
      d2d_delay_sum_ms_ += d2d_delay_ms;
      d2d_delay_count_++;

      // Track stall count for comparison with U1 statistics
      if (d2d_delay_ms > kAugurD2DStallThresholdMs) {
        d2d_stall_count_++;
      }
    }
  } else {
    // Log suspicious D2D delays for debugging (only for clearly invalid values)
    static int suspicious_d2d_log_counter = 0;
    if (++suspicious_d2d_log_counter <= 10 || suspicious_d2d_log_counter % 50 == 0) {
      RTC_LOG(LS_WARNING) << "[Augur-D2D] Invalid D2D delay excluded from stats:"
                          << " rtp_timestamp=" << rtp_timestamp
                          << ", d2d_delay_ms=" << d2d_delay_ms
                          << ", log_count=" << suspicious_d2d_log_counter;
    }
  }
  
  return d2d_delay_ms;
}

void RemoteEstimatorProxy::LogFrameD2DTimeline(
    uint32_t frame_id,
    const std::vector<PacketInfo>& frame_packets,
    int64_t d2d_delay_ms) {
  // Requires lock_ held.
  if (frame_packets.empty()) {
    return;
  }

  auto capture_it = frame_capture_times_.find(frame_id);
  auto render_it = frame_render_times_.find(frame_id);
  if (capture_it == frame_capture_times_.end() ||
      render_it == frame_render_times_.end()) {
    static int missing_ts_counter = 0;
    if (++missing_ts_counter <= 10 || missing_ts_counter % 50 == 0) {
      RTC_LOG(LS_INFO) << "[Augur-D2D-Timeline] frame_id=" << frame_id
                       << " missing timestamps: capture="
                       << (capture_it != frame_capture_times_.end() ? "yes" : "no")
                       << ", render="
                       << (render_it != frame_render_times_.end() ? "yes" : "no")
                       << " (cannot log full breakdown)";
    }
    return;
  }

  Timestamp capture_time = capture_it->second;
  Timestamp render_time = render_it->second;

  // Basic sanity check.
  if (!capture_time.IsFinite() || !render_time.IsFinite()) {
    return;
  }

  // Compute first/last arrival and send times for the frame.
  Timestamp first_arrival = frame_packets[0].arrival_time;
  Timestamp last_arrival = frame_packets[0].arrival_time;
  bool has_send_time = frame_packets[0].has_send_time;
  Timestamp first_send = frame_packets[0].send_time;
  Timestamp last_send = frame_packets[0].send_time;

  for (const auto& pkt : frame_packets) {
    if (pkt.arrival_time < first_arrival) {
      first_arrival = pkt.arrival_time;
    }
    if (pkt.arrival_time > last_arrival) {
      last_arrival = pkt.arrival_time;
    }
    if (pkt.has_send_time) {
      if (!has_send_time || pkt.send_time < first_send) {
        first_send = pkt.send_time;
      }
      if (!has_send_time || pkt.send_time > last_send) {
        last_send = pkt.send_time;
      }
      has_send_time = true;
    }
  }

  int64_t capture_ms = capture_time.ms();
  int64_t render_ms = render_time.ms();
  int64_t first_arrival_ms = first_arrival.ms();
  int64_t last_arrival_ms = last_arrival.ms();

  int64_t capture_to_first_arrival_ms = first_arrival_ms - capture_ms;
  int64_t capture_to_last_arrival_ms = last_arrival_ms - capture_ms;
  int64_t arrival_span_ms = last_arrival_ms - first_arrival_ms;
  int64_t last_arrival_to_render_ms = render_ms - last_arrival_ms;

  int64_t first_send_ms = 0;
  int64_t last_send_ms = 0;
  int64_t capture_to_first_send_ms = -1;
  int64_t send_to_first_arrival_ms = -1;
  int64_t send_to_last_arrival_ms = -1;
  int64_t send_span_ms = -1;

  if (has_send_time) {
    first_send_ms = first_send.ms();
    last_send_ms = last_send.ms();
    capture_to_first_send_ms = first_send_ms - capture_ms;
    send_to_first_arrival_ms = first_arrival_ms - first_send_ms;
    send_to_last_arrival_ms = last_arrival_ms - last_send_ms;
    send_span_ms = last_send_ms - first_send_ms;
  }

  static int timeline_log_counter = 0;
  bool log_this = false;
  // Always log a few first frames and those with very high D2D.
  if (++timeline_log_counter <= 20 ||
      d2d_delay_ms > 1000 ||
      timeline_log_counter % 100 == 0) {
    log_this = true;
  }

  if (!log_this) {
    return;
  }

  RTC_LOG(LS_INFO)
      << "[Augur-D2D-Timeline] frame_id=" << frame_id
      << ", d2d_ms=" << d2d_delay_ms
      << ", capture_ms=" << capture_ms
      << ", first_arrival_ms=" << first_arrival_ms
      << ", last_arrival_ms=" << last_arrival_ms
      << ", render_ms=" << render_ms
      // High-level segments for easier interpretation.
      << ", capture_to_send_ms=" << capture_to_first_send_ms
      << ", send_to_first_arrival_ms=" << send_to_first_arrival_ms
      << ", arrival_to_render_ms=" << last_arrival_to_render_ms
      // Keep detailed breakdown for debugging/backwards compatibility.
      << ", capture->first_arrival_ms=" << capture_to_first_arrival_ms
      << ", capture->last_arrival_ms=" << capture_to_last_arrival_ms
      << ", arrival_span_ms=" << arrival_span_ms
      << ", last_arrival->render_ms=" << last_arrival_to_render_ms
      << ", has_send_time=" << (has_send_time ? "yes" : "no")
      << ", first_send_ms=" << (has_send_time ? first_send_ms : -1)
      << ", last_send_ms=" << (has_send_time ? last_send_ms : -1)
      << ", send->first_arrival_ms=" << send_to_first_arrival_ms
      << ", send->last_arrival_ms=" << send_to_last_arrival_ms
      << ", send_span_ms=" << send_span_ms
      << ", packet_count=" << frame_packets.size()
      << ", log_count=" << timeline_log_counter;
}

}  // namespace webrtc
