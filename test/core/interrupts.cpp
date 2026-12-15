// SPDX-License-Identifier: GPL-3.0-only
#include "armv5/core.hpp"
#include "armv5/memory.hpp"
#include "support/isa.hpp"
#include "support/modes.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <span>
#include <vector>

namespace {
constexpr armv5::InterruptRequest irq{};
constexpr armv5::InterruptRequest fiq{.kind = armv5::InterruptRequest::Kind::fiq};
constexpr std::uint32_t irq_mode = 0x12, fiq_mode = 0x11, supervisor_mode = 0x13, abort_mode = 0x17,
                        undefined_mode = 0x1b;
constexpr std::uint32_t return_interrupt = 0xe25ef004, return_exception = 0xe1b0f00e;

constexpr std::uint32_t irq_vector_address = 0x18, fiq_vector_address = 0x1c, irq_body = 0x180,
                        fiq_body = 0x1c0, initial_status = 0xa8000013, irq_status = 0xa8000092,
                        fiq_status = 0xa80000d1, saved_r8 = 0x1234,
                        initial_system_status = 0x9800001f, entry_status_bits = 0x98000080,
                        swi = 0xef000000, load_multiple = 0xe8900003, load_postindexed = 0xe4912004,
                        saved_r2 = 0x5678, abort_load_value = 0xdeadbeef;

void asynchronous_entry() {
  fixture::Program program;
  program.word(fixture::data(4, false, 0, 0, true, 1));
  program.word(fixture::branch(program.pc(), {.address = program.address()}));
  fixture::Program fiq_handler(fiq_body);
  fiq_handler.word(fixture::data(4, false, 8, 8, true, 1));
  fiq_handler.word(return_interrupt);
  fixture::Program fiq_vector(fiq_vector_address);
  fiq_vector.word(fixture::branch(fiq_vector.pc(), {.address = fiq_handler.address()}));
  // IRQ vector branches away so its handler cannot overlap the FIQ vector.
  fixture::Program irq_vector(irq_vector_address);
  irq_vector.word(fixture::branch(irq_vector.pc(), {.address = irq_body}));
  fixture::Program actual_irq(irq_body);
  actual_irq.word(fixture::data(4, false, 1, 1, true, 1));
  actual_irq.word(return_interrupt);
  fixture::Modes machine({{.program = program, .modes = {supervisor_mode}},
                          {.program = irq_vector, .modes = {irq_mode}},
                          {.program = actual_irq, .modes = {irq_mode}},
                          {.program = fiq_vector, .modes = {fiq_mode}},
                          {.program = fiq_handler, .modes = {fiq_mode}}},
                         {irq_vector_address, fiq_vector_address});
  fixture::require(!machine.core->interrupt_ready(irq) && !machine.core->interrupt_ready(fiq),
                   "reset masks IRQ/FIQ");
  const auto reset = machine.core->state();
  machine.core->interrupt(irq);
  fixture::require(machine.core->state() == reset, "masked IRQ changed state/time");
  auto registers = machine.core->registers();
  registers.cpsr = initial_status;
  registers.r[8] = saved_r8;
  registers.r[13] = 0x8000;
  machine.core->set_registers(registers);
  (void)machine.run(1);
  const auto before = machine.core->state();
  const auto snapshot = machine.core->save();
  machine.core->interrupt(irq);
  const auto entry = machine.core->state();
  fixture::require(entry.registers.r[15] == irq_vector_address &&
                       entry.registers.r[14] == program.address() + 8 &&
                       entry.registers.spsr == before.registers.cpsr &&
                       entry.registers.cpsr == irq_status && entry.registers.r[13] == 0 &&
                       entry.progress.instructions == before.progress.instructions &&
                       entry.progress.base_cycles == before.progress.base_cycles + 3 &&
                       !machine.core->interrupt_ready(irq) && machine.core->interrupt_ready(fiq),
                   "IRQ precise boundary, bank, masks, LR/SPSR and charge");
  (void)machine.run(2); // IRQ branch and body; return remains pending.
  const auto interrupted = machine.core->state();
  const auto nested = machine.core->save();
  machine.core->interrupt(fiq);
  const auto fast = machine.core->state();
  fixture::require(
      fast.registers.cpsr == fiq_status && fast.registers.spsr == interrupted.registers.cpsr &&
          fast.registers.r[8] == 0 && fast.registers.r[14] == interrupted.registers.r[15] + 4 &&
          !machine.core->interrupt_ready(irq) && !machine.core->interrupt_ready(fiq),
      "FIQ preempts IRQ with own high bank");
  (void)machine.run(3); // FIQ vector/body/return.
  fixture::require(machine.core->registers() == interrupted.registers &&
                       machine.core->state().banks.fiq[0] == 1,
                   "FIQ restores interrupted IRQ register view");
  (void)machine.run(1);
  fixture::require(machine.core->registers().cpsr == before.registers.cpsr &&
                       machine.core->registers().r[15] == before.registers.r[15] &&
                       machine.core->registers().r[8] == registers.r[8] &&
                       machine.core->registers().r[13] == registers.r[13] &&
                       machine.core->registers().r[1] == 1,
                   "IRQ SUBS PC,LR,#4 restores status and supervisor bank");
  machine.core->restore(nested);
  fixture::require(machine.core->state() == interrupted,
                   "nested interrupted snapshot retained later FIQ residue");
  machine.core->interrupt(fiq);
  (void)machine.run(4);
  const auto replay = machine.core->state();
  machine.core->restore(nested);
  machine.core->interrupt(fiq);
  (void)machine.run(4);
  fixture::require(machine.core->state() == replay, "interrupted snapshot deterministic replay");
  machine.core->restore(snapshot);
  fixture::require(machine.core->state() == before,
                   "pre-interrupt snapshot restores all banks and counters");
  (void)machine.run(1);
  fixture::require(machine.core->registers().r[15] == program.address(),
                   "restored continuation executes next instruction");
}

void synchronous_entry() {
  struct Case {
    std::uint32_t word, vector, mode, link;
  };

  constexpr std::array cases{
      Case{.word = 0xef000123, .vector = 8, .mode = supervisor_mode, .link = 4},
      Case{.word = 0xe7f012f3, .vector = 4, .mode = undefined_mode, .link = 4},
      Case{.word = 0xe1200070, .vector = 12, .mode = abort_mode, .link = 4}};
  for (const auto &item : cases) {
    fixture::Program program;
    program.word(item.word);
    program.word(fixture::data(4, false, 2, 2, true, 1));
    fixture::Program vector(item.vector);
    vector.word(return_exception);
    fixture::Modes machine({{.program = program, .modes = {fixture::system_mode}},
                            {.program = vector, .modes = {item.mode}}},
                           {item.vector});
    auto registers = machine.core->registers();
    registers.cpsr = initial_system_status;
    machine.core->set_registers(registers);
    (void)machine.run(1);
    const auto entry = machine.core->state();
    fixture::require(entry.registers.r[15] == item.vector &&
                         entry.registers.r[14] == program.address() + item.link &&
                         entry.registers.spsr == registers.cpsr &&
                         entry.registers.cpsr == (entry_status_bits | item.mode) &&
                         entry.progress == armv5::Progress{.instructions = 1, .base_cycles = 3},
                     "SWI/UDF/BKPT vector entry at retirement bound");
    (void)machine.run(1);
    fixture::require(machine.core->registers().cpsr == registers.cpsr &&
                         machine.core->registers().r[15] == program.address() + 4,
                     "exception return restores System state");
    (void)machine.run(1);
    fixture::require(machine.core->registers().r[2] == 1, "post-exception execution");
  }
  fixture::Program undeclared;
  undeclared.word(swi);
  fixture::Machine missing(undeclared);
  missing.prepare();
  fixture::require(missing.core->run(1).fault.kind == armv5::Fault::Kind::unprepared &&
                       missing.core->state().fault.address == 8,
                   "undeclared exception vector fails with identity/address/reason");
}

void data_aborts() {
  for (const bool fixed : {false, true}) {
    for (const bool multiple : {false, true}) {
      fixture::Program program;
      // The base is loaded before the second access aborts: it must still be restored.
      program.word(multiple ? load_multiple : load_postindexed); // LDM R0,{R0,R1} / LDR R2,[R1],#4
      fixture::Program handler(0x10);
      handler.word(return_interrupt); // Skip failed instruction: SUBS PC,LR,#4.
      fixture::Modes machine({{.program = program, .modes = {supervisor_mode}},
                              {.program = handler, .modes = {abort_mode}}},
                             {0x10},
                             fixed);
      auto registers = machine.core->registers();
      const auto last = 0x4000 + static_cast<std::uint32_t>(machine.ram.size()) - 4;
      registers.r[0] = multiple ? last : saved_r8;
      registers.r[1] = last + 4;
      registers.r[2] = saved_r2;
      fixture::put(std::span(machine.ram).last(4), abort_load_value);
      machine.core->set_registers(registers);
      const auto result = machine.core->run_until(1);
      fixture::require(result.execution == armv5::ExecutionState::ready &&
                           result.progress.instructions == 0 && result.progress.base_cycles == 3 &&
                           machine.core->registers().r[15] == 0x10 &&
                           machine.core->registers().r[14] == program.address() + 8 &&
                           machine.core->registers().system.data_fault_status == 8 &&
                           machine.core->registers().system.fault_address == last + 4 &&
                           machine.core->registers().r[0] == registers.r[0] &&
                           machine.core->registers().r[1] == registers.r[1] &&
                           machine.core->registers().r[2] == registers.r[2],
                       "data abort precise base/destination preservation and no retirement");
      (void)machine.run(1);
      fixture::require(machine.core->registers().r[15] == program.address() + 4 &&
                           machine.core->registers().cpsr == registers.cpsr,
                       "data abort return");
    }
  }
}

void abort_after_code_write() {
  constexpr std::uint32_t store_pair = 0xe8a00006;
  fixture::Program original;
  original.word(store_pair); // STMIA R0!,{R1,R2}: first store changes code, second aborts.
  const auto replacement = fixture::branch(original.address(), {.address = original.address()});
  fixture::Program changed;
  changed.word(replacement);
  fixture::Program vector(16);
  vector.word(return_interrupt);
  auto storage = original.bytes();
  auto handler = vector.bytes();
  const std::array supervisor{supervisor_mode};
  const std::array abort{abort_mode};
  const std::array old_spans{
      armv5::CodeSpan{
          .address = original.address(), .bytes = original.bytes(), .processor_modes = supervisor},
      armv5::CodeSpan{
          .address = vector.address(), .bytes = vector.bytes(), .processor_modes = abort}};
  const std::array new_spans{armv5::CodeSpan{.address = changed.address(),
                                             .bytes = changed.bytes(),
                                             .processor_modes = supervisor},
                             old_spans[1]};
  const std::array entries{original.address(), vector.address()};
  const std::array variants{armv5::CodeVariant{.id = 0, .spans = old_spans, .entries = entries},
                            armv5::CodeVariant{.id = 1, .spans = new_spans, .entries = entries}};
  const std::array vectors{vector.address()};
  const std::array transitions{armv5::CodeTransition{
      .source_variant = 0, .destination_variant = 1, .address = vector.address()}};
  const armv5::CodeImage image{.identity = "authored-abort-code-transition",
                               .variants = variants,
                               .layouts = {},
                               .transitions = transitions,
                               .interrupt_vectors = vectors};
  const auto native = armv5::Core::compile(image);
  const std::array regions{armv5::Memory::Region{.address = original.address(),
                                                 .bytes = storage,
                                                 .readable = true,
                                                 .writable = true,
                                                 .executable = true},
                           armv5::Memory::Region{.address = vector.address(),
                                                 .bytes = handler,
                                                 .readable = true,
                                                 .writable = false,
                                                 .executable = true}};
  armv5::Core core({.regions = regions, .generation = 0});
  core.reset(original.address());
  (void)core.install(native, 0);
  auto registers = core.registers();
  registers.r[0] = original.address();
  registers.r[1] = replacement;
  core.set_registers(registers);
  const auto result = core.run(1);
  fixture::require(result.execution == armv5::ExecutionState::transfer &&
                       result.progress.instructions == 0 &&
                       core.registers().r[0] == original.address() &&
                       core.registers().r[14] == original.address() + 8 &&
                       core.registers().r[15] == vector.address() &&
                       core.registers().system.data_fault_status == 8 &&
                       core.registers().system.fault_address == original.address() + 4 &&
                       core.registers().spsr == registers.cpsr && storage == changed.bytes(),
                   "data abort entry precedes code-binding revocation after a partial store");
  (void)core.install(native, 1);
  (void)core.run(1);
  fixture::require(core.registers().cpsr == registers.cpsr &&
                       core.registers().r[15] == original.address() + 4,
                   "declared changed-code transition resumes the precise abort handler");
  auto no_transition = image;
  no_transition.transitions = {};
  const auto isolated = armv5::Core::compile(no_transition);
  std::ranges::copy(original.bytes(), storage.begin());
  core.reset(original.address());
  core.set_registers(registers);
  (void)core.install(isolated, 0);
  const auto failure = core.run(1);
  fixture::require(failure.fault.kind == armv5::Fault::Kind::changed_code &&
                       failure.fault.address == original.address() &&
                       core.registers().r[15] == vector.address() &&
                       core.registers().spsr == registers.cpsr,
                   "partial-store revocation keeps changed-code address and entered abort state");
}

enum class InterruptContinuation : std::uint8_t { declared, interrupted, shared, redirected };

void partitioned_interrupt_return(bool thumb,
                                  InterruptContinuation continuation,
                                  armv5::InterruptRequest request) {
  constexpr std::uint32_t entry = 0x1000;
  constexpr std::uint32_t handler_entry = 0x2000;
  constexpr std::uint32_t system_mode = 0x1f;
  constexpr std::uint32_t thumb_state = 1U << 5;
  constexpr std::uint32_t foreground = 1;
  constexpr std::uint32_t interrupt = 2;
  constexpr std::uint32_t result = 57;
  const auto resume_address = entry + (thumb ? 2U : 4U);
  const bool declared = continuation == InterruptContinuation::declared;
  const bool shared = continuation == InterruptContinuation::shared;
  const bool redirected = continuation == InterruptContinuation::redirected;
  const bool fast = request.kind == armv5::InterruptRequest::Kind::fiq;
  const auto vector_address = fast ? fiq_vector_address : irq_vector_address;
  fixture::Program program(entry);
  fixture::Program vector(vector_address);
  fixture::Program handler(handler_entry);
  if (thumb) {
    constexpr std::uint16_t movs_r0_57 = 0x2039;
    constexpr std::uint16_t movs_r1_1 = 0x2101;
    constexpr std::uint16_t branch_to_self = 0xe7fe;
    program.half(movs_r1_1);
    program.half(movs_r0_57);
    program.half(branch_to_self);
    program.half(branch_to_self);
  } else {
    program.word(fixture::data(13, false, 1, 0, true, 1));
    program.word(fixture::data(13, false, 0, 0, true, result));
    program.word(fixture::branch(program.pc(), {.address = program.pc()}));
  }
  vector.word(fixture::branch(vector_address, {.address = handler_entry}));
  handler.word(redirected ? return_exception : return_interrupt);
  constexpr std::array system_modes{system_mode};
  const std::array handler_modes{fast ? fiq_mode : irq_mode};
  const std::array foreground_spans{
      armv5::CodeSpan{.address = entry,
                      .bytes = program.bytes(),
                      .processor_modes = system_modes,
                      .instruction_set = thumb ? armv5::CodeSpan::InstructionSet::thumb
                                               : armv5::CodeSpan::InstructionSet::arm},
      armv5::CodeSpan{
          .address = vector_address, .bytes = vector.bytes(), .processor_modes = handler_modes}};
  // Interrupt returns can target identical shared code in both variants.
  const std::array handler_spans{
      armv5::CodeSpan{
          .address = handler_entry, .bytes = handler.bytes(), .processor_modes = handler_modes},
      armv5::CodeSpan{
          .address = vector_address, .bytes = vector.bytes(), .processor_modes = system_modes},
      foreground_spans.front()};
  const std::array foreground_entries{entry, resume_address};
  const std::array handler_entries{handler_entry, resume_address};
  const std::array variants{
      armv5::CodeVariant{.id = foreground,
                         .spans = foreground_spans,
                         .entries = std::span(foreground_entries).first(declared ? 2U : 1U)},
      armv5::CodeVariant{.id = interrupt,
                         .spans = std::span(handler_spans).first(shared ? 3U : 2U),
                         .entries = std::span(handler_entries).first(shared ? 2U : 1U)}};
  const std::array transitions{armv5::CodeTransition{.source_variant = foreground,
                                                     .destination_variant = interrupt,
                                                     .address = handler_entry},
                               armv5::CodeTransition{.source_variant = interrupt,
                                                     .destination_variant = foreground,
                                                     .address = resume_address}};
  const std::array vectors{vector_address};
  const auto image =
      armv5::Core::compile({.identity = "authored-interrupt-variant-return",
                            .variants = variants,
                            .layouts = {},
                            .transitions = std::span(transitions).first(declared ? 2U : 1U),
                            .interrupt_vectors = vectors});
  auto vector_ram = vector.bytes();
  auto program_ram = program.bytes();
  auto handler_ram = handler.bytes();
  const std::array regions{
      armv5::Memory::Region{.address = vector_address, .bytes = vector_ram, .executable = true},
      armv5::Memory::Region{.address = entry, .bytes = program_ram, .executable = true},
      armv5::Memory::Region{.address = handler_entry, .bytes = handler_ram, .executable = true}};
  armv5::Core core({.regions = regions});
  core.reset(entry);
  auto registers = core.registers();
  registers.cpsr = initial_system_status | (thumb ? thumb_state : 0U);
  core.set_registers(registers);
  (void)core.install(image, foreground);
  fixture::require(core.run(1).progress.instructions == 1 &&
                       core.registers().r[15] == resume_address && core.registers().r[1] == 1,
                   "The fixture did not execute the prefix before the interrupted instruction");
  const auto interrupted_status = core.registers().cpsr;
  core.interrupt(request);
  fixture::require(core.run(1).execution == armv5::ExecutionState::transfer &&
                       core.state().transition == transitions.front(),
                   "Interrupt vector did not transfer to its handler variant");
  (void)core.install(image, interrupt);
  if (redirected) {
    const auto returned = core.run(2);
    fixture::require(returned.execution == armv5::ExecutionState::fault &&
                         returned.progress.instructions == 1 &&
                         core.registers().r[15] == resume_address + 4 &&
                         core.registers().cpsr == interrupted_status,
                     "A modified interrupt destination reused the interrupted variant");
    return;
  }
  const auto saved = core.save();
  for (const auto budget : {1U, 2U}) {
    core.restore(saved);
    const auto returned = core.run(budget);
    fixture::require(
        returned.execution == armv5::ExecutionState::transfer &&
            returned.progress == armv5::Progress{.instructions = 1, .base_cycles = 3} &&
            core.state().transition == transitions.back() &&
            core.registers().r[15] == resume_address && core.registers().cpsr == interrupted_status,
        "Interrupt return did not select its original foreground variant after restoring CPSR");
  }
  (void)core.install(image, foreground);
  fixture::require(core.run(1).progress.instructions == 1 && core.registers().r[0] == result,
                   "Interrupted instruction did not resume in the restored state");
}

void expect_irq_return(armv5::Core &core,
                       std::uint64_t bound,
                       armv5::CodeTransition transition,
                       const char *message) {
  const auto returned = core.run(bound);
  fixture::require(returned.execution == armv5::ExecutionState::transfer &&
                       returned.progress == armv5::Progress{.instructions = 1, .base_cycles = 3} &&
                       core.state().transition == transition,
                   message);
}

auto nested_irq_handler() {
  constexpr std::uint32_t save_spsr = 0xe14f4000;            // MRS R4,SPSR.
  constexpr std::uint32_t save_lr = 0xe1a0500e;              // MOV R5,LR.
  constexpr std::uint32_t select_inner_handler = 0xe1a07008; // MOV R7,R8.
  constexpr std::uint32_t unmask_in_system = 0xe321f01f;     // MSR CPSR_c,#System.
  constexpr std::uint32_t mask_in_irq = 0xe321f092;          // MSR CPSR_c,#IRQ | I.
  constexpr std::uint32_t restore_spsr = 0xe16ff004;         // MSR SPSR_fsxc,R4.
  constexpr std::uint32_t restore_lr = 0xe1a0e005;           // MOV LR,R5.
  fixture::Program save;
  save.word(save_spsr);
  save.word(save_lr);
  save.word(select_inner_handler);
  save.word(unmask_in_system);
  fixture::Program mask;
  mask.word(mask_in_irq);
  fixture::Program restore;
  restore.word(restore_spsr);
  restore.word(restore_lr);
  restore.word(return_interrupt);
  return std::array{save.bytes(), mask.bytes(), restore.bytes()};
}

void nested_irq_variant_return() {
  constexpr std::uint32_t foreground = 1;
  constexpr std::uint32_t outer = 2;
  constexpr std::uint32_t inner = 3;
  constexpr std::uint32_t foreground_entry = 0x1000;
  constexpr std::uint32_t outer_entry = 0x2000;
  constexpr std::uint32_t inner_entry = 0x3000;
  constexpr std::uint32_t outer_resume = 0x2010;
  constexpr std::uint32_t outer_epilogue = 0x2014;
  constexpr std::uint32_t result = 57;
  constexpr std::uint32_t branch_to_handler = 0xe12fff17; // BX R7.
  constexpr std::array system_modes{fixture::system_mode};
  constexpr std::array irq_modes{irq_mode};
  fixture::Program vector(irq_vector_address);
  vector.word(branch_to_handler);
  fixture::Program program(foreground_entry);
  program.word(fixture::data(13, false, 0, 0, true, result));
  program.word(fixture::branch(program.pc(), {.address = program.pc()}));
  fixture::Program nested(inner_entry);
  nested.word(return_interrupt);
  auto vector_ram = vector.bytes();
  auto program_ram = program.bytes();
  auto [prologue_ram, resume_ram, epilogue_ram] = nested_irq_handler();
  auto nested_ram = nested.bytes();
  const std::array regions{
      armv5::Memory::Region{.address = vector.address(), .bytes = vector_ram, .executable = true},
      armv5::Memory::Region{.address = program.address(), .bytes = program_ram, .executable = true},
      armv5::Memory::Region{.address = outer_entry, .bytes = prologue_ram, .executable = true},
      armv5::Memory::Region{.address = outer_resume, .bytes = resume_ram, .executable = true},
      armv5::Memory::Region{.address = outer_epilogue, .bytes = epilogue_ram, .executable = true},
      armv5::Memory::Region{.address = nested.address(), .bytes = nested_ram, .executable = true}};
  const armv5::CodeSpan vector_span{
      .address = vector.address(), .bytes = vector_ram, .processor_modes = irq_modes};
  const armv5::CodeSpan outer_resume_span{
      .address = outer_resume, .bytes = resume_ram, .processor_modes = system_modes};
  const std::array foreground_spans{vector_span,
                                    armv5::CodeSpan{.address = program.address(),
                                                    .bytes = program_ram,
                                                    .processor_modes = system_modes}};
  const std::array outer_spans{
      vector_span,
      armv5::CodeSpan{.address = outer_entry, .bytes = prologue_ram, .processor_modes = irq_modes},
      outer_resume_span,
      armv5::CodeSpan{
          .address = outer_epilogue, .bytes = epilogue_ram, .processor_modes = irq_modes}};
  const std::array inner_spans{armv5::CodeSpan{.address = nested.address(),
                                               .bytes = nested_ram,
                                               .processor_modes = irq_modes},
                               outer_resume_span};
  constexpr std::array foreground_entries{foreground_entry};
  constexpr std::array outer_entries{outer_entry};
  constexpr std::array inner_entries{inner_entry, outer_resume};
  const std::array variants{
      armv5::CodeVariant{
          .id = foreground, .spans = foreground_spans, .entries = foreground_entries},
      armv5::CodeVariant{.id = outer, .spans = outer_spans, .entries = outer_entries},
      armv5::CodeVariant{.id = inner, .spans = inner_spans, .entries = inner_entries}};
  constexpr std::array transitions{
      armv5::CodeTransition{
          .source_variant = foreground, .destination_variant = outer, .address = outer_entry},
      armv5::CodeTransition{
          .source_variant = outer, .destination_variant = inner, .address = inner_entry}};
  constexpr std::array vectors{irq_vector_address};
  const auto image = armv5::Core::compile({.identity = "authored-nested-irq-variants",
                                           .variants = variants,
                                           .layouts = {},
                                           .transitions = transitions,
                                           .interrupt_vectors = vectors});
  armv5::Core core({.regions = regions});
  core.reset(foreground_entry);
  auto registers = core.registers();
  registers.cpsr = initial_system_status;
  registers.r[7] = outer_entry;
  registers.r[8] = inner_entry;
  core.set_registers(registers);
  (void)core.install(image, foreground);
  core.interrupt(irq);
  fixture::require(core.run(1).execution == armv5::ExecutionState::transfer &&
                       core.state().transition == transitions[0],
                   "Outer IRQ did not enter its handler variant");
  (void)core.install(image, outer);
  fixture::require(core.run(4).progress.instructions == 4 && core.interrupt_ready(irq) &&
                       core.registers().r[15] == outer_resume,
                   "Outer IRQ did not save its state and unmask IRQ");
  core.interrupt(irq);
  fixture::require(core.run(1).execution == armv5::ExecutionState::transfer &&
                       core.state().transition == transitions[1],
                   "Nested IRQ did not enter its handler variant");
  (void)core.install(image, inner);
  const auto snapshot = core.save();
  for (const auto bound : {1U, 2U}) {
    core.restore(snapshot);
    (void)core.install(image, inner);
    expect_irq_return(
        core,
        bound,
        {.source_variant = inner, .destination_variant = outer, .address = outer_resume},
        "Nested IRQ did not resume the outer handler");
    (void)core.install(image, outer);
    fixture::require(core.run(3).progress.instructions == 3 &&
                         core.registers().spsr == initial_system_status,
                     "Outer IRQ did not restore its saved SPSR");
    expect_irq_return(
        core,
        bound,
        {.source_variant = outer, .destination_variant = foreground, .address = foreground_entry},
        "Outer IRQ lost its continuation after the nested IRQ returned");
    (void)core.install(image, foreground);
    fixture::require(core.run(1).progress.instructions == 1 && core.registers().r[0] == result,
                     "The original instruction did not run after nested IRQ returns");
  }
}

struct OwnerHorizon {
  std::uint32_t status_write;
  armv5::InterruptLines lines;
  bool opens_line;
};

void owner_interrupt_horizon(OwnerHorizon expected) {
  constexpr std::uint32_t flag_z = 0x40000000;
  fixture::Program program;
  program.word(fixture::data(4, false, 0, 0, true, 1));
  program.word(expected.status_write);
  const auto next = program.pc();
  program.word(fixture::data(4, false, 0, 0, true, 7));
  fixture::Machine machine(program);
  machine.prepare();
  auto &core = *machine.core;
  auto registers = core.registers();
  registers.cpsr |= flag_z;
  core.set_registers(registers);
  fixture::require(core.run_until(1, expected.lines).progress ==
                       armv5::Progress{.instructions = 1, .base_cycles = 1},
                   "Owner deadline must precede the mask write");
  const auto before = core.save();
  const auto retired = expected.opens_line ? 1U : 2U;
  const auto reference = core.run(retired);
  const auto deadline = 1 + reference.progress.base_cycles + (expected.opens_line ? 4U : 0U);
  core.restore(before);
  const auto result = core.run_until(deadline, expected.lines);
  const auto ended = core.state();
  fixture::require(result.execution == armv5::ExecutionState::ready &&
                       result.progress == reference.progress &&
                       result.progress.instructions == retired &&
                       ended.registers.r[0] == (expected.opens_line ? 1U : 8U) &&
                       ended.registers.r[15] == (expected.opens_line ? next : program.pc()),
                   "Asserted IRQ or FIQ must stop at its own architectural mask change");
  core.restore(before);
  (void)core.run_until(deadline, expected.lines);
  fixture::require(core.state() == ended, "Owner horizon changed when resuming its exact snapshot");
  if (expected.opens_line) {
    fixture::require(core.run_until(deadline, expected.lines).progress == armv5::Progress{} &&
                         core.state() == ended,
                     "An eligible owner line must keep the next instruction pending");
  }
}

void owner_horizon_thumb_return() {
  constexpr std::uint32_t thumb_pc = 0x1100;
  constexpr std::uint32_t irq_eligible_thumb_system = 0x7f;
  constexpr std::uint16_t thumb_add = 0x3007;
  fixture::Program caller;
  caller.word(return_exception);
  fixture::Program thumb(thumb_pc);
  thumb.half(thumb_add); // ADD R0,#7.
  fixture::Modes machine({{.program = caller, .modes = {supervisor_mode}},
                          {.program = thumb,
                           .modes = {fixture::system_mode},
                           .instruction_set = armv5::CodeSpan::InstructionSet::thumb}});
  auto &core = *machine.core;
  auto registers = core.registers();
  registers.r[14] = thumb_pc;
  registers.spsr = irq_eligible_thumb_system;
  core.set_registers(registers);
  const auto initial = core.save();
  const auto reference = core.run(1);
  const auto returned = core.state();
  fixture::require(reference.progress.instructions == 1 && returned.registers.r[15] == thumb_pc &&
                       returned.registers.cpsr == irq_eligible_thumb_system,
                   "Owned ARM exception return enters its authored Thumb mode");
  core.restore(initial);
  const auto stopped = core.run_until(12, {.irq = true, .fiq = true});
  fixture::require(
      stopped.progress == reference.progress && core.state() == returned &&
          core.interrupt_ready(irq) && !core.interrupt_ready(fiq),
      "Delivery boundary must follow ARM exception return before the Thumb instruction");
  fixture::require(core.run(1).progress.instructions == 1 && core.registers().r[0] == 7,
                   "The pending Thumb instruction remains executable");
}

}

