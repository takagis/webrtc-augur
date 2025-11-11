#include "modules/remote_bitrate_estimator/e2e_latency_registry.h"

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
  }
}

}  // namespace webrtc


