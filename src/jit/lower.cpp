// SPDX-License-Identifier: GPL-3.0-only
#include "lower.hpp"

#include "armv5/core.hpp"
#include "decode.hpp"
#include "image.hpp"
#include "runtime.hpp"
#include "system.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <llvm/ADT/SmallVector.h>
#include <llvm/BinaryFormat/Dwarf.h>
#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/IR/Attributes.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DIBuilder.h>
#include <llvm/IR/DebugInfoMetadata.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/GlobalValue.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/MDBuilder.h>
#include <llvm/IR/Metadata.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Support/Casting.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/TargetParser/Host.h>
#include <map>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace armv5::detail {
namespace {
std::uint32_t word_at(const Span &span, std::size_t offset, bool big_endian) {
  std::uint32_t result = 0;
  for (unsigned index = 0; index < 4; ++index) {
    result |= std::to_integer<std::uint32_t>(span.bytes[offset + index])
              << ((big_endian ? 3 - index : index) * 8);
  }
  return result;
}

bool classify_alu(const Image &image, std::string_view name, Instruction &result) {
  const auto pc = result.pc;
  const auto word = result.word;
  constexpr std::array alu_names{"AND",
                                 "EOR",
                                 "SUB",
                                 "RSB",
                                 "ADD",
                                 "ADC",
                                 "SBC",
                                 "RSC",
                                 "TST",
                                 "TEQ",
                                 "CMP",
                                 "CMN",
                                 "ORR",
                                 "MOV",
                                 "BIC",
                                 "MVN"};
  const auto destination = (word >> 12) & 15;
  if (std::ranges::find(alu_names, name) == alu_names.end()) { return false; }
  const auto opcode = (word >> opcode_shift) & 15;
  const bool test = opcode >= 8 && opcode <= 11;
  const bool register_shift = (word & 0x02000000) == 0 && (word & 0x10) != 0;
  if (register_shift && (destination == 15 || ((word >> 16) & 15) == 15 || (word & 15) == 15 ||
                         ((word >> 8) & 15) == 15)) {
    refuse(image.identity, pc, "unpredictable PC in register-controlled shift");
  }
  if (test && destination != 0) {
    refuse(image.identity, pc, "unpredictable test destination field");
  }
  if ((opcode == 13 || opcode == 15) && ((word >> 16) & 15) != 0) {
    refuse(image.identity, pc, "unpredictable move source field");
  }
  result.terminates = !test && destination == 15;
  result.cycles += unsigned(register_shift) + (result.terminates ? 2 : 0);
  return true;
}

bool classify_memory(const Image &image, std::string_view name, Instruction &result) {
  const auto pc = result.pc;
  const auto word = result.word;
  const auto destination = (word >> 12) & 15;
  if (name == "LDR" || name == "STR" || name == "LDRB" || name == "STRB") {
    result.operation = Operation::single;
    result.terminates = (word & 0x00100000) != 0 && destination == 15;
    if (destination == 15 && (word & 0x00400000) != 0) {
      refuse(image.identity, pc, "unpredictable byte transfer PC");
    }
    result.cycles = result.terminates ? 5 : 1;
    return true;
  }
  if (name == "LDRH" || name == "STRH" || name == "LDRSB" || name == "LDRSH" || name == "LDRD" ||
      name == "STRD") {
    result.operation = Operation::extra;
    if (destination == 15) { refuse(image.identity, pc, "unpredictable extra transfer PC"); }
    const bool pair = name == "LDRD" || name == "STRD";
    if (pair && ((destination & 1) != 0 || destination >= 14)) {
      refuse(image.identity, pc, "unpredictable doubleword register pair");
    }
    result.cycles = pair ? 2 : 1;
    return true;
  }
  return false;
}

bool classify_multiple(const Image &image, std::string_view name, Instruction &result) {
  const auto pc = result.pc;
  const auto word = result.word;
  if (name == "LDM" || name == "STM") {
    result.operation = Operation::multiple;
    constexpr std::uint32_t register_list = 0xffff;
    const auto count = std::popcount(word & register_list);
    if (count == 0 || ((word >> 16) & 15) == 15) {
      refuse(image.identity, pc, "unpredictable multiple transfer register list/base");
    }

    result.terminates = name == "LDM" && (word & 0x8000) != 0;
    result.cycles = result.terminates ? unsigned(count + 4) : unsigned(std::max(count, 2));
    return true;
  }
  return false;
}

bool classify_multiply(const Image &image, std::string_view name, Instruction &result) {
  const auto word = result.word;
  const auto pc = result.pc;
  if (name == "MUL" || name == "MLA") {
    const auto destination = (word >> 16) & 15;
    const auto accumulator = (word >> 12) & 15;
    if (destination == 15 || ((word >> 8) & 15) == 15 || (word & 15) == 15 ||
        (name == "MLA" ? accumulator == 15 : accumulator != 0)) {
      refuse(image.identity, pc, "unpredictable multiply register/accumulator field");
    }
    result.operation = Operation::multiply;
    result.cycles = (word & 0x00100000) != 0 ? 4 : 2;
    return true;
  }
  constexpr std::array long_names{"UMULL", "UMLAL", "SMULL", "SMLAL"};
  constexpr std::array dsp_names{"SMULxy", "SMLAxy", "SMLALxy", "SMULWy", "SMLAWy"};
  const bool wide = std::ranges::find(long_names, name) != long_names.end();
  const bool dsp = std::ranges::find(dsp_names, name) != dsp_names.end();
  if (!wide && !dsp) { return false; }
  const auto destination = (word >> 16) & 15;
  const auto accumulator = (word >> 12) & 15;
  const bool pair = wide || name == "SMLALxy";
  if (destination == 15 || ((word >> 8) & 15) == 15 || (word & 15) == 15 || accumulator == 15 ||
      (pair && destination == accumulator)) {
    refuse(image.identity, pc, "unpredictable long/DSP multiply register pair/PC");
  }
  result.operation = wide ? Operation::long_multiply : Operation::dsp_multiply;
  result.cycles = pair ? 2 : 1;
  if (wide) { result.cycles = (word & 0x00100000) != 0 ? 5 : 3; }
  return true;
}

bool classify_dsp(const Image &image, std::string_view name, Instruction &result) {
  constexpr std::array names{"QADD", "QSUB", "QDADD", "QDSUB"};
  const auto word = result.word;
  if (name == "CLZ") {
    if (((word >> 12) & 15) == 15 || (word & 15) == 15) {
      refuse(image.identity, result.pc, "unpredictable CLZ PC");
    }
    result.operation = Operation::count_leading;
    return true;
  }
  if (std::ranges::find(names, name) == names.end()) { return false; }
  if (((word >> 12) & 15) == 15 || ((word >> 16) & 15) == 15 || (word & 15) == 15) {
    refuse(image.identity, result.pc, "unpredictable saturating arithmetic PC");
  }
  result.operation = Operation::saturating;
  return true;
}

bool classify_exchange(const Image &image, std::string_view name, Instruction &result) {
  constexpr std::array names{"BX", "BXJ", "BLX register"};
  if (std::ranges::find(names, name) == names.end()) { return false; }
  const auto word = result.word;
  if (name == "BLX register" && (word & 15) == 15) {
    refuse(image.identity, result.pc, "unpredictable BLX PC operand");
  }
  result.operation = Operation::exchange;
  constexpr std::uint32_t bxj_to_bx = 0x30;
  if (name == "BXJ") { result.word ^= bxj_to_bx; } // Permanently disabled Jazelle: normalize to BX.
  result.cycles = 3;
  result.terminates = true;
  return true;
}

bool privileged_system(const Instruction &instruction) {
  const bool reading = instruction.operation == Operation::system_read;
  const auto number = (instruction.word >> 16) & 15;
  const bool user_jazelle =
      jazelle_transfer(instruction.word) && (number == 2 || (number == 0 && reading));
  return !user_jazelle && (reading || instruction.operation == Operation::system_write);
}

bool classify_system(std::string_view name, Instruction &result) {
  constexpr std::array names{
      "MRC", "MCR", "MRC2", "MCR2", "CDP", "CDP2", "LDC", "LDC2", "STC", "STC2", "MRRC", "MCRR"};
  if (std::ranges::find(names, name) == names.end()) { return false; }
  const auto word = result.word;
  const auto coprocessor = (word >> 8) & 15;
  result.operation = Operation::undefined;
  result.cycles = 3;
  result.terminates = true;
  if ((coprocessor >= 14) && (name == "MRC" || name == "MCR")) {
    result.operation = name == "MRC" ? Operation::system_read : Operation::system_write;
    result.terminates = name == "MCR";
    result.cycles = name == "MRC" && ((word >> 12) & 15) == 15 ? 4 : 1;
  }
  return true;
}

} // namespace

