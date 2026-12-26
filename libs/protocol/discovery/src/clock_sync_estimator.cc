#include "openpico/protocol/clock_sync_estimator.h"

namespace openpico::protocol {

void ClockSyncEstimator::BuildClockSyncResponse(const ps_rpc::ClockSyncReq& req,
                                                ps_rpc::ClockSyncResp* resp, int64_t t2_us,
                                                int64_t t3_us) {
  if (resp == nullptr) {
    return;
  }
  resp->set_sequence(req.sequence());
  resp->set_t1_us(req.t1_us());
  resp->set_t2_us(t2_us);
  resp->set_t3_us(t3_us);
}

ClockSyncSample ClockSyncEstimator::ComputeSample(uint32_t sequence, int64_t t1_us, int64_t t2_us,
                                                  int64_t t3_us, int64_t t4_us,
                                                  bool* out_valid) noexcept {
  ClockSyncSample sample{};
  sample.sequence = sequence;
  sample.t1_us = t1_us;
  sample.t2_us = t2_us;
  sample.t3_us = t3_us;
  sample.t4_us = t4_us;

  bool valid = true;
  if (t2_us > 0 && t3_us > 0) {
    const int64_t rtt_us = (t4_us - t1_us) - (t3_us - t2_us);
    if (rtt_us < 0) {
      valid = false;
      sample.rtt_us = rtt_us;
      sample.offset_us = 0;
    } else {
      sample.rtt_us = rtt_us;
      // Signed integer division truncates toward zero, matching upstream ARM64 sdiv /2.
      sample.offset_us = ((t2_us - t1_us) + (t3_us - t4_us)) / 2;
    }
  } else {
    sample.rtt_us = 0;
    sample.offset_us = 0;
  }

  if (out_valid != nullptr) {
    *out_valid = valid;
  }
  return sample;
}

bool ClockSyncEstimator::RecordResponse(uint32_t expected_sequence, int64_t t1_us, int64_t t4_us,
                                        int32_t rpc_error, const ps_rpc::ClockSyncResp& resp) {
  if (rpc_error != 0 || resp.sequence() != expected_sequence) {
    return false;
  }

  bool valid = false;
  const ClockSyncSample sample =
      ComputeSample(resp.sequence(), t1_us, resp.t2_us(), resp.t3_us(), t4_us, &valid);
  if (!valid) {
    return false;
  }

  AddSample(sample);
  return true;
}

void ClockSyncEstimator::AddSample(const ClockSyncSample& sample) {
  std::lock_guard<std::mutex> lock(mutex_);
  history_[static_cast<size_t>(sample.sequence % kClockSyncHistorySize)] = sample;
  latest_sample_ = sample;
  has_sample_ = true;
  ++sample_count_;

  if (sample.rtt_us >= 1 && (!has_best_sample_ || sample.rtt_us < best_sample_.rtt_us)) {
    best_sample_ = sample;
    has_best_sample_ = true;
  }
}

int64_t ClockSyncEstimator::ToRemoteTimeUs(int64_t local_us) const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!has_sample_) {
    return local_us;
  }
  return local_us + latest_sample_.offset_us;
}

ClockSyncStats ClockSyncEstimator::GetStats() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  ClockSyncStats stats{};
  stats.has_sample = has_sample_;
  stats.sample_count = sample_count_;
  stats.latest_sample = latest_sample_;
  stats.has_best_sample = has_best_sample_;
  stats.best_sample = best_sample_;
  return stats;
}

std::array<ClockSyncSample, kClockSyncHistorySize> ClockSyncEstimator::RingSnapshot()
    const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return history_;
}

uint32_t ClockSyncEstimator::NextSequence() noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  const uint32_t seq = next_sequence_;
  ++next_sequence_;
  return seq;
}

void ClockSyncEstimator::Reset() noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  history_.fill(ClockSyncSample{});
  has_sample_ = false;
  sample_count_ = 0U;
  latest_sample_ = ClockSyncSample{};
  has_best_sample_ = false;
  best_sample_ = ClockSyncSample{};
  next_sequence_ = 1U;
}

}  // namespace openpico::protocol
