/*
 *  Augur multipath agent implementation.
 */

#include "modules/remote_bitrate_estimator/augur_multipath_agent.h"

#include <algorithm>
#include <atomic>
#include <vector>

#include "modules/remote_bitrate_estimator/augur_latency_stats.h"
#include "rtc_base/logging.h"

namespace {
std::atomic<webrtc::AugurLatencyStats*> g_global_latency_stats{nullptr};
std::atomic<int> g_global_u1_threshold_state{-1};
std::atomic<webrtc::AugurPrimaryLinkType> g_global_primary_link{
    webrtc::AugurPrimaryLinkType::kUnknown};
}  // namespace

namespace webrtc {

AugurLatencyStats* GetGlobalAugurLatencyStats() {
  return g_global_latency_stats.load(std::memory_order_acquire);
}

void SetGlobalAugurLatencyStats(AugurLatencyStats* stats) {
  g_global_latency_stats.store(stats, std::memory_order_release);
}

int GetGlobalAugurU1ThresholdState() {
  return g_global_u1_threshold_state.load(std::memory_order_acquire);
}

void SetGlobalAugurU1ThresholdState(int state_index) {
  g_global_u1_threshold_state.store(state_index, std::memory_order_release);
}

AugurPrimaryLinkType GetGlobalAugurPrimaryLink() {
  return g_global_primary_link.load(std::memory_order_acquire);
}

void SetGlobalAugurPrimaryLink(AugurPrimaryLinkType type) {
  g_global_primary_link.store(type, std::memory_order_release);
}

AugurMultipathAgent::AugurMultipathAgent(AugurLatencyStats* latency_stats,
                                         AugurRttCdfProvider* rtt_provider,
                                         const PolicyConfig& config)
    : latency_stats_(latency_stats),
      rtt_provider_(rtt_provider),
      config_(config),
      u1_threshold_state_(-1),
      u2_threshold_state_(-1) {}

int AugurMultipathAgent::MapToStateFromMs(int64_t in_flight_ms) const {
  if (in_flight_ms < 0) {
    return 0;
  }
  if (in_flight_ms >= AugurLatencyStats::kMaxInFlightMs) {
    return AugurLatencyStats::kNumStates - 1;
  }
  int state_index = static_cast<int>(in_flight_ms / AugurLatencyStats::kStateBinSizeMs);
  return std::min(state_index, AugurLatencyStats::kNumStates - 1);
}

void AugurMultipathAgent::UpdatePolicy() {
  if (!latency_stats_ || !rtt_provider_) {
    u1_threshold_state_ = -1;
    u2_threshold_state_ = -1;
    RTC_LOG(LS_INFO) << "[Augur-Policy] MultipathAgent disabled: missing latency_stats or RTT provider";
    return;
  }

  // --- U2: use existing ComputeU2BackupThreshold with real RTT CDF ---
  std::vector<double> u2_p_backup(AugurLatencyStats::kNumStates, 0.0);
  for (int i = 0; i < AugurLatencyStats::kNumStates; ++i) {
    double state_center_ms = i * AugurLatencyStats::kStateBinSizeMs +
                             0.5 * AugurLatencyStats::kStateBinSizeMs;
    double deadline_ms = config_.t_thresh_ms - state_center_ms;
    if (deadline_ms > 0.0) {
      u2_p_backup[i] = rtt_provider_->GetCellularRttCdf(deadline_ms);
    } else {
      u2_p_backup[i] = 0.0;
    }
  }

  int u2_best_k = latency_stats_->ComputeU2BackupThreshold(u2_p_backup, config_.delta_u2);
  u2_threshold_state_ = u2_best_k;

  if (u2_best_k >= 0) {
    RTC_LOG(LS_INFO) << "[Augur-Policy] U2 threshold: S" << (u2_best_k + 1)
                     << ", delta=" << config_.delta_u2
                     << ", T_thresh=" << config_.t_thresh_ms;
  } else {
    RTC_LOG(LS_INFO) << "[Augur-Policy] U2 threshold: not available";
  }

  // --- U1: build model and run ILP-style threshold search with real RTT CDF ---
  std::vector<AugurLatencyStats::StateStats> u1_model = latency_stats_->GetU1StateModel();

  double p_stall_total = 0.0;
  std::vector<double> a(AugurLatencyStats::kNumStates, 0.0);
  std::vector<double> b(AugurLatencyStats::kNumStates, 0.0);

  for (int i = 0; i < AugurLatencyStats::kNumStates; ++i) {
    const AugurLatencyStats::StateStats& s = u1_model[i];
    a[i] = s.prob_state;
    b[i] = s.prob_stall_given_state;
    p_stall_total += a[i] * b[i];
  }

  int u1_best_k = -1;
  double u1_best_gain = -1.0;

  if (p_stall_total > 0.0) {
    double usage_limit = config_.delta_u1 * p_stall_total;
    double cum_usage = 0.0;
    double cum_gain = 0.0;

    for (int i = AugurLatencyStats::kNumStates - 1; i >= 0; --i) {
      double state_center_ms = i * AugurLatencyStats::kStateBinSizeMs +
                               0.5 * AugurLatencyStats::kStateBinSizeMs;
      double deadline_ms = config_.t_thresh_ms - state_center_ms;
      double c_i = 0.0;
      if (deadline_ms > 0.0) {
        c_i = rtt_provider_->GetCellularRttCdf(deadline_ms);
      }

      cum_usage += a[i];
      cum_gain += a[i] * b[i] * c_i;

      if (cum_usage <= usage_limit && cum_gain > u1_best_gain) {
        u1_best_gain = cum_gain;
        u1_best_k = i;
      }
    }
  }

  if (u1_best_k >= 0) {
    RTC_LOG(LS_INFO) << "[Augur-Policy] U1 threshold: S" << (u1_best_k + 1)
                     << ", delta=" << config_.delta_u1
                     << ", T_thresh=" << config_.t_thresh_ms;
  } else {
    RTC_LOG(LS_INFO) << "[Augur-Policy] U1 threshold: not available";
  }

  u1_threshold_state_ = u1_best_k;
  SetGlobalAugurU1ThresholdState(u1_best_k);
}

bool AugurMultipathAgent::ShouldUseCellularForRetransmission(
    int64_t u1_inflight_ms) const {
  if (!latency_stats_ || !rtt_provider_) {
    return false;
  }
  if (u1_threshold_state_ < 0) {
    return false;
  }
  int state_index = MapToStateFromMs(u1_inflight_ms);
  if (state_index < u1_threshold_state_) {
    return false;
  }

  double state_center_ms = state_index * AugurLatencyStats::kStateBinSizeMs +
                           0.5 * AugurLatencyStats::kStateBinSizeMs;
  double deadline_ms = config_.t_thresh_ms - state_center_ms;
  if (deadline_ms <= 0.0) {
    return false;
  }
  double p_backup = rtt_provider_->GetCellularRttCdf(deadline_ms);
  return p_backup > 0.0;
}

bool AugurMultipathAgent::ShouldSwitchPrimaryToCellular(
    int64_t u2_inflight_ms) const {
  if (!latency_stats_ || !rtt_provider_) {
    return false;
  }
  if (u2_threshold_state_ < 0) {
    return false;
  }
  int state_index = MapToStateFromMs(u2_inflight_ms);
  if (state_index < u2_threshold_state_) {
    return false;
  }

  double state_center_ms = state_index * AugurLatencyStats::kStateBinSizeMs +
                           0.5 * AugurLatencyStats::kStateBinSizeMs;
  double deadline_ms = config_.t_thresh_ms - state_center_ms;
  if (deadline_ms <= 0.0) {
    return false;
  }
  double p_backup = rtt_provider_->GetCellularRttCdf(deadline_ms);
  return p_backup > 0.0;
}

}  // namespace webrtc