Instruction classify_arm(const Image &image, std::uint32_t pc, std::uint32_t word) {
  constexpr std::uint32_t undefined_mask = 0x0ff000f0;
  constexpr std::uint32_t undefined_value = 0x07f000f0;
  if ((word >> condition_shift) != 15 && (word & undefined_mask) == undefined_value) {
    return {
        .pc = pc, .word = word, .operation = Operation::undefined, .cycles = 3, .terminates = true};
  }
  std::string_view name;
  try {
    name = decode_arm(word);
  } catch (const std::runtime_error &error) { refuse(image.identity, pc, error.what()); }
  Instruction result{
      .pc = pc, .word = word, .operation = Operation::alu, .cycles = 1, .terminates = false};
  if (classify_alu(image, name, result) || classify_memory(image, name, result) ||
      classify_multiple(image, name, result) || classify_multiply(image, name, result) ||
      classify_dsp(image, name, result) || classify_exchange(image, name, result) ||
      classify_system(name, result)) {
    return result;
  }
  if (name == "B" || name == "BL" || name == "BLX immediate") {
    result.operation = Operation::branch;
    const auto displaced = (word & instruction_offset_mask) << 2;
    result.target = pc + 8 + ((displaced ^ 0x02000000) - 0x02000000);
    result.link = name != "B";
    result.exchange = name == "BLX immediate";
    constexpr unsigned branch_h_shift = 24;
    if (result.exchange) { result.target |= ((word >> branch_h_shift) & 1) * 2 | 1; }
    result.cycles = 3;
    result.terminates = true;
    return result;
  }
  if (name == "MRS") {
    result.operation = Operation::mrs;
    result.cycles = 2;
    return result;
  }
  if (name == "MSR") {
    result.operation = Operation::msr;
    constexpr std::uint32_t non_flag_fields = 0x00070000;
    result.cycles = (word & non_flag_fields) != 0 ? 3 : 1;
    constexpr std::uint32_t saved_control_mask = 0x00410000;
    result.terminates = (word & saved_control_mask) == 0x00010000;
    return result;
  }
  if (name == "PLD") {
    result.operation = Operation::preload;
    return result;
  }
  if (name == "SWP" || name == "SWPB") {
    result.operation = Operation::swap;
    result.cycles = 2;
    return result;
  }
  if (name == "SWI" || name == "BKPT") {
    result.operation = name == "SWI" ? Operation::software_interrupt : Operation::breakpoint;
    result.cycles = 3;
    result.terminates = true;
    return result;
  }
  std::string reason(name);
  reason.append(": instruction is not lowered yet");
  refuse(image.identity, pc, reason);
}

Lowering::Lowering(Image &image,
                   const Variant &variant,
                   llvm::Module &module,
                   const std::string &name,
                   const Unit &unit,
                   llvm::DIBuilder &debug)
    : image_(image),
      variant_(variant),
      module_(module),
      context_(module.getContext()),
      ir_(context_),
      function_(
          llvm::Function::Create(llvm::FunctionType::get(ir_.getVoidTy(), {ir_.getPtrTy()}, false),
                                 llvm::GlobalValue::ExternalLinkage,
                                 name,
                                 module)),
      mode_(unit.mode),
      thumb_(unit.thumb),
      direct_mode_(unit.direct),
      verified_fetch_(unit.verified),
      unit_base_(unit.base),
      unit_bytes_(unit.thumb ? 0 : image.options.arm_unit_bytes),
      runtime_(function_->getArg(0)) {
  function_->addFnAttr(llvm::Attribute::NoUnwind);
  // Clang's function sanitizer reads before an indirect call target, even
  // when a native unit is linked at the beginning of an executable page.
  function_->setPrefixData(ir_.getInt64(0));
  auto *file = debug.createFile("armv5-v" + std::to_string(variant.id), "");
  auto *type = debug.createSubroutineType(debug.getOrCreateTypeArray({}));
  auto *scope = debug.createFunction(file,
                                     name,
                                     name,
                                     file,
                                     0,
                                     type,
                                     0,
                                     llvm::DINode::FlagZero,
                                     llvm::DISubprogram::SPFlagDefinition);
  function_->setSubprogram(scope);
}

