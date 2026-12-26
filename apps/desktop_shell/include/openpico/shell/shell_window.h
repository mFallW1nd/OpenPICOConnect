#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>

#include "openpico/shell/cli_args.h"
#include "openpico/shell/desktop_orchestrator.h"
#include "openpico/shell/tray_icon.h"
#include "openpico/shell/webkit_bridge.h"

typedef struct _GtkApplication GtkApplication;
typedef struct _GtkWidget GtkWidget;
typedef union _GdkEvent GdkEvent;
typedef struct _GdkEventButton GdkEventButton;
typedef struct _GdkEventKey GdkEventKey;

namespace openpico::shell {

// Native GTK3 + WebKitGTK-4.1 + Ayatana AppIndicator3 desktop application host.
class ShellWindow final : public IUiEventSink {
 public:
  explicit ShellWindow(ShellAppOptions options);
  ~ShellWindow() override;

  ShellWindow(const ShellWindow&) = delete;
  ShellWindow& operator=(const ShellWindow&) = delete;

  // Runs the GTK3 application main loop; returns process exit code.
  int Run(int argc, char** argv);

  // IUiEventSink overrides.
  void EmitIpcEvent(std::string_view channel, const nlohmann::json& args_array) override;
  void EmitLinuxEvent(std::string_view event_name, const nlohmann::json& payload) override;
  void OnTrayStateChanged(bool connected, bool is_usb, std::string_view device_name) override;
  void OnThemeBackgroundChanged(bool dark) override;
  void OnLanguageChanged(std::string_view locale) override;
  void OnWindowCommand(ShellWindowCommand command) override;
  void OpenExternalUrl(std::string_view url) override;
  std::filesystem::path ChooseLogExportPath(std::string_view dialog_title,
                                            std::string_view default_filename) override;
  std::filesystem::path ChooseSteamVrDirectory(std::string_view current_path) override;

  struct SharedState {
    std::mutex mutex;
    bool alive = true;
    ShellWindow* self = nullptr;
  };

 private:
  void OnActivate(GtkApplication* app);
  void OnShutdown();
  void ToggleWindowVisibility();
  void StartWindowDrag();
  void ExecuteWindowCommandOnMainThread(ShellWindowCommand command);
  static int64_t MonotonicNowMs();

  static void OnActivateStatic(GtkApplication* app, void* user_data);
  static void OnShutdownStatic(GtkApplication* app, void* user_data);
  static int OnDeleteEventStatic(GtkWidget* widget, GdkEvent* event, void* user_data);
  static int OnKeyPressStatic(GtkWidget* widget, GdkEventKey* event, void* user_data);
  static int OnWebViewButtonPressStatic(GtkWidget* widget, GdkEventButton* event,
                                        void* user_data);
  static int OnTickTimerStatic(void* user_data);
  static int OnSigintStatic(void* user_data);
  static int OnSigtermStatic(void* user_data);

  ShellAppOptions options_;
  GtkApplication* app_ = nullptr;
  GtkWidget* window_ = nullptr;
  uint32_t tick_timer_id_ = 0;
  uint32_t sigint_source_id_ = 0;
  uint32_t sigterm_source_id_ = 0;
  bool has_last_button_press_ = false;
  uint32_t last_button_press_time_ = 0;
  double last_button_press_x_root_ = 0.0;
  double last_button_press_y_root_ = 0.0;

  std::unique_ptr<DesktopOrchestrator> orchestrator_;
  std::unique_ptr<WebKitBridge> webkit_bridge_;
  std::unique_ptr<TrayIcon> tray_icon_;
  std::shared_ptr<SharedState> state_;
};

}  // namespace openpico::shell
