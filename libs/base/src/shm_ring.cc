#include "openpico/base/shm_ring.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>

#include "openpico/base/unique_handle.h"

namespace openpico::base {
namespace {

class SemGuard {
 public:
  explicit SemGuard(sem_t* sem) noexcept : sem_(sem) {
    if (sem_ != nullptr && sem_ != SEM_FAILED) {
      while (::sem_wait(sem_) != 0) {
        if (errno != EINTR) {
          locked_ = false;
          return;
        }
      }
      locked_ = true;
    }
  }
  ~SemGuard() {
    if (locked_ && sem_ != nullptr && sem_ != SEM_FAILED) {
      ::sem_post(sem_);
    }
  }
  [[nodiscard]] bool Locked() const noexcept { return locked_; }

  SemGuard(const SemGuard&) = delete;
  SemGuard& operator=(const SemGuard&) = delete;

 private:
  sem_t* sem_ = SEM_FAILED;
  bool locked_ = false;
};

}  // namespace

SharedSingleBuffer::~SharedSingleBuffer() {
  Close();
}

std::string SharedSingleBuffer::NormalizePosixName(std::string_view name) {
  if (name.empty()) {
    return {};
  }
  if (name.front() == '/') {
    return std::string(name);
  }
  std::string out;
  out.reserve(name.size() + 1U);
  out.push_back('/');
  out.append(name);
  return out;
}

bool SharedSingleBuffer::Init(std::string_view name, size_t size) {
  if (name.empty() || name.size() > kMaxNameLength || size == 0) {
    return false;
  }
  Close();

  shm_name_ = NormalizePosixName(name);
  sem_name_ = shm_name_ + "_mtx";
  name_ = std::string(name);

  sem_t* sem = ::sem_open(sem_name_.c_str(), O_CREAT, 0600, 1U);
  if (sem == SEM_FAILED) {
    return false;
  }

  UniqueFd fd(::shm_open(shm_name_.c_str(), O_CREAT | O_RDWR, 0600));
  if (!fd.Valid()) {
    ::sem_close(sem);
    return false;
  }

  {
    SemGuard guard(sem);
    if (!guard.Locked()) {
      ::sem_close(sem);
      return false;
    }
    struct stat st{};
    if (::fstat(fd.Get(), &st) != 0) {
      ::sem_close(sem);
      return false;
    }
    if (static_cast<size_t>(st.st_size) != size) {
      if (::ftruncate(fd.Get(), static_cast<off_t>(size)) != 0) {
        ::sem_close(sem);
        return false;
      }
    }
  }

  void* ptr = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd.Get(), 0);
  if (ptr == MAP_FAILED) {
    ::sem_close(sem);
    return false;
  }

  mapped_ = static_cast<std::byte*>(ptr);
  size_ = size;
  sem_ = sem;
  return true;
}

ptrdiff_t SharedSingleBuffer::Write(size_t offset, std::span<const std::byte> data) {
  if (mapped_ == nullptr || sem_ == SEM_FAILED || offset >= size_) {
    return -1;
  }
  SemGuard guard(sem_);
  if (!guard.Locked()) {
    return -1;
  }
  const size_t avail = size_ - offset;
  const size_t to_copy = std::min(avail, data.size());
  if (to_copy > 0) {
    std::memcpy(mapped_ + offset, data.data(), to_copy);
  }
  return static_cast<ptrdiff_t>(to_copy);
}

ptrdiff_t SharedSingleBuffer::Read(size_t offset, std::span<std::byte> out) {
  if (mapped_ == nullptr || sem_ == SEM_FAILED || offset >= size_) {
    return -1;
  }
  SemGuard guard(sem_);
  if (!guard.Locked()) {
    return -1;
  }
  const size_t avail = size_ - offset;
  const size_t to_copy = std::min(avail, out.size());
  if (to_copy > 0) {
    std::memcpy(out.data(), mapped_ + offset, to_copy);
  }
  return static_cast<ptrdiff_t>(to_copy);
}

void SharedSingleBuffer::Close() noexcept {
  if (mapped_ != nullptr) {
    ::munmap(mapped_, size_);
    mapped_ = nullptr;
  }
  size_ = 0;
  if (sem_ != SEM_FAILED && sem_ != nullptr) {
    ::sem_close(sem_);
    sem_ = SEM_FAILED;
  }
}

void SharedSingleBuffer::ResetAndUnlink() noexcept {
  const std::string shm_copy = shm_name_;
  const std::string sem_copy = sem_name_;
  Close();
  if (!shm_copy.empty()) {
    ::shm_unlink(shm_copy.c_str());
  }
  if (!sem_copy.empty()) {
    ::sem_unlink(sem_copy.c_str());
  }
}

void SharedSingleBuffer::Unlink(std::string_view name) noexcept {
  if (name.empty()) {
    return;
  }
  const std::string shm_name = NormalizePosixName(name);
  const std::string sem_name = shm_name + "_mtx";
  ::shm_unlink(shm_name.c_str());
  ::sem_unlink(sem_name.c_str());
}

}  // namespace openpico::base