llvm::Value *Lowering::c32(std::uint32_t value) {
  return ir_.getInt32(value);
}

llvm::Value *Lowering::c64(std::uint64_t value) {
  return ir_.getInt64(value);
}

llvm::Value *Lowering::field(std::size_t offset) {
  return ir_.CreateGEP(ir_.getInt8Ty(), runtime_, c64(offset));
}

llvm::Value *Lowering::load(llvm::Type *type, std::size_t offset) {
  return ir_.CreateLoad(type, field(offset));
}

void Lowering::store(llvm::Value *value, std::size_t offset) {
  ir_.CreateStore(value, field(offset));
}

llvm::BasicBlock *Lowering::block(const llvm::Twine &name) {
  return llvm::BasicBlock::Create(context_, name, function_);
}

void Lowering::cold_branch(llvm::Value *condition,
                           llvm::BasicBlock *ordinary,
                           llvm::BasicBlock *cold) {
  constexpr std::uint32_t ordinary_weight = 10000;
  ir_.CreateCondBr(
      condition, ordinary, cold, llvm::MDBuilder(context_).createBranchWeights(ordinary_weight, 1));
}

Join Lowering::join(const llvm::Twine &name) {
  Join result{.block = block(name), .values = {}};
  llvm::IRBuilder<> builder(result.block);
  for (auto &reg : result.values.r) { reg = builder.CreatePHI(ir_.getInt32Ty(), 2); }
  for (auto &reg : result.values.user) { reg = builder.CreatePHI(ir_.getInt32Ty(), 2); }
  result.values.spsr = builder.CreatePHI(ir_.getInt32Ty(), 2);
  result.values.status = builder.CreatePHI(ir_.getInt32Ty(), 2);
  result.values.instructions = builder.CreatePHI(ir_.getInt64Ty(), 2);
  result.values.cycles = builder.CreatePHI(ir_.getInt64Ty(), 2);
  return result;
}

void Lowering::incoming(Join &destination, const Values &values, llvm::BasicBlock *source) {
  for (unsigned index = 0; index < values.r.size(); ++index) {
    llvm::cast<llvm::PHINode>(destination.values.r[index])->addIncoming(values.r[index], source);
  }
  for (unsigned index = 0; index < values.user.size(); ++index) {
    llvm::cast<llvm::PHINode>(destination.values.user[index])
        ->addIncoming(values.user[index], source);
  }
  llvm::cast<llvm::PHINode>(destination.values.spsr)->addIncoming(values.spsr, source);
  llvm::cast<llvm::PHINode>(destination.values.status)->addIncoming(values.status, source);
  llvm::cast<llvm::PHINode>(destination.values.instructions)
      ->addIncoming(values.instructions, source);
  llvm::cast<llvm::PHINode>(destination.values.cycles)->addIncoming(values.cycles, source);
}

void Lowering::jump(Join &destination, const Values &values) {
  incoming(destination, values, ir_.GetInsertBlock());
  ir_.CreateBr(destination.block);
}

void Lowering::materialize(const Values &input) {
  const auto values = observable_values(input);
  for (unsigned index = 0; index < values.r.size(); ++index) {
    store(values.r[index], offsetof(Runtime, r) + (index * sizeof(std::uint32_t)));
  }
  for (unsigned index = 0; index < values.user.size(); ++index) {
    store(user_reg(values, index + 8),
          offsetof(Runtime, banks) + offsetof(State::Banks, user) +
              (index * sizeof(std::uint32_t)));
  }
  store(values.spsr, offsetof(Runtime, spsr));
  store(values.status, offsetof(Runtime, cpsr));
  store(values.instructions, offsetof(Runtime, instructions));
  store(values.cycles, offsetof(Runtime, cycles));
}

void Lowering::finish_exit(const Values &values, llvm::Value *signal, llvm::Value *address) {
  auto *source = ir_.GetInsertBlock();
  llvm::cast<llvm::PHINode>(exit_signal_)->addIncoming(signal, source);
  llvm::cast<llvm::PHINode>(exit_address_)->addIncoming(address, source);
  auto saved = observable_values(values);
  if (abort_base_ != nullptr) {
    saved.r[abort_register_] =
        ir_.CreateSelect(ir_.CreateICmpEQ(signal, c32(static_cast<unsigned>(Signal::data_abort))),
                         abort_base_,
                         saved.r[abort_register_]);
  }
  jump(exit_, saved);
}

void Lowering::exit(const Values &values, Signal signal, llvm::Value *address) {
  finish_exit(values, c32(static_cast<unsigned>(signal)), address);
}

void Lowering::guard(llvm::Value *valid,
                     const Values &values,
                     Signal signal,
                     llvm::Value *address) {
  auto *ordinary = block("continue");
  if (poll_fallback_ != nullptr) {
    cold_branch(valid, ordinary, poll_fallback_);
    ir_.SetInsertPoint(ordinary);
    return;
  }
  auto *cold = block("refusal");
  cold_branch(valid, ordinary, cold);
  ir_.SetInsertPoint(cold);
  if (signal == Signal::external_abort) {
    external_abort(address);
    signal = Signal::data_abort;
  }
  exit(values, signal, address);
  ir_.SetInsertPoint(ordinary);
}

bool Lowering::exchanges(const Instruction &instruction) const {
  if (instruction.operation == Operation::alu || instruction.operation == Operation::branch) {
    return false;
  }
  return (instruction.operation != Operation::single &&
          instruction.operation != Operation::multiple) ||
         load_exchange();
}

void Lowering::branch_yield(Values values, llvm::Value *target, bool exchange) {
  if ((variant_.mapping.control & 1) == 0) { return; }
  auto *ordinary = block("branch.continue");
  auto *yielded = block("branch.yield");
  cold_branch(ir_.CreateICmpEQ(pending_signal_, c32(0)), ordinary, yielded);
  ir_.SetInsertPoint(yielded);
  transfer(values, target, exchange, TransferExit::yielded);
  ir_.SetInsertPoint(ordinary);
}

