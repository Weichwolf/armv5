// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "armv5/memory.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace armv5 {

struct Registers {
  struct System {
    struct Mapping {
      static constexpr std::uint32_t reset_control = 0x00050078;
      std::uint32_t control = reset_control;
      std::uint32_t translation_table = 0, domains = 0, process_id = 0;
      std::uint32_t instruction_tcm = 0, data_tcm = 0;
      bool operator==(const Mapping &) const = default;
    } mapping;

    std::uint32_t data_fault_status = 0, instruction_fault_status = 0, fault_address = 0;
    std::uint32_t context_id = 0;
    static constexpr std::uint32_t reset_cache_lockdown = 0xfff0;
    std::uint32_t instruction_cache_lockdown = reset_cache_lockdown,
                  data_cache_lockdown = reset_cache_lockdown;
    std::uint32_t tlb_lockdown = 0;
    bool operator==(const System &) const = default;
  };

  static constexpr std::uint32_t reset_cpsr = 0x000000d3;
  std::array<std::uint32_t, 16> r{};
  std::uint32_t cpsr = reset_cpsr; // ARM, supervisor, IRQ and FIQ masked.
  std::uint32_t spsr = 0;
  System system{};
  bool operator==(const Registers &) const = default;
};

struct Progress {
  std::uint64_t instructions = 0, base_cycles = 0;
  bool operator==(const Progress &) const = default;
};

enum class ExecutionState : std::uint8_t { ready, stopped, yielded, transfer, fault };

struct Fault {
  enum class Kind : std::uint8_t { none, unprepared, changed_code, memory, unsupported };
  Kind kind = Kind::none;
  std::uint32_t address = 0;
  std::string identity, reason;
  std::uint64_t variant = 0;
  bool operator==(const Fault &) const = default;
};

struct CodeTransition {
  std::uint32_t source_variant = 0, destination_variant = 0, address = 0;
  bool operator==(const CodeTransition &) const = default;
};

struct State {
  struct Banks {
    std::array<std::uint32_t, 7> user{}, fiq{}; // R8..R14; user also serves System mode.
    std::array<std::uint32_t, 2> irq{}, supervisor{}, abort{}, undefined{}; // R13..R14.
    std::array<std::uint32_t, 5> spsr{}; // FIQ, IRQ, Supervisor, Abort, Undefined.
    bool operator==(const Banks &) const = default;
  };

  Registers registers;
  Banks banks;
  Progress progress;
  ExecutionState execution = ExecutionState::ready;
  Fault fault;
  // Explicit continuation, independent of which native image is installed.
  bool transition_pending = false;
  CodeTransition transition;
  bool operator==(const State &) const = default;
};

struct RunResult {
  ExecutionState execution = ExecutionState::ready;
  Progress progress; // Completed work in this call; State holds cumulative work.
  Fault fault;
};

struct CodeSpan {
  enum class InstructionSet : std::uint8_t { inherit, arm, thumb };
  std::uint32_t address = 0;
  std::span<const std::byte> bytes;
  // Empty inherits CompileOptions::processor_mode; shared code lists every mode.
  std::span<const std::uint32_t> processor_modes;
  InstructionSet instruction_set = InstructionSet::inherit;
};

struct CodeVariant {
  std::uint32_t id = 0;
  std::span<const CodeSpan> spans;
  std::span<const std::uint32_t> entries;
  // Absent inherits the reset mapping and CompileOptions::big_endian. Explicit
  // contexts declare the CP15 assumptions of this coherent prepared variant.
  std::optional<Registers::System::Mapping> mapping = std::nullopt;
};

struct RegionLayout {
  std::uint32_t address = 0;
  std::uint64_t size = 0;
  bool readable = true, writable = false, executable = false;
  Memory::Space space = Memory::Space::bus;
  bool shared_mapping = false;
};

struct VariantLayout {
  std::uint32_t variant = 0;
  std::span<const RegionLayout> regions;
};

struct CodeImage {
  std::string_view identity;
  std::span<const CodeVariant> variants;
  std::span<const VariantLayout> layouts;
  std::span<const CodeTransition> transitions;
  std::span<const std::uint32_t> interrupt_vectors;
};

struct InterruptRequest {
  enum class Kind : std::uint8_t { irq, fiq };
  Kind kind = Kind::irq;
};

struct InterruptLines {
  bool irq{};
  bool fiq{};
};

struct CallbackBinding {
  enum class Role : std::uint8_t { read, write, swap };
  Role role = Role::read;
  std::string symbol;
};

struct CompileOptions {
  static constexpr std::uint32_t supervisor_mode = 0x13;
  enum class InstructionSet : std::uint8_t { arm, thumb };
  enum class MemoryMode : std::uint8_t { exact, direct };
  enum class DoublewordAlignment : std::uint8_t { doubleword, word };
  InstructionSet instruction_set = InstructionSet::arm;
  bool big_endian = false;
  std::uint32_t processor_mode = supervisor_mode; // One CPSR mode per prepared unit.
  std::vector<CallbackBinding> callbacks;
  MemoryMode memory_mode = MemoryMode::exact;
  DoublewordAlignment doubleword_alignment = DoublewordAlignment::doubleword;
  // Enable prepared ARM polling grants through the optional Io certification.
  bool stable_polling = false;
  // Exact ARM code can be split into aligned power-of-two byte ranges.
  // One installation covers all the units. Zero keeps one unit per mode.
  // Thumb BL halves always stay together in the same Thumb unit.
  std::uint32_t arm_unit_bytes = 0;
};

