#pragma once
// Fixed-capacity object pool: O(1) acquire/release with an intrusive free
// list, zero heap traffic on the hot path, and stable addresses (so intrusive
// pointers into pooled objects stay valid for the object's lifetime).

#include <cstddef>
#include <memory>
#include <new>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace qm {

template <class T>
class ObjectPool {
  static_assert(std::is_nothrow_destructible_v<T>);

  union Slot {
    Slot* next;
    alignas(T) unsigned char storage[sizeof(T)];
  };

 public:
  explicit ObjectPool(std::size_t capacity) : capacity_(capacity), slots_(new Slot[capacity]) {
    for (std::size_t i = 0; i + 1 < capacity_; ++i) slots_[i].next = &slots_[i + 1];
    if (capacity_) slots_[capacity_ - 1].next = nullptr;
    free_ = capacity_ ? &slots_[0] : nullptr;
  }
  ObjectPool(const ObjectPool&) = delete;
  ObjectPool& operator=(const ObjectPool&) = delete;

  /// Construct a T in a free slot. Returns nullptr when exhausted.
  template <class... Args>
  T* acquire(Args&&... args) noexcept(std::is_nothrow_constructible_v<T, Args...>) {
    Slot* s = free_;
    if (!s) [[unlikely]]
      return nullptr;
    free_ = s->next;
    ++live_;
    return ::new (static_cast<void*>(s->storage)) T(std::forward<Args>(args)...);
  }

  void release(T* p) noexcept {
    p->~T();
    Slot* s = reinterpret_cast<Slot*>(p);
    s->next = free_;
    free_ = s;
    --live_;
  }

  std::size_t capacity() const noexcept { return capacity_; }
  std::size_t live() const noexcept { return live_; }
  bool owns(const T* p) const noexcept {
    const auto* b = reinterpret_cast<const unsigned char*>(slots_.get());
    const auto* q = reinterpret_cast<const unsigned char*>(p);
    return q >= b && q < b + capacity_ * sizeof(Slot);
  }

 private:
  std::size_t capacity_;
  std::unique_ptr<Slot[]> slots_;
  Slot* free_ = nullptr;
  std::size_t live_ = 0;
};

}  // namespace qm
