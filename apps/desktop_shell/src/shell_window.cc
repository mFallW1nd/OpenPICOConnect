#include "openpico/shell/shell_window.h"

#include <gdk/gdkkeysyms.h>
#include <glib-unix.h>
#include <gtk/gtk.h>
#include <spdlog/spdlog.h>

#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdlib>
#include <utility>

#include "openpico/shell/asset_resolver.h"
#include "openpico/shell/connect_core_adapter.h"
#include "openpico/shell/ipc_channels.h"
#include "openpico/shell/service_supervisor.h"
#include "openpico/shell/settings_store.h"

namespace openpico::shell {

namespace {

struct WindowCmdTask {
  std::shared_ptr<ShellWindow::SharedState> state;
  ShellWindowCommand cmd = ShellWindowCommand::kShowAndFocus;
};

void DestroyWindowCmdTask(gpointer data) {
  std::unique_ptr<WindowCmdTask> owned(static_cast<WindowCmdTask*>(data));
}

}  // namespace

ShellWindow::ShellWindow(ShellAppOptions options)
    : options_(std::move(options)),
      state_(std::make_shared<SharedState>()) {
  state_->self = this;
}

ShellWindow::~ShellWindow() {
  OnShutdown();
}

int ShellWindow::Run(int argc, char** argv) {
  if (!options_.offscreen) {
    // Match StartupWMClass=openpico-connect in openpico-connect.desktop for GNOME/Wayland dock.
    g_set_prgname("openpico-connect");
  }
  const std::string app_id =
      options_.offscreen ? "org.openpicoconnect.Overlay" : std::string(kGtkAppId);
  const GApplicationFlags flags =
      options_.offscreen ? G_APPLICATION_NON_UNIQUE : G_APPLICATION_DEFAULT_FLAGS;

  app_ = gtk_application_new(app_id.c_str(), flags);
  if (app_ == nullptr) {
    spdlog::error("ShellWindow: failed to create GtkApplication");
    return 1;
  }

  g_signal_connect(app_, "activate", G_CALLBACK(&ShellWindow::OnActivateStatic), this);
  g_signal_connect(app_, "shutdown", G_CALLBACK(&ShellWindow::OnShutdownStatic), this);

  sigint_source_id_ = g_unix_signal_add(SIGINT, &ShellWindow::OnSigintStatic, this);
  sigterm_source_id_ = g_unix_signal_add(SIGTERM, &ShellWindow::OnSigtermStatic, this);

  // Pass only argv[0] to GTK so custom OpenPICOConnect CLI flags don't trip GApplication.
  char* gtk_argv[2] = {argc > 0 ? argv[0] : const_cast<char*>("openpico-connect"), nullptr};
  const int status = g_application_run(G_APPLICATION(app_), 1, gtk_argv);

  g_object_unref(app_);
  app_ = nullptr;
  return status;
}

void ShellWindow::EmitIpcEvent(std::string_view channel, const nlohmann::json& args_array) {
  if (webkit_bridge_) {
    webkit_bridge_->EmitIpcEvent(channel, args_array);
  }
}

void ShellWindow::EmitLinuxEvent(std::string_view event_name, const nlohmann::json& payload) {
  if (webkit_bridge_) {
    webkit_bridge_->EmitLinuxEvent(event_name, payload);
  }
}

void ShellWindow::OnTrayStateChanged(bool connected, bool is_usb, std::string_view device_name) {
  if (tray_icon_) {
    tray_icon_->UpdateConnectionState(connected, is_usb, device_name);
  }
}

void ShellWindow::OnThemeBackgroundChanged(bool dark) {
  if (webkit_bridge_) {
    webkit_bridge_->SetBackgroundDark(dark);
  }
}

void ShellWindow::OnLanguageChanged(std::string_view locale) {
  if (tray_icon_) {
    tray_icon_->SetLanguage(locale);
  }
}

void ShellWindow::OnWindowCommand(ShellWindowCommand command) {
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (!state_->alive) {
      return;
    }
  }
  auto task = std::make_unique<WindowCmdTask>(WindowCmdTask{state_, command});
  g_idle_add_full(
      G_PRIORITY_DEFAULT_IDLE,
      [](gpointer data) -> gboolean {
        auto* t = static_cast<WindowCmdTask*>(data);
        if (t != nullptr && t->state) {
          ShellWindow* self = nullptr;
          {
            std::lock_guard<std::mutex> lock(t->state->mutex);
            if (t->state->alive) {
              self = t->state->self;
            }
          }
          if (self != nullptr) {
            self->ExecuteWindowCommandOnMainThread(t->cmd);
          }
        }
        return G_SOURCE_REMOVE;
      },
      task.release(), &DestroyWindowCmdTask);
}

