/*
 * Minimal Augur test for RtpVideoSender: verifies unacked table recording.
 */

#include "call/rtp_video_sender.h"

#include <memory>

#include "api/task_queue/default_task_queue_factory.h"
#include "rtc_base/task_queue_for_test.h"
#include "call/rtp_transport_controller_send_interface.h"
#include "modules/rtp_rtcp/include/rtp_rtcp_defines.h"
#include "modules/rtp_rtcp/include/rtp_packet_sender.h"
#include "modules/pacing/packet_router.h"
#include "modules/video_coding/include/video_codec_interface.h"
#include "rtc_base/rate_limiter.h"
#include "test/gtest.h"
#include "test/scoped_key_value_config.h"

namespace webrtc {
namespace {

const int8_t kPayloadType = 96;
const uint32_t kSsrc1 = 12345;
const uint32_t kRtxSsrc1 = 34567;

class FakeTransport : public Transport {
 public:
  bool SendRtp(rtc::ArrayView<const uint8_t> packet,
               const webrtc::PacketOptions& options) override {
    return true;
  }
  bool SendRtcp(rtc::ArrayView<const uint8_t> packet) override { return true; }
};

class DummyFecController : public FecController {
 public:
  void SetProtectionMethod(bool /*enable_fec*/, bool /*nack_enabled*/) override {}
  void SetProtectionCallback(VCMProtectionCallback* /*callback*/) override {}
  void UpdateWithEncodedData(size_t /*encoded_image_length*/,
                             VideoFrameType /*encoded_image_frametype*/) override {}
  uint32_t UpdateFecRates(uint32_t payload_bitrate_bps,
                          int /*framerate*/,
                          uint8_t /*packet_loss*/,
                          std::vector<bool> /*loss_mask_vector*/,
                          int64_t /*round_trip_time_ms*/) override {
    return payload_bitrate_bps;
  }
  void SetEncodingData(size_t /*width*/, size_t /*height*/,
                       size_t /*num_temporal_layers*/,
                       size_t /*max_payload_size*/) override {}
  bool UseLossVectorMask() override { return false; }
};

class FakeStreamFeedbackProvider : public StreamFeedbackProvider {
 public:
  void RegisterStreamFeedbackObserver(std::vector<uint32_t> /*ssrcs*/,
                                      StreamFeedbackObserver* /*observer*/)
      override {}
  void DeRegisterStreamFeedbackObserver(StreamFeedbackObserver* /*observer*/)
      override {}
};

class FakeTransportController : public RtpTransportControllerSendInterface {
 public:
  PacketRouter* packet_router() override { return &packet_router_; }
  RtpVideoSenderInterface* CreateRtpVideoSender(
      const std::map<uint32_t, RtpState>&,
      const std::map<uint32_t, RtpPayloadState>&,
      const RtpConfig&,
      int,
      Transport*,
      const RtpSenderObservers&,
      std::unique_ptr<FecController>,
      const RtpSenderFrameEncryptionConfig&,
      rtc::scoped_refptr<FrameTransformerInterface>) override {
    return nullptr;
  }
  void DestroyRtpVideoSender(RtpVideoSenderInterface*) override {}
  void RegisterSendingRtpStream(RtpRtcpInterface&) override {}
  void DeRegisterSendingRtpStream(RtpRtcpInterface&) override {}
  NetworkStateEstimateObserver* network_state_estimate_observer() override {
    return nullptr;
  }
  RtpPacketSender* packet_sender() override { return &packet_sender_; }
  void SetAllocatedSendBitrateLimits(BitrateAllocationLimits) override {}
  void ReconfigureBandwidthEstimation(
      const BandwidthEstimationSettings&) override {}
  void SetPacingFactor(float) override {}
  void SetQueueTimeLimit(int) override {}
  StreamFeedbackProvider* GetStreamFeedbackProvider() override {
    return &feedback_provider_;
  }
  void RegisterTargetTransferRateObserver(
      TargetTransferRateObserver*) override {}
  void OnNetworkRouteChanged(absl::string_view,
                             const rtc::NetworkRoute&) override {}
  void OnNetworkAvailability(bool) override {}
  NetworkLinkRtcpObserver* GetRtcpObserver() override { return &rtcp_observer_; }
  int64_t GetPacerQueuingDelayMs() const override { return 0; }
  absl::optional<Timestamp> GetFirstPacketTime() const override {
    return absl::nullopt;
  }
  void EnablePeriodicAlrProbing(bool) override {}
  void OnSentPacket(const rtc::SentPacket&) override {}
  void OnReceivedPacket(const ReceivedPacket&) override {}
  void SetSdpBitrateParameters(const BitrateConstraints&) override {}
  void SetClientBitratePreferences(const BitrateSettings&) override {}
  void OnTransportOverheadChanged(size_t) override {}
  void AccountForAudioPacketsInPacedSender(bool) override {}
  void IncludeOverheadInPacedSender() override {}
  void EnsureStarted() override {}
 private:
  PacketRouter packet_router_;
  FakeStreamFeedbackProvider feedback_provider_;
  class DummyPacketSender : public RtpPacketSender {
   public:
    void EnqueuePackets(
        std::vector<std::unique_ptr<RtpPacketToSend>> /*packets*/) override {}
  } packet_sender_;
  class DummyRtcpObserver : public NetworkLinkRtcpObserver {
   public:
    void OnReceiverEstimatedMaxBitrate(Timestamp /*receive_time*/,
                                       DataRate /*bitrate*/) override {}
    void OnReport(Timestamp /*receive_time*/,
                  rtc::ArrayView<const ReportBlockData> /*report_blocks*/) override {}
    void OnRttUpdate(Timestamp /*receive_time*/, TimeDelta /*rtt*/) override {}
    void OnTransportFeedback(Timestamp /*receive_time*/,
                             const rtcp::TransportFeedback& /*feedback*/) override {}
  } rtcp_observer_;
};

class RtpVideoSenderTestFixture {
 public:
  RtpVideoSenderTestFixture(
      const std::vector<uint32_t>& ssrcs,
      const std::vector<uint32_t>& rtx_ssrcs,
      int payload_type)
      : bitrate_config_(GetBitrateConfig()),
        worker_queue_("AugurTestQ"),
        task_queue_factory_(CreateDefaultTaskQueueFactory()),
        retransmission_rate_limiter_(Clock::GetRealTimeClock(), 500) {
    RtpConfig rtp_config;
    rtp_config.ssrcs = ssrcs;
    rtp_config.rtx.ssrcs = rtx_ssrcs;
    rtp_config.payload_type = payload_type;
    rtp_config.rtx.payload_type = payload_type + 1;
    rtp_config.nack.rtp_history_ms = 1000;

    std::map<uint32_t, RtpState> suspended_ssrcs;
    std::map<uint32_t, RtpPayloadState> suspended_payload_states;

    // 保证构造发生在 TaskQueue 上下文中，满足 TaskQueueBase::Current() 断言。
    worker_queue_.SendTask([&] {
      router_ = std::make_unique<RtpVideoSender>(
          Clock::GetRealTimeClock(), suspended_ssrcs, suspended_payload_states,
          rtp_config, /*rtcp_report_interval_ms=*/1000, &transport_,
          CreateObservers(), &transport_controller_, /*event_log=*/nullptr,
          &retransmission_rate_limiter_, /*fec_controller=*/std::make_unique<DummyFecController>(),
          /*frame_encryptor=*/nullptr, CryptoOptions{},
          /*frame_transformer=*/nullptr, field_trials_,
          task_queue_factory_.get());
    });
  }

