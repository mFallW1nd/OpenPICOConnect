#include "openpico/protocol/mdns_browser.h"

#include <utility>

#if defined(OPENPICO_HAS_GIO)
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wconversion"
#pragma GCC diagnostic ignored "-Wsign-conversion"
#pragma GCC diagnostic ignored "-Wpedantic"
#pragma GCC diagnostic ignored "-Wshadow"
#endif
#include <gio/gio.h>
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif
#endif

#include "openpico/base/log.h"
#include "openpico/base/time_util.h"

namespace openpico::protocol {

std::string ExtractMdnsServiceId(std::string_view instance_or_fullname) {
  const size_t dot = instance_or_fullname.find('.');
  if (dot == std::string_view::npos) {
    return std::string(instance_or_fullname);
  }
  return std::string(instance_or_fullname.substr(0, dot));
}

bool ShouldAcceptMdnsPeer(std::string_view remote_id, std::string_view local_id,
                          std::string_view ipv4, uint16_t port) noexcept {
  if (remote_id.empty() || remote_id == local_id || port == 0U) {
    return false;
  }
  return IsValidIpv4Address(ipv4);
}

#if defined(OPENPICO_HAS_GIO)
namespace {

constexpr int32_t kAvahiIfUnspec = -1;
constexpr int32_t kAvahiProtoInet = 0;  // IPv4 only (matches DnssdServiceMac)
constexpr uint32_t kAvahiLookupFlagsNone = 0U;
constexpr const char* kAvahiBusName = "org.freedesktop.Avahi";
constexpr const char* kAvahiServerPath = "/";
constexpr const char* kAvahiServerIface = "org.freedesktop.Avahi.Server";
constexpr const char* kAvahiBrowserIface = "org.freedesktop.Avahi.ServiceBrowser";

}  // namespace
#endif

struct AvahiMdnsBrowser::Impl {
#if defined(OPENPICO_HAS_GIO)
  struct SignalContext {
    AvahiMdnsBrowser* owner = nullptr;
    GDBusConnection* bus = nullptr;
    GCancellable* cancellable = nullptr;
  };

  std::mutex lifecycle_mutex;
  std::jthread thread;
  std::mutex loop_mutex;
  GMainLoop* loop = nullptr;
  GMainContext* context = nullptr;
  GCancellable* cancellable = nullptr;
  GDBusConnection* bus = nullptr;
  std::string browser_object_path;
  guint item_new_sub = 0;
  guint item_remove_sub = 0;
  std::unique_ptr<SignalContext> signal_ctx;

