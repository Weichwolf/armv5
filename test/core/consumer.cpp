// SPDX-License-Identifier: GPL-3.0-only
#include "consumer.hpp"

#include "armv5/core.hpp"
#include "armv5/memory.hpp"
#include "support/isa.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <llvm/Bitcode/BitcodeReader.h>
#include <llvm/ExecutionEngine/Orc/IRCompileLayer.h>
#include <llvm/ExecutionEngine/Orc/LLJIT.h>
#include <llvm/ExecutionEngine/Orc/ThreadSafeModule.h>
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/Support/Casting.h>
#include <llvm/Support/Error.h>
#include <llvm/Support/MemoryBufferRef.h>
#include <llvm/Support/TargetSelect.h>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
template <class Value> Value checked(llvm::Expected<Value> result) {
  if (!result) { throw std::runtime_error(llvm::toString(result.takeError())); }
  return std::move(*result);
}

std::shared_ptr<llvm::orc::LLJIT> consumer_engine() {
  fixture::require(!llvm::InitializeNativeTarget() && !llvm::InitializeNativeTargetAsmPrinter(),
                   "consumer LLVM initialization");
  return checked(llvm::orc::LLJITBuilder().create());
}

struct UnitBuilder {
  std::shared_ptr<llvm::orc::LLJIT> engine{consumer_engine()};
  std::vector<std::string> names;
  std::vector<armv5::NativeSymbols::Symbol> symbols;

  static void emit(void *owner, std::string_view name, std::span<const std::byte> bitcode) {
    auto &self = *static_cast<UnitBuilder *>(owner);
    llvm::LLVMContext context;
    const llvm::StringRef bytes(reinterpret_cast<const char *>(bitcode.data()), bitcode.size());
    auto module =
        checked(llvm::parseBitcodeFile(llvm::MemoryBufferRef(bytes, "consumer-unit"), context));
    fixture::require(std::ranges::count_if(*module,
                                           [](const llvm::Function &function) {
                                             return !function.isDeclaration() &&
                                                    !function.hasLocalLinkage();
                                           }) == 1 &&
                         module->getFunction(name) != nullptr,
                     "one native export per emitted unit");
    module->setDataLayout(self.engine->getDataLayout());
    auto &compiler = self.engine->getIRCompileLayer().getCompiler();
    if (auto error = self.engine->addObjectFile(checked(compiler(*module)))) {
      throw std::runtime_error(llvm::toString(std::move(error)));
    }
    self.names.emplace_back(name);
  }

  static armv5::NativeSymbols finish(void *owner, std::span<const std::string> exports) {
    auto &self = *static_cast<UnitBuilder *>(owner);
    fixture::require(exports.size() == 2 && std::ranges::equal(exports, self.names),
                     "native binding receives both emitted exports in order");
    for (const auto &name : exports) {
      const auto address = checked(self.engine->lookup(name));
      self.symbols.push_back(
          {.name = name, .address = static_cast<std::uintptr_t>(address.getValue())});
    }
    return {.symbols = self.symbols, .lifetime = std::move(self.engine), .report = {}};
  }
};

struct ReusedUnits {
  std::vector<armv5::NativeSymbols::Symbol> cached;
  std::shared_ptr<const void> lifetime;
  std::vector<std::string> names;

  static bool reuse(void *owner, std::string_view name) {
    auto &self = *static_cast<ReusedUnits *>(owner);
    if (!std::ranges::contains(self.cached, name, &armv5::NativeSymbols::Symbol::name)) {
      return false;
    }
    self.names.emplace_back(name);
    return true;
  }

  static void
  emit(void * /*owner*/, std::string_view /*name*/, std::span<const std::byte> /*bitcode*/) {
    throw std::runtime_error("A reused unit was lowered again");
  }

  static armv5::NativeSymbols finish(void *owner, std::span<const std::string> exports) {
    auto &self = *static_cast<ReusedUnits *>(owner);
    fixture::require(exports.size() == 2 && std::ranges::equal(exports, self.names),
                     "Reused exports must bind in preparation order");
    return {.symbols = self.cached, .lifetime = self.lifetime, .report = {}};
  }
};

