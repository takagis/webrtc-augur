/*
 *  Copyright (c) 2024 The Augur project authors. All Rights Reserved.
 *
 *  Augur latency statistics module for U1/U2 state tracking and stall probability calculation.
 */

#ifndef MODULES_REMOTE_BITRATE_ESTIMATOR_AUGUR_LATENCY_STATS_H_
#define MODULES_REMOTE_BITRATE_ESTIMATOR_AUGUR_LATENCY_STATS_H_

#include <cstdint>
#include <map>
#include <queue>
#include <set>
#include <unordered_map>
#include <vector>

#include "api/units/timestamp.h"
#include "rtc_base/synchronization/mutex.h"
#include "rtc_base/thread_annotations.h"

namespace webrtc {

// Augur latency statistics module
// Tracks U1 (single frame in-flight time) and U2 (oldest unconfirmed frame in-flight time)
// Calculates state probabilities and stall probabilities over a 5-minute sliding window
class AugurLatencyStats {
 public:
  // State bin configuration
  static constexpr int kNumStates = 16;           // S1-S40
  static constexpr int64_t kStateBinSizeMs = 25;  // 25ms per state
  static constexpr int64_t kMaxInFlightMs = 400;  // Max in-flight time (S40)
  static constexpr int64_t kTimeoutMs = 5000;      // Frame timeout threshold
  static constexpr int64_t kWindowSizeMs = 300000; // 5 minutes sliding window
  static constexpr int64_t kLogIntervalMs = 10000; // 10 seconds log interval
  static constexpr int kTopNStates = 5;            // Top-N states to log

  AugurLatencyStats();
  ~AugurLatencyStats();

  // Record U1: single frame in-flight time (called when ACK received)
  // - in_flight_ms: time from send to ACK receipt
  // - stall_flag: whether this frame had stall (from TransportFeedback extension)
  void RecordU1(int64_t in_flight_ms, bool stall_flag);

  // Record U1 directly (for external use when in-flight time is already calculated)
  // This is called internally by OnFrameAcked, but can also be called directly
  void RecordU1Direct(int64_t in_flight_ms, bool stall_flag, uint32_t frame_id = 0);

  // Record U2: oldest unconfirmed frame in-flight time (called periodically, e.g., every 50ms)
  // - in_flight_ms: time from send to now for oldest unconfirmed frame
  // - stall_flag: whether this frame timed out (>5000ms) or had stall from ACK
  void RecordU2(int64_t in_flight_ms, bool stall_flag);
  
  // Frame tracking for U2 calculation
  // Called when frame is sent
  void OnFrameSent(uint32_t frame_id, Timestamp send_time);

  // Called when frame ACK is received
  // Returns true if frame was found and recorded, false if frame not found
  bool OnFrameAcked(uint32_t frame_id, bool stall_flag);
  
  // Update stall_flag for an already-acked frame (if frame_id matches)
  // This allows us to use the latest (most accurate) stall_flag
  void UpdateFrameStallFlag(uint32_t frame_id, bool stall_flag);

  // Week 3: State backtracking - associate stall event with U1/U2 state
  // stall_timestamp_ms: render_time when stall occurred (receiver local time)
  // This method finds the closest U1/U2 state record at the time of stall and updates stall count
  void AssociateStallWithState(uint32_t frame_id, int64_t stall_timestamp_ms, bool is_u1);

  // Periodic processing (should be called every 50ms or so)
  // Returns true if statistics were logged
  bool ProcessPeriodic(Timestamp now);

  // Get current statistics (for testing/debugging)
  struct StateStats {
    int64_t total_count = 0;      // Total occurrences of this state
    int64_t stall_count = 0;       // Stall occurrences in this state
    double prob_state = 0.0;       // P(Si) - State appearance probability
    double prob_stall_given_state = 0.0;  // P(stall|Si) - Conditional stall probability
    double prob_stall_overall = 0.0; // P(stall) - Overall stall probability (for this state space)
  };
  
  std::vector<StateStats> GetCurrentStats();
  std::vector<StateStats> GetU1StateModel();
  std::vector<StateStats> GetU2StateModel();
  int ComputeU2BackupThreshold(const std::vector<double>& p_backup,
                               double delta);
  int64_t GetOldestInFlightMs();

  void MarkFrameU1Retransmitted(uint32_t frame_id);

