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
  bool multipath_registered = header_extension_map_.RegisterByUri(
      12, RtpExtension::kMultiPathUri);
  
  // Converge: Register transport-cc extension for extracting transport_seq
  // Extension ID 4 is used for transport-cc (as negotiated in SDP)
  bool transport_cc_registered = header_extension_map_.RegisterByUri(
      4, RtpExtension::kTransportSequenceNumberUri);
  
  if (multipath_registered && transport_cc_registered) {
    RTC_LOG(LS_INFO) << "[Converge-Transport] MultipathRtpTransport created, "
                     << "MultiPath extension (ID=12) and transport-cc (ID=4) registered";
  } else {
    RTC_LOG(LS_WARNING) << "[Converge-Transport] Extension registration: "
                        << "MultiPath=" << (multipath_registered ? "OK" : "FAILED")
                        << ", transport-cc=" << (transport_cc_registered ? "OK" : "FAILED");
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
  
  // Converge: Extract transport_seq BEFORE sending (before SRTP encryption)
  // We'll record the mapping after successful send
  std::optional<uint16_t> transport_seq_opt;
  if (multipath_gcc_coordinator_) {
    RtpPacket rtp_packet(&header_extension_map_);
    if (rtp_packet.Parse(*packet)) {
      // Debug: Check if transport-cc extension is even registered
      static std::atomic<uint32_t> reg_check_count{0};
      if (reg_check_count.fetch_add(1) < 3) {
        bool registered_v1 = rtp_packet.IsRegistered<TransportSequenceNumber>();
        bool registered_v2 = rtp_packet.IsRegistered<TransportSequenceNumberV2>();
        RTC_LOG(LS_INFO) << "[Converge-Transport-DEBUG] transport-cc registered: "
                         << "V1=" << (registered_v1 ? "YES" : "NO")
                         << ", V2=" << (registered_v2 ? "YES" : "NO");
      }
      
      uint16_t transport_seq = 0;
      bool found = rtp_packet.GetExtension<TransportSequenceNumber>(&transport_seq);
      if (!found) {
        std::optional<FeedbackRequest> feedback_request;
        found = rtp_packet.GetExtension<TransportSequenceNumberV2>(
                &transport_seq, &feedback_request);
      }
      
      if (found) {
        transport_seq_opt = transport_seq;
        // Debug: Log first few successful extractions
        static std::atomic<uint32_t> extract_count{0};
        if (extract_count.fetch_add(1) < 10) {
          RTC_LOG(LS_INFO) << "[Converge-Transport-DEBUG] ✓ Extracted transport_seq="
                           << transport_seq << " for PathID=" << static_cast<int>(path_id);
        }
      } else {
        // Debug: Log first few failures with packet details
        static std::atomic<uint32_t> fail_count{0};
        if (fail_count.fetch_add(1) < 10) {
          RTC_LOG(LS_WARNING) << "[Converge-Transport-DEBUG] ✗ NO transport_seq in packet "
                              << "for PathID=" << static_cast<int>(path_id)
                              << ", packet_size=" << packet->size()
                              << ", RTP_PT=" << static_cast<int>(rtp_packet.PayloadType())
                              << ", RTP_Seq=" << rtp_packet.SequenceNumber()
                              << ", SSRC=" << rtp_packet.Ssrc();
        }
      }
    } else {
      static std::atomic<uint32_t> parse_fail_count{0};
      if (parse_fail_count.fetch_add(1) < 10) {
        RTC_LOG(LS_WARNING) << "[Converge-Transport-DEBUG] ✗ Failed to parse RTP packet, "
                            << "size=" << packet->size();
      }
    }
  }
  
  // Converge: Log routing decision (low frequency)
  static std::atomic<uint32_t> routing_log_counter{0};
  uint32_t route_count = routing_log_counter.fetch_add(1);
  if (route_count < 3 || route_count % 2000 == 0) {
    std::string transport_name = "path-" + std::to_string(path_id);
    RTC_LOG(LS_INFO) << "[Converge-Transport] ROUTING Packet#" << route_count
                     << ": PathID=" << static_cast<int>(path_id)
                     << " -> " << transport_name;
  }

  // Before sending, we need to protect the packet with SRTP
  // Call parent class to encrypt the packet
  // Note: We need to temporarily set the rtp_packet_transport_ to the
  // target transport before calling parent's SendRtpPacket
  PacketTransportInternal* original_transport = rtp_packet_transport();
  const_cast<MultipathRtpTransport*>(this)->SetRtpPacketTransport(transport);

  // Converge: Set PathID in PacketOptions so P2P layer can use it
  rtc::PacketOptions modified_options = options;
  modified_options.path_id = path_id;

  bool result = SrtpTransport::SendRtpPacket(packet, modified_options, flags);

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
    
    // Converge: Record transport_seq → PathID mapping AFTER successful send
    if (transport_seq_opt.has_value() && multipath_gcc_coordinator_) {
      multipath_gcc_coordinator_->RecordTransportSeqForPath(*transport_seq_opt, path_id);
      // Debug: Log first few mapping recordings
      static std::atomic<uint32_t> record_count{0};
      if (record_count.fetch_add(1) < 10) {
        RTC_LOG(LS_INFO) << "[Converge-Transport-DEBUG] ✓ Recorded mapping: transport_seq="
                         << *transport_seq_opt << " -> PathID=" << static_cast<int>(path_id);
      }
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

void MultipathRtpTransport::SetMultipathGccCoordinator(
    MultipathGccCoordinator* coordinator) {
  multipath_gcc_coordinator_ = coordinator;
  RTC_LOG(LS_INFO) << "[Converge-Transport] MultipathGccCoordinator set";
}

uint8_t MultipathRtpTransport::ExtractPathId(
    const rtc::CopyOnWriteBuffer& packet) {
  // Parse the RTP packet to extract the MultiPath extension
  // Note: Use RtpPacket (not RtpPacketReceived) for outgoing packets
  RtpPacket rtp_packet(&header_extension_map_);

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

