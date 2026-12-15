// SPDX-License-Identifier: GPL-3.0-only
#include "armv5/core.hpp"
#include "support/isa.hpp"
#include "support/mmu.hpp"
#include "support/modes.hpp"

#include <array>
#include <cstdint>
#include <span>
#include <stdexcept>

namespace {
constexpr std::uint32_t caches = 0x5004;
constexpr std::uint32_t process = 0x04000000;
constexpr std::uint32_t code_section = 0x00100c12;
constexpr std::uint32_t maintenance_pc = 0x1004;
constexpr std::uint32_t successor = 0x1008;
constexpr std::uint32_t initial_flags = 0x08000013;
constexpr std::uint32_t added_flags = 0x98000013;
constexpr std::uint32_t positive_rail = 0x7fffffff;
constexpr std::uint32_t negative_rail = 0x80000000;

struct Invalidation {
  std::uint32_t word, operand;
  bool affected;
};

struct Context {
  bool big, mmu, declared;
};

void invalidate(Invalidation operation, Context context) {
  constexpr std::uint32_t adds = 0xe2944001;
  fixture::Program code(0x1000, context.big);
  code.word(adds);
  code.word(operation.word);
  code.word(fixture::data(13, false, 5, 0, true, 9));
  fixture::MmuMachine machine(
      {{.program = code, .modes = {fixture::supervisor_mode}}}, {}, context.big);
  machine.context.control |= caches;
  if (context.mmu) {
    machine.context.process_id = process;
    machine.first(64, code_section);
  } else {
    machine.context.control &= ~std::uint32_t{1};
    machine.regions[0].address = code.address();
    machine.layout[0].address = code.address();
    machine.core->set_memory({.regions = machine.regions, .generation = 1});
  }
  machine.entries.push_back(successor);
  const std::array transitions{
      armv5::CodeTransition{.source_variant = 0, .destination_variant = 0, .address = successor}};
  machine.prepare(true,
                  context.declared ? std::span<const armv5::CodeTransition>(transitions)
                                   : std::span<const armv5::CodeTransition>{});
  auto registers = machine.core->registers();
  registers.cpsr = initial_flags;
  registers.r[0] = operation.operand;
  registers.r[4] = positive_rail;
  machine.core->set_registers(registers);
  auto expected = machine.core->state();
  expected.registers.r[4] = negative_rail;
  expected.registers.r[15] = successor;
  expected.registers.cpsr = added_flags;
  expected.progress = {.instructions = 2, .base_cycles = 2};
  const auto ram = machine.data;
  const auto result = machine.core->run(2);
  if (operation.affected) {
    if (context.declared) {
      expected.execution = armv5::ExecutionState::transfer;
      expected.transition_pending = true;
      expected.transition = transitions[0];
    } else {
      expected.execution = armv5::ExecutionState::fault;
      expected.fault = result.fault;
      fixture::require(result.fault.kind == armv5::Fault::Kind::changed_code &&
                           result.fault.address == maintenance_pc,
                       "undeclared ICache invalidation identifies its guest maintenance PC");
    }
  }
  fixture::require(machine.core->state() == expected && result.progress == expected.progress &&
                       machine.data == ram,
                   "ICache invalidation revokes affected prepared ranges after its exact "
                   "retirement without changing consumer bytes or executing the successor");
  const auto saved = machine.core->save();
  if (operation.affected && !context.declared) {
    fixture::require(machine.core->run(1).progress == armv5::Progress{},
                     "a missing invalidation transition remains a latched fault");
    return;
  }
  (void)machine.core->install(machine.prepared(), 0);
  fixture::require(machine.core->state() == expected,
                   "revalidation has no guest state/time effects");
  (void)machine.core->run(1);
  const auto after = machine.core->state();
  fixture::require(after.registers.r[5] == 9 && after.registers.r[15] == code.pc() &&
                       after.progress == armv5::Progress{.instructions = 3, .base_cycles = 3},
                   "revalidated successor executes its prepared word");
  machine.core->restore(saved);
  (void)machine.core->run(1);
  fixture::require(machine.core->state() == after && machine.data == ram,
                   "snapshot restores the exact pending invalidation transition");
}

struct DataProfile {
  armv5::Core::DataCacheProfile cache;
  std::uint32_t type;
};

void data_visibility(DataProfile profile, bool big) {
  constexpr std::uint32_t read_cache_type = 0xee103f30;
  constexpr std::uint32_t load = 0xe5901000;
  constexpr std::uint32_t store = 0xe5802000;
  constexpr std::uint32_t clean = 0xee070f3a;
  constexpr std::uint32_t invalidate_line = 0xee070f36;
  constexpr std::uint32_t second_half_offset = 0x4010;
  constexpr std::uint32_t initial_value = 0x101;
  constexpr std::uint32_t initial_neighbour = 0x202;
  constexpr std::uint32_t stored_value = 0x303;
  constexpr std::uint32_t prefill_dma = 0x404;
  constexpr std::uint32_t cached_dma = 0x505;
  constexpr std::uint32_t neighbour_dma = 0x606;
  constexpr std::uint32_t postclean_dma = 0x707;
  fixture::Program code(fixture::MmuMachine::entry, big);
  for (const auto word :
       {read_cache_type, store, load, load, store, clean, load, invalidate_line, load}) {
    code.word(word);
  }
  fixture::MmuMachine machine(
      {{.program = code, .modes = {fixture::supervisor_mode}}}, {}, big, {}, profile.cache);
  constexpr std::uint32_t data_cache_enable = 4;
  constexpr std::uint32_t cacheable_write_back = 0x00200c3e;
  machine.context.control |= data_cache_enable;
  machine.first(32, cacheable_write_back);
  auto cpu_word = std::span(machine.data).subspan(0x4000, 4);
  auto other_half = std::span(machine.data).subspan(second_half_offset, 4);
  fixture::put(cpu_word, initial_value, big);
  fixture::put(other_half, initial_neighbour, big);
  machine.prepare(false);
  auto &core = *machine.core;
  auto registers = core.registers();
  registers.r[0] = fixture::MmuMachine::data_virtual;
  registers.r[2] = stored_value;
  core.set_registers(registers);
  fixture::require(core.run(2).progress.instructions == 2 &&
                       core.registers().r[3] == profile.type &&
                       fixture::get(cpu_word, big) == stored_value,
                   "Cache type readback and a store miss leave data in physical memory");
  fixture::put(cpu_word, prefill_dma, big);
  fixture::require(core.run(1).progress.instructions == 1 && core.registers().r[1] == prefill_dma,
                   "The store miss must leave the line empty for a later read fill");
  fixture::put(cpu_word, cached_dma, big);
  fixture::put(other_half, neighbour_dma, big);
  fixture::require(core.run(2).progress.instructions == 2 && core.registers().r[1] == prefill_dma &&
                       fixture::get(cpu_word, big) == cached_dma,
                   "The live DCache line hides DMA writes and retains CPU dirty data");
  const auto dirty = core.save();
  fixture::require(core.run(1).progress.instructions == 1 &&
                       fixture::get(cpu_word, big) == stored_value &&
                       fixture::get(other_half, big) == neighbour_dma,
                   "Clean updates only the dirty half by its physical address");
  fixture::put(cpu_word, postclean_dma, big);
  fixture::require(core.run(3).progress.instructions == 3 && core.registers().r[1] == postclean_dma,
                   "Invalidate makes the external write visible at the next load");
  core.restore(dirty);
  fixture::require(core.run(1).progress.instructions == 1 &&
                       fixture::get(cpu_word, big) == stored_value,
                   "Snapshot retains dirty data outside the consumer backing");
  armv5::Core functional;
  const auto before = functional.state();
  bool refused{};
  try {
    functional.restore(dirty);
  } catch (const std::invalid_argument &) { refused = true; }
  fixture::require(refused && functional.state() == before,
                   "Snapshot restore refuses incompatible cache geometry before mutation");
}

void data_geometry(DataProfile profile) {
  constexpr std::uint32_t load = 0xe5901000;
  constexpr std::uint32_t load_next_set = 0xe5901800;
  constexpr std::uint32_t store = 0xe5802000;
  constexpr std::uint32_t invalidate_way = 0xee074f56;
  constexpr std::uint32_t upper_set_offset = 0x4800;
  constexpr std::uint32_t cached_value = 0x100;
  constexpr std::uint32_t upper_set_value = 0x200;
  constexpr std::uint32_t stored_value = 0x300;
  constexpr std::uint32_t external_value = 0x400;
  constexpr std::uint32_t postinvalidate_value = 0x500;
  fixture::Program code;
  for (const auto word : {load, load_next_set, load, store, invalidate_way, load}) {
    code.word(word);
  }
  fixture::MmuMachine machine(
      {{.program = code, .modes = {fixture::supervisor_mode}}}, {}, false, {}, profile.cache);
  constexpr std::uint32_t data_cache_enable = 4;
  constexpr std::uint32_t cacheable_write_through = 0x00200c3a;
  constexpr std::uint32_t way1_only = 0xfffd;
  constexpr std::uint32_t way1_set0 = 0x40000000;
  machine.context.control |= data_cache_enable;
  machine.first(32, cacheable_write_through);
  auto first = std::span(machine.data).subspan(0x4000, 4);
  auto other = std::span(machine.data).subspan(upper_set_offset, 4);
  fixture::put(first, cached_value);
  fixture::put(other, upper_set_value);
  machine.prepare();
  auto &core = *machine.core;
  auto registers = core.registers();
  registers.r[0] = fixture::MmuMachine::data_virtual;
  registers.r[2] = stored_value;
  registers.r[4] = way1_set0;
  registers.system.data_cache_lockdown = way1_only;
  core.set_registers(registers);
  fixture::require(core.run(2).progress.instructions == 2 &&
                       core.registers().r[1] == upper_set_value,
                   "Fill both addresses with only way 1 available");
  fixture::put(first, external_value);
  const auto expected =
      profile.cache == armv5::Core::DataCacheProfile::cache_16k ? cached_value : external_value;
  fixture::require(core.run(2).progress.instructions == 2 && core.registers().r[1] == expected &&
                       fixture::get(first) == stored_value,
                   "The upper set exists only at 16KB and a write-through hit reaches RAM");
  fixture::put(first, postinvalidate_value);
  fixture::require(core.run(2).progress.instructions == 2 &&
                       core.registers().r[1] == postinvalidate_value,
                   "Set/Way invalidate drops the selected write-through line");
}
} // namespace

