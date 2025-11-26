#include "modules/remote_bitrate_estimator/e2e_latency_registry.h"

#include "rtc_base/logging.h"

namespace webrtc {

E2ELatencyRegistry& E2ELatencyRegistry::Instance() {
  // Intentionally leak to avoid exit-time destructor (complies with
  // -Wexit-time-destructors policy).
  static E2ELatencyRegistry* instance = new E2ELatencyRegistry();
  return *instance;
}

void E2ELatencyRegistry::SetCallbacks(CaptureCb capture_cb, RenderCb render_cb) {
  MutexLock lock(&mutex_);
  capture_cb_ = std::move(capture_cb);
  render_cb_ = std::move(render_cb);
}

void E2ELatencyRegistry::ClearCallbacks() {
  MutexLock lock(&mutex_);
  capture_cb_ = nullptr;
  render_cb_ = nullptr;
}

void E2ELatencyRegistry::ReportCapture(uint32_t rtp_timestamp,
                                       Timestamp capture_time) {
  CaptureCb cb_copy;
  {
    MutexLock lock(&mutex_);
    cb_copy = capture_cb_;
  }
  if (cb_copy) {
    cb_copy(rtp_timestamp, capture_time);
  } else {
    // CRITICAL FIX: Log when capture callback is not set
    // This helps diagnose why capture times are not being recorded
    static int missing_capture_callback_counter = 0;
    if (++missing_capture_callback_counter <= 10 || missing_capture_callback_counter % 100 == 0) {
      RTC_LOG(LS_WARNING) << "[Augur-Fix] Capture callback not set in E2ELatencyRegistry::ReportCapture"
                         << ", rtp_timestamp=" << rtp_timestamp
                         << ", capture_time_ms=" << (capture_time.IsFinite() ? capture_time.ms() : -1)
                         << ", count=" << missing_capture_callback_counter;
    }
  }
}

void E2ELatencyRegistry::ReportRender(uint32_t rtp_timestamp,
                                      Timestamp render_time) {
  RenderCb cb_copy;
  {
    MutexLock lock(&mutex_);
    cb_copy = render_cb_;
  }
  if (cb_copy) {
    cb_copy(rtp_timestamp, render_time);
  } else {
    // CRITICAL FIX: Log when render callback is not set
    // This helps diagnose why render times are not being recorded
    static int missing_render_callback_counter = 0;
    if (++missing_render_callback_counter <= 10 || missing_render_callback_counter % 100 == 0) {
      RTC_LOG(LS_WARNING) << "[Augur-Fix] Render callback not set in E2ELatencyRegistry::ReportRender"
                         << ", rtp_timestamp=" << rtp_timestamp
                         << ", render_time_ms=" << (render_time.IsFinite() ? render_time.ms() : -1)
                         << ", count=" << missing_render_callback_counter;
    }
  }
}

}  // namespace webrtc


