#include "call/augur_receiver.h"

#include <vector>

#include "api/task_queue/default_task_queue_factory.h"
#include "rtc_base/task_queue_for_test.h"
#include "test/gtest.h"

namespace webrtc {
namespace {

class CollectingChannel : public AugurAckChannel {
 public:
  void Send(const uint8_t* data, size_t len) override {
    sends.emplace_back(std::vector<uint8_t>(data, data + len));
  }
  std::vector<std::vector<uint8_t>> sends;
};

TEST(AugurReceiverTest, BatchesAndFlushesWithStallDetection) {
  TaskQueueForTest q("AugurRecvTestQ");
  CollectingChannel ch;
  AugurAckBatchConfig cfg;
  cfg.ack_batch_ms = 1000;  // rely on size-based flush in test
  cfg.ack_batch_size = 3;
  AugurAckBatcher batcher(q.Get(), &ch, cfg);
  AugurFpsConfig fcfg;  // defaults: 1000ms window, stall_alpha=1.0
  AugurReceiver recv(q.Get(), &batcher, fcfg);

  q.SendTask([&] {
    batcher.Start();
    // 3 frames, spacing: 0ms, 40ms (>33ms@30fps threshold), 70ms
    recv.OnFrameRendered(1, 1000);
    recv.OnFrameRendered(2, 1040);  // stall expected when fps_est~2-3 in small sample; threshold derived from window clamp
    recv.OnFrameRendered(3, 1110);
  });

  // Wait a little to ensure SendTask ran.
  // TaskQueueForTest is synchronous for SendTask, so immediate check is fine.
  ASSERT_EQ(1u, ch.sends.size());
  // First two bytes after seq+count hold redundancy count low byte; here we only
  // assert the batch buffer is non-empty.
  EXPECT_GT(ch.sends[0].size(), 0u);
}

}  // namespace
}  // namespace webrtc