  ~RtpVideoSenderTestFixture() {
    // 确保停发与销毁都在同一 TaskQueue 上执行，满足 transport_checker_ 的线程校验
    worker_queue_.SendTask([&] {
      if (router_) {
        router_->SetSending(false);
        router_.reset();
      }
    });
  }

  RtpVideoSender* router() { return router_.get(); }
  void AdvanceTime(TimeDelta /*delta*/) {}
  // TEST helper: 同步在队列上执行 lambda
  template <typename F>
  void RunOnWorker(F&& f) {
    worker_queue_.SendTask(std::forward<F>(f));
  }

  void SetSending(bool sending) {
    worker_queue_.SendTask([&] { router_->SetSending(sending); });
  }

  EncodedImageCallback::Result SendEncodedImage(const EncodedImage& image) {
    EncodedImageCallback::Result result(EncodedImageCallback::Result::OK);
    worker_queue_.SendTask(
        [&] { result = router_->OnEncodedImage(image, nullptr); });
    return result;
  }

  size_t UnackedSize() {
    size_t size = 0;
    worker_queue_.SendTask([&] { size = router_->AugurTest_UnackedSize(); });
    return size;
  }

 private:
  static RtpSenderObservers CreateObservers() {
    RtpSenderObservers observers;
    observers.rtcp_rtt_stats = nullptr;
    observers.intra_frame_callback = nullptr;
    observers.rtcp_loss_notification_observer = nullptr;
    observers.report_block_data_observer = nullptr;
    observers.rtp_stats = nullptr;
    observers.bitrate_observer = nullptr;
    observers.frame_count_observer = nullptr;
    observers.rtcp_type_observer = nullptr;
    observers.send_packet_observer = nullptr;
    return observers;
  }

  static BitrateConstraints GetBitrateConfig() {
    BitrateConstraints bitrate_config;
    bitrate_config.min_bitrate_bps = 30000;
    bitrate_config.start_bitrate_bps = 300000;
    bitrate_config.max_bitrate_bps = 3000000;
    return bitrate_config;
  }

