/*
 *  Copyright 2025 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#ifndef PC_DTLS_MULTIPATH_TRANSPORT_H_
#define PC_DTLS_MULTIPATH_TRANSPORT_H_

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <vector>

#include "api/dtls_transport_interface.h"
#include "api/field_trials_view.h"
#include "p2p/base/packet_transport_internal.h"
#include "p2p/dtls/dtls_transport_internal.h"
#include "pc/multipath_rtp_transport.h"
#include "rtc_base/buffer.h"

namespace webrtc {

// DtlsMultipathTransport extends MultipathRtpTransport with DTLS support.
// It manages multiple DTLS transports (one per path) and sets up SRTP
// parameters after each DTLS handshake completes.
//
// Inheritance hierarchy:
//   RtpTransport -> SrtpTransport -> MultipathRtpTransport -> DtlsMultipathTransport
//
// This allows us to have:
// - Multipath routing (from MultipathRtpTransport)
// - SRTP encryption (from SrtpTransport)
// - DTLS key negotiation (from this class)
class DtlsMultipathTransport : public MultipathRtpTransport {
 public:
  explicit DtlsMultipathTransport(bool rtcp_mux_enabled,
                                   const FieldTrialsView& field_trials);
  ~DtlsMultipathTransport() override;

  // Register a path with its corresponding DTLS transport.
  // This will:
  // 1. Register the path in the base MultipathRtpTransport
  // 2. Monitor the DTLS handshake for this path
  // 3. Setup SRTP parameters when DTLS handshake completes
  bool RegisterPathWithDtls(uint8_t path_id,
                            DtlsTransportInternal* dtls_transport);

  // Unregister a path and its DTLS transport
  bool UnregisterPathWithDtls(uint8_t path_id);

  // Set the header extension ids that should be encrypted.
  // Converge: Override SrtpTransport virtual methods
  void UpdateSendEncryptedHeaderExtensionIds(
      const std::vector<int>& send_extension_ids) override;

  void UpdateRecvEncryptedHeaderExtensionIds(
      const std::vector<int>& recv_extension_ids) override;

  void SetOnDtlsStateChange(std::function<void(void)> callback);

  // If `active_reset_srtp_params_` is set to be true, the SRTP parameters will
  // be reset whenever the DtlsTransports are reset.
  // Converge: Override SrtpTransport::SetActiveResetSrtpParams
  void SetActiveResetSrtpParams(bool active_reset_srtp_params) override {
    active_reset_srtp_params_ = active_reset_srtp_params;
  }

  // Converge: Enable external auth (compatible with DtlsSrtpTransport)
  void EnableExternalAuth() {
    // Delegate to SrtpTransport base class
    SrtpTransport::EnableExternalAuth();
  }

 private:
  struct DtlsPathInfo {
    DtlsTransportInternal* dtls_transport = nullptr;
    bool srtp_setup_completed = false;
  };

  // Called when a DTLS transport changes state
  void OnDtlsState(uint8_t path_id,
                   DtlsTransportInternal* dtls_transport,
                   DtlsTransportState state);

  // Setup SRTP for a specific path after DTLS handshake completes
  void SetupDtlsSrtpForPath(uint8_t path_id);

  // Check if DTLS is connected for a given path
  bool IsDtlsConnected(uint8_t path_id);

  // Check if DTLS handshake is completed for a given path
  bool DtlsHandshakeCompleted(uint8_t path_id);

  // Extract SRTP parameters from DTLS transport
  bool ExtractParams(DtlsTransportInternal* dtls_transport,
                     int* selected_crypto_suite,
                     rtc::ZeroOnFreeBuffer<uint8_t>* send_key,
                     rtc::ZeroOnFreeBuffer<uint8_t>* recv_key);

  // Map from path_id to DTLS transport info
  std::map<uint8_t, DtlsPathInfo> dtls_paths_;

  // Extension IDs to encrypt
  std::optional<std::vector<int>> send_extension_ids_;
  std::optional<std::vector<int>> recv_extension_ids_;

  // Callback for DTLS state changes
  std::function<void(void)> on_dtls_state_change_;

  // Whether to reset SRTP params when DTLS transport changes
  bool active_reset_srtp_params_ = false;

  DtlsMultipathTransport(const DtlsMultipathTransport&) = delete;
  DtlsMultipathTransport& operator=(const DtlsMultipathTransport&) = delete;
};

}  // namespace webrtc

#endif  // PC_DTLS_MULTIPATH_TRANSPORT_H_

