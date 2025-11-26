/*
 *  Copyright (c) 2014 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include "modules/rtp_rtcp/include/remote_ntp_time_estimator.h"

#include <cstdint>

#include "modules/rtp_rtcp/source/time_util.h"
#include "rtc_base/logging.h"
#include "system_wrappers/include/clock.h"
#include "system_wrappers/include/ntp_time.h"

namespace webrtc {

namespace {

constexpr int kMinimumNumberOfSamples = 2;
constexpr TimeDelta kTimingLogInterval = TimeDelta::Seconds(10);
constexpr int kClocksOffsetSmoothingWindow = 100;

// Subtracts two NtpTime values keeping maximum precision.
int64_t Subtract(NtpTime minuend, NtpTime subtrahend) {
  uint64_t a = static_cast<uint64_t>(minuend);
  uint64_t b = static_cast<uint64_t>(subtrahend);
  return a >= b ? static_cast<int64_t>(a - b) : -static_cast<int64_t>(b - a);
}

NtpTime Add(NtpTime lhs, int64_t rhs) {
  uint64_t result = static_cast<uint64_t>(lhs);
  if (rhs >= 0) {
    result += static_cast<uint64_t>(rhs);
  } else {
    result -= static_cast<uint64_t>(-rhs);
  }
  return NtpTime(result);
}

}  // namespace

// TODO(wu): Refactor this class so that it can be shared with
// vie_sync_module.cc.
RemoteNtpTimeEstimator::RemoteNtpTimeEstimator(Clock* clock)
    : clock_(clock),
      ntp_clocks_offset_estimator_(kClocksOffsetSmoothingWindow) {}

bool RemoteNtpTimeEstimator::UpdateRtcpTimestamp(TimeDelta rtt,
                                                 NtpTime sender_send_time,
                                                 uint32_t rtp_timestamp) {
  switch (rtp_to_ntp_.UpdateMeasurements(sender_send_time, rtp_timestamp)) {
    case RtpToNtpEstimator::kInvalidMeasurement:
      return false;
    case RtpToNtpEstimator::kSameMeasurement:
      // No new RTCP SR since last time this function was called.
      return true;
    case RtpToNtpEstimator::kNewMeasurement:
      break;
  }

  // Assume connection is symmetric and thus time to deliver the packet is half
  // the round trip time.
  int64_t deliver_time_ntp = ToNtpUnits(rtt) / 2;

  // Update extrapolator with the new arrival time.
  NtpTime receiver_arrival_time = clock_->CurrentNtpTime();
  
  // CRITICAL: Calculate offset = receiver_ntp - sender_ntp (local NTP - remote NTP)
  // According to the header comment: "local NTP clock - remote NTP clock"
  // This is the offset between receiver's NTP clock and sender's NTP clock.
  // 
  // Formula: offset = receiver_ntp - sender_ntp
  //         = (receiver_arrival_time - deliver_time_ntp) - sender_send_time
  //         = receiver_arrival_time - sender_send_time - deliver_time_ntp
  //         = Subtract(receiver_arrival_time, sender_send_time) - deliver_time_ntp
  // 
  // This matches the original code logic, which is CORRECT.
  // The offset is used in EstimateNtp as: receiver_capture = sender_capture + offset
  // which means: receiver_capture = sender_capture + (receiver_ntp - sender_ntp)
  // This correctly converts sender's NTP time to receiver's NTP time.
  int64_t receiver_minus_sender = Subtract(receiver_arrival_time, sender_send_time);
  int64_t remote_to_local_clocks_offset = receiver_minus_sender - deliver_time_ntp;
  
  // CRITICAL DIAGNOSTIC: Log the offset calculation
  // NOTE: Subtract() returns value in NTP units (1/2^32 seconds), not milliseconds.
  // To convert to milliseconds: value_ms = (value_ntp * 1000) / (1LL << 32)
  static int offset_calc_counter = 0;
  int num_samples_before = ntp_clocks_offset_estimator_.GetNumberOfSamplesStored();
  
  if (++offset_calc_counter <= 20 || offset_calc_counter % 100 == 0) {
    // Convert NTP units to milliseconds for logging
    constexpr int64_t kNtpUnitsPerMs = (1LL << 32) / 1000;
    int64_t receiver_minus_sender_ms = receiver_minus_sender / kNtpUnitsPerMs;
    int64_t deliver_time_ms = deliver_time_ntp / kNtpUnitsPerMs;
    int64_t offset_ms = remote_to_local_clocks_offset / kNtpUnitsPerMs;
    
    RTC_LOG(LS_INFO) << "[Augur-RTCP-Offset] Calculating clock offset (kNewMeasurement):"
                     << " sender_send_time=" << sender_send_time.ToMs() << "ms"
                     << ", receiver_arrival_time=" << receiver_arrival_time.ToMs() << "ms"
                     << ", deliver_time_ntp=" << deliver_time_ntp << " (NTP units, " << deliver_time_ms << "ms)"
                     << ", receiver_minus_sender=" << receiver_minus_sender << " (NTP units, " << receiver_minus_sender_ms << "ms)"
                     << ", offset=receiver_ntp-sender_ntp=" << remote_to_local_clocks_offset << " (NTP units, " << offset_ms << "ms)"
                     << ", num_samples_before=" << num_samples_before
                     << " (EWMA filtered, window=" << kClocksOffsetSmoothingWindow << ")"
                     << ", count=" << offset_calc_counter;
  }
  
  ntp_clocks_offset_estimator_.Insert(remote_to_local_clocks_offset);
  int num_samples_after = ntp_clocks_offset_estimator_.GetNumberOfSamplesStored();
  
  // CRITICAL DIAGNOSTIC: Log sample insertion
  if (offset_calc_counter <= 20 || offset_calc_counter % 100 == 0) {
    RTC_LOG(LS_INFO) << "[Augur-RTCP-Offset] Inserted offset sample:"
                     << " num_samples_before=" << num_samples_before
                     << ", num_samples_after=" << num_samples_after
                     << ", can_estimate_offset=" << (num_samples_after >= kMinimumNumberOfSamples ? "yes" : "no")
                     << " (need " << kMinimumNumberOfSamples << " samples)";
  }
  
  // Augur: Track the unwrapped RTP range we have seen in RTCP SRs. This is
  // used later to detect when decoded frames belong to a different RTP epoch
  // (e.g., after a large RTP jump), so that we can reset the RTP->NTP mapping
  // and retrain on the new epoch instead of extrapolating across hours.
  UnwrapRtp(rtp_timestamp);
  static int rtp_range_log_counter = 0;
  if (++rtp_range_log_counter <= 10 || rtp_range_log_counter % 200 == 0) {
    RTC_LOG(LS_INFO)
        << "[Augur-RTCP-Offset] UpdateRtcpTimestamp: observed_rtp_range=["
        << min_rtp_timestamp_observed_ << ", " << max_rtp_timestamp_observed_
        << "] (unwrapped), last_unwrapped_rtp=" << last_unwrapped_rtp_timestamp_
        << ", current_sr_rtp=" << rtp_timestamp
        << ", log_count=" << rtp_range_log_counter;
  }

  return true;
}

NtpTime RemoteNtpTimeEstimator::EstimateNtp(uint32_t rtp_timestamp) {
  NtpTime sender_capture = rtp_to_ntp_.Estimate(rtp_timestamp);
  if (!sender_capture.Valid()) {
    // CRITICAL DIAGNOSTIC: Log why EstimateNtp failed
    static int estimate_ntp_failed_counter = 0;
    absl::optional<int64_t> clock_offset = EstimateRemoteToLocalClockOffset();
    int num_samples = ntp_clocks_offset_estimator_.GetNumberOfSamplesStored();
    if (++estimate_ntp_failed_counter <= 20 || estimate_ntp_failed_counter % 100 == 0) {
      RTC_LOG(LS_INFO) << "[Augur-RTCP-Offset] EstimateNtp() failed:"
                       << " rtp_timestamp=" << rtp_timestamp
                       << ", sender_capture invalid (rtp_to_ntp_ mapping not trained or out of range)"
                       << ", clock_offset=" << (clock_offset.has_value() ? *clock_offset : -1)
                       << ", num_samples=" << num_samples
                       << " (even with offset, need valid rtp_to_ntp_ mapping to estimate NTP time)"
                       << ", count=" << estimate_ntp_failed_counter;
    }
    return sender_capture;
  }

  int64_t remote_to_local_clocks_offset =
      ntp_clocks_offset_estimator_.GetFilteredValue();
  NtpTime receiver_capture = Add(sender_capture, remote_to_local_clocks_offset);

  static int estimate_capture_log_counter = 0;
  if (++estimate_capture_log_counter <= 20 ||
      estimate_capture_log_counter % 100 == 0) {
    int64_t sender_capture_ms = sender_capture.ToMs();
    int64_t receiver_capture_ms = receiver_capture.ToMs();
    int64_t now_ntp_ms = clock_->CurrentNtpInMilliseconds();
    int64_t age_ms = now_ntp_ms - receiver_capture_ms;

    RTC_LOG(LS_INFO) << "[Augur-RTCP-Estimate] NTP estimate:"
                     << " rtp_timestamp=" << rtp_timestamp
                     << ", sender_capture_ms=" << sender_capture_ms
                     << ", receiver_capture_ms=" << receiver_capture_ms
                     << ", now_ntp_ms=" << now_ntp_ms
                     << ", age_ms=" << age_ms
                     << ", log_count=" << estimate_capture_log_counter;
  }

  // Sanity check: reject NTP estimates that place the frame unreasonably far
  // in the past or future relative to the current receiver NTP time. This
  // prevents using mappings for RTP timestamps that fall outside the SR
  // training window (e.g., old epochs), which would otherwise appear as
  // multi-hour "frame ages" and corrupt D2D calculations.
  {
    int64_t receiver_capture_ms = receiver_capture.ToMs();
    int64_t now_ntp_ms = clock_->CurrentNtpInMilliseconds();
    int64_t age_ms = now_ntp_ms - receiver_capture_ms;

    constexpr int64_t kMaxFrameAgeMs = 60 * 1000;  // 60 seconds in the past.
    constexpr int64_t kMaxFutureMs = 5 * 1000;      // 5 seconds in the future.

    bool ntp_sane = (age_ms >= -kMaxFutureMs && age_ms <= kMaxFrameAgeMs);
    if (!ntp_sane) {
      // Augur: Additional epoch-detection heuristic. If the age is insane and
      // the RTP timestamp being estimated lies far outside the range of RTP
      // timestamps observed in recent RTCP SRs, we assume that a new RTP epoch
      // (or a different stream) is being decoded. In that case, we clear the
      // RtpToNtpEstimator state so that it can be retrained on the new epoch
      // instead of permanently producing multi-hour offsets.

      bool have_epoch_window = has_last_unwrapped_rtp_ &&
                               (min_rtp_timestamp_observed_ != 0 ||
                                max_rtp_timestamp_observed_ != 0);

      if (have_epoch_window) {
        // Compute an unwrapped RTP for this frame without mutating the tracked
        // SR window. We base the unwrap on the last SR's unwrapped RTP so that
        // it is consistent with the SR window.
        int64_t base_unwrapped = last_unwrapped_rtp_timestamp_;
        int64_t base32 = static_cast<int64_t>(
            static_cast<uint32_t>(base_unwrapped));
        int64_t rtp32 = static_cast<int64_t>(rtp_timestamp);
        int64_t diff = rtp32 - base32;
        int64_t unwrapped_frame_rtp;
        if (diff > 0x80000000LL) {
          // Wrapped backwards.
          unwrapped_frame_rtp = base_unwrapped - (0x100000000LL - diff);
        } else if (diff < -0x80000000LL) {
          // Wrapped forwards.
          unwrapped_frame_rtp = base_unwrapped + (diff + 0x100000000LL);
        } else {
          unwrapped_frame_rtp = base_unwrapped + diff;
        }

        int64_t rtp_dist_to_range = 0;
        if (unwrapped_frame_rtp < min_rtp_timestamp_observed_) {
          rtp_dist_to_range =
              min_rtp_timestamp_observed_ - unwrapped_frame_rtp;
        } else if (unwrapped_frame_rtp > max_rtp_timestamp_observed_) {
          rtp_dist_to_range =
              unwrapped_frame_rtp - max_rtp_timestamp_observed_;
        }

        // Threshold: if the RTP we are estimating is further than 5 minutes of
        // media time (in RTP ticks) away from the SR training window, treat
        // this as a new epoch.
        constexpr int64_t kRtpTicksPerSecond = 90000;      // 90 kHz clock.
        constexpr int64_t kEpochRtpMarginSeconds = 300;    // 5 minutes.
        const int64_t kEpochRtpMarginTicks =
            kRtpTicksPerSecond * kEpochRtpMarginSeconds;

        bool epoch_mismatch = rtp_dist_to_range > kEpochRtpMarginTicks;

        if (epoch_mismatch) {
          static int epoch_reset_log_counter = 0;
          if (++epoch_reset_log_counter <= 20 ||
              epoch_reset_log_counter % 100 == 0) {
            int64_t rtp_range_span =
                max_rtp_timestamp_observed_ - min_rtp_timestamp_observed_;
            RTC_LOG(LS_WARNING)
                << "[Augur-RTCP-Estimate] Epoch mismatch detected, resetting RTP->NTP estimator:"
                << " rtp_timestamp=" << rtp_timestamp
                << ", unwrapped_frame_rtp=" << unwrapped_frame_rtp
                << ", observed_rtp_range=[" << min_rtp_timestamp_observed_ << ", "
                << max_rtp_timestamp_observed_ << "]"
                << ", rtp_dist_to_range=" << rtp_dist_to_range
                << ", rtp_range_span=" << rtp_range_span
                << ", age_ms=" << age_ms
                << ", kEpochRtpMarginTicks=" << kEpochRtpMarginTicks
                << ", count=" << epoch_reset_log_counter;
          }

          // Clear state so future RTCP SRs can retrain the mapping.
          rtp_to_ntp_.Reset();
          min_rtp_timestamp_observed_ = 0;
          max_rtp_timestamp_observed_ = 0;
          has_last_unwrapped_rtp_ = false;
          last_unwrapped_rtp_timestamp_ = 0;

          // Return invalid NTP for this frame; the caller will treat it as
          // "no reliable NTP" and fall back for capture time.
          return NtpTime();
        }
      }

      static int insane_age_log_counter = 0;
      if (++insane_age_log_counter <= 20 ||
          insane_age_log_counter % 100 == 0) {
        RTC_LOG(LS_WARNING)
            << "[Augur-RTCP-Estimate] NTP estimate rejected as insane:"
            << " rtp_timestamp=" << rtp_timestamp
            << ", receiver_capture_ms=" << receiver_capture_ms
            << ", now_ntp_ms=" << now_ntp_ms
            << ", age_ms=" << age_ms
            << " (kMaxFrameAgeMs=" << kMaxFrameAgeMs
            << ", kMaxFutureMs=" << kMaxFutureMs << ")"
            << ", count=" << insane_age_log_counter;
      }
      // Return invalid NTP so callers treat this as "no reliable NTP" for
      // this RTP timestamp.
      return NtpTime();
    }
  }

  Timestamp now = clock_->CurrentTime();
  if (now - last_timing_log_ > kTimingLogInterval) {
    RTC_LOG(LS_INFO) << "RTP timestamp: " << rtp_timestamp
                     << " in NTP clock: " << sender_capture.ToMs()
                     << " estimated time in receiver NTP clock: "
                     << receiver_capture.ToMs();
    last_timing_log_ = now;
  }

  return receiver_capture;
}

int64_t RemoteNtpTimeEstimator::UnwrapRtp(uint32_t rtp_timestamp) {
  int64_t rtp = static_cast<int64_t>(rtp_timestamp);
  if (!has_last_unwrapped_rtp_) {
    last_unwrapped_rtp_timestamp_ = rtp;
    has_last_unwrapped_rtp_ = true;
  } else {
    // Simple unwrap: if the jump is larger than half the 32-bit range, assume
    // wrap-around. This is only used for coarse epoch tracking, not for
    // precise timing.
    int64_t last32 = static_cast<int64_t>(
        static_cast<uint32_t>(last_unwrapped_rtp_timestamp_));
    int64_t diff = rtp - last32;
    if (diff > 0x80000000LL) {
      // Wrapped backwards.
      last_unwrapped_rtp_timestamp_ -= (0x100000000LL - diff);
    } else if (diff < -0x80000000LL) {
      // Wrapped forwards.
      last_unwrapped_rtp_timestamp_ += (diff + 0x100000000LL);
    } else {
      last_unwrapped_rtp_timestamp_ += diff;
    }
  }

  // Update observed range for epoch tracking when called from UpdateRtcpTimestamp.
  if (min_rtp_timestamp_observed_ == 0 && max_rtp_timestamp_observed_ == 0) {
    min_rtp_timestamp_observed_ = last_unwrapped_rtp_timestamp_;
    max_rtp_timestamp_observed_ = last_unwrapped_rtp_timestamp_;
  } else {
    min_rtp_timestamp_observed_ =
        std::min(min_rtp_timestamp_observed_, last_unwrapped_rtp_timestamp_);
    max_rtp_timestamp_observed_ =
        std::max(max_rtp_timestamp_observed_, last_unwrapped_rtp_timestamp_);
  }

  return last_unwrapped_rtp_timestamp_;
}

absl::optional<int64_t>
RemoteNtpTimeEstimator::EstimateRemoteToLocalClockOffset() {
  int num_samples = ntp_clocks_offset_estimator_.GetNumberOfSamplesStored();
  
  // CRITICAL FIX: Allow using offset with just 1 sample for faster convergence
  // Original requirement was 2 samples, but we can use 1 sample if available
  // This helps when RTCP SRs are mostly kSameMeasurement (same RTP timestamp)
  constexpr int kMinimumSamplesForOffset = 1;  // Reduced from kMinimumNumberOfSamples (2)
  
  if (num_samples < kMinimumSamplesForOffset) {
    // CRITICAL DIAGNOSTIC: Log why offset is not available
    static int no_offset_log_counter = 0;
    if (++no_offset_log_counter <= 10 || no_offset_log_counter % 100 == 0) {
      RTC_LOG(LS_INFO) << "[Augur-RTCP-Offset] EstimateRemoteToLocalClockOffset() not available:"
                       << " num_samples=" << num_samples
                       << ", required=" << kMinimumSamplesForOffset
                       << " (need at least " << kMinimumSamplesForOffset << " kNewMeasurement RTCP SR)"
                       << ", count=" << no_offset_log_counter;
    }
    return absl::nullopt;
  }
  
  int64_t filtered_value = ntp_clocks_offset_estimator_.GetFilteredValue();
  
  // CRITICAL DIAGNOSTIC: Log successful offset retrieval
  static int offset_available_log_counter = 0;
  if (++offset_available_log_counter <= 10 || offset_available_log_counter % 100 == 0) {
    constexpr int64_t kNtpUnitsPerMs = (1LL << 32) / 1000;
    int64_t offset_ms = filtered_value / kNtpUnitsPerMs;
    RTC_LOG(LS_INFO) << "[Augur-RTCP-Offset] EstimateRemoteToLocalClockOffset() available:"
                     << " num_samples=" << num_samples
                     << ", offset=" << filtered_value << " (NTP units, " << offset_ms << "ms)"
                     << " (using " << kMinimumSamplesForOffset << " sample minimum, original was " << kMinimumNumberOfSamples << ")"
                     << ", count=" << offset_available_log_counter;
  }
  return filtered_value;
}

}  // namespace webrtc
