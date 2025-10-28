#include "call/multipath_gcc_coordinator.h"

#include "call/multipath_manager.h"
#include "rtc_base/logging.h"

namespace webrtc {

MultipathGccCoordinator::MultipathGccCoordinator(
    const Environment& env,
    MultipathManager* multipath_manager)
    : env_(env), multipath_manager_(multipath_manager) {
  RTC_LOG(LS_INFO) << "[Converge-GCC] MultipathGccCoordinator created";
}

MultipathGccCoordinator::~MultipathGccCoordinator() {
  gcc_instances_.clear();
  RTC_LOG(LS_INFO) << "[Converge-GCC] MultipathGccCoordinator destroyed";
}

void MultipathGccCoordinator::AddPath(uint8_t path_id) {
  if (gcc_instances_.count(path_id) > 0) {
    RTC_LOG(LS_WARNING) << "[Converge-GCC] Path " << static_cast<int>(path_id)
                        << " already has GCC instance";
    return;
  }
  
  GccInstance instance;
  instance.controller = std::make_unique<GoogCcNetworkController>(
      CreateDefaultConfig(), CreateDefaultGoogCcConfig());
  instance.current_rate = DataRate::KilobitsPerSec(300);  // 初始速率
  instance.last_update_time = env_.clock().CurrentTime();
  instance.is_active = true;
  
  gcc_instances_[path_id] = std::move(instance);
  
  RTC_LOG(LS_INFO) << "[Converge-GCC] Created GCC instance for path "
                   << static_cast<int>(path_id);
}

void MultipathGccCoordinator::RemovePath(uint8_t path_id) {
  auto it = gcc_instances_.find(path_id);
  if (it == gcc_instances_.end()) {
    RTC_LOG(LS_WARNING) << "[Converge-GCC] Path " << static_cast<int>(path_id)
                        << " GCC instance not found";
    return;
  }
  
  gcc_instances_.erase(it);
  
  RTC_LOG(LS_INFO) << "[Converge-GCC] Removed GCC instance for path "
                   << static_cast<int>(path_id);
}

void MultipathGccCoordinator::OnTransportPacketsFeedback(
    uint8_t path_id,
    const TransportPacketsFeedback& feedback) {
  auto it = gcc_instances_.find(path_id);
  if (it == gcc_instances_.end()) {
    RTC_LOG(LS_WARNING) << "[Converge-GCC] No GCC instance for path "
                        << static_cast<int>(path_id);
    return;
  }
  
  GccInstance& instance = it->second;
  
  // 调用 GCC 更新
  NetworkControlUpdate update =
      instance.controller->OnTransportPacketsFeedback(feedback);
  
  // 提取速率信息
  ExtractRateFromUpdate(path_id, update);
  
  instance.last_update_time = feedback.feedback_time;
  
  RTC_LOG(LS_VERBOSE) << "[Converge-GCC] Path " << static_cast<int>(path_id)
                      << " feedback processed, rate="
                      << instance.current_rate.kbps() << " kbps";
}

DataRate MultipathGccCoordinator::GetPathRate(uint8_t path_id) const {
  auto it = gcc_instances_.find(path_id);
  if (it == gcc_instances_.end()) {
    return DataRate::Zero();
  }
  return it->second.current_rate;
}

DataRate MultipathGccCoordinator::GetTotalRate() const {
  DataRate total = DataRate::Zero();
  
  for (const auto& [path_id, instance] : gcc_instances_) {
    if (instance.is_active) {
      total += instance.current_rate;
    }
  }
  
  RTC_LOG(LS_VERBOSE) << "[Converge-GCC] Total rate across "
                      << gcc_instances_.size() << " paths: "
                      << total.kbps() << " kbps";
  
  return total;
}

void MultipathGccCoordinator::UpdatePathConstraints(
    uint8_t path_id,
    const TargetRateConstraints& constraints) {
  auto it = gcc_instances_.find(path_id);
  if (it == gcc_instances_.end()) {
    RTC_LOG(LS_WARNING) << "[Converge-GCC] No GCC instance for path "
                        << static_cast<int>(path_id);
    return;
  }
  
  NetworkControlUpdate update =
      it->second.controller->OnTargetRateConstraints(constraints);
  
  ExtractRateFromUpdate(path_id, update);
  
  RTC_LOG(LS_INFO) << "[Converge-GCC] Updated constraints for path "
                   << static_cast<int>(path_id);
}

NetworkControllerConfig MultipathGccCoordinator::CreateDefaultConfig() {
  NetworkControllerConfig config(env_);
  config.constraints.at_time = env_.clock().CurrentTime();
  config.constraints.min_data_rate = DataRate::KilobitsPerSec(30);
  config.constraints.max_data_rate = DataRate::KilobitsPerSec(10000);
  config.constraints.starting_rate = DataRate::KilobitsPerSec(300);
  return config;
}

GoogCcConfig MultipathGccCoordinator::CreateDefaultGoogCcConfig() {
  GoogCcConfig config;
  config.feedback_only = false;  // 使用完整的 GCC（包括探测）
  return config;
}

void MultipathGccCoordinator::ExtractRateFromUpdate(
    uint8_t path_id,
    const NetworkControlUpdate& update) {
  auto it = gcc_instances_.find(path_id);
  if (it == gcc_instances_.end()) {
    return;
  }
  
  GccInstance& instance = it->second;
  
  // 从 update 中提取目标速率
  if (update.target_rate) {
    instance.current_rate = update.target_rate->target_rate;
    
    // 更新 MultipathManager 中的路径速率
    if (multipath_manager_) {
      multipath_manager_->SetPathSendRate(
          path_id, instance.current_rate.bps());
    }
    
    RTC_LOG(LS_INFO) << "[Converge-GCC] Path " << static_cast<int>(path_id)
                     << " rate updated to " << instance.current_rate.kbps()
                     << " kbps";
  }
  
  // 从 pacer_config 中提取速率
  if (update.pacer_config) {
    DataRate pacing_rate = update.pacer_config->data_window /
                           update.pacer_config->time_window;
    
    // 如果没有 target_rate，使用 pacing_rate
    if (!update.target_rate && pacing_rate > DataRate::Zero()) {
      instance.current_rate = pacing_rate;
      
      if (multipath_manager_) {
        multipath_manager_->SetPathSendRate(path_id, pacing_rate.bps());
      }
      
      RTC_LOG(LS_INFO) << "[Converge-GCC] Path " << static_cast<int>(path_id)
                       << " rate from pacer: " << pacing_rate.kbps() << " kbps";
    }
  }
}

}  // namespace webrtc

