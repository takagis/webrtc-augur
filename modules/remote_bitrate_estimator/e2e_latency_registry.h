// Copyright Augur
#ifndef MODULES_REMOTE_BITRATE_ESTIMATOR_E2E_LATENCY_REGISTRY_H_
#define MODULES_REMOTE_BITRATE_ESTIMATOR_E2E_LATENCY_REGISTRY_H_

#include <functional>
#include <utility>

#include "api/units/timestamp.h"
#include "rtc_base/synchronization/mutex.h"

namespace webrtc {

// A lightweight global registry to bridge capture/render timestamps from the
// video decoding pipeline to the RemoteEstimatorProxy without introducing
// tight coupling between subsystems.
class E2ELatencyRegistry {
 public:
  using CaptureCb = std::function<void(uint32_t rtp_timestamp, Timestamp)>;
  using RenderCb = std::function<void(uint32_t rtp_timestamp, Timestamp)>;

  static E2ELatencyRegistry& Instance();

  void SetCallbacks(CaptureCb capture_cb, RenderCb render_cb);
  void ClearCallbacks();

  void ReportCapture(uint32_t rtp_timestamp, Timestamp capture_time);
  void ReportRender(uint32_t rtp_timestamp, Timestamp render_time);

 private:
  E2ELatencyRegistry() = default;
  ~E2ELatencyRegistry() = default;
  E2ELatencyRegistry(const E2ELatencyRegistry&) = delete;
  E2ELatencyRegistry& operator=(const E2ELatencyRegistry&) = delete;

  mutable Mutex mutex_;
  CaptureCb capture_cb_ RTC_GUARDED_BY(mutex_);
  RenderCb render_cb_ RTC_GUARDED_BY(mutex_);
};

}  // namespace webrtc

#endif  // MODULES_REMOTE_BITRATE_ESTIMATOR_E2E_LATENCY_REGISTRY_H_


