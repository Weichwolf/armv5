// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "image.hpp"
#include "runtime.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/DIBuilder.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Value.h>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace armv5::detail {
inline constexpr unsigned condition_shift = 28, opcode_shift = 21, shift_count_mask = 31;
inline constexpr std::uint32_t high_offset_mask = 0xf0;
inline constexpr std::uint32_t status_n = 0x80000000, status_z = 0x40000000, status_c = 0x20000000,
                               status_v = 0x10000000, nz_mask = 0xc0000000, nzcv_mask = 0xf0000000,
                               flags_mask = 0xf8000000, mode_mask = 0x1f, arm_pc_mask = 0xfffffffc,
                               instruction_offset_mask = 0x00ffffff, immediate_mask = 0xff,
                               transfer_offset_mask = 0xfff;

enum class Operation : std::uint8_t {
  alu,
  branch,
  exchange,
  single,
  extra,
  multiple,
  mrs,
  msr,
  preload,
  swap,
  multiply,
  long_multiply,
  dsp_multiply,
  saturating,
  count_leading,
  software_interrupt,
  undefined,
  breakpoint,
  thumb_link_prefix,
  thumb_link_suffix,
  system_read,
  system_write
};

struct Instruction {
  std::uint32_t pc, word;
  Operation operation;
  unsigned cycles;
  bool terminates;
  unsigned size = 4;
  bool aligned_pc = false, link = false, exchange = false, continuation_only = false;
  std::uint32_t target = 0;

  [[nodiscard]] std::uint32_t next() const { return pc + size; }
};

struct Values {
  std::array<llvm::Value *, 16> r{};
  std::array<llvm::Value *, 7> user{};
  llvm::Value *status = nullptr, *spsr = nullptr, *instructions = nullptr, *cycles = nullptr;
};

struct Join {
  llvm::BasicBlock *block = nullptr;
  Values values;
};

struct Block {
  std::size_t first, end;
  std::uint64_t cycles, ahead_instructions = 0, ahead_cycles = 0;
  Join head, admitted;
};

struct Shifted {
  llvm::Value *value, *carry;
};

class Lowering {
public:
  Lowering(Image &image,
           const Variant &variant,
           llvm::Module &module,
           const std::string &name,
           const Unit &unit,
           llvm::DIBuilder &debug);
  void emit();

private:
  Image &image_;
  const Variant &variant_;
  llvm::Module &module_;
  llvm::LLVMContext &context_;
  llvm::IRBuilder<> ir_;
  llvm::Function *function_;
  std::uint32_t mode_;
  bool thumb_, direct_mode_;
  bool verified_fetch_;
  std::uint32_t unit_base_, unit_bytes_;
  [[nodiscard]] bool local_target(std::uint32_t address) const;
  bool admitted_path_ = false;
  std::uint32_t emitting_pc_ = 0;
  llvm::Value *runtime_, *instruction_bound_{nullptr}, *cycle_bound_{nullptr}, *direct_{nullptr};
  llvm::Value *view_base_ = nullptr, *translations_ = nullptr;
  std::pair<llvm::Value *, llvm::Value *>
  cached_address(llvm::Value *address, unsigned kind, bool privileged);
  llvm::Value *uncached_access(
      Values &values, llvm::Value *address, unsigned width, unsigned operation, llvm::Value *value);
  [[nodiscard]] bool use_view() const;
  llvm::Value *mapped_access(llvm::Value *address,
                             unsigned width,
                             llvm::Value *base,
                             unsigned operation,
                             llvm::Value *value);

  llvm::Value *
  view_access(llvm::Value *address, unsigned width, unsigned operation, llvm::Value *value) {
    return mapped_access(address, width, view_base_, operation, value);
  }

  llvm::Value *pending_signal_ = nullptr, *abort_base_ = nullptr;
  unsigned abort_register_ = 0, access_count_ = 1;
  llvm::Value *access_first_ = nullptr;
  Join exit_;
  llvm::Value *exit_signal_ = nullptr, *exit_address_ = nullptr;
  std::vector<Instruction> code_;
  std::map<std::uint32_t, std::size_t> indices_;
  std::vector<Block> blocks_;
  std::vector<Join> tails_;
  std::map<std::uint32_t, std::size_t> heads_;
  std::map<std::uint32_t, std::vector<std::size_t>> inline_calls_;
  std::optional<std::uint32_t> inline_return_;
  enum class TransferExit : std::uint8_t { within_unit, owner, yielded };
  [[nodiscard]] static bool return_instruction(const Instruction &instruction);
  void analyze_calls();
  bool inline_call(const Instruction &instruction, Values values);
  void return_transfer(Values values, bool exchange);
  void
  cold_transfer(Values values, llvm::Value *target, Signal prepared_signal = Signal::redispatch);
  void emit_cold_transfer(const Join &entry, Signal prepared_signal);
  void emit_indirect_transfer();
  Join owner_transfer_, yielded_transfer_, indirect_transfer_;
  llvm::PHINode *indirect_origin_ = nullptr;

  llvm::Value *c32(std::uint32_t value);
  llvm::Value *c64(std::uint64_t value);
  llvm::Value *field(std::size_t offset);
  llvm::Value *load(llvm::Type *type, std::size_t offset);
  void store(llvm::Value *value, std::size_t offset);
  llvm::BasicBlock *block(const llvm::Twine &name);
  void cold_branch(llvm::Value *condition, llvm::BasicBlock *ordinary, llvm::BasicBlock *cold);
  Join join(const llvm::Twine &name);
  static void incoming(Join &destination, const Values &values, llvm::BasicBlock *source);
  void jump(Join &destination, const Values &values);

