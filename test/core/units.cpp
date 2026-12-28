// SPDX-License-Identifier: GPL-3.0-only
#include "armv5/core.hpp"
#include "armv5/memory.hpp"
#include "support/isa.hpp"
#include "support/mmu.hpp"
#include "support/modes.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <iostream>
#include <ratio>
#include <span>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace {
using fixture::require;
constexpr std::uint32_t entry = 0x1000, peer = 0x2000, absent = 0x3000;
constexpr std::uint32_t add = 4, mov = 13, pc = 15, supervisor = 0x13, irq_mode = 0x12;
constexpr std::uint32_t increment = 0xe2800001;
using Clock = std::chrono::steady_clock;

template <class Operation> void refused(Operation operation, std::string_view reason) {
  try {
    operation();
  } catch (const std::runtime_error &error) {
    fixture::contains(error.what(), reason);
    return;
  }
  throw std::runtime_error("missing unit preparation diagnostic");
}

void spanning_code() {
  constexpr std::uint32_t first = entry - 4;
  fixture::Program code(first);
  code.word(increment);
  code.word(fixture::data(add, false, 0, 0, true, 2));
  code.word(fixture::data(mov, false, pc, 0, false, 3));
  fixture::Machine machine(code);
  const armv5::CompileOptions options{.callbacks = {}, .arm_unit_bytes = 8};
  const auto image = machine.image(false);
  const auto ir = armv5::Core::lower(image, options);
  require(ir.exports().size() == 2 && ir.exports().front() != ir.exports().back(),
          "one span across two native ranges has two exports");
  const auto loaded = armv5::Core::load(image, options, ir.artifact());
  const auto second = armv5::Core::lower(image, options);
  require(std::ranges::equal(ir.artifact(), second.artifact()) &&
              std::ranges::equal(loaded.exports(), ir.exports()),
          "partitioned artifact identity");
  refused([&] { (void)armv5::Core::load(image, {}, ir.artifact()); }, "digest mismatch");
  for (const auto size : {2U, 12U}) {
    refused([&] { (void)armv5::Core::lower(image, {.callbacks = {}, .arm_unit_bytes = size}); },
            "unit size");
  }
  refused(
      [&] {
        (void)armv5::Core::lower(image,
                                 {.callbacks = {},
                                  .memory_mode = armv5::CompileOptions::MemoryMode::direct,
                                  .arm_unit_bytes = 8});
      },
      "unit size");
  auto registers = machine.core->registers();
  registers.r[3] = absent;
  machine.registers(registers);
  machine.prepare(options, false);
  const auto prefix = machine.core->run_until(1);
  require(prefix.progress == armv5::Progress{.instructions = 1, .base_cycles = 1} &&
              machine.core->registers().r[pc] == entry,
          "fallthrough stopped at the wrong boundary");
  const auto saved = machine.core->save();
  (void)machine.run(2);
  require(machine.core->registers().r[0] == 3 && machine.core->registers().r[pc] == absent,
          "exact branch bound fetched a hole early");
  const auto fault = machine.core->run(1);
  require(fault.fault.kind == armv5::Fault::Kind::unprepared && fault.fault.address == absent &&
              fault.progress == armv5::Progress{},
          "missing range was allowed to execute");
  machine.core->restore(saved);
  const auto resumed = machine.core->run(3);
  require(resumed.fault == fault.fault && resumed.progress.instructions == 2 &&
              machine.core->registers().r[0] == 3,
          "interior snapshot lost the fault boundary");
  machine.code.at(4) ^= std::byte{1};
  refused([&] { (void)machine.core->install(machine.prepared(), 0); }, "bytes differ");
}

