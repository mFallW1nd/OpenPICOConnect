#pragma once

#include <cstdint>
#include <deque>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace openpico::shell {

struct BufferedJsonEvent {
  std::string type;
  std::string contents;
};

struct VirtualDisplayRequestItem {
  std::string request_id;
  uint32_t frame_rate = 60;
  uint64_t internal_id = 0;
  bool nv_gpu_only = false;
};

struct VirtualDisplayFlushBatch {
  std::optional<BufferedJsonEvent> response_event;
  std::vector<BufferedJsonEvent> ordered_events;
  std::optional<VirtualDisplayRequestItem> next_dispatch;
};

// Exact WP-8 §6.3 `AddVirtualDisplay` serialized queue, event buffering (`xa`),
// pair-compactor (`SFI#84419`), and NV-GPU-only deferred flush (`Da = 10,000 ms`).
class VirtualDisplayQueue {
 public:
  static constexpr int64_t kNvGpuOnlyFlushTimeoutMs = 10000;

  // Returns true if `event_type` belongs to the WP-8 `xa` buffered display-event set.
  [[nodiscard]] static bool IsBufferedDisplayEventType(std::string_view event_type) noexcept;

  // Enqueues an AddVirtualDisplay request; returns the item immediately if nothing is in-flight.
  [[nodiscard]] std::optional<VirtualDisplayRequestItem> Enqueue(
      VirtualDisplayRequestItem item);

  // True when an AddVirtualDisplay operation is buffering display topology events (`Ea`).
  [[nodiscard]] bool IsBuffering() const noexcept { return buffering_active_; }
  [[nodiscard]] bool IsInFlight() const noexcept { return in_flight_.has_value(); }
  [[nodiscard]] size_t QueueSize() const noexcept { return queue_.size(); }
  [[nodiscard]] size_t BufferedCount() const noexcept { return buffer_.size(); }
  [[nodiscard]] const std::optional<VirtualDisplayRequestItem>& CurrentInFlight() const noexcept {
    return in_flight_;
  }

  // Intercepts an outgoing event while buffering is active.
  // If an NV-GPU-only deferred flush is pending and `UpdateMainDisplayEvent` shows
  // "Internal Display" is active again, flushes immediately and returns the flush batch.
  [[nodiscard]] std::optional<VirtualDisplayFlushBatch> InterceptEvent(
      std::string_view event_type, std::string_view json_contents);

  // Called when `virtual-display-added` resolves the active request (or on error/timeout).
  // If `nv_gpu_only` and `response_ok`, arms the 10s deferred flush timer and returns std::nullopt;
  // otherwise compacts and flushes immediately and returns the next request to dispatch.
  [[nodiscard]] std::optional<VirtualDisplayFlushBatch> OnAddCompleted(
      const std::string& response_json, bool response_ok, int64_t now_ms);

  // Periodic timer check firing any expired NV-GPU-only deferred flush.
  [[nodiscard]] std::optional<VirtualDisplayFlushBatch> Tick(int64_t now_ms);

  // Resets all queued, in-flight, and buffered state (WP-8 `oc()`).
  void Reset();

  // Standalone compactor & deterministic sorter mirroring WP-8 `SFI#84419`:
  // - Drops canceling `add -> remove` UpdateDisplayEvent pairs for the same display_id.
  // - Collapses `remove -> add` pairs to keep final state.
  // - Drops UpdateDisplayLayoutEvent / UpdateDisplayConnectedStateEvent for removed displays.
  // - Orders: UpdateDisplayEvent -> UpdateDisplayConnectedStateEvent ->
  //           UpdateDisplayLayoutEvent -> UpdateMainDisplayEvent.
  [[nodiscard]] static std::vector<BufferedJsonEvent> CompactAndOrderEvents(
      const std::vector<BufferedJsonEvent>& raw_events);

 private:
  [[nodiscard]] VirtualDisplayFlushBatch FlushNow();
  [[nodiscard]] static bool MainDisplayEventRestoresInternalDisplay(
      std::string_view json_contents);

  std::deque<VirtualDisplayRequestItem> queue_;
  std::optional<VirtualDisplayRequestItem> in_flight_;
  bool buffering_active_ = false;
  std::vector<BufferedJsonEvent> buffer_;
  std::optional<BufferedJsonEvent> deferred_response_;
  int64_t deferred_deadline_ms_ = 0;
};

}  // namespace openpico::shell