  struct LoopPrefix {
    unsigned counter;
    std::uint64_t instructions, cycles;
    llvm::Value *completed;
  };

  std::optional<LoopPrefix> loop_prefix_;
  Values observable_values(Values values);
  llvm::Value *decrement_flags(llvm::Value *status, llvm::Value *result);
  [[nodiscard]] std::optional<unsigned> loop_counter(const Block &body) const;
  void loop_grant(Block &body);
  llvm::BasicBlock *poll_fallback_ = nullptr;
  [[nodiscard]] static bool poll_read(const Instruction &op);
  [[nodiscard]] std::size_t ram_poll_length(std::size_t first) const;
  void ram_poll_grant(Block &body);
  void stable_poll_grant(Block &body);
  void bit_poll_grant(Block &body);
  void materialize(const Values &input);
  void exit(const Values &values, Signal signal, llvm::Value *address);
  void finish_exit(const Values &values, llvm::Value *signal, llvm::Value *address);
  void guard(llvm::Value *valid, const Values &values, Signal signal, llvm::Value *address);
  [[nodiscard]] bool exchanges(const Instruction &instruction) const;
  void fetch_instruction(Values &values, llvm::Value *address, unsigned width);
  void branch_yield(Values values, llvm::Value *target, bool exchange);
  llvm::Value *callback_address(CallbackBinding::Role role);
  llvm::Value *
  data_cache_transfer(const Instruction &instruction, Values &values, unsigned selector);
  void cache_transfer(const Instruction &instruction, Values &values, unsigned selector);
  llvm::Value *virtual_access(
      Values &values, llvm::Value *address, unsigned width, unsigned operation, llvm::Value *value);
  void signal_guard(const Instruction &instruction, Values values, llvm::Value *old_status);
  void transfer(Values values,
                llvm::Value *target,
                bool exchange,
                TransferExit destination = TransferExit::within_unit);
  void edge(Values values, std::uint32_t target);
  void unknown_target(Values values, llvm::Value *target, Signal bound = Signal::none);
  Values entry_values();
  Instruction thumb_instruction(std::uint32_t pc, std::uint16_t word);
  [[nodiscard]] std::pair<std::size_t, std::size_t> unit_offsets(const Span &span) const;
  void read_code();
  void validate_thumb_prefix(const Instruction &instruction) const;
  void validate_thumb_links();
  void analyze();
  void admission_paths();
  void emit_block(Block &body);
  void emit_tail(std::size_t index);
  [[nodiscard]] static Signal system_signal(const Instruction &instruction);
  bool emit_event(const Instruction &instruction,
                  Values &values,
                  llvm::Value *old_status,
                  bool yielded = false);
  bool emit_operation(const Instruction &instruction, Values &values);
  void emit_instruction(const Instruction &instruction, Values &values);
  void branch_instruction(const Instruction &instruction, Values values);
  llvm::Value *condition(unsigned code, llvm::Value *status);
  llvm::Value *reg(const Instruction &instruction, const Values &values, unsigned index);
  llvm::Value *flag(llvm::Value *status, std::uint32_t mask);
  Shifted
  shift(llvm::Value *value, unsigned type, llvm::Value *amount, bool immediate, llvm::Value *carry);
  Shifted operand(const Instruction &instruction, const Values &values);
  void alu(const Instruction &instruction, Values &values);
  void multiply(const Instruction &instruction, Values &values);
  void long_multiply(const Instruction &instruction, Values &values);
  void dsp_multiply(const Instruction &instruction, Values &values);
  void saturating(const Instruction &instruction, Values &values);
  llvm::Value *saturate(llvm::Value *wide, Values &values);
  void sticky_overflow(llvm::Value *wide, Values &values);
  [[nodiscard]] bool exception_return(const Instruction &instruction) const;
  llvm::Value *user_reg(const Values &values, unsigned index) const;
  void set_user_reg(Values &values, unsigned index, llvm::Value *value) const;
  void status_transfer(const Instruction &instruction, Values &values);
  void system_transfer(const Instruction &instruction, Values &values);
  void write_system(const Instruction &instruction, Values &values, std::size_t offset);
  llvm::Value *tcm_write(const Instruction &instruction, Values &values, llvm::Value *input);
  llvm::Value *layout_contains(const RegionLayout &region, llvm::Value *address, unsigned width);
  llvm::Value *access(
      Values &values, llvm::Value *address, unsigned width, unsigned operation, llvm::Value *value);
  llvm::Value *slow_access(
      Values &values, llvm::Value *address, unsigned width, unsigned operation, llvm::Value *value);

  struct Transfer {
    unsigned base, destination, width, count;
    bool extra, reading, pre, up, writeback, register_offset, sign_extend;
  };

  static Transfer transfer_plan(const Instruction &instruction);
  void validate_transfer(const Instruction &instruction, const Transfer &plan) const;
  llvm::Value *
  transfer_offset(const Instruction &instruction, const Values &values, const Transfer &plan);
  void external_abort(llvm::Value *address);
  void alignment(Values &values, llvm::Value *address, unsigned width);
  [[nodiscard]] bool load_exchange() const;
  void swap_memory(const Instruction &instruction, Values &values);
  void memory(const Instruction &instruction, Values &values);
  [[nodiscard]] bool multiple_user_bank(const Instruction &instruction) const;
  void multiple(const Instruction &instruction, Values &values);
};

[[nodiscard]] Instruction classify_arm(const Image &image, std::uint32_t pc, std::uint32_t word);
} // namespace armv5::detail