void interrupt_resume() {
  constexpr auto vector = 0x18U;
  constexpr auto body = 0x180U;
  constexpr std::uint32_t return_interrupt = 0xe25ef004;
  fixture::Program main(entry);
  fixture::Program handler(body);
  fixture::Program branch(vector);
  main.word(fixture::branch(entry, {.address = peer}));
  fixture::Program next(peer);
  next.word(increment);
  branch.word(fixture::branch(vector, {.address = body}));
  handler.word(fixture::data(add, false, 1, 1, true, 7));
  handler.word(return_interrupt);
  const std::array foreground{supervisor};
  const std::array irq{irq_mode};
  const std::array spans{
      armv5::CodeSpan{.address = entry, .bytes = main.bytes(), .processor_modes = foreground},
      armv5::CodeSpan{.address = peer, .bytes = next.bytes(), .processor_modes = foreground},
      armv5::CodeSpan{.address = vector, .bytes = branch.bytes(), .processor_modes = irq},
      armv5::CodeSpan{.address = body, .bytes = handler.bytes(), .processor_modes = irq}};
  auto first = main.bytes();
  auto last = next.bytes();
  auto jump = branch.bytes();
  auto routine = handler.bytes();
  const std::array memory{
      armv5::Memory::Region{.address = entry, .bytes = first, .executable = true},
      armv5::Memory::Region{.address = peer, .bytes = last, .executable = true},
      armv5::Memory::Region{.address = vector, .bytes = jump, .executable = true},
      armv5::Memory::Region{.address = body, .bytes = routine, .executable = true}};
  const std::array entries{entry, vector};
  const std::array variants{armv5::CodeVariant{.spans = spans, .entries = entries}};
  const std::array vectors{vector};
  const auto native = armv5::Core::compile({.identity = "irq-across-units",
                                            .variants = variants,
                                            .layouts = {},
                                            .transitions = {},
                                            .interrupt_vectors = vectors},
                                           {.callbacks = {}, .arm_unit_bytes = 16});
  armv5::Core core({.regions = memory});
  core.reset(entry);
  auto regs = core.registers();
  regs.cpsr = supervisor;
  core.set_registers(regs);
  (void)core.install(native, 0);
  require(core.run_until(1).progress == armv5::Progress{.instructions = 1, .base_cycles = 3} &&
              core.registers().r[pc] == peer,
          "branch refill split across a unit boundary");
  core.interrupt({});
  const auto result = core.run(4);
  const auto out = core.registers();
  require(result.execution == armv5::ExecutionState::ready && result.progress.instructions == 4 &&
              out.r[0] == 1 && out.r[1] == 7 && out.r[pc] == peer + 4 && out.cpsr == supervisor,
          "IRQ did not resume in the interrupted unit");
}

struct Device {
  armv5::Core *core{};
  std::uint32_t target{};
  unsigned calls{};

  static bool
  read(void *opaque, std::uint32_t address, unsigned width, std::uint32_t &value) noexcept {
    if (address != absent || width != 4) { return false; }
    auto &self = *static_cast<Device *>(opaque);
    ++self.calls;
    value = self.target;
    self.core->request_yield();
    return true;
  }
};

void device_transfer() {
  fixture::Program code(entry - 4);
  code.word(fixture::transfer(true, false, pc, 2, 0));
  code.word(increment);
  Device device;
  fixture::Machine machine(code, 16, {.owner = &device, .read = Device::read});
  device.core = machine.core.get();
  auto regs = machine.core->registers();
  regs.r[2] = absent;
  machine.registers(regs);
  machine.prepare({.callbacks = {}, .arm_unit_bytes = 4}, false);
  const auto initial = machine.core->save();
  device.target = entry;
  const auto taken = machine.core->run(2);
  require(taken.execution == armv5::ExecutionState::yielded && taken.progress.instructions == 1 &&
              machine.core->registers().r[pc] == entry && device.calls == 1,
          "yielding PC load escaped its boundary");
  (void)machine.run(1);
  require(machine.core->registers().r[0] == 1 && device.calls == 1,
          "yielded load repeated a callback");
  machine.core->restore(initial);
  device.target = absent;
  const auto gap = machine.core->run(2);
  require(gap.progress.instructions == 1 && gap.fault.kind == armv5::Fault::Kind::unprepared &&
              gap.fault.address == absent && device.calls == 2,
          "yield hid a missing PC target");
}

void translated_units() {
  fixture::Program code(entry);
  code.word(increment);
  code.word(fixture::branch(code.pc(), {.address = entry}));
  fixture::MmuMachine machine({{.program = code, .modes = {supervisor}}});
  const std::array variants{armv5::CodeVariant{
      .spans = machine.spans, .entries = machine.entries, .mapping = machine.mapping()}};
  const armv5::CodeImage image{.identity = "partitioned-fetch",
                               .variants = variants,
                               .layouts = {},
                               .transitions = {},
                               .interrupt_vectors = {}};
  const auto native = armv5::Core::compile(image, {.callbacks = {}, .arm_unit_bytes = 4});
  auto regs = machine.core->registers();
  regs.system.mapping = machine.mapping();
  regs.r[pc] = entry;
  machine.core->set_registers(regs);
  (void)machine.core->install(native, 0);
  require(machine.core->run(2).progress == armv5::Progress{.instructions = 2, .base_cycles = 4},
          "translated first pass did not reach both units");
  for (unsigned pass = 0; pass < 2; ++pass) {
    (void)machine.core->install(native, 0);
    require(machine.core->run(4).progress == armv5::Progress{.instructions = 4, .base_cycles = 8} &&
                machine.core->registers().r[0] == 3 + pass * 2,
            "verified entry selected the wrong ARM unit");
  }
  machine.code.front().back() ^= std::byte{1};
  refused([&] { (void)machine.core->install(native, 0); }, "bytes differ");
}

