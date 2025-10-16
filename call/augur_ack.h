/*
 * Augur ACK batching interface and minimal implementation.
 */

#ifndef CALL_AUGUR_ACK_H_
#define CALL_AUGUR_ACK_H_

#include <stdint.h>

#include <deque>
#include <string>
#include <utility>
#include <vector>

#include "absl/types/optional.h"
#include "api/sequence_checker.h"
#include "api/task_queue/task_queue_base.h"
#include "api/units/time_delta.h"
#include "api/units/timestamp.h"
#include "rtc_base/synchronization/mutex.h"
#include "rtc_base/task_utils/repeating_task.h"
#include "rtc_base/time_utils.h"

namespace webrtc {

struct AugurAckRecord {
  uint32_t frame_id;
  int64_t recv_ts_ms;
  bool stall_flag;
  int64_t stall_ts_ms;  // -1 if not stalled
};

struct AugurAckBatchConfig {
  int ack_batch_ms = 33;
  int ack_batch_size = 10;
  int redundancy_ms = 1000;  // include recent records up to this window
};

class AugurAckChannel {
 public:
  virtual ~AugurAckChannel() = default;
  virtual void Send(const uint8_t* data, size_t len) = 0;
};

// No-op channel for bring-up; logs only.
class AugurAckChannelNull : public AugurAckChannel {
 public:
  void Send(const uint8_t* /*data*/, size_t /*len*/) override {}
};

// Batches ACK records and periodically flushes via the channel.
class AugurAckBatcher {
 public:
  AugurAckBatcher(TaskQueueBase* worker_queue,
                  AugurAckChannel* channel,
                  AugurAckBatchConfig config)
      : worker_queue_(worker_queue),
        channel_(channel),
        config_(config) {}

  void Start() {
    RTC_DCHECK_RUN_ON(worker_queue_);
    if (timer_.has_value()) return;
    timer_ = RepeatingTaskHandle::Start(worker_queue_, [this] {
      FlushIfDue();
      return TimeDelta::Millis(config_.ack_batch_ms);
    });
  }

  void Stop() {
    RTC_DCHECK_RUN_ON(worker_queue_);
    if (timer_.has_value()) {
      timer_->Stop();
      timer_.reset();
    }
    FlushAll();
  }

  void Add(const AugurAckRecord& rec) {
    RTC_DCHECK_RUN_ON(worker_queue_);
    const int64_t now_ms = rtc::TimeMillis();
    pending_.push_back(rec);
    recent_.push_back({now_ms, rec});
    TrimRecent(now_ms);
    if (static_cast<int>(pending_.size()) >= config_.ack_batch_size) {
      Flush();
    }
  }

 private:
  void TrimRecent(int64_t now_ms) {
    const int64_t cutoff = now_ms - config_.redundancy_ms;
    while (!recent_.empty() && recent_.front().first < cutoff) {
      recent_.pop_front();
    }
  }

  void FlushIfDue() {
    RTC_DCHECK_RUN_ON(worker_queue_);
    if (!pending_.empty()) {
      Flush();
    }
  }

  void FlushAll() {
    RTC_DCHECK_RUN_ON(worker_queue_);
    if (!pending_.empty()) Flush();
  }

  // Serialize minimal binary: [seq(uint32)][count(uint16)] then entries of
  // [frame_id(uint32)][recv_ts(int64)][stall(u8)][stall_ts(int64)]. Followed by
  // redundancy window with same layout.
  void Flush() {
    RTC_DCHECK_RUN_ON(worker_queue_);
    // Build buffer
    std::vector<uint8_t> buf;
    auto write_u32 = [&](uint32_t v) {
      for (int i = 0; i < 4; ++i) buf.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFF));
    };
    auto write_u16 = [&](uint16_t v) {
      buf.push_back(static_cast<uint8_t>(v & 0xFF));
      buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    };
    auto write_u8 = [&](uint8_t v) { buf.push_back(v); };
    auto write_i64 = [&](int64_t v) {
      uint64_t u = static_cast<uint64_t>(v);
      for (int i = 0; i < 8; ++i) buf.push_back(static_cast<uint8_t>((u >> (i * 8)) & 0xFF));
    };

    write_u32(++batch_seq_);
    write_u16(static_cast<uint16_t>(pending_.size()));
    for (const auto& r : pending_) {
      write_u32(r.frame_id);
      write_i64(r.recv_ts_ms);
      write_u8(r.stall_flag ? 1 : 0);
      write_i64(r.stall_ts_ms);
    }
    // Redundancy window
    write_u16(static_cast<uint16_t>(recent_.size()));
    for (const auto& item : recent_) {
      const auto& r = item.second;
      write_u32(r.frame_id);
      write_i64(r.recv_ts_ms);
      write_u8(r.stall_flag ? 1 : 0);
      write_i64(r.stall_ts_ms);
    }

    if (channel_) channel_->Send(buf.data(), buf.size());
    pending_.clear();
  }

  SequenceChecker worker_checker_;
  TaskQueueBase* const worker_queue_;
  AugurAckChannel* const channel_;
  const AugurAckBatchConfig config_;
  absl::optional<RepeatingTaskHandle> timer_;
  uint32_t batch_seq_ = 0;
  std::vector<AugurAckRecord> pending_;
  std::deque<std::pair<int64_t, AugurAckRecord>> recent_;
};

}  // namespace webrtc

#endif  // CALL_AUGUR_ACK_H_