struct PreparationReport {
  std::string identity;
  double seconds = 0;
  std::uint64_t native_bytes = 0;
};

// Opaque immutable values own their data. No consumer storage or Core pointer is
// retained by preparation. No native entry ABI is exposed here.
class SemanticImage {
public:
  [[nodiscard]] std::span<const std::byte> bitcode() const;
  [[nodiscard]] std::span<const std::byte> artifact() const;
  [[nodiscard]] std::span<const std::string> exports() const;
  [[nodiscard]] std::string_view identity() const;

private:
  struct Impl;
  std::shared_ptr<const Impl> impl_;
  explicit SemanticImage(std::shared_ptr<const Impl> impl);
  friend class Core;
};

struct NativeSymbols {
  struct Symbol {
    std::string name;
    std::uintptr_t address = 0;
  };

  struct TextRange {
    std::uintptr_t address = 0;
    std::uint64_t size = 0;
  };

  struct Site {
    std::uintptr_t address = 0;
    std::uint64_t size = 0, variant = 0;
    std::uint32_t guest_pc = 0;
  };

  struct FaultMap {
    std::span<const TextRange> text_ranges;
    std::span<const Site> sites;
  };

  std::span<const Symbol> symbols;
  // Keeps consumer-owned code alive for the lifetime of every installed image.
  std::shared_ptr<const void> lifetime;
  PreparationReport report;
  FaultMap fault_map{};
};

// Consumer-owned native preparation. The bitcode and name passed to emit are
// valid only for that call. Finish supplies the complete native binding after
// all units were emitted, with storage valid until compile returns.
struct NativeBuilder {
  void *owner = nullptr;
  void (*emit)(void *owner, std::string_view name, std::span<const std::byte> bitcode) = nullptr;
  NativeSymbols (*finish)(void *owner, std::span<const std::string> exports) = nullptr;
  // A true result supplies an already validated unit under the given export
  // name. The consumer also keys its objects by the native target and pipeline.
  bool (*reuse)(void *owner, std::string_view name) = nullptr;
};

class NativeImage {
public:
  [[nodiscard]] const PreparationReport &report() const;

private:
  struct Impl;
  std::shared_ptr<const Impl> impl_;
  explicit NativeImage(std::shared_ptr<const Impl> impl);
  friend class Core;
};

class Snapshot {
private:
  struct Impl;
  std::shared_ptr<const Impl> impl_;
  explicit Snapshot(std::shared_ptr<const Impl> impl);
  friend class Core;
};

// One owner thread; mutators run while stopped, except request_yield from a
// synchronous callback. Preparation is static and independent of any instance.
class Core {
public:
  enum class DataCacheProfile : std::uint8_t { functional, cache_8k, cache_16k };
  explicit Core(Memory memory = {}, Io io = {});
  Core(Memory memory, Io io, DataCacheProfile cache);
  ~Core();
  Core(const Core &) = delete;
  Core &operator=(const Core &) = delete;
  Core(Core &&) = delete;
  Core &operator=(Core &&) = delete;

  [[nodiscard]] static std::string_view compiler_identity() noexcept;
  // Called by the consumer's synchronous signal handler. Returns false outside
  // eligible native accesses; a claimed fatal fault escapes the active entry.
  // The interrupted thread's signal mask must be in effect before this call.
  // After a claimed fault only diagnostics are defined; discard this instance.
  [[nodiscard]] static bool
  host_fault(std::uintptr_t address, bool writing, std::uintptr_t native_pc) noexcept;
  [[nodiscard]] static SemanticImage lower(const CodeImage &image,
                                           const CompileOptions &options = {});
  [[nodiscard]] static SemanticImage
  load(const CodeImage &image, const CompileOptions &options, std::span<const std::byte> artifact);
  [[nodiscard]] static NativeImage bind(const SemanticImage &image, const NativeSymbols &symbols);
  [[nodiscard]] static NativeImage compile(const CodeImage &image,
                                           const CompileOptions &options = {});
  [[nodiscard]] static NativeImage
  compile(const CodeImage &image, const CompileOptions &options, const NativeBuilder &builder);
  [[nodiscard]] PreparationReport install(const NativeImage &image, std::uint32_t variant);

  [[nodiscard]] Registers registers() const;
  void set_registers(const Registers &registers);
  [[nodiscard]] State state() const;
  [[nodiscard]] Snapshot save() const;
  void restore(const Snapshot &snapshot);
  void set_memory(Memory memory);
  [[nodiscard]] RunResult run(std::uint64_t instruction_budget);
  [[nodiscard]] RunResult run_until(std::uint64_t base_cycle_deadline);
  // The owner guarantees stable asserted lines until the deadline and
  // delivers the interrupt after execution returns at an eligible boundary.
  [[nodiscard]] RunResult run_until(std::uint64_t base_cycle_deadline, InterruptLines lines);
  void request_yield();
  [[nodiscard]] bool interrupt_ready(InterruptRequest request) const;
  void interrupt(InterruptRequest request);
  void reset(std::uint32_t vector = 0);
  void resume_from_stop();

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace armv5