void fragmented_fetch(bool measure) {
  constexpr std::uint32_t drain_writes = 0xee072f9a;
  constexpr std::uint32_t stride = 64;
  const unsigned ranges = measure ? 512U : 12U;
  fixture::Program body(entry);
  body.word(increment);
  body.word(drain_writes);
  body.word(fixture::branch(body.pc(), {.address = entry}));
  std::vector<fixture::ModeProgram> programs{{.program = body, .modes = {supervisor}}};
  for (unsigned i = 1; i < ranges; ++i) {
    fixture::Program leaf(entry + (i * stride));
    leaf.word(fixture::branch(leaf.pc(), {.address = entry}));
    programs.push_back({.program = leaf, .modes = {supervisor}});
  }
  fixture::MmuMachine machine(programs);
  const std::array variants{armv5::CodeVariant{
      .spans = machine.spans, .entries = machine.entries, .mapping = machine.mapping()}};
  const auto native = armv5::Core::compile({.identity = "fragmented-fetch",
                                            .variants = variants,
                                            .layouts = {},
                                            .transitions = {},
                                            .interrupt_vectors = {}},
                                           {.callbacks = {}, .arm_unit_bytes = 4096});
  auto regs = machine.core->registers();
  regs.system.mapping = machine.mapping();
  regs.r[pc] = entry;
  machine.core->set_registers(regs);
  (void)machine.core->install(native, 0);
  const auto warm = machine.core->run(3);
  require(warm.execution == armv5::ExecutionState::ready && warm.progress.instructions == 3 &&
              machine.core->registers().r[0] == 1 && machine.core->registers().r[pc] == entry,
          "initial maintenance and retained fetch");
  require(warm.progress.base_cycles == 5, "ADD, write-buffer drain and B cost five cycles");
  // Drop the descriptor without invalidating the processor's TLB. The first
  // fetch has already committed the section, including the other fragments.
  machine.first(0, 0);
  if (measure) {
    std::cout << "spans=" << ranges << " preparation_s=" << native.report().seconds
              << " bytes=" << native.report().native_bytes << '\n';
  }
  auto expected = 1U;
  const auto turns = measure ? 16384U : 17U;
  for (unsigned i = 0; i < (measure ? 9U : 1U); ++i) {
    const auto begin = Clock::now();
    const auto result = machine.core->run(std::uint64_t{3} * turns);
    const auto ns = std::chrono::duration<double, std::nano>(Clock::now() - begin).count();
    expected += turns;
    require(
        result.execution == armv5::ExecutionState::ready &&
            result.progress == armv5::Progress{.instructions = std::uint64_t{3} * turns,
                                               .base_cycles = warm.progress.base_cycles * turns} &&
            machine.core->registers().r[0] == expected && machine.core->registers().r[pc] == entry,
        "maintenance changed a retained fetch or the retirement boundary");
    if (measure) {
      std::cout << "instructions=" << result.progress.instructions
                << " cycles=" << result.progress.base_cycles
                << " ns_per_gi=" << ns / static_cast<double>(result.progress.instructions) << '\n';
    }
  }
  if (!measure) {
    const auto saved = machine.core->save();
    machine.core->restore(saved);
    const auto result = machine.core->run(3);
    require(result.progress == warm.progress && machine.core->registers().r[0] == expected + 1,
            "restore lost the retained section");
    machine.core->reset(entry);
    machine.core->set_registers(regs);
    refused([&] { (void)machine.core->install(native, 0); }, "cannot be validated");
  }
}

enum class Layout : std::uint8_t { variants, partitions, whole };

