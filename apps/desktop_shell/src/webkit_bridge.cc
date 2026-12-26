#include "openpico/shell/webkit_bridge.h"

#include <gio/gio.h>
#include <glib.h>
#include <gtk/gtk.h>
#include <jsc/jsc.h>
#include <spdlog/spdlog.h>
#include <webkit2/webkit2.h>

#include <cstring>
#include <utility>

#include "openpico/shell/ipc_channels.h"
#include "openpico/shell/webkit_ipc_codec.h"

namespace openpico::shell {

namespace {

using nlohmann::json;

bool IsExternalHttpUrl(std::string_view uri) {
  return uri.starts_with("https://") || uri.starts_with("http://");
}

}  // namespace

struct EvalTask {
  std::shared_ptr<WebKitBridge::SharedState> state;
  std::string script;
};

struct BgColorTask {
  std::shared_ptr<WebKitBridge::SharedState> state;
  bool dark = false;
};

struct UriSchemeContext {
  std::shared_ptr<WebKitBridge::SharedState> state;
  AssetResolver resolver;
};

namespace {

GdkRGBA ThemeBackgroundRgba(bool dark) {
  return dark ? GdkRGBA{16.0 / 255.0, 19.0 / 255.0, 25.0 / 255.0, 1.0}
              : GdkRGBA{236.0 / 255.0, 238.0 / 255.0, 241.0 / 255.0, 1.0};
}

gboolean RunBgColorTaskOnMainThread(gpointer user_data) {
  auto* task = static_cast<BgColorTask*>(user_data);
  if (task != nullptr && task->state) {
    WebKitWebView* view = nullptr;
    {
      std::lock_guard<std::mutex> lock(task->state->mutex);
      if (task->state->alive) {
        view = task->state->web_view;
      }
    }
    if (view != nullptr) {
      const GdkRGBA bg = ThemeBackgroundRgba(task->dark);
      webkit_web_view_set_background_color(view, &bg);
    }
  }
  return G_SOURCE_REMOVE;
}

void DestroyBgColorTask(gpointer user_data) {
  std::unique_ptr<BgColorTask> owned(static_cast<BgColorTask*>(user_data));
}

gboolean RunEvalTaskOnMainThread(gpointer user_data) {
  auto* task = static_cast<EvalTask*>(user_data);
  if (task != nullptr && task->state) {
    WebKitWebView* view = nullptr;
    {
      std::lock_guard<std::mutex> lock(task->state->mutex);
      if (task->state->alive) {
        view = task->state->web_view;
      }
    }
    if (view != nullptr) {
      webkit_web_view_evaluate_javascript(view, task->script.c_str(),
                                          static_cast<gssize>(task->script.size()), nullptr,
                                          nullptr, nullptr, nullptr, nullptr);
    }
  }
  return G_SOURCE_REMOVE;
}

void DestroyEvalTask(gpointer user_data) {
  std::unique_ptr<EvalTask> owned(static_cast<EvalTask*>(user_data));
}

void DestroyUriSchemeContext(gpointer user_data) {
  std::unique_ptr<UriSchemeContext> owned(static_cast<UriSchemeContext*>(user_data));
}

void HandleUriSchemeRequestWithContext(const UriSchemeContext& ctx,
                                       WebKitURISchemeRequest* request) {
  if (request == nullptr) {
    return;
  }
  {
    std::lock_guard<std::mutex> lock(ctx.state->mutex);
    if (!ctx.state->alive) {
      GError* err = g_error_new_literal(G_IO_ERROR, G_IO_ERROR_CANCELLED, "Bridge disposed");
      webkit_uri_scheme_request_finish_error(request, err);
      g_error_free(err);
      return;
    }
  }
  const gchar* uri_cstr = webkit_uri_scheme_request_get_uri(request);
  const std::string_view uri = (uri_cstr != nullptr) ? std::string_view(uri_cstr) : "";

  const auto asset = ctx.resolver.LoadUriShared(uri);
  if (!asset) {
    GError* err = g_error_new(G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "Asset not found: %s",
                              uri_cstr != nullptr ? uri_cstr : "");
    webkit_uri_scheme_request_finish_error(request, err);
    g_error_free(err);
    return;
  }

  const gsize size = static_cast<gsize>(asset->bytes.size());
  gpointer copy = g_malloc(size > 0 ? size : 1);
  if (size > 0) {
    std::memcpy(copy, asset->bytes.data(), size);
  }
  GInputStream* stream =
      g_memory_input_stream_new_from_data(copy, static_cast<gssize>(size), &g_free);
  webkit_uri_scheme_request_finish(request, stream, static_cast<gint64>(size),
                                   asset->mime_type.c_str());
  g_object_unref(stream);
}

}  // namespace

WebKitBridge::WebKitBridge(AssetResolver resolver,
                           DesktopOrchestrator* orchestrator,
                           IUiEventSink* ui_sink,
                           WebKitBridgeConfig config)
    : resolver_(std::move(resolver)),
      orchestrator_(orchestrator),
      ui_sink_(ui_sink),
      config_(std::move(config)),
      state_(std::make_shared<SharedState>()) {}

WebKitBridge::~WebKitBridge() {
  Dispose();
}

WebKitWebView* WebKitBridge::WebView() const noexcept {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->web_view;
}

GtkWidget* WebKitBridge::CreateWidget() {
  web_context_ = webkit_web_context_new();
  WebKitSecurityManager* sec = webkit_web_context_get_security_manager(web_context_);
  if (sec != nullptr) {
    webkit_security_manager_register_uri_scheme_as_secure(sec, "openpico");
    webkit_security_manager_register_uri_scheme_as_cors_enabled(sec, "openpico");
  }
  auto uri_ctx = std::make_unique<UriSchemeContext>(UriSchemeContext{state_, resolver_});
  webkit_web_context_register_uri_scheme(web_context_, "openpico",
                                         &WebKitBridge::OnUriSchemeRequestStatic,
                                         uri_ctx.release(), &DestroyUriSchemeContext);

  content_manager_ = webkit_user_content_manager_new();
  const std::string preload = BuildPreloadScript(config_.preload);
  WebKitUserScript* script = webkit_user_script_new(
      preload.c_str(), WEBKIT_USER_CONTENT_INJECT_ALL_FRAMES,
      WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START, nullptr, nullptr);
  webkit_user_content_manager_add_script(content_manager_, script);
  webkit_user_script_unref(script);

  const std::string handler_name(kScriptMessageHandlerName);
  const std::string signal_name = "script-message-received::" + handler_name;
  g_signal_connect(content_manager_, signal_name.c_str(),
                   G_CALLBACK(&WebKitBridge::OnScriptMessageReceivedStatic), this);
  webkit_user_content_manager_register_script_message_handler(content_manager_,
                                                              handler_name.c_str());

  WebKitSettings* settings = webkit_settings_new();
  webkit_settings_set_enable_javascript(settings, TRUE);
  webkit_settings_set_enable_html5_local_storage(settings, TRUE);
  webkit_settings_set_enable_developer_extras(settings, config_.enable_devtools ? TRUE : FALSE);
  webkit_settings_set_allow_file_access_from_file_urls(settings, FALSE);
  webkit_settings_set_allow_universal_access_from_file_urls(settings, FALSE);
  webkit_settings_set_hardware_acceleration_policy(
      settings, WEBKIT_HARDWARE_ACCELERATION_POLICY_ON_DEMAND);

  GtkWidget* widget = GTK_WIDGET(g_object_new(
      WEBKIT_TYPE_WEB_VIEW, "web-context", web_context_, "user-content-manager", content_manager_,
      "settings", settings, nullptr));
  g_object_unref(settings);

  WebKitWebView* view = WEBKIT_WEB_VIEW(widget);
  // Set initial neutral pearl #eceef1 (or dark #101319 for dark theme / offscreen)
  // background before first paint to prevent a harsh flash during WebKitGTK startup.
  const GdkRGBA bg = ThemeBackgroundRgba(config_.dark_background);
  webkit_web_view_set_background_color(view, &bg);
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->web_view = view;
  }
  g_signal_connect(view, "decide-policy", G_CALLBACK(&WebKitBridge::OnDecidePolicyStatic), this);
  return widget;
}

