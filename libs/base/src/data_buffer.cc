#include "openpico/base/data_buffer.h"

#include <algorithm>
#include <cstring>
#include <utility>

namespace openpico::base {

DataBuffer::DataBuffer(size_t initial_capacity) {
  if (initial_capacity > 0) {
    storage_ = std::make_unique<std::byte[]>(initial_capacity);
    capacity_ = initial_capacity;
  }
}

DataBuffer::DataBuffer(std::span<const std::byte> data) {
  SetData(data);
}

DataBuffer::DataBuffer(const void* data, size_t size) {
  SetData(data, size);
}

DataBuffer::DataBuffer(std::string_view text) {
  SetData(text.data(), text.size());
}

DataBuffer::DataBuffer(const DataBuffer& other) {
  SetData(other.Span());
}

DataBuffer& DataBuffer::operator=(const DataBuffer& other) {
  if (this != &other) {
    SetData(other.Span());
  }
  return *this;
}

DataBuffer::DataBuffer(DataBuffer&& other) noexcept
    : offset_(std::exchange(other.offset_, 0)),
      size_(std::exchange(other.size_, 0)),
      capacity_(std::exchange(other.capacity_, 0)),
      storage_(std::move(other.storage_)) {}

DataBuffer& DataBuffer::operator=(DataBuffer&& other) noexcept {
  if (this != &other) {
    offset_ = std::exchange(other.offset_, 0);
    size_ = std::exchange(other.size_, 0);
    capacity_ = std::exchange(other.capacity_, 0);
    storage_ = std::move(other.storage_);
  }
  return *this;
}

const std::byte* DataBuffer::Data() const noexcept {
  return storage_ ? (storage_.get() + offset_) : nullptr;
}

std::byte* DataBuffer::MutableData() noexcept {
  return storage_ ? (storage_.get() + offset_) : nullptr;
}

const uint8_t* DataBuffer::Bytes() const noexcept {
  return reinterpret_cast<const uint8_t*>(Data());
}

uint8_t* DataBuffer::MutableBytes() noexcept {
  return reinterpret_cast<uint8_t*>(MutableData());
}

std::span<const std::byte> DataBuffer::Span() const noexcept {
  return {Data(), size_};
}

std::span<std::byte> DataBuffer::MutableSpan() noexcept {
  return {MutableData(), size_};
}

std::vector<std::byte> DataBuffer::ToVector() const {
  if (size_ == 0 || storage_ == nullptr) {
    return {};
  }
  return {Data(), Data() + size_};
}

void DataBuffer::Clear() noexcept {
  offset_ = 0;
  size_ = 0;
}

void DataBuffer::Reset() noexcept {
  offset_ = 0;
  size_ = 0;
  capacity_ = 0;
  storage_.reset();
}

void DataBuffer::EnsureCapacityWithHeadroom(size_t required_size, size_t headroom) {
  const size_t total_needed = required_size + headroom;
  if (offset_ >= headroom && offset_ + required_size <= capacity_) {
    return;
  }
  if (total_needed <= capacity_ && storage_ != nullptr) {
    if (size_ > 0 && offset_ != headroom) {
      std::memmove(storage_.get() + headroom, storage_.get() + offset_, size_);
    }
    offset_ = headroom;
    return;
  }

  // Upstream ps_base::DataBuffer grows by 1.5x (cap + (cap >> 1)).
  size_t new_cap = capacity_ > 0 ? (capacity_ + (capacity_ >> 1)) : 0;
  if (new_cap < total_needed) {
    new_cap = total_needed;
  }

  auto new_storage = std::make_unique<std::byte[]>(new_cap);
  if (size_ > 0 && storage_ != nullptr) {
    std::memcpy(new_storage.get() + headroom, storage_.get() + offset_, size_);
  }
  storage_ = std::move(new_storage);
  offset_ = headroom;
  capacity_ = new_cap;
}

void DataBuffer::Resize(size_t new_size) {
  EnsureCapacityWithHeadroom(new_size, 0);
  size_ = new_size;
}

void DataBuffer::SetData(const void* data, size_t size) {
  offset_ = 0;
  size_ = 0;
  if (data == nullptr || size == 0) {
    return;
  }
  EnsureCapacityWithHeadroom(size, 0);
  std::memcpy(storage_.get(), data, size);
  size_ = size;
}

void DataBuffer::SetData(std::span<const std::byte> data) {
  SetData(data.data(), data.size());
}

void DataBuffer::Append(const void* data, size_t size) {
  if (data == nullptr || size == 0) {
    return;
  }
  if (offset_ + size_ + size > capacity_) {
    if (offset_ > 0 && size_ + size <= capacity_) {
      Compact();
    } else {
      EnsureCapacityWithHeadroom(size_ + size, 0);
    }
  }
  std::memcpy(storage_.get() + offset_ + size_, data, size);
  size_ += size;
}

void DataBuffer::Append(std::span<const std::byte> data) {
  Append(data.data(), data.size());
}

void DataBuffer::AdvanceOffset(size_t n) noexcept {
  const size_t step = std::min(n, size_);
  offset_ += step;
  size_ -= step;
  if (size_ == 0) {
    offset_ = 0;
  }
}

void DataBuffer::Compact() noexcept {
  if (offset_ == 0 || storage_ == nullptr) {
    return;
  }
  if (size_ > 0) {
    std::memmove(storage_.get(), storage_.get() + offset_, size_);
  }
  offset_ = 0;
}

DataBufferReader::DataBufferReader(std::span<const std::byte> span) noexcept
    : base_(span.data()), end_(span.size()), cursor_(0) {}

DataBufferReader::DataBufferReader(const void* ptr, size_t size) noexcept
    : base_(static_cast<const std::byte*>(ptr)), end_(ptr ? size : 0), cursor_(0) {}

DataBufferReader::DataBufferReader(const DataBuffer& buffer) noexcept
    : base_(buffer.Data()), end_(buffer.Size()), cursor_(0) {}

bool DataBufferReader::Read(void* dst, size_t n, bool advance) noexcept {
  if (n == 0) {
    return true;
  }
  if (base_ == nullptr || dst == nullptr || n > Remaining()) {
    return false;
  }
  std::memcpy(dst, base_ + cursor_, n);
  if (advance) {
    cursor_ += n;
  }
  return true;
}

bool DataBufferReader::ReadU8(uint8_t* out, bool advance) noexcept {
  return Read(out, sizeof(uint8_t), advance);
}

bool DataBufferReader::ReadBe16(uint16_t* out, bool advance) noexcept {
  uint8_t b[2] = {};
  if (out == nullptr || !Read(b, sizeof(b), advance)) {
    return false;
  }
  *out = static_cast<uint16_t>((static_cast<uint16_t>(b[0]) << 8U) |
                               static_cast<uint16_t>(b[1]));
  return true;
}

bool DataBufferReader::ReadBe32(uint32_t* out, bool advance) noexcept {
  uint8_t b[4] = {};
  if (out == nullptr || !Read(b, sizeof(b), advance)) {
    return false;
  }
  *out = (static_cast<uint32_t>(b[0]) << 24U) | (static_cast<uint32_t>(b[1]) << 16U) |
         (static_cast<uint32_t>(b[2]) << 8U) | static_cast<uint32_t>(b[3]);
  return true;
}

bool DataBufferReader::ReadBe64(uint64_t* out, bool advance) noexcept {
  uint8_t b[8] = {};
  if (out == nullptr || !Read(b, sizeof(b), advance)) {
    return false;
  }
  *out = (static_cast<uint64_t>(b[0]) << 56U) | (static_cast<uint64_t>(b[1]) << 48U) |
         (static_cast<uint64_t>(b[2]) << 40U) | (static_cast<uint64_t>(b[3]) << 32U) |
         (static_cast<uint64_t>(b[4]) << 24U) | (static_cast<uint64_t>(b[5]) << 16U) |
         (static_cast<uint64_t>(b[6]) << 8U) | static_cast<uint64_t>(b[7]);
  return true;
}

bool DataBufferReader::ReadLe32(uint32_t* out, bool advance) noexcept {
  uint8_t b[4] = {};
  if (out == nullptr || !Read(b, sizeof(b), advance)) {
    return false;
  }
  *out = static_cast<uint32_t>(b[0]) | (static_cast<uint32_t>(b[1]) << 8U) |
         (static_cast<uint32_t>(b[2]) << 16U) | (static_cast<uint32_t>(b[3]) << 24U);
  return true;
}

bool DataBufferReader::Skip(size_t n) noexcept {
  if (n > Remaining()) {
    return false;
  }
  cursor_ += n;
  return true;
}

PatternSearch::PatternSearch(std::span<const std::byte> pattern) {
  SetPattern(pattern);
}

void PatternSearch::SetPattern(std::span<const std::byte> pattern) {
  pattern_.assign(pattern.begin(), pattern.end());
  const size_t m = pattern_.size();
  shift_table_.fill(m > 0 ? m : 1);
  if (m <= 1) {
    return;
  }
  for (size_t i = 0; i + 1 < m; ++i) {
    shift_table_[static_cast<uint8_t>(pattern_[i])] = m - 1 - i;
  }
}

size_t PatternSearch::FindFirst(std::span<const std::byte> haystack) const noexcept {
  const size_t m = pattern_.size();
  const size_t n = haystack.size();
  if (m == 0 || m > n) {
    return std::string_view::npos;
  }
  size_t pos = 0;
  while (pos <= n - m) {
    size_t j = m - 1;
    while (haystack[pos + j] == pattern_[j]) {
      if (j == 0) {
        return pos;
      }
      --j;
    }
    pos += shift_table_[static_cast<uint8_t>(haystack[pos + m - 1])];
  }
  return std::string_view::npos;
}

std::vector<size_t> PatternSearch::FindAll(std::span<const std::byte> haystack) const {
  std::vector<size_t> matches;
  const size_t m = pattern_.size();
  const size_t n = haystack.size();
  if (m == 0 || m > n) {
    return matches;
  }
  size_t pos = 0;
  while (pos <= n - m) {
    size_t j = m - 1;
    while (haystack[pos + j] == pattern_[j]) {
      if (j == 0) {
        matches.push_back(pos);
        break;
      }
      --j;
    }
    pos += shift_table_[static_cast<uint8_t>(haystack[pos + m - 1])];
  }
  return matches;
}

}  // namespace openpico::base
