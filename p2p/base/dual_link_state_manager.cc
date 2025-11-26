/*
 *  Copyright 2024 The WebRTC Project Authors. All rights reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include "p2p/base/dual_link_state_manager.h"

#include <algorithm>

#include "api/task_queue/pending_task_safety_flag.h"
#include "modules/remote_bitrate_estimator/augur_latency_stats.h"
#include "p2p/base/connection.h"
#include "p2p/base/p2p_transport_channel.h"
#include "rtc_base/byte_buffer.h"
#include "rtc_base/checks.h"
#include "rtc_base/logging.h"
#include "rtc_base/thread.h"
#include "rtc_base/time_utils.h"

using ::webrtc::SafeTask;

namespace cricket {

DualLinkStateManager::DualLinkStateManager(P2PTransportChannel* transport_channel)
    : transport_channel_(transport_channel),
      primary_link_(LinkType::kWiFi) {
  RTC_DCHECK(transport_channel_);
  // SequenceChecker will be attached when methods are called on network thread
  // task_safety_ is automatically initialized

  webrtc::SetGlobalAugurPrimaryLink(webrtc::AugurPrimaryLinkType::kWiFi);
}

DualLinkStateManager::~DualLinkStateManager() {
  // Invalidate task safety flag to cancel any pending PostDelayedTask callbacks
  // This prevents use-after-free if tasks are pending when object is destroyed
  // Note: We don't call StopPeriodicPing() here because it requires network thread,
  // but the flag invalidation is sufficient to prevent crashes
  task_safety_.flag()->SetNotAlive();
  
  // Clear pending pings (safe to do without thread check in destructor)
  pending_pings_.clear();
}

void DualLinkStateManager::SetWiFiConnection(Connection* connection) {
  RTC_DCHECK_RUN_ON(&network_thread_checker_);
  if (connection) {
    RTC_LOG(LS_INFO) << "[DualLink] Setting WiFi connection: valid (ID: " 
                     << connection->id() << ")";
  } else {
    RTC_LOG(LS_INFO) << "[DualLink] Setting WiFi connection: null";
  }
  
  UpdateLinkState(LinkType::kWiFi, connection);
  wifi_state_.type = LinkType::kWiFi;
  wifi_state_.connection = connection;
  wifi_state_.is_active = (connection != nullptr);
  
  if (connection) {
    connection->SetLinkType(LinkType::kWiFi);
    RTC_LOG(LS_INFO) << "[DualLink] WiFi connection set successfully, ID: " 
                     << connection->id();
  }
}

void DualLinkStateManager::SetCellularConnection(Connection* connection) {
  RTC_DCHECK_RUN_ON(&network_thread_checker_);
  if (connection) {
    RTC_LOG(LS_INFO) << "[DualLink] Setting Cellular connection: valid (ID: " 
                     << connection->id() << ")";
  } else {
    RTC_LOG(LS_INFO) << "[DualLink] Setting Cellular connection: null";
  }
  
  UpdateLinkState(LinkType::kCellular, connection);
  cellular_state_.type = LinkType::kCellular;
  cellular_state_.connection = connection;
  cellular_state_.is_active = (connection != nullptr);
  
  if (connection) {
    connection->SetLinkType(LinkType::kCellular);
    RTC_LOG(LS_INFO) << "[DualLink] Cellular connection set successfully, ID: " 
                     << connection->id();
  }
}

void DualLinkStateManager::ClearConnection(Connection* connection) {
  RTC_DCHECK_RUN_ON(&network_thread_checker_);
  if (!connection) {
    return;
  }
  
  // Check if this is the WiFi connection
  if (wifi_state_.connection == connection) {
    RTC_LOG(LS_INFO) << "[DualLink] Clearing WiFi connection: ID=" << connection->id();
    wifi_state_.connection = nullptr;
    wifi_state_.is_active = false;
  }
  
  // Check if this is the Cellular connection
  if (cellular_state_.connection == connection) {
    RTC_LOG(LS_INFO) << "[DualLink] Clearing Cellular connection: ID=" << connection->id();
    cellular_state_.connection = nullptr;
    cellular_state_.is_active = false;
    
    // Stop periodic PING if cellular connection is lost
    if (periodic_ping_enabled_) {
      RTC_LOG(LS_VERBOSE) << "[DualLink-PING] Cellular connection destroyed, stopping periodic PING";
      StopPeriodicPing();
    }
  }
}

const DualLinkStateManager::LinkState& DualLinkStateManager::GetWiFiState() const {
  RTC_DCHECK_RUN_ON(&network_thread_checker_);
  return wifi_state_;
}

const DualLinkStateManager::LinkState& DualLinkStateManager::GetCellularState() const {
  RTC_DCHECK_RUN_ON(&network_thread_checker_);
  return cellular_state_;
}

bool DualLinkStateManager::IsEnabled() const {
  RTC_DCHECK_RUN_ON(&network_thread_checker_);
  return wifi_state_.is_active || cellular_state_.is_active;
}

void DualLinkStateManager::UpdateLinkState(LinkType type, Connection* connection) {
  RTC_DCHECK_RUN_ON(&network_thread_checker_);
  // Clear previous connection if it exists and is different
  if (type == LinkType::kWiFi && wifi_state_.connection && 
      wifi_state_.connection != connection) {
    // Previous WiFi connection is being replaced
    RTC_LOG(LS_INFO) << "[DualLink] Replacing WiFi connection: " 
                     << wifi_state_.connection->id() 
                     << " -> " << (connection ? connection->id() : 0);
  }
  if (type == LinkType::kCellular && cellular_state_.connection && 
      cellular_state_.connection != connection) {
    // Previous Cellular connection is being replaced
    RTC_LOG(LS_INFO) << "[DualLink] Replacing Cellular connection: " 
                     << cellular_state_.connection->id() 
                     << " -> " << (connection ? connection->id() : 0);
  }
}

bool DualLinkStateManager::HasWiFiConnection() const {
  RTC_DCHECK_RUN_ON(&network_thread_checker_);
  return wifi_state_.is_active && wifi_state_.connection != nullptr;
}

bool DualLinkStateManager::HasCellularConnection() const {
  RTC_DCHECK_RUN_ON(&network_thread_checker_);
  if (!cellular_state_.connection || !cellular_state_.is_active) {
    return false;
  }
  // Check if connection is pruned (pruned connections are not usable for PING)
  if (cellular_state_.connection->pruned()) {
    return false;
  }
  // Must be writable to be considered usable for PING
  if (!cellular_state_.connection->writable()) {
    return false;
  }
  return true;
}

uint32_t DualLinkStateManager::GetWiFiConnectionId() const {
  RTC_DCHECK_RUN_ON(&network_thread_checker_);
  return wifi_state_.connection ? wifi_state_.connection->id() : 0;
}

uint32_t DualLinkStateManager::GetCellularConnectionId() const {
  RTC_DCHECK_RUN_ON(&network_thread_checker_);
  return cellular_state_.connection ? cellular_state_.connection->id() : 0;
}

Connection* DualLinkStateManager::GetPrimaryConnection() const {
  RTC_DCHECK_RUN_ON(&network_thread_checker_);

  // Prefer the configured primary link if available.
  if (primary_link_ == LinkType::kCellular) {
    if (HasCellularConnection()) {
      return cellular_state_.connection;
    }
    if (HasWiFiConnection()) {
      return wifi_state_.connection;
    }
  } else {
    if (HasWiFiConnection()) {
      return wifi_state_.connection;
    }
    if (HasCellularConnection()) {
      return cellular_state_.connection;
    }
  }

  return nullptr;
}

Connection* DualLinkStateManager::GetCellularConnection() const {
  RTC_DCHECK_RUN_ON(&network_thread_checker_);
  if (cellular_state_.is_active && cellular_state_.connection) {
    return cellular_state_.connection;
  }
  return nullptr;
}

// PING message format implementation
std::vector<uint8_t> DualLinkStateManager::CreatePingMessage(
    LinkType link_type,
    uint32_t sequence,
    int64_t timestamp_us) {
  RTC_DCHECK_RUN_ON(&network_thread_checker_);
  rtc::ByteBufferWriter writer;
  
  // Magic (1 byte): 0x01 for identification
  writer.WriteUInt8(kPingMessageMagic);
  
  // LinkType (1 byte): 0x01=WiFi, 0x02=Cellular
  uint8_t link_type_byte = (link_type == LinkType::kWiFi) 
                           ? kPingLinkTypeWiFi 
                           : kPingLinkTypeCellular;
  writer.WriteUInt8(link_type_byte);
  
  // Sequence (2 bytes): 16-bit sequence number
  // Only use lower 16 bits (0-65535)
  uint16_t seq_16bit = static_cast<uint16_t>(sequence & 0xFFFF);
  writer.WriteUInt16(seq_16bit);
  
  // Timestamp (4 bytes): 32-bit relative timestamp in milliseconds
  // Convert from microseconds to milliseconds, then to relative time
  int64_t timestamp_ms = timestamp_us / 1000;
  
  // Get current session start time (use current time if not initialized)
  int64_t base_time_ms = session_start_time_ms_;
  if (base_time_ms == 0) {
    // Fallback: use current time as base if not initialized
    // This happens on receiving side that doesn't have session start time
    // For receiving side creating response, we should preserve the relative timestamp
    // from the request. But since we don't have that info here, we'll use a workaround:
    // If timestamp_us is very small (< 1 hour in ms), it might be a relative timestamp
    // already. Otherwise, treat it as absolute timestamp.
    base_time_ms = rtc::TimeMillis();
    if (timestamp_ms < 3600000) {  // Less than 1 hour
      // Likely already a relative timestamp (from request), use it directly
      uint32_t relative_timestamp_u32 = static_cast<uint32_t>(timestamp_ms);
      writer.WriteUInt32(relative_timestamp_u32);
      std::vector<uint8_t> result(writer.Data(), writer.Data() + writer.Length());
      RTC_DCHECK(result.size() == kPingMessageSize) 
          << "PING message size mismatch: " << result.size() << " != " << kPingMessageSize;
      return result;
    }
    session_start_time_ms_ = base_time_ms;
    RTC_LOG(LS_VERBOSE) << "[DualLink-PING] Session start time not initialized, using current time";
  }
  
  // Calculate relative timestamp (milliseconds since session start)
  int64_t relative_timestamp_ms = timestamp_ms - base_time_ms;
  
  // Ensure non-negative and within 32-bit range
  // Handle wrap-around: if negative, it means timestamp is before base (shouldn't happen)
  if (relative_timestamp_ms < 0) {
    RTC_LOG(LS_VERBOSE) << "[DualLink-PING] Negative relative timestamp, using 0";
    relative_timestamp_ms = 0;
  }
  
  // Write as 32-bit unsigned integer (big endian)
  uint32_t relative_timestamp_u32 = static_cast<uint32_t>(relative_timestamp_ms);
  writer.WriteUInt32(relative_timestamp_u32);
  
  std::vector<uint8_t> result(writer.Data(), writer.Data() + writer.Length());
  RTC_DCHECK(result.size() == kPingMessageSize) 
      << "PING message size mismatch: " << result.size() << " != " << kPingMessageSize;
  return result;
}

std::vector<uint8_t> DualLinkStateManager::CreatePingResponse(
    LinkType link_type,
    uint32_t sequence,
    int64_t timestamp_us) {
  RTC_DCHECK_RUN_ON(&network_thread_checker_);
  // PING response has the same format as request
  // Keep the original LinkType to solve asymmetric path problem
  return CreatePingMessage(link_type, sequence, timestamp_us);
}

bool DualLinkStateManager::ParsePingMessage(const uint8_t* data,
                                             size_t length,
                                             LinkType* link_type,
                                             uint32_t* sequence,
                                             int64_t* timestamp_us) {
  if (!data || !link_type || !sequence || !timestamp_us) {
    return false;
  }
  
  if (length < kPingMessageSize) {
    return false;
  }
  
  rtc::ByteBufferReader reader(rtc::MakeArrayView(data, length));
  
  // Read Magic (1 byte)
  uint8_t magic;
  if (!reader.ReadUInt8(&magic) || magic != kPingMessageMagic) {
    return false;
  }
  
  // Read LinkType (1 byte)
  uint8_t link_type_byte;
  if (!reader.ReadUInt8(&link_type_byte)) {
    return false;
  }
  if (link_type_byte == kPingLinkTypeWiFi) {
    *link_type = LinkType::kWiFi;
  } else if (link_type_byte == kPingLinkTypeCellular) {
    *link_type = LinkType::kCellular;
  } else {
    return false;  // Invalid link type
  }
  
  // Read Sequence (2 bytes)
  uint16_t seq_16bit;
  if (!reader.ReadUInt16(&seq_16bit)) {
    return false;
  }
  *sequence = static_cast<uint32_t>(seq_16bit);
  
  // Read Timestamp (4 bytes): relative timestamp in milliseconds
  uint32_t relative_timestamp_ms_u32;
  if (!reader.ReadUInt32(&relative_timestamp_ms_u32)) {
    return false;
  }
  
  // Convert relative timestamp back to absolute timestamp
  // Note: This is a static function, so we don't have access to session_start_time_ms_
  // For receiving side: we use current time as reference, which is OK because
  // we only need the relative value for RTT calculation
  // The actual RTT calculation will be done by the sender using its own session_start_time_ms_
  int64_t relative_timestamp_ms = static_cast<int64_t>(relative_timestamp_ms_u32);
  
  // Use current time as base (this is OK for receiving side)
  // The sender will use its own session_start_time_ms_ to convert back when calculating RTT
  int64_t base_time_ms = rtc::TimeMillis();
  
  // Convert to absolute timestamp (milliseconds)
  int64_t absolute_timestamp_ms = base_time_ms + relative_timestamp_ms;
  
  // Convert to microseconds
  *timestamp_us = absolute_timestamp_ms * 1000;
  
  return true;
}

bool DualLinkStateManager::IsPingMessage(const uint8_t* data, size_t length) {
  if (!data || length < kPingMessageSize) {
    return false;
  }
  
  // Quick check: Magic byte (first byte) should be 0x01
  uint8_t magic = data[0];
  
  if (magic != kPingMessageMagic) {
    return false;
  }
  
  // Verify message size matches (8 bytes)
  return (length >= kPingMessageSize);
}

// Periodic PING and RTT monitoring
void DualLinkStateManager::StartPeriodicPing() {
  RTC_DCHECK_RUN_ON(&network_thread_checker_);
  if (periodic_ping_enabled_) {
    RTC_LOG(LS_VERBOSE) << "[DualLink-PING] Periodic PING already started";
    return;  // Already started
  }
  
  // Only start if we have cellular connection (PING is only for cellular link)
  if (!HasCellularConnection()) {
    RTC_LOG(LS_VERBOSE) << "[DualLink-PING] Cannot start periodic PING: no cellular connection";
    return;
  }
  
  // Recreate task safety flag in case it was invalidated by StopPeriodicPing()
  task_safety_ = webrtc::ScopedTaskSafety{webrtc::PendingTaskSafetyFlag::CreateDetachedInactive()};
  // Mark the safety flag as alive so SafeTask callbacks are allowed to run
  task_safety_.flag()->SetAlive();
  RTC_LOG(LS_VERBOSE) << "[DualLink-PING] Task safety flag set alive for periodic PING";
  
  periodic_ping_enabled_ = true;
  last_ping_time_ms_ = 0;
  
  // Initialize session start time for relative timestamp calculation
  if (session_start_time_ms_ == 0) {
    session_start_time_ms_ = rtc::TimeMillis();
    RTC_LOG(LS_VERBOSE) << "[DualLink-PING] Session start time initialized: " 
                     << session_start_time_ms_ << " ms";
  }
  
  RTC_LOG(LS_VERBOSE) << "[DualLink-PING] Starting periodic PING for Cellular link (interval: " 
                   << kPingIntervalMs << "ms)";
  
  // Schedule first PING immediately (delay=0)
  RTC_LOG(LS_VERBOSE) << "[DualLink-PING] Scheduling first PING immediately";
  ScheduleNextPing();
}

void DualLinkStateManager::StopPeriodicPing() {
  RTC_DCHECK_RUN_ON(&network_thread_checker_);
  if (!periodic_ping_enabled_) {
    return;
  }
  
  periodic_ping_enabled_ = false;
  pending_pings_.clear();
  
  // Reset task safety flag to cancel any pending PostDelayedTask callbacks
  // This prevents use-after-free if the object is destroyed while tasks are pending
  task_safety_.flag()->SetNotAlive();
  
  RTC_LOG(LS_INFO) << "[DualLink] Stopped periodic PING";
}

bool DualLinkStateManager::IsPeriodicPingEnabled() const {
  RTC_DCHECK_RUN_ON(&network_thread_checker_);
  return periodic_ping_enabled_;
}

void DualLinkStateManager::ScheduleNextPing() {
  RTC_DCHECK_RUN_ON(&network_thread_checker_);
  RTC_LOG(LS_VERBOSE) << "[DualLink-PING] ScheduleNextPing called: enabled=" << periodic_ping_enabled_;
  
  if (!periodic_ping_enabled_) {
    RTC_LOG(LS_VERBOSE) << "[DualLink-PING] ScheduleNextPing: not enabled, skipping";
    return;
  }
  
  // Get network thread (rtc::Thread inherits from TaskQueueBase)
  rtc::Thread* network_thread = transport_channel_->network_thread();
  if (!network_thread) {
    RTC_LOG(LS_ERROR) << "[DualLink] No network thread available for periodic PING";
    return;
  }
  
  int64_t now_ms = rtc::TimeMillis();
  int64_t next_ping_time_ms = last_ping_time_ms_ + kPingIntervalMs;
  int64_t delay_ms = std::max(int64_t(0), next_ping_time_ms - now_ms);
  
  RTC_LOG(LS_VERBOSE) << "[DualLink-PING] ScheduleNextPing: delay=" << delay_ms << "ms"
                   << ", last_ping_time=" << last_ping_time_ms_ << "ms"
                   << ", now=" << now_ms << "ms";
  
  // Schedule next PING using network thread's PostDelayedTask
  // Use SafeTask to prevent use-after-free if DualLinkStateManager is destroyed
  network_thread->PostDelayedTask(
      SafeTask(task_safety_.flag(), [this]() {
        RTC_LOG(LS_VERBOSE) << "[DualLink-PING] Lambda called, about to execute PeriodicPingTask";
        PeriodicPingTask();
      }),
      webrtc::TimeDelta::Millis(delay_ms));
  
  RTC_LOG(LS_VERBOSE) << "[DualLink-PING] PostDelayedTask scheduled successfully, delay=" << delay_ms << "ms";
}

void DualLinkStateManager::PeriodicPingTask() {
  RTC_DCHECK_RUN_ON(&network_thread_checker_);
  RTC_LOG(LS_VERBOSE) << "[DualLink-PING] PeriodicPingTask called: enabled=" << periodic_ping_enabled_;
  
  if (!periodic_ping_enabled_) {
    RTC_LOG(LS_VERBOSE) << "[DualLink-PING] PeriodicPingTask called but not enabled";
    return;
  }
  
  int64_t now_ms = rtc::TimeMillis();
  last_ping_time_ms_ = now_ms;
  
  // Only send PING via cellular link
  bool has_cellular = HasCellularConnection();
  bool has_connection = (cellular_state_.connection != nullptr);
  bool is_active = cellular_state_.is_active;
  bool is_pruned = (cellular_state_.connection ? cellular_state_.connection->pruned() : false);
  bool is_writable = (cellular_state_.connection ? cellular_state_.connection->writable() : false);

  RTC_LOG(LS_VERBOSE) << "[DualLink-PING] PeriodicPingTask: has_cellular=" << (has_cellular ? "yes" : "no")
                   << ", connection=" << (cellular_state_.connection ? cellular_state_.connection->id() : 0)
                   << ", has_connection=" << has_connection
                   << ", is_active=" << is_active
                   << ", pruned=" << is_pruned
                   << ", writable=" << is_writable;

  if (has_cellular) {
    RTC_LOG(LS_VERBOSE) << "[DualLink-PING] Sending PING via Cellular";
    SendPing(LinkType::kCellular);

    // When WiFi is available, also probe WiFi RTT.
    if (HasWiFiConnection()) {
      RTC_LOG(LS_VERBOSE) << "[DualLink-PING] Sending PING via WiFi (probe)";
      SendPing(LinkType::kWiFi);
    }
  } else {
    RTC_LOG(LS_VERBOSE) << "[DualLink-PING] Cellular connection not available, stopping periodic PING"
                        << " (has_connection=" << has_connection
                        << ", is_active=" << is_active
                        << ", pruned=" << is_pruned
                        << ", writable=" << is_writable << ")";
    StopPeriodicPing();
    return;
  }
  
  // Schedule next PING
  ScheduleNextPing();
}

void DualLinkStateManager::SendPing(LinkType link_type) {
  RTC_DCHECK_RUN_ON(&network_thread_checker_);
  LinkState* state = (link_type == LinkType::kCellular) 
                     ? &cellular_state_ : &wifi_state_;
  
  // Double-check connection is still valid (may have been destroyed or pruned)
  if (!state->connection || !state->is_active) {
    RTC_LOG(LS_VERBOSE) << "[DualLink] Cannot send PING: " 
                        << (link_type == LinkType::kCellular ? "Cellular" : "WiFi")
                        << " connection not available";
    return;
  }
  
  // Check if connection is pruned (pruned connections cannot send)
  if (state->connection->pruned()) {
    RTC_LOG(LS_WARNING) << "[DualLink] Cannot send PING: " 
                        << (link_type == LinkType::kCellular ? "Cellular" : "WiFi")
                        << " connection is pruned";
    // Don't stop periodic PING if connection is pruned - it might recover
    // Just skip this PING and let the next scheduled task check again
    return;
  }
  
  // Check if connection is writable (must be writable to send)
  if (!state->connection->writable()) {
    RTC_LOG(LS_WARNING) << "[DualLink] Cannot send PING: " 
                        << (link_type == LinkType::kCellular ? "Cellular" : "WiFi")
                        << " connection is not writable";
    // Don't stop periodic PING if connection is not writable - it might recover
    // Just skip this PING and let the next scheduled task check again
    return;
  }
  
  // Clean up expired PINGs before sending new one
  CleanupExpiredPings();
  
  // Increment global sequence number to avoid collisions between links
  ping_sequence_++;
  uint32_t sequence = ping_sequence_;
  
  // Get current timestamp (microseconds)
  int64_t timestamp_us = rtc::TimeMicros();
  
  // Create PING message
  std::vector<uint8_t> ping_data = CreatePingMessage(link_type, sequence, timestamp_us);
  
  // Log PING packet content (hex dump) for debugging
  if (ping_data.size() == kPingMessageSize) {
    std::string hex_dump;
    for (size_t i = 0; i < ping_data.size(); ++i) {
      char buf[4];
      snprintf(buf, sizeof(buf), "%02X ", ping_data[i]);
      hex_dump += buf;
    }
    uint16_t seq = (static_cast<uint16_t>(ping_data[2]) << 8) | ping_data[3];
    uint32_t ts_ms = (static_cast<uint32_t>(ping_data[4]) << 24) |
                     (static_cast<uint32_t>(ping_data[5]) << 16) |
                     (static_cast<uint32_t>(ping_data[6]) << 8) |
                     static_cast<uint32_t>(ping_data[7]);
    RTC_LOG(LS_VERBOSE) << "[DualLink-PING] PING packet (hex): " << hex_dump
                     << " | magic=0x" << static_cast<int>(ping_data[0])
                     << ", link_type=" << static_cast<int>(ping_data[1])
                     << ", seq=" << seq
                     << ", ts_ms=" << ts_ms;
  }
  
  // Record pending PING
  PendingPing pending(link_type, timestamp_us);
  pending_pings_[sequence] = pending;
  state->last_ping_sent_time_us = timestamp_us;
  
  // Send PING - connection pointer may become invalid during send, so check again
  if (!state->connection) {
    RTC_LOG(LS_WARNING) << "[DualLink] Connection became invalid before sending PING";
    pending_pings_.erase(sequence);
    return;
  }
  
  bool sent = state->connection->SendCustomPing(ping_data.data(), ping_data.size());
  if (sent) {
    RTC_LOG(LS_VERBOSE) << "[DualLink-PING] Sent PING: link_type=" 
                     << (link_type == LinkType::kCellular ? "Cellular" : "WiFi")
                     << ", sequence=" << sequence
                     << ", connection_id=" << state->connection->id()
                     << ", pending_count=" << pending_pings_.size()
                     << ", packet_size=" << ping_data.size();
  } else {
    RTC_LOG(LS_VERBOSE) << "[DualLink-PING] Failed to send PING: link_type=" 
                        << (link_type == LinkType::kCellular ? "Cellular" : "WiFi")
                        << ", sequence=" << sequence;
    // Remove from pending if send failed
    pending_pings_.erase(sequence);
  }
}

int64_t DualLinkStateManager::GetPendingPingSendTime(uint32_t sequence) const {
  RTC_DCHECK_RUN_ON(&network_thread_checker_);
  auto it = pending_pings_.find(sequence);
  if (it != pending_pings_.end()) {
    return it->second.send_time_us;
  }
  return 0;  // Not found
}

void DualLinkStateManager::OnPingResponse(LinkType link_type, 
                                           uint32_t sequence, 
                                           int64_t rtt_us) {
  RTC_DCHECK_RUN_ON(&network_thread_checker_);
  
  // Find pending PING
  auto it = pending_pings_.find(sequence);
  if (it == pending_pings_.end()) {
    RTC_LOG(LS_WARNING) << "[DualLink] Received PING response for unknown sequence: " 
                        << sequence;
    return;
  }
  
  // Verify link type matches
  if (it->second.link_type != link_type) {
    RTC_LOG(LS_WARNING) << "[DualLink] PING response link type mismatch: "
                        << "expected=" << (it->second.link_type == LinkType::kCellular ? "Cellular" : "WiFi")
                        << ", received=" << (link_type == LinkType::kCellular ? "Cellular" : "WiFi");
    pending_pings_.erase(it);
    return;
  }
  
  // Calculate RTT using the actual send time from pending_pings_
  // RTT = current_time - send_time (both in microseconds)
  int64_t now_us = rtc::TimeMicros();
  int64_t send_time_us = it->second.send_time_us;
  int64_t actual_rtt_us = now_us - send_time_us;
  
  // Convert to milliseconds
  int64_t rtt_ms = actual_rtt_us / 1000;
  
  // Update RTT statistics
  UpdateRttStats(link_type, rtt_ms);
  
  // Update link state
  LinkState* state = (link_type == LinkType::kCellular) 
                     ? &cellular_state_ : &wifi_state_;
  state->last_ping_received_time_us = rtc::TimeMicros();
  
  // Remove from pending
  pending_pings_.erase(it);
  
  // Suppress Cellular RTT logs as requested.
  if (link_type != LinkType::kCellular) {
    RTC_LOG(LS_INFO) << "[DualLink-RTT] Received PING response: link_type=" 
                     << (link_type == LinkType::kCellular ? "Cellular" : "WiFi")
                     << ", sequence=" << sequence
                     << ", rtt=" << rtt_ms << "ms";
  }
}

void DualLinkStateManager::UpdateRttStats(LinkType link_type, int64_t rtt_ms) {
  RTC_DCHECK_RUN_ON(&network_thread_checker_);
  LinkState* state = (link_type == LinkType::kCellular) 
                     ? &cellular_state_ : &wifi_state_;
  
  if (rtt_ms <= 0) {
    return;  // Invalid RTT
  }
  
  // Update last RTT
  state->last_rtt_ms = rtt_ms;
  
  // Update min/max
  if (state->min_rtt_ms == 0 || rtt_ms < state->min_rtt_ms) {
    state->min_rtt_ms = rtt_ms;
  }
  if (rtt_ms > state->max_rtt_ms) {
    state->max_rtt_ms = rtt_ms;
  }
  
  // Add to history
  state->rtt_history.push_back(rtt_ms);
  if (state->rtt_history.size() > kRttHistorySize) {
    state->rtt_history.erase(state->rtt_history.begin());
  }
  
  // Calculate average RTT
  if (!state->rtt_history.empty()) {
    int64_t sum = 0;
    for (int64_t rtt : state->rtt_history) {
      sum += rtt;
    }
    state->avg_rtt_ms = sum / static_cast<int64_t>(state->rtt_history.size());
  }
  
  // Log RTT stats every 10 samples (to reduce log spam)
  if (state->rtt_history.size() % 10 == 0) {
    // Suppress Cellular RTT logs as requested.
    if (link_type != LinkType::kCellular) {
      RTC_LOG(LS_INFO) << "[DualLink-RTT] Stats update: link_type=" 
                       << (link_type == LinkType::kCellular ? "Cellular" : "WiFi")
                       << ", current_rtt=" << rtt_ms << "ms"
                       << ", avg_rtt=" << state->avg_rtt_ms << "ms"
                       << ", min_rtt=" << state->min_rtt_ms << "ms"
                       << ", max_rtt=" << state->max_rtt_ms << "ms"
                       << ", samples=" << state->rtt_history.size();
    }

    // For cellular link, periodically update Augur multipath policy
    // using the latest RTT distribution and latency statistics.
    if (link_type == LinkType::kCellular) {
      if (!multipath_agent_) {
        webrtc::AugurLatencyStats* latency_stats =
            webrtc::GetGlobalAugurLatencyStats();
        if (latency_stats) {
          webrtc::AugurMultipathAgent::PolicyConfig config;
          multipath_agent_ = std::make_unique<webrtc::AugurMultipathAgent>(
              latency_stats, this, config);
          RTC_LOG(LS_INFO)
              << "[Augur-Policy] MultipathAgent created in DualLinkStateManager";
        }
      }

      if (multipath_agent_) {
        multipath_agent_->UpdatePolicy();
      }
    }
  }

  if (multipath_agent_) {
    MaybeUpdatePrimaryPath();
  }
}

int64_t DualLinkStateManager::GetCellularRtt() const {
  RTC_DCHECK_RUN_ON(&network_thread_checker_);
  return cellular_state_.last_rtt_ms;
}

int64_t DualLinkStateManager::GetWiFiRtt() const {
  RTC_DCHECK_RUN_ON(&network_thread_checker_);
  return wifi_state_.last_rtt_ms;
}

double DualLinkStateManager::GetCellularRttCdf(double t_ms) const {
  RTC_DCHECK_RUN_ON(&network_thread_checker_);
  if (t_ms <= 0.0) {
    return 0.0;
  }
  const std::vector<int64_t>& history = cellular_state_.rtt_history;
  if (history.empty()) {
    return 0.0;
  }
  int64_t le_count = 0;
  for (int64_t rtt_ms : history) {
    if (rtt_ms <= static_cast<int64_t>(t_ms)) {
      ++le_count;
    }
  }
  return static_cast<double>(le_count) /
         static_cast<double>(history.size());
}

bool DualLinkStateManager::IsPendingPing(uint32_t sequence) const {
  RTC_DCHECK_RUN_ON(&network_thread_checker_);
  return pending_pings_.find(sequence) != pending_pings_.end();
}

void DualLinkStateManager::CleanupExpiredPings() {
  RTC_DCHECK_RUN_ON(&network_thread_checker_);
  int64_t now_us = rtc::TimeMicros();
  int64_t timeout_us = kPingTimeoutMs * 1000;  // Convert to microseconds
  
  auto it = pending_pings_.begin();
  int expired_count = 0;
  while (it != pending_pings_.end()) {
    int64_t age_us = now_us - it->second.send_time_us;
    if (age_us > timeout_us) {
      // PING expired, remove it
      expired_count++;
      it = pending_pings_.erase(it);
    } else {
      ++it;
    }
  }
  
  if (expired_count > 0) {
    RTC_LOG(LS_VERBOSE) << "[DualLink-PING] Cleaned up " << expired_count 
                        << " expired PING requests (timeout: " 
                        << kPingTimeoutMs << "ms)";
  }
}

void DualLinkStateManager::MaybeUpdatePrimaryPath() {
  RTC_DCHECK_RUN_ON(&network_thread_checker_);

  if (!multipath_agent_) {
    return;
  }

  webrtc::AugurLatencyStats* latency_stats = webrtc::GetGlobalAugurLatencyStats();
  if (!latency_stats) {
    return;
  }

  int64_t oldest_inflight_ms = latency_stats->GetOldestInFlightMs();
  if (oldest_inflight_ms < 0) {
    return;
  }

  bool u2_triggers_switch =
      multipath_agent_->ShouldSwitchPrimaryToCellular(oldest_inflight_ms);

  int64_t wifi_rtt_ms = GetWiFiRtt();
  int64_t cell_rtt_ms = GetCellularRtt();
  int u2_threshold_state = multipath_agent_->u2_threshold_state();

  auto map_ms_to_state = [](int64_t ms) {
    if (ms < 0) {
      return -1;
    }
    if (ms >= webrtc::AugurLatencyStats::kMaxInFlightMs) {
      return webrtc::AugurLatencyStats::kNumStates - 1;
    }
    int state_index = static_cast<int>(ms / webrtc::AugurLatencyStats::kStateBinSizeMs);
    if (state_index < 0) {
      state_index = 0;
    }
    if (state_index >= webrtc::AugurLatencyStats::kNumStates) {
      state_index = webrtc::AugurLatencyStats::kNumStates - 1;
    }
    return state_index;
  };

  if (primary_link_ == LinkType::kWiFi) {
    RTC_LOG(LS_INFO) << "[Augur-Policy] U2 decision (WiFi primary):"
                     << " oldest_inflight_ms=" << oldest_inflight_ms
                     << ", u2_triggers_switch=" << (u2_triggers_switch ? "true" : "false")
                     << ", wifi_rtt_ms=" << wifi_rtt_ms
                     << ", cell_rtt_ms=" << cell_rtt_ms
                     << ", has_cellular=" << (HasCellularConnection() ? "yes" : "no");
    // Pure U2 policy: rely only on ShouldSwitchPrimaryToCellular(T1) and
    // cellular link availability, without additional WiFi/Cell RTT gating.
    bool rtt_gate_ok = (wifi_rtt_ms > 0 && cell_rtt_ms > 0 &&
                        cell_rtt_ms < wifi_rtt_ms);
    if (u2_triggers_switch && HasCellularConnection() && rtt_gate_ok) {
      primary_link_ = LinkType::kCellular;
      webrtc::SetGlobalAugurPrimaryLink(webrtc::AugurPrimaryLinkType::kCellular);
      RTC_LOG(LS_INFO) << "[Augur-Policy] Primary path switched to Cellular: "
                       << "oldest_inflight_ms=" << oldest_inflight_ms
                       << ", wifi_rtt_ms=" << wifi_rtt_ms
                       << ", cell_rtt_ms=" << cell_rtt_ms;
    }
  } else {
    bool wifi_available = HasWiFiConnection();
    // Pure U2 policy: when U2 no longer triggers (capacity recovered) and
    // WiFi is available, switch primary path back to WiFi.
    int wifi_state_index = map_ms_to_state(wifi_rtt_ms);
    bool wifi_good = wifi_available &&
                     (wifi_rtt_ms > 0) &&
                     (u2_threshold_state >= 0) &&
                     (wifi_state_index >= 0) &&
                     (wifi_state_index < u2_threshold_state);
    bool wifi_recovered = wifi_good;

    RTC_LOG(LS_INFO) << "[Augur-Policy] U2 recovery decision (Cellular primary):"
                     << " oldest_inflight_ms=" << oldest_inflight_ms
                     << ", u2_triggers_switch=" << (u2_triggers_switch ? "true" : "false")
                     << ", wifi_rtt_ms=" << wifi_rtt_ms
                     << ", cell_rtt_ms=" << cell_rtt_ms
                     << ", wifi_available=" << (wifi_available ? "yes" : "no")
                     << ", wifi_recovered=" << (wifi_recovered ? "true" : "false")
                     << ", wifi_state_index=" << wifi_state_index
                     << ", u2_threshold_state=" << u2_threshold_state;
    if (wifi_recovered) {
      primary_link_ = LinkType::kWiFi;
      webrtc::SetGlobalAugurPrimaryLink(webrtc::AugurPrimaryLinkType::kWiFi);
      RTC_LOG(LS_INFO) << "[Augur-Policy] Primary path switched back to WiFi: "
                       << "oldest_inflight_ms=" << oldest_inflight_ms
                       << ", wifi_rtt_ms=" << wifi_rtt_ms
                       << ", cell_rtt_ms=" << cell_rtt_ms;
    }
  }
}

}  // namespace cricket
