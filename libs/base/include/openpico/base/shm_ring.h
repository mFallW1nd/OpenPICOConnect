#pragma once

#include <semaphore.h>

#include <cstddef>
#include <span>
#include <string>
#include <string_view>

namespace openpico::base {

// Clean-room POSIX shared memory single buffer replacing upstream SharedSingleBufferImpl.
// Fixes both verified upstream bugs (PIT-WIRE-05):
// 1. Write(offset, ...) / Read(offset, ...) index caller buffer at [0..copied-1], not [offset..].
// 2. Remove() unlinks SHM via shm_unlink() AND mutex via sem_unlink() (not shm_unlink on _mtx).
class SharedSingleBuffer {
 public:
  static constexpr size_t kMaxNameLength = 1023U;

  SharedSingleBuffer() = default;
  ~SharedSingleBuffer();

  SharedSingleBuffer(const SharedSingleBuffer&) = delete;
  SharedSingleBuffer& operator=(const SharedSingleBuffer&) = delete;

  // Opens or creates /<name> (size bytes, mode 0644) and POSIX semaphore /<name>_mtx.
  [[nodiscard]] bool Init(std::string_view name, size_t size);

  // Writes data starting at byte offset in SHM. Returns bytes written, or -1 on error.
  [[nodiscard]] ptrdiff_t Write(size_t offset, std::span<const std::byte> data);
  [[nodiscard]] ptrdiff_t Write(std::span<const std::byte> data) { return Write(0U, data); }

  // Reads up to out.size() bytes starting at offset in SHM. Returns bytes read, or -1 on error.
  [[nodiscard]] ptrdiff_t Read(size_t offset, std::span<std::byte> out);
  [[nodiscard]] ptrdiff_t Read(std::span<std::byte> out) { return Read(0U, out); }

  // Unmaps memory and closes semaphore handle without unlinking named kernel objects.
  void Close() noexcept;

  // Closes and unlinks both SHM segment and semaphore (suitable for owner teardown).
  void ResetAndUnlink() noexcept;

  // Unlinks named SHM and semaphore by base name.
  static void Unlink(std::string_view name) noexcept;

  [[nodiscard]] bool IsInitialized() const noexcept { return mapped_ != nullptr; }
  [[nodiscard]] size_t Size() const noexcept { return size_; }
  [[nodiscard]] const std::string& Name() const noexcept { return name_; }

 private:
  static std::string NormalizePosixName(std::string_view name);

  std::string name_;
  std::string shm_name_;
  std::string sem_name_;
  size_t size_ = 0;
  std::byte* mapped_ = nullptr;
  sem_t* sem_ = SEM_FAILED;
};

}  // namespace openpico::base
