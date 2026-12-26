#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>

#include "openpico/base/task_queue.h"
#include "openpico/protocol/clock_sync_estimator.h"
#include "openpico/protocol/rpc_endpoint.h"

namespace openpico::protocol {

struct ClockSyncSessionConfig {
  ClockSyncRole role = ClockSyncRole::kDevice;
  uint32_t initial_delay_ms = kClockSyncInitialDelayMs;  // 100 ms after kConnected
  uint32_t sync_interval_ms = kClockSyncIntervalMs;      // 1000 ms periodic interval
  uint32_t rpc_timeout_ms = kClockSyncRpcTimeoutMs;      // 500 ms RPC timeout
  uint32_t log_every_n_samples = kClockSyncLogEveryNSamples;
};

// Active/passive ClockSynchronization session riding on RpcEndpoint ch=0, cmd_id=3002 (0xBBA).
// Uses internal SharedState so destruction never invokes shared_from_this() and in-flight
// callbacks/timers safely observe Stop() without races.
class ClockSyncSession {
 public:
  using SampleCallback = std::function<void(const ClockSyncSample& sample)>;

  ClockSyncSession(std::shared_ptr<RpcEndpoint> rpc_endpoint,
                   std::shared_ptr<base::TaskQueue> task_queue,
                   ClockSyncSessionConfig config = {});
  ~ClockSyncSession();

  ClockSyncSession(const ClockSyncSession&) = delete;
  ClockSyncSession& operator=(const ClockSyncSession&) = delete;

  void SetSampleCallback(SampleCallback cb);

  // Registers cmd_id=3002 responder on RpcEndpoint and (for kDevice role) schedules first sync
  // after initial_delay_ms (100 ms).
  bool Start();
  void Stop();

  // Sends one ClockSyncReq immediately (usable by kDevice role or deterministic tests).
  bool SendSyncOnce();

  [[nodiscard]] bool IsRunning() const noexcept;
  [[nodiscard]] ClockSyncRole Role() const noexcept { return config_.role; }
  [[nodiscard]] int64_t ToRemoteTimeUs(int64_t local_us) const noexcept;
  [[nodiscard]] ClockSyncStats GetStats() const noexcept;
  [[nodiscard]] ClockSyncEstimator& Estimator() noexcept { return state_->estimator; }
  [[nodiscard]] const ClockSyncEstimator& Estimator() const noexcept { return state_->estimator; }

 private:
  struct SharedState {
    SharedState(std::shared_ptr<RpcEndpoint> rpc_in, std::shared_ptr<base::TaskQueue> tq_in,
                ClockSyncSessionConfig cfg_in);

    std::shared_ptr<RpcEndpoint> rpc;
    std::shared_ptr<base::TaskQueue> task_queue;
    ClockSyncSessionConfig config;
    ClockSyncEstimator estimator;

    mutable std::mutex mutex;
    bool running = false;
    base::TaskQueue::TimerHandle sync_timer;
    SampleCallback sample_callback;
  };

  static void ScheduleNextSync(const std::shared_ptr<SharedState>& state, uint32_t delay_ms);
  static bool SendSyncRequestInternal(const std::shared_ptr<SharedState>& state);
  static void HandleIncomingClockSyncRequest(const std::weak_ptr<SharedState>& weak_state,
                                             uint32_t cmd_id,
                                             std::span<const std::byte> req_body,
                                             RpcReplyFn reply);

  ClockSyncSessionConfig config_;
  std::shared_ptr<SharedState> state_;
};

}  // namespace openpico::protocol
