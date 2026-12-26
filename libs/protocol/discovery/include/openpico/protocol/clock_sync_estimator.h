#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>

#include "ps_rpc/service.pb.h"

namespace openpico::protocol {

// Exact upstream ClockSynchronization constants (WP-3 §4, clock_synchronization.cpp).
inline constexpr uint32_t kClockSyncCmdId = 3002U;  // 0xBBA on channel 0
inline constexpr uint32_t kClockSyncInitialDelayMs = 100U;
inline constexpr uint32_t kClockSyncIntervalMs = 1000U;
inline constexpr uint32_t kClockSyncRpcTimeoutMs = 500U;
inline constexpr size_t kClockSyncHistorySize = 32U;  // 0x20 ring slots
inline constexpr uint32_t kClockSyncLogEveryNSamples = 10U;

enum class ClockSyncRole : uint32_t {
  kDevice = 0,  // Active initiator (PC/Linux host)
  kHmd = 1,     // Passive responder (PICO headset)
};

// Matches upstream 56-byte ClockSynchronization::Sample (7 x 8-byte fields).
struct ClockSyncSample {
  uint32_t sequence = 0;
  int64_t t1_us = 0;  // Initiator TX (monotonic steady_clock us)
  int64_t t2_us = 0;  // Responder RX (monotonic steady_clock us)
  int64_t t3_us = 0;  // Responder TX (monotonic steady_clock us)
  int64_t t4_us = 0;  // Initiator RX (monotonic steady_clock us)
  int64_t rtt_us = 0;
  int64_t offset_us = 0;

  friend bool operator==(const ClockSyncSample&, const ClockSyncSample&) noexcept = default;
};

struct ClockSyncStats {
  bool has_sample = false;
  uint64_t sample_count = 0;
  ClockSyncSample latest_sample{};
  bool has_best_sample = false;
  ClockSyncSample best_sample{};
};

// Pure NTP-like monotonic microsecond clock synchronization estimator matching upstream
// ps_service::ClockSynchronization / ClockSynchronizationDevice (0x100054f38..0x1000572d4):
//   - rtt_us = (t4 - t1) - (t3 - t2) [rejected if < 0]
//   - offset_us = trunc_div2((t2 - t1) + (t3 - t4)) [signed division toward zero]
//   - 32-slot ring buffer indexed by sequence % 32
//   - ToRemoteTimeUs(local_us) = local_us + latest_sample_.offset_us (raw latest, no EWMA/drift)
class ClockSyncEstimator {
 public:
  ClockSyncEstimator() = default;

  // Builds a ClockSyncResp on the passive responder side (0x100055800).
  static void BuildClockSyncResponse(const ps_rpc::ClockSyncReq& req, ps_rpc::ClockSyncResp* resp,
                                     int64_t t2_us, int64_t t3_us);

  // Computes a sample from raw 4-point timestamps per HandleResponse (0x1000567fc).
  // Sets *out_valid = false when t2_us > 0 && t3_us > 0 && rtt_us < 0.
  [[nodiscard]] static ClockSyncSample ComputeSample(uint32_t sequence, int64_t t1_us,
                                                     int64_t t2_us, int64_t t3_us, int64_t t4_us,
                                                     bool* out_valid = nullptr) noexcept;

  // Validates and ingests a ClockSyncResp. Returns true if accepted into history.
  bool RecordResponse(uint32_t expected_sequence, int64_t t1_us, int64_t t4_us, int32_t rpc_error,
                      const ps_rpc::ClockSyncResp& resp);

  // Directly ingests a pre-computed valid sample (matches AddSample @ 0x1000558fc).
  void AddSample(const ClockSyncSample& sample);

  // Returns local_us + latest_sample_.offset_us (or local_us if no sample recorded yet).
  [[nodiscard]] int64_t ToRemoteTimeUs(int64_t local_us) const noexcept;

  [[nodiscard]] ClockSyncStats GetStats() const noexcept;
  [[nodiscard]] std::array<ClockSyncSample, kClockSyncHistorySize> RingSnapshot() const noexcept;
  [[nodiscard]] uint32_t NextSequence() noexcept;
  void Reset() noexcept;

 private:
  mutable std::mutex mutex_;
  std::array<ClockSyncSample, kClockSyncHistorySize> history_{};
  bool has_sample_ = false;
  uint64_t sample_count_ = 0;
  ClockSyncSample latest_sample_{};
  bool has_best_sample_ = false;
  ClockSyncSample best_sample_{};
  uint32_t next_sequence_ = 1U;
};

}  // namespace openpico::protocol
