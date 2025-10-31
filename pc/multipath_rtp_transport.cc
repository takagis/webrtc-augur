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
#include <cstring>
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
  uint8_t original_path_id = path_id;

  // Converge: 动态适应 - 如果只有一条路径可用，强制使用 PathID=0
  if (multipath_gcc_coordinator_ && path_id != 0) {
    int available_paths = multipath_gcc_coordinator_->GetAvailablePathCount();
    
    if (available_paths < 2) {
      static std::atomic<uint32_t> fallback_log{0};
      if (fallback_log.fetch_add(1) % 500 == 0) {
        RTC_LOG(LS_INFO) << "[Converge-Transport-Adaptive] Only " << available_paths
                         << " path(s) available, forcing PathID=" 
                         << static_cast<int>(path_id) << " -> 0";
      }
      path_id = 0;  // 降级为单路径模式
      
      // 同步修改 RTP packet header extension 中的 PathID
      RtpPacket rtp_packet(&header_extension_map_);
      if (rtp_packet.Parse(*packet)) {
        MultiPathExtensionData mp_data;
        if (rtp_packet.GetExtension<MultiPathExtension>(&mp_data)) {
          mp_data.path_id = 0;
          rtp_packet.SetExtension<MultiPathExtension>(mp_data);
          
          // 重新序列化 RTP packet 到原 buffer
          size_t new_size = rtp_packet.size();
          if (new_size <= packet->capacity()) {
            memcpy(packet->MutableData(), rtp_packet.data(), new_size);
            packet->SetSize(new_size);
          }
        }
      }
    }
  }

  // Get the transport for this path
  PacketTransportInternal* transport = GetTransportForPath(path_id);

  // Converge: 方案C - 如果本地没有这个 PathID 的 transport（单网接收端）
  // 使用默认 transport 发送，但 **保持包头的 PathID 不变**
  // 这样接收端（双网发送端）可以根据包头 PathID 正确路由 RTCP feedback
  if (!transport && path_id != 0) {
    static std::atomic<uint32_t> fallback_log{0};
    if (fallback_log.fetch_add(1) % 100 == 0) {
      RTC_LOG(LS_INFO) << "[Converge-Transport-Fallback] "
                       << "Local is single-path, no transport for PathID=" << static_cast<int>(path_id)
                       << ", using default transport (WiFi) while keeping PathID=" << static_cast<int>(path_id)
                       << " in packet header for correct feedback routing";
    }
    
    // 使用 PathID=0 的 transport（通常是 WiFi）
    // ⚠️ 注意：不修改 path_id 变量，保持原值用于后续的 PacketOptions
    transport = GetTransportForPath(0);
  }
  
  if (!transport) {
    RTC_LOG(LS_WARNING) << "[Converge-Transport] No transport available for path "
                        << static_cast<int>(path_id) << ", packet dropped";
    return false;
  }
  
  // Converge: Extract transport_seq BEFORE sending (before SRTP encryption)
  std::optional<uint16_t> transport_seq_opt;
  if (multipath_gcc_coordinator_) {
    RtpPacket rtp_packet(&header_extension_map_);
    if (rtp_packet.Parse(*packet)) {
      uint16_t transport_seq = 0;
      bool found = rtp_packet.GetExtension<TransportSequenceNumber>(&transport_seq);
      if (!found) {
        std::optional<FeedbackRequest> feedback_request;
        found = rtp_packet.GetExtension<TransportSequenceNumberV2>(
                &transport_seq, &feedback_request);
      }
      
      if (found) {
        transport_seq_opt = transport_seq;
      }
    }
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

