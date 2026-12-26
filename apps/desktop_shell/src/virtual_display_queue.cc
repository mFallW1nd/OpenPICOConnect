#include "openpico/shell/virtual_display_queue.h"

#include "openpico/shell/webkit_ipc_codec.h"

#include <algorithm>
#include <nlohmann/json.hpp>
#include <unordered_map>
#include <unordered_set>

namespace openpico::shell {

namespace {

std::string ExtractDisplayId(const nlohmann::json& display_info) {
  if (!display_info.is_object() || !display_info.contains("display_id")) {
    return {};
  }
  const auto& id = display_info.at("display_id");
  if (id.is_string()) {
    return id.get<std::string>();
  }
  if (id.is_number_integer()) {
    return std::to_string(id.get<int64_t>());
  }
  if (id.is_number_unsigned()) {
    return std::to_string(id.get<uint64_t>());
  }
  return {};
}

int EventTypeOrderRank(std::string_view type) noexcept {
  if (type == "UpdateDisplayEvent") return 0;
  if (type == "UpdateDisplayConnectedStateEvent") return 1;
  if (type == "UpdateDisplayLayoutEvent") return 2;
  if (type == "UpdateMainDisplayEvent") return 3;
  return 4;
}

}  // namespace

bool VirtualDisplayQueue::IsBufferedDisplayEventType(std::string_view event_type) noexcept {
  return event_type == "UpdateDisplayEvent" || event_type == "UpdateDisplayLayoutEvent" ||
         event_type == "UpdateMainDisplayEvent" ||
         event_type == "UpdateDisplayConnectedStateEvent";
}

std::optional<VirtualDisplayRequestItem> VirtualDisplayQueue::Enqueue(
    VirtualDisplayRequestItem item) {
  if (!in_flight_.has_value()) {
    in_flight_ = item;
    buffering_active_ = true;
    deferred_response_.reset();
    deferred_deadline_ms_ = 0;
    return in_flight_;
  }
  queue_.push_back(std::move(item));
  return std::nullopt;
}

bool VirtualDisplayQueue::MainDisplayEventRestoresInternalDisplay(
    std::string_view json_contents) {
  auto parsed = nlohmann::json::parse(json_contents, nullptr, false);
  if (parsed.is_discarded() || !parsed.is_object() || !parsed.contains("display_info")) {
    return false;
  }
  const auto& infos = parsed.at("display_info");
  if (!infos.is_array()) {
    return false;
  }
  for (const auto& item : infos) {
    if (item.is_object() && item.value("display_name", "") == "Internal Display") {
      return true;
    }
  }
  return false;
}

std::optional<VirtualDisplayFlushBatch> VirtualDisplayQueue::InterceptEvent(
    std::string_view event_type, std::string_view json_contents) {
  if (!buffering_active_ || !IsBufferedDisplayEventType(event_type)) {
    return std::nullopt;
  }

  buffer_.push_back(BufferedJsonEvent{
      .type = std::string(event_type),
      .contents = std::string(json_contents),
  });

  // WP-8 `SFI#84649`: if deferred NV-GPU-only flush is armed and Internal Display returns,
  // fire the flush immediately.
  if (deferred_response_.has_value() && event_type == "UpdateMainDisplayEvent" &&
      MainDisplayEventRestoresInternalDisplay(json_contents)) {
    return FlushNow();
  }

  return std::nullopt;
}

std::optional<VirtualDisplayFlushBatch> VirtualDisplayQueue::OnAddCompleted(
    const std::string& response_json, bool response_ok, int64_t now_ms) {
  BufferedJsonEvent resp{
      .type = "AddVirtualDisplayResponse",
      .contents = response_json,
  };
  const bool nv_gpu_only = in_flight_.has_value() && in_flight_->nv_gpu_only;

  if (nv_gpu_only && response_ok) {
    deferred_response_ = std::move(resp);
    deferred_deadline_ms_ = now_ms + kNvGpuOnlyFlushTimeoutMs;
    return std::nullopt;
  }

  deferred_response_ = std::move(resp);
  return FlushNow();
}

std::optional<VirtualDisplayFlushBatch> VirtualDisplayQueue::Tick(int64_t now_ms) {
  if (deferred_response_.has_value() && deferred_deadline_ms_ > 0 &&
      now_ms >= deferred_deadline_ms_) {
    return FlushNow();
  }
  return std::nullopt;
}

void VirtualDisplayQueue::Reset() {
  queue_.clear();
  in_flight_.reset();
  buffering_active_ = false;
  buffer_.clear();
  deferred_response_.reset();
  deferred_deadline_ms_ = 0;
}

VirtualDisplayFlushBatch VirtualDisplayQueue::FlushNow() {
  VirtualDisplayFlushBatch batch;
  batch.response_event = std::move(deferred_response_);
  deferred_response_.reset();
  deferred_deadline_ms_ = 0;

  batch.ordered_events = CompactAndOrderEvents(buffer_);
  buffer_.clear();
  buffering_active_ = false;
  in_flight_.reset();

  if (!queue_.empty()) {
    in_flight_ = queue_.front();
    queue_.pop_front();
    buffering_active_ = true;
    batch.next_dispatch = in_flight_;
  }
  return batch;
}

std::vector<BufferedJsonEvent> VirtualDisplayQueue::CompactAndOrderEvents(
    const std::vector<BufferedJsonEvent>& raw_events) {
  struct UpdateRecord {
    size_t index = 0;
    bool add_flag = false;
    int32_t display_type = 0;
    BufferedJsonEvent event;
  };

  // Track UpdateDisplayEvent history per display_id to compact add/remove pairs.
  std::unordered_map<std::string, std::vector<UpdateRecord>> updates_by_id;
  std::unordered_set<size_t> dropped_indices;
  std::unordered_set<std::string> removed_display_ids;

  for (size_t i = 0; i < raw_events.size(); ++i) {
    const auto& ev = raw_events[i];
    if (ev.type != "UpdateDisplayEvent") {
      continue;
    }
    auto parsed = nlohmann::json::parse(ev.contents, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object() || !parsed.contains("display_info")) {
      dropped_indices.insert(i);
      continue;
    }
    const auto& info = parsed.at("display_info");
    std::string display_id = ExtractDisplayId(info);
    if (display_id.empty()) {
      continue;
    }
    UpdateRecord rec;
    rec.index = i;
    rec.add_flag = parsed.value("add_flag", false);
    if (info.is_object() && info.contains("display_type")) {
      const auto& dt = info.at("display_type");
      if (dt.is_number_integer()) {
        rec.display_type = dt.get<int32_t>();
      } else if (dt.is_string()) {
        const std::string s = dt.get<std::string>();
        if (s == "kDisplayTypePhysical") rec.display_type = 1;
        else if (s == "kDisplayTypePICOVirtual") rec.display_type = 2;
        else if (s == "kDisplayTypeWindow") rec.display_type = 3;
        else if (s == "kDisplayTypePICOPhysical") rec.display_type = 4;
      }
    }
    rec.event = ev;
    updates_by_id[display_id].push_back(std::move(rec));
  }

  for (const auto& [display_id, records] : updates_by_id) {
    if (records.size() == 1) {
      if (!records.front().add_flag) {
        removed_display_ids.insert(display_id);
      }
      continue;
    }
    const bool first_add = records.front().add_flag;
    const bool last_add = records.back().add_flag;

    if (first_add && !last_add) {
      // Transient add -> remove pair: drop ALL UpdateDisplayEvents for this display.
      for (const auto& rec : records) {
        dropped_indices.insert(rec.index);
      }
      removed_display_ids.insert(display_id);
    } else if (!first_add && last_add) {
      // Collapse remove -> add pair: retain only the final add event.
      for (size_t k = 0; k + 1 < records.size(); ++k) {
        dropped_indices.insert(records[k].index);
      }
    } else {
      // Duplicate same-polarity events: retain only the latest event.
      for (size_t k = 0; k + 1 < records.size(); ++k) {
        dropped_indices.insert(records[k].index);
      }
      if (!last_add) {
        removed_display_ids.insert(display_id);
      }
    }
  }

  struct RankedEvent {
    int rank = 4;
    int sub_rank = 0;
    size_t original_index = 0;
    BufferedJsonEvent event;
  };
  std::vector<RankedEvent> kept;
  kept.reserve(raw_events.size());

  for (size_t i = 0; i < raw_events.size(); ++i) {
    if (dropped_indices.contains(i)) {
      continue;
    }
    const auto& ev = raw_events[i];
    auto parsed = nlohmann::json::parse(ev.contents, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) {
      continue;
    }

    if (ev.type == "UpdateDisplayConnectedStateEvent") {
      if (parsed.contains("display_info") && parsed.at("display_info").is_object()) {
        std::string did = ExtractDisplayId(parsed.at("display_info"));
        if (!did.empty() && removed_display_ids.contains(did)) {
          continue;
        }
        bool connected = parsed.at("display_info").value("connected", true);
        kept.push_back(RankedEvent{
            .rank = EventTypeOrderRank(ev.type),
            .sub_rank = connected ? 1 : 0,
            .original_index = i,
            .event = ev,
        });
        continue;
      }
    } else if (ev.type == "UpdateDisplayLayoutEvent") {
      if (parsed.contains("display_info")) {
        const auto& info = parsed.at("display_info");
        if (info.is_array()) {
          nlohmann::json filtered = nlohmann::json::array();
          for (const auto& item : info) {
            std::string did = ExtractDisplayId(item);
            if (did.empty() || !removed_display_ids.contains(did)) {
              filtered.push_back(item);
            }
          }
          if (filtered.empty()) {
            continue;
          }
          parsed["display_info"] = std::move(filtered);
          kept.push_back(RankedEvent{
              .rank = EventTypeOrderRank(ev.type),
              .sub_rank = 0,
              .original_index = i,
              .event = BufferedJsonEvent{ev.type, SafeJsonDump(parsed)},
          });
          continue;
        }
        if (info.is_object()) {
          std::string did = ExtractDisplayId(info);
          if (!did.empty() && removed_display_ids.contains(did)) {
            continue;
          }
        }
      }
    } else if (ev.type == "UpdateDisplayEvent") {
      // Removals before additions (matching WP-8 `SFI#84488` sort on Number(addFlag)).
      const bool add_flag =
          parsed.contains("add_flag") && parsed["add_flag"].is_boolean() &&
          parsed["add_flag"].get<bool>();
      const int add_rank = add_flag ? 1 : 0;
      kept.push_back(RankedEvent{
          .rank = EventTypeOrderRank(ev.type),
          .sub_rank = add_rank,
          .original_index = i,
          .event = ev,
      });
      continue;
    }

    kept.push_back(RankedEvent{
        .rank = EventTypeOrderRank(ev.type),
        .sub_rank = 0,
        .original_index = i,
        .event = ev,
    });
  }

  std::stable_sort(kept.begin(), kept.end(), [](const RankedEvent& a, const RankedEvent& b) {
    if (a.rank != b.rank) return a.rank < b.rank;
    if (a.sub_rank != b.sub_rank) return a.sub_rank < b.sub_rank;
    return a.original_index < b.original_index;
  });

  std::vector<BufferedJsonEvent> result;
  result.reserve(kept.size());
  for (auto& item : kept) {
    result.push_back(std::move(item.event));
  }
  return result;
}

}  // namespace openpico::shell
