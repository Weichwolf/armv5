// SPDX-License-Identifier: GPL-3.0-only
#include "armv5/core.hpp"
#include "armv5/memory.hpp"
#include "support/isa.hpp"
#include "support/mmu.hpp"
#include "support/modes.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace {
constexpr auto entry = 0x1000U;
constexpr auto io_base = 0x20000U;
constexpr auto io_offset = 12U;
constexpr auto ready_bit = 0x40U;
constexpr auto waiting_value = 0xa2U;
constexpr auto sign_bit = 0x80000000U;
constexpr auto carry_bit = 0x20000000U;
constexpr auto status_register = 3U;
constexpr auto base_register = 7U;
constexpr std::uint64_t turn_cycles = 5;
constexpr std::uint64_t turn_instructions = 3;
constexpr std::uint64_t turns = 17;
constexpr auto wait_cycles = turn_cycles * turns;
constexpr auto wait_instructions = turn_instructions * turns;

enum class PollWidth : std::uint8_t {
  word = sizeof(std::uint32_t),
  halfword = sizeof(std::uint16_t)
};

struct Device {
  const armv5::Core *core{};
  std::array<std::uint64_t, turns + 1> issues{};
  unsigned int reads{};
  std::uint64_t folded{};
  bool offer{};
  std::uint32_t poll_pc = entry;
  std::uint32_t physical_base = io_base;
  std::uint32_t offset = io_offset;
  std::uint64_t prologue{};
  bool wait_until_clear{};
  PollWidth width{PollWidth::word};

  [[nodiscard]] std::uint32_t value_at(std::uint64_t cycle) const {
    const bool waiting = cycle < prologue + wait_cycles;
    const auto bit = wait_until_clear ? sign_bit : ready_bit;
    return waiting_value | (waiting == wait_until_clear ? bit : 0U);
  }

  static bool
  read(void *owner, std::uint32_t address, unsigned int width, std::uint32_t &value) noexcept {
    auto &device = *static_cast<Device *>(owner);
    if (address != device.physical_base + device.offset ||
        width != static_cast<unsigned int>(device.width) || device.reads == device.issues.size()) {
      return false;
    }
    const auto state = device.core->state();
    if (state.registers.r.back() != device.poll_pc) { return false; }
    device.issues[device.reads++] = state.progress.base_cycles;
    value = device.value_at(state.progress.base_cycles);
    return true;
  }

  static bool
  read_stable(void *owner, armv5::StableWordRead request, std::uint32_t &value) noexcept {
    auto &device = *static_cast<Device *>(owner);
    const auto boundary = device.prologue + wait_cycles;
    if (!device.offer || request.address != device.physical_base + device.offset ||
        request.turn_cycles != turn_cycles || request.first_cycle >= boundary ||
        request.turns > (boundary - request.first_cycle) / turn_cycles) {
      return false;
    }
    device.folded += request.turns;
    value = device.value_at(request.first_cycle);
    return true;
  }
};

