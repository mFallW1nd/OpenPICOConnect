#include "openpico/shell/tray_icon.h"

#include <spdlog/spdlog.h>

#include <utility>

#if defined(OPENPICO_HAS_APPINDICATOR) && OPENPICO_HAS_APPINDICATOR
#include <glib.h>
#include <gtk/gtk.h>
#if defined(OPENPICO_APPINDICATOR_LEGACY) && OPENPICO_APPINDICATOR_LEGACY
#include <libappindicator/app-indicator.h>
#else
#include <libayatana-appindicator/app-indicator.h>
#endif

#include "openpico/shell/tray_strings.h"
#endif

namespace openpico::shell {

#if defined(OPENPICO_HAS_APPINDICATOR) && OPENPICO_HAS_APPINDICATOR
namespace {

struct TrayStateTask {
  std::shared_ptr<TrayIcon::SharedState> state;
  bool connected = false;
  bool is_usb = false;
  std::string device_name;
};

struct TrayLanguageTask {
  std::shared_ptr<TrayIcon::SharedState> state;
  std::string locale;
};

void DestroyTrayTask(gpointer user_data) {
  std::unique_ptr<TrayStateTask> owned(static_cast<TrayStateTask*>(user_data));
}

void DestroyTrayLanguageTask(gpointer user_data) {
  std::unique_ptr<TrayLanguageTask> owned(static_cast<TrayLanguageTask*>(user_data));
}

const char* SelectTrayIconName() {
  GtkIconTheme* theme = gtk_icon_theme_get_default();
  if (theme != nullptr && gtk_icon_theme_has_icon(theme, "openpico-connect") != FALSE) {
    return "openpico-connect";
  }
  return "video-display";
}

}  // namespace

TrayIcon::TrayIcon(TrayCallbacks callbacks)
    : callbacks_(std::move(callbacks)),
      state_(std::make_shared<SharedState>()) {
  state_->tray = this;
}

TrayIcon::~TrayIcon() {
  Dispose();
}

bool TrayIcon::Initialize() {
  const char* icon_name = SelectTrayIconName();
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif
  indicator_ = app_indicator_new("openpico-connect", icon_name,
                                 APP_INDICATOR_CATEGORY_APPLICATION_STATUS);
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif
  if (indicator_ == nullptr) {
    return false;
  }

  app_indicator_set_icon_full(indicator_, icon_name, "OpenPICOConnect");
  app_indicator_set_title(indicator_, "OpenPICOConnect");
  app_indicator_set_status(indicator_, APP_INDICATOR_STATUS_ACTIVE);

  menu_ = gtk_menu_new();
  if (menu_ == nullptr) {
    g_object_unref(indicator_);
    indicator_ = nullptr;
    return false;
  }
  // Take our own strong ref before app_indicator_set_menu() (which also calls
  // g_object_ref_sink), so g_object_unref(indicator_) never frees menu_ out from under us.
  g_object_ref_sink(menu_);

  const TrayMenuStrings labels = FormatTrayMenuStrings(locale_, connected_, is_usb_, device_name_);

  show_item_ = gtk_menu_item_new_with_label(labels.show_hide.c_str());
  g_signal_connect(show_item_, "activate", G_CALLBACK(&TrayIcon::OnToggleActivated), this);
  gtk_menu_shell_append(GTK_MENU_SHELL(menu_), show_item_);

  status_item_ = gtk_menu_item_new_with_label(labels.status.c_str());
  gtk_widget_set_sensitive(status_item_, FALSE);
  gtk_menu_shell_append(GTK_MENU_SHELL(menu_), status_item_);

  disconnect_item_ = gtk_menu_item_new_with_label(labels.disconnect.c_str());
  gtk_widget_set_sensitive(disconnect_item_, connected_ ? TRUE : FALSE);
  g_signal_connect(disconnect_item_, "activate", G_CALLBACK(&TrayIcon::OnDisconnectActivated),
                   this);
  gtk_menu_shell_append(GTK_MENU_SHELL(menu_), disconnect_item_);

  gtk_menu_shell_append(GTK_MENU_SHELL(menu_), gtk_separator_menu_item_new());

  quit_item_ = gtk_menu_item_new_with_label(labels.quit.c_str());
  g_signal_connect(quit_item_, "activate", G_CALLBACK(&TrayIcon::OnQuitActivated), this);
  gtk_menu_shell_append(GTK_MENU_SHELL(menu_), quit_item_);

  gtk_widget_show_all(menu_);
  app_indicator_set_menu(indicator_, GTK_MENU(menu_));
  app_indicator_set_secondary_activate_target(indicator_, show_item_);

  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->initialized = true;
  }
  return true;
}

void TrayIcon::UpdateConnectionState(bool connected, bool is_usb, std::string_view device_name) {
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (!state_->alive || !state_->initialized) {
      return;
    }
  }
  auto task = std::make_unique<TrayStateTask>(
      TrayStateTask{state_, connected, is_usb, std::string(device_name)});
  g_idle_add_full(
      G_PRIORITY_DEFAULT_IDLE,
      [](gpointer data) -> gboolean {
        auto* t = static_cast<TrayStateTask*>(data);
        if (t != nullptr && t->state) {
          TrayIcon* tray = nullptr;
          {
            std::lock_guard<std::mutex> lock(t->state->mutex);
            if (t->state->alive && t->state->initialized) {
              tray = t->state->tray;
            }
          }
          if (tray != nullptr) {
            tray->ApplyConnectionStateOnMainThread(t->connected, t->is_usb, t->device_name);
          }
        }
        return G_SOURCE_REMOVE;
      },
      task.release(), &DestroyTrayTask);
}