  static void OnResolveComplete(GObject* source_object, GAsyncResult* res, gpointer user_data) {
    auto* owner = static_cast<AvahiMdnsBrowser*>(user_data);
    GError* err = nullptr;
    GVariant* reply =
        g_dbus_connection_call_finish(G_DBUS_CONNECTION(source_object), res, &err);
    if (err != nullptr) {
      if (!g_error_matches(err, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
        OPENPICO_LOG_DEBUG("Avahi ResolveService failed: {}", err->message);
      }
      g_error_free(err);
      return;
    }
    if (reply == nullptr) {
      return;
    }

    // ResolveService reply: (iissssisqaayu)
    //   0:iface 1:proto 2:name 3:type 4:domain 5:host 6:aproto 7:address 8:port 9:txt 10:flags
    // TXT array (index 9) is intentionally ignored to match DnssdServiceMac.
    const gchar* name = nullptr;
    const gchar* address = nullptr;
    guint16 port = 0;
    if (g_variant_n_children(reply) >= 9U) {
      g_variant_get_child(reply, 2, "&s", &name);
      g_variant_get_child(reply, 7, "&s", &address);
      g_variant_get_child(reply, 8, "q", &port);
      if (name != nullptr && address != nullptr && port != 0U) {
        owner->HandleResolvedPeer(name, address, port, base::TimestampMs());
      }
    }
    g_variant_unref(reply);
  }

  static void OnItemNew(GDBusConnection* /*connection*/, const gchar* /*sender_name*/,
                        const gchar* /*object_path*/, const gchar* /*interface_name*/,
                        const gchar* /*signal_name*/, GVariant* parameters, gpointer user_data) {
    auto* ctx = static_cast<SignalContext*>(user_data);
    if (ctx == nullptr || ctx->owner == nullptr || ctx->bus == nullptr || parameters == nullptr) {
      return;
    }
    gint32 interface_idx = kAvahiIfUnspec;
    gint32 protocol = kAvahiProtoInet;
    const gchar* name = nullptr;
    const gchar* type = nullptr;
    const gchar* domain = nullptr;
    guint32 flags = 0;
    g_variant_get(parameters, "(ii&s&s&su)", &interface_idx, &protocol, &name, &type, &domain,
                  &flags);
    if (name == nullptr || type == nullptr || domain == nullptr) {
      return;
    }

    g_dbus_connection_call(
        ctx->bus, kAvahiBusName, kAvahiServerPath, kAvahiServerIface, "ResolveService",
        g_variant_new("(iisssiu)", interface_idx, protocol, name, type, domain, kAvahiProtoInet,
                      kAvahiLookupFlagsNone),
        nullptr, G_DBUS_CALL_FLAGS_NONE, 2000, ctx->cancellable, &Impl::OnResolveComplete,
        ctx->owner);
  }

  static void OnItemRemove(GDBusConnection* /*connection*/, const gchar* /*sender_name*/,
                           const gchar* /*object_path*/, const gchar* /*interface_name*/,
                           const gchar* /*signal_name*/, GVariant* parameters, gpointer user_data) {
    auto* ctx = static_cast<SignalContext*>(user_data);
    if (ctx == nullptr || ctx->owner == nullptr || parameters == nullptr) {
      return;
    }
    gint32 interface_idx = 0;
    gint32 protocol = 0;
    const gchar* name = nullptr;
    const gchar* type = nullptr;
    const gchar* domain = nullptr;
    guint32 flags = 0;
    g_variant_get(parameters, "(ii&s&s&su)", &interface_idx, &protocol, &name, &type, &domain,
                  &flags);
    if (name != nullptr) {
      ctx->owner->HandleRemovedPeer(name);
    }
  }

  void Run(AvahiMdnsBrowser* owner, const std::string& service_type) {
    GMainContext* local_ctx = g_main_context_new();
    g_main_context_push_thread_default(local_ctx);
    GMainLoop* local_loop = g_main_loop_new(local_ctx, FALSE);
    GCancellable* local_cancel = g_cancellable_new();
    {
      std::lock_guard<std::mutex> lock(loop_mutex);
      context = local_ctx;
      loop = local_loop;
      cancellable = local_cancel;
    }

    if (!owner->running_.load(std::memory_order_acquire)) {
      CleanupThreadResources(local_ctx, local_loop, local_cancel, nullptr);
      return;
    }

    GError* err = nullptr;
    GDBusConnection* local_bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, local_cancel, &err);
    if (err != nullptr || local_bus == nullptr) {
      if (err == nullptr || !g_error_matches(err, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
        OPENPICO_LOG_INFO("AvahiMdnsBrowser: system D-Bus unavailable ({}); mDNS disabled",
                          err != nullptr ? err->message : "null bus");
      }
      if (err != nullptr) {
        g_error_free(err);
      }
      CleanupThreadResources(local_ctx, local_loop, local_cancel, nullptr);
      return;
    }

    GVariant* browser_reply = g_dbus_connection_call_sync(
        local_bus, kAvahiBusName, kAvahiServerPath, kAvahiServerIface, "ServiceBrowserNew",
        g_variant_new("(iissu)", kAvahiIfUnspec, kAvahiProtoInet, service_type.c_str(), "",
                      kAvahiLookupFlagsNone),
        G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NONE, 1500, local_cancel, &err);
    if (err != nullptr || browser_reply == nullptr) {
      if (err == nullptr || !g_error_matches(err, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
        OPENPICO_LOG_INFO("AvahiMdnsBrowser: Avahi daemon unavailable ({}); degrading gracefully",
                          err != nullptr ? err->message : "null reply");
      }
      if (err != nullptr) {
        g_error_free(err);
      }
      CleanupThreadResources(local_ctx, local_loop, local_cancel, local_bus);
      return;
    }

    const gchar* path_cstr = nullptr;
    g_variant_get(browser_reply, "(&o)", &path_cstr);
    std::string obj_path = (path_cstr != nullptr) ? path_cstr : "";
    g_variant_unref(browser_reply);

    if (obj_path.empty()) {
      CleanupThreadResources(local_ctx, local_loop, local_cancel, local_bus);
      return;
    }

    signal_ctx = std::make_unique<SignalContext>(
        SignalContext{.owner = owner, .bus = local_bus, .cancellable = local_cancel});
    guint new_sub = g_dbus_connection_signal_subscribe(
        local_bus, kAvahiBusName, kAvahiBrowserIface, "ItemNew", obj_path.c_str(), nullptr,
        G_DBUS_SIGNAL_FLAGS_NONE, &Impl::OnItemNew, signal_ctx.get(), nullptr);
    guint remove_sub = g_dbus_connection_signal_subscribe(
        local_bus, kAvahiBusName, kAvahiBrowserIface, "ItemRemove", obj_path.c_str(), nullptr,
        G_DBUS_SIGNAL_FLAGS_NONE, &Impl::OnItemRemove, signal_ctx.get(), nullptr);

    {
      std::lock_guard<std::mutex> lock(loop_mutex);
      bus = local_bus;
      browser_object_path = obj_path;
      item_new_sub = new_sub;
      item_remove_sub = remove_sub;
    }

    owner->avahi_connected_.store(true, std::memory_order_release);
    if (owner->running_.load(std::memory_order_acquire)) {
      g_main_loop_run(local_loop);
    }
    owner->avahi_connected_.store(false, std::memory_order_release);

    if (new_sub != 0U) {
      g_dbus_connection_signal_unsubscribe(local_bus, new_sub);
    }
    if (remove_sub != 0U) {
      g_dbus_connection_signal_unsubscribe(local_bus, remove_sub);
    }

    GError* free_err = nullptr;
    GVariant* free_res = g_dbus_connection_call_sync(
        local_bus, kAvahiBusName, obj_path.c_str(), kAvahiBrowserIface, "Free", nullptr, nullptr,
        G_DBUS_CALL_FLAGS_NONE, 500, nullptr, &free_err);
    if (free_res != nullptr) {
      g_variant_unref(free_res);
    }
    if (free_err != nullptr) {
      g_error_free(free_err);
    }

    signal_ctx.reset();
    CleanupThreadResources(local_ctx, local_loop, local_cancel, local_bus);
  }

  void CleanupThreadResources(GMainContext* local_ctx, GMainLoop* local_loop,
                              GCancellable* local_cancel, GDBusConnection* local_bus) {
    {
      std::lock_guard<std::mutex> lock(loop_mutex);
      bus = nullptr;
      loop = nullptr;
      context = nullptr;
      cancellable = nullptr;
      browser_object_path.clear();
      item_new_sub = 0;
      item_remove_sub = 0;
    }
    if (local_bus != nullptr) {
      g_object_unref(local_bus);
    }
    if (local_cancel != nullptr) {
      g_object_unref(local_cancel);
    }
    g_main_context_pop_thread_default(local_ctx);
    g_main_loop_unref(local_loop);
    g_main_context_unref(local_ctx);
  }

  void RequestQuit() {
    std::lock_guard<std::mutex> lock(loop_mutex);
    if (cancellable != nullptr) {
      g_cancellable_cancel(cancellable);
    }
    if (loop != nullptr && context != nullptr) {
      GMainLoop* loop_ref = g_main_loop_ref(loop);
      g_main_context_invoke_full(
          context, G_PRIORITY_HIGH,
          [](gpointer data) -> gboolean {
            g_main_loop_quit(static_cast<GMainLoop*>(data));
            return G_SOURCE_REMOVE;
          },
          loop_ref, [](gpointer data) { g_main_loop_unref(static_cast<GMainLoop*>(data)); });
    }
  }
#endif
};

AvahiMdnsBrowser::AvahiMdnsBrowser(std::string service_type)
    : service_type_(std::move(service_type)), impl_(std::make_unique<Impl>()) {}

AvahiMdnsBrowser::~AvahiMdnsBrowser() {
  Stop();
}

bool AvahiMdnsBrowser::Start(std::string local_service_id, uint16_t /*local_tcp_port*/,
                             PeerCallback cb) {
#if defined(OPENPICO_HAS_GIO)
  std::lock_guard<std::mutex> life_lock(impl_->lifecycle_mutex);
#endif
  bool expected = false;
  if (!running_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
    return false;
  }

  {
    std::lock_guard<std::mutex> lock(mutex_);
    local_service_id_ = std::move(local_service_id);
    peer_callback_ = std::move(cb);
    peers_.clear();
  }

#if defined(OPENPICO_HAS_GIO)
  impl_->thread = std::jthread([this]() { impl_->Run(this, service_type_); });
#else
  OPENPICO_LOG_INFO("AvahiMdnsBrowser built without GIO; mDNS browsing disabled");
#endif
  return true;
}

void AvahiMdnsBrowser::Stop() {
#if defined(OPENPICO_HAS_GIO)
  std::lock_guard<std::mutex> life_lock(impl_->lifecycle_mutex);
#endif
  bool expected = true;
  if (!running_.compare_exchange_strong(expected, false, std::memory_order_acq_rel)) {
    return;
  }

#if defined(OPENPICO_HAS_GIO)
  if (impl_ != nullptr) {
    impl_->RequestQuit();
    if (impl_->thread.joinable()) {
      impl_->thread.join();
    }
  }
#endif

  avahi_connected_.store(false, std::memory_order_release);
  std::lock_guard<std::mutex> lock(mutex_);
  peer_callback_ = nullptr;
  peers_.clear();
}

std::vector<DiscoveredPeer> AvahiMdnsBrowser::SnapshotPeers() const {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<DiscoveredPeer> result;
  result.reserve(peers_.size());
  for (const auto& [id, peer] : peers_) {
    (void)id;
    result.push_back(peer);
  }
  return result;
}

void AvahiMdnsBrowser::HandleResolvedPeer(std::string_view instance_or_fullname,
                                          std::string_view ipv4, uint16_t port, int64_t now_ms) {
  const std::string remote_id = ExtractMdnsServiceId(instance_or_fullname);

  PeerCallback cb;
  DiscoveredPeer peer{};
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!ShouldAcceptMdnsPeer(remote_id, local_service_id_, ipv4, port)) {
      return;
    }
    peer = DiscoveredPeer{
        .method = "mdns",
        .remote_id = remote_id,
        .ipv4 = std::string(ipv4),
        .tcp_port = port,
        .last_seen_ms = now_ms,
    };
    peers_[remote_id] = peer;
    cb = peer_callback_;
  }

