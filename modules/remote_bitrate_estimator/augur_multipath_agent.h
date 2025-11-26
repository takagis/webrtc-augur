/*
 *  Augur multipath agent for ILP-style backup path policy.
 */

#ifndef MODULES_REMOTE_BITRATE_ESTIMATOR_AUGUR_MULTIPATH_AGENT_H_
#define MODULES_REMOTE_BITRATE_ESTIMATOR_AUGUR_MULTIPATH_AGENT_H_

#include <cstdint>

namespace webrtc {

class AugurLatencyStats;

// Abstract RTT CDF provider for cellular path.
class AugurRttCdfProvider {
 public:
  virtual ~AugurRttCdfProvider() = default;

  // Returns P(RTT_cell <= t_ms).
  virtual double GetCellularRttCdf(double t_ms) const = 0;
};

AugurLatencyStats* GetGlobalAugurLatencyStats();
void SetGlobalAugurLatencyStats(AugurLatencyStats* stats);

int GetGlobalAugurU1ThresholdState();
void SetGlobalAugurU1ThresholdState(int state_index);

enum class AugurPrimaryLinkType { kUnknown = 0, kWiFi = 1, kCellular = 2 };
AugurPrimaryLinkType GetGlobalAugurPrimaryLink();
void SetGlobalAugurPrimaryLink(AugurPrimaryLinkType type);

class AugurMultipathAgent {
 public:
  struct PolicyConfig {
    double delta_u1;
    double delta_u2;
    double t_thresh_ms;

    PolicyConfig() : delta_u1(3.5), delta_u2(3.5), t_thresh_ms(200.0) {}
  };

  AugurMultipathAgent(AugurLatencyStats* latency_stats,
                      AugurRttCdfProvider* rtt_provider,
                      const PolicyConfig& config = PolicyConfig());

  // Recompute U1/U2 thresholds using current latency stats and RTT CDF.
  void UpdatePolicy();

  // Online decisions based on current thresholds.
  bool ShouldUseCellularForRetransmission(int64_t u1_inflight_ms) const;
  bool ShouldSwitchPrimaryToCellular(int64_t u2_inflight_ms) const;

  int u1_threshold_state() const { return u1_threshold_state_; }
  int u2_threshold_state() const { return u2_threshold_state_; }

 private:
  int MapToStateFromMs(int64_t in_flight_ms) const;

  AugurLatencyStats* latency_stats_;
  AugurRttCdfProvider* rtt_provider_;
  PolicyConfig config_;

  int u1_threshold_state_;
  int u2_threshold_state_;
};

}  // namespace webrtc

#endif  // MODULES_REMOTE_BITRATE_ESTIMATOR_AUGUR_MULTIPATH_AGENT_H_