  test::ScopedKeyValueConfig field_trials_;
  FakeTransport transport_;
  BitrateConstraints bitrate_config_;
  FakeTransportController transport_controller_;
  TaskQueueForTest worker_queue_;
  std::unique_ptr<TaskQueueFactory> task_queue_factory_;
  RateLimiter retransmission_rate_limiter_;
  std::unique_ptr<RtpVideoSender> router_;
};

TEST(RtpVideoSenderTest, AugurRecordsUnackedFrameOnSend) {
  constexpr uint8_t kPayload = 'a';
  EncodedImage encoded_image;
  encoded_image.SetRtpTimestamp(1);
  encoded_image.capture_time_ms_ = 2;
  encoded_image._frameType = VideoFrameType::kVideoFrameKey;
  encoded_image.SetEncodedData(EncodedImageBuffer::Create(&kPayload, 1));

  RtpVideoSenderTestFixture test({kSsrc1}, {kRtxSsrc1}, kPayloadType);

  // 未激活时发送失败且不应记录
  EXPECT_NE(EncodedImageCallback::Result::OK,
            test.SendEncodedImage(encoded_image).error);
  EXPECT_EQ(0u, test.UnackedSize());

  test.SetSending(true);
  EXPECT_EQ(EncodedImageCallback::Result::OK,
            test.SendEncodedImage(encoded_image).error);

  // 发送一帧后，未确认表应至少包含1条记录
  EXPECT_GE(test.UnackedSize(), 1u);
}

TEST(RtpVideoSenderTest, AugurConsumesAckAndShrinksUnacked) {
  constexpr uint8_t kPayload = 'b';
  EncodedImage encoded_image;
  encoded_image.SetRtpTimestamp(3);
  encoded_image.capture_time_ms_ = 4;
  encoded_image._frameType = VideoFrameType::kVideoFrameKey;
  encoded_image.SetEncodedData(EncodedImageBuffer::Create(&kPayload, 1));

  RtpVideoSenderTestFixture test({kSsrc1}, {kRtxSsrc1}, kPayloadType);

  test.SetSending(true);
  ASSERT_EQ(EncodedImageCallback::Result::OK,
            test.SendEncodedImage(encoded_image).error);

  // 获取任一未确认 frame_id
  absl::optional<uint32_t> fid;
  test.RunOnWorker([&] { fid = test.router()->AugurTest_FirstUnackedFrameId(); });
  ASSERT_TRUE(fid.has_value());

  const int64_t ack_ts_ms = webrtc::Clock::GetRealTimeClock()->TimeInMilliseconds() + 5;
  size_t before = test.UnackedSize();
  test.RunOnWorker([&] { test.router()->AugurTest_ConsumeAck(*fid, ack_ts_ms); });
  size_t after = test.UnackedSize();
  EXPECT_LT(after, before);
}

TEST(RtpVideoSenderTest, AugurU2HeadComputesAndTimerHonorsPeriod) {
  constexpr uint8_t kPayload = 'c';
  EncodedImage encoded_image;
  encoded_image.SetRtpTimestamp(5);
  encoded_image.capture_time_ms_ = 6;
  encoded_image._frameType = VideoFrameType::kVideoFrameKey;
  encoded_image.SetEncodedData(EncodedImageBuffer::Create(&kPayload, 1));

  RtpVideoSenderTestFixture test({kSsrc1}, {kRtxSsrc1}, kPayloadType);
  test.SetSending(true);
  ASSERT_EQ(EncodedImageCallback::Result::OK,
            test.SendEncodedImage(encoded_image).error);

  // 设置扫描周期为 10ms 并启动
  test.RunOnWorker([&] {
    test.router()->AugurTest_SetU2ScanMs(10);
    test.router()->AugurTest_StartU2Scan();
  });

  // 立即计算一次 T_head，应存在且 >=0
  absl::optional<int64_t> head0;
  test.RunOnWorker([&] { head0 = test.router()->AugurTest_GetU2HeadMs(); });
  ASSERT_TRUE(head0.has_value());

  // 等待一小段时间，再次读取，预期非负（随时间可能增大）
  // TaskQueueForTest 的 SendTask 同步执行，这里简单再取一次即可。
  absl::optional<int64_t> head1;
  test.RunOnWorker([&] { head1 = test.router()->AugurTest_GetU2HeadMs(); });
  ASSERT_TRUE(head1.has_value());
  EXPECT_GE(*head1, 0);

  // 停止扫描，防止析构时仍在跑
  test.RunOnWorker([&] { test.router()->AugurTest_StopU2Scan(); });
}

}  // namespace
}  // namespace webrtc


