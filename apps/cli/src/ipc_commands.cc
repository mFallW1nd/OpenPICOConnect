#include "openpico/cli/ipc_commands.h"

#include <unistd.h>

#include <array>
#include <chrono>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "openpico/base/local_stream_transport.h"
#include "openpico/base/net_utils.h"
#include "openpico/capture/system_info.h"
#include "openpico/cli/control_shim_client.h"
#include "openpico/client/pico_connect_external.h"
#include "openpico/common/error_codes.h"
#include "openpico/common/proto_cvt.h"
#include "openpico/protocol/rpc_cmd_ids.h"
#include "ps_rpc/pico_connect/pico_connect.pb.h"

namespace openpico::cli {

namespace {

std::string LocalHostname() {
  char buf[256] = {};
  if (::gethostname(buf, sizeof(buf) - 1U) == 0) {
    buf[sizeof(buf) - 1U] = '\0';
    if (buf[0] != '\0') {
      return std::string(buf);
    }
  }
  return "linux-host";
}

common::DeviceInfo MakeLocalDeviceInfo() {
  common::DeviceInfo info{};
  info.device_name = LocalHostname();
  info.device_id = info.device_name;
  info.device_os_type = "Linux";
  info.device_version = capture::SystemInfo::GetOsVersion();
  if (info.device_version.empty()) {
    info.device_version = "n/a";
  }
  return info;
}

std::string EndpointLabel(const CliOptions& opts) {
  if (!opts.tcp_endpoint.empty()) {
    return "tcp://" + opts.tcp_host + ":" + std::to_string(opts.tcp_port);
  }
  if (!opts.pipe_path.empty()) {
    return base::ResolveLocalStreamPath(opts.pipe_path);
  }
  return std::string(protocol::ipc_constants::kLocalStreamPath);
}

client::PicoConnectExternalConfig BuildClientConfig(const CliOptions& opts) {
  client::PicoConnectExternalConfig cfg{};
  if (!opts.tcp_endpoint.empty()) {
    cfg.client_config.mode = client::StreamingClientMode::kTcp;
    cfg.client_config.endpoint_host = opts.tcp_host;
    cfg.client_config.endpoint_port = opts.tcp_port;
  } else {
    cfg.client_config.mode = client::StreamingClientMode::kLocalStream;
    if (!opts.pipe_path.empty()) {
      cfg.client_config.endpoint_host = opts.pipe_path;
    }
  }
  cfg.client_config.connect_timeout = std::chrono::milliseconds{opts.timeout_ms};
  cfg.client_config.client_name = "openpico-cli";
  return cfg;
}

CommandResult MakeConnectErrorResult(std::string_view action, const CliOptions& opts,
                                     const common::Result& err) {
  const std::string ep = EndpointLabel(opts);
  const bool primary_busy = (err == common::errors::service::kClientExisted);
  CommandResult out{};
  out.exit_code = kExitError;
  out.json_output = {
      {"ok", false},
      {"command", std::string(action)},
      {"endpoint", ep},
      {"error_code", err.code()},
      {"error", std::string(err.description())},
      {"primary_client_busy", primary_busy},
  };
  if (primary_busy) {
    out.human_output =
        "Error: openpico-connect GUI already owns the primary IPC session at " + ep +
        "; close openpico-connect or perform '" + std::string(action) + "' via the GUI.\n";
  } else {
    out.human_output = "Error: failed to connect to openpico-server at " + ep + ": " +
                       std::string(err.description()) + "\n";
  }
  return out;
}

CommandResult MakeSendErrorResult(std::string_view action, const CliOptions& opts,
                                  const common::Result& err) {
  const std::string ep = EndpointLabel(opts);
  CommandResult out{};
  out.exit_code = kExitError;
  out.json_output = {
      {"ok", false},
      {"command", std::string(action)},
      {"endpoint", ep},
      {"error_code", err.code()},
      {"error", std::string(err.description())},
  };
  out.human_output = "Error: '" + std::string(action) + "' failed (code=" +
                     std::to_string(err.code()) + "): " + std::string(err.description()) + "\n";
  return out;
}

}  // namespace

nlohmann::json BuildAudioConfigJson(const CliOptions& opts) {
  nlohmann::json audio = nlohmann::json::object();
  if (opts.audio_output.has_value()) {
    audio["output"] = *opts.audio_output;
  }
  if (opts.audio_mic.has_value()) {
    audio["mic"] = *opts.audio_mic;
  }
  if (opts.audio_mic_volume.has_value()) {
    // Upstream ps_server (0x10015c524..0x10015c530) & WP-8 up() use 0..100 and divide by 100.0f.
    audio["micVolume"] = *opts.audio_mic_volume;
  }
  if (opts.audio_change_default_mic.has_value()) {
    audio["changeDefaultMic"] = *opts.audio_change_default_mic;
  }
  return nlohmann::json{{"audio", std::move(audio)}};
}

nlohmann::json BuildStreamConfigJson(const CliOptions& opts) {
  nlohmann::json game = nlohmann::json::object();
  if (!opts.codec.empty()) {
    if (opts.codec == "hevc10") {
      game["codec"] = "hevc";
      game["bitDepth"] = 10;
    } else {
      game["codec"] = opts.codec;
      game["bitDepth"] = 8;
    }
  }
  if (opts.bitrate_mbps.has_value()) {
    game["bitrateMbps"] = *opts.bitrate_mbps;
  }
  return nlohmann::json{{"game", std::move(game)}};
}

CommandResult RunStatusCommand(const CliOptions& opts, const CliRuntimeConfig& runtime) {
  const std::string ep = EndpointLabel(opts);

  // Prefer the daemon's read-only ControlShimServer when querying the default local daemon
  // (or an explicit test shim override) so `status` never competes with openpico-connect GUI
  // for the singleton PICOConnectExternal IPC slot.
  const bool try_shim = !runtime.control_shim_override.empty() ||
                        (opts.tcp_endpoint.empty() && opts.pipe_path.empty());
  if (try_shim) {
    const std::string shim_path = runtime.control_shim_override.empty()
                                      ? std::string(kDefaultControlShimPath)
                                      : runtime.control_shim_override;
    const auto shim =
        QueryControlShimStatus(shim_path, std::chrono::milliseconds{opts.timeout_ms});
    if (shim.has_value() && shim->running) {
      const std::string resolved_ep = shim->pipe_path.empty() ? ep : shim->pipe_path;
      CommandResult out{};
      out.exit_code = kExitOk;
      out.json_output = {
          {"online", true},
          {"endpoint", resolved_ep},
          {"control_shim", shim_path},
          {"transport", "ControlShim"},
          {"primary_client_busy", shim->primary_client_attached},
          {"service_id", shim->service_id},
          {"service_version", shim->service_version},
          {"manual_detect_port", shim->manual_detect_port},
          {"major_service_port", shim->major_service_port},
          {"frame_socket_path", shim->frame_socket_path},
          {"local_clients", shim->local_clients},
          {"connected_peers", shim->connected_peers},
          {"session_active", shim->session_active},
          {"peers", shim->peers},
      };
      if (!shim->connect_state.empty()) {
        out.json_output["connect_state"] = shim->connect_state;
      }
      if (!shim->encoder_backend.empty()) {
        out.json_output["encoder_backend"] = shim->encoder_backend;
      }

      std::ostringstream oss;
      oss << "Daemon Status  : ONLINE\n"
          << "Endpoint       : " << resolved_ep << " (ControlShim)\n"
          << "Service ID     : "
          << (shim->service_id.empty() ? "(not reported)" : shim->service_id) << "\n"
          << "Service Version: "
          << (shim->service_version.empty() ? "(not reported)" : shim->service_version) << "\n"
          << "Primary Client : " << (shim->primary_client_attached ? "attached" : "idle")
          << " (local_clients=" << shim->local_clients << ")\n"
          << "Connected Peers: " << shim->connected_peers << "\n";
      if (shim->manual_detect_port != 0U) {
        oss << "Manual Port    : " << shim->manual_detect_port << "\n";
      }
      if (!shim->frame_socket_path.empty()) {
        oss << "Frame IPC      : " << shim->frame_socket_path << "\n";
      }
      if (shim->session_active) {
        oss << "Session Active : yes\n";
      }
      out.human_output = oss.str();
      return out;
    }
  }

  struct StatusCollector {
    std::mutex mutex;
    uint32_t manual_detect_port = 0U;
    std::vector<nlohmann::json> peers;
    std::vector<std::string> events_seen;
  };
  auto collector = std::make_shared<StatusCollector>();

  client::PicoConnectExternalCallbacks cbs{};
  cbs.on_json_event = [collector](std::string_view type, std::string_view json) {
    std::lock_guard<std::mutex> lock(collector->mutex);
    collector->events_seen.emplace_back(type);
    const auto parsed = nlohmann::json::parse(json.begin(), json.end(), nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) {
      return;
    }
    if (type == "ManualDetectInfoEvent") {
      if (const auto it = parsed.find("port"); it != parsed.end() && it->is_number_unsigned()) {
        const uint64_t v = it->get<uint64_t>();
        if (v <= 65535ULL) {
          collector->manual_detect_port = static_cast<uint32_t>(v);
        }
      }
    } else if (type == "UpdateDeviceStateEvent") {
      collector->peers.push_back(parsed);
    } else if (type == "UpdateExternalDeviceListEvent") {
      if (const auto it = parsed.find("deviceList"); it != parsed.end() && it->is_array()) {
        for (const auto& item : *it) {
          collector->peers.push_back(item);
        }
      } else if (const auto it2 = parsed.find("device_list");
                 it2 != parsed.end() && it2->is_array()) {
        for (const auto& item : *it2) {
          collector->peers.push_back(item);
        }
      }
    }
  };

  client::PICOConnectExternal ext(BuildClientConfig(opts), std::move(cbs));
  const common::Result res =
      ext.ConnectToServiceSync(std::chrono::milliseconds{opts.timeout_ms});

  CommandResult out{};
  if (!res.ok()) {
    if (res == common::errors::service::kClientExisted) {
      out.exit_code = kExitOk;
      out.json_output = {
          {"online", true},
          {"endpoint", ep},
          {"transport", opts.tcp_endpoint.empty() ? "LocalStream" : "Tcp"},
          {"primary_client_busy", true},
          {"error_code", res.code()},
          {"note", "Primary PICOConnectExternal IPC slot is held by an active client"},
          {"peers", nlohmann::json::array()},
      };
      out.human_output =
          "Daemon Status  : ONLINE (primary IPC slot held by openpico-connect GUI)\n"
          "Endpoint       : " +
          ep + "\n";
      return out;
    }
    out.exit_code = opts.require_online ? kExitError : kExitOk;
    out.json_output = {
        {"online", false},
        {"endpoint", ep},
        {"primary_client_busy", false},
        {"error_code", res.code()},
        {"error", std::string(res.description())},
        {"peers", nlohmann::json::array()},
    };
    out.human_output = "Daemon Status : OFFLINE\nEndpoint      : " + ep + "\nReason        : " +
                       std::string(res.description()) + "\n";
    return out;
  }

  // Brief drain window to receive initial post-connect server notifications if sent.
  std::this_thread::sleep_for(std::chrono::milliseconds{40});

  const std::string client_id = ext.GetClientId();
  const std::string service_id = ext.GetServiceId();
  const std::string service_version = ext.GetServiceVersion();
  const std::string transport_mode =
      std::string(client::ToString(ext.Client()->Mode()));
  (void)ext.DisconnectFromService();

  uint32_t manual_port = 0U;
  std::vector<nlohmann::json> peers;
  {
    std::lock_guard<std::mutex> lock(collector->mutex);
    manual_port = collector->manual_detect_port;
    peers = collector->peers;
  }

  out.exit_code = kExitOk;
  out.json_output = {
      {"online", true},
      {"endpoint", ep},
      {"transport", transport_mode},
      {"primary_client_busy", false},
      {"client_id", client_id},
      {"service_id", service_id},
      {"service_version", service_version},
      {"manual_detect_port", manual_port},
      {"peers", peers},
  };

  std::ostringstream oss;
  oss << "Daemon Status  : ONLINE\n"
      << "Endpoint       : " << ep << " (" << transport_mode << ")\n"
      << "Client ID      : " << client_id << "\n"
      << "Service ID     : " << (service_id.empty() ? "(not reported)" : service_id) << "\n"
      << "Service Version: "
      << (service_version.empty() ? "(not reported)" : service_version) << "\n"
      << "Connected Peers: " << peers.size() << "\n";
  if (manual_port != 0U) {
    oss << "Manual Port    : " << manual_port << "\n";
  }
  out.human_output = oss.str();
  return out;
}

CommandResult RunConnectCommand(const CliOptions& opts) {
  client::PICOConnectExternal ext(BuildClientConfig(opts));
  const common::Result conn_res =
      ext.ConnectToServiceSync(std::chrono::milliseconds{opts.timeout_ms});
  if (!conn_res.ok()) {
    return MakeConnectErrorResult("connect", opts, conn_res);
  }

  // If a pairing token was supplied, apply WP-3/WP-8 flat connect verification config first.
  if (!opts.token.empty()) {
    const nlohmann::json cfg_json = {
        {"connect",
         {
             {"verification", true},
             {"token", opts.token},
         }},
    };
    const common::Result cfg_res = ext.SetConnectConfig(cfg_json.dump());
    if (!cfg_res.ok()) {
      (void)ext.DisconnectFromService();
      return MakeSendErrorResult("connect", opts, cfg_res);
    }
  }

  const std::string peer_addr =
      opts.port != 0U ? (opts.ip + ":" + std::to_string(opts.port)) : opts.ip;
  const auto local_ips = base::GetLocalIps(/*include_virtual=*/false);
  const std::string local_addr = local_ips.empty() ? "" : local_ips.front();

  ps_rpc::pico_connect::ConnectToExternalDeviceRequest req;
  common::cvt::ToProto(MakeLocalDeviceInfo(), req.mutable_external_device_info());
  req.set_connection_type(ps_rpc::kConnectionTcp);
  req.set_local_address(local_addr);
  req.set_peer_address(peer_addr);
  if (!opts.device_id.empty()) {
    req.mutable_hmd_device_info()->set_device_id(opts.device_id);
  }

  const common::Result send_res = ext.SendProtoEvent(req);
  const std::string client_id = ext.GetClientId();
  (void)ext.DisconnectFromService();
  if (!send_res.ok()) {
    return MakeSendErrorResult("connect", opts, send_res);
  }

  CommandResult out{};
  out.exit_code = kExitOk;
  out.json_output = {
      {"ok", true},
      {"command", "connect"},
      {"client_id", client_id},
      {"peer_address", peer_addr},
      {"local_address", local_addr},
      {"token_configured", !opts.token.empty()},
      {"event_type", "ConnectToExternalDeviceRequest"},
  };
  out.human_output = "Sent ConnectToExternalDeviceRequest for " + peer_addr + "\n";
  return out;
}

CommandResult RunDisconnectCommand(const CliOptions& opts) {
  client::PICOConnectExternal ext(BuildClientConfig(opts));
  const common::Result conn_res =
      ext.ConnectToServiceSync(std::chrono::milliseconds{opts.timeout_ms});
  if (!conn_res.ok()) {
    return MakeConnectErrorResult("disconnect", opts, conn_res);
  }

  common::DeviceInfo hmd{};
  hmd.device_id = opts.device_id;
  const common::Result reason(0U, opts.reason);
  const common::Result send_res = ext.DisconnectPeerDevice(
      hmd, MakeLocalDeviceInfo(), common::ConnectionType::kTcp, reason);
  const std::string client_id = ext.GetClientId();
  (void)ext.DisconnectFromService();
  if (!send_res.ok()) {
    return MakeSendErrorResult("disconnect", opts, send_res);
  }

  CommandResult out{};
  out.exit_code = kExitOk;
  out.json_output = {
      {"ok", true},
      {"command", "disconnect"},
      {"client_id", client_id},
      {"device_id", opts.device_id},
      {"reason", opts.reason},
      {"event_type", "DisconnectFromPeerDeviceRequest"},
  };
  out.human_output = "Sent DisconnectFromPeerDeviceRequest" +
                     (opts.device_id.empty() ? "" : (" for device '" + opts.device_id + "'")) +
                     "\n";
  return out;
}

CommandResult RunPairCommand(const CliOptions& opts) {
  client::PICOConnectExternal ext(BuildClientConfig(opts));
  const common::Result conn_res =
      ext.ConnectToServiceSync(std::chrono::milliseconds{opts.timeout_ms});
  if (!conn_res.ok()) {
    return MakeConnectErrorResult("pair", opts, conn_res);
  }

  const bool accept = (opts.pair_action == PairAction::kConfirm);
  common::DeviceInfo hmd{};
  hmd.device_id = opts.device_id.empty() ? opts.request_id : opts.device_id;
  const common::ConnectionType conn_type =
      opts.connection_type == "usb" ? common::ConnectionType::kUsb
                                    : common::ConnectionType::kTcp;
  const nlohmann::json cfg_meta = {{"request_id", opts.request_id}};

  const common::Result send_res = ext.RespondWirelessConfirm(
      hmd, MakeLocalDeviceInfo(), conn_type, accept, cfg_meta.dump());
  const std::string client_id = ext.GetClientId();
  (void)ext.DisconnectFromService();
  if (!send_res.ok()) {
    return MakeSendErrorResult("pair", opts, send_res);
  }

  const std::string action_str = accept ? "confirm" : "reject";
  CommandResult out{};
  out.exit_code = kExitOk;
  out.json_output = {
      {"ok", true},
      {"command", "pair"},
      {"action", action_str},
      {"client_id", client_id},
      {"request_id", opts.request_id},
      {"device_id", hmd.device_id},
      {"accepted", accept},
      {"event_type", "ConnectToExternalDeviceResponse"},
  };
  out.human_output = "Sent wireless pairing " + action_str + " for request '" +
                     opts.request_id + "'\n";
  return out;
}

CommandResult RunStreamCommand(const CliOptions& opts) {
  client::PICOConnectExternal ext(BuildClientConfig(opts));
  const common::Result conn_res =
      ext.ConnectToServiceSync(std::chrono::milliseconds{opts.timeout_ms});
  if (!conn_res.ok()) {
    return MakeConnectErrorResult("stream", opts, conn_res);
  }

  const std::string client_id = ext.GetClientId();
  if (opts.stream_action == StreamAction::kStart) {
    if (!opts.codec.empty() || opts.bitrate_mbps.has_value()) {
      const nlohmann::json cfg_json = BuildStreamConfigJson(opts);
      const common::Result cfg_res = ext.SetConnectConfig(cfg_json.dump());
      if (!cfg_res.ok()) {
        (void)ext.DisconnectFromService();
        return MakeSendErrorResult("stream start", opts, cfg_res);
      }
    }

    client::DesktopDisplayStreamParam param{};
    param.display_id = opts.display_id.empty() ? "0" : opts.display_id;
    param.width = static_cast<float>(opts.width.value_or(1920));
    param.height = static_cast<float>(opts.height.value_or(1080));
    param.frame_rate = opts.fps.value_or(60);
    param.bitrate_kbps = opts.bitrate_mbps.value_or(60) * 1000;

    const std::array<client::DesktopDisplayStreamParam, 1> params{param};
    const common::Result send_res = ext.StartDesktopStreaming(opts.request_id, params);
    (void)ext.DisconnectFromService();
    if (!send_res.ok()) {
      return MakeSendErrorResult("stream start", opts, send_res);
    }

    CommandResult out{};
    out.exit_code = kExitOk;
    out.json_output = {
        {"ok", true},
        {"command", "stream"},
        {"action", "start"},
        {"client_id", client_id},
        {"display_id", param.display_id},
        {"codec", opts.codec.empty() ? "default" : opts.codec},
        {"bitrate_kbps", param.bitrate_kbps},
        {"fps", param.frame_rate},
        {"width", static_cast<int32_t>(param.width)},
        {"height", static_cast<int32_t>(param.height)},
        {"event_type", "StartDisplayStreamingRequest"},
    };
    out.human_output = "Sent StartDisplayStreamingRequest (display=" + param.display_id +
                       ", fps=" + std::to_string(param.frame_rate) +
                       ", bitrate=" + std::to_string(param.bitrate_kbps / 1000) + " Mbps)\n";
    return out;
  }

  std::vector<std::string> ids;
  if (!opts.display_id.empty()) {
    ids.push_back(opts.display_id);
  }
  const common::Result send_res =
      ext.StopDesktopStreaming(opts.request_id, ids.empty(), ids);
  (void)ext.DisconnectFromService();
  if (!send_res.ok()) {
    return MakeSendErrorResult("stream stop", opts, send_res);
  }

  CommandResult out{};
  out.exit_code = kExitOk;
  out.json_output = {
      {"ok", true},
      {"command", "stream"},
      {"action", "stop"},
      {"client_id", client_id},
      {"stop_all", ids.empty()},
      {"display_ids", ids},
      {"event_type", "StopDisplayStreamingRequest"},
  };
  out.human_output = "Sent StopDisplayStreamingRequest (" +
                     (ids.empty() ? "all displays" : ("display=" + opts.display_id)) + ")\n";
  return out;
}

CommandResult RunAudioCommand(const CliOptions& opts) {
  client::PICOConnectExternal ext(BuildClientConfig(opts));
  const common::Result conn_res =
      ext.ConnectToServiceSync(std::chrono::milliseconds{opts.timeout_ms});
  if (!conn_res.ok()) {
    return MakeConnectErrorResult("audio", opts, conn_res);
  }

  const nlohmann::json audio_cfg = BuildAudioConfigJson(opts);
  const common::Result send_res = ext.SetConnectConfig(audio_cfg.dump());
  const std::string client_id = ext.GetClientId();
  (void)ext.DisconnectFromService();
  if (!send_res.ok()) {
    return MakeSendErrorResult("audio", opts, send_res);
  }

  CommandResult out{};
  out.exit_code = kExitOk;
  out.json_output = {
      {"ok", true},
      {"command", "audio"},
      {"client_id", client_id},
      {"config", audio_cfg},
      {"event_type", "ChangeConfigEvent"},
  };
  out.human_output = "Sent audio ChangeConfigEvent: " + audio_cfg.dump() + "\n";
  return out;
}

CommandResult RunSendEventCommand(const CliOptions& opts) {
  client::PICOConnectExternal ext(BuildClientConfig(opts));
  const common::Result conn_res =
      ext.ConnectToServiceSync(std::chrono::milliseconds{opts.timeout_ms});
  if (!conn_res.ok()) {
    return MakeConnectErrorResult("send-event", opts, conn_res);
  }

  const common::Result send_res = ext.SendJsonEvent(opts.event_type, opts.event_payload);
  const std::string client_id = ext.GetClientId();
  (void)ext.DisconnectFromService();
  if (!send_res.ok()) {
    return MakeSendErrorResult("send-event", opts, send_res);
  }

  CommandResult out{};
  out.exit_code = kExitOk;
  out.json_output = {
      {"ok", true},
      {"command", "send-event"},
      {"client_id", client_id},
      {"event_type", opts.event_type},
      {"payload_bytes", opts.event_payload.size()},
  };
  out.human_output = "Sent event '" + opts.event_type + "' (" +
                     std::to_string(opts.event_payload.size()) + " bytes)\n";
  return out;
}

}  // namespace openpico::cli
