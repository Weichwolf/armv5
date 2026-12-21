// SPDX-License-Identifier: GPL-3.0-only
#include "image.hpp"
#include "lower.hpp"
#include "runtime.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Intrinsics.h>
#include <optional>
#include <span>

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
    if (translations_ != nullptr) { ram_poll_grant(body); }
    stable_poll_grant(body);
    bit_poll_grant(body);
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

namespace {
bool register_compare(const Instruction &op) {
  constexpr std::uint32_t compare_mask = 0x0ff0fff0;
  constexpr std::uint32_t compare = 0x01500000;
  return op.operation == Operation::alu && (op.word & compare_mask) == compare;
}
}

// The first CMP sets all four flags. Later conditional compares therefore
// produce the same result on each taken turn. A naturally aligned load fits
// in one translation granule, including both words of an LDRD.
void Lowering::ram_poll_grant(Block &body) {
  constexpr unsigned short_loop = 3;
  constexpr unsigned long_loop = 4;
  constexpr unsigned always = 14;
  constexpr unsigned pc = 15;
  constexpr unsigned word_bytes = 4;
  const auto count = body.end - body.first;
  if (count != short_loop && count != long_loop) { return; }
  const auto ops = std::span(code_).subspan(body.first, count);
  const auto &read = ops.front();
  const auto &branch = ops.back();
  if ((read.operation != Operation::extra && read.operation != Operation::single) ||
      (read.word >> condition_shift) != always || branch.operation != Operation::branch ||
      branch.link || branch.exchange || branch.target != read.pc ||
      (ops[1].word >> condition_shift) != always ||
      !std::ranges::all_of(ops.subspan(1, count - 2), register_compare)) {
    return;
  }
  const auto plan = transfer_plan(read);
  if (!plan.reading || plan.writeback || plan.register_offset || plan.width != word_bytes ||
      plan.base == pc || plan.destination + plan.count > pc ||
      (plan.base >= plan.destination && plan.base < plan.destination + plan.count)) {
    return;
  }
  auto final = body.head.values;
  auto *delta = transfer_offset(read, final, plan);
  auto *base = final.r[plan.base];
  auto *address = plan.up ? ir_.CreateAdd(base, delta) : ir_.CreateSub(base, delta);
  const auto [hit, bias] = cached_address(address, 0, mode_ != user_mode);
  const auto mask = (plan.count * word_bytes) - 1;
  auto *resident = ir_.CreateAnd(hit, ir_.CreateIsNull(ir_.CreateAnd(address, c32(mask))));
  auto *turns = ir_.CreateUDiv(ir_.CreateSub(instruction_bound_, final.instructions), c64(count));
  auto *cycles = ir_.CreateUDiv(ir_.CreateSub(cycle_bound_, final.cycles), c64(body.cycles));
  turns = ir_.CreateIntrinsic(llvm::Intrinsic::umin, {ir_.getInt64Ty()}, {turns, cycles});
  auto *within = ir_.CreateAnd(ir_.CreateICmpULT(final.instructions, instruction_bound_),
                               ir_.CreateICmpULT(final.cycles, cycle_bound_));
  auto *admit = ir_.CreateAnd(within, ir_.CreateICmpUGE(turns, c64(2)));
  auto *sample = block("ram.poll.sample");
  auto *fallback = block("ram.poll.ordinary");
  cold_branch(ir_.CreateAnd(resident, admit), sample, fallback);
  ir_.SetInsertPoint(sample);
  for (unsigned index = 0; index < plan.count; ++index) {
    auto *word = ir_.CreateAdd(address, c32(index * word_bytes));
    final.r[plan.destination + index] = mapped_access(word, word_bytes, bias, 0, c32(0));
  }
  for (const auto &op : ops.subspan(1, count - 2)) {
    auto *status = final.status;
    alu(op, final);
    final.status =
        ir_.CreateSelect(condition(op.word >> condition_shift, status), final.status, status);
  }
  auto *repeat = block("ram.poll.repeat");
  auto *done = block("ram.poll.exit");
  ir_.CreateCondBr(condition(branch.word >> condition_shift, final.status), repeat, done);
  ir_.SetInsertPoint(done);
  auto leave = final;
  leave.instructions = ir_.CreateAdd(final.instructions, c64(count));
  leave.cycles = ir_.CreateAdd(final.cycles, c64(body.cycles - 2));
  edge(leave, branch.next());
  ir_.SetInsertPoint(repeat);
  final.instructions = ir_.CreateAdd(final.instructions, ir_.CreateMul(turns, c64(count)));
  final.cycles = ir_.CreateAdd(final.cycles, ir_.CreateMul(turns, c64(body.cycles)));
  final.r[pc] = c32(read.pc);
  jump(body.head, final);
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

namespace {
struct BitLoop {
  unsigned port, source, selector, sample, expected;
  std::uint32_t offset;
};

constexpr unsigned rd(std::uint32_t word) {
  return (word >> 12) & 15;
}

constexpr unsigned rn(std::uint32_t word) {
  return (word >> 16) & 15;
}

bool self_move(std::uint32_t word) {
  constexpr std::uint32_t mask = 0xffff0ff0;
  constexpr std::uint32_t move = 0xe1a00000;
  return (word & mask) == move && rd(word) != 15 && rd(word) == (word & 15);
}

std::optional<BitLoop> bit_loop(std::span<const Instruction> ops) {
  // A register-selected bit of an unsigned halfword is compared with a
  // byte in memory. All operands that feed the next turn must be invariant.
  const auto port = ops[0].word;
  const auto byte = ops[1].word;
  const auto shift = ops[2].word;
  const auto mask = ops[3].word;
  const auto compare = ops[4].word;
  constexpr std::uint32_t transfer_mask = 0xfff00000;
  constexpr std::uint32_t add_byte = 0xe5d00000;
  constexpr std::uint32_t immediate_mask = 0xfff00fff;
  constexpr std::uint32_t half = 0xe1d000b0;
  constexpr std::uint32_t low = 0xe2000001;
  constexpr std::uint32_t shift_mask = 0xffff00f0;
  constexpr std::uint32_t asr = 0xe1a00050;
  constexpr std::uint32_t lsr = 0xe1a00030;
  constexpr std::uint32_t compare_mask = 0xfff0fff0;
  constexpr std::uint32_t cmp = 0xe1500000;
  if ((port & immediate_mask) != half || (byte & transfer_mask) != add_byte ||
      ((shift & shift_mask) != asr && (shift & shift_mask) != lsr) ||
      (mask & immediate_mask) != low || (compare & compare_mask) != cmp) {
    return {};
  }
  if ((shift & 15) != rd(port) || rn(mask) != rd(shift) || rn(compare) != rd(mask) ||
      (compare & 15) != rd(byte)) {
    return {};
  }
  const auto selector = (shift >> 8) & 15;
  const std::array inputs{rn(port), rn(byte), selector};
  const std::array outputs{rd(port), rd(byte), rd(shift), rd(mask)};
  if (std::ranges::contains(inputs, 15U) || std::ranges::contains(outputs, 15U) ||
      rd(port) == rd(byte) || rd(shift) == rd(byte) || rd(mask) == rd(byte)) {
    return {};
  }
  for (const auto reg : inputs) {
    if (std::ranges::contains(outputs, reg)) { return {}; }
  }
  constexpr std::uint32_t offset_mask = 0xfff;
  return BitLoop{.port = rn(port),
                 .source = rn(byte),
                 .selector = selector,
                 .sample = rd(port),
                 .expected = rd(byte),
                 .offset = byte & offset_mask};
}
}

void Lowering::bit_poll_grant(Block &body) {
  constexpr unsigned steps = 6;
  const auto &head = code_[body.first];
  auto end = body.end;
  auto period = body.cycles;
  // A separate entry at the first load can split a leading identity move
  // from the rest of the loop. Fold only from the actual back edge target.
  if (end == body.first + 1 && self_move(head.word)) {
    const auto next = heads_.find(head.next());
    if (next == heads_.end()) { return; }
    const auto &tail = blocks_[next->second];
    if (tail.first != end || tail.end - tail.first != steps) { return; }
    end = tail.end;
    period += tail.cycles;
  }
  const auto count = end - body.first;
  if (count != steps && count != steps + 1) { return; }
  const auto &branch = code_[end - 1];
  if ((count > steps && !self_move(head.word)) || branch.operation != Operation::branch ||
      branch.link || branch.exchange || (branch.word >> condition_shift) != 1 ||
      branch.target != head.pc) {
    return;
  }
  const auto ops = std::span(code_).subspan(end - steps, steps);
  const auto loop = bit_loop(ops);
  if (!loop) { return; }
  const auto initial = body.head.values;
  auto *turns = ir_.CreateUDiv(ir_.CreateSub(instruction_bound_, initial.instructions), c64(count));
  auto *cycles = ir_.CreateUDiv(ir_.CreateSub(cycle_bound_, initial.cycles), c64(period));
  turns = ir_.CreateIntrinsic(llvm::Intrinsic::umin, {ir_.getInt64Ty()}, {turns, cycles});
  auto *callback = load(ir_.getPtrTy(), offsetof(Runtime, poll_bit));
  auto *offer = block("bit.poll.offer");
  auto *fallback = block("bit.poll.ordinary");
  auto *within = ir_.CreateAnd(ir_.CreateICmpULT(initial.instructions, instruction_bound_),
                               ir_.CreateICmpULT(initial.cycles, cycle_bound_));
  auto *enough = ir_.CreateAnd(within, ir_.CreateICmpUGE(turns, c64(2)));
  cold_branch(ir_.CreateAnd(enough, ir_.CreateIsNotNull(callback)), offer, fallback);
  ir_.SetInsertPoint(offer);
  materialize(initial);
  auto *byte = ir_.CreateAdd(initial.r[loop->source], c32(loop->offset));
  auto *first = ir_.CreateAdd(initial.cycles, c64(count - steps));
  auto *word = ir_.getInt32Ty();
  auto *wide = ir_.getInt64Ty();
  auto *type =
      llvm::FunctionType::get(wide, {ir_.getPtrTy(), word, word, word, wide, wide, wide}, false);
  auto *read = ir_.CreateCall(type,
                              callback,
                              {runtime_,
                               initial.r[loop->port],
                               byte,
                               initial.r[loop->selector],
                               first,
                               c64(period),
                               turns});
  auto *taken = ir_.CreateLShr(read, c64(32));
  auto *folded = block("bit.poll.folded");
  cold_branch(ir_.CreateICmpNE(taken, c64(0)), folded, fallback);
  ir_.SetInsertPoint(folded);
  auto final = initial;
  final.r[loop->sample] = ir_.CreateZExt(ir_.CreateTrunc(read, ir_.getInt16Ty()), word);
  final.r[loop->expected] =
      ir_.CreateZExt(ir_.CreateTrunc(ir_.CreateLShr(read, c64(16)), ir_.getInt8Ty()), word);
  for (const auto &op : ops.subspan(2, 3)) { alu(op, final); }
  final.instructions = ir_.CreateAdd(initial.instructions, ir_.CreateMul(taken, c64(count)));
  final.cycles = ir_.CreateAdd(initial.cycles, ir_.CreateMul(taken, c64(period)));
  final.r[15] = c32(head.pc);
  jump(body.head, final);
  ir_.SetInsertPoint(fallback);
}

} // namespace armv5::detail
