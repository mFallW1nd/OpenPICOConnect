#pragma once

#include <cstdint>
#include <limits>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>

namespace openpico::shell {

// Non-throwing JSON serializer that replaces invalid UTF-8 byte sequences instead of throwing
// nlohmann::json::type_error.316 across C/GTK callbacks.
[[nodiscard]] inline std::string SafeJsonDump(const nlohmann::json& value,
                                              int indent = -1,
                                              bool ensure_ascii = false,
                                              std::string_view fallback = "{}") noexcept {
  try {
    return value.dump(indent, ' ', ensure_ascii, nlohmann::json::error_handler_t::replace);
  } catch (...) {
    return std::string(fallback);
  }
}

// ASCII-safe JSON dump for embedding into JavaScript evaluation calls (escapes U+2028/U+2029 and
// replaces malformed UTF-8 sequences with U+FFFD).
[[nodiscard]] inline std::string SafeJsonDumpAscii(const nlohmann::json& value,
                                                   std::string_view fallback = "null") noexcept {
  return SafeJsonDump(value, -1, /*ensure_ascii=*/true, fallback);
}

[[nodiscard]] inline std::string SafeJsonStringLiteralAscii(std::string_view text) noexcept {
  try {
    return nlohmann::json(std::string(text))
        .dump(-1, ' ', /*ensure_ascii=*/true, nlohmann::json::error_handler_t::replace);
  } catch (...) {
    return "\"\"";
  }
}

[[nodiscard]] inline std::string FormatResolveInvokeJs(int64_t request_id,
                                                       bool ok,
                                                       std::string_view json_payload) noexcept {
  std::string js = "window.__openpicoResolve && window.__openpicoResolve(";
  js += std::to_string(request_id);
  js += ok ? ", true, " : ", false, ";
  js += SafeJsonStringLiteralAscii(json_payload);
  js += ");";
  return js;
}

[[nodiscard]] inline std::string FormatEmitIpcEventJs(std::string_view channel,
                                                      const nlohmann::json& args_array) noexcept {
  const std::string dumped_args = SafeJsonDumpAscii(args_array, "[]");
  std::string js = "window.__openpicoEmit && window.__openpicoEmit(";
  js += SafeJsonStringLiteralAscii(channel);
  js += ", ";
  js += SafeJsonStringLiteralAscii(dumped_args);
  js += ");";
  return js;
}

[[nodiscard]] inline std::string FormatEmitLinuxEventJs(std::string_view event_name,
                                                        const nlohmann::json& payload) noexcept {
  const std::string dumped_payload = SafeJsonDumpAscii(payload, "null");
  std::string js = "window.__openpicoLinuxEmit && window.__openpicoLinuxEmit(";
  js += SafeJsonStringLiteralAscii(event_name);
  js += ", ";
  js += SafeJsonStringLiteralAscii(dumped_payload);
  js += ");";
  return js;
}

struct ScriptMessageEnvelope {
  std::string kind;
  std::string channel;
  int64_t id = 0;
  nlohmann::json args = nlohmann::json::array();
};

// Strictly type-checked, non-throwing parser for WebKit user-script IPC messages.
[[nodiscard]] inline std::optional<ScriptMessageEnvelope> ParseScriptMessageJson(
    std::string_view raw) noexcept {
  try {
    const nlohmann::json msg = nlohmann::json::parse(raw, nullptr, /*allow_exceptions=*/false);
    if (msg.is_discarded() || !msg.is_object()) {
      return std::nullopt;
    }

    const auto kind_it = msg.find("kind");
    const auto channel_it = msg.find("channel");
    if (kind_it == msg.end() || !kind_it->is_string() ||
        channel_it == msg.end() || !channel_it->is_string()) {
      return std::nullopt;
    }

    ScriptMessageEnvelope out;
    out.kind = kind_it->get<std::string>();
    out.channel = channel_it->get<std::string>();

    const auto id_it = msg.find("id");
    if (id_it != msg.end() && !id_it->is_null()) {
      if (id_it->is_number_unsigned()) {
        const uint64_t u = id_it->get<uint64_t>();
        if (u > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
          return std::nullopt;
        }
        out.id = static_cast<int64_t>(u);
      } else if (id_it->is_number_integer()) {
        out.id = id_it->get<int64_t>();
      } else {
        return std::nullopt;
      }
    }

    const auto args_it = msg.find("args");
    if (args_it != msg.end() && args_it->is_array()) {
      out.args = *args_it;
    }
    return out;
  } catch (...) {
    return std::nullopt;
  }
}

}  // namespace openpico::shell
