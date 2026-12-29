#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>

// The caller supplies storage and synchronization. Readers have independent cursors.
class ByteHistory {
 public:
  struct Read { uint64_t start, next, lost; size_t size; };
  void begin(uint8_t *storage, size_t capacity) { data_ = storage; capacity_ = capacity; head_ = 0; }
  uint64_t head() const { return head_; }
  uint64_t oldest() const { return head_ > capacity_ ? head_ - capacity_ : 0; }
  size_t capacity() const { return capacity_; }
  void append(const uint8_t *source, size_t size) {
    if (!size || !capacity_) return;
    const size_t kept = std::min(size, capacity_);
    const uint64_t start = head_ + size - kept;
    const size_t offset = static_cast<size_t>(start % capacity_);
    const size_t first = std::min(kept, capacity_ - offset);
    std::memcpy(data_ + offset, source + size - kept, first);
    std::memcpy(data_, source + size - kept + first, kept - first);
    head_ += size;
  }
  Read copy(uint64_t cursor, uint8_t *destination, size_t maximum) const {
    const uint64_t floor = oldest();
    const uint64_t lost = cursor < floor ? floor - cursor : 0;
    cursor = std::min(head_, std::max(cursor, floor));
    const size_t size = static_cast<size_t>(std::min<uint64_t>(maximum, head_ - cursor));
    if (size && capacity_) {
      const size_t offset = static_cast<size_t>(cursor % capacity_);
      const size_t first = std::min(size, capacity_ - offset);
      std::memcpy(destination, data_ + offset, first);
      std::memcpy(destination + first, data_, size - first);
    }
    return {cursor, cursor + size, lost, size};
  }
 private:
  uint8_t *data_ = nullptr;
  size_t capacity_ = 0;
  uint64_t head_ = 0;
};
