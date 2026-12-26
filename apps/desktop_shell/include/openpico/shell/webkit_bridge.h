#pragma once

#include <functional>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>

#include "openpico/shell/asset_resolver.h"
#include "openpico/shell/desktop_orchestrator.h"
#include "openpico/shell/preload_script.h"

// Forward-declare GTK/WebKit C types to keep this header lightweight.
typedef struct _GtkWidget GtkWidget;
typedef struct _WebKitWebView WebKitWebView;
typedef struct _WebKitWebContext WebKitWebContext;
typedef struct _WebKitUserContentManager WebKitUserContentManager;
typedef struct _WebKitURISchemeRequest WebKitURISchemeRequest;
typedef struct _WebKitJavascriptResult WebKitJavascriptResult;
typedef struct _WebKitPolicyDecision WebKitPolicyDecision;

namespace openpico::shell {

struct WebKitBridgeConfig {
  PreloadConfig preload;
  bool enable_devtools = false;
  bool dark_background = false;
  std::function<void()> on_start_window_drag;
  std::function<void(bool)> on_theme_background_changed;
};

// Manages the WebKitGTK-4.1 WebView, custom `openpico://` URI scheme handler,
// document-start preload injection, and thread-safe JS <-> C++ IPC marshaling.
class WebKitBridge {
 public:
  WebKitBridge(AssetResolver resolver,
               DesktopOrchestrator* orchestrator,
               IUiEventSink* ui_sink,
               WebKitBridgeConfig config = {});
  ~WebKitBridge();

  WebKitBridge(const WebKitBridge&) = delete;
  WebKitBridge& operator=(const WebKitBridge&) = delete;

  // Creates the configured WebKitWebView widget (must be called on GTK main thread).
  [[nodiscard]] GtkWidget* CreateWidget();

  // Navigates the WebView to a URI (e.g. "openpico://app/index.html").
  void LoadUri(std::string_view uri);

  // Thread-safe update of the WebView background color (#eceef1 light / #101319 dark).
  void SetBackgroundDark(bool dark);

  // Thread-safe marshalers pushing results/events into the WebView JS context.
  void ResolveInvoke(int64_t request_id, bool ok, std::string json_payload);
  void EmitIpcEvent(std::string_view channel, const nlohmann::json& args_array);
  void EmitLinuxEvent(std::string_view event_name, const nlohmann::json& payload);

  // Detaches the orchestrator and cancels any queued g_idle callbacks before widget teardown.
  void Dispose();

  [[nodiscard]] WebKitWebView* WebView() const noexcept;

  struct SharedState {
    std::mutex mutex;
    bool alive = true;
    WebKitWebView* web_view = nullptr;
  };

 private:
  void ApplyBackgroundDarkOnMainThread(bool dark);
  void EvaluateJsOnMainThread(std::string script);
  void HandleScriptMessage(WebKitJavascriptResult* js_result);
  void HandleUriSchemeRequest(WebKitURISchemeRequest* request);
  bool HandlePolicyDecision(WebKitPolicyDecision* decision, int decision_type);

  static void OnUriSchemeRequestStatic(WebKitURISchemeRequest* request, void* user_data);
  static void OnScriptMessageReceivedStatic(WebKitUserContentManager* manager,
                                            WebKitJavascriptResult* js_result,
                                            void* user_data);
  static int OnDecidePolicyStatic(WebKitWebView* web_view,
                                  WebKitPolicyDecision* decision,
                                  int decision_type,
                                  void* user_data);

  AssetResolver resolver_;
  DesktopOrchestrator* orchestrator_ = nullptr;
  IUiEventSink* ui_sink_ = nullptr;
  WebKitBridgeConfig config_;

  WebKitWebContext* web_context_ = nullptr;
  WebKitUserContentManager* content_manager_ = nullptr;
  std::shared_ptr<SharedState> state_;
};

}  // namespace openpico::shell
