/*
 *  Copyright (c) 2012 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include "system_wrappers/include/rtp_to_ntp_estimator.h"

#include <stddef.h>

#include <cmath>
#include <vector>

#include "api/array_view.h"
#include "rtc_base/checks.h"
#include "rtc_base/logging.h"
#include "rtc_base/numerics/safe_conversions.h"

namespace webrtc {
namespace {
// Maximum number of RTCP SR reports to use to map between RTP and NTP.
constexpr size_t kNumRtcpReportsToUse = 20;
// Don't allow NTP timestamps to jump more than 1 hour. Chosen arbitrary as big
// enough to not affect normal use-cases. Yet it is smaller than RTP wrap-around
// half-period (90khz RTP clock wrap-arounds every 13.25 hours). After half of
// wrap-around period it is impossible to unwrap RTP timestamps correctly.
constexpr uint64_t kMaxAllowedRtcpNtpInterval = uint64_t{60 * 60} << 32;
}  // namespace

void RtpToNtpEstimator::UpdateParameters() {
  size_t n = measurements_.size();
  if (n < 2)
    return;

  // Run linear regression:
  // Given x[] and y[] writes out such k and b that line y=k*x+b approximates
  // given points in the best way (Least Squares Method).
  auto x = [](const RtcpMeasurement& m) {
    return static_cast<double>(m.unwrapped_rtp_timestamp);
  };
  auto y = [](const RtcpMeasurement& m) {
    return static_cast<double>(static_cast<uint64_t>(m.ntp_time));
  };

  double avg_x = 0;
  double avg_y = 0;
  for (const RtcpMeasurement& m : measurements_) {
    avg_x += x(m);
    avg_y += y(m);
  }
  avg_x /= n;
  avg_y /= n;

  double variance_x = 0;
  double covariance_xy = 0;
  for (const RtcpMeasurement& m : measurements_) {
    double normalized_x = x(m) - avg_x;
    double normalized_y = y(m) - avg_y;
    variance_x += normalized_x * normalized_x;
    covariance_xy += normalized_x * normalized_y;
  }

  if (std::fabs(variance_x) < 1e-8)
    return;

  double k = covariance_xy / variance_x;
  double b = avg_y - k * avg_x;
  params_ = {{.slope = k, .offset = b}};

  // Augur: Diagnostic logging for RTP->NTP regression parameters.
  // This helps us understand when the estimator actually becomes trained
  // and what frequency/offset it has inferred from RTCP SR samples.
  static int params_log_counter = 0;
  if (++params_log_counter <= 20 || params_log_counter % 100 == 0) {
    // k is in NTP units per RTP tick. Convert to an approximate kHz for
    // easier reasoning: frequency_khz = (2^32 / 1000) / k.
    static constexpr double kNtpUnitPerMs = 4.294967296E6;  // 2^32 / 1000.
    double freq_khz = (std::fabs(k) > 1e-12) ? kNtpUnitPerMs / k : 0.0;

    RTC_LOG(LS_INFO) << "[Augur-RTCP-RtpToNtp] UpdateParameters: n=" << n
                     << ", slope=" << k
                     << ", offset=" << b
                     << ", estimated_freq_khz=" << freq_khz
                     << ", log_count=" << params_log_counter;
  }
}

RtpToNtpEstimator::UpdateResult RtpToNtpEstimator::UpdateMeasurements(
    NtpTime ntp,
    uint32_t rtp_timestamp) {
  int64_t unwrapped_rtp_timestamp = unwrapper_.Unwrap(rtp_timestamp);

  RtcpMeasurement new_measurement = {
      .ntp_time = ntp, .unwrapped_rtp_timestamp = unwrapped_rtp_timestamp};

  for (const RtcpMeasurement& measurement : measurements_) {
    // Use || since two equal timestamps will result in zero frequency.
    if (measurement.ntp_time == ntp ||
        measurement.unwrapped_rtp_timestamp == unwrapped_rtp_timestamp) {
      return kSameMeasurement;
    }
  }

  if (!new_measurement.ntp_time.Valid())
    return kInvalidMeasurement;

  uint64_t ntp_new = static_cast<uint64_t>(new_measurement.ntp_time);
  bool invalid_sample = false;
  const char* invalid_reason = "none";
  int64_t old_rtp_timestamp = 0;
  uint64_t old_ntp = 0;
  if (!measurements_.empty()) {
    old_rtp_timestamp = measurements_.front().unwrapped_rtp_timestamp;
    old_ntp = static_cast<uint64_t>(measurements_.front().ntp_time);
    if (ntp_new <= old_ntp || ntp_new > old_ntp + kMaxAllowedRtcpNtpInterval) {
      invalid_sample = true;
      invalid_reason = "ntp_non_monotonic_or_jump";
    } else if (unwrapped_rtp_timestamp <= old_rtp_timestamp) {
      RTC_LOG(LS_WARNING)
          << "Newer RTCP SR report with older RTP timestamp, dropping";
      invalid_sample = true;
      invalid_reason = "rtp_not_increasing";
    } else if (unwrapped_rtp_timestamp - old_rtp_timestamp > (1 << 25)) {
      // Sanity check. No jumps too far into the future in rtp.
      invalid_sample = true;
      invalid_reason = "rtp_jump_too_large";
    }
  }

  size_t measurements_size_before = measurements_.size();

  if (invalid_sample) {
    ++consecutive_invalid_samples_;
    if (consecutive_invalid_samples_ < kMaxInvalidSamples) {
      // Augur: Log individual invalid samples to understand why SRs are
      // rejected. Limit frequency to avoid log spam.
      static int invalid_log_counter = 0;
      if (++invalid_log_counter <= 20 || invalid_log_counter % 100 == 0) {
        RTC_LOG(LS_INFO)
            << "[Augur-RTCP-RtpToNtp] UpdateMeasurements: INVALID sample"
            << " rtp=" << rtp_timestamp
            << " unwrapped_rtp=" << unwrapped_rtp_timestamp
            << " ntp_ms=" << ntp.ToMs()
            << " old_rtp=" << old_rtp_timestamp
            << " old_ntp_ms="
            << (measurements_size_before > 0
                    ? measurements_.front().ntp_time.ToMs()
                    : -1)
            << " reason=" << invalid_reason
            << " consecutive_invalid=" << consecutive_invalid_samples_
            << " measurements_size_before=" << measurements_size_before
            << " log_count=" << invalid_log_counter;
      }
      return kInvalidMeasurement;
    }
    RTC_LOG(LS_WARNING) << "Multiple consecutively invalid RTCP SR reports, "
                           "clearing measurements.";
    measurements_.clear();
    params_ = absl::nullopt;
  }
  consecutive_invalid_samples_ = 0;

  // Insert new RTCP SR report.
  if (measurements_.size() == kNumRtcpReportsToUse)
    measurements_.pop_back();

  measurements_.push_front(new_measurement);

  // List updated, calculate new parameters.
  UpdateParameters();

  // Augur: Log accepted measurements occasionally to verify that the
  // estimator is being trained with sane RTP/NTP points.
  static int accepted_log_counter = 0;
  if (++accepted_log_counter <= 20 || accepted_log_counter % 100 == 0) {
    RTC_LOG(LS_INFO)
        << "[Augur-RTCP-RtpToNtp] UpdateMeasurements: ACCEPTED sample"
        << " rtp=" << rtp_timestamp
        << " unwrapped_rtp=" << unwrapped_rtp_timestamp
        << " ntp_ms=" << ntp.ToMs()
        << " measurements_size_after=" << measurements_.size()
        << " log_count=" << accepted_log_counter;
  }
  return kNewMeasurement;
}

NtpTime RtpToNtpEstimator::Estimate(uint32_t rtp_timestamp) const {
  if (!params_)
    return NtpTime();

  double estimated =
      static_cast<double>(unwrapper_.Unwrap(rtp_timestamp)) * params_->slope +
      params_->offset + 0.5f;

  return NtpTime(rtc::saturated_cast<uint64_t>(estimated));
}

double RtpToNtpEstimator::EstimatedFrequencyKhz() const {
  if (!params_.has_value()) {
    return 0.0;
  }
  static constexpr double kNtpUnitPerMs = 4.294967296E6;  // 2^32 / 1000.
  return kNtpUnitPerMs / params_->slope;
}

void RtpToNtpEstimator::Reset() {
  measurements_.clear();
  params_ = absl::nullopt;
  consecutive_invalid_samples_ = 0;
  unwrapper_ = RtpTimestampUnwrapper();

  // Augur: Log reset events to understand when higher layers decide to
  // retrain the RTP->NTP mapping (e.g., due to RTP epoch changes).
  static int reset_log_counter = 0;
  if (++reset_log_counter <= 10 || reset_log_counter % 100 == 0) {
    RTC_LOG(LS_INFO) << "[Augur-RTCP-RtpToNtp] Reset() called: clearing measurements and parameters"
                     << ", log_count=" << reset_log_counter;
  }
}

}  // namespace webrtc
