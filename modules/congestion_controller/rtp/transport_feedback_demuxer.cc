/*
 *  Copyright (c) 2019 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */
#include "modules/congestion_controller/rtp/transport_feedback_demuxer.h"

#include <set>

#include "absl/algorithm/container.h"
#include "modules/remote_bitrate_estimator/augur_latency_stats.h"
#include "modules/rtp_rtcp/source/rtcp_packet/transport_feedback.h"
#include "rtc_base/logging.h"
#include "system_wrappers/include/clock.h"

namespace webrtc {
namespace {
static const size_t kMaxPacketsInHistory = 5000;
}

TransportFeedbackDemuxer::TransportFeedbackDemuxer() {
  // In case the construction thread is different from where the registration
  // and callbacks occur, detach from the construction thread.
  observer_checker_.Detach();
}

void TransportFeedbackDemuxer::RegisterStreamFeedbackObserver(
    std::vector<uint32_t> ssrcs,
    StreamFeedbackObserver* observer) {
  RTC_DCHECK_RUN_ON(&observer_checker_);
  RTC_DCHECK(observer);
  RTC_DCHECK(absl::c_find_if(observers_, [=](const auto& pair) {
               return pair.second == observer;
             }) == observers_.end());
  observers_.push_back({ssrcs, observer});
}

void TransportFeedbackDemuxer::DeRegisterStreamFeedbackObserver(
    StreamFeedbackObserver* observer) {
  RTC_DCHECK_RUN_ON(&observer_checker_);
  RTC_DCHECK(observer);
  const auto it = absl::c_find_if(
      observers_, [=](const auto& pair) { return pair.second == observer; });
  RTC_DCHECK(it != observers_.end());
  observers_.erase(it);
}

void TransportFeedbackDemuxer::AddPacket(const RtpPacketSendInfo& packet_info) {
  RTC_DCHECK_RUN_ON(&observer_checker_);

  StreamFeedbackObserver::StreamPacketInfo info;
  info.ssrc = packet_info.media_ssrc;
  info.rtp_sequence_number = packet_info.rtp_sequence_number;
  info.received = false;
  info.is_retransmission =
      packet_info.packet_type == RtpPacketMediaType::kRetransmission;
  
  int64_t unwrapped_seq = seq_num_unwrapper_.Unwrap(packet_info.transport_sequence_number);
  history_.insert({unwrapped_seq, info});
  
  // Augur: Save rtp_timestamp (frame_id) for video packets
  // This allows us to extract frame_id from TCC packet feedback
  if (packet_info.packet_type == RtpPacketMediaType::kVideo ||
      packet_info.packet_type == RtpPacketMediaType::kRetransmission) {
    transport_seq_to_rtp_timestamp_[unwrapped_seq] = packet_info.rtp_timestamp;
  }

  while (history_.size() > kMaxPacketsInHistory) {
    history_.erase(history_.begin());
  }
  
  // Also cleanup transport_seq_to_rtp_timestamp_ map
  while (transport_seq_to_rtp_timestamp_.size() > kMaxPacketsInHistory) {
    transport_seq_to_rtp_timestamp_.erase(transport_seq_to_rtp_timestamp_.begin());
  }
}

void TransportFeedbackDemuxer::OnTransportFeedback(
    const rtcp::TransportFeedback& feedback) {
  RTC_DCHECK_RUN_ON(&observer_checker_);

  // Augur: Extract frame information from TCC packet feedback
  // Method 1: Use extension (if available) - backward compatibility
  // Method 2: Extract from TCC packet feedback by aggregating packets by rtp_timestamp
  static int feedback_counter = 0;
  feedback_counter++;
  bool use_extension = false;
  
  if (augur_latency_stats_ && feedback.HasFrameFeedbackExtension()) {
    // Method 1: Use extension
    // Note: TCC feedback is organized by Transport Sequence Number (TSN) range, not by frame.
    // The receiver aggregates packets by RTP timestamp (frame_id) and sets stall_flag for each frame.
    // Now TransportFeedback supports multiple frame feedbacks per TCC packet.
    // Week 3: Check if extension includes timestamps for state backtracking
    const auto& frame_feedbacks_with_timestamp = feedback.frame_feedbacks_with_timestamp();
    const auto& frame_feedbacks = feedback.frame_feedbacks();  // Backward compatibility
    
    bool has_timestamps = !frame_feedbacks_with_timestamp.empty();
    
    // Enhanced logging for update feedbacks
    static int total_feedbacks_received = 0;
    static int total_update_feedbacks_received = 0;
    int update_count_in_packet = 0;
    
    if (has_timestamps) {
      // Count update feedbacks (frames that are already acked)
      for (const auto& frame_feedback : frame_feedbacks_with_timestamp) {
        auto it = pending_frame_feedbacks_.find(frame_feedback.frame_id);
        if (it != pending_frame_feedbacks_.end() && it->second.has_been_acked) {
          update_count_in_packet++;
        }
      }
      total_feedbacks_received += frame_feedbacks_with_timestamp.size();
      total_update_feedbacks_received += update_count_in_packet;
    }
    
    // Always log when we receive update feedbacks (important for debugging)
    if (update_count_in_packet > 0 || feedback_counter % 50 == 0) {
      RTC_LOG(LS_INFO) << "[Augur-LatencyStats-Debug] Using extension: frame_count=" 
                       << (has_timestamps ? frame_feedbacks_with_timestamp.size() : frame_feedbacks.size())
                       << ", has_timestamps=" << (has_timestamps ? "yes" : "no")
                       << ", update_count_in_packet=" << update_count_in_packet
                       << ", total_feedbacks_received=" << total_feedbacks_received
                       << ", total_update_feedbacks_received=" << total_update_feedbacks_received
                       << ", pending_size=" << pending_frame_feedbacks_.size();
    }
    
    // Augur: Process frame feedbacks from receiver
    // Receiver sends feedback in two stages:
    // 1. First feedback: When marker bit arrives, immediately feedback (for U1 in-flight delay)
    //    - This ensures U1 statistics reflect true network in-flight delay
    //    - stall_flag is based on current d2d_delay_ms (if available) or false
    // 2. Second feedback: When d2d_delay_ms is calculated, update stall_flag if changed
    //    - This allows accurate stall_flag without affecting U1's in-flight delay measurement
    // Process all frame feedbacks in this TCC packet
    // Note: If immediate and update feedbacks are in the same TCC packet, they will be processed
    // in order: first the immediate feedback (OnFrameAcked), then the update (UpdateFrameStallFlag)
    // Week 3: If timestamps are available, also perform state backtracking for stall events
    
    if (has_timestamps) {
      // Process with timestamps (Week 3)
      for (const auto& frame_feedback : frame_feedbacks_with_timestamp) {
        uint32_t frame_id = frame_feedback.frame_id;
        bool stall_flag = frame_feedback.stall_flag;
        int64_t stall_timestamp_ms = frame_feedback.stall_timestamp_ms;
        
        // Debug: Log when we receive a feedback with stall_flag (to verify it's correctly transmitted)
        static int received_stall_log_counter = 0;
        if (++received_stall_log_counter % 50 == 0 || stall_flag) {
          RTC_LOG(LS_INFO) << "[Augur-LatencyStats-Debug] Received feedback: frame_id=" << frame_id
                          << ", stall_flag=" << (stall_flag ? "true" : "false")
                          << ", stall_timestamp_ms=" << stall_timestamp_ms;
        }
      
        // Check if this frame has been seen before (in this TCC packet or previous ones)
        auto it = pending_frame_feedbacks_.find(frame_id);
        
        // Debug: Log when we receive a feedback for a frame that's not in pending
        // This helps identify if first ACK failed or entry was cleaned up
        if (it == pending_frame_feedbacks_.end() && stall_flag) {
          static int not_in_pending_stall_counter = 0;
          if (++not_in_pending_stall_counter % 10 == 0) {
            RTC_LOG(LS_WARNING) << "[Augur-LatencyStats-Debug] Stall feedback but frame not in pending: "
                            << "frame_id=" << frame_id
                            << ", stall_flag=" << stall_flag
                            << ", stall_timestamp_ms=" << stall_timestamp_ms
                            << ", pending_size=" << pending_frame_feedbacks_.size()
                            << " (first ACK may have failed or entry was cleaned up)";
          }
        }
        
        if (it != pending_frame_feedbacks_.end()) {
          // Frame already seen (this is the update feedback, or duplicate in same packet)
          if (!it->second.has_been_acked) {
            // Not yet acked, try to ACK now with latest stall_flag
            static int ack_retry_counter = 0;
            if (++ack_retry_counter % 50 == 0 || stall_flag) {
              RTC_LOG(LS_INFO) << "[Augur-LatencyStats-Debug] Retry ACK with update: "
                              << "frame_id=" << frame_id << ", stall_flag=" << stall_flag;
            }
            bool acked = augur_latency_stats_->OnFrameAcked(frame_id, stall_flag);
            it->second.has_been_acked = acked;
            it->second.stall_flag = stall_flag;
            
            // Week 3: State backtracking for U1 (if stall occurred)
            if (stall_flag && stall_timestamp_ms > 0) {
              augur_latency_stats_->AssociateStallWithState(frame_id, stall_timestamp_ms, true);
            }
          } else {
            // Already acked (first feedback), update the stall_flag in recorded data
            // This is the update feedback path
            static int update_call_counter = 0;
            bool old_stall = it->second.stall_flag;
            
            // Debug: Log when update feedback arrives but frame is not found in pending
            Timestamp now = Clock::GetRealTimeClock()->CurrentTime();
            int64_t age_ms = (now - it->second.last_update_time).ms();
            
            // Always log when stall_flag changes from false to true (important for debugging)
            if (stall_flag && !old_stall) {
              RTC_LOG(LS_INFO) << "[Augur-LatencyStats-Debug] Calling UpdateFrameStallFlag: "
                              << "frame_id=" << frame_id 
                              << ", old_stall=" << old_stall
                              << " -> new_stall=" << stall_flag
                              << ", stall_timestamp_ms=" << stall_timestamp_ms
                              << ", age_ms=" << age_ms
                              << ", pending_size=" << pending_frame_feedbacks_.size();
            } else if (++update_call_counter % 50 == 0) {
              RTC_LOG(LS_INFO) << "[Augur-LatencyStats-Debug] Calling UpdateFrameStallFlag: "
                              << "frame_id=" << frame_id 
                              << ", old_stall=" << old_stall
                              << " -> new_stall=" << stall_flag
                              << ", age_ms=" << age_ms;
            }
            augur_latency_stats_->UpdateFrameStallFlag(frame_id, stall_flag);
            it->second.stall_flag = stall_flag;
            
            // Week 3: State backtracking for U1 (if stall occurred and timestamp available)
            if (stall_flag && stall_timestamp_ms > 0) {
              augur_latency_stats_->AssociateStallWithState(frame_id, stall_timestamp_ms, true);
            }
          }
        } else {
          // First time seeing this frame (first feedback when marker bit arrives)
          // This should be the immediate feedback, not the update feedback
          // BUT: If this is an update feedback (stall_flag changed), the frame should already be in pending
          // This might indicate that the pending entry was cleaned up or the first ACK failed
          Timestamp now = Clock::GetRealTimeClock()->CurrentTime();
          
          // Debug: Log when update feedback arrives but frame is not in pending (this is a problem!)
          if (stall_flag) {
            static int update_not_in_pending_counter = 0;
            if (++update_not_in_pending_counter % 10 == 0) {  // Log more frequently for stall frames
              RTC_LOG(LS_WARNING) << "[Augur-LatencyStats-Debug] Update feedback but frame not in pending: "
                              << "frame_id=" << frame_id
                              << ", stall_flag=" << stall_flag
                              << ", stall_timestamp_ms=" << stall_timestamp_ms
                              << ", pending_size=" << pending_frame_feedbacks_.size()
                              << " (this means first ACK may have failed or entry was cleaned up)";
            }
          }
          
          pending_frame_feedbacks_[frame_id] = PendingFrameFeedback(stall_flag, false, now);
          
          // Debug: Log when we receive a frame feedback but it's not in pending (should be immediate feedback)
          static int first_time_counter = 0;
          if (++first_time_counter % 100 == 0 || stall_flag) {
            RTC_LOG(LS_INFO) << "[Augur-LatencyStats-Debug] First time seeing frame (immediate feedback): "
                            << "frame_id=" << frame_id
                            << ", stall_flag=" << stall_flag
                            << ", pending_size=" << pending_frame_feedbacks_.size();
          }
          // Try to ACK immediately with current stall_flag
          static int first_ack_counter = 0;
          if (++first_ack_counter % 100 == 0 || stall_flag) {
            RTC_LOG(LS_INFO) << "[Augur-LatencyStats-Debug] First ACK: "
                            << "frame_id=" << frame_id << ", stall_flag=" << stall_flag;
          }
          bool acked = augur_latency_stats_->OnFrameAcked(frame_id, stall_flag);
          pending_frame_feedbacks_[frame_id].has_been_acked = acked;  // Mark as acked only if succeeded
          
          // Critical: If first ACK fails, update feedbacks won't be processed correctly
          // Log this more prominently and track statistics
          static int first_ack_failed_count = 0;
          static int first_ack_success_count = 0;
          if (!acked) {
            first_ack_failed_count++;
            RTC_LOG(LS_WARNING) << "[Augur-LatencyStats-Debug] First ACK failed: "
                               << "frame_id=" << frame_id << ", stall_flag=" << stall_flag
                               << ", failed_count=" << first_ack_failed_count
                               << ", success_count=" << first_ack_success_count
                               << " (this will prevent update feedbacks from being processed)";
          } else {
            first_ack_success_count++;
            // Log occasionally to confirm ACK is working
            if (first_ack_success_count % 100 == 0) {
              RTC_LOG(LS_INFO) << "[Augur-LatencyStats-Debug] First ACK success: "
                              << "frame_id=" << frame_id
                              << ", success_count=" << first_ack_success_count
                              << ", failed_count=" << first_ack_failed_count;
            }
          }
          
          // Week 3: State backtracking for U1 (if stall occurred and timestamp available)
          if (stall_flag && stall_timestamp_ms > 0) {
            static int u1_backtrack_log_counter = 0;
            if (++u1_backtrack_log_counter % 50 == 0) {
              RTC_LOG(LS_INFO) << "[Augur-Week3] Calling AssociateStallWithState for U1: frame_id=" << frame_id
                              << ", stall_timestamp_ms=" << stall_timestamp_ms;
            }
            augur_latency_stats_->AssociateStallWithState(frame_id, stall_timestamp_ms, true);
          } else if (stall_flag) {
            // Stall occurred but no timestamp - log for debugging
            static int u1_stall_no_timestamp_counter = 0;
            if (++u1_stall_no_timestamp_counter % 10 == 0) {  // Log more frequently
              RTC_LOG(LS_WARNING) << "[Augur-Week3] U1 stall detected but no timestamp: frame_id=" << frame_id
                              << ", stall_timestamp_ms=" << stall_timestamp_ms
                              << " (render_time not available - this prevents state backtracking)";
            }
          }
        }
        
        // Week 3: State backtracking for U2 (if stall occurred and timestamp available)
        // U2 is associated with the oldest unconfirmed frame, so we use the stall timestamp
        // to find the closest U2 state record
        if (stall_flag) {
          static int u2_backtrack_log_counter = 0;
          if (++u2_backtrack_log_counter % 50 == 0) {
            RTC_LOG(LS_INFO) << "[Augur-Week3] Calling AssociateStallWithState for U2: frame_id=" << frame_id
                            << ", stall_timestamp_ms=" << stall_timestamp_ms;
          }
          augur_latency_stats_->AssociateStallWithState(frame_id, stall_timestamp_ms, false);
        } else if (stall_timestamp_ms > 0) {
          // Timestamp available but no stall - log occasionally for debugging
          static int no_stall_with_timestamp_counter = 0;
          if (++no_stall_with_timestamp_counter % 200 == 0) {
            RTC_LOG(LS_INFO) << "[Augur-Week3] No stall but timestamp available: frame_id=" << frame_id
                            << ", stall_flag=" << stall_flag
                            << ", stall_timestamp_ms=" << stall_timestamp_ms;
          }
        }
      }
    } else {
      // Backward compatibility: process without timestamps
      for (const auto& frame_feedback : frame_feedbacks) {
        uint32_t frame_id = frame_feedback.first;
        bool stall_flag = frame_feedback.second;
      
        // Check if this frame has been seen before (in this TCC packet or previous ones)
        auto it = pending_frame_feedbacks_.find(frame_id);
        if (it != pending_frame_feedbacks_.end()) {
          // Frame already seen (this is the update feedback, or duplicate in same packet)
          if (!it->second.has_been_acked) {
            // Not yet acked, try to ACK now with latest stall_flag
            static int ack_retry_counter = 0;
            if (++ack_retry_counter % 50 == 0 || stall_flag) {
              RTC_LOG(LS_INFO) << "[Augur-LatencyStats-Debug] Retry ACK with update: "
                              << "frame_id=" << frame_id << ", stall_flag=" << stall_flag;
            }
            bool acked = augur_latency_stats_->OnFrameAcked(frame_id, stall_flag);
            it->second.has_been_acked = acked;
            it->second.stall_flag = stall_flag;
          } else {
            // Already acked (first feedback), update the stall_flag in recorded data
            static int update_call_counter = 0;
            bool old_stall = it->second.stall_flag;
            if (++update_call_counter % 50 == 0 || (stall_flag && !old_stall)) {
              RTC_LOG(LS_INFO) << "[Augur-LatencyStats-Debug] Calling UpdateFrameStallFlag: "
                              << "frame_id=" << frame_id 
                              << ", old_stall=" << old_stall
                              << " -> new_stall=" << stall_flag;
            }
            augur_latency_stats_->UpdateFrameStallFlag(frame_id, stall_flag);
            it->second.stall_flag = stall_flag;
          }
        } else {
          // First time seeing this frame (first feedback when marker bit arrives)
          Timestamp now = Clock::GetRealTimeClock()->CurrentTime();
          pending_frame_feedbacks_[frame_id] = PendingFrameFeedback(stall_flag, false, now);
          // Try to ACK immediately with current stall_flag
          static int first_ack_counter = 0;
          if (++first_ack_counter % 100 == 0 || stall_flag) {
            RTC_LOG(LS_INFO) << "[Augur-LatencyStats-Debug] First ACK: "
                            << "frame_id=" << frame_id << ", stall_flag=" << stall_flag;
          }
          bool acked = augur_latency_stats_->OnFrameAcked(frame_id, stall_flag);
          pending_frame_feedbacks_[frame_id].has_been_acked = acked;  // Mark as acked only if succeeded
          if (!acked) {
            RTC_LOG(LS_WARNING) << "[Augur-LatencyStats-Debug] First ACK failed: "
                               << "frame_id=" << frame_id << ", stall_flag=" << stall_flag;
          }
        }
      }
    }
    
    // Clean up old entries from pending_frame_feedbacks_ (only acked entries)
    // Since we no longer use update window, just remove acked entries after a delay
    // NOTE: In multi-path scenarios (Wi-Fi + Cellular), update feedbacks may arrive with significant delay
    // We should keep acked entries longer to accommodate delayed update feedbacks
    Timestamp now = Clock::GetRealTimeClock()->CurrentTime();
    Timestamp cutoff = now - TimeDelta::Seconds(60);  // Increased from 10 to 60 seconds for multi-path scenarios
    
    static int cleanup_counter = 0;
    size_t cleaned_count = 0;
    auto cleanup_it = pending_frame_feedbacks_.begin();
    while (cleanup_it != pending_frame_feedbacks_.end()) {
      if (cleanup_it->second.has_been_acked && 
          cleanup_it->second.last_update_time < cutoff) {
        // Old acked entry, remove it
        cleaned_count++;
        cleanup_it = pending_frame_feedbacks_.erase(cleanup_it);
      } else {
        ++cleanup_it;
      }
    }
    
    if (cleaned_count > 0 && ++cleanup_counter % 50 == 0) {
      RTC_LOG(LS_INFO) << "[Augur-LatencyStats-Debug] Cleaned up old pending entries: "
                      << "cleaned=" << cleaned_count
                      << ", remaining=" << pending_frame_feedbacks_.size();
    }
    
    // Also limit the size to prevent unbounded growth
    if (pending_frame_feedbacks_.size() > 1000) {
      // Remove oldest acked entries
      auto size_cleanup_it = pending_frame_feedbacks_.begin();
      for (size_t i = 0; i < 500 && size_cleanup_it != pending_frame_feedbacks_.end(); ++i) {
        if (size_cleanup_it->second.has_been_acked) {
          size_cleanup_it = pending_frame_feedbacks_.erase(size_cleanup_it);
        } else {
          ++size_cleanup_it;
        }
      }
    }
    
    use_extension = true;
  }

  // Process TCC packet feedback
  std::vector<StreamFeedbackObserver::StreamPacketInfo> stream_feedbacks;
  // Augur: Collect frame ACKs from TCC packet feedback (Method 2)
  // Note: TCC feedback is organized by Transport Sequence Number (TSN) range, not by frame.
  // We need to aggregate packets by RTP timestamp (frame_id) to get frame-level ACKs.
  // Map: frame_id (rtp_timestamp) -> set of received packet sequence numbers
  std::map<uint32_t, std::set<int64_t>> frame_acks;
  
  feedback.ForAllPackets(
      [&](uint16_t sequence_number, TimeDelta delta_since_base) {
        RTC_DCHECK_RUN_ON(&observer_checker_);
        int64_t unwrapped_seq = seq_num_unwrapper_.PeekUnwrap(sequence_number);
        auto it = history_.find(unwrapped_seq);
        if (it != history_.end()) {
          auto packet_info = it->second;
          packet_info.received = delta_since_base.IsFinite();
          stream_feedbacks.push_back(std::move(packet_info));
          
          // Augur: Extract frame_id from TCC packet feedback
          // If packet was received (ACKed), record it for frame-level ACK
          if (delta_since_base.IsFinite() && !use_extension && augur_latency_stats_) {
            auto rtp_it = transport_seq_to_rtp_timestamp_.find(unwrapped_seq);
            if (rtp_it != transport_seq_to_rtp_timestamp_.end()) {
              uint32_t frame_id = rtp_it->second;
              frame_acks[frame_id].insert(unwrapped_seq);
            }
          }
          
          if (delta_since_base.IsFinite()) {
            history_.erase(it);
            // Also remove from transport_seq_to_rtp_timestamp_ map
            transport_seq_to_rtp_timestamp_.erase(unwrapped_seq);
          }
        }
      });
  
  // Augur: Call OnFrameAcked for each frame that has at least one packet ACKed
  // Note: frame_acks is already aggregated by frame_id (map key), so each frame_id appears only once
  // Note: We don't have stall_flag from TCC packet feedback, so we set it to false
  // The stall_flag should be determined by the receiver based on D2D delay
  // Note: OnFrameAcked handles deduplication internally - if same frame_id appears in multiple
  // TCC feedbacks, only the first call succeeds (frame_id is removed from unconfirmed_frames_)
  // IMPORTANT: If extension is available, we should NOT use TCC packet feedback to avoid duplicate processing
  // The extension provides more accurate stall_flag information from the receiver
  if (!use_extension && augur_latency_stats_ && !frame_acks.empty()) {
    if (feedback_counter % 50 == 0) {
      RTC_LOG(LS_INFO) << "[Augur-LatencyStats-Debug] Using TCC packet feedback: "
                       << "frame_count=" << frame_acks.size();
    }
    for (const auto& frame_ack : frame_acks) {
      uint32_t frame_id = frame_ack.first;
      // Note: stall_flag is not available from TCC packet feedback
      // We set it to false, and rely on receiver-side D2D delay calculation
      // If extension is available in a later TCC packet, UpdateFrameStallFlag will be called
      bool stall_flag = false;
      bool acked = augur_latency_stats_->OnFrameAcked(frame_id, stall_flag);
      
      // If ACK succeeded, record in pending_frame_feedbacks_ so that future extension updates can find it
      if (acked) {
        Timestamp now = Clock::GetRealTimeClock()->CurrentTime();
        // Check if already in pending_frame_feedbacks_ (shouldn't be, but check anyway)
        auto it = pending_frame_feedbacks_.find(frame_id);
        if (it == pending_frame_feedbacks_.end()) {
          pending_frame_feedbacks_[frame_id] = PendingFrameFeedback(stall_flag, true, now);
        } else {
          // Already exists, update it
          it->second.has_been_acked = true;
          it->second.stall_flag = stall_flag;
          it->second.last_update_time = now;
        }
      }
    }
  }

  for (auto& observer : observers_) {
    std::vector<StreamFeedbackObserver::StreamPacketInfo> selected_feedback;
    for (const auto& packet_info : stream_feedbacks) {
      if (absl::c_count(observer.first, packet_info.ssrc) > 0) {
        selected_feedback.push_back(packet_info);
      }
    }
    if (!selected_feedback.empty()) {
      observer.second->OnPacketFeedbackVector(std::move(selected_feedback));
    }
  }
}

void TransportFeedbackDemuxer::SetAugurLatencyStats(AugurLatencyStats* latency_stats) {
  // Note: This may be called from constructor, so we don't enforce thread check
  // The observer_checker_ is detached in constructor anyway
  augur_latency_stats_ = latency_stats;
  RTC_LOG(LS_INFO) << "[Augur-LatencyStats-Debug] SetAugurLatencyStats called: "
                   << "latency_stats=" << (latency_stats != nullptr ? "non-null" : "null");
}

}  // namespace webrtc
