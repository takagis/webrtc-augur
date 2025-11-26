/*
 *  Copyright (c) 2012 The WebRTC project authors. All Rights Reserved.
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include "modules/video_coding/generic_decoder.h"

#include <stddef.h>

#include <algorithm>
#include <cmath>
#include <iterator>
#include <utility>
#include <chrono>

#include "absl/algorithm/container.h"
#include "absl/types/optional.h"
#include "api/video/video_timing.h"
#include "api/video_codecs/video_decoder.h"
#include "modules/include/module_common_types_public.h"
#include "modules/video_coding/include/video_error_codes.h"
#include "rtc_base/checks.h"
#include "rtc_base/logging.h"
#include "rtc_base/string_encode.h"
#include "rtc_base/trace_event.h"
#include "system_wrappers/include/clock.h"
#include "system_wrappers/include/metrics.h"
#include "modules/remote_bitrate_estimator/e2e_latency_registry.h"
#include "system_wrappers/include/ntp_time.h"

namespace webrtc {

namespace {

constexpr size_t kDecoderFrameMemoryLength = 10;

// Helper function to get real Unix timestamp in milliseconds (from 1970-01-01)
inline int64_t GetUnixTimeMs() {
  auto now = std::chrono::system_clock::now();
  auto duration = now.time_since_epoch();
  return std::chrono::duration_cast<std::chrono::milliseconds>(duration).count();
}

}

VCMDecodedFrameCallback::VCMDecodedFrameCallback(
    VCMTiming* timing,
    Clock* clock,
    const FieldTrialsView& field_trials)
    : _clock(clock), _timing(timing) {
  // CRITICAL: Initialize ntp_offset_ with current NTP and Unix time difference
  // Use system API to get real Unix timestamp (from 1970-01-01), not Clock::CurrentTime()
  // which may return time from a different epoch (e.g., system boot time)
  constexpr int64_t kNtpToUnixOffsetMs = 2208988800LL * 1000;  // NTP epoch (1900) to Unix epoch (1970)
  int64_t current_ntp_ms = _clock->CurrentNtpInMilliseconds();
  
  // Get real Unix timestamp using system API
  int64_t current_unix_ms = GetUnixTimeMs();
  
  int64_t current_ntp_unix_ms = current_ntp_ms - kNtpToUnixOffsetMs;  // Convert NTP to Unix
  int64_t initial_offset = current_ntp_unix_ms - current_unix_ms;
  
  // Validate initial offset - if it's extremely large, it's likely incorrect
  // This can happen if NTP clock and local clock are not synchronized
  constexpr int64_t kMaxReasonableOffsetMs = 3600000;  // 1 hour
  if (std::abs(initial_offset) > kMaxReasonableOffsetMs) {
    RTC_LOG(LS_WARNING) << "[Augur-ClockSync] Initial ntp_offset_ is too large (likely incorrect):"
                       << " initial_offset=" << initial_offset
                       << ", current_ntp_ms=" << current_ntp_ms
                       << ", current_unix_ms=" << current_unix_ms
                       << " (NTP clock and local clock may not be synchronized)"
                       << " - Will rely on ACT extension or RTCP SR for correct offset";
    // Set to 0 as a safe default - will be updated when ACT or RTCP SR provides correct value
    ntp_offset_ = 0;
  } else {
    ntp_offset_ = initial_offset;
    RTC_LOG(LS_INFO) << "[Augur-ClockSync] Initialized ntp_offset_=" << ntp_offset_
                     << " (current_ntp_ms=" << current_ntp_ms
                     << ", current_unix_ms=" << current_unix_ms << ")";
  }
}

VCMDecodedFrameCallback::~VCMDecodedFrameCallback() {}

void VCMDecodedFrameCallback::SetUserReceiveCallback(
    VCMReceiveCallback* receiveCallback) {
  RTC_DCHECK(construction_thread_.IsCurrent());
  RTC_DCHECK((!_receiveCallback && receiveCallback) ||
             (_receiveCallback && !receiveCallback));
  _receiveCallback = receiveCallback;
}

VCMReceiveCallback* VCMDecodedFrameCallback::UserReceiveCallback() {
  // Called on the decode thread via VCMCodecDataBase::GetDecoder.
  // The callback must always have been set before this happens.
  RTC_DCHECK(_receiveCallback);
  return _receiveCallback;
}

void VCMDecodedFrameCallback::SetCaptureTimeCallback(CaptureTimeCallback cb) {
  MutexLock lock(&lock_);
  capture_time_cb_ = std::move(cb);
}

void VCMDecodedFrameCallback::SetRenderTimeCallback(RenderTimeCallback cb) {
  MutexLock lock(&lock_);
  render_time_cb_ = std::move(cb);
}

int32_t VCMDecodedFrameCallback::Decoded(VideoFrame& decodedImage) {
  // This function may be called on the decode TaskQueue, but may also be called
  // on an OS provided queue such as on iOS (see e.g. b/153465112).
  return Decoded(decodedImage, -1);
}

int32_t VCMDecodedFrameCallback::Decoded(VideoFrame& decodedImage,
                                         int64_t decode_time_ms) {
  Decoded(decodedImage,
          decode_time_ms >= 0 ? absl::optional<int32_t>(decode_time_ms)
                              : absl::nullopt,
          absl::nullopt);
  return WEBRTC_VIDEO_CODEC_OK;
}

std::pair<absl::optional<FrameInfo>, size_t>
VCMDecodedFrameCallback::FindFrameInfo(uint32_t rtp_timestamp) {
  absl::optional<FrameInfo> frame_info;

  auto it = absl::c_find_if(frame_infos_, [rtp_timestamp](const auto& entry) {
    return entry.rtp_timestamp == rtp_timestamp ||
           IsNewerTimestamp(entry.rtp_timestamp, rtp_timestamp);
  });
  size_t dropped_frames = std::distance(frame_infos_.begin(), it);

  if (it != frame_infos_.end() && it->rtp_timestamp == rtp_timestamp) {
    // Frame was found and should also be removed from the queue.
    frame_info = std::move(*it);
    ++it;
  }

  frame_infos_.erase(frame_infos_.begin(), it);
  return std::make_pair(std::move(frame_info), dropped_frames);
}

void VCMDecodedFrameCallback::Decoded(VideoFrame& decodedImage,
                                      absl::optional<int32_t> decode_time_ms,
                                      absl::optional<uint8_t> qp) {
  RTC_DCHECK(_receiveCallback) << "Callback must not be null at this point";
  TRACE_EVENT_INSTANT1("webrtc", "VCMDecodedFrameCallback::Decoded",
                       "timestamp", decodedImage.rtp_timestamp());
  // TODO(holmer): We should improve this so that we can handle multiple
  // callbacks from one call to Decode().
  absl::optional<FrameInfo> frame_info;
  int timestamp_map_size = 0;
  int dropped_frames = 0;
  uint32_t decoded_rtp_timestamp = decodedImage.rtp_timestamp();
  {
    MutexLock lock(&lock_);
    std::tie(frame_info, dropped_frames) =
        FindFrameInfo(decoded_rtp_timestamp);
    timestamp_map_size = frame_infos_.size();
  }
  
  // Debug: Log FindFrameInfo results (always log first 20, then on mismatch or every 100 calls)
  static int find_frame_info_log_counter = 0;
  bool should_log = false;
  bool is_mismatch = false;
  
  if (frame_info) {
    is_mismatch = (frame_info->rtp_timestamp != decoded_rtp_timestamp);
    should_log = (++find_frame_info_log_counter <= 20 || is_mismatch || find_frame_info_log_counter % 100 == 0);
    
    if (should_log) {
      if (is_mismatch) {
        RTC_LOG(LS_WARNING) << "[Augur-Debug] FindFrameInfo timestamp mismatch:"
                            << " decodedImage.rtp_timestamp()=" << decoded_rtp_timestamp
                            << ", frame_info->rtp_timestamp=" << frame_info->rtp_timestamp
                            << ", diff=" << static_cast<int64_t>(decoded_rtp_timestamp) - static_cast<int64_t>(frame_info->rtp_timestamp)
                            << ", log_count=" << find_frame_info_log_counter;
      } else {
        RTC_LOG(LS_INFO) << "[Augur-Debug] FindFrameInfo: timestamp match"
                         << ", rtp_timestamp=" << decoded_rtp_timestamp
                         << ", frame_info_rtp_ts=" << frame_info->rtp_timestamp
                         << ", log_count=" << find_frame_info_log_counter;
      }
    }
  } else {
    // frame_info not found
    should_log = (++find_frame_info_log_counter <= 20 || find_frame_info_log_counter % 100 == 0);
    if (should_log) {
      RTC_LOG(LS_WARNING) << "[Augur-Debug] FindFrameInfo: frame not found"
                          << ", decodedImage.rtp_timestamp()=" << decoded_rtp_timestamp
                          << ", log_count=" << find_frame_info_log_counter;
    }
  }
  if (dropped_frames > 0) {
    _receiveCallback->OnDroppedFrames(dropped_frames);
  }

  // CRITICAL FIX: Even if frame_info is null (frame dropped), we should still
  // report render time using decodedImage.rtp_timestamp() to ensure D2D delay
  // can be calculated. Previously, if frame_info was null, ReportRender was
  // never called, causing render_map_size to be much smaller than capture_map_size.
  if (!frame_info) {
    RTC_LOG(LS_WARNING) << "Too many frames backed up in the decoder, dropping "
                           "frame with timestamp "
                        << decodedImage.rtp_timestamp();
    
    // Still report render time even if frame_info is null, using decodedImage.rtp_timestamp()
    // This ensures D2D delay can be calculated even when frame_info is missing
    uint32_t render_rtp_timestamp = decodedImage.rtp_timestamp();
    
    // Use the same local clock domain as for capture_time (Clock::CurrentTime).
    // This keeps capture/render in a unified time base for D2D calculation.
    int64_t render_time_local_ms = _clock->CurrentTime().ms();
    Timestamp render_time_unix = Timestamp::Millis(render_time_local_ms);
    
    {
      MutexLock lock(&lock_);
      if (render_time_cb_) {
        render_time_cb_(render_rtp_timestamp, render_time_unix);
      }
    }
    
    static int report_render_null_frame_counter = 0;
    if (++report_render_null_frame_counter <= 10 || report_render_null_frame_counter % 50 == 0) {
      RTC_LOG(LS_WARNING) << "[Augur-Debug] Reporting render time for null frame_info:"
                         << " rtp_timestamp=" << render_rtp_timestamp
                         << ", render_time_ms=" << render_time_local_ms
                         << " (local clock)"
                         << ", count=" << report_render_null_frame_counter;
    }
    
    E2ELatencyRegistry::Instance().ReportRender(render_rtp_timestamp, render_time_unix);
    return;
  }

  decodedImage.set_ntp_time_ms(frame_info->ntp_time_ms);
  decodedImage.set_packet_infos(frame_info->packet_infos);
  decodedImage.set_rotation(frame_info->rotation);
  VideoFrame::RenderParameters render_parameters = _timing->RenderParameters();
  if (render_parameters.max_composition_delay_in_frames) {
    // Subtract frames that are in flight.
    render_parameters.max_composition_delay_in_frames =
        std::max(0, *render_parameters.max_composition_delay_in_frames -
                        timestamp_map_size);
  }
  decodedImage.set_render_parameters(render_parameters);

  RTC_DCHECK(frame_info->decode_start);
  const Timestamp now = _clock->CurrentTime();
  const TimeDelta decode_time = decode_time_ms
                                    ? TimeDelta::Millis(*decode_time_ms)
                                    : now - *frame_info->decode_start;
  _timing->StopDecodeTimer(decode_time, now);
  decodedImage.set_processing_time(
      {*frame_info->decode_start, *frame_info->decode_start + decode_time});

  // Report timing information.
  TimingFrameInfo timing_frame_info;
  
  // Augur: Debug capture time calculation
  int64_t ntp_time_ms = decodedImage.ntp_time_ms();
  bool ntp_time_valid = (ntp_time_ms > 0);
  
  // CRITICAL DIAGNOSTIC: Log clock synchronization status
  static int clock_sync_log_counter = 0;
  bool should_log_clock_sync = (++clock_sync_log_counter <= 20 || clock_sync_log_counter % 100 == 0);
  if (should_log_clock_sync) {
    constexpr int64_t kNtpToUnixOffsetMs = 2208988800LL * 1000;
    int64_t current_ntp_ms = _clock->CurrentNtpInMilliseconds();
    int64_t current_unix_ms = GetUnixTimeMs();  // Real Unix timestamp
    int64_t current_ntp_unix_ms = current_ntp_ms - kNtpToUnixOffsetMs;
    int64_t calculated_offset = current_ntp_unix_ms - current_unix_ms;
    int64_t offset_diff = std::abs(calculated_offset - ntp_offset_);
    
    RTC_LOG(LS_INFO) << "[Augur-ClockSync] Clock sync status:"
                     << " rtp_timestamp=" << decodedImage.rtp_timestamp()
                     << ", ntp_time_ms=" << ntp_time_ms
                     << ", ntp_time_valid=" << (ntp_time_valid ? "yes" : "no")
                     << ", ntp_offset_=" << ntp_offset_
                     << ", calculated_offset=" << calculated_offset
                     << ", offset_diff=" << offset_diff
                     << " (if offset_diff is large, ntp_offset_ may be incorrect)"
                     << ", log_count=" << clock_sync_log_counter;
  }
  
  // CRITICAL: Check if ACT extension is available in packet_infos
  bool has_act_in_packet_infos = false;
  if (!frame_info->packet_infos.empty()) {
    for (const RtpPacketInfo& packet_info : frame_info->packet_infos) {
      if (packet_info.absolute_capture_time().has_value()) {
        has_act_in_packet_infos = true;
        break;
      }
    }
  }
  
  RTC_LOG(LS_INFO) << "[Augur] Decoded frame: rtp_timestamp=" 
                   << decodedImage.rtp_timestamp()
                   << ", ntp_time_ms=" << ntp_time_ms
                   << ", ntp_offset_=" << ntp_offset_
                   << ", has_act_in_packet_infos=" << (has_act_in_packet_infos ? "yes" : "no")
                   << ", packet_infos_size=" << frame_info->packet_infos.size()
                   << ", timing.flags=" << static_cast<int>(frame_info->timing.flags)
                   << ", timing_valid=" << (frame_info->timing.flags != VideoSendTiming::kInvalid);
  
  // Calculate capture_time_ms (needed for both E2E reporting and timing_frame_info)
  // Use RTCP+NTP estimator as the primary source for capture time.
  // decodedImage.ntp_time_ms() is derived from RemoteNtpTimeEstimator in
  // RtpVideoStreamReceiver2 and represents the frame's capture time in the
  // receiver's NTP clock domain. To convert this to the local clock domain
  // used by _clock->CurrentTime(), we take the current local time and adjust
  // it by the NTP-domain difference between capture and "now".
  int64_t capture_time_ms = 0;
  bool timing_valid = (frame_info->timing.flags != VideoSendTiming::kInvalid);
  // ntp_time_valid already defined above

  if (ntp_time_valid) {
    // Map capture NTP time to local clock time.
    int64_t now_local_ms = _clock->CurrentTime().ms();
    int64_t now_ntp_ms = _clock->CurrentNtpInMilliseconds();
    capture_time_ms = now_local_ms + (ntp_time_ms - now_ntp_ms);

    static int ntp_capture_log_counter = 0;
    if (++ntp_capture_log_counter <= 20 || ntp_capture_log_counter % 100 == 0) {
      RTC_LOG(LS_INFO) << "[Augur-NTP] Capture time from ntp_time_ms: rtp_timestamp="
                       << decodedImage.rtp_timestamp()
                       << ", ntp_time_ms=" << ntp_time_ms
                       << ", now_ntp_ms=" << now_ntp_ms
                       << ", now_local_ms=" << now_local_ms
                       << ", capture_time_ms=" << capture_time_ms
                       << ", log_count=" << ntp_capture_log_counter;
    }
  } else {
    // Fallback: if NTP-based capture time is unavailable (e.g., estimator not
    // trained yet), use current local time. This will only affect early frames
    // and still keeps capture/render in the same clock domain.
    capture_time_ms = _clock->CurrentTime().ms();

    static int fallback_capture_log_counter = 0;
    if (++fallback_capture_log_counter <= 20 || fallback_capture_log_counter % 100 == 0) {
      RTC_LOG(LS_INFO) << "[Augur-NTP] Using fallback local capture_time_ms (no valid ntp_time_ms):"
                       << " rtp_timestamp=" << decodedImage.rtp_timestamp()
                       << ", capture_time_ms=" << capture_time_ms
                       << ", ntp_time_ms=" << ntp_time_ms
                       << ", log_count=" << fallback_capture_log_counter;
    }
  }
  
  if (!timing_valid) {
    RTC_LOG(LS_INFO) << "[Augur] Timing invalid (timing.flags=" 
                     << static_cast<int>(frame_info->timing.flags) 
                     << "), but will still use ntp_time for capture_time if valid";
  }
  
  // Always report capture_time in the local clock domain so that downstream
  // D2D calculations (capture->render) use a single consistent time base.
  bool has_valid_capture_time = (capture_time_ms != 0);
  
  // CRITICAL DIAGNOSTIC: Log capture time calculation status
  static int capture_time_diagnostic_counter = 0;
  if (++capture_time_diagnostic_counter <= 20 || capture_time_diagnostic_counter % 100 == 0) {
    RTC_LOG(LS_INFO) << "[Augur-NTP] Capture time calculation (RTCP+NTP based):"
                     << " rtp_timestamp=" << decodedImage.rtp_timestamp()
                     << ", capture_time_ms=" << capture_time_ms
                     << ", ntp_time_ms=" << ntp_time_ms
                     << ", count=" << capture_time_diagnostic_counter;
  }
  
  if (has_valid_capture_time && capture_time_ms != 0) {
    // CRITICAL: Always use decodedImage.rtp_timestamp() for capture time to ensure
    // consistency with render time. Previously we used frame_info->rtp_timestamp when
    // available, but this caused mismatches when frame_info was null for render time.
    // Using decodedImage.rtp_timestamp() ensures both capture and render use the same
    // RTP timestamp source, even when frame_info is null.
    uint32_t capture_rtp_timestamp = decodedImage.rtp_timestamp();
    
    // Debug: Log if frame_info->rtp_timestamp differs from decodedImage.rtp_timestamp()
    // This helps diagnose RTP timestamp mismatches, but we always use decodedImage.rtp_timestamp()
    // to ensure consistency
    if (frame_info && frame_info->rtp_timestamp != decodedImage.rtp_timestamp()) {
      static int capture_timestamp_mismatch_counter = 0;
      if (++capture_timestamp_mismatch_counter <= 10 || capture_timestamp_mismatch_counter % 50 == 0) {
        RTC_LOG(LS_WARNING) << "[Augur-Debug] RTP timestamp mismatch in ReportCapture (using decodedImage):"
                            << " decodedImage.rtp_timestamp()=" << decodedImage.rtp_timestamp()
                            << ", frame_info->rtp_timestamp=" << frame_info->rtp_timestamp
                            << ", diff=" << static_cast<int64_t>(decodedImage.rtp_timestamp()) - static_cast<int64_t>(frame_info->rtp_timestamp)
                            << ", count=" << capture_timestamp_mismatch_counter;
      }
    }
    
    // Augur: report capture_time if callback is installed.
    {
      MutexLock lock(&lock_);
      if (capture_time_cb_) {
        capture_time_cb_(capture_rtp_timestamp,
                         Timestamp::Millis(capture_time_ms));
      }
    }
    // Also report via global registry to decouple wiring if callbacks aren't set.
    static int report_capture_log_counter = 0;
    if (++report_capture_log_counter <= 20 || report_capture_log_counter % 100 == 0) {
      RTC_LOG(LS_INFO) << "[Augur-NTP] Reporting capture time: rtp_timestamp=" 
                       << capture_rtp_timestamp
                       << ", capture_time_ms=" << capture_time_ms
                       << ", frame_info_rtp_ts=" << (frame_info ? frame_info->rtp_timestamp : 0)
                       << ", decodedImage_rtp_ts=" << decodedImage.rtp_timestamp()
                       << ", count=" << report_capture_log_counter << ")";
    }
      E2ELatencyRegistry::Instance().ReportCapture(
        capture_rtp_timestamp, Timestamp::Millis(capture_time_ms));
    } else {
    // SIMPLIFIED: This should not happen in simplified mode (has_valid_capture_time is always true)
    // But keep this for safety
    static int skip_capture_counter = 0;
    if (++skip_capture_counter <= 10 || skip_capture_counter % 100 == 0) {
      RTC_LOG(LS_WARNING) << "[Augur-Simplified] Skipping capture time report (unexpected):"
                         << " capture_time_ms=" << capture_time_ms
                         << ", count=" << skip_capture_counter;
    }
    if (capture_time_ms == 0) {
      RTC_LOG(LS_INFO) << "[Augur] Skipping capture time report: capture_time_ms is 0"
                       << ", ntp_time_valid=" << (ntp_time_valid ? "yes" : "no");
    }
    }
    
    // Convert remote timestamps to local time from ntp timestamps.
  // This should be done if timing is valid, regardless of ntp_time validity
  if (timing_valid) {
    frame_info->timing.encode_start_ms -= ntp_offset_;
    frame_info->timing.encode_finish_ms -= ntp_offset_;
    frame_info->timing.packetization_finish_ms -= ntp_offset_;
    frame_info->timing.pacer_exit_ms -= ntp_offset_;
    frame_info->timing.network_timestamp_ms -= ntp_offset_;
    frame_info->timing.network2_timestamp_ms -= ntp_offset_;

    int64_t sender_delta_ms = 0;
    if (decodedImage.ntp_time_ms() < 0) {
      // Sender clock is not estimated yet. Make sure that sender times are all
      // negative to indicate that. Yet they still should be relatively correct.
      sender_delta_ms =
          std::max({capture_time_ms, frame_info->timing.encode_start_ms,
                    frame_info->timing.encode_finish_ms,
                    frame_info->timing.packetization_finish_ms,
                    frame_info->timing.pacer_exit_ms,
                    frame_info->timing.network_timestamp_ms,
                    frame_info->timing.network2_timestamp_ms}) +
          1;
    }

    timing_frame_info.capture_time_ms = capture_time_ms - sender_delta_ms;
    timing_frame_info.encode_start_ms =
        frame_info->timing.encode_start_ms - sender_delta_ms;
    timing_frame_info.encode_finish_ms =
        frame_info->timing.encode_finish_ms - sender_delta_ms;
    timing_frame_info.packetization_finish_ms =
        frame_info->timing.packetization_finish_ms - sender_delta_ms;
    timing_frame_info.pacer_exit_ms =
        frame_info->timing.pacer_exit_ms - sender_delta_ms;
    timing_frame_info.network_timestamp_ms =
        frame_info->timing.network_timestamp_ms - sender_delta_ms;
    timing_frame_info.network2_timestamp_ms =
        frame_info->timing.network2_timestamp_ms - sender_delta_ms;
    RTC_HISTOGRAM_COUNTS_1000(
        "WebRTC.Video.GenericDecoder.CaptureToEncodeDelay",
        timing_frame_info.encode_start_ms - timing_frame_info.capture_time_ms);
    RTC_HISTOGRAM_COUNTS_1000(
        "WebRTC.Video.GenericDecoder.EncodeDelay",
        timing_frame_info.encode_finish_ms - timing_frame_info.encode_start_ms);
    RTC_HISTOGRAM_COUNTS_1000(
        "WebRTC.Video.GenericDecoder.PacerAndPacketizationDelay",
        timing_frame_info.pacer_exit_ms - timing_frame_info.encode_finish_ms);
  }

  timing_frame_info.flags = frame_info->timing.flags;
  timing_frame_info.decode_start_ms = frame_info->decode_start->ms();
  timing_frame_info.decode_finish_ms = now.ms();
  timing_frame_info.render_time_ms =
      frame_info->render_time ? frame_info->render_time->ms() : -1;
  timing_frame_info.rtp_timestamp = decodedImage.rtp_timestamp();
  timing_frame_info.receive_start_ms = frame_info->timing.receive_start_ms;
  timing_frame_info.receive_finish_ms = frame_info->timing.receive_finish_ms;
  RTC_HISTOGRAM_COUNTS_1000(
      "WebRTC.Video.GenericDecoder.PacketReceiveDelay",
      timing_frame_info.receive_finish_ms - timing_frame_info.receive_start_ms);
  RTC_HISTOGRAM_COUNTS_1000(
      "WebRTC.Video.GenericDecoder.JitterBufferDelay",
      timing_frame_info.decode_start_ms - timing_frame_info.receive_finish_ms);
  RTC_HISTOGRAM_COUNTS_1000(
      "WebRTC.Video.GenericDecoder.DecodeDelay",
      timing_frame_info.decode_finish_ms - timing_frame_info.decode_start_ms);
  _timing->SetTimingFrameInfo(timing_frame_info);

  decodedImage.set_timestamp_us(
      frame_info->render_time ? frame_info->render_time->us() : -1);
  _receiveCallback->FrameToRender(decodedImage, qp, decode_time,
                                  frame_info->content_type,
                                  frame_info->frame_type);
  // Augur: report render_time if callback is installed (use current time).
  // CRITICAL: Always use decodedImage.rtp_timestamp() for render time to ensure
  // consistency with capture time. Previously we used frame_info->rtp_timestamp when
  // available, but this caused mismatches. Using decodedImage.rtp_timestamp() ensures
  // both capture and render use the same RTP timestamp source.
  uint32_t render_rtp_timestamp = decodedImage.rtp_timestamp();
  
  // Debug: Log if frame_info->rtp_timestamp differs from decodedImage.rtp_timestamp()
  // This helps diagnose RTP timestamp mismatches, but we always use decodedImage.rtp_timestamp()
  // to ensure consistency
  if (frame_info && frame_info->rtp_timestamp != decodedImage.rtp_timestamp()) {
    static int render_timestamp_mismatch_counter = 0;
    if (++render_timestamp_mismatch_counter <= 10 || render_timestamp_mismatch_counter % 50 == 0) {
      RTC_LOG(LS_WARNING) << "[Augur-Debug] RTP timestamp mismatch in ReportRender (using decodedImage):"
                          << " decodedImage.rtp_timestamp()=" << decodedImage.rtp_timestamp()
                          << ", frame_info->rtp_timestamp=" << frame_info->rtp_timestamp
                          << ", diff=" << static_cast<int64_t>(decodedImage.rtp_timestamp()) - static_cast<int64_t>(frame_info->rtp_timestamp)
                          << ", count=" << render_timestamp_mismatch_counter;
    }
  }
  
  // Use the same local clock domain as for capture_time (Clock::CurrentTime).
  // This keeps capture/render in a unified time base for D2D calculation.
  int64_t render_time_local_ms = _clock->CurrentTime().ms();
  Timestamp render_time_unix = Timestamp::Millis(render_time_local_ms);

  {
    MutexLock lock(&lock_);
    if (render_time_cb_) {
      render_time_cb_(render_rtp_timestamp, render_time_unix);
    }
  }
  // Augur: Log D2D and key receive-side stage delays for diagnostics (throttled).
  static int d2d_stage_log_counter = 0;
  bool should_log_d2d_stage =
      (++d2d_stage_log_counter <= 20 || d2d_stage_log_counter % 100 == 0);
  if (should_log_d2d_stage) {
    // Total D2D in local clock domain (capture -> actual render).
    int64_t d2d_ms = -1;
    if (capture_time_ms != 0) {
      d2d_ms = render_time_local_ms - capture_time_ms;
    }

    // Decode time (decoder in -> decoder out).
    int64_t decode_ms = -1;
    if (timing_frame_info.decode_start_ms != 0 &&
        timing_frame_info.decode_finish_ms != 0) {
      decode_ms = timing_frame_info.decode_finish_ms -
                  timing_frame_info.decode_start_ms;
    }

    // Jitter buffer time (last packet received -> decode start).
    int64_t jitter_ms = -1;
    if (timing_frame_info.receive_finish_ms != 0 &&
        timing_frame_info.decode_start_ms != 0) {
      jitter_ms = timing_frame_info.decode_start_ms -
                  timing_frame_info.receive_finish_ms;
    }

    RTC_LOG(LS_INFO) << "[Augur-D2D-Stage] rtp_timestamp="
                     << render_rtp_timestamp
                     << ", d2d_ms=" << d2d_ms
                     << ", decode_ms=" << decode_ms
                     << ", jitter_ms=" << jitter_ms
                     << ", log_count=" << d2d_stage_log_counter;
  }
  // Also report via global registry.
  // Report render time (current time when frame is decoded)
  // Debug: Always log first 20 calls, then every 100 calls
  static int report_render_log_counter = 0;
  bool should_log_render = (++report_render_log_counter <= 20 || report_render_log_counter % 100 == 0);
  if (should_log_render) {
  RTC_LOG(LS_INFO) << "[Augur-NTP] Reporting render time: rtp_timestamp=" 
                     << render_rtp_timestamp
                     << ", render_time_ms=" << render_time_local_ms
                     << " (local clock, was " << now.ms() << " from _clock->CurrentTime())"
                     << ", frame_info_rtp_ts=" << (frame_info ? frame_info->rtp_timestamp : 0)
                     << ", decodedImage_rtp_ts=" << decodedImage.rtp_timestamp()
                     << ", log_count=" << report_render_log_counter;
  }
  
  E2ELatencyRegistry::Instance().ReportRender(render_rtp_timestamp, render_time_unix);
}

void VCMDecodedFrameCallback::OnDecoderInfoChanged(
    const VideoDecoder::DecoderInfo& decoder_info) {
  _receiveCallback->OnDecoderInfoChanged(decoder_info);
}

void VCMDecodedFrameCallback::Map(FrameInfo frameInfo) {
  int dropped_frames = 0;
  {
    MutexLock lock(&lock_);
    int initial_size = frame_infos_.size();
    if (initial_size == kDecoderFrameMemoryLength) {
      frame_infos_.pop_front();
      dropped_frames = 1;
    }
    frame_infos_.push_back(std::move(frameInfo));
    // If no frame is dropped, the new size should be `initial_size` + 1
  }
  if (dropped_frames > 0) {
    _receiveCallback->OnDroppedFrames(dropped_frames);
  }
}

void VCMDecodedFrameCallback::ClearTimestampMap() {
  int dropped_frames = 0;
  {
    MutexLock lock(&lock_);
    dropped_frames = frame_infos_.size();
    frame_infos_.clear();
  }
  if (dropped_frames > 0) {
    _receiveCallback->OnDroppedFrames(dropped_frames);
  }
}

VCMGenericDecoder::VCMGenericDecoder(VideoDecoder* decoder)
    : _callback(NULL),
      decoder_(decoder),
      _last_keyframe_content_type(VideoContentType::UNSPECIFIED) {
  RTC_DCHECK(decoder_);
}

VCMGenericDecoder::~VCMGenericDecoder() {
  decoder_->Release();
}

bool VCMGenericDecoder::Configure(const VideoDecoder::Settings& settings) {
  TRACE_EVENT0("webrtc", "VCMGenericDecoder::Configure");

  bool ok = decoder_->Configure(settings);
  decoder_info_ = decoder_->GetDecoderInfo();
  RTC_LOG(LS_INFO) << "Decoder implementation: " << decoder_info_.ToString();
  if (_callback) {
    _callback->OnDecoderInfoChanged(decoder_info_);
  }
  return ok;
}

int32_t VCMGenericDecoder::Decode(const EncodedFrame& frame, Timestamp now) {
  return Decode(frame, now, frame.RenderTimeMs());
}

int32_t VCMGenericDecoder::Decode(const VCMEncodedFrame& frame, Timestamp now) {
  return Decode(frame, now, frame.RenderTimeMs());
}

int32_t VCMGenericDecoder::Decode(const EncodedImage& frame,
                                  Timestamp now,
                                  int64_t render_time_ms) {
  TRACE_EVENT1("webrtc", "VCMGenericDecoder::Decode", "timestamp",
               frame.RtpTimestamp());
  FrameInfo frame_info;
  frame_info.rtp_timestamp = frame.RtpTimestamp();
  frame_info.decode_start = now;
  frame_info.render_time =
      render_time_ms >= 0
          ? absl::make_optional(Timestamp::Millis(render_time_ms))
          : absl::nullopt;
  frame_info.rotation = frame.rotation();
  frame_info.timing = frame.video_timing();
  frame_info.ntp_time_ms = frame.ntp_time_ms_;
  frame_info.packet_infos = frame.PacketInfos();

  // Set correctly only for key frames. Thus, use latest key frame
  // content type. If the corresponding key frame was lost, decode will fail
  // and content type will be ignored.
  if (frame.FrameType() == VideoFrameType::kVideoFrameKey) {
    frame_info.content_type = frame.contentType();
    _last_keyframe_content_type = frame.contentType();
  } else {
    frame_info.content_type = _last_keyframe_content_type;
  }
  frame_info.frame_type = frame.FrameType();
  _callback->Map(std::move(frame_info));

  int32_t ret = decoder_->Decode(frame, render_time_ms);
  VideoDecoder::DecoderInfo decoder_info = decoder_->GetDecoderInfo();
  if (decoder_info != decoder_info_) {
    RTC_LOG(LS_INFO) << "Changed decoder implementation to: "
                     << decoder_info.ToString();
    decoder_info_ = decoder_info;
    if (decoder_info.implementation_name.empty()) {
      decoder_info.implementation_name = "unknown";
    }
    _callback->OnDecoderInfoChanged(std::move(decoder_info));
  }
  if (ret < WEBRTC_VIDEO_CODEC_OK || ret == WEBRTC_VIDEO_CODEC_NO_OUTPUT) {
    _callback->ClearTimestampMap();
  }
  return ret;
}

int32_t VCMGenericDecoder::RegisterDecodeCompleteCallback(
    VCMDecodedFrameCallback* callback) {
  _callback = callback;
  int32_t ret = decoder_->RegisterDecodeCompleteCallback(callback);
  if (callback && !decoder_info_.implementation_name.empty()) {
    callback->OnDecoderInfoChanged(decoder_info_);
  }
  return ret;
}

}  // namespace webrtc