void cache_lifecycle() {
  constexpr std::array profiles{
      DataProfile{.cache = armv5::Core::DataCacheProfile::cache_8k, .type = 0x1d112152},
      DataProfile{.cache = armv5::Core::DataCacheProfile::cache_16k, .type = 0x1d152152}};
  for (const auto profile : profiles) {
    data_geometry(profile);
    for (const bool big : {false, true}) { data_visibility(profile, big); }
  }
  constexpr std::uint32_t invalidate_all = 0xee070f15;
  constexpr std::uint32_t invalidate_both = 0xee070f17;
  constexpr std::uint32_t invalidate_mva = 0xee070f35;
  constexpr std::uint32_t invalidate_set = 0xee070f55;
  constexpr std::uint32_t invalidate_equal = 0x0e070f15;
  constexpr std::uint32_t next_line = 0x1020;
  constexpr std::uint32_t last_way = 0xc0000000;
  constexpr std::uint32_t upper_index = 0x1800;
  for (const bool big : {false, true}) {
    for (const bool mmu : {false, true}) {
      const auto mva = (mmu ? process : 0) | 0x1000;
      const std::array operations{
          Invalidation{.word = invalidate_all, .operand = 0, .affected = true},
          Invalidation{.word = invalidate_both, .operand = 0, .affected = true},
          Invalidation{.word = invalidate_mva, .operand = mva, .affected = true},
          Invalidation{.word = invalidate_mva, .operand = mva + 32, .affected = false},
          Invalidation{.word = invalidate_set, .operand = last_way, .affected = true},
          Invalidation{.word = invalidate_set, .operand = next_line, .affected = false},
          Invalidation{.word = invalidate_set, .operand = upper_index, .affected = false},
          Invalidation{.word = invalidate_equal, .operand = 0, .affected = false}};
      for (const auto operation : operations) {
        for (const bool declared : {false, true}) {
          invalidate(operation, {.big = big, .mmu = mmu, .declared = declared});
        }
      }
      if (mmu) {
        invalidate({.word = invalidate_mva, .operand = 0x1000, .affected = false},
                   {.big = big, .mmu = true, .declared = false});
      }
    }
  }
}
