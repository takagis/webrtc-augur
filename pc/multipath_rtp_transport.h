/*
 *  Copyright 2025 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#ifndef PC_MULTIPATH_RTP_TRANSPORT_H_
#define PC_MULTIPATH_RTP_TRANSPORT_H_

#include <cstdint>
#include <map>
#include <memory>

#include "api/field_trials_view.h"
#include "call/multipath_gcc_coordinator.h"
#include "call/multipath_manager.h"
#include "modules/rtp_rtcp/include/rtp_header_extension_map.h"
#include "modules/rtp_rtcp/source/rtp_header_extensions.h"
#include "modules/rtp_rtcp/source/rtp_packet_received.h"
#include "p2p/base/packet_transport_internal.h"
#include "pc/srtp_transport.h"
#include "rtc_base/copy_on_write_buffer.h"

namespace webrtc {

// MultipathRtpTransport extends SrtpTransport to support multipath transmission.
// It routes RTP packets to different physical network paths based on the PathID
// in the MultiPath RTP extension.
//
// Usage:
//   auto transport = std::make_unique<MultipathRtpTransport>(...);
//   transport->RegisterPath(0, wifi_packet_transport);
//   transport->RegisterPath(1, cellular_packet_transport);
//   // Packets with PathID=0 will be sent via WiFi
//   // Packets with PathID=1 will be sent via Cellular
class MultipathRtpTransport : public SrtpTransport {
 public:
  MultipathRtpTransport(bool rtcp_mux_enabled,
                        const FieldTrialsView& field_trials);
  ~MultipathRtpTransport() override;

  MultipathRtpTransport(const MultipathRtpTransport&) = delete;
  MultipathRtpTransport& operator=(const MultipathRtpTransport&) = delete;

  // Override SendRtpPacket to route packets based on PathID
  bool SendRtpPacket(rtc::CopyOnWriteBuffer* packet,
                     const rtc::PacketOptions& options,
                     int flags) override;

  // Register a packet transport for a specific path
  // path_id: The path identifier (0-255)
  // transport: The underlying packet transport (not owned)
  // Returns true if registration successful
  bool RegisterPath(uint8_t path_id, PacketTransportInternal* transport);

  // Unregister a packet transport for a specific path
  // Returns true if the path was registered and removed
  bool UnregisterPath(uint8_t path_id);

  // Set the multipath manager for statistics reporting
  void SetMultipathManager(MultipathManager* manager);

  // Set the multipath GCC coordinator for transport_seq mapping
  void SetMultipathGccCoordinator(MultipathGccCoordinator* coordinator);

  // Get the number of registered paths
  size_t GetPathCount() const { return path_transports_.size(); }

 private:
  // Extract PathID from RTP packet
  // Returns 0 (default path) if extraction fails or extension not present
  uint8_t ExtractPathId(const rtc::CopyOnWriteBuffer& packet);

  // Get the transport for a given path ID
  // Returns nullptr if path not registered
  PacketTransportInternal* GetTransportForPath(uint8_t path_id);

  // Map of PathID to PacketTransportInternal
  // PacketTransportInternal is not owned by this class
  std::map<uint8_t, PacketTransportInternal*> path_transports_;

  // Default transport (PathID=0), fallback if no specific path found
  PacketTransportInternal* default_transport_ = nullptr;

  // Multipath manager for statistics (not owned)
  MultipathManager* multipath_manager_ = nullptr;

  // Multipath GCC coordinator for transport_seq mapping (not owned)
  MultipathGccCoordinator* multipath_gcc_coordinator_ = nullptr;

  // RTP header extension map for parsing MultiPath extension
  RtpHeaderExtensionMap header_extension_map_;
};

}  // namespace webrtc

#endif  // PC_MULTIPATH_RTP_TRANSPORT_H_

