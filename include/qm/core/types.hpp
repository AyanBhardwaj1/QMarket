#pragma once
// Fundamental vocabulary types. Prices are integer ticks to make the matching
// engine exact and branch-cheap; conversion to/from decimal happens at the edge.

#include <cstddef>
#include <cstdint>
#include <limits>

namespace qm {

using Price = std::int64_t;      // integer ticks
using Qty = std::int64_t;        // shares / contracts
using OrderId = std::uint64_t;   // exchange-assigned or client id
using Timestamp = std::int64_t;  // nanoseconds since epoch / simulation start

enum class Side : std::uint8_t { Buy = 0, Sell = 1 };

constexpr Side opposite(Side s) noexcept { return s == Side::Buy ? Side::Sell : Side::Buy; }
constexpr int side_sign(Side s) noexcept { return s == Side::Buy ? +1 : -1; }

inline constexpr Price kInvalidPrice = std::numeric_limits<Price>::min();
inline constexpr OrderId kInvalidOrder = 0;
inline constexpr std::size_t kCacheLine = 64;

inline constexpr Timestamp kNanosPerSecond = 1'000'000'000;

}  // namespace qm