void verify(bool split, bool offer, bool prefix = false, PollWidth width = PollWidth::word) {
  fixture::Program program(entry);
  constexpr unsigned int prologue_register = 8;
  constexpr unsigned int prologue_result = 13;
  if (prefix) {
    program.word(fixture::data(13, false, prologue_register, 0, true, prologue_result));
  }
  const auto poll_pc = program.pc();
  constexpr unsigned int tst = 8;
  constexpr std::uint32_t ldrh_immediate = 0xe1d000b0U;
  constexpr std::uint32_t halfword_offset = 0x7c;
  constexpr unsigned int base_shift = 16;
  constexpr unsigned int destination_shift = 12;
  constexpr unsigned int nibble = 4;
  constexpr std::uint32_t low_mask = 0xf;
  constexpr std::uint32_t high_mask = 0xf0;
  const auto halfword = ldrh_immediate | (base_register << base_shift) |
                        (status_register << destination_shift) |
                        ((halfword_offset & high_mask) << nibble) | (halfword_offset & low_mask);
  program.word(width == PollWidth::word
                   ? fixture::transfer(true, false, status_register, base_register, io_offset)
                   : halfword);
  program.word(fixture::data(tst, true, 0, status_register, true, ready_bit));
  program.word(fixture::branch(program.pc(), fixture::BranchTarget{.address = poll_pc}, 0));
  const auto leave = program.pc();
  program.word(fixture::data(13, false, 1, 0, true, 9));
  Device device{.offer = offer,
                .poll_pc = poll_pc,
                .offset = width == PollWidth::word ? io_offset : halfword_offset,
                .prologue = prefix ? 1U : 0U,
                .width = width};
  fixture::Machine machine(
      program,
      4096,
      {.owner = &device,
       .read = Device::read,
       .read_stable_word = width == PollWidth::word ? Device::read_stable : nullptr,
       .read_stable_halfword = width == PollWidth::halfword ? Device::read_stable : nullptr});
  device.core = machine.core.get();
  auto registers = machine.core->registers();
  constexpr std::uint32_t initial_flags = 0x30000000U;
  constexpr std::uint32_t zero_set = 0x40000000U;
  constexpr std::uint32_t non_flags = 0x0fffffffU;
  registers.cpsr = (registers.cpsr & non_flags) | initial_flags;
  registers.r[base_register] = io_base;
  machine.registers(registers);
  machine.prepare({.callbacks = {}, .stable_polling = true});
  if (split) {
    for (unsigned int step = 1; step < turns; ++step) {
      const auto result = machine.core->run_until(step * turn_cycles);
      fixture::require(result.progress ==
                           armv5::Progress{.instructions = 3, .base_cycles = turn_cycles},
                       "A full waiting turn must spend three instructions and five base cycles");
    }
  }
  const auto stop = device.prologue + wait_cycles;
  const auto waiting = machine.core->run_until(stop);
  fixture::require(waiting.execution == armv5::ExecutionState::ready &&
                       machine.core->state().progress ==
                           armv5::Progress{.instructions = device.prologue + wait_instructions,
                                           .base_cycles = stop} &&
                       machine.core->registers().r.back() == poll_pc &&
                       machine.core->registers().r[status_register] == waiting_value &&
                       machine.core->registers().cpsr == (registers.cpsr | zero_set),
                   "The polled value, CPSR or exact looping prefix differs");
  const auto complete = machine.core->run_until(stop + 3);
  fixture::require(complete.progress == armv5::Progress{.instructions = 3, .base_cycles = 3} &&
                       machine.core->registers().r.back() == leave &&
                       machine.core->registers().r[status_register] ==
                           (waiting_value | ready_bit) &&
                       machine.core->registers().cpsr == registers.cpsr &&
                       device.reads + device.folded == turns + 1,
                   "The first ready value must preserve the three-instruction exit and flags");
  if (prefix) {
    fixture::require(machine.core->registers().r[prologue_register] == prologue_result,
                     "The native fold re-executed the prologue");
  }
  if (!split && offer) {
    // The forward-admitted prologue can carry the first whole turn into its
    // existing fast block. The first backedge enters the stable poll grant.
    const auto ordinary_turns = prefix ? 1U : 0U;
    fixture::require(device.folded == turns - ordinary_turns &&
                         device.reads == ordinary_turns + 1 &&
                         device.issues[ordinary_turns] == stop,
                     "The native block failed to coalesce the admitted stable reads");
    if (prefix) {
      fixture::require(device.issues[0] == 1, "The forward entry changed its first bus cycle");
    }
  } else {
    fixture::require(device.folded == 0, "An uncertified poll iteration was skipped");
    for (unsigned int step = 0; step <= turns; ++step) {
      fixture::require(device.issues[step] == step * turn_cycles,
                       "Callback issue differs with the requested bound");
    }
  }
}

