/*
 *  Copyright (c) 2024 The Augur project authors. All Rights Reserved.
 *
 *  Augur latency statistics module implementation.
 */

#include "modules/remote_bitrate_estimator/augur_latency_stats.h"

#include <algorithm>
#include <cmath>
#include <sstream>

#include "rtc_base/logging.h"
#include "system_wrappers/include/clock.h"

namespace webrtc {

AugurLatencyStats::AugurLatencyStats()
    : last_log_time_(Timestamp::MinusInfinity()),
      last_process_time_(Timestamp::MinusInfinity()) {
  state_stats_.resize(kNumStates);
}

AugurLatencyStats::~AugurLatencyStats() = default;

int AugurLatencyStats::MapToState(int64_t in_flight_ms) const {
  if (in_flight_ms < 0) {
    return 0;  // Invalid, map to S1
  }
  if (in_flight_ms >= kMaxInFlightMs) {
    return kNumStates - 1;  // S40
  }
  // Map to state: [0, 50) -> S1 (index 0), [50, 100) -> S2 (index 1), etc.
  int state_index = static_cast<int>(in_flight_ms / kStateBinSizeMs);
  return std::min(state_index, kNumStates - 1);
}

int64_t AugurLatencyStats::GetOldestInFlightMs() {
  MutexLock lock(&lock_);

  if (unconfirmed_frames_by_time_.empty()) {
    return -1;
  }

  Timestamp now = Clock::GetRealTimeClock()->CurrentTime();
  const UnconfirmedFrame& oldest_frame = *unconfirmed_frames_by_time_.begin();
  return (now - oldest_frame.send_time).ms();
}

std::vector<AugurLatencyStats::PendingFrameInfo>
AugurLatencyStats::GetUnconfirmedFramesSnapshot() {
  std::vector<PendingFrameInfo> result;

  MutexLock lock(&lock_);
  if (unconfirmed_frames_by_time_.empty()) {
    return result;
  }

  Timestamp now = Clock::GetRealTimeClock()->CurrentTime();
  result.reserve(unconfirmed_frames_by_time_.size());
  for (const UnconfirmedFrame& frame : unconfirmed_frames_by_time_) {
    if (frame.has_u1_retransmitted) {
      continue;
    }
    PendingFrameInfo info;
    info.frame_id = frame.frame_id;
    info.in_flight_ms = (now - frame.send_time).ms();
    result.push_back(info);
  }

  return result;
}

void AugurLatencyStats::MarkFrameU1Retransmitted(uint32_t frame_id) {
  MutexLock lock(&lock_);

  auto it = unconfirmed_frames_by_id_.find(frame_id);
  if (it == unconfirmed_frames_by_id_.end()) {
    return;
  }

  auto set_it = it->second;
  set_it->has_u1_retransmitted = true;
}

void AugurLatencyStats::RecordU1(int64_t in_flight_ms, bool stall_flag) {
  RecordU1Direct(in_flight_ms, stall_flag);
}

void AugurLatencyStats::RecordU1Direct(int64_t in_flight_ms, bool stall_flag, uint32_t frame_id) {
  MutexLock lock(&lock_);
  
  int state_index = MapToState(in_flight_ms);
  Timestamp now = Clock::GetRealTimeClock()->CurrentTime();
  
  DataPoint point(now, state_index, stall_flag, true, frame_id);
  u1_data_points_.push_back(point);
  
  // Cleanup old data periodically
  if (u1_data_points_.size() > 10000) {  // Prevent unbounded growth
    CleanupOldData(now);
  }
}

void AugurLatencyStats::RecordU2(int64_t in_flight_ms, bool stall_flag) {
  MutexLock lock(&lock_);
  
  int state_index = MapToState(in_flight_ms);
  Timestamp now = Clock::GetRealTimeClock()->CurrentTime();
  
  DataPoint point(now, state_index, stall_flag, false);
  u2_data_points_.push_back(point);
  
  // Cleanup old data periodically (but don't call CleanupOldData here to avoid recursion)
  // Cleanup will be done in ProcessPeriodic
}

void AugurLatencyStats::OnFrameSent(uint32_t frame_id, Timestamp send_time) {
  MutexLock lock(&lock_);
  
  // Remove existing entry if frame_id already exists (frame resent)
  auto id_it = unconfirmed_frames_by_id_.find(frame_id);
  if (id_it != unconfirmed_frames_by_id_.end()) {
    // Frame already exists, remove old entry
    unconfirmed_frames_by_time_.erase(id_it->second);
    unconfirmed_frames_by_id_.erase(id_it);
    static int duplicate_sent_counter = 0;
    if (++duplicate_sent_counter % 100 == 0) {
      RTC_LOG(LS_INFO) << "[Augur-LatencyStats-Debug] Duplicate OnFrameSent: frame_id=" << frame_id
                       << ", unconfirmed_frames_ size=" << unconfirmed_frames_by_time_.size();
    }
  }
  
  // Insert new frame (sorted by send_time)
  UnconfirmedFrame frame(frame_id, send_time);
  auto time_it = unconfirmed_frames_by_time_.insert(frame).first;
  unconfirmed_frames_by_id_[frame_id] = time_it;
  
  // Debug: Log frame sent (reduced frequency to avoid too much logging)
  // Note: time_diff_ms=0 is normal, as send_time is the current time when frame is sent
  static int sent_log_counter = 0;
  if (++sent_log_counter % 1000 == 0) {
    int64_t send_time_ms = send_time.ms();
    Timestamp now = Clock::GetRealTimeClock()->CurrentTime();
    int64_t now_ms = now.ms();
    RTC_LOG(LS_INFO) << "[Augur-LatencyStats-Debug] Frame sent: frame_id=" << frame_id
                     << ", send_time_ms=" << send_time_ms
                     << ", now_ms=" << now_ms
                     << ", time_diff_ms=" << (now_ms - send_time_ms)
                     << ", unconfirmed_frames_ size=" << unconfirmed_frames_by_time_.size();
  }
  
  RTC_LOG(LS_VERBOSE) << "[Augur-LatencyStats] Frame sent: frame_id=" << frame_id
                      << ", unconfirmed_frames_ size=" << unconfirmed_frames_by_time_.size();
}

bool AugurLatencyStats::OnFrameAcked(uint32_t frame_id, bool stall_flag) {
  Timestamp now = Clock::GetRealTimeClock()->CurrentTime();
  int64_t in_flight_ms = 0;
  bool found = false;
  size_t unconfirmed_size = 0;
  Timestamp send_time = Timestamp::MinusInfinity();
  
  {
    MutexLock lock(&lock_);
    
    // Find and remove the frame from unconfirmed queue
    // Use frame_id map for O(1) lookup
    auto id_it = unconfirmed_frames_by_id_.find(frame_id);
    if (id_it != unconfirmed_frames_by_id_.end()) {
      auto time_it = id_it->second;
      send_time = time_it->send_time;
      in_flight_ms = (now - send_time).ms();
      found = true;
      // Remove from both data structures
      unconfirmed_frames_by_time_.erase(time_it);
      unconfirmed_frames_by_id_.erase(id_it);
    }
    
    // Get size while holding the lock
    unconfirmed_size = unconfirmed_frames_by_time_.size();
  }
  
  // Record U1 (outside lock to avoid recursion)
  if (found) {
    // Debug: Log detailed timing information
    // Note: U1 = ACK接收时间 - 帧发送时间
    // This should be the RTT (round-trip time) for the frame
    // in_flight_ms is calculated as (now - send_time).ms() in the lock, which is correct
    // We use in_flight_ms directly instead of recalculating to avoid clock source mismatch
    
    // Log every 50th frame to see the pattern (matching TransportFeedback log frequency)
    static int log_counter = 0;
    static int64_t max_in_flight = 0;
    static int64_t min_in_flight = 1000000;
    if (++log_counter % 50 == 0) {
      if (in_flight_ms > max_in_flight) max_in_flight = in_flight_ms;
      if (in_flight_ms < min_in_flight) min_in_flight = in_flight_ms;
      int64_t send_time_ms = send_time.ms();
      int64_t now_ms = now.ms();
      RTC_LOG(LS_INFO) << "[Augur-LatencyStats-Debug] U1 calculation: frame_id=" << frame_id
                       << ", send_time_ms=" << send_time_ms
                       << ", now_ms=" << now_ms
                       << ", in_flight_ms=" << in_flight_ms
                       << " (calculated as now - send_time)"
                       << ", state_index=" << MapToState(in_flight_ms)
                       << ", stall_flag=" << stall_flag
                       << ", min=" << min_in_flight << ", max=" << max_in_flight;
    }
    
    RecordU1Direct(in_flight_ms, stall_flag, frame_id);
    RTC_LOG(LS_VERBOSE) << "[Augur-LatencyStats] U1 recorded: frame_id=" << frame_id
                        << ", in_flight_ms=" << in_flight_ms
                        << ", stall_flag=" << stall_flag;
    return true;
  } else {
    // Log when frame is not found (this is important for debugging)
    static int not_found_counter = 0;
    if (++not_found_counter % 50 == 0 || stall_flag) {
      // Log more frequently if stall_flag is true, as this is important
      RTC_LOG(LS_INFO) << "[Augur-LatencyStats-Debug] U1 NOT found: frame_id=" << frame_id
                       << ", unconfirmed_frames_ size=" << unconfirmed_size
                       << ", stall_flag=" << stall_flag;
      
      // Also log a few sample frame_ids from unconfirmed_frames_ to help debug
      if (unconfirmed_size > 0 && unconfirmed_size <= 20) {
        std::string sample_ids;
        int count = 0;
        MutexLock lock(&lock_);
        for (const auto& frame : unconfirmed_frames_by_time_) {
          if (count++ >= 5) break;
          if (!sample_ids.empty()) sample_ids += ", ";
          sample_ids += std::to_string(frame.frame_id);
        }
        RTC_LOG(LS_INFO) << "[Augur-LatencyStats-Debug] Sample unconfirmed frame_ids: [" 
                         << sample_ids << "]";
      }
    }
    RTC_LOG(LS_VERBOSE) << "[Augur-LatencyStats] U1 NOT recorded: frame_id=" << frame_id
                        << " not found in unconfirmed_frames_ (size=" 
                        << unconfirmed_size << ")";
    return false;
  }
}

void AugurLatencyStats::UpdateFrameStallFlag(uint32_t frame_id, bool stall_flag) {
  MutexLock lock(&lock_);
  
  // Find and update the most recent U1 DataPoint with matching frame_id
  // Search from the end (most recent) to find the latest entry
  bool found = false;
  for (auto it = u1_data_points_.rbegin(); it != u1_data_points_.rend(); ++it) {
    if (it->frame_id == frame_id) {
      // Found matching frame_id, update stall_flag
      bool old_stall_flag = it->is_stall;
      it->is_stall = stall_flag;
      found = true;
      
      // Debug: Log when stall_flag changes from false to true
      static int update_log_counter = 0;
      if (++update_log_counter % 50 == 0 || (old_stall_flag != stall_flag && stall_flag)) {
        RTC_LOG(LS_INFO) << "[Augur-LatencyStats-Debug] Updated stall_flag: frame_id=" << frame_id
                        << ", old_stall=" << old_stall_flag << " -> new_stall=" << stall_flag
                        << ", state_index=" << it->state_index
                        << ", u1_data_points_size=" << u1_data_points_.size();
      }
      RTC_LOG(LS_VERBOSE) << "[Augur-LatencyStats] Updated stall_flag for frame_id=" << frame_id
                          << ", new_stall_flag=" << stall_flag;
      break;  // Found and updated, exit loop
    }
  }
  
  // Frame not found in u1_data_points_ (may have been cleaned up or not recorded yet)
  if (!found) {
    static int not_found_counter = 0;
    if (++not_found_counter % 50 == 0 || stall_flag) {
      RTC_LOG(LS_INFO) << "[Augur-LatencyStats-Debug] UpdateFrameStallFlag: frame_id=" << frame_id
                       << " not found in u1_data_points_ (size=" << u1_data_points_.size() << ")"
                       << ", stall_flag=" << stall_flag;
    }
  }
}

// Week 3: State backtracking - associate stall event with U1/U2 state
void AugurLatencyStats::AssociateStallWithState(uint32_t frame_id, int64_t stall_timestamp_ms, bool is_u1) {
  MutexLock lock(&lock_);
  
  // Convert receiver's render_time (stall_timestamp_ms) to sender's local time
  // Note: stall_timestamp_ms is receiver's local time when frame was rendered
  // We need to find the closest U1/U2 state record at that time
  // Since we don't have perfect clock synchronization, we use a heuristic:
  // - For U1: find the DataPoint with matching frame_id (most accurate)
  // - For U2: find the closest DataPoint by timestamp (within reasonable window)
  
  if (is_u1) {
    // For U1: find DataPoint with matching frame_id (most accurate)
    bool found = false;
    for (auto it = u1_data_points_.rbegin(); it != u1_data_points_.rend(); ++it) {
      if (it->frame_id == frame_id) {
        // Found matching frame_id, update stall_flag if not already set
        if (!it->is_stall) {
          it->is_stall = true;
          found = true;
          u1_stall_updates_success_++;
          
          static int u1_stall_counter = 0;
          if (++u1_stall_counter % 50 == 0) {
            RTC_LOG(LS_INFO) << "[Augur-Week3] U1 state backtracking: frame_id=" << frame_id
                            << ", state_index=" << it->state_index
                            << ", stall_timestamp_ms=" << stall_timestamp_ms
                            << ", record_timestamp_ms=" << it->timestamp.ms()
                            << ", success_count=" << u1_stall_updates_success_;
          }
        } else {
          // Already marked as stall, but still count as found
          found = true;
        }
        break;
      }
    }
    
    if (!found) {
      u1_stall_updates_failed_++;
      static int u1_not_found_counter = 0;
      if (++u1_not_found_counter % 50 == 0 || u1_not_found_counter <= 10) {
        RTC_LOG(LS_WARNING) << "[Augur-Week3] U1 state backtracking failed: frame_id=" << frame_id
                        << " not found in u1_data_points_ (size=" << u1_data_points_.size() << ")"
                        << ", failed_count=" << u1_stall_updates_failed_
                        << ", success_count=" << u1_stall_updates_success_
                        << " (this means stall events are not being associated with U1 states)";
      }
    }
  } else {
    // For U2: find closest DataPoint by timestamp (within 500ms window)
    // Since U2 is sampled periodically, we find the closest U2 record
    if (!unconfirmed_frames_by_time_.empty()) {
      Timestamp now = Clock::GetRealTimeClock()->CurrentTime();
      const UnconfirmedFrame& oldest_frame = *unconfirmed_frames_by_time_.begin();
      int64_t in_flight_ms = (now - oldest_frame.send_time).ms();
      int state_index = MapToState(in_flight_ms);
      DataPoint point(now, state_index, true, false);
      u2_data_points_.push_back(point);

      static int u2_stall_counter = 0;
      if (++u2_stall_counter % 50 == 0) {
        RTC_LOG(LS_INFO) << "[Augur-Week3] U2 stall recorded at current state: frame_id=" << frame_id
                        << ", state_index=" << state_index
                        << ", in_flight_ms=" << in_flight_ms
                        << ", now_ms=" << now.ms();
      }
    } else {
      static int u2_not_found_counter = 0;
      if (++u2_not_found_counter % 50 == 0) {
        RTC_LOG(LS_INFO) << "[Augur-Week3] U2 stall event but no unconfirmed frames: frame_id=" << frame_id
                        << ", stall_timestamp_ms=" << stall_timestamp_ms
                        << " (unconfirmed_frames_size=0)";
      }
    }
  }
}

bool AugurLatencyStats::ProcessPeriodic(Timestamp now) {
  MutexLock lock(&lock_);
  
  bool logged = false;
  
  // Sample U2: check oldest unconfirmed frame
  // Only sample if at least 50ms has passed since last sampling
  // This ensures U2 sampling frequency is approximately 50ms (20Hz)
  bool should_sample = false;
  if (!last_process_time_.IsFinite()) {
    // First call: always sample
    should_sample = true;
  } else if (now - last_process_time_ >= TimeDelta::Millis(50)) {
    // At least 50ms has passed: sample
    should_sample = true;
  }
  // Otherwise: skip this sampling cycle
  
  if (should_sample) {
    if (!unconfirmed_frames_by_time_.empty()) {
      // Get oldest frame (first element in set, which is sorted by send_time)
      auto oldest_it = unconfirmed_frames_by_time_.begin();
      const UnconfirmedFrame& oldest_frame = *oldest_it;
      int64_t in_flight_ms = (now - oldest_frame.send_time).ms();
      
      bool stall_flag = false;
      if (in_flight_ms > kTimeoutMs) {
        // Frame timed out, mark as stall and remove
        stall_flag = true;
        // Remove from both data structures
        unconfirmed_frames_by_id_.erase(oldest_frame.frame_id);
        unconfirmed_frames_by_time_.erase(oldest_it);
      } else {
        // Normal sampling
        stall_flag = oldest_frame.has_stall_from_ack;
      }
      
      // Record U2 (inline to avoid recursion)
      int state_index = MapToState(in_flight_ms);
      DataPoint point(now, state_index, stall_flag, false);
      u2_data_points_.push_back(point);
    }
    last_process_time_ = now;
  }
  
  // Cleanup old data
  CleanupOldData(now);
  
  // Update statistics
  UpdateStatistics();
  
  // Log periodically
  if (now - last_log_time_ >= TimeDelta::Millis(kLogIntervalMs)) {
    LogStatistics();
    last_log_time_ = now;
    logged = true;
  }
  
  return logged;
}

void AugurLatencyStats::CleanupOldData(Timestamp now) {
  // Calculate cutoff time: data points older than 5 minutes should be removed
  // cutoff = now - 5 minutes
  Timestamp cutoff = now - TimeDelta::Millis(kWindowSizeMs);
  
  // Cleanup U1 data points: remove those with timestamp < cutoff
  // This means: if (now - p.timestamp > 5 minutes), remove p
  u1_data_points_.erase(
      std::remove_if(u1_data_points_.begin(), u1_data_points_.end(),
                     [cutoff](const DataPoint& p) { return p.timestamp < cutoff; }),
      u1_data_points_.end());
  
  // Cleanup U2 data points: remove those with timestamp < cutoff
  // This means: if (now - p.timestamp > 5 minutes), remove p
  u2_data_points_.erase(
      std::remove_if(u2_data_points_.begin(), u2_data_points_.end(),
                     [cutoff](const DataPoint& p) { return p.timestamp < cutoff; }),
      u2_data_points_.end());
  
  // Cleanup unconfirmed frames:
  // 1. Remove frames that timed out (> 5 seconds): record as stall before removing
  // 2. Remove frames older than 5 minutes (sliding window): just remove without recording
  auto time_it = unconfirmed_frames_by_time_.begin();
  while (time_it != unconfirmed_frames_by_time_.end()) {
    TimeDelta age = now - time_it->send_time;
    uint32_t frame_id = time_it->frame_id;
    
    if (age > TimeDelta::Millis(kTimeoutMs)) {
      // Timeout (> 5 seconds): record as stall before removing
      int64_t in_flight_ms = age.ms();
      int state_index = MapToState(in_flight_ms);
      DataPoint point(now, state_index, true, false);
      u2_data_points_.push_back(point);
      // Remove from both data structures
      unconfirmed_frames_by_id_.erase(frame_id);
      time_it = unconfirmed_frames_by_time_.erase(time_it);
    } else if (time_it->send_time < cutoff) {
      // Older than 5 minutes (sliding window): just remove without recording
      unconfirmed_frames_by_id_.erase(frame_id);
      time_it = unconfirmed_frames_by_time_.erase(time_it);
    } else {
      ++time_it;
    }
  }
}

void AugurLatencyStats::UpdateStatistics() {
  // This function is kept for backward compatibility but does nothing
  // Actual statistics are calculated in UpdateAndLogU1Statistics and UpdateAndLogU2Statistics
  // which are called from LogStatistics()
}

void AugurLatencyStats::LogStatistics() {
  RTC_LOG(LS_INFO) << "[Augur-LatencyStats] === Statistics (5min window) ===";
  RTC_LOG(LS_INFO) << "[Augur-LatencyStats] U1 data points: " << u1_data_points_.size()
                    << ", U2 data points: " << u2_data_points_.size()
                    << ", Unconfirmed frames: " << unconfirmed_frames_by_time_.size();
  
  // Calculate and log U1 statistics (frame retransmission state space)
  UpdateAndLogU1Statistics();
  
  // Calculate and log U2 statistics (main path switching state space)
  UpdateAndLogU2Statistics();
}

void AugurLatencyStats::UpdateAndLogU1Statistics() {
  // Calculate U1 statistics separately
  std::vector<StateStats> u1_stats(kNumStates);
  
  // Count U1 data points by state
  int64_t u1_total_count = 0;
  int64_t u1_total_stall_count = 0;
  
  for (const auto& point : u1_data_points_) {
    int idx = point.state_index;
    u1_stats[idx].total_count++;
    u1_total_count++;
    if (point.is_stall) {
      u1_stats[idx].stall_count++;
      u1_total_stall_count++;
      // Note: We can't distinguish initial vs updated here, but we can log the ratio
    }
  }
  
  // Debug: Log detailed statistics to diagnose why P(stall) is low
  static int detailed_stats_log_counter = 0;
  if (++detailed_stats_log_counter % 10 == 0 && u1_total_count > 0) {
    double stall_ratio = static_cast<double>(u1_total_stall_count) / static_cast<double>(u1_total_count);
    
    RTC_LOG(LS_INFO) << "[Augur-LatencyStats-Debug] U1 stall statistics:"
                     << " total_count=" << u1_total_count
                     << ", stall_count=" << u1_total_stall_count
                     << ", stall_ratio=" << stall_ratio
                     << ", u1_data_points_size=" << u1_data_points_.size()
                     << ", stall_updates_success=" << u1_stall_updates_success_
                     << ", stall_updates_failed=" << u1_stall_updates_failed_;
    
    // Calculate expected stall ratio based on D2D delay
    // If D2D delay > 1200ms, it should be a stall
    // This helps diagnose if the issue is with stall detection or association
    if (u1_stall_updates_failed_ > 0) {
      double failure_ratio = static_cast<double>(u1_stall_updates_failed_) / 
                              static_cast<double>(u1_stall_updates_success_ + u1_stall_updates_failed_);
      RTC_LOG(LS_WARNING) << "[Augur-LatencyStats-Debug] U1 stall update failure ratio: " << failure_ratio
                          << " (if high, many stall events are not being associated with U1 states)";
    }
    
    // Calculate update success ratio
    if (u1_stall_updates_success_ + u1_stall_updates_failed_ > 0) {
      double update_success_ratio = static_cast<double>(u1_stall_updates_success_) / 
                                     static_cast<double>(u1_stall_updates_success_ + u1_stall_updates_failed_);
      RTC_LOG(LS_INFO) << "[Augur-LatencyStats-Debug] U1 stall update success ratio: " << update_success_ratio
                       << " (success=" << u1_stall_updates_success_ 
                       << ", failed=" << u1_stall_updates_failed_ << ")";
    }
    
    // If stall ratio is very low but we expect higher, log a warning
    if (stall_ratio < 0.05 && u1_total_count > 100) {
      RTC_LOG(LS_WARNING) << "[Augur-LatencyStats-Debug] WARNING: Stall ratio is very low (" << stall_ratio
                          << "), but expected higher based on D2D delays. This may indicate:"
                          << " 1. D2D delays are mostly < 1200ms (normal)"
                          << " 2. Update feedbacks are not being sent/processed correctly"
                          << " 3. UpdateFrameStallFlag is not finding matching U1 records";
    }
  }
  
  // Calculate probabilities for U1
  if (u1_total_count > 0) {
    // P(stall) overall for U1
    double u1_prob_stall_overall = static_cast<double>(u1_total_stall_count) / 
                                    static_cast<double>(u1_total_count);
    
    for (int i = 0; i < kNumStates; ++i) {
      StateStats& stats = u1_stats[i];
      
      // P(Si) = count(Si) / total_count
      stats.prob_state = static_cast<double>(stats.total_count) / 
                         static_cast<double>(u1_total_count);
      
      // P(stall|Si) = stall_count(Si) / count(Si)
      if (stats.total_count > 0) {
        stats.prob_stall_given_state =
            static_cast<double>(stats.stall_count) / 
            static_cast<double>(stats.total_count);
      }
      
      stats.prob_stall_overall = u1_prob_stall_overall;
    }
  }
  
  // Log U1 statistics
  RTC_LOG(LS_INFO) << "[Augur-LatencyStats] === U1 Statistics (Frame Retransmission State Space) ===";
  if (u1_total_count > 0) {
    std::ostringstream prob_stall_overall_str;
    prob_stall_overall_str.precision(4);
    prob_stall_overall_str << std::fixed << u1_stats[0].prob_stall_overall;
    RTC_LOG(LS_INFO) << "[Augur-LatencyStats] U1 P(stall) overall: " << prob_stall_overall_str.str()
                      << " (stalls=" << u1_total_stall_count << ", total=" << u1_total_count << ")";
    
    for (int state_idx = 0; state_idx < kNumStates; ++state_idx) {
      const StateStats& stats = u1_stats[state_idx];
      if (stats.total_count == 0) continue;  // Skip states with no data
      
      int64_t state_start_ms = state_idx * kStateBinSizeMs;
      int64_t state_end_ms = (state_idx + 1) * kStateBinSizeMs;
      if (state_idx == kNumStates - 1) {
        state_end_ms = kMaxInFlightMs;  // S40 includes >=1950ms
      }
      
      std::ostringstream prob_state_str, prob_stall_given_str;
      prob_state_str.precision(4);
      prob_state_str << std::fixed << stats.prob_state;
      prob_stall_given_str.precision(4);
      prob_stall_given_str << std::fixed << stats.prob_stall_given_state;
      
      RTC_LOG(LS_INFO) << "[Augur-LatencyStats]   U1-S" << (state_idx + 1) << " [" 
                        << state_start_ms << "-" << state_end_ms << "ms): "
                        << "P(S)=" << prob_state_str.str()
                        << ", P(stall|S)=" << prob_stall_given_str.str()
                        << " (count=" << stats.total_count 
                        << ", stalls=" << stats.stall_count << ")";
    }
  } else {
    RTC_LOG(LS_INFO) << "[Augur-LatencyStats] U1: No data available";
  }
}

void AugurLatencyStats::UpdateAndLogU2Statistics() {
  // Calculate U2 statistics separately
  std::vector<StateStats> u2_stats(kNumStates);
  
  // Count U2 data points by state
  int64_t u2_total_count = 0;
  int64_t u2_total_stall_count = 0;
  
  for (const auto& point : u2_data_points_) {
    int idx = point.state_index;
    u2_stats[idx].total_count++;
    u2_total_count++;
    if (point.is_stall) {
      u2_stats[idx].stall_count++;
      u2_total_stall_count++;
    }
  }
  
  // Calculate probabilities for U2
  if (u2_total_count > 0) {
    // P(stall) overall for U2
    double u2_prob_stall_overall = static_cast<double>(u2_total_stall_count) / 
                                    static_cast<double>(u2_total_count);
    
    for (int i = 0; i < kNumStates; ++i) {
      StateStats& stats = u2_stats[i];
      
      // P(Si) = count(Si) / total_count
      stats.prob_state = static_cast<double>(stats.total_count) / 
                         static_cast<double>(u2_total_count);
      
      // P(stall|Si) = stall_count(Si) / count(Si)
      if (stats.total_count > 0) {
        stats.prob_stall_given_state =
            static_cast<double>(stats.stall_count) / 
            static_cast<double>(stats.total_count);
      }
      
      stats.prob_stall_overall = u2_prob_stall_overall;
    }
  }
  
  // Log U2 statistics
  RTC_LOG(LS_INFO) << "[Augur-LatencyStats] === U2 Statistics (Main Path Switching State Space) ===";
  if (u2_total_count > 0) {
    std::ostringstream prob_stall_overall_str;
    prob_stall_overall_str.precision(4);
    prob_stall_overall_str << std::fixed << u2_stats[0].prob_stall_overall;
    RTC_LOG(LS_INFO) << "[Augur-LatencyStats] U2 P(stall) overall: " << prob_stall_overall_str.str()
                      << " (stalls=" << u2_total_stall_count << ", total=" << u2_total_count << ")";
    
    for (int state_idx = 0; state_idx < kNumStates; ++state_idx) {
      const StateStats& stats = u2_stats[state_idx];
      if (stats.total_count == 0) continue;  // Skip states with no data
      
      int64_t state_start_ms = state_idx * kStateBinSizeMs;
      int64_t state_end_ms = (state_idx + 1) * kStateBinSizeMs;
      if (state_idx == kNumStates - 1) {
        state_end_ms = kMaxInFlightMs;  // S40 includes >=1950ms
      }
      
      std::ostringstream prob_state_str, prob_stall_given_str;
      prob_state_str.precision(4);
      prob_state_str << std::fixed << stats.prob_state;
      prob_stall_given_str.precision(4);
      prob_stall_given_str << std::fixed << stats.prob_stall_given_state;
      
      RTC_LOG(LS_INFO) << "[Augur-LatencyStats]   U2-S" << (state_idx + 1) << " [" 
                        << state_start_ms << "-" << state_end_ms << "ms): "
                        << "P(S)=" << prob_state_str.str()
                        << ", P(stall|S)=" << prob_stall_given_str.str()
                        << " (count=" << stats.total_count 
                        << ", stalls=" << stats.stall_count << ")";
    }
  } else {
    RTC_LOG(LS_INFO) << "[Augur-LatencyStats] U2: No data available";
  }
}

std::vector<AugurLatencyStats::StateStats> AugurLatencyStats::GetCurrentStats() {
  MutexLock lock(&lock_);
  return state_stats_;
}

std::vector<AugurLatencyStats::StateStats> AugurLatencyStats::GetU1StateModel() {
  MutexLock lock(&lock_);
  std::vector<StateStats> u1_stats(kNumStates);

  int64_t total_count = 0;
  int64_t total_stall = 0;
  for (const auto& point : u1_data_points_) {
    int idx = point.state_index;
    if (idx < 0 || idx >= kNumStates) {
      continue;
    }
    u1_stats[idx].total_count++;
    total_count++;
    if (point.is_stall) {
      u1_stats[idx].stall_count++;
      total_stall++;
    }
  }

  if (total_count > 0) {
    double prob_stall_overall = static_cast<double>(total_stall) /
                                static_cast<double>(total_count);
    for (int i = 0; i < kNumStates; ++i) {
      StateStats& stats = u1_stats[i];
      if (stats.total_count > 0) {
        stats.prob_state = static_cast<double>(stats.total_count) /
                           static_cast<double>(total_count);
        stats.prob_stall_given_state =
            static_cast<double>(stats.stall_count) /
            static_cast<double>(stats.total_count);
      }
      stats.prob_stall_overall = prob_stall_overall;
    }
  }

  return u1_stats;
}

std::vector<AugurLatencyStats::StateStats> AugurLatencyStats::GetU2StateModel() {
  MutexLock lock(&lock_);
  std::vector<StateStats> u2_stats(kNumStates);

  int64_t total_count = 0;
  int64_t total_stall = 0;
  for (const auto& point : u2_data_points_) {
    int idx = point.state_index;
    if (idx < 0 || idx >= kNumStates) {
      continue;
    }
    u2_stats[idx].total_count++;
    total_count++;
    if (point.is_stall) {
      u2_stats[idx].stall_count++;
      total_stall++;
    }
  }

  if (total_count > 0) {
    double prob_stall_overall = static_cast<double>(total_stall) /
                                static_cast<double>(total_count);
    for (int i = 0; i < kNumStates; ++i) {
      StateStats& stats = u2_stats[i];
      if (stats.total_count > 0) {
        stats.prob_state = static_cast<double>(stats.total_count) /
                           static_cast<double>(total_count);
        stats.prob_stall_given_state =
            static_cast<double>(stats.stall_count) /
            static_cast<double>(stats.total_count);
      }
      stats.prob_stall_overall = prob_stall_overall;
    }
  }

  return u2_stats;
}

int AugurLatencyStats::ComputeU2BackupThreshold(const std::vector<double>& p_backup,
                                                double delta) {
  MutexLock lock(&lock_);

  if (p_backup.size() < static_cast<size_t>(kNumStates) || delta <= 0.0) {
    RTC_LOG(LS_INFO) << "[Augur-Policy-Debug] ComputeU2BackupThreshold: invalid input: "
                     << "p_backup_size=" << p_backup.size()
                     << ", delta=" << delta;
    return -1;
  }

  std::vector<StateStats> u2_stats(kNumStates);
  int64_t total_count = 0;
  int64_t total_stall = 0;
  for (const auto& point : u2_data_points_) {
    int idx = point.state_index;
    if (idx < 0 || idx >= kNumStates) {
      continue;
    }
    u2_stats[idx].total_count++;
    total_count++;
    if (point.is_stall) {
      u2_stats[idx].stall_count++;
      total_stall++;
    }
  }

  if (total_count == 0 || total_stall == 0) {
    RTC_LOG(LS_INFO) << "[Augur-Policy-Debug] ComputeU2BackupThreshold: insufficient data: "
                     << "total_count=" << total_count
                     << ", total_stall=" << total_stall;
    return -1;
  }

  double p_stall_total = 0.0;
  for (int i = 0; i < kNumStates; ++i) {
    StateStats& stats = u2_stats[i];
    if (stats.total_count > 0) {
      stats.prob_state = static_cast<double>(stats.total_count) /
                         static_cast<double>(total_count);
      stats.prob_stall_given_state =
          static_cast<double>(stats.stall_count) /
          static_cast<double>(stats.total_count);
    } else {
      stats.prob_state = 0.0;
      stats.prob_stall_given_state = 0.0;
    }
    p_stall_total += stats.prob_state * stats.prob_stall_given_state;
  }

  if (p_stall_total <= 0.0) {
    RTC_LOG(LS_INFO) << "[Augur-Policy-Debug] ComputeU2BackupThreshold: p_stall_total <= 0: "
                     << "p_stall_total=" << p_stall_total
                     << ", total_count=" << total_count
                     << ", total_stall=" << total_stall;
    return -1;
  }

  double usage_limit = delta * p_stall_total;

  double cum_usage = 0.0;
  double cum_gain = 0.0;
  int best_k = -1;
  double best_gain = -1.0;

  for (int i = kNumStates - 1; i >= 0; --i) {
    double a_i = u2_stats[i].prob_state;
    double b_i = u2_stats[i].prob_stall_given_state;
    double c_i = p_backup[i];

    cum_usage += a_i;
    cum_gain += a_i * b_i * c_i;

    if (cum_usage <= usage_limit && cum_gain > best_gain) {
      best_gain = cum_gain;
      best_k = i;
    }
  }

  if (best_k < 0) {
    RTC_LOG(LS_INFO) << "[Augur-Policy-Debug] ComputeU2BackupThreshold: no feasible threshold: "
                     << "usage_limit=" << usage_limit
                     << ", cum_usage_final=" << cum_usage
                     << ", p_stall_total=" << p_stall_total
                     << ", total_count=" << total_count
                     << ", total_stall=" << total_stall;
  } else {
    RTC_LOG(LS_INFO) << "[Augur-Policy-Debug] ComputeU2BackupThreshold: result: "
                     << "best_k=" << best_k
                     << " (S" << (best_k + 1) << ")"
                     << ", usage_limit=" << usage_limit
                     << ", p_stall_total=" << p_stall_total;
  }

  return best_k;
}

}  // namespace webrtc

