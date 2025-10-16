/*
 * Augur receiver-side FPS estimator + stall detection + ACK batching.
 */

#ifndef CALL_AUGUR_RECEIVER_H_
#define CALL_AUGUR_RECEIVER_H_

#include <stdint.h>

#include <algorithm>
#include <deque>

#include "api/task_queue/task_queue_base.h"
#include "api/units/time_delta.h"
#include "call/augur_ack.h"

namespace webrtc {

struct AugurFpsConfig {
  int window_ms = 1000;  // sliding window for fps estimate
  int fps_min = 5;
  int fps_max = 60;
  double stall_alpha = 1.0;  // threshold = alpha * (1000/fps)
};

class AugurReceiver {
 public:
  AugurReceiver(TaskQueueBase* worker_queue,
                AugurAckBatcher* batcher,
                AugurFpsConfig fps_cfg)
      : worker_queue_(worker_queue), batcher_(batcher), fps_cfg_(fps_cfg) {}

  void OnFrameRendered(uint32_t frame_id, int64_t render_ts_ms) {
    RTC_DCHECK_RUN_ON(worker_queue_);
    // Maintain render timestamps window
    times_.push_back(render_ts_ms);
    TrimWindow(render_ts_ms);

    // Estimate fps
    const int64_t window_start = render_ts_ms - fps_cfg_.window_ms;
    size_t count = 0;
    for (int64_t t : times_) {
      if (t >= window_start) ++count;
    }
    double window_s = std::max(1.0, fps_cfg_.window_ms / 1000.0);
    double fps_est = std::clamp(count / window_s, static_cast<double>(fps_cfg_.fps_min), static_cast<double>(fps_cfg_.fps_max));
    const double ideal_ms = 1000.0 / fps_est;

    // Stall detection
    bool stall = false;
    int64_t stall_ts = -1;
    if (last_ts_ms_.has_value()) {
      int64_t dt = render_ts_ms - *last_ts_ms_;
      if (dt > static_cast<int64_t>(fps_cfg_.stall_alpha * ideal_ms)) {
        stall = true;
        stall_ts = render_ts_ms;  // consistent choice
      }
    }
    last_ts_ms_ = render_ts_ms;

    // Enqueue ACK record
    AugurAckRecord rec{frame_id, render_ts_ms, stall, stall_ts};
    batcher_->Add(rec);
  }

 private:
  void TrimWindow(int64_t now_ms) {
    const int64_t cutoff = now_ms - fps_cfg_.window_ms;
    while (!times_.empty() && times_.front() < cutoff) times_.pop_front();
  }

  SequenceChecker worker_checker_;
  TaskQueueBase* const worker_queue_;
  AugurAckBatcher* const batcher_;
  const AugurFpsConfig fps_cfg_;
  absl::optional<int64_t> last_ts_ms_;
  std::deque<int64_t> times_;
};

}  // namespace webrtc

#endif  // CALL_AUGUR_RECEIVER_H_


