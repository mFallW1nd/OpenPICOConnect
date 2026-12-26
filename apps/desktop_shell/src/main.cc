#include <spdlog/spdlog.h>
#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>

#include "openpico/shell/asset_resolver.h"
#include "openpico/shell/client_sdk_service_bridge.h"
#include "openpico/shell/connect_core_adapter.h"
#include "openpico/shell/desktop_orchestrator.h"
#include "openpico/shell/ipc_channels.h"
#include "openpico/shell/preload_script.h"
#include "openpico/shell/service_supervisor.h"
#include "openpico/shell/settings_store.h"
#include "openpico/shell/shell_window.h"

namespace {

using openpico::shell::AssetResolver;
using openpico::shell::BuildPreloadScript;
using openpico::shell::DesktopOrchestrator;
using openpico::shell::IUiEventSink;
using openpico::shell::LinuxServiceSupervisor;
using openpico::shell::OrchestratorConfig;
using openpico::shell::RealConnectCoreAdapter;
using openpico::shell::SettingsStore;
using openpico::shell::ShellAppOptions;
using openpico::shell::ShellWindow;
using openpico::shell::ShellWindowCommand;

class HeadlessSmokeSink final : public IUiEventSink {
 public:
  void EmitIpcEvent(std::string_view /*channel*/, const nlohmann::json& /*args_array*/) override {
    ++ipc_events_;
  }
  void EmitLinuxEvent(std::string_view /*event_name*/, const nlohmann::json& /*payload*/) override {
    ++linux_events_;
  }
  void OnTrayStateChanged(bool /*connected*/, bool /*is_usb*/,
                          std::string_view /*device_name*/) override {}
  void OnWindowCommand(ShellWindowCommand /*command*/) override {}
  void OpenExternalUrl(std::string_view /*url*/) override {}
  std::filesystem::path ChooseLogExportPath(std::string_view /*title*/,
                                            std::string_view /*filename*/) override {
    return {};
  }
  std::filesystem::path ChooseSteamVrDirectory(std::string_view /*current_path*/) override {
    return {};
  }

