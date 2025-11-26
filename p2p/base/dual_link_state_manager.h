/*
 *  Copyright 2024 The WebRTC Project Authors. All rights reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#ifndef P2P_BASE_DUAL_LINK_STATE_MANAGER_H_
#define P2P_BASE_DUAL_LINK_STATE_MANAGER_H_

#include <stdint.h>
#include <map>
#include <vector>

#include "api/sequence_checker.h"
#include "api/task_queue/pending_task_safety_flag.h"
#include "api/task_queue/task_queue_base.h"
#include "modules/remote_bitrate_estimator/augur_multipath_agent.h"
#include "p2p/base/connection.h"
#include "rtc_base/system/rtc_export.h"
#include "rtc_base/thread_annotations.h"

namespace cricket {

// Forward declaration
class P2PTransportChannel;

// Manages state for dual-link mechanism (WiFi and Cellular connections)
class RTC_EXPORT DualLinkStateManager : public webrtc::AugurRttCdfProvider {
 public:
  struct LinkState {
    LinkType type;
    Connection* connection;
    bool is_active;
    
    // RTT statistics
    int64_t last_rtt_ms;           // Last RTT (milliseconds)
    int64_t avg_rtt_ms;            // Average RTT (milliseconds)
    int64_t min_rtt_ms;            // Minimum RTT (milliseconds)
    int64_t max_rtt_ms;            // Maximum RTT (milliseconds)
    int64_t last_ping_sent_time_us;   // Last PING send time (microseconds)
    int64_t last_ping_received_time_us; // Last PING response time (microseconds)
    uint32_t ping_sequence;        // Current PING sequence number
    std::vector<int64_t> rtt_history;  // RTT history (last 100 samples)

    LinkState() 
        : type(LinkType::kWiFi), 
          connection(nullptr), 
          is_active(false),
          last_rtt_ms(0),
          avg_rtt_ms(0),
          min_rtt_ms(0),
          max_rtt_ms(0),
          last_ping_sent_time_us(0),
          last_ping_received_time_us(0),
          ping_sequence(0) {}
  };
  
  struct PendingPing {
    LinkType link_type;      // 发送时的链路类型
    int64_t send_time_us;    // 发送时间（微秒）
    
    PendingPing() : link_type(LinkType::kWiFi), send_time_us(0) {}
    PendingPing(LinkType type, int64_t time) 
        : link_type(type), send_time_us(time) {}
  };

  explicit DualLinkStateManager(P2PTransportChannel* transport_channel);
  ~DualLinkStateManager();

  // Set WiFi primary link
  void SetWiFiConnection(Connection* connection);
  
  // Set Cellular secondary link
  void SetCellularConnection(Connection* connection);
  
  // Clear connection when it's destroyed
  void ClearConnection(Connection* connection);
  
  // Get link states
  const LinkState& GetWiFiState() const;
  const LinkState& GetCellularState() const;
  
  // Check if dual-link is enabled
  bool IsEnabled() const;
  
  // Get connection status for testing
  bool HasWiFiConnection() const;
  bool HasCellularConnection() const;
  
  // Get connection info for testing (returns connection ID or 0 if not set)
  uint32_t GetWiFiConnectionId() const;

  uint32_t GetCellularConnectionId() const;

  Connection* GetPrimaryConnection() const;

  // Augur: Get the current cellular connection pointer (may be nullptr if
  // cellular is not available or not active). This does not depend on the
  // current primary_link_ and is intended for steering selected packets over
  // the backup cellular path.
  Connection* GetCellularConnection() const;

  // PING message format (8 bytes)
  // Magic(1) | LinkType(1) | Sequence(2) | Timestamp(4, ms relative)
  static constexpr uint8_t kPingMessageMagic = 0x01;  // Magic byte for identification
  static constexpr uint16_t kPingMessageSize = 8;
  static constexpr uint8_t kPingLinkTypeWiFi = 0x01;
  static constexpr uint8_t kPingLinkTypeCellular = 0x02;

  // Create PING message (timestamp_us will be converted to relative ms)
  // Note: Non-static because it needs access to session_start_time_ms_
  std::vector<uint8_t> CreatePingMessage(LinkType link_type,
                                         uint32_t sequence,
                                         int64_t timestamp_us);

  // Create PING response (same format as request, keep original LinkType)
  // Note: Non-static because it calls CreatePingMessage()
  std::vector<uint8_t> CreatePingResponse(LinkType link_type,
                                          uint32_t sequence,
                                          int64_t timestamp_us);

  // Parse PING message
  static bool ParsePingMessage(const uint8_t* data,
                                size_t length,
                                LinkType* link_type,
                                uint32_t* sequence,
                                int64_t* timestamp_us);

  // Check if it's a PING message (fast identification)
  static bool IsPingMessage(const uint8_t* data, size_t length);

  // Periodic PING and RTT monitoring
  void StartPeriodicPing();
  void StopPeriodicPing();
  bool IsPeriodicPingEnabled() const;
  void PeriodicPingTask();
  void SendPing(LinkType link_type);
  
  // Handle PING response
  void OnPingResponse(LinkType link_type, uint32_t sequence, int64_t rtt_us);
  
  // RTT statistics
  void UpdateRttStats(LinkType link_type, int64_t rtt_ms);
  int64_t GetCellularRtt() const;  // Get current cellular RTT (ms)
  int64_t GetWiFiRtt() const;      // Get current WiFi RTT (ms)
  double GetCellularRttCdf(double t_ms) const override;  // P(RTT_cell <= t_ms)
  
  // Check if sequence is in pending pings (for request/response detection)
  bool IsPendingPing(uint32_t sequence) const;
  
  // Get send time for pending PING (returns 0 if not found)
  int64_t GetPendingPingSendTime(uint32_t sequence) const;

 private:
  // Periodic task
  void ScheduleNextPing();
  void MaybeUpdatePrimaryPath();
  
  // Clean up expired PING requests
  void CleanupExpiredPings();
  
  // Constants
  static constexpr int64_t kPingIntervalMs = 50;      // 50ms interval
  static constexpr int64_t kPingTimeoutMs = 1000;     // 1 second timeout
  static constexpr size_t kRttHistorySize = 100;     // Keep last 100 RTT samples
  
  // Pending PINGs: sequence -> PendingPing
  std::map<uint32_t, PendingPing> pending_pings_ 
      RTC_GUARDED_BY(network_thread_checker_);
  uint32_t ping_sequence_ RTC_GUARDED_BY(network_thread_checker_) = 0;
  
  // Periodic task
  bool periodic_ping_enabled_ RTC_GUARDED_BY(network_thread_checker_) = false;
  int64_t last_ping_time_ms_ RTC_GUARDED_BY(network_thread_checker_) = 0;
  
  // Timestamp base for relative timestamp (milliseconds)
  // Used to convert absolute timestamps to relative 32-bit values
  int64_t session_start_time_ms_ RTC_GUARDED_BY(network_thread_checker_) = 0;
  
  // Task safety flag to prevent use-after-free
  webrtc::ScopedTaskSafety task_safety_ RTC_GUARDED_BY(network_thread_checker_);
  
  // Update link state
  void UpdateLinkState(LinkType type, Connection* connection);

  P2PTransportChannel* transport_channel_;
  LinkType primary_link_;
  std::unique_ptr<webrtc::AugurMultipathAgent> multipath_agent_;
  LinkState wifi_state_;
  LinkState cellular_state_;
  
  webrtc::SequenceChecker network_thread_checker_;
};

}  // namespace cricket

#endif  // P2P_BASE_DUAL_LINK_STATE_MANAGER_H_

