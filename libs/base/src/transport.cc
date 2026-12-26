#include "openpico/base/transport.h"

#include <algorithm>

namespace openpico::base {

std::string_view ToString(TransportType type) noexcept {
  switch (type) {
    case TransportType::kTcp:
      return "tcp";
    case TransportType::kUdp:
      return "udp";
    case TransportType::kAoa:
      return "aoa";
    case TransportType::kFileDescriptor:
      return "file_descriptor";
    case TransportType::kUsb:
      return "usb";
    case TransportType::kDomain:
      return "domain";
    case TransportType::kBinder:
      return "binder";
    case TransportType::kLocalStream:
      return "local_stream";
  }
  return "undefined";
}

QueuedMediaDropResult DropQueuedMedia(std::deque<TcpPendingSend>& queue, bool skip_front,
                                      int64_t now_ms) {
  QueuedMediaDropResult result{};
  if (queue.empty()) {
    return result;
  }

  auto it = queue.begin();
  if (skip_front && it != queue.end()) {
    ++it;
  }

  while (it != queue.end()) {
    const auto& meta = it->media_metadata;
    if (meta.media_type == 2U && meta.droppable && !meta.is_closed_rap) {
      ++result.dropped_packets;
      ++result.dropped_frames;
      if (it->wire_bytes != nullptr) {
        result.dropped_bytes += static_cast<uint64_t>(it->wire_bytes->size());
      }
      const int64_t age_ms = std::max<int64_t>(0, now_ms - it->enqueue_ts_ms);
      if (age_ms > result.max_dropped_age_ms) {
        result.max_dropped_age_ms = age_ms;
      }
      it = queue.erase(it);
    } else {
      ++it;
    }
  }

  return result;
}

}  // namespace openpico::base