void two_arm_units() {
  fixture::Program code;
  code.word(fixture::data(4, false, 0, 0, true, 1));
  code.word(fixture::branch(code.pc(), {.address = code.address()}));
  fixture::Machine machine(code);
  const auto image = machine.image(false);
  const armv5::CompileOptions options{.callbacks = {}, .arm_unit_bytes = 4};
  UnitBuilder builder;
  auto engine = builder.engine;
  const auto first = armv5::Core::compile(
      image,
      options,
      {.owner = &builder, .emit = UnitBuilder::emit, .finish = UnitBuilder::finish});
  ReusedUnits cached{.cached = builder.symbols, .lifetime = std::move(engine), .names = {}};
  const auto second = armv5::Core::compile(image,
                                           options,
                                           {.owner = &cached,
                                            .emit = ReusedUnits::emit,
                                            .finish = ReusedUnits::finish,
                                            .reuse = ReusedUnits::reuse});
  for (const auto *native : {&first, &second}) {
    machine.core->reset(code.address());
    (void)machine.core->install(*native, 0);
    fixture::require(machine.run(7).progress ==
                             armv5::Progress{.instructions = 7, .base_cycles = 13} &&
                         machine.core->registers().r[0] == 4,
                     "streamed unit selection changed at reuse");
  }
}

void partitioned_binding() {
  constexpr std::uint32_t arm_entry = 0x1000;
  constexpr std::uint32_t thumb_entry = 0x2000;
  constexpr std::uint32_t thumb_bit = 0x20;
  constexpr std::uint32_t bx_r1 = 0xe12fff11;
  constexpr std::uint16_t value = 42;
  constexpr std::uint16_t mov_r0_immediate = 0x2000 | value;
  constexpr std::uint16_t thumb_loop = 0xe7fe;
  fixture::Program arm(arm_entry);
  fixture::Program thumb(thumb_entry);
  arm.word(bx_r1);
  thumb.half(mov_r0_immediate);
  thumb.half(thumb_loop);
  auto arm_bytes = arm.bytes();
  auto thumb_bytes = thumb.bytes();
  const std::array arm_code{
      armv5::CodeSpan{.address = arm_entry, .bytes = arm_bytes, .processor_modes = {}}};
  const std::array thumb_code{
      armv5::CodeSpan{.address = thumb_entry,
                      .bytes = thumb_bytes,
                      .processor_modes = {},
                      .instruction_set = armv5::CodeSpan::InstructionSet::thumb}};
  const std::array arm_entries{arm_entry};
  const std::array thumb_entries{thumb_entry};
  const std::array variants{
      armv5::CodeVariant{.spans = arm_code, .entries = arm_entries},
      armv5::CodeVariant{.id = 1, .spans = thumb_code, .entries = thumb_entries}};
  const std::array transitions{
      armv5::CodeTransition{.destination_variant = 1, .address = thumb_entry}};
  const armv5::CodeImage image{.identity = "partitioned-arm-thumb",
                               .variants = variants,
                               .layouts = {},
                               .transitions = transitions,
                               .interrupt_vectors = {}};
  UnitBuilder builder;
  auto engine = builder.engine;
  const auto native = armv5::Core::compile(
      image, {}, {.owner = &builder, .emit = UnitBuilder::emit, .finish = UnitBuilder::finish});
  ReusedUnits cache{.cached = builder.symbols, .lifetime = std::move(engine), .names = {}};
  const auto reused = armv5::Core::compile(image,
                                           {},
                                           {.owner = &cache,
                                            .emit = ReusedUnits::emit,
                                            .finish = ReusedUnits::finish,
                                            .reuse = ReusedUnits::reuse});
  const std::array regions{
      armv5::Memory::Region{.address = arm_entry, .bytes = arm_bytes, .executable = true},
      armv5::Memory::Region{.address = thumb_entry, .bytes = thumb_bytes, .executable = true}};
  for (const auto budget : {1U, 2U}) {
    const auto &prepared = budget == 1 ? native : reused;
    armv5::Core core({.regions = regions});
    core.reset(arm_entry);
    auto registers = core.registers();
    registers.r[1] = thumb_entry | 1;
    core.set_registers(registers);
    (void)core.install(prepared, 0);
    const auto branch = core.run(budget);
    fixture::require(branch.execution == armv5::ExecutionState::transfer &&
                         branch.progress.instructions == 1 &&
                         core.state().transition == transitions.front() &&
                         (core.registers().cpsr & thumb_bit) != 0,
                     "partitioned ARM unit transfers to the declared Thumb unit");
    (void)core.install(prepared, 1);
    const auto move = core.run(1);
    fixture::require(move.execution == armv5::ExecutionState::ready &&
                         core.registers().r[0] == value &&
                         core.registers().r[15] == thumb_entry + 2,
                     "partitioned Thumb unit remains executable after consumer handoff");
  }
}