  struct PendingFrameInfo {
    uint32_t frame_id;
    int64_t in_flight_ms;
  };

  std::vector<PendingFrameInfo> GetUnconfirmedFramesSnapshot();

 private:
  // Map in-flight time to state index (0-39 for S1-S40)
  int MapToState(int64_t in_flight_ms) const;

  // Update statistics from raw data (separate for U1 and U2)
  void UpdateStatistics() RTC_EXCLUSIVE_LOCKS_REQUIRED(&lock_);

  // Log statistics (all 40 states, separate for U1 and U2)
  void LogStatistics() RTC_EXCLUSIVE_LOCKS_REQUIRED(&lock_);
  
  // Update and log statistics for U1 (frame retransmission state space)
  void UpdateAndLogU1Statistics() RTC_EXCLUSIVE_LOCKS_REQUIRED(&lock_);
  
  // Update and log statistics for U2 (main path switching state space)
  void UpdateAndLogU2Statistics() RTC_EXCLUSIVE_LOCKS_REQUIRED(&lock_);

  // Clean up old data (older than 5 minutes)
  void CleanupOldData(Timestamp now) RTC_EXCLUSIVE_LOCKS_REQUIRED(&lock_);

  // Unconfirmed frame entry
  struct UnconfirmedFrame {
    UnconfirmedFrame() = delete;  // No default constructor
    UnconfirmedFrame(uint32_t id, Timestamp time)
        : frame_id(id), send_time(time) {}
    uint32_t frame_id;
    Timestamp send_time;
    mutable bool has_stall_from_ack = false;  // Set when ACK with stall is received
    mutable bool has_u1_retransmitted = false;  // Set when U1-based retransmission is triggered
  };

  Mutex lock_;

  // Raw data storage (with timestamps for sliding window)
  struct DataPoint {
    DataPoint() = delete;  // No default constructor
    DataPoint(Timestamp ts, int state, bool stall, bool u1, uint32_t frame_id = 0)
        : timestamp(ts), state_index(state), is_stall(stall), is_u1(u1), frame_id(frame_id) {}
    Timestamp timestamp;
    int state_index;  // 0-39
    bool is_stall;
    bool is_u1;       // true for U1, false for U2
    uint32_t frame_id = 0;  // Frame ID (RTP timestamp) for updating stall_flag
  };
  std::vector<DataPoint> u1_data_points_ RTC_GUARDED_BY(&lock_);
  std::vector<DataPoint> u2_data_points_ RTC_GUARDED_BY(&lock_);
  
  // Debug: Track statistics for diagnosing low P(stall)
  int64_t u1_stall_updates_success_ RTC_GUARDED_BY(&lock_) = 0;  // Successful stall updates via AssociateStallWithState
  int64_t u1_stall_updates_failed_ RTC_GUARDED_BY(&lock_) = 0;   // Failed stall updates (frame_id not found)

  // Unconfirmed frame queue (for U2 calculation)
  // Use a set sorted by send_time for efficient oldest frame access (O(1) to get oldest)
  // Also maintain a map for O(log n) lookup by frame_id when ACK is received
  struct FrameTimeComparator {
    bool operator()(const UnconfirmedFrame& a, const UnconfirmedFrame& b) const {
      // Sort by send_time (earliest first), then by frame_id for uniqueness
      if (a.send_time != b.send_time) {
        return a.send_time < b.send_time;
      }
      return a.frame_id < b.frame_id;
    }
  };
  std::set<UnconfirmedFrame, FrameTimeComparator> unconfirmed_frames_by_time_ RTC_GUARDED_BY(&lock_);
  std::unordered_map<uint32_t, std::set<UnconfirmedFrame, FrameTimeComparator>::iterator> 
      unconfirmed_frames_by_id_ RTC_GUARDED_BY(&lock_);

  // Computed statistics (updated periodically)
  std::vector<StateStats> state_stats_ RTC_GUARDED_BY(&lock_);

  // Last log time
  Timestamp last_log_time_ RTC_GUARDED_BY(&lock_);

  // Last periodic process time (for U2 sampling)
  Timestamp last_process_time_ RTC_GUARDED_BY(&lock_);
};

}  // namespace webrtc

#endif  // MODULES_REMOTE_BITRATE_ESTIMATOR_AUGUR_LATENCY_STATS_H_

