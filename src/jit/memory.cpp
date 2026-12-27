// SPDX-License-Identifier: GPL-3.0-only
#include "armv5/memory.hpp"

#include "armv5/core.hpp"
#include "image.hpp"
#include "lower.hpp"
#include "runtime.hpp"
#include "system.hpp"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <llvm/IR/Attributes.h>
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/GlobalValue.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/Support/Alignment.h>
#include <llvm/Support/AtomicOrdering.h>
#include <llvm/Support/Casting.h>
#include <utility>
#include <vector>

namespace armv5::detail {
llvm::Value *Lowering::callback_address(CallbackBinding::Role role) {
  for (const auto &binding : image_.options.callbacks) {
    if (binding.role != role) { continue; }
    llvm::Type *last = ir_.getInt32Ty();
    if (role != CallbackBinding::Role::write) { last = ir_.getPtrTy(); }
    auto *type = llvm::FunctionType::get(
        ir_.getInt1Ty(), {ir_.getPtrTy(), ir_.getInt32Ty(), ir_.getInt32Ty(), last}, false);
    return ir_.CreatePtrToInt(module_.getOrInsertFunction(binding.symbol, type).getCallee(),
                              ir_.getInt64Ty());
  }
  return c64(0);
}

llvm::Value *Lowering::slow_access(
    Values &values, llvm::Value *address, unsigned width, unsigned operation, llvm::Value *value) {
  if ((variant_.mapping.control & 1) != 0) {
    return virtual_access(values, address, width, operation, value);
  }
  materialize(values); // Only the dynamic callback path exposes the current prefix.
  auto role = CallbackBinding::Role::swap;
  if (operation == 0) { role = CallbackBinding::Role::read; }
  if (operation == 1) { role = CallbackBinding::Role::write; }
  auto *replacement = callback_address(role);
  auto *type = llvm::FunctionType::get(ir_.getInt64Ty(),
                                       {ir_.getPtrTy(),
                                        ir_.getInt32Ty(),
                                        ir_.getInt32Ty(),
                                        ir_.getInt32Ty(),
                                        ir_.getInt32Ty(),
                                        ir_.getInt64Ty()},
                                       false);
  auto *callee = load(ir_.getPtrTy(), offsetof(Runtime, access));
  auto *result = ir_.CreateCall(
      type, callee, {runtime_, address, c32(width), c32(operation), value, replacement});
  auto *ordinary = block("memory.accepted");
  auto *failed = block("memory.failed");
  cold_branch(ir_.CreateICmpEQ(ir_.CreateLShr(result, c64(32)), c64(0)), ordinary, failed);
  ir_.SetInsertPoint(failed);
  auto *signal = load(ir_.getInt32Ty(), offsetof(Runtime, signal));
  auto *aborted = block("memory.external.abort");
  auto *finish = block("memory.failure.exit");
  auto *external = ir_.CreateICmpEQ(signal, c32(static_cast<unsigned>(Signal::external_abort)));
  ir_.CreateCondBr(external, aborted, finish);
  ir_.SetInsertPoint(aborted);
  external_abort(address);
  ir_.CreateBr(finish);
  ir_.SetInsertPoint(finish);
  finish_exit(values,
              ir_.CreateSelect(external, c32(static_cast<unsigned>(Signal::data_abort)), signal),
              address);
  ir_.SetInsertPoint(ordinary);
  pending_signal_ = load(ir_.getInt32Ty(), offsetof(Runtime, signal));
  return ir_.CreateTrunc(result, ir_.getInt32Ty());
}

std::pair<llvm::Value *, llvm::Value *>
Lowering::cached_address(llvm::Value *address, unsigned kind, bool privileged) {
  auto *tag = ir_.CreateLShr(address, c32(translation_shift));
  const auto group = (unsigned(privileged) * 2 + kind) * translation_count;
  auto *index = ir_.CreateZExt(ir_.CreateAnd(tag, c32(translation_count - 1)), ir_.getInt64Ty());
  auto *tags = ir_.CreateGEP(ir_.getInt8Ty(), translations_, c64(group * sizeof(std::uint32_t)));
  auto *tag_address = ir_.CreateGEP(ir_.getInt32Ty(), tags, index);
  auto *cached = ir_.CreateLoad(ir_.getInt32Ty(), tag_address);
  auto *biases =
      ir_.CreateGEP(ir_.getInt8Ty(),
                    translations_,
                    c64(offsetof(CachedTranslations, biases) + (group * sizeof(std::uintptr_t))));
  auto *bias = ir_.CreateLoad(ir_.getInt64Ty(), ir_.CreateGEP(ir_.getInt64Ty(), biases, index));
  return {ir_.CreateICmpEQ(cached, tag), bias};
}

llvm::Value *Lowering::virtual_access(
    Values &values, llvm::Value *address, unsigned width, unsigned operation, llvm::Value *value) {
  if (operation == 2 || direct_mode_) {
    return uncached_access(values, address, width, operation, value);
  }
  const auto &instruction = code_[indices_.at(emitting_pc_)];
  const bool user =
      instruction.operation == Operation::single && (instruction.word & 0x01200000) == 0x00200000;
  const auto [valid, bias] = cached_address(address, operation, mode_ != user_mode && !user);
  auto *hit = block("translation.hit");
  if (poll_fallback_ != nullptr) {
    cold_branch(valid, hit, poll_fallback_);
    ir_.SetInsertPoint(hit);
    return mapped_access(address, width, bias, operation, value);
  }
  auto *miss = block("translation.miss");
  auto *merge = block("translation.result");
  cold_branch(valid, hit, miss);
  ir_.SetInsertPoint(hit);
  auto *fast = mapped_access(address, width, bias, operation, value);
  auto *previous = pending_signal_;
  ir_.CreateBr(merge);
  ir_.SetInsertPoint(miss);
  auto *slow = uncached_access(values, address, width, operation, value);
  auto *source = ir_.GetInsertBlock();
  ir_.CreateBr(merge);
  ir_.SetInsertPoint(merge);
  auto *result = ir_.CreatePHI(ir_.getInt32Ty(), 2);
  result->addIncoming(fast, hit);
  result->addIncoming(slow, source);
  auto *signal = ir_.CreatePHI(ir_.getInt32Ty(), 2);
  signal->addIncoming(previous, hit);
  signal->addIncoming(pending_signal_, source);
  pending_signal_ = signal;
  return result;
}

llvm::Value *Lowering::uncached_access(
    Values &values, llvm::Value *address, unsigned width, unsigned operation, llvm::Value *value) {
  auto *previous_signal = pending_signal_;
  auto role = operation == 0 ? CallbackBinding::Role::read : CallbackBinding::Role::write;
  if (operation == 2) { role = CallbackBinding::Role::swap; }
  const auto &instruction = code_[indices_.at(emitting_pc_)];
  const bool user_transfer =
      instruction.operation == Operation::single && (instruction.word & 0x01200000) == 0x00200000;
  std::vector<llvm::Value *> arguments{
      runtime_,
      address,
      ir_.getInt8(width),
      c32(operation),
      value,
      callback_address(role),
      callback_address(CallbackBinding::Role::read),
      callback_address(CallbackBinding::Role::write),
      access_first_,
      c32(access_count_),
      ir_.getInt8(static_cast<std::uint8_t>(mode_ != user_mode && !user_transfer)),
      ir_.getInt8(0)};
  std::vector<llvm::Type *> types;
  types.reserve(arguments.size());
  for (auto *argument : arguments) { types.push_back(argument->getType()); }
  auto *type = llvm::FunctionType::get(ir_.getInt64Ty(), types, false);
  auto *callee = load(ir_.getPtrTy(), offsetof(Runtime, virtual_access));
  auto invoke = [&]() {
    auto *call = ir_.CreateCall(type, callee, arguments);
    for (const auto index : {2U, 10U, 11U}) { call->addParamAttr(index, llvm::Attribute::ZExt); }
    return call;
  };
  auto *probe = invoke();
  auto *source = ir_.GetInsertBlock();
  auto *retry = block("virtual.io");
  auto *completed = block("virtual.result");
  cold_branch(ir_.CreateICmpNE(load(ir_.getInt32Ty(), offsetof(Runtime, signal)),
                               c32(static_cast<unsigned>(Signal::mmu_callback))),
              completed,
              retry);
  ir_.SetInsertPoint(retry);
  materialize(values);
  store(c32(0), offsetof(Runtime, signal));
  arguments.back() = ir_.getInt8(1);
  auto *slow = invoke();
  auto *retried = ir_.GetInsertBlock();
  ir_.CreateBr(completed);
  ir_.SetInsertPoint(completed);
  auto *result = ir_.CreatePHI(ir_.getInt64Ty(), 2);
  result->addIncoming(probe, source);
  result->addIncoming(slow, retried);
  auto *accepted = block("virtual.accepted");
  auto *failed = block("virtual.failed");
  cold_branch(ir_.CreateICmpEQ(ir_.CreateLShr(result, c64(32)), c64(0)), accepted, failed);
  ir_.SetInsertPoint(failed);
  finish_exit(values,
              load(ir_.getInt32Ty(), offsetof(Runtime, signal)),
              load(ir_.getInt32Ty(), offsetof(Runtime, address)));
  ir_.SetInsertPoint(accepted);
  auto *signal = load(ir_.getInt32Ty(), offsetof(Runtime, signal));
  pending_signal_ = ir_.CreateSelect(ir_.CreateICmpEQ(signal, c32(0)), previous_signal, signal);
  return ir_.CreateTrunc(result, ir_.getInt32Ty());
}

void Lowering::fetch_instruction(Values &values, llvm::Value *address, unsigned width) {
  if ((variant_.mapping.control & 1) == 0 ||
      (direct_mode_ && llvm::isa<llvm::ConstantInt>(address))) {
    return;
  }
  const auto *constant = llvm::dyn_cast<llvm::ConstantInt>(address);
  if (verified_fetch_ && constant != nullptr &&
      indices_.contains(static_cast<std::uint32_t>(constant->getZExtValue()))) {
    return;
  }
  auto *type = llvm::FunctionType::get(ir_.getInt32Ty(),
                                       {ir_.getPtrTy(),
                                        ir_.getInt32Ty(),
                                        ir_.getInt8Ty(),
                                        ir_.getInt32Ty(),
                                        ir_.getInt64Ty(),
                                        ir_.getInt8Ty()},
                                       false);
  auto *callee = load(ir_.getPtrTy(), offsetof(Runtime, fetch));
  auto *read = callback_address(CallbackBinding::Role::read);
  auto invoke = [&](unsigned callbacks) {
    auto *call = ir_.CreateCall(
        type,
        callee,
        {runtime_, address, ir_.getInt8(width), c32(mode_), read, ir_.getInt8(callbacks)});
    for (const auto index : {2U, 5U}) { call->addParamAttr(index, llvm::Attribute::ZExt); }
    return call;
  };
  auto *probe = invoke(0);
  auto *source = ir_.GetInsertBlock();
  auto *retry = block("fetch.io");
  auto *completed = block("fetch.result");
  cold_branch(
      ir_.CreateICmpNE(probe, c32(static_cast<unsigned>(Signal::mmu_callback))), completed, retry);
  ir_.SetInsertPoint(retry);
  materialize(values);
  store(c32(0), offsetof(Runtime, signal));
  auto *slow = invoke(1);
  auto *retried = ir_.GetInsertBlock();
  ir_.CreateBr(completed);
  ir_.SetInsertPoint(completed);
  auto *signal = ir_.CreatePHI(ir_.getInt32Ty(), 2);
  signal->addIncoming(probe, source);
  signal->addIncoming(slow, retried);
  auto *accepted = block("fetch.accepted");
  auto *failed = block("fetch.failed");
  cold_branch(ir_.CreateOr(ir_.CreateICmpEQ(signal, c32(0)),
                           ir_.CreateICmpEQ(signal, c32(static_cast<unsigned>(Signal::yielded)))),
              accepted,
              failed);
  ir_.SetInsertPoint(failed);
  finish_exit(values, signal, load(ir_.getInt32Ty(), offsetof(Runtime, address)));
  ir_.SetInsertPoint(accepted);
  pending_signal_ = signal;
}

llvm::Value *
Lowering::layout_contains(const RegionLayout &region, llvm::Value *address, unsigned width) {
  const auto tcm = tcm_range(tcm_register(variant_.mapping, region.space));
  const auto base = region.address + (region.space == Memory::Space::bus ? 0U : tcm.base);
  auto *wide_address = ir_.CreateZExt(address, ir_.getInt64Ty());
  // Unsigned underflow rejects addresses below the region in the same compare.
  auto *offset = ir_.CreateSub(wide_address, c64(base));
  auto *within =
      region.size < width ? ir_.getFalse() : ir_.CreateICmpULE(offset, c64(region.size - width));
  if (region.space == Memory::Space::bus) {
    for (const auto space : {Memory::Space::itcm, Memory::Space::dtcm}) {
      const auto overlay = tcm_range(tcm_register(variant_.mapping, space));
      if (overlay.size == 0) { continue; }
      within = ir_.CreateAnd(
          within, ir_.CreateICmpUGE(ir_.CreateSub(address, c32(overlay.base)), c32(overlay.size)));
    }
  }
  return within;
}

bool Lowering::use_view() const {
  const auto &instruction = code_[indices_.at(emitting_pc_)];
  const bool user_transfer =
      instruction.operation == Operation::single && (instruction.word & 0x01200000) == 0x00200000;
  return direct_mode_ && !user_transfer;
}

llvm::Value *Lowering::access(
    Values &values, llvm::Value *address, unsigned width, unsigned operation, llvm::Value *value) {
  if (use_view()) { return view_access(address, width, operation, value); }
  if (operation == 2 || variant_.layout.empty() || (variant_.mapping.control & 1) != 0) {
    return slow_access(values, address, width, operation, value);
  }
  auto *previous_signal = pending_signal_;
  auto *merged = block("memory.result");
  llvm::IRBuilder<> phi_builder(merged);
  auto *result = phi_builder.CreatePHI(ir_.getInt32Ty(), unsigned(variant_.layout.size() + 1));
  auto *signal = phi_builder.CreatePHI(ir_.getInt32Ty(), unsigned(variant_.layout.size() + 1));
  std::vector<std::size_t> order;
  order.reserve(variant_.layout.size());
  for (std::size_t index = 0; index < variant_.layout.size(); ++index) { order.push_back(index); }
  std::ranges::stable_sort(order, {}, [&](std::size_t index) {
    const auto &region = variant_.layout[index];
    return std::pair{region.space == Memory::Space::bus,
                     !region.readable || !region.writable || region.executable};
  });
  for (const auto index : order) {
    const auto &region = variant_.layout[index];
    const auto tcm = tcm_range(tcm_register(variant_.mapping, region.space));
    if (region.space != Memory::Space::bus && tcm.size == 0) { continue; }
    auto *mapped = block("memory.direct");
    auto *next = block("memory.next");
    auto *wide_address = ir_.CreateZExt(address, ir_.getInt64Ty());
    auto *within = layout_contains(region, address, width);
    ir_.CreateCondBr(within, mapped, next);
    ir_.SetInsertPoint(mapped);
    const bool allowed = operation == 0 ? region.readable : region.writable;
    guard(ir_.getInt1(allowed), values, Signal::external_abort, address);
    auto *descriptor = ir_.CreateGEP(ir_.getInt8Ty(), direct_, c64(index * sizeof(DirectRegion)));
    if (operation == 1) {
      auto *safe = ir_.CreateLoad(
          ir_.getInt32Ty(),
          ir_.CreateGEP(ir_.getInt8Ty(), descriptor, c64(offsetof(DirectRegion, safe_write))));
      auto *write = block("memory.store");
      ir_.CreateCondBr(ir_.CreateICmpNE(safe, c32(0)), write, next);
      ir_.SetInsertPoint(write);
    }
    auto *bias = ir_.CreateLoad(ir_.getInt64Ty(), descriptor);
    auto *pointer = ir_.CreateIntToPtr(ir_.CreateAdd(bias, wide_address), ir_.getPtrTy());
    auto *type = ir_.getIntNTy(width * 8);
    llvm::Value *loaded = c32(0);
    const bool swap_endian =
        ((variant_.mapping.control & 0x80) != 0) != (std::endian::native == std::endian::big);
    if (operation == 0) {
      loaded = ir_.CreateAlignedLoad(type, pointer, llvm::Align(1));
      if (swap_endian && width > 1) {
        loaded = ir_.CreateIntrinsic(llvm::Intrinsic::bswap, {type}, {loaded});
      }
      loaded = ir_.CreateZExtOrTrunc(loaded, ir_.getInt32Ty());
    } else {
      auto *stored = ir_.CreateTruncOrBitCast(value, type);
      if (swap_endian && width > 1) {
        stored = ir_.CreateIntrinsic(llvm::Intrinsic::bswap, {type}, {stored});
      }
      ir_.CreateAlignedStore(stored, pointer, llvm::Align(1));
    }
    result->addIncoming(loaded, ir_.GetInsertBlock());
    signal->addIncoming(previous_signal, ir_.GetInsertBlock());
    ir_.CreateBr(merged);
    ir_.SetInsertPoint(next);
  }
  auto *dynamic = slow_access(values, address, width, operation, value);
  result->addIncoming(dynamic, ir_.GetInsertBlock());
  signal->addIncoming(pending_signal_, ir_.GetInsertBlock());
  ir_.CreateBr(merged);
  ir_.SetInsertPoint(merged);
  pending_signal_ = signal;
  return result;
}

llvm::Value *Lowering::mapped_access(llvm::Value *address,
                                     unsigned width,
                                     llvm::Value *base,
                                     unsigned operation,
                                     llvm::Value *value) {
  auto *pointer = ir_.CreateIntToPtr(ir_.CreateAdd(base, ir_.CreateZExt(address, ir_.getInt64Ty())),
                                     ir_.getPtrTy());
  auto *type = ir_.getIntNTy(width * 8);
  const bool swap_endian =
      ((variant_.mapping.control & 0x80) != 0) != (std::endian::native == std::endian::big);
  llvm::Value *stored = ir_.CreateTruncOrBitCast(value, type);
  if (operation != 0 && swap_endian && width > 1) {
    stored = ir_.CreateIntrinsic(llvm::Intrinsic::bswap, {type}, {stored});
  }
  llvm::Value *loaded = c32(0);
  if (operation == 0) {
    auto *read = ir_.CreateAlignedLoad(type, pointer, llvm::Align(1));
    read->setVolatile(true);
    loaded = read;
  } else if (operation == 1) {
    auto *write = ir_.CreateAlignedStore(stored, pointer, llvm::Align(1));
    write->setVolatile(true);
  } else {
    // The owner transaction is indivisible with respect to callbacks. Guest
    // alignment has already selected an aligned byte/word native transaction.
    auto *atomic = ir_.CreateAtomicRMW(llvm::AtomicRMWInst::Xchg,
                                       pointer,
                                       stored,
                                       llvm::MaybeAlign(width),
                                       llvm::AtomicOrdering::SequentiallyConsistent);
    atomic->setVolatile(true);
    loaded = atomic;
  }
  if (operation != 1 && swap_endian && width > 1) {
    loaded = ir_.CreateIntrinsic(llvm::Intrinsic::bswap, {type}, {loaded});
  }
  return ir_.CreateZExtOrTrunc(loaded, ir_.getInt32Ty());
}

void Lowering::external_abort(llvm::Value *address) {
  // ARM926 DDI 0198E table 3-10 reports the final MVA of the aborted burst,
  // split at a 1KB boundary. Keep this work entirely on the real abort edge.
  auto *far = access_first_;
  if (access_count_ > 1) {
    constexpr std::uint32_t burst_mask = 0xfffffc00;
    constexpr std::uint32_t last_word = 0x3fc;
    auto *first_page = ir_.CreateAnd(access_first_, c32(burst_mask));
    auto *last = ir_.CreateAdd(access_first_, c32((access_count_ - 1) * 4));
    auto *same_page = ir_.CreateICmpEQ(ir_.CreateAnd(last, c32(burst_mask)), first_page);
    auto *first_end =
        ir_.CreateSelect(same_page, last, ir_.CreateOr(access_first_, c32(last_word)));
    far = ir_.CreateSelect(
        ir_.CreateICmpEQ(ir_.CreateAnd(address, c32(burst_mask)), first_page), first_end, last);
  }
  auto *helper = module_.getFunction("armv5.external.abort");
  if (helper == nullptr) {
    auto *type =
        llvm::FunctionType::get(ir_.getVoidTy(), {ir_.getPtrTy(), ir_.getInt32Ty()}, false);
    helper = llvm::Function::Create(
        type, llvm::GlobalValue::InternalLinkage, "armv5.external.abort", module_);
    helper->addFnAttr(llvm::Attribute::NoInline);
    helper->addFnAttr(llvm::Attribute::Cold);
    helper->addFnAttr(llvm::Attribute::NoUnwind);
    llvm::IRBuilder<> body(llvm::BasicBlock::Create(context_, "entry", helper));
    auto *status = body.CreateGEP(
        body.getInt8Ty(),
        helper->getArg(0),
        c64(offsetof(Runtime, system) + offsetof(Registers::System, data_fault_status)));
    auto *fault_address =
        body.CreateGEP(body.getInt8Ty(),
                       helper->getArg(0),
                       c64(offsetof(Runtime, system) + offsetof(Registers::System, fault_address)));
    body.CreateStore(c32(8), status);
    body.CreateStore(helper->getArg(1), fault_address);
    body.CreateRetVoid();
  }
  ir_.CreateCall(helper, {runtime_, far});
}

bool Lowering::load_exchange() const {
  return (variant_.mapping.control & 0x8000) == 0;
}

void Lowering::alignment(Values &values, llvm::Value *address, unsigned width) {
  if (width == 1 || (variant_.mapping.control & 2) == 0) { return; }
  guard(ir_.CreateICmpEQ(ir_.CreateAnd(address, c32(width - 1)), c32(0)),
        values,
        Signal::alignment_abort,
        address);
}

void Lowering::swap_memory(const Instruction &instruction, Values &values) {
  const auto word = instruction.word;
  const auto base_index = (word >> 16) & 15;
  const auto destination = (word >> 12) & 15;
  if (base_index == 15 || destination == 15 || (word & 15) == 15 || base_index == destination ||
      base_index == (word & 15)) {
    refuse(image_.identity, instruction.pc, "unpredictable SWP register overlap/PC");
  }
  auto *base = values.r[base_index];
  const unsigned width = (word & 0x00400000) != 0 ? 1 : 4;
  access_first_ = base;
  access_count_ = 1;
  alignment(values, base, width);
  auto *address = width == 4 ? ir_.CreateAnd(base, c32(arm_pc_mask)) : base;
  auto *loaded = access(values, address, width, 2, values.r[word & 15]);
  if (width == 4) {
    loaded =
        ir_.CreateIntrinsic(llvm::Intrinsic::fshr,
                            {ir_.getInt32Ty()},
                            {loaded, loaded, ir_.CreateMul(ir_.CreateAnd(base, c32(3)), c32(8))});
  }
  values.r[destination] = loaded;
}

Lowering::Transfer Lowering::transfer_plan(const Instruction &instruction) {
  const auto word = instruction.word;
  const auto base = (word >> 16) & 15;
  const auto destination = (word >> 12) & 15;
  const bool extra = instruction.operation == Operation::extra;
  const unsigned kind = (word >> 5) & 3;
  const bool pair = extra && (word & 0x00100000) == 0 && kind >= 2;
  const bool reading = pair ? kind == 2 : (word & 0x00100000) != 0;
  const bool pre = (word & 0x01000000) != 0;
  const bool writeback = !pre || (word & 0x00200000) != 0;
  const bool register_offset = extra ? (word & 0x00400000) == 0 : (word & 0x02000000) != 0;
  unsigned width = (word & 0x00400000) != 0 ? 1 : 4;
  if (extra) {
    width = kind == 2 ? 1 : 2;
    if (pair) { width = 4; }
  }
  return {.base = base,
          .destination = destination,
          .width = width,
          .count = pair ? 2U : 1U,
          .extra = extra,
          .reading = reading,
          .pre = pre,
          .up = (word & 0x00800000) != 0,
          .writeback = writeback,
          .register_offset = register_offset,
          .sign_extend = extra && !pair && kind >= 2};
}

void Lowering::validate_transfer(const Instruction &instruction, const Transfer &plan) const {
  const auto offset_register = instruction.word & 15;
  const bool pair = plan.count == 2;
  const bool base_overlap =
      plan.base == plan.destination || (pair && plan.base == plan.destination + 1);
  if (plan.writeback && (plan.base == 15 || ((plan.reading || pair) && base_overlap))) {
    refuse(image_.identity, instruction.pc, "unpredictable load/store writeback overlap/PC");
  }
  if (plan.register_offset && offset_register == 15) {
    refuse(image_.identity, instruction.pc, "unpredictable transfer PC offset");
  }
  if (pair && plan.reading && plan.register_offset &&
      (offset_register == plan.destination || offset_register == plan.destination + 1)) {
    refuse(image_.identity, instruction.pc, "unpredictable doubleword index/destination overlap");
  }
}

llvm::Value *Lowering::transfer_offset(const Instruction &instruction,
                                       const Values &values,
                                       const Transfer &plan) {
  const auto word = instruction.word;
  if (plan.extra) {
    return plan.register_offset ? values.r[word & 15]
                                : c32(((word >> 4) & high_offset_mask) | (word & 15));
  }
  if (plan.register_offset) {
    return shift(values.r[word & 15],
                 (word >> 5) & 3,
                 c32((word >> 7) & shift_count_mask),
                 true,
                 flag(values.status, status_c))
        .value;
  }
  return c32(word & transfer_offset_mask);
}

void Lowering::memory(const Instruction &instruction, Values &values) {
  if (instruction.operation == Operation::swap) {
    swap_memory(instruction, values);
    return;
  }
  const auto plan = transfer_plan(instruction);
  validate_transfer(instruction, plan);
  auto *base = reg(instruction, values, plan.base);
  auto *offset = transfer_offset(instruction, values, plan);
  auto *adjusted = plan.up ? ir_.CreateAdd(base, offset) : ir_.CreateSub(base, offset);
  auto *address = plan.pre ? adjusted : base;
  access_first_ = address;
  access_count_ = plan.count;
  alignment(values, address, plan.width);
  if (plan.extra && plan.width > 1) {
    constexpr std::uint32_t word_mask = 3;
    constexpr std::uint32_t doubleword_mask = 7;
    constexpr std::uint32_t halfword_mask = 1;
    const auto pair_mask =
        image_.options.doubleword_alignment == CompileOptions::DoublewordAlignment::word
            ? word_mask
            : doubleword_mask;
    const auto mask = plan.count == 2 ? pair_mask : halfword_mask;
    guard(ir_.CreateICmpEQ(ir_.CreateAnd(address, c32(mask)), c32(0)),
          values,
          Signal::unsupported,
          address);
  }
  auto *aligned = plan.width == 4 ? ir_.CreateAnd(address, c32(arm_pc_mask)) : address;
  for (unsigned index = 0; index < plan.count; ++index) {
    auto *access_address = index == 0 ? aligned : ir_.CreateAdd(aligned, c32(4));
    auto *value = reg(instruction, values, plan.destination + index);
    auto *loaded = access(values, access_address, plan.width, plan.reading ? 0 : 1, value);
    if (!plan.reading) { continue; }
    if (plan.width == 4 && plan.count == 1) {
      loaded = ir_.CreateIntrinsic(
          llvm::Intrinsic::fshr,
          {ir_.getInt32Ty()},
          {loaded, loaded, ir_.CreateMul(ir_.CreateAnd(address, c32(3)), c32(8))});
    }
    if (plan.sign_extend) {
      loaded =
          ir_.CreateSExt(ir_.CreateTrunc(loaded, ir_.getIntNTy(plan.width * 8)), ir_.getInt32Ty());
    }
    values.r[plan.destination + index] = loaded;
  }
  if (plan.writeback) { values.r[plan.base] = adjusted; }
}

bool Lowering::multiple_user_bank(const Instruction &instruction) const {
  const auto word = instruction.word;
  constexpr std::uint32_t list_mask = 0xffff;
  const auto list = word & list_mask;
  const auto base_index = (word >> 16) & 15;
  const bool reading = (word & 0x00100000) != 0;
  const bool writeback = (word & 0x00200000) != 0;
  const bool user = (word & 0x00400000) != 0 && !exception_return(instruction);
  if ((word & 0x00400000) != 0 && (mode_ == user_mode || mode_ == system_mode)) {
    refuse(image_.identity, instruction.pc, "unpredictable user-bank transfer in User/System mode");
  }
  if (user && writeback) {
    refuse(image_.identity, instruction.pc, "unpredictable user-bank transfer with writeback");
  }
  if (writeback && (list & (1U << base_index)) != 0 &&
      (reading || unsigned(std::countr_zero(list)) != base_index)) {
    refuse(image_.identity, instruction.pc, "unpredictable/unknown multiple writeback overlap");
  }
  return user;
}

void Lowering::multiple(const Instruction &instruction, Values &values) {
  const auto word = instruction.word;
  constexpr std::uint32_t list_mask = 0xffff;
  const auto list = word & list_mask;
  const auto count = unsigned(std::popcount(list));
  const auto base_index = (word >> 16) & 15;
  const bool reading = (word & 0x00100000) != 0;
  const bool writeback = (word & 0x00200000) != 0;
  const bool user = multiple_user_bank(instruction);
  const bool up = (word & 0x00800000) != 0;
  const bool pre = (word & 0x01000000) != 0;
  auto *base = values.r[base_index];
  // ARMv5 multiple transfers ignore address bits 1:0 when alignment checking is off.
  auto *start = up ? ir_.CreateAdd(base, c32(pre ? 4 : 0))
                   : ir_.CreateSub(base, c32((count * 4) - (pre ? 0 : 4)));
  access_first_ = start;
  access_count_ = count;
  alignment(values, start, 4);
  start = ir_.CreateAnd(start, c32(arm_pc_mask));
  unsigned offset = 0;
  for (unsigned index = 0; index < 16; ++index) {
    if ((list & (1U << index)) == 0) { continue; }
    auto *address = ir_.CreateAdd(start, c32(offset));
    auto *stored = user && index != 15 ? user_reg(values, index) : reg(instruction, values, index);
    auto *loaded = access(values, address, 4, reading ? 0 : 1, stored);
    if (reading) {
      if (user) {
        set_user_reg(values, index, loaded);
      } else {
        values.r[index] = loaded;
      }
    }
    offset += 4;
  }
  if (writeback) {
    values.r[base_index] =
        up ? ir_.CreateAdd(base, c32(count * 4)) : ir_.CreateSub(base, c32(count * 4));
  }
}
} // namespace armv5::detail