void cached_binding(bool thumb) {
  fixture::Program program;
  if (thumb) {
    constexpr std::uint16_t load = 0x6802;
    constexpr std::uint16_t loop = 0xe7fe;
    program.half(load);
    program.half(loop);
  } else {
    program.word(fixture::transfer(true, false, 2, 0, 0));
    program.word(fixture::branch(program.pc(), {.address = program.pc()}));
  }
  fixture::Machine machine(program);
  const armv5::CompileOptions options{
      .instruction_set = thumb ? armv5::CompileOptions::InstructionSet::thumb
                               : armv5::CompileOptions::InstructionSet::arm,
      .callbacks = {{.role = armv5::CallbackBinding::Role::read, .symbol = "consumer_read"}}};
  constexpr std::uint32_t interrupt_mode = 0x12;
  constexpr std::array processor_modes{armv5::CompileOptions::supervisor_mode, interrupt_mode};
  machine.spans.front().processor_modes = processor_modes;
  const auto declarations = machine.image();
  const auto lowered = armv5::Core::lower(declarations, options);
  const auto cached = armv5::Core::load(declarations, options, lowered.artifact());
  auto engine = consumer_engine();
  auto context = std::make_unique<llvm::LLVMContext>();
  const auto bytes = cached.bitcode();
  auto module = checked(llvm::parseBitcodeFile(
      llvm::MemoryBufferRef(
          llvm::StringRef(reinterpret_cast<const char *>(bytes.data()), bytes.size()),
          "consumer-cache"),
      *context));
  module->setDataLayout(engine->getDataLayout());
  constexpr unsigned prefix_bits = 64;
  for (const auto &name : cached.exports()) {
    const auto *function = module->getFunction(name);
    fixture::require(function != nullptr && function->hasPrefixData(),
                     "cached native unit lacks readable entry prefix");
    const auto *prefix = llvm::dyn_cast<llvm::ConstantInt>(function->getPrefixData());
    fixture::require(prefix != nullptr && prefix->getBitWidth() == prefix_bits && prefix->isZero(),
                     "cached native entry prefix differs");
  }
  auto *callback = module->getFunction("consumer_read");
  fixture::require(callback != nullptr, "callback binding absent from semantic image");
  llvm::IRBuilder<> ir(llvm::BasicBlock::Create(*context, "linked.callback", callback));
  constexpr std::uint32_t output = 0x12345678;
  ir.CreateStore(ir.getInt32(output), callback->getArg(3));
  ir.CreateRet(ir.getTrue());
  if (auto error =
          engine->addIRModule(llvm::orc::ThreadSafeModule(std::move(module), std::move(context)))) {
    throw std::runtime_error(llvm::toString(std::move(error)));
  }
  std::vector<armv5::NativeSymbols::Symbol> symbols;
  for (const auto &name : cached.exports()) {
    const auto address = checked(engine->lookup(name));
    symbols.push_back({.name = name, .address = static_cast<std::uintptr_t>(address.getValue())});
  }
  const auto native =
      armv5::Core::bind(cached, {.symbols = symbols, .lifetime = engine, .report = {}});
  (void)machine.core->install(native, 0);
  engine.reset();
  auto registers = machine.core->registers();
  constexpr std::uint32_t unmapped = 0xf0000000;
  constexpr std::uint32_t thumb_bit = 0x20;
  registers.cpsr |= thumb ? thumb_bit : 0;
  registers.r[0] = unmapped;
  machine.registers(registers);
  (void)machine.run(1);
  fixture::require(cached.exports().size() == processor_modes.size(),
                   "cached per-mode native units");
  registers.cpsr = interrupt_mode | (thumb ? thumb_bit : 0);
  registers.r[2] = 0;
  machine.registers(registers);
  (void)machine.run(1);
  fixture::require(machine.core->registers().r[2] == output &&
                       machine.core->registers().cpsr == registers.cpsr,
                   "consumer-linked IR callback or bound native lifetime");
}

