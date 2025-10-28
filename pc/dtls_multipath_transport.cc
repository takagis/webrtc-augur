/*
 *  Copyright 2025 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include "pc/dtls_multipath_transport.h"

#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "api/dtls_transport_interface.h"
#include "api/field_trials_view.h"
#include "p2p/base/packet_transport_internal.h"
#include "p2p/dtls/dtls_transport_internal.h"
#include "pc/multipath_rtp_transport.h"
#include "rtc_base/buffer.h"
#include "rtc_base/checks.h"
#include "rtc_base/logging.h"
#include "rtc_base/ssl_stream_adapter.h"

namespace webrtc {

DtlsMultipathTransport::DtlsMultipathTransport(
    bool rtcp_mux_enabled,
    const FieldTrialsView& field_trials)
    : MultipathRtpTransport(rtcp_mux_enabled, field_trials) {
  RTC_LOG(LS_INFO) << "[Converge-DTLS-Multipath] Created";
}

DtlsMultipathTransport::~DtlsMultipathTransport() {
  RTC_LOG(LS_INFO) << "[Converge-DTLS-Multipath] Destroyed, had "
                   << dtls_paths_.size() << " DTLS paths";
}

bool DtlsMultipathTransport::RegisterPathWithDtls(
    uint8_t path_id,
    DtlsTransportInternal* dtls_transport) {
  if (!dtls_transport) {
    RTC_LOG(LS_ERROR) << "[Converge-DTLS-Multipath] Cannot register null DTLS transport "
                      << "for path " << static_cast<int>(path_id);
    return false;
  }

  // Check if path already exists
  auto it = dtls_paths_.find(path_id);
  if (it != dtls_paths_.end()) {
    RTC_LOG(LS_WARNING) << "[Converge-DTLS-Multipath] Path "
                        << static_cast<int>(path_id)
                        << " already has DTLS transport, replacing";

    // If SRTP was active and we're resetting, reset SRTP params
    if (IsSrtpActive() && active_reset_srtp_params_) {
      ResetParams();
    }
  }

  // Register the DTLS transport in our map
  DtlsPathInfo& path_info = dtls_paths_[path_id];
  path_info.dtls_transport = dtls_transport;
  path_info.srtp_setup_completed = false;

  // Register the underlying packet transport with the base class
  if (!RegisterPath(path_id, dtls_transport)) {
    RTC_LOG(LS_ERROR) << "[Converge-DTLS-Multipath] Failed to register path "
                      << static_cast<int>(path_id)
                      << " with MultipathRtpTransport";
    dtls_paths_.erase(path_id);
    return false;
  }

  // Setup callback for DTLS state changes
  dtls_transport->SubscribeDtlsTransportState(
      [this, path_id](DtlsTransportInternal* transport,
                      DtlsTransportState state) {
        OnDtlsState(path_id, transport, state);
      });

  RTC_LOG(LS_INFO) << "[Converge-DTLS-Multipath] Registered DTLS path "
                   << static_cast<int>(path_id);

  // If DTLS is already connected, setup SRTP immediately
  if (DtlsHandshakeCompleted(path_id)) {
    SetupDtlsSrtpForPath(path_id);
  }

  return true;
}

bool DtlsMultipathTransport::UnregisterPathWithDtls(uint8_t path_id) {
  auto it = dtls_paths_.find(path_id);
  if (it == dtls_paths_.end()) {
    RTC_LOG(LS_WARNING) << "[Converge-DTLS-Multipath] Path "
                        << static_cast<int>(path_id)
                        << " not registered";
    return false;
  }

  // Unregister from base class
  UnregisterPath(path_id);

  // Remove from our DTLS map
  dtls_paths_.erase(it);

  RTC_LOG(LS_INFO) << "[Converge-DTLS-Multipath] Unregistered DTLS path "
                   << static_cast<int>(path_id);

  return true;
}

void DtlsMultipathTransport::UpdateSendEncryptedHeaderExtensionIds(
    const std::vector<int>& send_extension_ids) {
  if (send_extension_ids_ == send_extension_ids) {
    return;
  }
  send_extension_ids_.emplace(send_extension_ids);

  // If DTLS handshake is already completed for any path, re-setup SRTP
  for (const auto& pair : dtls_paths_) {
    uint8_t path_id = pair.first;
    if (DtlsHandshakeCompleted(path_id)) {
      SetupDtlsSrtpForPath(path_id);
    }
  }
}

void DtlsMultipathTransport::UpdateRecvEncryptedHeaderExtensionIds(
    const std::vector<int>& recv_extension_ids) {
  if (recv_extension_ids_ == recv_extension_ids) {
    return;
  }
  recv_extension_ids_.emplace(recv_extension_ids);

  // If DTLS handshake is already completed for any path, re-setup SRTP
  for (const auto& pair : dtls_paths_) {
    uint8_t path_id = pair.first;
    if (DtlsHandshakeCompleted(path_id)) {
      SetupDtlsSrtpForPath(path_id);
    }
  }
}

void DtlsMultipathTransport::SetOnDtlsStateChange(
    std::function<void(void)> callback) {
  on_dtls_state_change_ = std::move(callback);
}

void DtlsMultipathTransport::OnDtlsState(uint8_t path_id,
                                         DtlsTransportInternal* dtls_transport,
                                         DtlsTransportState state) {
  RTC_LOG(LS_INFO) << "[Converge-DTLS-Multipath] Path "
                   << static_cast<int>(path_id) << " DTLS state changed to "
                   << static_cast<int>(state);

  // If DTLS handshake just completed, setup SRTP
  if (state == DtlsTransportState::kConnected) {
    SetupDtlsSrtpForPath(path_id);
  }

  // Notify listeners of state change
  if (on_dtls_state_change_) {
    on_dtls_state_change_();
  }
}

void DtlsMultipathTransport::SetupDtlsSrtpForPath(uint8_t path_id) {
  auto it = dtls_paths_.find(path_id);
  if (it == dtls_paths_.end()) {
    RTC_LOG(LS_ERROR) << "[Converge-DTLS-Multipath] Cannot setup SRTP for unknown path "
                      << static_cast<int>(path_id);
    return;
  }

  DtlsPathInfo& path_info = it->second;
  DtlsTransportInternal* dtls_transport = path_info.dtls_transport;

  if (!dtls_transport) {
    RTC_LOG(LS_ERROR) << "[Converge-DTLS-Multipath] DTLS transport is null for path "
                      << static_cast<int>(path_id);
    return;
  }

  if (!DtlsHandshakeCompleted(path_id)) {
    RTC_LOG(LS_WARNING) << "[Converge-DTLS-Multipath] DTLS handshake not completed for path "
                        << static_cast<int>(path_id);
    return;
  }

  int selected_crypto_suite;
  rtc::ZeroOnFreeBuffer<uint8_t> send_key;
  rtc::ZeroOnFreeBuffer<uint8_t> recv_key;

  if (!ExtractParams(dtls_transport, &selected_crypto_suite, &send_key,
                     &recv_key)) {
    RTC_LOG(LS_ERROR) << "[Converge-DTLS-Multipath] Failed to extract SRTP params for path "
                      << static_cast<int>(path_id);
    return;
  }

  std::vector<int> send_extension_ids =
      send_extension_ids_.value_or(std::vector<int>());
  std::vector<int> recv_extension_ids =
      recv_extension_ids_.value_or(std::vector<int>());

  // Setup RTP SRTP parameters
  // Note: For multipath, we use the same SRTP session for all paths
  // (shared crypto context), so we only need to set it up once
  if (!path_info.srtp_setup_completed) {
    if (SetRtpParams(selected_crypto_suite, send_key, send_extension_ids,
                     selected_crypto_suite, recv_key, recv_extension_ids)) {
      path_info.srtp_setup_completed = true;
      RTC_LOG(LS_INFO) << "[Converge-DTLS-Multipath] SRTP setup completed for path "
                       << static_cast<int>(path_id);
    } else {
      RTC_LOG(LS_ERROR) << "[Converge-DTLS-Multipath] Failed to setup SRTP for path "
                        << static_cast<int>(path_id);
    }
  }
}

bool DtlsMultipathTransport::IsDtlsConnected(uint8_t path_id) {
  auto it = dtls_paths_.find(path_id);
  if (it == dtls_paths_.end() || !it->second.dtls_transport) {
    return false;
  }
  return it->second.dtls_transport->dtls_state() == DtlsTransportState::kConnected;
}

bool DtlsMultipathTransport::DtlsHandshakeCompleted(uint8_t path_id) {
  auto it = dtls_paths_.find(path_id);
  if (it == dtls_paths_.end() || !it->second.dtls_transport) {
    return false;
  }
  return it->second.dtls_transport->dtls_state() ==
         DtlsTransportState::kConnected;
}

bool DtlsMultipathTransport::ExtractParams(
    DtlsTransportInternal* dtls_transport,
    int* selected_crypto_suite,
    rtc::ZeroOnFreeBuffer<uint8_t>* send_key,
    rtc::ZeroOnFreeBuffer<uint8_t>* recv_key) {
  RTC_DCHECK(dtls_transport);

  if (!dtls_transport || !dtls_transport->IsDtlsActive()) {
    return false;
  }

  if (!dtls_transport->GetSrtpCryptoSuite(selected_crypto_suite)) {
    RTC_LOG(LS_ERROR) << "[Converge-DTLS-Multipath] No DTLS-SRTP selected crypto suite";
    return false;
  }

  RTC_LOG(LS_INFO) << "[Converge-DTLS-Multipath] Extracting keys from transport: "
                   << dtls_transport->transport_name();

  int key_len;
  int salt_len;
  if (!GetSrtpKeyAndSaltLengths((*selected_crypto_suite), &key_len,
                                &salt_len)) {
    RTC_LOG(LS_ERROR) << "[Converge-DTLS-Multipath] Unknown DTLS-SRTP crypto suite "
                      << selected_crypto_suite;
    return false;
  }

  // OK, we're now doing DTLS (RFC 5764)
  rtc::ZeroOnFreeBuffer<uint8_t> dtls_buffer(key_len * 2 + salt_len * 2);

  // RFC 5705 exporter using the RFC 5764 parameters
  if (!dtls_transport->ExportSrtpKeyingMaterial(dtls_buffer)) {
    RTC_LOG(LS_ERROR) << "[Converge-DTLS-Multipath] DTLS-SRTP key export failed";
    RTC_DCHECK_NOTREACHED();  // This should never happen
    return false;
  }

  // Sync up the keys with the DTLS-SRTP interface
  // https://datatracker.ietf.org/doc/html/rfc5764#section-4.2
  // The keying material is in the format:
  // client_write_key|server_write_key|client_write_salt|server_write_salt
  rtc::ZeroOnFreeBuffer<uint8_t> client_write_key(&dtls_buffer[0], key_len,
                                                  key_len + salt_len);
  rtc::ZeroOnFreeBuffer<uint8_t> server_write_key(&dtls_buffer[key_len],
                                                  key_len, key_len + salt_len);
  client_write_key.AppendData(&dtls_buffer[key_len + key_len], salt_len);
  server_write_key.AppendData(&dtls_buffer[key_len + key_len + salt_len],
                              salt_len);

  SSLRole role;
  if (!dtls_transport->GetDtlsRole(&role)) {
    RTC_LOG(LS_WARNING) << "[Converge-DTLS-Multipath] Failed to get the DTLS role.";
    return false;
  }

  if (role == SSL_SERVER) {
    *send_key = std::move(server_write_key);
    *recv_key = std::move(client_write_key);
  } else {
    *send_key = std::move(client_write_key);
    *recv_key = std::move(server_write_key);
  }
  return true;
}

}  // namespace webrtc