void verify_rotated_test() {
  fixture::Program program(entry);
  constexpr unsigned int tst = 8;
  constexpr unsigned int rotate_two_and_value_two = 0x102;
  program.word(fixture::transfer(true, false, status_register, base_register, io_offset));
  program.word(fixture::data(tst, true, 0, status_register, true, rotate_two_and_value_two));
  program.word(fixture::branch(program.pc(), {.address = entry}, 1));
  const auto leave = program.pc();
  program.word(fixture::data(13, false, 1, 0, true, 9));
  Device device{.offer = true, .wait_until_clear = true};
  fixture::Machine machine(
      program,
      4096,
      {.owner = &device, .read = Device::read, .read_stable_word = Device::read_stable});
  device.core = machine.core.get();
  auto registers = machine.core->registers();
  registers.r[base_register] = io_base;
  machine.registers(registers);
  machine.prepare({.callbacks = {}, .stable_polling = true});
  constexpr auto stop = wait_cycles;
  (void)machine.core->run_until(stop);
  auto actual = machine.core->registers();
  fixture::require(actual.r.back() == entry &&
                       actual.r[status_register] == (waiting_value | sign_bit) &&
                       actual.cpsr == (registers.cpsr | sign_bit | carry_bit) &&
                       device.folded == turns && device.reads == 0,
                   "Rotated TST with BNE must retain signed result and shifter carry");
  (void)machine.core->run_until(stop + 3);
  actual = machine.core->registers();
  constexpr auto zero_bit = 0x40000000U;
  fixture::require(actual.r.back() == leave && actual.r[status_register] == waiting_value &&
                       actual.cpsr == (registers.cpsr | carry_bit | zero_bit) &&
                       device.reads == 1 && device.issues[0] == stop,
                   "Rotated TST exits BNE when the sign bit clears");
}

void verify_ram_poll(bool pair, bool big) {
  constexpr unsigned compare = 10;
  constexpr unsigned below = 3;
  constexpr unsigned equal = 0;
  constexpr unsigned low = 4;
  constexpr unsigned high = 5;
  constexpr unsigned threshold = 8;
  constexpr unsigned upper = 9;
  constexpr unsigned limit = 12;
  constexpr unsigned initial = 7;
  constexpr std::uint32_t pair_load = 0xe1c740d0; // LDRD r4, r5, [r7]
  constexpr std::uint32_t flags = 0xf0000000;
  constexpr std::uint32_t equal_flags = 0x60000000;
  constexpr std::size_t offset = 0x4000;
  constexpr unsigned word = 4;
  const std::uint64_t period = pair ? 7 : 5;
  const std::uint64_t steps = pair ? 4 : 3;
  fixture::Program program(entry, big);
  program.word(pair ? pair_load : fixture::transfer(true, false, low, base_register, 0));
  if (pair) { program.word(fixture::data(compare, true, 0, high, false, upper)); }
  program.word(fixture::data(compare, true, 0, low, false, threshold, pair ? equal : 14));
  program.word(fixture::branch(program.pc(), {.address = entry}, below));
  const auto exit_pc = program.pc();
  program.word(fixture::data(13, false, 1, 0, true, 9));
  fixture::MmuMachine machine({{.program = program, .modes = {fixture::supervisor_mode}}}, {}, big);
  auto data = std::span(machine.data).subspan(offset, std::size_t{2} * word);
  fixture::put(data.first(word), initial, big);
  fixture::put(data.last(word), initial, big);
  const std::array variants{armv5::CodeVariant{
      .id = 0, .spans = machine.spans, .entries = machine.entries, .mapping = machine.mapping()}};
  const auto image = armv5::Core::compile({.identity = "resident-ram-compare",
                                           .variants = variants,
                                           .layouts = {},
                                           .transitions = {},
                                           .interrupt_vectors = {}},
                                          {.callbacks = {}, .stable_polling = true});
  auto &core = *machine.core;
  auto registers = core.registers();
  registers.system.mapping = machine.mapping();
  registers.r.back() = entry;
  registers.r[base_register] = fixture::MmuMachine::data_virtual;
  registers.r[threshold] = limit;
  registers.r[upper] = initial;
  core.set_registers(registers);
  static_cast<void>(core.install(image, 0));
  const auto stop = period * turns;
  const auto waited = core.run_until(stop);
  fixture::require(waited.progress ==
                           armv5::Progress{.instructions = steps * turns, .base_cycles = stop} &&
                       core.registers().r.back() == entry && core.registers().r[low] == initial &&
                       (core.registers().cpsr & flags) == sign_bit,
                   "Resident comparison lost a complete turn or the low comparison flags");
  if (pair) {
    fixture::put(data.last(word), initial - 1, big);
    fixture::put(data.first(word), limit + 1, big);
    const auto more = core.run_until(2 * stop);
    fixture::require(more.progress == waited.progress && core.registers().r[high] == initial - 1 &&
                         core.registers().r[low] == limit + 1 &&
                         (core.registers().cpsr & flags) == sign_bit,
                     "A false EQ predicate replaced the upper comparison");
    fixture::put(data.last(word), initial, big);
    fixture::put(data.first(word), initial, big);
  }
  const auto start = core.state().progress.base_cycles;
  const auto partial = core.run_until(start + stop + 1);
  const auto load_cycles = pair ? 2U : 1U;
  fixture::require(partial.progress == armv5::Progress{.instructions = (steps * turns) + 1,
                                                       .base_cycles = stop + load_cycles} &&
                       core.registers().r.back() == entry + word,
                   "A short grant must retire only the leading load after full turns");
  fixture::put(data.first(word), limit, big);
  const auto finish = core.run_until(start + stop + (2 * period) - 2);
  fixture::require(finish.progress.instructions == (2 * steps) - 1 &&
                       core.registers().r.back() == exit_pc && core.registers().r[low] == limit &&
                       (core.registers().cpsr & flags) == equal_flags,
                   "A resumed comparison must retain its prior load and sample the next turn");
}