void interrupts() {
  constexpr std::uint32_t unmask_irq = 0xe321f053;
  constexpr std::uint32_t unmask_fiq = 0xe321f093;
  constexpr std::uint32_t false_unmask_irq = 0x1321f053;
  for (const auto input :
       {OwnerHorizon{.status_write = unmask_irq, .lines = {.irq = true}, .opens_line = true},
        OwnerHorizon{.status_write = unmask_fiq, .lines = {.fiq = true}, .opens_line = true},
        OwnerHorizon{.status_write = unmask_irq, .lines = {.fiq = true}, .opens_line = false},
        OwnerHorizon{
            .status_write = false_unmask_irq, .lines = {.irq = true}, .opens_line = false}}) {
    owner_interrupt_horizon(input);
  }
  owner_horizon_thumb_return();
  asynchronous_entry();
  synchronous_entry();
  data_aborts();
  abort_after_code_write();
  nested_irq_variant_return();
  for (const auto request : {irq, fiq}) {
    for (const auto target : {InterruptContinuation::declared,
                              InterruptContinuation::interrupted,
                              InterruptContinuation::shared,
                              InterruptContinuation::redirected}) {
      partitioned_interrupt_return(false, target, request);
      partitioned_interrupt_return(true, target, request);
    }
  }
}