void WebKitBridge::LoadUri(std::string_view uri) {
  WebKitWebView* view = WebView();
  if (view == nullptr) {
    return;
  }
  const std::string uri_str(uri);
  webkit_web_view_load_uri(view, uri_str.c_str());
}

void WebKitBridge::ApplyBackgroundDarkOnMainThread(bool dark) {
  WebKitWebView* view = WebView();
  if (view == nullptr) {
    return;
  }
  const GdkRGBA bg = ThemeBackgroundRgba(dark);
  webkit_web_view_set_background_color(view, &bg);
}

void WebKitBridge::SetBackgroundDark(bool dark) {
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (!state_->alive || state_->web_view == nullptr) {
      return;
    }
  }
  if (g_main_context_is_owner(g_main_context_default()) != FALSE) {
    ApplyBackgroundDarkOnMainThread(dark);
    return;
  }
  auto task = std::make_unique<BgColorTask>(BgColorTask{state_, dark});
  g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, &RunBgColorTaskOnMainThread, task.release(),
                  &DestroyBgColorTask);
}

void WebKitBridge::ResolveInvoke(int64_t request_id, bool ok, std::string json_payload) {
  EvaluateJsOnMainThread(FormatResolveInvokeJs(request_id, ok, json_payload));
}

void WebKitBridge::EmitIpcEvent(std::string_view channel, const json& args_array) {
  EvaluateJsOnMainThread(FormatEmitIpcEventJs(channel, args_array));
}