void verify_mapped_poll(bool compare_ram) {
  constexpr std::uint32_t device_virtual = 0x04000000;
  constexpr std::uint32_t device_physical = 0x00500000;
  constexpr std::uint32_t ordinary_section = 0x00500c12;
  constexpr auto section = device_virtual >> 20;
  constexpr unsigned int tst = 8;
  fixture::Program program(entry);
  program.word(fixture::transfer(true, false, status_register, base_register, io_offset));
  constexpr unsigned target = 2;
  constexpr unsigned compare = 10;
  program.word(compare_ram ? fixture::data(compare, true, 0, status_register, false, target)
                           : fixture::data(tst, true, 0, status_register, true, ready_bit));
  program.word(
      fixture::branch(program.pc(), fixture::BranchTarget{.address = entry}, compare_ram ? 1 : 0));
  const auto leave = program.pc();
  program.word(fixture::data(13, false, 1, 0, true, 9));
  Device device{.offer = true, .physical_base = device_physical};
  fixture::MmuMachine machine(
      {{.program = program, .modes = {fixture::supervisor_mode}}},
      {},
      false,
      {.owner = &device, .read = Device::read, .read_stable_word = Device::read_stable});
  device.core = machine.core.get();
  machine.first(section, ordinary_section);
  const std::array variants{armv5::CodeVariant{
      .id = 0, .spans = machine.spans, .entries = machine.entries, .mapping = machine.mapping()}};
  const std::array layouts{armv5::VariantLayout{.variant = 0, .regions = machine.layout}};
  const auto image = armv5::Core::compile({.identity = "authored-mapped-poll",
                                           .variants = variants,
                                           .layouts = layouts,
                                           .transitions = {},
                                           .interrupt_vectors = {}},
                                          {.callbacks = {}, .stable_polling = true});
  auto registers = machine.core->registers();
  registers.system.mapping = machine.mapping();
  registers.r.back() = entry;
  registers.r[base_register] = device_virtual;
  registers.r[target] = waiting_value | ready_bit;
  machine.core->set_registers(registers);
  static_cast<void>(machine.core->install(image, 0));
  const auto first = machine.core->run_until(turn_cycles);
  fixture::require(first.progress ==
                           armv5::Progress{.instructions = 3, .base_cycles = turn_cycles} &&
                       device.reads == 1 && device.folded == 0,
                   "A cold device entry must perform the original TLB lookup and read");
  const auto stop = wait_cycles;
  const auto steady = machine.core->run_until(stop);
  const auto finish = machine.core->run_until(stop + 3);
  if (compare_ram) {
    fixture::require(steady.progress.instructions == wait_instructions - turn_instructions &&
                         finish.progress.base_cycles == 3 &&
                         machine.core->registers().r.back() == leave && device.folded == 0 &&
                         device.reads == turns + 1 && device.issues.back() == stop,
                     "A mapped callback must supply every comparison until the first match");
    return;
  }
  fixture::require(steady.progress ==
                           armv5::Progress{.instructions = wait_instructions - turn_instructions,
                                           .base_cycles = stop - turn_cycles} &&
                       finish.progress == armv5::Progress{.instructions = 3, .base_cycles = 3} &&
                       machine.core->registers().r.back() == leave && device.reads == 2 &&
                       device.folded == turns - 1 && device.issues[1] == stop,
                   "Cached translation did not preserve the stable native poll or its ready exit");
}

