/*
 * Augur DataChannel ACK bridge: parse ACK batches from a DC and
 * forward to RtpVideoSender for consumption.
 */
#ifndef CALL_AUGUR_ACK_DC_BRIDGE_H_
#define CALL_AUGUR_ACK_DC_BRIDGE_H_

#include <stddef.h>
#include <stdint.h>

#include <vector>

#include "api/task_queue/task_queue_base.h"
#include "call/rtp_video_sender.h"

namespace webrtc {

// Simple binary format: repeated items of (uint32_t frame_id, int64_t recv_ts_ms)
class AugurAckDcBridge {
 public:
  AugurAckDcBridge(TaskQueueBase* worker_queue, RtpVideoSender* sender)
      : worker_queue_(worker_queue), sender_(sender) {}

  // Feed raw payload from DataChannel. Safe to call from any thread;
  // work is marshalled onto sender's worker queue.
  void OnMessage(const uint8_t* data, size_t len) {
    if (!data || len < sizeof(uint32_t) + sizeof(int64_t)) return;
    // Copy out to avoid keeping pointer beyond callback lifetime.
    std::vector<uint8_t> buf(data, data + len);
    worker_queue_->PostTask([s = sender_, b = std::move(buf)]() {
      const uint8_t* p = b.data();
      size_t remain = b.size();
      while (remain >= sizeof(uint32_t) + sizeof(int64_t)) {
        uint32_t fid;
        int64_t ts;
        memcpy(&fid, p, sizeof(uint32_t));
        memcpy(&ts, p + sizeof(uint32_t), sizeof(int64_t));
        p += sizeof(uint32_t) + sizeof(int64_t);
        remain -= sizeof(uint32_t) + sizeof(int64_t);
        s->AugurTest_ConsumeAck(fid, ts);
      }
    });
  }

 private:
  TaskQueueBase* const worker_queue_;
  RtpVideoSender* const sender_;  // not owned; lives with call stack
};

}  // namespace webrtc

#endif  // CALL_AUGUR_ACK_DC_BRIDGE_H_