void ShellWindow::OpenExternalUrl(std::string_view url) {
  if (window_ == nullptr) {
    return;
  }
  const std::string url_str(url);
  GError* err = nullptr;
  if (!gtk_show_uri_on_window(GTK_WINDOW(window_), url_str.c_str(), GDK_CURRENT_TIME, &err)) {
    if (err != nullptr) {
      spdlog::warn("ShellWindow: failed to open external URL '{}': {}", url_str, err->message);
      g_error_free(err);
    }
  }
}

std::filesystem::path ShellWindow::ChooseLogExportPath(std::string_view dialog_title,
                                                       std::string_view default_filename) {
  if (window_ == nullptr) {
    return {};
  }
  const std::string title(dialog_title.empty() ? "Export OpenPICOConnect Logs" : dialog_title);
  const std::string def_name(default_filename.empty() ? "OpenPICOConnect_logs.tar.gz"
                                                      : default_filename);
  GtkFileChooserNative* native = gtk_file_chooser_native_new(
      title.c_str(), GTK_WINDOW(window_), GTK_FILE_CHOOSER_ACTION_SAVE, "_Save", "_Cancel");
  if (native == nullptr) {
    return {};
  }
  gtk_file_chooser_set_do_overwrite_confirmation(GTK_FILE_CHOOSER(native), TRUE);
  gtk_file_chooser_set_current_name(GTK_FILE_CHOOSER(native), def_name.c_str());

  std::filesystem::path chosen;
  if (gtk_native_dialog_run(GTK_NATIVE_DIALOG(native)) == GTK_RESPONSE_ACCEPT) {
    gchar* path_cstr = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(native));
    if (path_cstr != nullptr) {
      chosen = path_cstr;
      g_free(path_cstr);
    }
  }
  g_object_unref(native);
  return chosen;
}

std::filesystem::path ShellWindow::ChooseSteamVrDirectory(std::string_view current_path) {
  if (window_ == nullptr) {
    return {};
  }
  GtkFileChooserNative* native = gtk_file_chooser_native_new(
      "Select SteamVR Directory", GTK_WINDOW(window_), GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER,
      "_Select", "_Cancel");
  if (native == nullptr) {
    return {};
  }
  if (!current_path.empty()) {
    const std::string cur(current_path);
    gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(native), cur.c_str());
  }

  std::filesystem::path chosen;
  if (gtk_native_dialog_run(GTK_NATIVE_DIALOG(native)) == GTK_RESPONSE_ACCEPT) {
    gchar* path_cstr = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(native));
    if (path_cstr != nullptr) {
      chosen = path_cstr;
      g_free(path_cstr);
    }
  }
  g_object_unref(native);
  return chosen;
}