// A descriptor addresses a three-word record. The first branch can exit
// before the pointer is consumed. A changing accumulator must not be folded.
struct DescriptorPoll {
  static constexpr std::uint64_t steps = 8, period = 12;
  static constexpr unsigned word = 4;
  static constexpr unsigned value = 2, limit = 7, increment = 1;
  static constexpr std::uint32_t record = 0x80, base = fixture::MmuMachine::data_virtual;
  static constexpr std::uint32_t leave = entry + (steps * word);
  static constexpr std::uint32_t peripheral = 0x04000000, physical = 0x00500000;
  static constexpr std::size_t offset = 0x4000;

  static fixture::Program program(bool accumulate, bool big) {
    constexpr std::uint32_t load_record = 0xe897002c; // LDMIA r7, {r2, r3, r5}
    fixture::Program code(entry, big);
    code.word(fixture::transfer(true, false, 9, 1, io_offset));
    code.word(fixture::data(8, true, 0, 9, true, ready_bit));
    code.word(fixture::branch(code.pc(), {.address = leave}, 1));
    code.word(fixture::transfer(true, false, 7, 4, 0));
    code.word(load_record);
    code.word(fixture::data(4, true, 6, accumulate ? 6U : 2U, false, 5));
    code.word(fixture::data(10, true, 0, 6, false, 3));
    code.word(fixture::branch(code.pc(), {.address = entry}, 3));
    code.word(fixture::data(13, false, 8, 0, true, 1));
    return code;
  }

  Device device{.physical_base = physical};
  fixture::MmuMachine machine;

  void put(std::uint32_t where, std::uint32_t data) {
    fixture::put(std::span(machine.data).subspan(offset + where, word), data, machine.big);
  }

  DescriptorPoll(bool accumulate, bool external, bool big)
      : machine({{.program = program(accumulate, big), .modes = {fixture::supervisor_mode}}},
                {},
                big,
                {.owner = &device, .read = Device::read}) {
    constexpr std::uint32_t device_section = physical | 0xc12;
    constexpr unsigned section_shift = 20;
    machine.first(peripheral >> section_shift, device_section);
    put(0, base + record);
    put(record, value);
    put(record + word, limit);
    put(record + (2 * word), increment);
    const std::array variants{armv5::CodeVariant{
        .spans = machine.spans, .entries = machine.entries, .mapping = machine.mapping()}};
    machine.native.emplace(armv5::Core::compile({.identity = "descriptor-poll",
                                                 .variants = variants,
                                                 .layouts = {},
                                                 .transitions = {},
                                                 .interrupt_vectors = {}},
                                                {.callbacks = {}, .stable_polling = true}));
    device.core = machine.core.get();
    auto regs = machine.core->registers();
    regs.r.back() = entry;
    regs.r[1] = external ? peripheral : base;
    regs.r[4] = base;
    regs.system.mapping = machine.mapping();
    machine.core->set_registers(regs);
    static_cast<void>(machine.core->install(machine.prepared(), 0));
  }
};

