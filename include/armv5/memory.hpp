// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace armv5 {

// Addresses and sizes are bytes. Aliases lend overlapping host spans. The owner
// changes executable bytes/mappings only while stopped, then calls set_memory
// with a new generation and installs a declared variant before executing again.
struct Memory {
  enum class Space : std::uint8_t { bus, itcm, dtcm };

  struct Region {
    std::uint32_t address = 0;
    std::span<std::byte> bytes;
    bool readable = true, writable = true, executable = false;
    Space space = Space::bus;
    // Optional shared backing of bytes; lent descriptor stays open until rebind.
    int mapping_fd = -1;
    std::uint64_t mapping_offset = 0;
  };

  std::span<const Region> regions;
  std::uint64_t generation = 0;
};

struct StableRead {
  // Physical bus address and the issue cycles of consecutive aligned reads.
  std::uint32_t address;
  std::uint64_t first_cycle, turn_cycles, turns;
};

using StableWordRead = StableRead;

struct BitPoll {
  StableRead reads;
  std::uint32_t bit;
  std::uint8_t expected;
};

struct WaitingPrefix {
  std::uint32_t turns{};
  std::uint16_t last{};
};

// Synchronous owner-thread callbacks. Ordinary access refusal is a fault.
// Callbacks must not throw or reenter execution. Values use guest integer
// significance, independent of host endian. Access widths are bytes (1, 2 or
// 4); only the low bits of that width are significant. The core zero-extends
// store and swap operands before delivery. An atomic swap is one callback.
struct Io {
  void *owner = nullptr;
  bool (*read)(void *,
               std::uint32_t address,
               unsigned width,
               std::uint32_t &value) noexcept = nullptr;
  bool (*write)(void *,
                std::uint32_t address,
                unsigned width,
                std::uint32_t value) noexcept = nullptr;
  bool (*swap)(void *,
               std::uint32_t address,
               unsigned width,
               std::uint32_t &value) noexcept = nullptr;
  // True certifies successful, side-effect-free reads with the same value
  // at every requested cycle. False declines and leaves ordinary reads intact.
  bool (*read_stable_word)(void *, StableWordRead, std::uint32_t &value) noexcept = nullptr;
  bool (*read_stable_halfword)(void *, StableRead, std::uint32_t &value) noexcept = nullptr;
  // Certify a prefix of successful side-effect-free halfword reads whose
  // selected bit differs from the invariant RAM byte. Return the final
  // sample and number of taken turns. Zero leaves ordinary execution intact.
  WaitingPrefix (*poll_bit)(void *, BitPoll) noexcept = nullptr;
};

} // namespace armv5