void compare(Layout layout, bool measure) {
  fixture::Program left(entry);
  fixture::Program right(peer);
  left.word(increment);
  left.word(fixture::branch(left.pc(), {.address = peer}));
  right.word(fixture::data(add, false, 1, 1, false, 0));
  right.word(fixture::data(mov, false, pc, 0, false, 2));
  auto a = left.bytes();
  auto b = right.bytes();
  const std::array memory{armv5::Memory::Region{.address = entry, .bytes = a, .executable = true},
                          armv5::Memory::Region{.address = peer, .bytes = b, .executable = true}};
  const std::array code{armv5::CodeSpan{.address = entry, .bytes = a, .processor_modes = {}},
                        armv5::CodeSpan{.address = peer, .bytes = b, .processor_modes = {}}};
  const std::array first{entry};
  const std::array second{peer};
  const std::array pieces{
      armv5::CodeVariant{.spans = std::span(code).first<1>(), .entries = first},
      armv5::CodeVariant{.id = 1, .spans = std::span(code).last<1>(), .entries = second}};
  const std::array whole{armv5::CodeVariant{.spans = code, .entries = first}};
  const std::array transfers{armv5::CodeTransition{.destination_variant = 1, .address = peer},
                             armv5::CodeTransition{.source_variant = 1, .address = entry}};
  armv5::CodeImage image{.identity = "two-address-ranges",
                         .variants = whole,
                         .layouts = {},
                         .transitions = {},
                         .interrupt_vectors = {}};
  // Both direct and register transfers must prefer an installed target,
  // even if a different variant also declares the same entry.
  const std::array shared{entry, peer};
  const std::array overlap{whole[0], armv5::CodeVariant{.id = 1, .spans = code, .entries = shared}};
  const std::array shadow{transfers[0],
                          armv5::CodeTransition{.destination_variant = 1, .address = entry}};
  if (!measure && layout == Layout::partitions) {
    image.variants = overlap;
    image.transitions = shadow;
  } else if (layout == Layout::variants) {
    image.variants = pieces;
    image.transitions = transfers;
  }
  armv5::Core core({.regions = memory});
  const auto size = layout == Layout::partitions ? 4096U : 0U;
  const auto native = armv5::Core::compile(image, {.callbacks = {}, .arm_unit_bytes = size});
  if (measure) {
    const auto &report = native.report();
    constexpr std::array names{"variants", "partitions", "whole"};
    const auto *name = names.at(static_cast<std::size_t>(layout));
    std::cout << "layout=" << name << " preparation_s=" << report.seconds
              << " bytes=" << report.native_bytes << '\n';
  }
  for (unsigned repeat = 0; repeat < (measure ? 10U : 1U); ++repeat) {
    const auto turns = measure ? 262144U : 31U;
    core.reset(entry);
    auto regs = core.registers();
    regs.r[2] = entry;
    core.set_registers(regs);
    (void)core.install(native, 0);
    unsigned installations = 1;
    const auto begin = Clock::now();
    const auto count = std::uint64_t{4} * turns;
    while (core.state().progress.instructions < count) {
      const auto result = core.run(count - core.state().progress.instructions);
      require(result.progress.instructions != 0, "cross-unit program stalled");
      if (layout != Layout::variants) {
        require(result.execution == armv5::ExecutionState::ready,
                "local branch escaped to the consumer");
        break;
      }
      require(result.execution == armv5::ExecutionState::transfer &&
                  result.progress.instructions == 2 &&
                  core.state().transition == transfers[(installations - 1) % 2],
              "explicit transition lost at unit boundary");
      if (core.state().progress.instructions < count) {
        (void)core.install(native, core.state().transition.destination_variant);
        ++installations;
      }
    }
    const auto ns = std::chrono::duration<double, std::nano>(Clock::now() - begin).count();
    const auto out = core.registers();
    const auto sum = std::uint64_t{turns} * (turns + 1) / 2;
    require(out.r[0] == turns && out.r[1] == static_cast<std::uint32_t>(sum) &&
                out.r[pc] == entry &&
                core.state().progress ==
                    armv5::Progress{.instructions = count, .base_cycles = 2 * count},
            "cross-unit sum, PC or time changed");
    if (measure && repeat != 0) {
      std::cout << "instructions=" << count << " installations=" << installations
                << " ns_per_gi=" << ns / static_cast<double>(count) << '\n';
    }
  }
}
}

int main(int argc, char **argv) try {
  const bool measure = argc == 2 && std::string_view(argv[1]) == "--measure";
  if (argc == 2 && std::string_view(argv[1]) == "--measure-fetches") {
    fragmented_fetch(true);
    return 0;
  }
  require(argc == 1 || measure, "usage: armv5_units_test [--measure|--measure-fetches]");
  if (!measure) {
    spanning_code();
    interrupt_resume();
    translated_units();
    fragmented_fetch(false);
    device_transfer();
  }
  for (auto layout : {Layout::variants, Layout::partitions, Layout::whole}) {
    compare(layout, measure);
  }
  return 0;
} catch (const std::exception &error) {

  std::cerr << error.what() << '\n';
  return 1;
}