void verify_descriptor(bool big) {
  using Poll = DescriptorPoll;
  Poll descriptor(false, false, big);
  auto &core = *descriptor.machine.core;
  const auto waiting = core.run(turns * Poll::steps);
  auto regs = core.registers();
  constexpr std::uint32_t flags = 0xf0000000;
  fixture::require(waiting.progress == armv5::Progress{.instructions = turns * Poll::steps,
                                                       .base_cycles = turns * Poll::period} &&
                       regs.r.back() == entry && regs.r[7] == Poll::base + Poll::record &&
                       regs.r[6] == Poll::value + Poll::increment &&
                       (regs.cpsr & flags) == sign_bit,
                   "The descriptor wait must retire full turns and leave unsigned lower flags");
  constexpr auto deadline = 2 * turns * Poll::period;
  const auto partial = core.run_until(deadline + 5);
  fixture::require(partial.progress == armv5::Progress{.instructions = (turns * Poll::steps) + 5,
                                                       .base_cycles = (turns * Poll::period) + 7} &&
                       core.registers().r.back() == entry + (5 * Poll::word),
                   "A cycle bound inside LDM must include exactly the issued memory transfer");
  descriptor.put(Poll::record, Poll::limit);
  const auto changed = core.run(3 + Poll::steps);
  regs = core.registers();
  fixture::require(changed.progress == armv5::Progress{.instructions = 3 + Poll::steps,
                                                       .base_cycles = 5 + Poll::period - 2} &&
                       regs.r.back() == Poll::leave && regs.r[6] == Poll::limit + Poll::increment &&
                       (regs.cpsr & flags) == carry_bit,
                   "Only the next record load may consume changed owner memory");

  Poll counter(true, false, big);
  const auto counted = counter.machine.core->run(Poll::steps * Poll::limit);
  regs = counter.machine.core->registers();
  fixture::require(counted.progress ==
                           armv5::Progress{.instructions = Poll::steps * Poll::limit,
                                           .base_cycles = (Poll::period * Poll::limit) - 2} &&
                       regs.r.back() == Poll::leave && regs.r[6] == Poll::limit,
                   "A loop-carried register must prevent folding even when all loads are stable");
}

void verify_descriptor_device() {
  using Poll = DescriptorPoll;
  Poll descriptor(false, true, false);
  constexpr auto repeats = (wait_cycles + Poll::period - 1) / Poll::period;
  const auto result = descriptor.machine.core->run_until((repeats * Poll::period) + 5);
  fixture::require(result.progress ==
                           armv5::Progress{.instructions = (repeats * Poll::steps) + 3,
                                           .base_cycles = (repeats * Poll::period) + 5} &&
                       descriptor.machine.core->registers().r.back() == Poll::leave &&
                       descriptor.device.reads == repeats + 1,
                   "An observable load must take the side exit on the first changed input");
  for (unsigned turn = 0; turn <= repeats; ++turn) {
    fixture::require(descriptor.device.issues.at(turn) == turn * Poll::period,
                     "Descriptor I/O order changed");
  }

  Poll rebound(false, false, false);
  auto &core = *rebound.machine.core;
  const auto wait = core.run(Poll::steps * turns);
  fixture::require(wait.progress.base_cycles == Poll::period * turns,
                   "Descriptor RAM did not reach its next issue");
  // Replace the pointer after a grant. LDM's first word is now an observable
  // device read. The same device refuses the next word of that instruction.
  constexpr auto load_pc = entry + (4 * Poll::word);
  rebound.device.poll_pc = load_pc;
  rebound.put(0, Poll::peripheral + io_offset);
  const auto refused = core.run(Poll::steps * turns);
  fixture::require(refused.fault.kind == armv5::Fault::Kind::memory &&
                       refused.fault.address == Poll::physical + io_offset + Poll::word &&
                       refused.progress == armv5::Progress{.instructions = 4, .base_cycles = 4} &&
                       core.registers().r.back() == load_pc && rebound.device.reads == 1 &&
                       rebound.device.issues.front() == (Poll::period * turns) + 4,
                   "A replaced record must preserve the first read and the exact LDM fault");
}

struct BitDevice {
  static constexpr unsigned selector = 5, period = 10, waiting = 3;
  static constexpr unsigned sample = 0x3200, match = sample | (1U << selector);
  unsigned reads{}, offers{}, folded{};
  unsigned grant{};

  static bool
  read(void *context, std::uint32_t address, unsigned width, std::uint32_t &value) noexcept {
    auto &device = *static_cast<BitDevice *>(context);
    if (address != io_base || width != 2) { return false; }
    ++device.reads;
    const auto turn = device.reads + device.folded;
    value = turn <= waiting ? sample + turn : match;
    return true;
  }

