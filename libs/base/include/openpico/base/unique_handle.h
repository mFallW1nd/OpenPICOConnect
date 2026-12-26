#pragma once

#include <dlfcn.h>
#include <unistd.h>

#include <utility>

namespace openpico::base {

// Move-only RAII wrapper for POSIX file descriptors.
class UniqueFd {
 public:
  constexpr UniqueFd() noexcept = default;
  explicit constexpr UniqueFd(int fd) noexcept : fd_(fd) {}
  ~UniqueFd() { Reset(); }

  UniqueFd(const UniqueFd&) = delete;
  UniqueFd& operator=(const UniqueFd&) = delete;

  UniqueFd(UniqueFd&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
  UniqueFd& operator=(UniqueFd&& other) noexcept {
    if (this != &other) {
      Reset(std::exchange(other.fd_, -1));
    }
    return *this;
  }

  [[nodiscard]] int Get() const noexcept { return fd_; }
  [[nodiscard]] bool Valid() const noexcept { return fd_ >= 0; }
  explicit operator bool() const noexcept { return Valid(); }

  [[nodiscard]] int Release() noexcept { return std::exchange(fd_, -1); }

  void Reset(int new_fd = -1) noexcept {
    if (fd_ >= 0) {
      ::close(fd_);
    }
    fd_ = new_fd;
  }

 private:
  int fd_ = -1;
};

// Move-only RAII wrapper for dynamically loaded shared libraries (dlopen/dlclose).
class UniqueDlHandle {
 public:
  constexpr UniqueDlHandle() noexcept = default;
  explicit UniqueDlHandle(void* handle) noexcept : handle_(handle) {}
  ~UniqueDlHandle() { Reset(); }

  UniqueDlHandle(const UniqueDlHandle&) = delete;
  UniqueDlHandle& operator=(const UniqueDlHandle&) = delete;

  UniqueDlHandle(UniqueDlHandle&& other) noexcept
      : handle_(std::exchange(other.handle_, nullptr)) {}
  UniqueDlHandle& operator=(UniqueDlHandle&& other) noexcept {
    if (this != &other) {
      Reset(std::exchange(other.handle_, nullptr));
    }
    return *this;
  }

  static UniqueDlHandle Open(const char* library_name, int flags = RTLD_LAZY | RTLD_LOCAL) {
    if (library_name == nullptr) {
      return UniqueDlHandle{};
    }
    return UniqueDlHandle{::dlopen(library_name, flags)};
  }

  [[nodiscard]] void* Get() const noexcept { return handle_; }
  [[nodiscard]] bool Valid() const noexcept { return handle_ != nullptr; }
  explicit operator bool() const noexcept { return Valid(); }

  template <typename FnPtr>
  [[nodiscard]] FnPtr LoadSymbol(const char* symbol_name) const noexcept {
    if (handle_ == nullptr || symbol_name == nullptr) {
      return nullptr;
    }
    void* raw = ::dlsym(handle_, symbol_name);
    return reinterpret_cast<FnPtr>(raw);
  }

  void Reset(void* new_handle = nullptr) noexcept {
    if (handle_ != nullptr) {
      ::dlclose(handle_);
    }
    handle_ = new_handle;
  }

 private:
  void* handle_ = nullptr;
};

}  // namespace openpico::base