void ShellWindow::OnActivate(GtkApplication* app) {
  if (window_ != nullptr) {
    if (!options_.launch_uri.empty()) {
      spdlog::info("ShellWindow: activated with launch URI '{}'", options_.launch_uri);
    }
    gtk_widget_show_all(window_);
    gtk_window_present(GTK_WINDOW(window_));
    return;
  }

  const std::filesystem::path ui_dir =
      AssetResolver::DiscoverUiDir(options_.ui_dir, options_.executable_path);
  AssetResolver resolver(ui_dir);
  if (!resolver.HasIndexHtml()) {
    spdlog::warn("ShellWindow: UI directory '{}' does not contain index.html", ui_dir.string());
  }

  const std::filesystem::path cfg_dir =
      options_.config_dir.empty() ? SettingsStore::DefaultConfigDir() : options_.config_dir;
  const std::filesystem::path log_dir =
      options_.log_dir.empty() ? SettingsStore::DefaultLogDir() : options_.log_dir;

  OrchestratorConfig orch_cfg{};
  orch_cfg.config_dir = cfg_dir;
  orch_cfg.log_dir = log_dir;
  orch_cfg.executable_path = options_.executable_path;
  orch_cfg.opened_by_system = options_.open_as_hidden;
  orch_cfg.app_version = std::string(kAppVersion);

  auto supervisor = options_.pipe_path.empty()
                        ? std::make_unique<LinuxServiceSupervisor>()
                        : std::make_unique<LinuxServiceSupervisor>(options_.pipe_path);
  orchestrator_ = std::make_unique<DesktopOrchestrator>(
      std::make_unique<SettingsStore>(cfg_dir), std::make_unique<RealConnectCoreAdapter>(),
      std::move(supervisor), this, orch_cfg);

  GdkScreen* screen = gdk_screen_get_default();
  const bool screen_composited =
      (screen != nullptr) && (gdk_screen_is_composited(screen) != FALSE);
  const bool use_custom_titlebar =
      ShouldUseCustomTitlebar(screen_composited, std::getenv("OPENPICO_NATIVE_DECORATIONS"));

  bool saved_dark_theme = false;
  std::string saved_language = "zh-Hans-CN";
  {
    SettingsStore preflight_store(cfg_dir);
    const auto saved = preflight_store.LoadSettings();
    if (saved.contains("general") && saved["general"].is_object()) {
      saved_dark_theme = (saved["general"].value("theme", "light") == "dark");
      saved_language = saved["general"].value("language", "zh-Hans-CN");
    }
  }

  WebKitBridgeConfig bridge_cfg{};
  bridge_cfg.preload.has_custom_titlebar = use_custom_titlebar;
  bridge_cfg.enable_devtools =
      options_.enable_devtools || (std::getenv("OPENPICO_DEVTOOLS") != nullptr);
  bridge_cfg.dark_background = options_.offscreen || saved_dark_theme;
  bridge_cfg.on_start_window_drag = [this]() { StartWindowDrag(); };
  webkit_bridge_ =
      std::make_unique<WebKitBridge>(std::move(resolver), orchestrator_.get(), this, bridge_cfg);

  gtk_window_set_default_icon_name("openpico-connect");
  window_ = gtk_application_window_new(app);
  gtk_window_set_icon_name(GTK_WINDOW(window_), "openpico-connect");
  gtk_window_set_title(GTK_WINDOW(window_),
                       options_.offscreen ? "OpenPICOConnect Overlay" : "OpenPICOConnect");
  gtk_window_set_decorated(GTK_WINDOW(window_), use_custom_titlebar ? FALSE : TRUE);
  const int width = options_.offscreen ? kOffscreenWindowWidth : kMainWindowWidth;
  const int height = options_.offscreen ? kOffscreenWindowHeight : kMainWindowHeight;
  gtk_widget_set_size_request(window_, width, height);
  gtk_window_set_default_size(GTK_WINDOW(window_), width, height);
  gtk_window_set_resizable(GTK_WINDOW(window_), FALSE);
  gtk_window_set_position(GTK_WINDOW(window_), GTK_WIN_POS_CENTER);
  spdlog::info("ShellWindow: initialized {}x{} (custom_titlebar={}, composited={}, dark={})",
               width, height, use_custom_titlebar, screen_composited, bridge_cfg.dark_background);

  GtkWidget* web_widget = webkit_bridge_->CreateWidget();
  gtk_container_add(GTK_CONTAINER(window_), web_widget);

  g_signal_connect(web_widget, "button-press-event",
                   G_CALLBACK(&ShellWindow::OnWebViewButtonPressStatic), this);
  g_signal_connect(window_, "delete-event", G_CALLBACK(&ShellWindow::OnDeleteEventStatic), this);
  g_signal_connect(window_, "key-press-event", G_CALLBACK(&ShellWindow::OnKeyPressStatic), this);

  if (!options_.offscreen) {
    TrayCallbacks tray_cb{};
    tray_cb.on_toggle_visibility = [this]() { ToggleWindowVisibility(); };
    tray_cb.on_disconnect = [this]() {
      if (orchestrator_) {
        orchestrator_->HandleSend("stop-connecting", nlohmann::json::array());
      }
    };
    tray_cb.on_quit = [this]() {
      if (orchestrator_) {
        orchestrator_->HandleTrayQuitRequested();
      }
    };
    tray_icon_ = std::make_unique<TrayIcon>(std::move(tray_cb));
    if (tray_icon_->Initialize()) {
      tray_icon_->SetLanguage(saved_language);
    }
  }

  (void)orchestrator_->Start(MonotonicNowMs());
  webkit_bridge_->LoadUri(options_.offscreen ? "openpico://app/offscreen.html"
                                             : "openpico://app/index.html");

  tick_timer_id_ = g_timeout_add(250, &ShellWindow::OnTickTimerStatic, this);

  if (options_.open_as_hidden) {
    gtk_widget_realize(window_);
    gtk_widget_hide(window_);
  } else {
    gtk_widget_show_all(window_);
  }
}

