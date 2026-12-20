// SPDX-License-Identifier: GPL-3.0-only
#include "lower.hpp"
#include "runtime.hpp"

#include <cstddef>
#include <cstdint>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Intrinsics.h>
#include <optional>

namespace armv5::detail {
namespace {
constexpr std::uint32_t immediate_bit = 0x02000000, flags_bit = 0x00100000,
                        decrement_mask = 0xfff00fff, decrement_one = 0xe2500001;

bool operand_independent(std::uint32_t word, unsigned counter) {
  if ((word & immediate_bit) != 0) { return true; }
  if ((word & 15) == counter) { return false; }
  if ((word & 0x10) != 0) { return ((word >> 8) & 15) != counter; }
  // RRX observes carry from the previous SUBS, unlike the other non-S shifts.
  constexpr std::uint32_t shift_mask = 0xff0;
  constexpr std::uint32_t rrx = 0x60;
  return (word & shift_mask) != rrx;
}

bool independent(const Instruction &instruction, unsigned counter) {
  const auto word = instruction.word;
  if (instruction.terminates || (word >> condition_shift) != 14) { return false; }
  switch (instruction.operation) {
    case Operation::alu: {
      const auto opcode = (word >> opcode_shift) & 15;
      if ((word & flags_bit) != 0 || (opcode >= 5 && opcode <= 11)) { return false; }
      const bool moves = opcode == 13 || opcode == 15;
      return ((word >> 12) & 15) != counter && (moves || ((word >> 16) & 15) != counter) &&
             operand_independent(word, counter);
    }
    case Operation::multiply:
      return (word & flags_bit) == 0 && ((word >> 16) & 15) != counter &&
             ((word >> 8) & 15) != counter && (word & 15) != counter &&
             ((word & 0x00200000) == 0 || ((word >> 12) & 15) != counter);
    case Operation::single:
      // A single-transfer register offset has the opposite immediate encoding.
      return ((word >> 16) & 15) != counter && ((word >> 12) & 15) != counter &&
             operand_independent(word ^ immediate_bit, counter);
    default: return false;
  }
}
} // namespace

std::optional<unsigned> Lowering::loop_counter(const Block &body) const {
  if (body.end - body.first < 2) { return std::nullopt; }
  const auto &last = code_[body.end - 1];
  const auto word = code_[body.end - 2].word;
  const auto counter = (word >> 12) & 15;
  if (code_[body.end - 2].operation != Operation::alu || last.operation != Operation::branch ||
      last.link || last.exchange || (last.word >> condition_shift) != 1 ||
      last.target != code_[body.first].pc || (word & decrement_mask) != decrement_one ||
      ((word >> 16) & 15) != counter || counter == 15) {
    return std::nullopt;
  }
  for (auto index = body.first; index < body.end - 2; ++index) {
    if (!independent(code_[index], counter)) { return std::nullopt; }
  }
  return counter;
}

llvm::Value *Lowering::decrement_flags(llvm::Value *status, llvm::Value *result) {
  constexpr std::uint32_t all_ones = 0xffffffff;
  constexpr std::uint32_t signed_max = 0x7fffffff;
  auto *flags = ir_.CreateAnd(result, c32(status_n));
  flags = ir_.CreateOr(flags,
                       ir_.CreateSelect(ir_.CreateICmpEQ(result, c32(0)), c32(status_z), c32(0)));
  flags = ir_.CreateOr(
      flags, ir_.CreateSelect(ir_.CreateICmpNE(result, c32(all_ones)), c32(status_c), c32(0)));
  flags = ir_.CreateOr(
      flags, ir_.CreateSelect(ir_.CreateICmpEQ(result, c32(signed_max)), c32(status_v), c32(0)));
  return ir_.CreateOr(ir_.CreateAnd(status, c32(~nzcv_mask)), flags);
}

Values Lowering::observable_values(Values values) {
  if (!loop_prefix_) { return values; }
  const auto &prefix = *loop_prefix_;
  values.instructions =
      ir_.CreateAdd(values.instructions, ir_.CreateMul(prefix.completed, c64(prefix.instructions)));
  values.cycles = ir_.CreateAdd(values.cycles, ir_.CreateMul(prefix.completed, c64(prefix.cycles)));
  auto *counter =
      ir_.CreateSub(values.r[prefix.counter], ir_.CreateTrunc(prefix.completed, ir_.getInt32Ty()));
  values.r[prefix.counter] = counter;
  values.status = ir_.CreateSelect(ir_.CreateICmpEQ(prefix.completed, c64(0)),
                                   values.status,
                                   decrement_flags(values.status, counter));
  return values;
}

void Lowering::loop_grant(Block &body) {
  if (translations_ != nullptr && !verified_fetch_) { return; }
  if (image_.options.stable_polling && !thumb_ && !direct_mode_ &&
      image_.options.callbacks.empty()) {
    stable_poll_grant(body);
  }
  const auto counter = loop_counter(body);
  if (!counter) { return; }
  const auto initial = body.head.values;
  const auto instructions = body.end - body.first;
  auto *turns =
      ir_.CreateUDiv(ir_.CreateSub(instruction_bound_, initial.instructions), c64(instructions));
  auto *cycle_turns = ir_.CreateUDiv(ir_.CreateSub(cycle_bound_, initial.cycles), c64(body.cycles));
  auto *count = ir_.CreateZExt(initial.r[*counter], ir_.getInt64Ty());
  count = ir_.CreateSelect(ir_.CreateICmpEQ(count, c64(0)), c64(std::uint64_t{1} << 32), count);
  turns = ir_.CreateIntrinsic(llvm::Intrinsic::umin, {ir_.getInt64Ty()}, {turns, cycle_turns});
  turns = ir_.CreateIntrinsic(llvm::Intrinsic::umin, {ir_.getInt64Ty()}, {turns, count});
  auto *fits =
      ir_.CreateAnd(ir_.CreateICmpNE(turns, c64(0)),
                    ir_.CreateAnd(ir_.CreateICmpULT(initial.instructions, instruction_bound_),
                                  ir_.CreateICmpULT(initial.cycles, cycle_bound_)));
  auto *fallback = block("grant.exact");
  auto *done = block("grant.done");
  auto loop = join("grant.loop");
  llvm::IRBuilder<> builder(loop.block);
  auto *remaining = builder.CreatePHI(ir_.getInt64Ty(), 2);
  remaining->addIncoming(turns, ir_.GetInsertBlock());
  incoming(loop, initial, ir_.GetInsertBlock());
  cold_branch(fits, loop.block, fallback);
  ir_.SetInsertPoint(loop.block);
  auto values = loop.values;
  loop_prefix_ = {.counter = *counter,
                  .instructions = instructions,
                  .cycles = body.cycles,
                  .completed = ir_.CreateSub(turns, remaining)};
  admitted_path_ = true;
  for (auto index = body.first; index < body.end - 2; ++index) {
    emit_instruction(code_[index], values);
  }
  loop_prefix_.reset();
  auto carried = values;
  carried.instructions = initial.instructions;
  carried.cycles = initial.cycles;
  auto *next = ir_.CreateSub(remaining, c64(1));
  remaining->addIncoming(next, ir_.GetInsertBlock());
  incoming(loop, carried, ir_.GetInsertBlock());
  ir_.CreateCondBr(ir_.CreateICmpNE(next, c64(0)), loop.block, done);
  ir_.SetInsertPoint(done);
  values.r[*counter] = ir_.CreateSub(initial.r[*counter], ir_.CreateTrunc(turns, ir_.getInt32Ty()));
  values.status = decrement_flags(initial.status, values.r[*counter]);
  values.instructions =
      ir_.CreateAdd(initial.instructions, ir_.CreateMul(turns, c64(instructions)));
  values.cycles = ir_.CreateAdd(initial.cycles, ir_.CreateMul(turns, c64(body.cycles)));
  auto *complete = block("grant.complete");
  auto *partial = block("grant.partial");
  ir_.CreateCondBr(ir_.CreateICmpEQ(values.r[*counter], c32(0)), complete, partial);
  admitted_path_ = false;
  ir_.SetInsertPoint(partial);
  edge(values, code_[body.first].pc);
  ir_.SetInsertPoint(complete);
  values.cycles = ir_.CreateSub(values.cycles, c64(2)); // Final BNE is not taken.
  edge(values, code_[body.end - 1].next());
  ir_.SetInsertPoint(fallback);
}

void Lowering::stable_poll_grant(Block &body) {
  constexpr std::uint32_t load_mask = 0xff700000;
  constexpr std::uint32_t load_word = 0xe5100000;
  constexpr std::uint32_t halfword_mask = 0xff7000f0;
  constexpr std::uint32_t load_halfword = 0xe15000b0;
  constexpr std::uint32_t test_mask = 0xfff0f000;
  constexpr std::uint32_t tst_immediate = 0xe3100000;
  constexpr unsigned int registers_mask = 15;
  constexpr unsigned int address_bits = 16;
  constexpr unsigned int destination_bits = 12;
  constexpr std::uint32_t offset_mask = 0xfff;
  constexpr std::uint32_t up = 1U << 23;
  constexpr unsigned int steps = 3;
  if (body.end - body.first != steps) { return; }
  const auto &load_op = code_[body.first];
  const auto &test_op = code_[body.first + 1];
  const auto &branch = code_[body.end - 1];
  const auto predicate = branch.word >> condition_shift;
  const auto base = (load_op.word >> address_bits) & registers_mask;
  const auto destination = (load_op.word >> destination_bits) & registers_mask;
  const bool word =
      load_op.operation == Operation::single && (load_op.word & load_mask) == load_word;
  const bool halfword =
      load_op.operation == Operation::extra && (load_op.word & halfword_mask) == load_halfword;
  if ((!word && !halfword) || test_op.operation != Operation::alu ||
      (test_op.word & test_mask) != tst_immediate ||
      ((test_op.word >> address_bits) & registers_mask) != destination || base == destination ||
      base == registers_mask || destination == registers_mask ||
      branch.operation != Operation::branch || branch.link || branch.exchange ||
      branch.target != load_op.pc || predicate > 1) {
    return;
  }

  const auto initial = body.head.values;
  auto *turns = ir_.CreateUDiv(ir_.CreateSub(instruction_bound_, initial.instructions), c64(steps));
  auto *cycles = ir_.CreateUDiv(ir_.CreateSub(cycle_bound_, initial.cycles), c64(body.cycles));
  turns = ir_.CreateIntrinsic(llvm::Intrinsic::umin, {ir_.getInt64Ty()}, {turns, cycles});
  auto *enough =
      ir_.CreateAnd(ir_.CreateICmpUGE(turns, c64(2)),
                    ir_.CreateAnd(ir_.CreateICmpULT(initial.instructions, instruction_bound_),
                                  ir_.CreateICmpULT(initial.cycles, cycle_bound_)));
  const auto callback_offset =
      halfword ? offsetof(Runtime, poll_halfword) : offsetof(Runtime, poll_word);
  auto *callback = load(ir_.getPtrTy(), callback_offset);
  auto *offer = block("poll.offer");
  auto *fallback = block("poll.ordinary");
  cold_branch(ir_.CreateAnd(enough, ir_.CreateIsNotNull(callback)), offer, fallback);
  ir_.SetInsertPoint(offer);
  materialize(initial);
  const auto offset = halfword ? ((load_op.word >> 4) & high_offset_mask) | (load_op.word & 0x0fU)
                               : load_op.word & offset_mask;
  auto *address = (load_op.word & up) != 0 ? ir_.CreateAdd(initial.r[base], c32(offset))
                                           : ir_.CreateSub(initial.r[base], c32(offset));
  auto *type = llvm::FunctionType::get(
      ir_.getInt64Ty(),
      {ir_.getPtrTy(), ir_.getInt32Ty(), ir_.getInt64Ty(), ir_.getInt64Ty()},
      false);
  auto *read = ir_.CreateCall(type, callback, {runtime_, address, c64(body.cycles), turns});
  auto final = initial;
  final.r[destination] = ir_.CreateTrunc(read, ir_.getInt32Ty());
  alu(test_op, final);
  auto *folded = block("poll.folded");
  cold_branch(ir_.CreateAnd(condition(predicate, final.status),
                            ir_.CreateICmpEQ(ir_.CreateLShr(read, c64(32)), c64(0))),
              folded,
              fallback);
  ir_.SetInsertPoint(folded);
  final.instructions = ir_.CreateAdd(initial.instructions, ir_.CreateMul(turns, c64(steps)));
  final.cycles = ir_.CreateAdd(initial.cycles, ir_.CreateMul(turns, c64(body.cycles)));
  final.r[15] = c32(load_op.pc);
  jump(body.head, final);
  ir_.SetInsertPoint(fallback);
}

} // namespace armv5::detail
