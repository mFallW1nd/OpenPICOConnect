#include "openpico/protocol/clock_sync_session.h"

#include <chrono>
#include <cstring>
#include <utility>
#include <vector>

#include "openpico/base/log.h"
#include "openpico/base/time_util.h"
#include "openpico/protocol/rpc_cmd_ids.h"
#include "ps_rpc/service.pb.h"

namespace openpico::protocol {

ClockSyncSession::SharedState::SharedState(std::shared_ptr<RpcEndpoint> rpc_in,
                                           std::shared_ptr<base::TaskQueue> tq_in,
                                           ClockSyncSessionConfig cfg_in)
    : rpc(std::move(rpc_in)), task_queue(std::move(tq_in)), config(cfg_in) {}

ClockSyncSession::ClockSyncSession(std::shared_ptr<RpcEndpoint> rpc_endpoint,
                                   std::shared_ptr<base::TaskQueue> task_queue,
                                   ClockSyncSessionConfig config)
    : config_(config),
      state_(std::make_shared<SharedState>(std::move(rpc_endpoint), std::move(task_queue),
                                           config)) {}

ClockSyncSession::~ClockSyncSession() {
  Stop();
}

void ClockSyncSession::SetSampleCallback(SampleCallback cb) {
  std::lock_guard<std::mutex> lock(state_->mutex);
  state_->sample_callback = std::move(cb);
}

bool ClockSyncSession::Start() {
  if (state_->rpc == nullptr) {
    return false;
  }

  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->running) {
      return false;
    }
    state_->running = true;
  }

  std::weak_ptr<SharedState> weak_state = state_;
  state_->rpc->RegisterRequestHandler(
      streaming_server_cmd::kClockSync,
      [weak_state](uint32_t cmd_id, std::span<const std::byte> req_body, RpcReplyFn reply) {
        HandleIncomingClockSyncRequest(weak_state, cmd_id, req_body, std::move(reply));
      });

  if (state_->config.role == ClockSyncRole::kDevice && state_->task_queue != nullptr &&
      state_->task_queue->IsRunning()) {
    ScheduleNextSync(state_, state_->config.initial_delay_ms);
  }
  return true;
}

void ClockSyncSession::Stop() {
  bool was_running = false;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    was_running = state_->running;
    state_->running = false;
    state_->sync_timer.Cancel();
  }
  if (was_running && state_->rpc != nullptr) {
    state_->rpc->UnregisterRequestHandler(streaming_server_cmd::kClockSync);
  }
}

bool ClockSyncSession::SendSyncOnce() {
  return SendSyncRequestInternal(state_);
}

bool ClockSyncSession::IsRunning() const noexcept {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->running;
}

int64_t ClockSyncSession::ToRemoteTimeUs(int64_t local_us) const noexcept {
  return state_->estimator.ToRemoteTimeUs(local_us);
}

ClockSyncStats ClockSyncSession::GetStats() const noexcept {
  return state_->estimator.GetStats();
}

void ClockSyncSession::ScheduleNextSync(const std::shared_ptr<SharedState>& state,
                                        uint32_t delay_ms) {
  if (!state || state->task_queue == nullptr || !state->task_queue->IsRunning()) {
    return;
  }

  std::weak_ptr<SharedState> weak_state = state;
  auto timer = state->task_queue->PostDelayed(std::chrono::milliseconds(delay_ms), [weak_state]() {
    auto locked = weak_state.lock();
    if (!locked) {
      return;
    }
    {
      std::lock_guard<std::mutex> lock(locked->mutex);
      if (!locked->running) {
        return;
      }
    }
    (void)SendSyncRequestInternal(locked);
    ScheduleNextSync(locked, locked->config.sync_interval_ms);
  });

  std::lock_guard<std::mutex> lock(state->mutex);
  if (state->running) {
    state->sync_timer = std::move(timer);
  } else {
    timer.Cancel();
  }
}

bool ClockSyncSession::SendSyncRequestInternal(const std::shared_ptr<SharedState>& state) {
  if (!state || state->rpc == nullptr || !state->rpc->IsRunning()) {
    return false;
  }
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (!state->running) {
      return false;
    }
  }

  const uint32_t seq = state->estimator.NextSequence();
  const int64_t t1_us = base::TimestampUs();
  ps_rpc::ClockSyncReq req;
  req.set_sequence(seq);
  req.set_t1_us(t1_us);

  std::weak_ptr<SharedState> weak_state = state;
  const uint32_t req_id = state->rpc->SendTypedRequest<ps_rpc::ClockSyncResp>(
      streaming_server_cmd::kClockSync, req,
      std::chrono::milliseconds(state->config.rpc_timeout_ms),
      [weak_state, seq, t1_us](RpcError err, ps_rpc::ClockSyncResp resp) {
        const int64_t t4_us = base::TimestampUs();
        auto locked = weak_state.lock();
        if (!locked) {
          return;
        }
        {
          std::lock_guard<std::mutex> lock(locked->mutex);
          if (!locked->running) {
            return;
          }
        }

        if (!locked->estimator.RecordResponse(seq, t1_us, t4_us, static_cast<int32_t>(err), resp)) {
          return;
        }

        const ClockSyncStats stats = locked->estimator.GetStats();
        if (locked->config.log_every_n_samples > 0U &&
            (stats.sample_count % locked->config.log_every_n_samples) == 0U) {
          OPENPICO_LOG_DEBUG(
              "[ClockSync] samples={} seq={} rtt_us={} offset_us={} best_rtt_us={}",
              stats.sample_count, stats.latest_sample.sequence, stats.latest_sample.rtt_us,
              stats.latest_sample.offset_us,
              stats.has_best_sample ? stats.best_sample.rtt_us : 0);
        }

        SampleCallback cb;
        {
          std::lock_guard<std::mutex> lock(locked->mutex);
          cb = locked->sample_callback;
        }
        if (cb != nullptr) {
          cb(stats.latest_sample);
        }
      });

  return req_id != 0U;
}

void ClockSyncSession::HandleIncomingClockSyncRequest(const std::weak_ptr<SharedState>& weak_state,
                                                      uint32_t /*cmd_id*/,
                                                      std::span<const std::byte> req_body,
                                                      RpcReplyFn reply) {
  const int64_t t2_us = base::TimestampUs();
  if (!reply) {
    return;
  }

  auto state = weak_state.lock();
  if (!state) {
    reply(static_cast<int32_t>(RpcError::kNotRunning), {});
    return;
  }

  ps_rpc::ClockSyncReq req;
  const char* data_ptr = req_body.empty() ? "" : reinterpret_cast<const char*>(req_body.data());
  if (!req.ParseFromArray(data_ptr, static_cast<int>(req_body.size()))) {
    reply(static_cast<int32_t>(RpcError::kParseRequestFailed), {});
    return;
  }

  ps_rpc::ClockSyncResp resp;
  const int64_t t3_us = base::TimestampUs();
  ClockSyncEstimator::BuildClockSyncResponse(req, &resp, t2_us, t3_us);

  std::string serialized;
  if (!resp.SerializeToString(&serialized)) {
    reply(static_cast<int32_t>(RpcError::kSendFailed), {});
    return;
  }

  std::vector<std::byte> out(serialized.size());
  if (!serialized.empty()) {
    std::memcpy(out.data(), serialized.data(), serialized.size());
  }
  reply(0, std::move(out));
}

}  // namespace openpico::protocol