void ShellWindow::OnShutdown() {
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->alive = false;
    state_->self = nullptr;
  }
  if (tick_timer_id_ != 0) {
    g_source_remove(tick_timer_id_);
    tick_timer_id_ = 0;
  }
  if (sigint_source_id_ != 0) {
    g_source_remove(sigint_source_id_);
    sigint_source_id_ = 0;
  }
  if (sigterm_source_id_ != 0) {
    g_source_remove(sigterm_source_id_);
    sigterm_source_id_ = 0;
  }
  if (orchestrator_) {
    orchestrator_->Shutdown();
  }
  if (webkit_bridge_) {
    webkit_bridge_->Dispose();
    webkit_bridge_.reset();
  }
  if (tray_icon_) {
    tray_icon_->Dispose();
    tray_icon_.reset();
  }
  orchestrator_.reset();
  window_ = nullptr;
}

void ShellWindow::ToggleWindowVisibility() {
  if (window_ == nullptr) {
    return;
  }
  if (gtk_widget_get_visible(window_)) {
    gtk_widget_hide(window_);
  } else {
    gtk_widget_show_all(window_);
    gtk_window_present(GTK_WINDOW(window_));
  }
}

void ShellWindow::StartWindowDrag() {
  if (window_ == nullptr || !GTK_IS_WINDOW(window_)) {
    return;
  }
  GdkWindow* gdk_win = gtk_widget_get_window(window_);
  if (gdk_win == nullptr) {
    return;
  }
  GdkDisplay* display = gdk_window_get_display(gdk_win);
  if (display == nullptr) {
    return;
  }
  GdkSeat* seat = gdk_display_get_default_seat(display);
  if (seat == nullptr) {
    return;
  }
  GdkDevice* pointer = gdk_seat_get_pointer(seat);
  if (pointer == nullptr) {
    return;
  }
  gint root_x = 0;
  gint root_y = 0;
  guint32 event_time = gtk_get_current_event_time();
  if (has_last_button_press_) {
    root_x = static_cast<gint>(std::llround(last_button_press_x_root_));
    root_y = static_cast<gint>(std::llround(last_button_press_y_root_));
    if (last_button_press_time_ != GDK_CURRENT_TIME) {
      event_time = last_button_press_time_;
    }
    has_last_button_press_ = false;
  } else {
    gdk_device_get_position(pointer, nullptr, &root_x, &root_y);
  }
  gtk_window_begin_move_drag(GTK_WINDOW(window_), GDK_BUTTON_PRIMARY, root_x, root_y, event_time);
}

void ShellWindow::ExecuteWindowCommandOnMainThread(ShellWindowCommand command) {
  switch (command) {
    case ShellWindowCommand::kMinimize:
      if (window_ != nullptr) {
        gtk_window_iconify(GTK_WINDOW(window_));
      }
      break;
    case ShellWindowCommand::kHideToTray:
      if (window_ != nullptr) {
        gtk_widget_hide(window_);
      }
      break;
    case ShellWindowCommand::kShowAndFocus:
      if (window_ != nullptr) {
        gtk_widget_show_all(window_);
        gtk_window_present(GTK_WINDOW(window_));
      }
      break;
    case ShellWindowCommand::kRequestQuit:
      if (app_ != nullptr) {
        g_application_quit(G_APPLICATION(app_));
      }
      break;
    case ShellWindowCommand::kStartWindowDrag:
      StartWindowDrag();
      break;
  }
}

