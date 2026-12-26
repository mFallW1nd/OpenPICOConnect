#pragma once

#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

typedef struct _AppIndicator AppIndicator;
typedef struct _GtkWidget GtkWidget;

namespace openpico::shell {

struct TrayCallbacks {
  std::function<void()> on_toggle_visibility;
  std::function<void()> on_disconnect;
  std::function<void()> on_quit;
};

// Optional Ayatana / legacy AppIndicator3 system tray integration for Linux desktops.
class TrayIcon {
 public:
  explicit TrayIcon(TrayCallbacks callbacks);
  ~TrayIcon();

  TrayIcon(const TrayIcon&) = delete;
  TrayIcon& operator=(const TrayIcon&) = delete;

  // Initializes AppIndicator3 and its GTK menu (GTK main thread); returns false if unavailable.
  bool Initialize();

  // Thread-safe status update reflecting HMD connection state.
  void UpdateConnectionState(bool connected, bool is_usb, std::string_view device_name);

  // Thread-safe tray menu language update (e.g. "zh-Hans-CN", "en-US").
  void SetLanguage(std::string_view locale);

  void Dispose();

  struct SharedState {
    std::mutex mutex;
    bool alive = true;
    bool initialized = false;
    TrayIcon* tray = nullptr;
  };

 private:
#if defined(OPENPICO_HAS_APPINDICATOR) && OPENPICO_HAS_APPINDICATOR
  void ApplyConnectionStateOnMainThread(bool connected, bool is_usb,
                                        const std::string& device_name);
  void ApplyLanguageOnMainThread(const std::string& locale);
  void ApplyMenuLabelsOnMainThread();

  static void OnToggleActivated(GtkWidget* item, void* user_data);
  static void OnDisconnectActivated(GtkWidget* item, void* user_data);
  static void OnQuitActivated(GtkWidget* item, void* user_data);

  TrayCallbacks callbacks_;
  AppIndicator* indicator_ = nullptr;
  GtkWidget* menu_ = nullptr;
  GtkWidget* show_item_ = nullptr;
  GtkWidget* status_item_ = nullptr;
  GtkWidget* disconnect_item_ = nullptr;
  GtkWidget* quit_item_ = nullptr;
  bool connected_ = false;
  bool is_usb_ = false;
  std::string device_name_;
  std::string locale_ = "zh-Hans-CN";
#endif
  std::shared_ptr<SharedState> state_;
};

}  // namespace openpico::shell