void Lowering::signal_guard(const Instruction &instruction,
                            Values values,
                            llvm::Value *old_status) {
  // A polling trial cannot call out. Every miss rejoins the ordinary path.
  if (poll_fallback_ != nullptr) { return; }
  auto *ordinary = block("continue");
  auto *cold = block("event");
  cold_branch(ir_.CreateICmpEQ(pending_signal_, c32(0)), ordinary, cold);
  ir_.SetInsertPoint(cold);
  if (verified_fetch_ && instruction.terminates) {
    auto *resume = block("event.resume");
    auto *recheck = block("fetch.recheck");
    cold_branch(ir_.CreateICmpNE(pending_signal_, c32(static_cast<unsigned>(Signal::redispatch))),
                resume,
                recheck);
    ir_.SetInsertPoint(recheck);
    auto rechecked = values;
    if (!emit_event(instruction, rechecked, old_status, false)) {
      transfer(rechecked, rechecked.r[15], exchanges(instruction), TransferExit::owner);
    }
    ir_.SetInsertPoint(resume);
  }
  // A successful PC load still owes its architectural branch/exception return.
  // Faulting accesses have already left before retirement in slow_access.
  const bool redispatch = instruction.operation == Operation::system_write &&
                          system_signal(instruction) == Signal::redispatch;
  if (instruction.terminates && !redispatch) {
    if (!emit_event(instruction, values, old_status, true)) {
      transfer(values, values.r[15], exchanges(instruction), TransferExit::yielded);
    }
  } else {
    finish_exit(values, pending_signal_, load(ir_.getInt32Ty(), offsetof(Runtime, address)));
  }
  ir_.SetInsertPoint(ordinary);
}

Values Lowering::entry_values() {
  Values values;
  for (unsigned index = 0; index < values.r.size(); ++index) {
    values.r[index] =
        load(ir_.getInt32Ty(), offsetof(Runtime, r) + (index * sizeof(std::uint32_t)));
  }
  for (unsigned index = 0; index < values.user.size(); ++index) {
    values.user[index] = load(ir_.getInt32Ty(),
                              offsetof(Runtime, banks) + offsetof(State::Banks, user) +
                                  (index * sizeof(std::uint32_t)));
  }
  values.spsr = load(ir_.getInt32Ty(), offsetof(Runtime, spsr));
  values.status = load(ir_.getInt32Ty(), offsetof(Runtime, cpsr));
  values.instructions = load(ir_.getInt64Ty(), offsetof(Runtime, instructions));
  values.cycles = load(ir_.getInt64Ty(), offsetof(Runtime, cycles));
  return values;
}

bool Lowering::local_target(std::uint32_t address) const {
  if (indices_.contains(address)) { return true; }
  if (unit_bytes_ == 0 || (address & 3) != 0) { return false; }
  // A transition can also name an address in the source variant. Keep
  // the same preference for local code regardless of unit boundaries.
  return std::ranges::any_of(variant_.spans, [this, address](const Span &span) {
    return !span.thumb && address >= span.address && address - span.address < span.bytes.size() &&
           std::ranges::find(span.modes, mode_) != span.modes.end();
  });
}

void Lowering::unknown_target(Values values, llvm::Value *target, Signal bound_signal) {
  if (unit_bytes_ != 0) {
    // The next native entry checks its own address switch. A hole goes
    // through its regular unprepared entry and the architectural fetch.
    values.r[15] = target;
    exit(
        values, bound_signal == Signal::yielded ? Signal::yielded_unit : Signal::next_unit, target);
    return;
  }
  auto *previous_signal = pending_signal_;
  values.r[15] = target;
  auto *bound = block("bound");
  auto *missing = block("missing");
  ir_.CreateCondBr(ir_.CreateOr(ir_.CreateICmpUGE(values.instructions, instruction_bound_),
                                ir_.CreateICmpUGE(values.cycles, cycle_bound_)),
                   bound,
                   missing);
  ir_.SetInsertPoint(bound);
  exit(values, bound_signal, target);
  ir_.SetInsertPoint(missing);
  fetch_instruction(values, target, thumb_ ? 2 : 4);
  exit(values, Signal::unprepared, target);
  pending_signal_ = previous_signal;
}

void Lowering::edge(Values values, std::uint32_t target) {
  values.r[15] = c32(target);
  const auto found = indices_.find(target);
  if (found != indices_.end()) {
    const auto head = heads_.find(target);
    if (head == heads_.end()) {
      jump(tails_[found->second], values);
    } else {
      auto &body = blocks_[head->second];
      jump(admitted_path_ && target > emitting_pc_ ? body.admitted : body.head, values);
    }
    return;
  }
  for (const auto &transition : image_.transitions) {
    if (transition.source_variant == variant_.id && transition.address == target &&
        !local_target(target)) {
      exit(values, Signal::transfer, c32(target));
      return;
    }
  }
  unknown_target(values, c32(target));
}

void Lowering::transfer(Values values,
                        llvm::Value *target,
                        bool exchange,
                        TransferExit destination) {
  constexpr std::uint32_t thumb_bit = 0x20;
  if (exchange) {
    auto *next_thumb = ir_.CreateICmpNE(ir_.CreateAnd(target, c32(1)), c32(0));
    auto *ordinary = block("same.instruction.set");
    auto *changed = block("instruction.set.exit");
    cold_branch(ir_.CreateICmpEQ(next_thumb, ir_.getInt1(thumb_)), ordinary, changed);
    ir_.SetInsertPoint(changed);
    auto next = values;
    next.r[15] = target;
    auto *status = ir_.CreateOr(ir_.CreateAnd(values.status, c32(~thumb_bit)),
                                ir_.CreateSelect(next_thumb, c32(thumb_bit), c32(0)));
    exit(next,
         destination == TransferExit::yielded ? Signal::yielded_exchange : Signal::exchange,
         status);
    ir_.SetInsertPoint(ordinary);
  }
  target = ir_.CreateAnd(target, c32(thumb_ ? ~std::uint32_t{1} : arm_pc_mask));
  if (destination != TransferExit::within_unit) {
    cold_transfer(values,
                  target,
                  destination == TransferExit::yielded ? Signal::yielded : Signal::redispatch);
    return;
  }
  if (const auto *constant = llvm::dyn_cast<llvm::ConstantInt>(target)) {
    const auto address = static_cast<std::uint32_t>(constant->getZExtValue());
    const auto prepared = indices_.find(address);
    if (prepared != indices_.end() && code_[prepared->second].continuation_only) {
      exit(values, Signal::unsupported, target);
    } else {
      edge(values, address);
    }
    return;
  }
  values.r[15] = target;
  if (indirect_transfer_.block == nullptr) {
    indirect_transfer_ = join("indirect.transfer");
    llvm::IRBuilder<> builder(indirect_transfer_.block);
    indirect_origin_ = builder.CreatePHI(ir_.getInt32Ty(), 2);
  }
  // A checked source cannot take the fast path to any forward target.
  const auto origin = admitted_path_ ? emitting_pc_ : std::numeric_limits<std::uint32_t>::max();
  indirect_origin_->addIncoming(c32(origin), ir_.GetInsertBlock());
  jump(indirect_transfer_, values);
}

