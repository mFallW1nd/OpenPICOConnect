#pragma once

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "openpico/protocol/discovery.h"

namespace openpico::protocol {

// Exact upstream mDNS service type (WP-3 §1.1, DnssdServiceMac 0x1003f1218).
inline constexpr std::string_view kMdnsServiceType = "_picoxrss2._tcp";

// Extracts remote service_id from DNS-SD instance name or fullname (prefix before first '.').
// Matches DnssdServiceMac::ResolveCallback (0x100184b58).
[[nodiscard]] std::string ExtractMdnsServiceId(std::string_view instance_or_fullname);

// Validates resolved mDNS record (browse-only, IPv4-only, TXT ignored, drops self).
[[nodiscard]] bool ShouldAcceptMdnsPeer(std::string_view remote_id, std::string_view local_id,
                                        std::string_view ipv4, uint16_t port) noexcept;

// Browse-only Linux Avahi D-Bus mDNS backend (org.freedesktop.Avahi via GIO when available).
// Gracefully degrades to no-op if Avahi or system D-Bus is unavailable in the environment.
class AvahiMdnsBrowser : public IDiscoveryBackend {
 public:
  explicit AvahiMdnsBrowser(std::string service_type = std::string(kMdnsServiceType));
  ~AvahiMdnsBrowser() override;

  AvahiMdnsBrowser(const AvahiMdnsBrowser&) = delete;
  AvahiMdnsBrowser& operator=(const AvahiMdnsBrowser&) = delete;

  [[nodiscard]] std::string_view MethodName() const override { return "mdns"; }

  bool Start(std::string local_service_id, uint16_t local_tcp_port, PeerCallback cb) override;
  void Stop() override;
  [[nodiscard]] std::vector<DiscoveredPeer> SnapshotPeers() const override;

  // True when actively connected to org.freedesktop.Avahi on the system D-Bus.
  [[nodiscard]] bool IsAvahiConnected() const noexcept {
    return avahi_connected_.load(std::memory_order_acquire);
  }

  // Exposed for deterministic testing of Avahi resolve/remove handling without a live daemon.
  void HandleResolvedPeer(std::string_view instance_or_fullname, std::string_view ipv4,
                          uint16_t port, int64_t now_ms);
  void HandleRemovedPeer(std::string_view instance_or_fullname);

 private:
  struct Impl;

  std::string service_type_;
  mutable std::mutex mutex_;
  std::string local_service_id_;
  PeerCallback peer_callback_;
  std::map<std::string, DiscoveredPeer> peers_;

  std::unique_ptr<Impl> impl_;
  std::atomic<bool> running_{false};
  std::atomic<bool> avahi_connected_{false};
};

// Injectable mock discovery backend for deterministic unit & loopback CI tests.
class MockDiscoveryBackend : public IDiscoveryBackend {
 public:
  explicit MockDiscoveryBackend(std::string method_name = "mock");
  ~MockDiscoveryBackend() override = default;

  [[nodiscard]] std::string_view MethodName() const override { return method_name_; }

  bool Start(std::string local_service_id, uint16_t local_tcp_port, PeerCallback cb) override;
  void Stop() override;
  [[nodiscard]] std::vector<DiscoveredPeer> SnapshotPeers() const override;

  void InjectPeerAdded(DiscoveredPeer peer);
  void InjectPeerRemoved(std::string_view remote_id);
  [[nodiscard]] bool IsRunning() const noexcept {
    return running_.load(std::memory_order_acquire);
  }

 private:
  std::string method_name_;
  mutable std::mutex mutex_;
  std::string local_service_id_;
  uint16_t local_tcp_port_ = 0;
  PeerCallback peer_callback_;
  std::map<std::string, DiscoveredPeer> peers_;
  std::atomic<bool> running_{false};
};

}  // namespace openpico::protocol