void WebKitBridge::EmitLinuxEvent(std::string_view event_name, const json& payload) {
  EvaluateJsOnMainThread(FormatEmitLinuxEventJs(event_name, payload));
}

void WebKitBridge::Dispose() {
  WebKitWebView* view = nullptr;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->alive = false;
    view = state_->web_view;
    state_->web_view = nullptr;
  }
  orchestrator_ = nullptr;
  ui_sink_ = nullptr;
  if (view != nullptr) {
    g_signal_handlers_disconnect_by_data(view, this);
  }
  if (content_manager_ != nullptr) {
    g_signal_handlers_disconnect_by_data(content_manager_, this);
    g_object_unref(content_manager_);
    content_manager_ = nullptr;
  }
  if (web_context_ != nullptr) {
    g_object_unref(web_context_);
    web_context_ = nullptr;
  }
}

void WebKitBridge::EvaluateJsOnMainThread(std::string script) {
  const bool on_main = (g_main_context_is_owner(g_main_context_default()) != FALSE);
  WebKitWebView* view = nullptr;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (!state_->alive || state_->web_view == nullptr) {
      return;
    }
    if (on_main) {
      view = state_->web_view;
      g_object_ref(view);
    }
  }
  if (on_main && view != nullptr) {
    webkit_web_view_evaluate_javascript(view, script.c_str(),
                                        static_cast<gssize>(script.size()), nullptr, nullptr,
                                        nullptr, nullptr, nullptr);
    g_object_unref(view);
    return;
  }
  auto task = std::make_unique<EvalTask>(EvalTask{state_, std::move(script)});
  g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, &RunEvalTaskOnMainThread, task.release(),
                  &DestroyEvalTask);
}