void Lowering::emit_indirect_transfer() {
  if (indirect_transfer_.block == nullptr) { return; }
  ir_.SetInsertPoint(indirect_transfer_.block);
  const auto &values = indirect_transfer_.values;
  auto *target = values.r[15];
  auto *unknown = block("undeclared.target");
  auto *dispatch = ir_.CreateSwitch(target, unknown, unsigned(code_.size()));
  for (const auto &instruction : code_) {
    auto *case_block = block("indirect.target");
    dispatch->addCase(ir_.getInt32(instruction.pc), case_block);
    ir_.SetInsertPoint(case_block);
    const auto head = heads_.find(instruction.pc);
    if (instruction.continuation_only) {
      exit(values, Signal::unsupported, target);
    } else if (head != heads_.end()) {
      auto &destination = blocks_[head->second];
      auto arrived = values;
      arrived.r[15] = c32(instruction.pc);
      incoming(destination.admitted, arrived, case_block);
      incoming(destination.head, arrived, case_block);
      ir_.CreateCondBr(ir_.CreateICmpULT(indirect_origin_, arrived.r[15]),
                       destination.admitted.block,
                       destination.head.block);
    } else {
      edge(values, instruction.pc);
    }
  }
  std::set<std::uint32_t> destinations;
  for (const auto &transition : image_.transitions) {
    if (transition.source_variant != variant_.id || local_target(transition.address) ||
        !destinations.insert(transition.address).second) {
      continue;
    }
    auto *case_block = block("variant.target");
    dispatch->addCase(ir_.getInt32(transition.address), case_block);
    ir_.SetInsertPoint(case_block);
    edge(values, transition.address);
  }
  ir_.SetInsertPoint(unknown);
  unknown_target(values, target);
}

std::pair<std::size_t, std::size_t> Lowering::unit_offsets(const Span &span) const {
  if (unit_bytes_ == 0) { return {0, span.bytes.size()}; }
  const auto limit = std::uint64_t{unit_base_} + unit_bytes_;
  if (span.address >= limit) { return {}; }
  const auto first = std::max(span.address, unit_base_) - span.address;
  const auto end = std::min<std::size_t>(span.bytes.size(), limit - span.address);
  return {std::min<std::size_t>(first, end), end};
}

void Lowering::read_code() {
  for (const auto &span : variant_.spans) {
    if (span.thumb != thumb_ || std::ranges::find(span.modes, mode_) == span.modes.end()) {
      continue;
    }
    const auto [begin, end] = unit_offsets(span);
    for (std::size_t offset = begin; offset < end; offset += thumb_ ? 2 : 4) {
      const auto pc = span.address + static_cast<std::uint32_t>(offset);
      indices_.emplace(pc, code_.size());
      if (thumb_) {
        const auto first = std::to_integer<std::uint16_t>(span.bytes[offset]);
        const auto second = std::to_integer<std::uint16_t>(span.bytes[offset + 1]);
        const auto word =
            (variant_.mapping.control & 0x80) != 0 ? (first << 8) | second : first | (second << 8);
        code_.push_back(thumb_instruction(pc, static_cast<std::uint16_t>(word)));
      } else {
        auto instruction =
            classify_arm(image_, pc, word_at(span, offset, (variant_.mapping.control & 0x80) != 0));
        if (mode_ == user_mode && privileged_system(instruction)) {
          instruction.operation = Operation::undefined;
          instruction.cycles = 3;
          instruction.terminates = true;
        }
        code_.push_back(instruction);
      }
    }
  }
}

void Lowering::validate_thumb_prefix(const Instruction &instruction) const {
  const auto next = indices_.find(instruction.next());
  if (next == indices_.end() || code_[next->second].operation != Operation::thumb_link_suffix) {
    refuse(image_.identity, instruction.pc, "unpredictable unpaired Thumb BL prefix");
  }
  constexpr std::uint32_t offset_mask = 0x7ff;
  constexpr std::uint32_t offset_sign = 0x400000;
  const auto high = (instruction.word & offset_mask) << 12;
  const auto displacement = std::int64_t(high) - ((high & offset_sign) != 0 ? 0x800000 : 0);
  const auto target = std::int64_t(instruction.pc) + 4 + displacement +
                      (std::int64_t(code_[next->second].word & offset_mask) * 2);
  if (target < 0 || target >= (std::int64_t{1} << 32)) {
    refuse(image_.identity, instruction.pc, "unpredictable Thumb BL address overflow");
  }
}

void Lowering::validate_thumb_links() {
  for (const auto &instruction : code_) {
    if (instruction.operation == Operation::thumb_link_prefix) {
      validate_thumb_prefix(instruction);
    }
    if (instruction.continuation_only) {
      const auto previous = indices_.find(instruction.pc - 2);
      if (previous == indices_.end() ||
          code_[previous->second].operation != Operation::thumb_link_prefix ||
          std::ranges::find(variant_.entries, instruction.pc) != variant_.entries.end()) {
        refuse(image_.identity, instruction.pc, "unpredictable Thumb BL suffix entry/pair");
      }
    }
    if (instruction.operation == Operation::branch) {
      const auto target = indices_.find(instruction.target);
      if (target != indices_.end() && code_[target->second].continuation_only) {
        refuse(image_.identity, instruction.pc, "unpredictable branch into Thumb BL suffix");
      }
    }
  }
}

void Lowering::analyze() {
  read_code();
  validate_thumb_links();
  std::set<std::uint32_t> leaders(variant_.entries.begin(), variant_.entries.end());
  for (std::size_t index = 0; index < code_.size(); ++index) {
    if (index == 0 || code_[index - 1].next() != code_[index].pc) {
      leaders.insert(code_[index].pc);
    }
  }
  for (const auto &instruction : code_) {
    if (instruction.terminates) { leaders.insert(instruction.next()); }
    if (instruction.operation == Operation::branch) { leaders.insert(instruction.target); }
  }
  for (std::size_t first = 0; first < code_.size();) {
    std::size_t end = first + 1;
    while (end < code_.size() && !leaders.contains(code_[end].pc)) { ++end; }
    std::uint64_t cycles = 0;
    for (auto index = first; index < end; ++index) { cycles += code_[index].cycles; }
    heads_.emplace(code_[first].pc, blocks_.size());
    blocks_.push_back({.first = first,
                       .end = end,
                       .cycles = cycles,
                       .head = join("block"),
                       .admitted = join("admitted")});
    first = end;
  }
  for (std::size_t index = 0; index < code_.size(); ++index) {
    tails_.push_back(join("bound.tail"));
  }
  admission_paths();
  analyze_calls();
}