  if (cb != nullptr) {
    cb(peer, true);
  }
}

void AvahiMdnsBrowser::HandleRemovedPeer(std::string_view instance_or_fullname) {
  const std::string remote_id = ExtractMdnsServiceId(instance_or_fullname);
  if (remote_id.empty()) {
    return;
  }

  PeerCallback cb;
  DiscoveredPeer removed{};
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = peers_.find(remote_id);
    if (it == peers_.end()) {
      return;
    }
    removed = it->second;
    peers_.erase(it);
    cb = peer_callback_;
  }

  if (cb != nullptr) {
    cb(removed, false);
  }
}

MockDiscoveryBackend::MockDiscoveryBackend(std::string method_name)
    : method_name_(std::move(method_name)) {}

bool MockDiscoveryBackend::Start(std::string local_service_id, uint16_t local_tcp_port,
                                 PeerCallback cb) {
  bool expected = false;
  if (!running_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
    return false;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  local_service_id_ = std::move(local_service_id);
  local_tcp_port_ = local_tcp_port;
  peer_callback_ = std::move(cb);
  return true;
}

void MockDiscoveryBackend::Stop() {
  running_.store(false, std::memory_order_release);
  std::lock_guard<std::mutex> lock(mutex_);
  peer_callback_ = nullptr;
  peers_.clear();
}

std::vector<DiscoveredPeer> MockDiscoveryBackend::SnapshotPeers() const {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<DiscoveredPeer> result;
  result.reserve(peers_.size());
  for (const auto& [id, peer] : peers_) {
    (void)id;
    result.push_back(peer);
  }
  return result;
}

void MockDiscoveryBackend::InjectPeerAdded(DiscoveredPeer peer) {
  if (peer.method.empty()) {
    peer.method = method_name_;
  }
  PeerCallback cb;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!running_.load(std::memory_order_acquire) || peer.remote_id.empty() ||
        peer.remote_id == local_service_id_) {
      return;
    }
    peers_[peer.remote_id] = peer;
    cb = peer_callback_;
  }
  if (cb != nullptr) {
    cb(peer, true);
  }
}

void MockDiscoveryBackend::InjectPeerRemoved(std::string_view remote_id) {
  PeerCallback cb;
  DiscoveredPeer removed{};
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = peers_.find(std::string(remote_id));
    if (it == peers_.end()) {
      return;
    }
    removed = it->second;
    peers_.erase(it);
    cb = peer_callback_;
  }
  if (cb != nullptr) {
    cb(removed, false);
  }
}

}  // namespace openpico::protocol
