#pragma once
// Three-level hierarchical bitset over up to 64^3 = 262,144 price ticks.
//
// Used by the order book to find the next non-empty price level in O(1)
// (three word lookups + one tzcnt/lzcnt) instead of scanning a price ladder
// or walking a tree. Each summary bit records "some bit set in the 64-bit word
// below me", so set/clear touch at most three words.

#include <bit>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <vector>

namespace qm::lob {

class HierBitset {
 public:
  static constexpr std::size_t npos = ~std::size_t{0};
  static constexpr std::size_t kMaxBits = 64ull * 64ull * 64ull;

  explicit HierBitset(std::size_t nbits) : n_(nbits), l0_((nbits + 63) / 64, 0), l1_((nbits + 4095) / 4096, 0) {
    if (nbits == 0 || nbits > kMaxBits) throw std::invalid_argument("HierBitset: size out of range");
  }

  std::size_t size() const noexcept { return n_; }
  bool any() const noexcept { return l2_ != 0; }

  bool test(std::size_t i) const noexcept { return (l0_[i >> 6] >> (i & 63)) & 1u; }

  void set(std::size_t i) noexcept {
    l0_[i >> 6] |= bit(i & 63);
    l1_[i >> 12] |= bit((i >> 6) & 63);
    l2_ |= bit(i >> 12);
  }

  void clear(std::size_t i) noexcept {
    const std::size_t w = i >> 6;
    l0_[w] &= ~bit(i & 63);
    if (l0_[w] == 0) {
      const std::size_t w1 = i >> 12;
      l1_[w1] &= ~bit(w & 63);
      if (l1_[w1] == 0) l2_ &= ~bit(w1);
    }
  }

  /// Smallest set index >= i, or npos.
  std::size_t next_ge(std::size_t i) const noexcept {
    if (i >= n_) return npos;
    std::size_t w = i >> 6;
    std::uint64_t m = l0_[w] & (~std::uint64_t{0} << (i & 63));
    if (m) return (w << 6) + static_cast<std::size_t>(std::countr_zero(m));
    std::size_t w1 = w >> 6;
    const std::size_t b = (w & 63) + 1;
    std::uint64_t m1 = b < 64 ? (l1_[w1] & (~std::uint64_t{0} << b)) : 0;
    if (!m1) {
      const std::size_t b2 = w1 + 1;
      const std::uint64_t m2 = b2 < 64 ? (l2_ & (~std::uint64_t{0} << b2)) : 0;
      if (!m2) return npos;
      w1 = static_cast<std::size_t>(std::countr_zero(m2));
      m1 = l1_[w1];
    }
    w = (w1 << 6) + static_cast<std::size_t>(std::countr_zero(m1));
    return (w << 6) + static_cast<std::size_t>(std::countr_zero(l0_[w]));
  }

  /// Largest set index <= i, or npos.
  std::size_t prev_le(std::size_t i) const noexcept {
    if (i >= n_) i = n_ - 1;
    std::size_t w = i >> 6;
    std::uint64_t m = l0_[w] & (~std::uint64_t{0} >> (63 - (i & 63)));
    if (m) return (w << 6) + 63 - static_cast<std::size_t>(std::countl_zero(m));
    std::size_t w1 = w >> 6;
    const std::size_t b = w & 63;
    std::uint64_t m1 = b > 0 ? (l1_[w1] & (bit(b) - 1)) : 0;
    if (!m1) {
      const std::uint64_t m2 = w1 > 0 ? (l2_ & (bit(w1) - 1)) : 0;
      if (!m2) return npos;
      w1 = 63 - static_cast<std::size_t>(std::countl_zero(m2));
      m1 = l1_[w1];
    }
    w = (w1 << 6) + 63 - static_cast<std::size_t>(std::countl_zero(m1));
    return (w << 6) + 63 - static_cast<std::size_t>(std::countl_zero(l0_[w]));
  }

 private:
  static constexpr std::uint64_t bit(std::size_t k) noexcept { return std::uint64_t{1} << k; }
  std::size_t n_;
  std::vector<std::uint64_t> l0_, l1_;
  std::uint64_t l2_ = 0;
};

}  // namespace qm::lob