void WebKitBridge::HandleScriptMessage(WebKitJavascriptResult* js_result) {
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (!state_->alive) {
      return;
    }
  }
  if (orchestrator_ == nullptr || js_result == nullptr) {
    return;
  }
  JSCValue* value = webkit_javascript_result_get_js_value(js_result);
  if (value == nullptr) {
    return;
  }
  gchar* json_cstr = jsc_value_to_json(value, 0);
  if (json_cstr == nullptr) {
    return;
  }
  std::string raw(json_cstr);
  g_free(json_cstr);

  const auto envelope = ParseScriptMessageJson(raw);
  if (!envelope.has_value()) {
    spdlog::warn("WebKitBridge: ignoring malformed or mistyped IPC message");
    return;
  }

  try {
    const std::string& kind = envelope->kind;
    const std::string& channel = envelope->channel;
    const int64_t req_id = envelope->id;
    const json& args = envelope->args;

    if (kind == "invoke" || kind == "linuxInvoke") {
      const InvokeResult res = orchestrator_->HandleInvoke(channel, args);
      if (res.ok) {
        const std::string payload =
            res.value.is_null() ? "undefined" : SafeJsonDumpAscii(res.value, "null");
        ResolveInvoke(req_id, true, payload);
      } else {
        ResolveInvoke(req_id, false, SafeJsonStringLiteralAscii(res.error));
      }
      return;
    }

    if (kind == "send") {
      if (channel == "window-start-drag" && config_.on_start_window_drag) {
        config_.on_start_window_drag();
        return;
      }
      if (channel == "set-theme-background") {
        bool dark = false;
        if (args.is_array() && !args.empty()) {
          if (args[0].is_string()) {
            dark = (args[0].get<std::string>() == "dark");
          } else if (args[0].is_boolean()) {
            dark = args[0].get<bool>();
          }
        }
        ApplyBackgroundDarkOnMainThread(dark);
        if (config_.on_theme_background_changed) {
          config_.on_theme_background_changed(dark);
        }
        return;
      }
      orchestrator_->HandleSend(channel, args);
    }
  } catch (const std::exception& ex) {
    spdlog::warn("WebKitBridge: exception dispatching IPC message: {}", ex.what());
    if (envelope->kind == "invoke" || envelope->kind == "linuxInvoke") {
      ResolveInvoke(envelope->id, false, SafeJsonStringLiteralAscii(ex.what()));
    }
  } catch (...) {
    spdlog::warn("WebKitBridge: unknown exception dispatching IPC message");
    if (envelope->kind == "invoke" || envelope->kind == "linuxInvoke") {
      ResolveInvoke(envelope->id, false, SafeJsonStringLiteralAscii("Internal IPC dispatch error"));
    }
  }
}

bool WebKitBridge::HandlePolicyDecision(WebKitPolicyDecision* decision, int decision_type) {
  if (decision == nullptr) {
    return false;
  }
  if (decision_type != static_cast<int>(WEBKIT_POLICY_DECISION_TYPE_NAVIGATION_ACTION) &&
      decision_type != static_cast<int>(WEBKIT_POLICY_DECISION_TYPE_NEW_WINDOW_ACTION)) {
    return false;
  }
  WebKitNavigationPolicyDecision* nav_dec = WEBKIT_NAVIGATION_POLICY_DECISION(decision);
  WebKitNavigationAction* action =
      webkit_navigation_policy_decision_get_navigation_action(nav_dec);
  if (action == nullptr) {
    return false;
  }
  WebKitURIRequest* req = webkit_navigation_action_get_request(action);
  const gchar* uri_cstr = (req != nullptr) ? webkit_uri_request_get_uri(req) : nullptr;
  const std::string_view uri = (uri_cstr != nullptr) ? std::string_view(uri_cstr) : "";

  if (uri.starts_with("openpico://app/")) {
    return false;
  }
  if (IsExternalHttpUrl(uri) && ui_sink_ != nullptr) {
    ui_sink_->OpenExternalUrl(uri);
  }
  webkit_policy_decision_ignore(decision);
  return true;
}

void WebKitBridge::OnUriSchemeRequestStatic(WebKitURISchemeRequest* request, void* user_data) {
  const auto* ctx = static_cast<const UriSchemeContext*>(user_data);
  if (ctx != nullptr && ctx->state) {
    HandleUriSchemeRequestWithContext(*ctx, request);
  }
}

void WebKitBridge::OnScriptMessageReceivedStatic(WebKitUserContentManager* /*manager*/,
                                                 WebKitJavascriptResult* js_result,
                                                 void* user_data) {
  auto* self = static_cast<WebKitBridge*>(user_data);
  if (self != nullptr) {
    self->HandleScriptMessage(js_result);
  }
}

int WebKitBridge::OnDecidePolicyStatic(WebKitWebView* /*web_view*/,
                                       WebKitPolicyDecision* decision,
                                       int decision_type,
                                       void* user_data) {
  auto* self = static_cast<WebKitBridge*>(user_data);
  if (self != nullptr && self->HandlePolicyDecision(decision, decision_type)) {
    return TRUE;
  }
  return FALSE;
}

}  // namespace openpico::shell