int64_t ShellWindow::MonotonicNowMs() {
  const auto now = std::chrono::steady_clock::now().time_since_epoch();
  return std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
}

void ShellWindow::OnActivateStatic(GtkApplication* app, void* user_data) {
  auto* self = static_cast<ShellWindow*>(user_data);
  if (self != nullptr) {
    self->OnActivate(app);
  }
}

void ShellWindow::OnShutdownStatic(GtkApplication* /*app*/, void* user_data) {
  auto* self = static_cast<ShellWindow*>(user_data);
  if (self != nullptr) {
    self->OnShutdown();
  }
}

int ShellWindow::OnDeleteEventStatic(GtkWidget* /*widget*/, GdkEvent* /*event*/, void* user_data) {
  auto* self = static_cast<ShellWindow*>(user_data);
  if (self != nullptr && self->orchestrator_) {
    self->orchestrator_->HandleWindowCloseRequested();
    return TRUE;
  }
  return FALSE;
}

int ShellWindow::OnKeyPressStatic(GtkWidget* /*widget*/, GdkEventKey* event, void* user_data) {
  auto* self = static_cast<ShellWindow*>(user_data);
  if (self == nullptr || event == nullptr || !self->orchestrator_) {
    return FALSE;
  }
  const guint mask = GDK_CONTROL_MASK | GDK_MOD1_MASK | GDK_SHIFT_MASK;
  const bool emergency_mod = ((event->state & mask) == mask);
  if (emergency_mod && (event->keyval == GDK_KEY_q || event->keyval == GDK_KEY_Q)) {
    self->orchestrator_->TriggerEmergencyKmReleaseHotkey();
    return TRUE;
  }
  return FALSE;
}

int ShellWindow::OnWebViewButtonPressStatic(GtkWidget* /*widget*/, GdkEventButton* event,
                                            void* user_data) {
  auto* self = static_cast<ShellWindow*>(user_data);
  if (self != nullptr && event != nullptr && event->type == GDK_BUTTON_PRESS &&
      event->button == GDK_BUTTON_PRIMARY) {
    self->has_last_button_press_ = true;
    self->last_button_press_time_ = event->time;
    self->last_button_press_x_root_ = event->x_root;
    self->last_button_press_y_root_ = event->y_root;
  }
  return FALSE;
}

int ShellWindow::OnTickTimerStatic(void* user_data) {
  auto* self = static_cast<ShellWindow*>(user_data);
  if (self == nullptr) {
    return G_SOURCE_REMOVE;
  }
  bool alive = false;
  {
    std::lock_guard<std::mutex> lock(self->state_->mutex);
    alive = self->state_->alive;
  }
  if (!alive) {
    self->tick_timer_id_ = 0;
    return G_SOURCE_REMOVE;
  }
  if (self->orchestrator_) {
    self->orchestrator_->Tick(MonotonicNowMs());
  }
  return G_SOURCE_CONTINUE;
}

int ShellWindow::OnSigintStatic(void* user_data) {
  auto* self = static_cast<ShellWindow*>(user_data);
  if (self != nullptr) {
    self->sigint_source_id_ = 0;
    if (self->orchestrator_) {
      self->orchestrator_->HandleTrayQuitRequested();
    } else if (self->app_ != nullptr) {
      g_application_quit(G_APPLICATION(self->app_));
    }
  }
  return G_SOURCE_REMOVE;
}

int ShellWindow::OnSigtermStatic(void* user_data) {
  auto* self = static_cast<ShellWindow*>(user_data);
  if (self != nullptr) {
    self->sigterm_source_id_ = 0;
    if (self->orchestrator_) {
      self->orchestrator_->HandleTrayQuitRequested();
    } else if (self->app_ != nullptr) {
      g_application_quit(G_APPLICATION(self->app_));
    }
  }
  return G_SOURCE_REMOVE;
}

}  // namespace openpico::shell