void TrayIcon::SetLanguage(std::string_view locale) {
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (!state_->alive || !state_->initialized) {
      return;
    }
  }
  auto task = std::make_unique<TrayLanguageTask>(TrayLanguageTask{state_, std::string(locale)});
  g_idle_add_full(
      G_PRIORITY_DEFAULT_IDLE,
      [](gpointer data) -> gboolean {
        auto* t = static_cast<TrayLanguageTask*>(data);
        if (t != nullptr && t->state) {
          TrayIcon* tray = nullptr;
          {
            std::lock_guard<std::mutex> lock(t->state->mutex);
            if (t->state->alive && t->state->initialized) {
              tray = t->state->tray;
            }
          }
          if (tray != nullptr) {
            tray->ApplyLanguageOnMainThread(t->locale);
          }
        }
        return G_SOURCE_REMOVE;
      },
      task.release(), &DestroyTrayLanguageTask);
}

void TrayIcon::ApplyConnectionStateOnMainThread(bool connected, bool is_usb,
                                                const std::string& device_name) {
  connected_ = connected;
  is_usb_ = is_usb;
  device_name_ = device_name;
  ApplyMenuLabelsOnMainThread();
}

void TrayIcon::ApplyLanguageOnMainThread(const std::string& locale) {
  locale_ = locale;
  ApplyMenuLabelsOnMainThread();
}

void TrayIcon::ApplyMenuLabelsOnMainThread() {
  const TrayMenuStrings labels = FormatTrayMenuStrings(locale_, connected_, is_usb_, device_name_);
  if (show_item_ != nullptr) {
    gtk_menu_item_set_label(GTK_MENU_ITEM(show_item_), labels.show_hide.c_str());
  }
  if (status_item_ != nullptr) {
    gtk_menu_item_set_label(GTK_MENU_ITEM(status_item_), labels.status.c_str());
  }
  if (disconnect_item_ != nullptr) {
    gtk_menu_item_set_label(GTK_MENU_ITEM(disconnect_item_), labels.disconnect.c_str());
    gtk_widget_set_sensitive(disconnect_item_, connected_ ? TRUE : FALSE);
  }
  if (quit_item_ != nullptr) {
    gtk_menu_item_set_label(GTK_MENU_ITEM(quit_item_), labels.quit.c_str());
  }
}

void TrayIcon::Dispose() {
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->alive = false;
    state_->initialized = false;
    state_->tray = nullptr;
  }
  if (show_item_ != nullptr && G_IS_OBJECT(show_item_)) {
    g_signal_handlers_disconnect_by_data(show_item_, this);
  }
  if (disconnect_item_ != nullptr && G_IS_OBJECT(disconnect_item_)) {
    g_signal_handlers_disconnect_by_data(disconnect_item_, this);
  }
  if (quit_item_ != nullptr && G_IS_OBJECT(quit_item_)) {
    g_signal_handlers_disconnect_by_data(quit_item_, this);
  }
  show_item_ = nullptr;
  status_item_ = nullptr;
  disconnect_item_ = nullptr;
  quit_item_ = nullptr;
  if (indicator_ != nullptr) {
    app_indicator_set_status(indicator_, APP_INDICATOR_STATUS_PASSIVE);
    app_indicator_set_secondary_activate_target(indicator_, nullptr);
    // Note: app_indicator_set_menu() rejects NULL via g_return_if_fail(GTK_IS_MENU(menu));
    // unreffing indicator_ releases its ref while our g_object_ref_sink() keeps menu_ valid.
    g_object_unref(indicator_);
    indicator_ = nullptr;
  }
  if (menu_ != nullptr) {
    if (GTK_IS_WIDGET(menu_)) {
      gtk_widget_destroy(menu_);
    }
    g_object_unref(menu_);
    menu_ = nullptr;
  }
}

void TrayIcon::OnToggleActivated(GtkWidget* /*item*/, void* user_data) {
  auto* self = static_cast<TrayIcon*>(user_data);
  if (self != nullptr && self->callbacks_.on_toggle_visibility) {
    self->callbacks_.on_toggle_visibility();
  }
}

void TrayIcon::OnDisconnectActivated(GtkWidget* /*item*/, void* user_data) {
  auto* self = static_cast<TrayIcon*>(user_data);
  if (self != nullptr && self->callbacks_.on_disconnect) {
    self->callbacks_.on_disconnect();
  }
}

void TrayIcon::OnQuitActivated(GtkWidget* /*item*/, void* user_data) {
  auto* self = static_cast<TrayIcon*>(user_data);
  if (self != nullptr && self->callbacks_.on_quit) {
    self->callbacks_.on_quit();
  }
}

#else

TrayIcon::TrayIcon(TrayCallbacks /*callbacks*/) : state_(std::make_shared<SharedState>()) {}

TrayIcon::~TrayIcon() {
  Dispose();
}

bool TrayIcon::Initialize() {
  spdlog::info("TrayIcon: AppIndicator3 support is disabled in this build; "
               "continuing without system tray icon");
  return false;
}

void TrayIcon::UpdateConnectionState(bool /*connected*/, bool /*is_usb*/,
                                     std::string_view /*device_name*/) {}

void TrayIcon::SetLanguage(std::string_view /*locale*/) {}

void TrayIcon::Dispose() {
  std::lock_guard<std::mutex> lock(state_->mutex);
  state_->alive = false;
  state_->initialized = false;
  state_->tray = nullptr;
}

#endif

}  // namespace openpico::shell
