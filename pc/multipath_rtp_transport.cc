/*
 *  Copyright 2025 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include "pc/multipath_rtp_transport.h"

#include <algorithm>
#include <atomic>
#include <string>

#include "api/rtp_parameters.h"
#include "modules/rtp_rtcp/source/rtp_header_extensions.h"
#include "modules/rtp_rtcp/source/rtp_packet_received.h"
#include "rtc_base/logging.h"

namespace webrtc {

MultipathRtpTransport::MultipathRtpTransport(
    bool rtcp_mux_enabled,
    const FieldTrialsView& field_trials)
    : SrtpTransport(rtcp_mux_enabled, field_trials) {
  
  // Converge: Register MultiPath extension to the header extension map
  // Extension ID 12 is used for MultiPath extension (as negotiated in SDP)
  bool registered = header_extension_map_.RegisterByUri(
      12, RtpExtension::kMultiPathUri);
  
  if (registered) {
    RTC_LOG(LS_INFO) << "[Converge-Transport] MultipathRtpTransport created, "
                     << "MultiPath extension registered with ID 12";
  } else {
    RTC_LOG(LS_ERROR) << "[Converge-Transport] Failed to register MultiPath extension!";
  }
}

MultipathRtpTransport::~MultipathRtpTransport() {
  RTC_LOG(LS_INFO) << "[Converge-Transport] MultipathRtpTransport destroyed, "
                   << "had " << path_transports_.size() << " paths registered";
}

bool MultipathRtpTransport::SendRtpPacket(rtc::CopyOnWriteBuffer* packet,
                                          const rtc::PacketOptions& options,
                                          int flags) {
  if (!packet) {
    RTC_LOG(LS_WARNING) << "[Converge-Transport] Null packet";
    return false;
  }

  // Extract PathID from the packet
  uint8_t path_id = ExtractPathId(*packet);

  // Get the transport for this path
  PacketTransportInternal* transport = GetTransportForPath(path_id);

  if (!transport) {
    RTC_LOG(LS_WARNING) << "[Converge-Transport] No transport for path "
                        << static_cast<int>(path_id) << ", packet dropped";
    return false;
  }
  
  // Converge: [TEST] Log routing decision
  // Print first 50 packets to see the routing pattern, then every 50th packet
  static std::atomic<uint32_t> routing_log_counter{0};
  uint32_t route_count = routing_log_counter.fetch_add(1);
  if (route_count < 50 || route_count % 50 == 0) {
    // Check if this path_id is registered in our map
    bool is_registered_path = (path_transports_.find(path_id) != path_transports_.end());
    std::string transport_name;
    if (is_registered_path) {
      transport_name = "path-" + std::to_string(path_id);
      if (transport == default_transport_) {
        transport_name += " (shared-dtls)";  // Same DTLS transport as path 0
      }
    } else {
      transport_name = "fallback-to-path-0";
    }
    
    RTC_LOG(LS_INFO) << "[Converge-Transport] ROUTING Packet#" << route_count
                     << ": PathID=" << static_cast<int>(path_id)
                     << " -> " << transport_name
                     << ", Size=" << packet->size() << " bytes";
  }

  // Before sending, we need to protect the packet with SRTP
  // Call parent class to encrypt the packet
  // Note: We need to temporarily set the rtp_packet_transport_ to the
  // target transport before calling parent's SendRtpPacket
  PacketTransportInternal* original_transport = rtp_packet_transport();
  const_cast<MultipathRtpTransport*>(this)->SetRtpPacketTransport(transport);

  bool result = SrtpTransport::SendRtpPacket(packet, options, flags);

  // Restore original transport
  const_cast<MultipathRtpTransport*>(this)->SetRtpPacketTransport(
      original_transport);

  if (result) {
    RTC_LOG(LS_VERBOSE) << "[Converge-Transport] Sent " << packet->size()
                        << " bytes via path " << static_cast<int>(path_id);

    // Update statistics in MultipathManager
    if (multipath_manager_) {
      // TODO: Update sent packet count
      // multipath_manager_->OnPacketSent(path_id, packet->size());
    }
  } else {
    RTC_LOG(LS_WARNING) << "[Converge-Transport] Failed to send via path "
                        << static_cast<int>(path_id);
  }

  return result;
}

bool MultipathRtpTransport::RegisterPath(uint8_t path_id,
                                         PacketTransportInternal* transport) {
  if (!transport) {
    RTC_LOG(LS_ERROR) << "[Converge-Transport] Cannot register null transport "
                      << "for path " << static_cast<int>(path_id);
    return false;
  }

  auto it = path_transports_.find(path_id);
  if (it != path_transports_.end()) {
    RTC_LOG(LS_WARNING) << "[Converge-Transport] Path " << static_cast<int>(path_id)
                        << " already registered, replacing";
  }

  path_transports_[path_id] = transport;

  // If this is path 0, also set it as default
  if (path_id == 0) {
    default_transport_ = transport;
    // Also set it as the base RtpTransport's transport
    SetRtpPacketTransport(transport);
  }

  RTC_LOG(LS_INFO) << "[Converge-Transport] Registered path "
                   << static_cast<int>(path_id) << ", total paths: "
                   << path_transports_.size();

  return true;
}

bool MultipathRtpTransport::UnregisterPath(uint8_t path_id) {
  auto it = path_transports_.find(path_id);
  if (it == path_transports_.end()) {
    RTC_LOG(LS_WARNING) << "[Converge-Transport] Path " << static_cast<int>(path_id)
                        << " not registered";
    return false;
  }

  path_transports_.erase(it);

  // Clear default transport if it was this path
  if (path_id == 0 && default_transport_ == it->second) {
    default_transport_ = nullptr;
  }

  RTC_LOG(LS_INFO) << "[Converge-Transport] Unregistered path "
                   << static_cast<int>(path_id) << ", remaining paths: "
                   << path_transports_.size();

  return true;
}

void MultipathRtpTransport::SetMultipathManager(MultipathManager* manager) {
  multipath_manager_ = manager;
  RTC_LOG(LS_INFO) << "[Converge-Transport] MultipathManager set";
}

uint8_t MultipathRtpTransport::ExtractPathId(
    const rtc::CopyOnWriteBuffer& packet) {
  // Parse the RTP packet to extract the MultiPath extension
  RtpPacketReceived rtp_packet(&header_extension_map_);

  if (!rtp_packet.Parse(packet)) {
    // Failed to parse, use default path
    static std::atomic<uint32_t> parse_fail_count{0};
    if (parse_fail_count.fetch_add(1) < 5) {
      RTC_LOG(LS_WARNING) << "[Converge-Transport] Failed to parse RTP packet, "
                          << "using default path 0";
    }
    return 0;
  }

  // Try to get the MultiPath extension
  MultiPathExtensionData mp_data;
  if (rtp_packet.GetExtension<MultiPathExtension>(&mp_data)) {
    static std::atomic<uint32_t> extract_log_count{0};
    if (extract_log_count.fetch_add(1) < 50) {
      RTC_LOG(LS_INFO) << "[Converge-Transport] ✓ Extracted PathID="
                       << static_cast<int>(mp_data.path_id)
                       << ", MpSeq=" << mp_data.mp_sequence_number;
    }
    return mp_data.path_id;
  }

  // No MultiPath extension, use default path
  static std::atomic<uint32_t> no_ext_count{0};
  if (no_ext_count.fetch_add(1) < 10) {
    RTC_LOG(LS_WARNING) << "[Converge-Transport] No MultiPath extension found in packet, "
                        << "using default path 0";
  }
  return 0;
}

PacketTransportInternal* MultipathRtpTransport::GetTransportForPath(
    uint8_t path_id) {
  auto it = path_transports_.find(path_id);
  if (it != path_transports_.end()) {
    return it->second;
  }

  // Path not found, try default transport
  static std::atomic<uint32_t> fallback_count{0};
  if (fallback_count.fetch_add(1) < 5) {
    RTC_LOG(LS_WARNING) << "[Converge-Transport] Path " << static_cast<int>(path_id)
                        << " not registered! Total registered paths: " 
                        << path_transports_.size()
                        << ", using default transport as fallback";
  }
  
  if (default_transport_) {
    return default_transport_;
  }

  // No transport available
  return nullptr;
}

}  // namespace webrtc

