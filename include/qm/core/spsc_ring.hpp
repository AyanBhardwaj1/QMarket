#pragma once
// Wait-free single-producer / single-consumer ring buffer.
//
// Design notes (the classic low-latency recipe):
//  * power-of-two capacity -> index masking instead of modulo
//  * head/tail on separate cache lines to avoid false sharing
//  * each side caches the other side's index and only re-reads the shared
//    atomic when the cached value says the queue looks full/empty; this cuts
//    cross-core cache-line traffic dramatically under load
//  * acquire/release ordering only (no seq_cst fences)

#include <atomic>
#include <cstddef>
#include <memory>
#include <new>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include "qm/core/types.hpp"

namespace qm {

template <class T>
class SpscRing {
  static_assert(std::is_nothrow_move_constructible_v<T>, "T must be nothrow movable");

 public:
  explicit SpscRing(std::size_t capacity_pow2) : mask_(capacity_pow2 - 1), buf_(alloc(capacity_pow2)) {
    if (capacity_pow2 < 2 || (capacity_pow2 & mask_) != 0)
      throw std::invalid_argument("SpscRing: capacity must be a power of two >= 2");
  }
  ~SpscRing() {
    while (pop()) {
    }
  }
  SpscRing(const SpscRing&) = delete;
  SpscRing& operator=(const SpscRing&) = delete;

  /// Producer side. Returns false if the ring is full.
  template <class... Args>
  bool emplace(Args&&... args) noexcept(std::is_nothrow_constructible_v<T, Args...>) {
    const std::size_t t = tail_.load(std::memory_order_relaxed);
    if (t - head_cache_ > mask_) {
      head_cache_ = head_.load(std::memory_order_acquire);
      if (t - head_cache_ > mask_) return false;
    }
    ::new (static_cast<void*>(&buf_[t & mask_])) T(std::forward<Args>(args)...);
    tail_.store(t + 1, std::memory_order_release);
    return true;
  }
  bool push(const T& v) noexcept(std::is_nothrow_copy_constructible_v<T>) { return emplace(v); }
  bool push(T&& v) noexcept { return emplace(std::move(v)); }

  /// Consumer side. Returns nullopt if empty.
  std::optional<T> pop() noexcept {
    const std::size_t h = head_.load(std::memory_order_relaxed);
    if (h == tail_cache_) {
      tail_cache_ = tail_.load(std::memory_order_acquire);
      if (h == tail_cache_) return std::nullopt;
    }
    T* slot = std::launder(reinterpret_cast<T*>(&buf_[h & mask_]));
    std::optional<T> out(std::move(*slot));
    slot->~T();
    head_.store(h + 1, std::memory_order_release);
    return out;
  }

  std::size_t size_approx() const noexcept {
    return tail_.load(std::memory_order_acquire) - head_.load(std::memory_order_acquire);
  }
  std::size_t capacity() const noexcept { return mask_ + 1; }

 private:
  struct alignas(T) Cell {
    unsigned char b[sizeof(T)];
  };
  static std::unique_ptr<Cell[]> alloc(std::size_t n) { return std::unique_ptr<Cell[]>(new Cell[n]); }

  const std::size_t mask_;
  std::unique_ptr<Cell[]> buf_;
  alignas(kCacheLine) std::atomic<std::size_t> head_{0};  // consumer-owned
  alignas(kCacheLine) std::size_t tail_cache_ = 0;        // consumer's view of tail
  alignas(kCacheLine) std::atomic<std::size_t> tail_{0};  // producer-owned
  alignas(kCacheLine) std::size_t head_cache_ = 0;        // producer's view of head
};

}  // namespace qm