  static armv5::WaitingPrefix poll(void *context, armv5::BitPoll request) noexcept {
    auto &device = *static_cast<BitDevice *>(context);
    ++device.offers;
    const auto &reads = request.reads;
    if (device.grant == 0 || reads.address != io_base || reads.first_cycle != 1 ||
        reads.turn_cycles != period || reads.turns < waiting || request.bit != selector ||
        request.expected != 1) {
      return {};
    }
    device.folded = device.grant;
    return {.turns = device.grant, .last = static_cast<std::uint16_t>(sample + device.grant)};
  }
};

void verify_bit_poll(unsigned grant, bool split = false) {
  fixture::Program program;
  constexpr std::uint32_t halfword = 0xe1d810b0; // LDRH r1,[r8]
  constexpr unsigned lsr_by_r7 = 0x731;
  program.word(fixture::data(13, false, 9, 0, false, 9));
  program.word(halfword);
  program.word(fixture::transfer(true, true, 2, 10, 3));
  program.word(fixture::data(13, false, 3, 0, false, lsr_by_r7));
  program.word(fixture::data(0, false, 4, 3, true, 1));
  program.word(fixture::data(10, true, 0, 4, false, 2));
  program.word(fixture::branch(program.pc(), fixture::BranchTarget{.address = entry}, 1));
  const auto exit_pc = program.pc();
  program.word(fixture::data(13, false, 5, 0, true, 9));
  if (split) {
    // A second entry targets the load directly, splitting the loop header.
    program.word(fixture::branch(program.pc(), fixture::BranchTarget{.address = entry + 4}, 1));
  }
  BitDevice device{.grant = grant};
  fixture::Machine machine(
      program, 4096, {.owner = &device, .read = BitDevice::read, .poll_bit = BitDevice::poll});
  machine.ram[3] = std::byte{1};
  auto registers = machine.core->registers();
  registers.r[8] = io_base;
  registers.r[7] = BitDevice::selector;
  registers.r[10] = 0x4000;
  machine.registers(registers);
  machine.prepare({.callbacks = {}, .stable_polling = true});
  constexpr auto stop = BitDevice::period * BitDevice::waiting;
  const auto waited = machine.core->run_until(stop);
  const auto state = machine.core->registers();
  constexpr auto last = BitDevice::sample + BitDevice::waiting;
  constexpr unsigned flags = 0xf0000000U;
  fixture::require(waited.progress == armv5::Progress{.instructions = 7ULL * BitDevice::waiting,
                                                      .base_cycles = stop} &&
                       state.r[1] == last && state.r[2] == 1 &&
                       state.r[3] == (last >> BitDevice::selector) && state.r[4] == 0 &&
                       state.r.back() == entry && (state.cpsr & flags) == sign_bit &&
                       device.offers != 0 && device.folded == grant,
                   "Bit polling failed to preserve the last sample, CMP flags or loop bounds");
  const auto ready = machine.core->run_until(stop + BitDevice::period - 2);
  const auto end = machine.core->registers();
  constexpr unsigned equal = 0x60000000U;
  fixture::require(
      ready.progress == armv5::Progress{.instructions = 7, .base_cycles = BitDevice::period - 2} &&
          end.r[1] == BitDevice::match && end.r[4] == 1 && end.r.back() == exit_pc &&
          (end.cpsr & flags) == equal && device.reads + device.folded == BitDevice::waiting + 1,
      "The matching halfword must exit at the first successful comparison");
}
} // namespace

void stable_polling() {
  verify_descriptor_device();
  verify_descriptor(false);
  verify_descriptor(true);
  verify_bit_poll(BitDevice::waiting);
  verify_bit_poll(BitDevice::waiting, true);
  verify_bit_poll(2);
  verify_bit_poll(0);
  verify(false, false);
  verify(true, true);
  verify(false, true);
  verify(false, true, true);
  verify_rotated_test();
  verify(false, false, false, PollWidth::halfword);
  verify(false, true, false, PollWidth::halfword);
  verify(true, true, false, PollWidth::halfword);
  verify_mapped_poll(false);
  verify_mapped_poll(true);
  for (const bool big : {false, true}) {
    verify_ram_poll(false, big);
    verify_ram_poll(true, big);
  }
}