  size_t ipc_events_ = 0;
  size_t linux_events_ = 0;
};

void PrintUsage() {
  std::cout << "Usage: openpico-connect [OPTIONS]\n"
            << "Options:\n"
            << "  --version, -v          Print version and exit\n"
            << "  --help, -h             Show this help message\n"
            << "  --smoke-test           Run headless orchestrator & asset smoke test\n"
            << "  --ui-dir <dir>         Override static UI dist directory\n"
            << "  --config-dir <dir>     Override XDG config directory\n"
            << "  --log-dir <dir>        Override log directory\n"
            << "  --pipe-path <path>     Override openpico-server IPC socket path\n"
            << "  --offscreen            Launch offscreen VR overlay page (880x600)\n"
            << "  --open-as-hidden       Start minimized to system tray\n"
            << "  --devtools             Enable WebKitGTK inspector\n";
}

int RunHeadlessSmokeTest(const ShellAppOptions& opts) {
  const auto ui_dir = AssetResolver::DiscoverUiDir(opts.ui_dir, opts.executable_path);
  AssetResolver resolver(ui_dir);
  if (!resolver.HasIndexHtml()) {
    std::cerr << "[smoke-test] FAIL: index.html not found in UI dir: " << ui_dir.string() << "\n";
    return 1;
  }
  const auto index_asset = resolver.LoadUri("openpico://app/index.html");
  if (!index_asset.has_value() || index_asset->bytes.empty()) {
    std::cerr << "[smoke-test] FAIL: failed to load openpico://app/index.html\n";
    return 1;
  }
  if (resolver.ResolveUriPath("openpico://app/../etc/passwd").has_value()) {
    std::cerr << "[smoke-test] FAIL: path traversal was not rejected\n";
    return 1;
  }

  const std::string preload = BuildPreloadScript();
  if (preload.find("window, 'apis'") == std::string::npos ||
      preload.find("window, 'openpicoLinux'") == std::string::npos) {
    std::cerr << "[smoke-test] FAIL: preload script missing window.apis / openpicoLinux\n";
    return 1;
  }

  std::error_code ec;
  const std::filesystem::path temp_root =
      opts.config_dir.empty()
          ? (std::filesystem::temp_directory_path(ec) /
             ("openpico_smoke_" + std::to_string(static_cast<long long>(::getpid()))))
          : opts.config_dir;
  const bool cleanup_temp = opts.config_dir.empty();
  const std::filesystem::path log_dir =
      opts.log_dir.empty() ? (temp_root / "logs") : opts.log_dir;

  HeadlessSmokeSink sink;
  OrchestratorConfig cfg{};
  cfg.config_dir = temp_root;
  cfg.log_dir = log_dir;
  cfg.opened_by_system = opts.open_as_hidden;
  cfg.app_version = std::string(openpico::shell::kAppVersion);

  DesktopOrchestrator orch(std::make_unique<SettingsStore>(temp_root),
                           std::make_unique<RealConnectCoreAdapter>(),
                           std::make_unique<LinuxServiceSupervisor>(), &sink, cfg);

  const bool started = orch.Start(1000);
  const auto ver = orch.HandleInvoke("get-app-version", nlohmann::json::array());
  const auto lang = orch.HandleInvoke("get-language", nlohmann::json::array());
  const auto login = orch.HandleInvoke("get-login-status", nlohmann::json::array());
  const auto diag = orch.HandleInvoke("linux:get-diagnostics", nlohmann::json::array());
  orch.HandleSend("renderer-ready", nlohmann::json::array());
  orch.Tick(2000);
  orch.Shutdown();

  if (cleanup_temp) {
    std::filesystem::remove_all(temp_root, ec);
  }

  if (!started || !ver.ok || ver.value != openpico::shell::kAppVersion || !lang.ok || !login.ok ||
      !diag.ok || sink.ipc_events_ < 8) {
    std::cerr << "[smoke-test] FAIL: orchestrator self-check failed (started=" << started
              << ", ipc_events=" << sink.ipc_events_ << ")\n";
    return 1;
  }

  std::cout << "[smoke-test] PASS: ui_dir=" << ui_dir.string()
            << " index_bytes=" << index_asset->bytes.size()
            << " preload_bytes=" << preload.size()
            << " app_version=" << ver.value.get<std::string>()
            << " ipc_events=" << sink.ipc_events_ << "\n";
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  ShellAppOptions options{};
  if (argc > 0 && argv[0] != nullptr) {
    std::error_code ec;
    options.executable_path = std::filesystem::weakly_canonical(argv[0], ec);
  }

  bool show_version = false;
  bool show_help = false;
  bool smoke_test = false;

  for (int i = 1; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (arg == "--version" || arg == "-v") {
      show_version = true;
    } else if (arg == "--help" || arg == "-h") {
      show_help = true;
    } else if (arg == "--smoke-test") {
      smoke_test = true;
    } else if (arg == "--offscreen") {
      options.offscreen = true;
    } else if (arg == "--open-as-hidden" || arg == "--openAsHidden") {
      options.open_as_hidden = true;
    } else if (arg == "--devtools") {
      options.enable_devtools = true;
    } else if (arg == "--ui-dir" && i + 1 < argc) {
      options.ui_dir = argv[++i];
    } else if (arg == "--config-dir" && i + 1 < argc) {
      options.config_dir = argv[++i];
    } else if (arg == "--log-dir" && i + 1 < argc) {
      options.log_dir = argv[++i];
    } else if (arg == "--pipe-path" && i + 1 < argc) {
      options.pipe_path = argv[++i];
    } else {
      std::cerr << "Unknown option: " << arg << "\n";
      PrintUsage();
      return 2;
    }
  }

  if (show_version) {
    std::cout << "openpico-connect " << openpico::shell::kProjectVersion
              << " (protocol " << openpico::shell::kAppVersion << ")\n";
    return 0;
  }
  if (show_help) {
    PrintUsage();
    return 0;
  }
  if (smoke_test) {
    return RunHeadlessSmokeTest(options);
  }

  // Wire libs/capture's service bridge directly to libs/client_sdk::PICOConnectExternal
  // so openpico-connect attaches to openpico-server over /tmp/pico_connect_pipe.
  openpico::shell::RegisterClientSdkServiceBridgeFactory(options.pipe_path);

  ShellWindow shell(std::move(options));
  return shell.Run(argc, argv);
}
