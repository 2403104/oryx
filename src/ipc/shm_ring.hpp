#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <utility>

namespace orxy::ipc {
  // Intel prefetches cache lines in pairs, so 64 bytes is not enough.
  inline constexpr std::size_t kPad = 128;
  inline constexpr std::size_t kPageSize = 4096;
  inline constexpr std::size_t kHugePageSize = 2 * 1024 * 1024;

  using SharedCounter = std::atomic<std::uint64_t>;
  static_assert(SharedCounter::is_always_lock_free, "a lock would not work acorss processes");
  
};