void Lowering::admission_paths() {
  // A region follows increasing PCs only. Every backwards transfer, native unit
  // entry and exact tail re-enters admission; hence the remaining graph is a DAG.
  // An indirect transfer may reach any forward head, so include all of them.
  std::uint64_t forward_instructions = 0;
  std::uint64_t forward_cycles = 0;
  for (auto head = heads_.rbegin(); head != heads_.rend(); ++head) {
    auto &body = blocks_[head->second];
    const auto &last = code_[body.end - 1];
    auto extend = [&](std::uint32_t target) {
      const auto next = heads_.find(target);
      if (target <= last.pc || next == heads_.end()) { return; }
      const auto &successor = blocks_[next->second];
      body.ahead_instructions = std::max(body.ahead_instructions, successor.ahead_instructions);
      body.ahead_cycles = std::max(body.ahead_cycles, successor.ahead_cycles);
    };
    if (!last.terminates || (last.word >> condition_shift) != 14) { extend(last.next()); }
    if (last.operation == Operation::branch && !last.exchange) {
      extend(last.target);
    } else if (last.terminates) {
      body.ahead_instructions = std::max(body.ahead_instructions, forward_instructions);
      body.ahead_cycles = std::max(body.ahead_cycles, forward_cycles);
    }
    body.ahead_instructions += body.end - body.first;
    body.ahead_cycles += body.cycles;
    forward_instructions = std::max(forward_instructions, body.ahead_instructions);
    forward_cycles = std::max(forward_cycles, body.ahead_cycles);
  }
}

void Lowering::branch_instruction(const Instruction &instruction, Values values) {
  const auto predicate = instruction.word >> condition_shift;
  values.instructions = ir_.CreateAdd(values.instructions, c64(1));
  if (predicate != 14) {
    auto *taken = block("branch.taken");
    auto *skipped = block("branch.not.taken");
    ir_.CreateCondBr(condition(predicate, values.status), taken, skipped);
    ir_.SetInsertPoint(skipped);
    auto bypass = values;
    bypass.cycles = ir_.CreateAdd(bypass.cycles, c64(1));
    branch_yield(bypass, c32(instruction.next()), false);
    edge(bypass, instruction.next());
    ir_.SetInsertPoint(taken);
  }
  if (instruction.link) { values.r[14] = c32(instruction.next() | (thumb_ ? 1U : 0U)); }
  values.cycles = ir_.CreateAdd(values.cycles, c64(3));
  branch_yield(values, c32(instruction.target), instruction.exchange);
  if (instruction.exchange) {
    transfer(values, c32(instruction.target), true);
  } else if (!inline_call(instruction, values)) {
    edge(values, instruction.target);
  }
}

bool Lowering::emit_event(const Instruction &instruction,
                          Values &values,
                          llvm::Value *old_status,
                          bool yielded) {
  if (instruction.operation == Operation::system_write) {
    const auto signal = system_signal(instruction);
    if (signal == Signal::wait) {
      // ARM926 WFI completes on wake, before exception entry, not on sleep entry.
      values.r[15] = c32(instruction.pc);
      values.instructions = ir_.CreateSub(values.instructions, c64(1));
      values.cycles = ir_.CreateSub(values.cycles, c64(instruction.cycles));
    }
    exit(values, signal, c32(instruction.pc));
    return true;
  }
  const bool mode_change = instruction.operation == Operation::msr && instruction.terminates;
  if (exception_return(instruction) || mode_change) {
    auto *status = mode_change ? values.status : values.spsr;
    llvm::Value *valid = ir_.getFalse();
    for (const auto mode : {user_mode,
                            fiq_mode,
                            irq_mode,
                            supervisor_mode,
                            abort_mode,
                            undefined_mode,
                            system_mode}) {
      valid =
          ir_.CreateOr(valid, ir_.CreateICmpEQ(ir_.CreateAnd(status, c32(mode_mask)), c32(mode)));
    }
    // Validate before retiring: an unpredictable return is an explicit refusal.
    auto refused = values;
    refused.instructions = ir_.CreateSub(values.instructions, c64(1));
    refused.cycles = ir_.CreateSub(values.cycles, c64(instruction.cycles));
    refused.r[15] = c32(instruction.pc);
    refused.status = old_status;
    guard(valid, refused, Signal::unsupported, c32(instruction.pc));
    values.status = old_status;
    if (mode_change) { values.r[15] = c32(instruction.next()); }
    const auto returning = yielded ? Signal::yielded_exception_return : Signal::exception_return;
    exit(values, mode_change ? Signal::status : returning, status);
    return true;
  }
  if (instruction.operation == Operation::software_interrupt ||
      instruction.operation == Operation::undefined ||
      instruction.operation == Operation::breakpoint) {
    auto signal = Signal::prefetch_abort;
    if (instruction.operation == Operation::software_interrupt) {
      signal = Signal::software_interrupt;
    }
    if (instruction.operation == Operation::undefined) { signal = Signal::undefined; }
    exit(values, signal, c32(instruction.pc));
    return true;
  }
  return false;
}

