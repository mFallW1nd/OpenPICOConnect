#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

namespace openpico::base {

// Byte buffer mirroring upstream ps_base::DataBuffer semantics with 1.5x growth
// and explicit active offset/headroom support.
class DataBuffer {
 public:
  DataBuffer() noexcept = default;
  explicit DataBuffer(size_t initial_capacity);
  explicit DataBuffer(std::span<const std::byte> data);
  DataBuffer(const void* data, size_t size);
  explicit DataBuffer(std::string_view text);

  DataBuffer(const DataBuffer& other);
  DataBuffer& operator=(const DataBuffer& other);
  DataBuffer(DataBuffer&& other) noexcept;
  DataBuffer& operator=(DataBuffer&& other) noexcept;
  ~DataBuffer() = default;

  [[nodiscard]] const std::byte* Data() const noexcept;
  [[nodiscard]] std::byte* MutableData() noexcept;
  [[nodiscard]] const uint8_t* Bytes() const noexcept;
  [[nodiscard]] uint8_t* MutableBytes() noexcept;

  [[nodiscard]] size_t Size() const noexcept { return size_; }
  [[nodiscard]] size_t Offset() const noexcept { return offset_; }
  [[nodiscard]] size_t Capacity() const noexcept { return capacity_; }
  [[nodiscard]] bool Empty() const noexcept { return size_ == 0; }

  [[nodiscard]] std::span<const std::byte> Span() const noexcept;
  [[nodiscard]] std::span<std::byte> MutableSpan() noexcept;
  [[nodiscard]] std::vector<std::byte> ToVector() const;

  void Clear() noexcept;
  void Reset() noexcept;

  // Ensures at least (headroom + required_size) capacity using 1.5x growth.
  void EnsureCapacityWithHeadroom(size_t required_size, size_t headroom = 0);
  void Resize(size_t new_size);
  void SetData(const void* data, size_t size);
  void SetData(std::span<const std::byte> data);
  void Append(const void* data, size_t size);
  void Append(std::span<const std::byte> data);

  // Advances active read offset by n bytes (clamped to Size()).
  void AdvanceOffset(size_t n) noexcept;
  // Moves unread bytes back to offset 0.
  void Compact() noexcept;

 private:
  size_t offset_ = 0;
  size_t size_ = 0;
  size_t capacity_ = 0;
  std::unique_ptr<std::byte[]> storage_;
};

// Bounds-checked cursor reader over a contiguous byte span (ps_base::DataBufferReader).
class DataBufferReader {
 public:
  explicit DataBufferReader(std::span<const std::byte> span) noexcept;
  DataBufferReader(const void* ptr, size_t size) noexcept;
  explicit DataBufferReader(const DataBuffer& buffer) noexcept;

  [[nodiscard]] bool Read(void* dst, size_t n, bool advance = true) noexcept;
  [[nodiscard]] bool ReadU8(uint8_t* out, bool advance = true) noexcept;
  [[nodiscard]] bool ReadBe16(uint16_t* out, bool advance = true) noexcept;
  [[nodiscard]] bool ReadBe32(uint32_t* out, bool advance = true) noexcept;
  [[nodiscard]] bool ReadBe64(uint64_t* out, bool advance = true) noexcept;
  [[nodiscard]] bool ReadLe32(uint32_t* out, bool advance = true) noexcept;
  [[nodiscard]] bool Skip(size_t n) noexcept;

  [[nodiscard]] size_t Position() const noexcept { return cursor_; }
  [[nodiscard]] size_t Remaining() const noexcept { return end_ - cursor_; }
  [[nodiscard]] bool Empty() const noexcept { return cursor_ >= end_; }
  void Reset() noexcept { cursor_ = 0; }

 private:
  const std::byte* base_ = nullptr;
  size_t end_ = 0;
  size_t cursor_ = 0;
};

// Boyer-Moore-Horspool byte pattern searcher (ps_base::PatternSearch).
class PatternSearch {
 public:
  PatternSearch() = default;
  explicit PatternSearch(std::span<const std::byte> pattern);

  void SetPattern(std::span<const std::byte> pattern);
  [[nodiscard]] bool HasPattern() const noexcept { return !pattern_.empty(); }

  // Returns byte index of first match, or std::string_view::npos if not found.
  [[nodiscard]] size_t FindFirst(std::span<const std::byte> haystack) const noexcept;
  [[nodiscard]] std::vector<size_t> FindAll(std::span<const std::byte> haystack) const;

 private:
  std::vector<std::byte> pattern_;
  std::array<size_t, 256> shift_table_{};
};

}  // namespace openpico::base