void predicate_control_flow() {
  for (const bool conditional : {false, true}) {
    constexpr unsigned always = 14;
    constexpr unsigned equal = 0;
    fixture::Program program;
    program.word(fixture::data(13, false, 0, 0, true, 7, conditional ? equal : always));
    program.word(fixture::branch(program.pc(), {.address = program.pc()}));
    fixture::Machine machine(program);
    const auto semantic = armv5::Core::lower(machine.image());
    llvm::LLVMContext context;
    const auto bytes = semantic.bitcode();
    const llvm::StringRef bitcode(reinterpret_cast<const char *>(bytes.data()), bytes.size());
    const auto module =
        checked(llvm::parseBitcodeFile(llvm::MemoryBufferRef(bitcode, "predicate"), context));
    const auto *entry = module->getFunction(semantic.exports().front());
    fixture::require(entry != nullptr, "missing predicate fixture export");
    const bool merges_predicate = std::ranges::any_of(*entry, [](const llvm::BasicBlock &block) {
      return block.getName().starts_with("predication");
    });
    fixture::require(merges_predicate == conditional, "only a real predicate creates a merge");
  }
}

void shared_indirect_targets() {
  constexpr unsigned targets = 64;
  fixture::Program program;
  for (unsigned i = 0; i < targets; ++i) {
    program.word(fixture::transfer(true, false, 15, 1, 0)); // LDR PC, [R1]
  }
  fixture::Machine machine(program);
  const auto image = machine.image(false);
  using Mapping = armv5::Registers::System::Mapping;
  machine.variants.front().mapping =
      Mapping{.control = Mapping::reset_control | 1, .translation_table = 0x4000, .domains = 3};
  const auto semantic = armv5::Core::lower(image);
  llvm::LLVMContext context;
  const auto bytes = semantic.bitcode();
  const llvm::StringRef bitcode(reinterpret_cast<const char *>(bytes.data()), bytes.size());
  const auto module =
      checked(llvm::parseBitcodeFile(llvm::MemoryBufferRef(bitcode, "targets"), context));
  for (const auto &name : semantic.exports()) {
    const auto *function = module->getFunction(name);
    fixture::require(function != nullptr, "missing exported transfer fixture");
    const auto dispatches = std::ranges::count_if(*function, [](const llvm::BasicBlock &block) {
      const auto *jump = llvm::dyn_cast<llvm::SwitchInst>(block.getTerminator());
      return jump != nullptr && jump->getNumCases() >= targets;
    });
    // One entry switch and at most one per indirect transfer outcome.
    fixture::require(dispatches >= 2 && dispatches <= 4,
                     "indirect sites duplicate a unit-wide target table");
  }
}

} // namespace

void consumer_binding() {
  cached_binding(false);
  cached_binding(true);
  partitioned_binding();
  two_arm_units();
  predicate_control_flow();
  shared_indirect_targets();
}
