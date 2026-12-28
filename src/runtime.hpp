// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "jit/image.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <type_traits>
#include <vector>

namespace armv5::detail {
enum class Signal : std::uint8_t {
  none,
  yielded,
  changed,
  memory,
  unprepared,
  unsupported,
  transfer,
  status,
  exception_return,
  software_interrupt,
  undefined,
  prefetch_abort,
  data_abort,
  exchange,
  redispatch,
  yielded_exchange,
  yielded_exception_return,
  mapping_change,
  alignment_abort,
  external_abort,
  mmu_callback,
  mmu_prefetch_abort,
  mmu_change,
  next_unit,
  yielded_unit,
  wait
};

struct DirectRegion {
  std::uintptr_t address_bias;
  std::uint32_t safe_write;
};

inline constexpr unsigned translation_shift = 10, translation_count = 256;

enum class TranslationKind : std::uint8_t { read, write };

struct CachedTranslations {
  std::array<std::uint32_t, std::size_t{translation_count} * 4> tags{};
  std::array<std::uintptr_t, std::size_t{translation_count} * 4> biases{};
};

struct Runtime {
  std::array<std::uint32_t, 16> r{};
  std::uint32_t cpsr = Registers::reset_cpsr, spsr = 0;
  State::Banks banks;
  std::uint64_t instructions = 0, cycles = 0, instruction_bound = 0, cycle_bound = 0;
  std::uint32_t signal = 0; // Fixed-width field in the private LLVM/native ABI.
  std::uint32_t address = 0;
  DirectRegion *direct = nullptr;
  void *owner = nullptr;
  using Access = std::uint64_t (*)(
      Runtime *, std::uint32_t, unsigned, unsigned, std::uint32_t, std::uintptr_t) noexcept;
  Access access = nullptr;
  Registers::System system;
  std::uint32_t tcm_status = 0;
  enum class Width : std::uint8_t { byte = 1, half = 2, word = 4 };
  enum class DataCallback : std::uintptr_t {};
  enum class PageCallback : std::uintptr_t {};
  enum class WriteCallback : std::uintptr_t {};
  enum class Privilege : std::uint8_t { user, privileged };
  enum class Callbacks : std::uint8_t { probe, invoke };
  using VirtualAccess = std::uint64_t (*)(Runtime *,
                                          std::uint32_t,
                                          Width,
                                          unsigned,
                                          std::uint32_t,
                                          DataCallback,
                                          PageCallback,
                                          WriteCallback,
                                          std::uint32_t,
                                          unsigned,
                                          Privilege,
                                          Callbacks) noexcept;
  VirtualAccess virtual_access = nullptr;
  using Fetch = std::uint32_t (*)(
      Runtime *, std::uint32_t, Width, unsigned, PageCallback, Callbacks) noexcept;
  Fetch fetch = nullptr;
  using Invalidate = void (*)(Runtime *, std::uint32_t, unsigned) noexcept;
  Invalidate invalidate = nullptr;
  enum class CodeInvalidation : std::uint8_t { all, line, set };
  using InvalidateCode = void (*)(Runtime *,
                                  std::uint32_t,
                                  CodeInvalidation,
                                  std::uint32_t) noexcept;
  InvalidateCode invalidate_code = nullptr;
  std::uintptr_t view_base = 0;
  CachedTranslations *translations = nullptr;
  static constexpr std::uint32_t cache_type_8k = 0x1d112152;
  static constexpr std::uint32_t cache_type_16k = 0x1d152152;
  std::uint32_t cache_type = cache_type_8k;
  using CacheOperation = std::uint64_t (*)(
      Runtime *, std::uint32_t, unsigned, PageCallback, WriteCallback, Callbacks) noexcept;
  CacheOperation cache_operation = nullptr;
  using PollRead = std::uint64_t (*)(Runtime *,
                                     std::uint32_t,
                                     std::uint64_t,
                                     std::uint64_t) noexcept;
  PollRead poll_word = nullptr;
  PollRead poll_halfword = nullptr;
  enum class ReferenceAddress : std::uint32_t {};
  using BitReader = std::uint64_t (*)(Runtime *,
                                      std::uint32_t,
                                      ReferenceAddress,
                                      std::uint32_t,
                                      std::uint64_t,
                                      std::uint64_t,
                                      std::uint64_t) noexcept;
  BitReader poll_bit = nullptr;
};

static_assert(std::is_standard_layout_v<Runtime>);
using Entry = void (*)(Runtime *);

using TextRange = NativeSymbols::TextRange;
using FaultSite = NativeSymbols::Site;

struct Native {
  std::shared_ptr<const Image> image;
  std::vector<Entry> entries;
  std::vector<CodeTransition> transitions;
  std::vector<FaultSite> fault_sites;
  std::vector<TextRange> text_ranges;
  PreparationReport report;
  std::shared_ptr<const void> lifetime;

  [[nodiscard]] std::span<const CodeTransition> transitions_at(std::uint32_t variant,
                                                               std::uint32_t address) const;
};

[[nodiscard]] Native native_bind(std::shared_ptr<const Image> image, const NativeSymbols &symbols);
[[nodiscard]] Native native_compile(std::shared_ptr<const Image> image);
} // namespace armv5::detail