bool Lowering::emit_operation(const Instruction &instruction, Values &values) {
  auto *old_status = values.status;
  switch (instruction.operation) {
    case Operation::alu: alu(instruction, values); break;
    case Operation::multiply: multiply(instruction, values); break;
    case Operation::long_multiply: long_multiply(instruction, values); break;
    case Operation::dsp_multiply: dsp_multiply(instruction, values); break;
    case Operation::saturating: saturating(instruction, values); break;
    case Operation::count_leading:
      values.r[(instruction.word >> 12) & 15] =
          ir_.CreateIntrinsic(llvm::Intrinsic::ctlz,
                              {ir_.getInt32Ty()},
                              {values.r[instruction.word & 15], ir_.getFalse()});
      break;
    case Operation::software_interrupt:
    case Operation::undefined:
    case Operation::breakpoint: values.r[15] = c32(instruction.next()); break;
    case Operation::branch: break; // Emitted above with direct known successors.
    case Operation::thumb_link_prefix: {
      constexpr std::uint32_t high_mask = 0x7ff;
      const auto offset = ((instruction.word & high_mask) << 12);
      values.r[14] = c32(instruction.pc + 4 + ((offset ^ 0x00400000) - 0x00400000));
      break;
    }
    case Operation::thumb_link_suffix: {
      constexpr std::uint32_t low_mask = 0x7ff;
      auto *target = ir_.CreateAdd(values.r[14], c32((instruction.word & low_mask) * 2));
      values.r[15] = instruction.exchange ? ir_.CreateAnd(target, c32(arm_pc_mask))
                                          : ir_.CreateOr(target, c32(1));
      values.r[14] = c32(instruction.next() | 1);
      break;
    }
    case Operation::exchange: {
      auto *target = reg(instruction, values, instruction.word & 15);
      guard(ir_.CreateICmpNE(ir_.CreateAnd(target, c32(3)), c32(2)),
            values,
            Signal::unsupported,
            c32(instruction.pc));
      if ((instruction.word & 0x20) != 0) {
        values.r[14] = c32(instruction.next() | (thumb_ ? 1U : 0U));
      }
      values.r[15] = target;
      break;
    }
    case Operation::single:
    case Operation::extra:
    case Operation::swap: memory(instruction, values); break;
    case Operation::multiple: multiple(instruction, values); break;
    case Operation::mrs:
    case Operation::msr: status_transfer(instruction, values); break;
    case Operation::system_read:
    case Operation::system_write: system_transfer(instruction, values); break;
    case Operation::preload: break; // Advisory hint has no required architectural access or effect.
  }
  if (!instruction.terminates || instruction.operation == Operation::system_write) {
    values.r[15] = c32(instruction.next());
  }
  values.instructions = ir_.CreateAdd(values.instructions, c64(1));
  values.cycles = ir_.CreateAdd(values.cycles, c64(instruction.cycles));
  if (instruction.operation == Operation::single || instruction.operation == Operation::extra ||
      instruction.operation == Operation::multiple || instruction.operation == Operation::swap ||
      (variant_.mapping.control & 1) != 0 ||
      ((instruction.operation == Operation::system_read ||
        instruction.operation == Operation::system_write) &&
       ((instruction.word >> 16) & 15) == 7)) {
    signal_guard(instruction, values, old_status);
  }
  return emit_event(instruction, values, old_status);
}

void Lowering::emit_instruction(const Instruction &instruction, Values &values) {
  emitting_pc_ = instruction.pc;
  if (auto *scope = function_->getSubprogram()) {
    ir_.SetCurrentDebugLocation(llvm::DILocation::get(context_, instruction.pc + 1, 0, scope));
  }
  values.r[15] = c32(instruction.pc);
  pending_signal_ = c32(0);
  abort_base_ = nullptr;
  fetch_instruction(values, c32(instruction.pc), instruction.size);
  if (instruction.operation == Operation::multiple || instruction.operation == Operation::single ||
      instruction.operation == Operation::extra || instruction.operation == Operation::swap) {
    abort_register_ = (instruction.word >> 16) & 15;
    abort_base_ = values.r[abort_register_];
  }
  if (instruction.operation == Operation::branch) {
    branch_instruction(instruction, values);
    return;
  }
  const auto predicate = instruction.word >> condition_shift;
  Join merged{};
  if (predicate != 14) {
    merged = join("predication");
    auto *taken = block("execute");
    auto *skip = block("predicate.false");
    ir_.CreateCondBr(condition(predicate, values.status), taken, skip);
    ir_.SetInsertPoint(skip);
    auto skipped = values;
    skipped.r[15] = c32(instruction.next());
    skipped.instructions = ir_.CreateAdd(skipped.instructions, c64(1));
    skipped.cycles = ir_.CreateAdd(skipped.cycles, c64(1));
    if ((variant_.mapping.control & 1) != 0) {
      guard(ir_.CreateICmpEQ(pending_signal_, c32(0)), skipped, Signal::yielded, skipped.r[15]);
    }
    jump(merged, skipped);
    ir_.SetInsertPoint(taken);
  }
  const bool event = emit_operation(instruction, values);
  abort_base_ = nullptr;
  if (merged.block != nullptr) {
    if (!event) { jump(merged, values); }
    ir_.SetInsertPoint(merged.block);
    values = merged.values;
  } else if (event) {
    return;
  }
  if (instruction.terminates) { return_transfer(values, exchanges(instruction)); }
}

void Lowering::emit_block(Block &body) {
  ir_.SetInsertPoint(body.head.block);
  admitted_path_ = false;
  loop_grant(body);
  auto values = body.head.values;
  auto *fits = ir_.CreateAnd(
      ir_.CreateICmpULE(c64(body.ahead_instructions),
                        ir_.CreateSub(instruction_bound_, values.instructions)),
      ir_.CreateICmpULE(c64(body.ahead_cycles), ir_.CreateSub(cycle_bound_, values.cycles)));
  // Unsigned subtraction is only valid for the admission proof while below both bounds.
  fits = ir_.CreateAnd(fits,
                       ir_.CreateAnd(ir_.CreateICmpULT(values.instructions, instruction_bound_),
                                     ir_.CreateICmpULT(values.cycles, cycle_bound_)));
  incoming(body.admitted, values, ir_.GetInsertBlock());
  incoming(tails_[body.first], values, ir_.GetInsertBlock());
  cold_branch(fits, body.admitted.block, tails_[body.first].block);
  ir_.SetInsertPoint(body.admitted.block);
  values = body.admitted.values;
  admitted_path_ = true;
  for (auto index = body.first; index < body.end; ++index) {
    emit_instruction(code_[index], values);
  }
  if (!code_[body.end - 1].terminates) { edge(values, code_[body.end - 1].next()); }
}

void Lowering::emit_tail(std::size_t index) {
  admitted_path_ = false;
  ir_.SetInsertPoint(tails_[index].block);
  auto values = tails_[index].values;
  values.r[15] = c32(code_[index].pc);
  guard(ir_.CreateAnd(ir_.CreateICmpULT(values.instructions, instruction_bound_),
                      ir_.CreateICmpULT(values.cycles, cycle_bound_)),
        values,
        Signal::none,
        values.r[15]);
  emit_instruction(code_[index], values);
  if (code_[index].terminates) { return; }
  const auto next = code_[index].next();
  const auto found = indices_.find(next);
  if (found != indices_.end() && !heads_.contains(next)) {
    jump(tails_[found->second], values);
  } else {
    edge(values, next);
  }
}

