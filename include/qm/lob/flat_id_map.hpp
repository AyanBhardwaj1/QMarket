#pragma once
// Open-addressing hash map OrderId -> V* with linear probing, Fibonacci
// hashing and backward-shift deletion (no tombstones, so probe lengths stay
// short under heavy add/cancel churn). Key 0 is reserved as "empty".

#include <bit>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <vector>

#include "qm/core/types.hpp"

namespace qm::lob {

template <class V>
class FlatIdMap {
  struct Entry {
    OrderId key = kInvalidOrder;
    V* value = nullptr;
  };

 public:
  explicit FlatIdMap(std::size_t expected) {
    std::size_t cap = 16;
    while (cap < expected * 2) cap <<= 1;  // load factor <= 0.5
    table_.resize(cap);
    mask_ = cap - 1;
    shift_ = 64 - static_cast<unsigned>(std::countr_zero(cap));
  }

  std::size_t size() const noexcept { return size_; }

  V* find(OrderId k) const noexcept {
    for (std::size_t i = home(k);; i = (i + 1) & mask_) {
      const Entry& e = table_[i];
      if (e.key == k) return e.value;
      if (e.key == kInvalidOrder) return nullptr;
    }
  }

  /// Returns false if the key already exists or the table is at capacity.
  bool insert(OrderId k, V* v) noexcept {
    if (k == kInvalidOrder || size_ * 2 >= table_.size()) return false;
    for (std::size_t i = home(k);; i = (i + 1) & mask_) {
      Entry& e = table_[i];
      if (e.key == k) return false;
      if (e.key == kInvalidOrder) {
        e.key = k;
        e.value = v;
        ++size_;
        return true;
      }
    }
  }

  bool erase(OrderId k) noexcept {
    std::size_t i = home(k);
    for (;; i = (i + 1) & mask_) {
      if (table_[i].key == k) break;
      if (table_[i].key == kInvalidOrder) return false;
    }
    // Backward-shift deletion: pull later cluster members into the hole if
    // their home slot is cyclically at or before the hole.
    std::size_t hole = i;
    for (std::size_t j = (hole + 1) & mask_;; j = (j + 1) & mask_) {
      if (table_[j].key == kInvalidOrder) break;
      const std::size_t h = home(table_[j].key);
      const bool movable = ((j - h) & mask_) >= ((j - hole) & mask_);
      if (movable) {
        table_[hole] = table_[j];
        hole = j;
      }
    }
    table_[hole] = Entry{};
    --size_;
    return true;
  }

 private:
  std::size_t home(OrderId k) const noexcept {
    return static_cast<std::size_t>((k * 0x9E3779B97F4A7C15ULL) >> shift_);
  }
  std::vector<Entry> table_;
  std::size_t mask_ = 0, size_ = 0;
  unsigned shift_ = 60;
};

}  // namespace qm::lob