void Lowering::emit() {
  auto *entry = block("entry");
  ir_.SetInsertPoint(entry);
  const auto initial = entry_values();
  auto *entry_signal = load(ir_.getInt32Ty(), offsetof(Runtime, signal));
  store(c32(0), offsetof(Runtime, signal));
  instruction_bound_ = load(ir_.getInt64Ty(), offsetof(Runtime, instruction_bound));
  cycle_bound_ = load(ir_.getInt64Ty(), offsetof(Runtime, cycle_bound));
  direct_ = load(ir_.getPtrTy(), offsetof(Runtime, direct));
  if (direct_mode_) { view_base_ = load(ir_.getInt64Ty(), offsetof(Runtime, view_base)); }
  if ((variant_.mapping.control & 1) != 0 && !direct_mode_) {
    translations_ = load(ir_.getPtrTy(), offsetof(Runtime, translations));
  }
  exit_ = join("exit");
  llvm::IRBuilder<> exit_builder(exit_.block);
  exit_signal_ = exit_builder.CreatePHI(ir_.getInt32Ty(), 2);
  exit_address_ = exit_builder.CreatePHI(ir_.getInt32Ty(), 2);
  analyze();
  ir_.SetInsertPoint(entry);
  auto *unknown = block("unprepared.entry");
  auto *dispatch = ir_.CreateSwitch(initial.r[15], unknown, unsigned(code_.size()));
  for (std::size_t index = 0; index < code_.size(); ++index) {
    const auto head = heads_.find(code_[index].pc);
    auto &destination = head == heads_.end() ? tails_[index] : blocks_[head->second].head;
    if (code_[index].continuation_only) {
      auto *validation = block("validate.bl.continuation");
      dispatch->addCase(ir_.getInt32(code_[index].pc), validation);
      ir_.SetInsertPoint(validation);
      guard(ir_.CreateICmpNE(entry_signal, c32(static_cast<unsigned>(Signal::exchange))),
            initial,
            Signal::unsupported,
            initial.r[15]);
      jump(destination, initial);
    } else {
      // Transfer the register state only on the selected switch edge.
      auto *arrival = block("dispatch.state");
      dispatch->addCase(ir_.getInt32(code_[index].pc), arrival);
      ir_.SetInsertPoint(arrival);
      jump(destination, initial);
    }
  }
  ir_.SetInsertPoint(unknown);
  auto absent = initial;
  fetch_instruction(absent, absent.r[15], thumb_ ? 2 : 4);
  exit(absent, Signal::unprepared, absent.r[15]);
  for (auto &body : blocks_) { emit_block(body); }
  for (std::size_t index = 0; index < code_.size(); ++index) { emit_tail(index); }
  ir_.SetCurrentDebugLocation({});
  emit_indirect_transfer();
  emit_cold_transfer(owner_transfer_, Signal::redispatch);
  emit_cold_transfer(yielded_transfer_, Signal::yielded);
  ir_.SetInsertPoint(exit_.block);
  materialize(exit_.values);
  store(exit_signal_, offsetof(Runtime, signal));
  store(exit_address_, offsetof(Runtime, address));
  ir_.CreateRetVoid();
}

namespace {
void setup_module(llvm::Module &module, llvm::DIBuilder &debug) {
  module.setTargetTriple(llvm::sys::getDefaultTargetTriple());
  auto *file = debug.createFile("armv5", "");
  debug.createCompileUnit(llvm::dwarf::DW_LANG_C_plus_plus,
                          file,
                          "armv5",
                          true,
                          "",
                          0,
                          "",
                          llvm::DICompileUnit::LineTablesOnly);
  module.addModuleFlag(llvm::Module::Warning, "Debug Info Version", llvm::DEBUG_METADATA_VERSION);
  module.addModuleFlag(llvm::Module::Warning, "Dwarf Version", 4);
}

std::string unit_name(const Image &image, const Unit &unit) {
  const auto &variant = image.variants[unit.variant];
  const auto *const suffix = unit.verified ? "f" : "e";
  const auto partition = unit.thumb || image.options.arm_unit_bytes == 0
                             ? std::string{}
                             : "_p" + std::to_string(unit.base);
  return "armv5_" + image.key + "_v" + std::to_string(variant.id) + partition + "_m" +
         std::to_string(unit.mode) + (unit.thumb ? "t" : "a") + (unit.direct ? "d" : suffix);
}

void encode_module(const Image &image,
                   llvm::Module &module,
                   llvm::DIBuilder &debug,
                   llvm::SmallVectorImpl<char> &bytes) {
  debug.finalize();
  std::string error;
  llvm::raw_string_ostream diagnostics(error);
  if (llvm::verifyModule(module, &diagnostics)) {
    refuse(image.identity, 0, "invalid generated LLVM IR: " + error);
  }
  llvm::raw_svector_ostream stream(bytes);
  llvm::WriteBitcodeToFile(module, stream);
}
} // namespace

void lower_llvm(Image &image) {
  llvm::LLVMContext context;
  llvm::Module module(image.identity, context);
  llvm::DIBuilder debug(module);
  setup_module(module, debug);
  for (const auto &unit : image.units) {
    auto name = unit_name(image, unit);
    Lowering(image, image.variants[unit.variant], module, name, unit, debug).emit();
    image.exports.push_back(std::move(name));
  }
  llvm::SmallVector<char, 0> bytes;
  encode_module(image, module, debug, bytes);
  const auto view = std::as_bytes(std::span(bytes.data(), bytes.size()));
  image.bitcode.assign(view.begin(), view.end());
}

void lower_units(Image &image, const NativeBuilder &builder) {
  for (const auto &unit : image.units) {
    auto name = unit_name(image, unit);
    if (builder.reuse == nullptr || !builder.reuse(builder.owner, name)) {
      llvm::SmallVector<char, 0> bytes;
      {
        llvm::LLVMContext context;
        llvm::Module module(image.identity, context);
        llvm::DIBuilder debug(module);
        setup_module(module, debug);
        Lowering(image, image.variants[unit.variant], module, name, unit, debug).emit();
        encode_module(image, module, debug, bytes);
      }
      builder.emit(builder.owner, name, std::as_bytes(std::span(bytes.data(), bytes.size())));
    }
    image.exports.push_back(std::move(name));
  }
}
} // namespace armv5::detail
