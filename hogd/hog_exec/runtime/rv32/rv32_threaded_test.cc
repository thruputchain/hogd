#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <span>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "hogd/hog_exec/runtime/rv32/arch_trace.h"
#include "hogd/hog_exec/runtime/rv32/encoding.h"
#include "hogd/hog_exec/runtime/rv32/host.h"
#include "hogd/hog_exec/runtime/rv32/isa_ops.h"
#include "hogd/hog_exec/runtime/rv32/machine.h"
#include "hogd/hog_exec/runtime/rv32/musttail.h"
#include "hogd/hog_exec/runtime/rv32/program.h"
#include "hogd/hog_exec/runtime/rv32/stack_usage.h"
#include "hogd/hog_exec/runtime/rv32/test_corpus.h"
#include "hogd/hog_exec/runtime/rv32/test_program_builder.h"
#include "hogd/hog_exec/runtime/rv32/threaded_machine.h"
#include "hogd/hog_exec/runtime/rv32/threaded_program.h"
#include "x23/tests/death_test.h"

namespace hogd::rv32 {

struct FusionCoverage {
  size_t lui_addi = 0;
  size_t auipc_jalr = 0;
  size_t load_rr_rs1 = 0;
  size_t load_rr_rs2 = 0;
  size_t load_ri = 0;
  size_t alu_alu_addi_addi = 0;
  size_t alu_alu_addi_sll = 0;
  size_t alu_alu_srl_addi = 0;
  size_t alu_alu_sll_or = 0;
  size_t alu_store = 0;
  size_t alu_load = 0;
  size_t store_alu = 0;
  size_t load_store = 0;
  size_t alu_branch = 0;
  size_t load_run_ascending = 0;
  size_t load_run_descending = 0;
  size_t store_run_ascending = 0;
  size_t store_run_descending = 0;
  size_t byte_store_run_ascending = 0;
  size_t byte_store_run_descending = 0;
};

struct ThreadedMachinePreInstantiationTestPeer {
  static FusionCoverage
  fusion_coverage(const ThreadedMachinePreInstantiation &program)
  {
    FusionCoverage coverage;
    for (const Slot &slot : program.exec_) {
      const Handler handler = slot.handler;
      if (handler == &op_lui_addi<true>) {
        ++coverage.lui_addi;
      }
      if (handler == &op_auipc_jalr<true>) {
        ++coverage.auipc_jalr;
      }
      if (handler == &op_load_rr<true, 4, false, true, add_op>) {
        ++coverage.load_rr_rs1;
      }
      if (handler == &op_load_rr<true, 4, false, false, add_op>) {
        ++coverage.load_rr_rs2;
      }
      if (handler == &op_load_ri<true, 4, false, add_op>) {
        ++coverage.load_ri;
      }
      if (handler == alu_alu_handler<true>(Op::kAddi, Op::kAddi)) {
        ++coverage.alu_alu_addi_addi;
      }
      if (handler == alu_alu_handler<true>(Op::kAddi, Op::kSll)) {
        ++coverage.alu_alu_addi_sll;
      }
      if (handler == alu_alu_handler<true>(Op::kSrl, Op::kAddi)) {
        ++coverage.alu_alu_srl_addi;
      }
      if (handler == alu_alu_handler<true>(Op::kSll, Op::kOr)) {
        ++coverage.alu_alu_sll_or;
      }
      if (handler == alu_store_handler<true>(Op::kAddi, Op::kSw)) {
        ++coverage.alu_store;
      }
      if (handler == alu_load_handler<true>(Op::kAddi, Op::kLw)) {
        ++coverage.alu_load;
      }
      if (handler == store_alu_handler<true>(Op::kSw, Op::kAddi)) {
        ++coverage.store_alu;
      }
      if (handler == &op_load_store<true, 4, false, 4>) {
        ++coverage.load_store;
      }
      if (handler == alu_branch_handler<true>(Op::kAddi, Op::kBne)) {
        ++coverage.alu_branch;
      }
      for (uint32_t n = 2; n <= kMaxLoadRun; ++n) {
        if (handler ==
            load_run_handler(n, /*descending=*/false, /*trace=*/true)) {
          ++coverage.load_run_ascending;
        }
        if (handler ==
            load_run_handler(n, /*descending=*/true, /*trace=*/true)) {
          ++coverage.load_run_descending;
        }
        if (handler ==
            store_run_handler(n, /*descending=*/false, /*trace=*/true)) {
          ++coverage.store_run_ascending;
        }
        if (handler ==
            store_run_handler(n, /*descending=*/true, /*trace=*/true)) {
          ++coverage.store_run_descending;
        }
        if (handler ==
            byte_store_run_handler(n, /*descending=*/false, /*trace=*/true)) {
          ++coverage.byte_store_run_ascending;
        }
        if (handler ==
            byte_store_run_handler(n, /*descending=*/true, /*trace=*/true)) {
          ++coverage.byte_store_run_descending;
        }
      }
    }
    return coverage;
  }

  // The handler installed at instruction slot `i` -- lets a test pin that a
  // program fused (or stayed plain) exactly where its fault-injection assumes.
  static Handler handler_at(const ThreadedMachinePreInstantiation &program,
                            size_t i)
  {
    return program.exec_[i].handler;
  }

  // Every installed handler, including the bad-pc sentinel slot.
  static std::vector<Handler>
  handlers(const ThreadedMachinePreInstantiation &program)
  {
    std::vector<Handler> out;
    out.reserve(program.exec_.size());
    for (const Slot &slot : program.exec_) {
      out.push_back(slot.handler);
    }
    return out;
  }
};

namespace {

// Writes 4 bytes at a fixed offset through the view, then returns a
// configurable status. Used to prove host guest-memory writes persist (no
// per-ecall rollback).
struct ThreadedMemoryHost : Host {
  enum class Outcome { kContinue, kOutOfGas };
  explicit ThreadedMemoryHost(Outcome outcome) : outcome_(outcome) {}
  HostResult ecall(MachineView view, const EcallArgs &args) noexcept override
  {
    (void)args;
    const std::array<uint8_t, 4> data = {0xaa, 0xbb, 0xcc, 0xdd};
    wrote = view.write_memory(4, data);
    return outcome_ == Outcome::kContinue ? HostResult::continue_with(0)
                                          : HostResult::out_of_gas();
  }
  Outcome outcome_;
  bool wrote = false;
};

// Continues on every ecall, debiting a fixed host gas cost and counting the
// calls it received. RecordingHost / ThreadedMemoryHost always report 0 host
// gas, so they never exercise the ecall host-gas debit -- the charge that both
// engines apply (canonical Machine::complete_ecall via consume_gas;
// ThreadedMachine::apply_ecall via a direct gas_remaining_ debit) and that
// moves the consensus-visible gas_remaining. GasHost fills that gap and lets a
// test drive both engines through a resumed ecall with a nonzero host charge.
struct GasHost final : Host {
  explicit GasHost(uint64_t gas_per_call) : gas_per_call_(gas_per_call) {}
  HostResult ecall(MachineView view, const EcallArgs &args) noexcept override
  {
    (void)view;
    (void)args;
    ++calls_;
    return HostResult::continue_with(0, gas_per_call_);
  }
  [[nodiscard]] size_t call_count() const { return calls_; }
  uint64_t gas_per_call_;
  size_t calls_ = 0;
};

// Build a byte image (little-endian) from instruction words.
std::vector<uint8_t>
words_to_bytes(std::span<const uint32_t> words)
{
  std::vector<uint8_t> bytes(words.size() * kInstructionBytes);
  for (size_t i = 0; i < words.size(); ++i) {
    store_u32_le(bytes, i * kInstructionBytes, words[i]);
  }
  return bytes;
}

// NOLINTBEGIN(bugprone-unchecked-optional-access)

TEST(Rv32Threaded, decodeMatchesCanonicalOverCorpus)
{
  auto check = [](const std::vector<uint32_t> &words, uint64_t seed,
                  const char *kind) {
    const std::vector<uint8_t> bytes = words_to_bytes(words);

    const auto canonical = Program::create(bytes);
    ASSERT_TRUE(canonical.has_value()) << kind << " seed " << seed;
    const auto threaded = ThreadedProgram::create(bytes);
    ASSERT_TRUE(threaded.has_value()) << kind << " seed " << seed;

    ASSERT_EQ(threaded->instruction_count(), canonical->instruction_count());
    for (size_t i = 0; i < words.size(); ++i) {
      const DecodedInstruction &d = canonical->instruction_at_aligned_pc(
          static_cast<uint32_t>(i) * kInstructionBytes);
      auto decoded = threaded->instruction_at(i);
      ASSERT_TRUE(decoded.has_value());
      const Instr &t = *decoded;
      EXPECT_EQ(t.op, d.op) << kind << " seed " << seed << " instr " << i;
      EXPECT_EQ(t.rd, d.rd) << kind << " seed " << seed << " instr " << i;
      EXPECT_EQ(t.rs1, d.rs1) << kind << " seed " << seed << " instr " << i;
      EXPECT_EQ(t.rs2, d.rs2) << kind << " seed " << seed << " instr " << i;
      EXPECT_EQ(t.imm, d.immediate)
          << kind << " seed " << seed << " instr " << i;
      EXPECT_EQ(t.gas, d.gas_cost)
          << kind << " seed " << seed << " instr " << i;
    }
  };

  // Both generators: register-only covers SLLI/SRLI/SRAI (funct3 1/5) and the
  // full ALU/branch/jal surface; memory adds loads/stores. Together they
  // exercise every decode path the corpus can reach.
  for (uint64_t seed = 0; seed < 16; ++seed) {
    check(test_corpus::generate_register_only_program(seed, /*body_len=*/48),
          seed, "reg");
    check(test_corpus::generate_memory_program(seed, /*body_len=*/48), seed,
          "mem");
  }
}

TEST(Rv32Threaded, decodeRejectsLikeCanonical)
{
  // Decode-validation lives in ThreadedMachinePreInstantiation::create (the
  // production gate): ThreadedProgram now just holds the byte span and decodes
  // lazily. Rejection must still match canonical Machine over the same inputs.
  // These inputs fail program decode, which create() reports before it looks
  // at the memory arguments, so the memory image here is irrelevant.
  EXPECT_EQ(ThreadedMachinePreInstantiation::create(
                std::vector<uint8_t>{0x13, 0x00, 0x00}, /*memory=*/{},
                /*memory_start=*/0, /*total_memory_size=*/256, /*trace=*/false)
                .error(),
            ProgramError::kCodeSizeNotAligned);
  const std::vector<uint8_t> compressed = {0x01, 0x00, 0x00, 0x00};
  EXPECT_EQ(ThreadedMachinePreInstantiation::create(compressed, /*memory=*/{},
                                                    /*memory_start=*/0,
                                                    /*total_memory_size=*/256,
                                                    /*trace=*/false)
                .error(),
            ProgramError::kUnsupportedCompressedInstruction);
  std::vector<uint8_t> csr(4);
  store_u32_le(csr, 0, 0x00001073U);
  EXPECT_EQ(ThreadedMachinePreInstantiation::create(csr, /*memory=*/{},
                                                    /*memory_start=*/0,
                                                    /*total_memory_size=*/256,
                                                    /*trace=*/false)
                .error(),
            ProgramError::kUnsupportedSystemInstruction);
}

TEST(Rv32Threaded, decodeRejectVerdictMatchesCanonicalOnMultiErrorPrograms)
{
  using test_program::addi;
  // create()'s single backward lowering pass reports the LAST invalid word's
  // error; the canonical forward decoder (Program::validate) reports the
  // FIRST. The reject *sets* are identical and every decode error maps to the
  // same deterministic deploy rejection, so on programs holding several
  // invalid words of different kinds only the accept/reject verdict is
  // pinned -- deliberately not the error code, which legitimately differs
  // between the two scan directions.
  const auto expect_both_reject = [](std::span<const uint32_t> words,
                                     ProgramError expected_first_error) {
    const std::vector<uint8_t> bytes = words_to_bytes(words);
    const ProgramResult canonical = Program::validate(bytes);
    ASSERT_FALSE(canonical.has_value());
    EXPECT_EQ(canonical.error(), expected_first_error);
    EXPECT_FALSE(ThreadedMachinePreInstantiation::create(
                     bytes, /*memory=*/{}, /*memory_start=*/0,
                     /*total_memory_size=*/256, /*trace=*/false)
                     .has_value());
  };
  // All three per-word error kinds, in both orders, with a valid word between.
  expect_both_reject(std::vector<uint32_t>{0xffffffffU, addi(1, 0, 1),
                                           0x00200073U},
                     ProgramError::kUnsupportedInstruction);
  expect_both_reject(std::vector<uint32_t>{0x00200073U, addi(1, 0, 1),
                                           0xffffffffU},
                     ProgramError::kUnsupportedSystemInstruction);
  expect_both_reject(std::vector<uint32_t>{0x00000000U, 0xffffffffU,
                                           0x00200073U},
                     ProgramError::kUnsupportedCompressedInstruction);
}

TEST(Rv32Threaded, createSplitsRunExceedingGasCapInsteadOfRejecting)
{
  using test_program::op;
  // Exceeding kMaxRunGas splits the run into two chunks with one break carrier.
  // Check the count; backward-greedy lowering determines the split position.
  constexpr size_t kDivPerChunk = kMaxRunGas / kDivInstructionGas;
  constexpr size_t kDivCount = kDivPerChunk + 8; // spills over -> 2 chunks
  const std::vector<uint32_t> words(kDivCount,
                                    op(3, 1, 2, 4, 0x01)); // div x3,x1,x2
  const std::vector<uint8_t> bytes = words_to_bytes(words);
  ASSERT_TRUE(Program::create(bytes).has_value());

  auto threaded =
      ThreadedMachinePreInstantiation::create(bytes, /*memory=*/{},
                                              /*memory_start=*/0,
                                              /*total_memory_size=*/256,
                                              /*trace=*/false);
  ASSERT_TRUE(threaded.has_value());

  // Exactly one break carrier: a plain (non-fused, fusion is blocked across the
  // break boundary) div break variant. Two chunks -> one boundary.
  size_t break_carriers = 0;
  for (size_t i = 0; i < kDivCount; ++i) {
    if (ThreadedMachinePreInstantiationTestPeer::handler_at(*threaded, i) ==
        (&op_rr<false, div_signed, true>)) {
      ++break_carriers;
    }
  }
  EXPECT_EQ(break_carriers, 1U);
}

// Clang's -fsanitize=function (enabled by -fsanitize=undefined) emits 8 bytes
// of signature data between a function's alignment padding and its entry
// point, so under it every handler's entry sits at 8 mod kHandlerAlignment.
#ifdef __has_feature
#if __has_feature(function_sanitizer)
#define HOGD_FUNCTION_SANITIZER 1
#endif
#endif
#ifndef HOGD_FUNCTION_SANITIZER
#define HOGD_FUNCTION_SANITIZER 0
#endif
constexpr bool kFunctionSanitizer = HOGD_FUNCTION_SANITIZER != 0;

bool
handler_aligned(Handler h)
{
  return reinterpret_cast<uintptr_t>(h) % kHandlerAlignment == 0;
}

// Every handler starts on a kHandlerAlignment boundary (HOGD_HANDLER_ALIGN), so
// adding or removing a handler cannot move a hot one across a cache line. A
// handler defined without the attribute fails here once a corpus program
// installs it.
TEST(Rv32Threaded, everyHandlerIsAligned)
{
  if (kFunctionSanitizer) {
    GTEST_SKIP() << "-fsanitize=function prefixes every function with 8 bytes "
                    "of signature data, offsetting each entry point from its "
                    "alignment boundary";
  }
  std::vector<std::vector<uint32_t>> programs;
  for (uint64_t seed = 0; seed < 32; ++seed) {
    programs.push_back(test_corpus::generate_register_only_program(seed, 96));
    programs.push_back(test_corpus::generate_memory_program(seed, 96));
    programs.push_back(test_corpus::generate_engine_only_program(seed));
  }
  // Out-of-range jal and branch targets install the bad-target handlers;
  // fence and ebreak install op_fence and trap_at<kBreakpoint>, which no
  // corpus program contains.
  constexpr uint32_t kFence = 0x0ff0000fU;  // fence iorw, iorw
  constexpr uint32_t kEbreak = 0x00100073U; // ebreak
  programs.push_back({test_program::j_type(0, 4096),
                      test_program::b_type(0, 0, 0, 4096), kFence, kEbreak,
                      0x00000073U});

  std::set<uintptr_t> checked;
  for (const std::vector<uint32_t> &words : programs) {
    for (const bool trace : {false, true}) {
      for (const bool fuse : {false, true}) {
        // A small cap installs the Brk (run-split) variants.
        for (const uint32_t max_run_gas : {kMaxRunGas, 3U}) {
          auto program = ThreadedMachinePreInstantiation::create(
              words_to_bytes(words), /*memory=*/{}, /*memory_start=*/0,
              test_corpus::kCorpusMemoryBytes, trace, max_run_gas, fuse);
          ASSERT_TRUE(program.has_value());
          for (const Handler h :
               ThreadedMachinePreInstantiationTestPeer::handlers(*program)) {
            if (checked.insert(reinterpret_cast<uintptr_t>(h)).second) {
              EXPECT_TRUE(handler_aligned(h))
                  << "handler at " << reinterpret_cast<const void *>(h);
            }
          }
        }
      }
    }
  }
  EXPECT_GT(checked.size(), 100U);

  // Tail-call targets: lowering never installs most of these in a slot, so
  // check every instantiation the interpreter tail-calls.
  const auto expect_tail_targets_aligned = [](auto trace) {
    constexpr bool kTrace = decltype(trace)::value;
    EXPECT_TRUE(handler_aligned(&enter_run<kTrace>)) << kTrace;
    EXPECT_TRUE(handler_aligned(&enter_run_deficit<kTrace>)) << kTrace;
    EXPECT_TRUE(handler_aligned(&trap_bad_memory<kTrace, false>)) << kTrace;
    EXPECT_TRUE(handler_aligned(&trap_bad_memory<kTrace, true>)) << kTrace;
    EXPECT_TRUE(handler_aligned(&trap_at<kTrace, Trap::kInvalidInstruction>))
        << kTrace;
    EXPECT_TRUE(handler_aligned(&trap_at<kTrace, Trap::kBadPc>)) << kTrace;
    EXPECT_TRUE(handler_aligned(&trap_at<kTrace, Trap::kBadMemory>)) << kTrace;
    EXPECT_TRUE(handler_aligned(&trap_at<kTrace, Trap::kBreakpoint>)) << kTrace;
    EXPECT_TRUE(handler_aligned(&trap_at<kTrace, Trap::kOutOfGas>)) << kTrace;
  };
  expect_tail_targets_aligned(std::false_type{});
  expect_tail_targets_aligned(std::true_type{});
}

TEST(Rv32Threaded, breakVariantHandlersAreDistinctAndSelectable)
{
  // The Brk=true instantiation of a non-barrier handler is a distinct symbol
  // from the Brk=false one, and handler_for forwards Brk. These are the cold
  // handlers the lowering installs at mid-run split points.
  EXPECT_NE((&op_ri<false, add_op, true>), (&op_ri<false, add_op, false>));
  EXPECT_EQ((handler_for<false, true>(Op::kAddi)),
            (&op_ri<false, add_op, true>));
  EXPECT_EQ((handler_for<false, false>(Op::kAddi)),
            (&op_ri<false, add_op, false>));
  EXPECT_EQ((handler_for<false, true>(Op::kLw)),
            (&op_load<false, 4, false, true>));
  EXPECT_EQ((handler_for<false, true>(Op::kSw)), (&op_store<false, 4, true>));
  // Barriers ignore Brk (they already end a run): same handler either way.
  EXPECT_EQ((handler_for<false, true>(Op::kJal)),
            (handler_for<false, false>(Op::kJal)));
  // kMaxRunGas is the chunk cap and comfortably fits uint16.
  EXPECT_LE(kMaxRunGas, 0xFFFFU);
}

TEST(Rv32Threaded, containsPcBoundsAtInstructionCountNotByteCount)
{
  // Regression: code_ holds a byte span, so contains_pc must bound pc by the
  // instruction count, not code_.size() (the byte count). A two-instruction
  // program has valid pcs {0, 4} only; pc=8 is the first fall-off and every
  // 4-aligned pc beyond it must be rejected -- a byte-count bound would wrongly
  // accept pcs up to ~4x the program, letting out-of-range jal/branch targets
  // resolve to slots past the exec_ sentinel.
  const std::vector<uint32_t> words = {0x00000013U, 0x00000013U}; // two nops
  // Bind the byte image to a local: ThreadedProgram borrows it as a span, so it
  // must outlive `prog`.
  const std::vector<uint8_t> bytes = words_to_bytes(words);
  const auto prog = ThreadedProgram::create(bytes);
  ASSERT_TRUE(prog.has_value());
  EXPECT_TRUE(prog->contains_pc(0));
  EXPECT_TRUE(prog->contains_pc(4));
  EXPECT_FALSE(prog->contains_pc(8)); // first pc past the last instruction
  EXPECT_FALSE(prog->contains_pc(12));
  EXPECT_FALSE(prog->contains_pc(28)); // < byte-count*4, the buggy upper bound
  EXPECT_FALSE(prog->contains_pc(6));  // misaligned
}

// Smoke test: the threaded target builds and links. Real tests arrive in later
// tasks. Verifies HOGD_MUSTTAIL is defined (compiles) and a tail-call lowers.
[[nodiscard]] int
tail_leaf(int x)
{
  return x + 1;
}
[[nodiscard]] int
tail_caller(int x)
{
  HOGD_MUSTTAIL return tail_leaf(x);
}

TEST(Rv32Threaded, harnessBuildsAndMusttailLowers)
{
  EXPECT_EQ(tail_caller(41), 42);
}

using test_program::addi;
using test_program::make_program;
using test_program::op;

std::shared_ptr<const ThreadedMachinePreInstantiation>
threaded_from_words(std::span<const uint32_t> words,
                    uint32_t total_memory_size = 256, bool trace = false,
                    uint32_t max_run_gas = kMaxRunGas)
{
  auto pre_instantiation =
      ThreadedMachinePreInstantiation::create(words_to_bytes(words),
                                              /*memory=*/{}, /*memory_start=*/0,
                                              total_memory_size, trace,
                                              max_run_gas);
  EXPECT_TRUE(pre_instantiation.has_value());
  return std::make_shared<const ThreadedMachinePreInstantiation>(
      std::move(pre_instantiation.value()));
}

void
expect_engine_only_fusion_coverage(
    const ThreadedMachinePreInstantiation &program, uint64_t seed)
{
  const FusionCoverage coverage =
      ThreadedMachinePreInstantiationTestPeer::fusion_coverage(program);
  EXPECT_GE(coverage.lui_addi, 1U) << "engine seed " << seed;
  EXPECT_GE(coverage.auipc_jalr, 1U) << "engine seed " << seed;
  EXPECT_GE(coverage.load_rr_rs1, 1U) << "engine seed " << seed;
  EXPECT_GE(coverage.load_rr_rs2, 1U) << "engine seed " << seed;
  EXPECT_GE(coverage.load_ri, 1U) << "engine seed " << seed;
  EXPECT_GE(coverage.alu_alu_addi_addi, 1U) << "engine seed " << seed;
  EXPECT_GE(coverage.alu_alu_addi_sll, 1U) << "engine seed " << seed;
  EXPECT_GE(coverage.alu_alu_srl_addi, 1U) << "engine seed " << seed;
  EXPECT_GE(coverage.alu_alu_sll_or, 1U) << "engine seed " << seed;
  EXPECT_GE(coverage.alu_store, 1U) << "engine seed " << seed;
  EXPECT_GE(coverage.alu_load, 1U) << "engine seed " << seed;
  EXPECT_GE(coverage.store_alu, 1U) << "engine seed " << seed;
  EXPECT_GE(coverage.load_store, 1U) << "engine seed " << seed;
  EXPECT_GE(coverage.alu_branch, 1U) << "engine seed " << seed;
  EXPECT_GE(coverage.load_run_ascending, 1U) << "engine seed " << seed;
  EXPECT_GE(coverage.load_run_descending, 1U) << "engine seed " << seed;
  EXPECT_GE(coverage.store_run_ascending, 1U) << "engine seed " << seed;
  EXPECT_GE(coverage.store_run_descending, 1U) << "engine seed " << seed;
  EXPECT_GE(coverage.byte_store_run_ascending, 1U) << "engine seed " << seed;
  EXPECT_GE(coverage.byte_store_run_descending, 1U) << "engine seed " << seed;
}

TEST(Rv32Threaded, runsBasicArithmetic)
{
  // x1=5; x2=x1+7; x3=x1+x2. No terminator: falls off end -> bad-pc sentinel.
  const std::vector<uint32_t> words = {addi(1, 0, 5), addi(2, 1, 7),
                                       op(3, 1, 2, 0, 0)};
  auto program = threaded_from_words(words);
  ThreadedMachine machine(*program, /*gas=*/100);

  RecordingHost host;
  const StepResult result = machine.run(host);

  EXPECT_EQ(result, StepResult::kTrap);
  EXPECT_EQ(machine.trap(), Trap::kBadPc);
  EXPECT_EQ(machine.reg(1), 5U);
  EXPECT_EQ(machine.reg(2), 12U);
  EXPECT_EQ(machine.reg(3), 17U);
  EXPECT_EQ(machine.reg(0), 0U);
}

TEST(Rv32Threaded, memorySlotRecycledAndReinitializedAcrossMachines)
{
  const std::vector<uint32_t> words = {addi(1, 0, 5), addi(2, 1, 7),
                                       op(3, 1, 2, 0, 0)};
  // Different memory sizes on purpose: the system allocator can hand the next
  // same-size allocation the just-freed block (which would fake a recycling
  // signal), but it cannot serve a kDefaultMaxMemoryBytes request from a freed
  // 256-byte block. Pool slots are reserved to kDefaultMaxMemoryBytes, so only
  // real pool recycling reproduces the first machine's buffer address here.
  auto small_program = threaded_from_words(words, /*total_memory_size=*/256);
  auto full_program =
      threaded_from_words(words, /*total_memory_size=*/kDefaultMaxMemoryBytes);

  const uint8_t *first_buffer = nullptr;
  {
    ThreadedMachine machine(*small_program, /*gas=*/100);
    first_buffer = machine.memory().data();
    // Dirty the buffer so recycling without re-initialization is detectable.
    std::ranges::fill(machine.memory(), uint8_t{0xab});
  } // destructor releases the buffer to the thread-local slot pool

  // LIFO pool on a single thread: the next machine must reuse the buffer the
  // first machine just released...
  ThreadedMachine machine(*full_program, /*gas=*/100);
  EXPECT_EQ(machine.memory().data(), first_buffer);
  // ...fully re-initialized from the (all-zero) image, no residue.
  for (size_t i = 0; i < machine.memory().size(); ++i) {
    ASSERT_EQ(machine.memory()[i], 0U) << "residue at byte " << i;
  }
  // And execution on the recycled slot behaves like a fresh machine.
  RecordingHost host;
  EXPECT_EQ(machine.run(host), StepResult::kTrap);
  EXPECT_EQ(machine.trap(), Trap::kBadPc);
  EXPECT_EQ(machine.reg(3), 17U);
}

TEST(Rv32Threaded, liveMachinesHoldDistinctMemorySlots)
{
  const std::vector<uint32_t> words = {addi(1, 0, 5)};
  auto program = threaded_from_words(words);
  // Nested TryInvoke keeps multiple machines live on one thread; each must
  // hold its own buffer.
  ThreadedMachine a(*program, /*gas=*/100);
  ThreadedMachine b(*program, /*gas=*/100);
  EXPECT_NE(a.memory().data(), b.memory().data());
  std::ranges::fill(a.memory(), uint8_t{0xaa});
  std::ranges::fill(b.memory(), uint8_t{0xbb});
  EXPECT_EQ(a.memory()[0], 0xaaU);
  EXPECT_EQ(b.memory()[0], 0xbbU);
}

TEST(Rv32Threaded, movedFromMachineDoesNotReleaseItsSlot)
{
  const std::vector<uint32_t> words = {addi(1, 0, 5), addi(2, 1, 7),
                                       op(3, 1, 2, 0, 0)};
  auto program = threaded_from_words(words);

  std::optional<ThreadedMachine> source(ThreadedMachine(*program, /*gas=*/100));
  const uint8_t *buffer = source->memory().data();
  ThreadedMachine target(std::move(*source));
  // Destroying the moved-from machine must not return the buffer now owned
  // by the move target.
  source.reset();
  EXPECT_EQ(target.memory().data(), buffer);

  // If the moved-from destructor had wrongly released it, this machine would
  // acquire a buffer aliasing target's live memory.
  ThreadedMachine fresh(*program, /*gas=*/100);
  EXPECT_NE(fresh.memory().data(), target.memory().data());

  RecordingHost host;
  EXPECT_EQ(target.run(host), StepResult::kTrap);
  EXPECT_EQ(target.reg(3), 17U);
}

// Regression for issue #2824: moving a MemorySlot must transfer slot ownership
// and release the buffer exactly once. Ownership is "buf_ holds an allocation"
// (capacity != 0); the move resets the source to no allocation, so the transfer
// never depends on the implicit moved-from std::vector state -- the standard
// only guarantees a moved-from library object is "valid but unspecified". An
// acquired slot owns its reserved buffer even before it is filled, so no resize
// is needed to model ownership here.
TEST(Rv32Threaded, memorySlotMoveTransfersOwnershipExactlyOnce)
{
  memory_slot_pool() = MemorySlotPool{};
  {
    std::optional<MemorySlot> source(std::in_place);
    ASSERT_NE(source->bytes().capacity(), 0U); // acquired => owns its buffer
    std::optional<MemorySlot> target(std::in_place, std::move(*source));

    // The move handed the buffer to target and reset the source to no
    // allocation, independent of the std::vector's moved-from representation.
    EXPECT_NE(target->bytes().capacity(), 0U);
    EXPECT_EQ(source->bytes().capacity(), 0U);

    // Destroying the moved-from (allocation-less) source releases nothing.
    ASSERT_EQ(memory_slot_pool().count, 0U);
    source.reset();
    EXPECT_EQ(memory_slot_pool().count, 0U);

    // target is the sole owner; destroying it returns exactly one slot.
    target.reset();
    EXPECT_EQ(memory_slot_pool().count, 1U);
  }
  memory_slot_pool() = MemorySlotPool{};
}

// Moving an already-moved-from MemorySlot must stay safe: the first move resets
// the source to no allocation, so the second move sees a source with capacity 0
// and produces a target with capacity 0. Only the sole owner's slot is ever
// released -- a second move must not resurrect ownership and double-release.
TEST(Rv32Threaded, memorySlotDoubleMoveReleasesExactlyOnce)
{
  memory_slot_pool() = MemorySlotPool{};
  {
    std::optional<MemorySlot> a(std::in_place);
    std::optional<MemorySlot> b(std::in_place, std::move(*a)); // b owns it
    std::optional<MemorySlot> c(std::in_place,
                                std::move(*a)); // a already reset

    EXPECT_NE(b->bytes().capacity(), 0U);
    EXPECT_EQ(a->bytes().capacity(), 0U);
    EXPECT_EQ(c->bytes().capacity(), 0U);

    // Neither the moved-from a nor c (moved from a reset source) owns a slot.
    a.reset();
    c.reset();
    EXPECT_EQ(memory_slot_pool().count, 0U);

    // b is the sole owner; destroying it returns exactly one slot.
    b.reset();
    EXPECT_EQ(memory_slot_pool().count, 1U);
  }
  memory_slot_pool() = MemorySlotPool{};
}

TEST(Rv32Threaded, branchTakenSkipsInstruction)
{
  using test_program::branch;
  // x1=1, x2=1; beq x1,x2,+8 (taken) skips an addi that would set x3=99.
  const std::vector<uint32_t> words = {addi(1, 0, 1), addi(2, 0, 1),
                                       branch(0, 1, 2, 8), addi(3, 0, 99)};
  auto program = threaded_from_words(words);
  ThreadedMachine machine(*program, 100);
  RecordingHost host;
  EXPECT_EQ(machine.run(host), StepResult::kTrap); // falls off end
  EXPECT_EQ(machine.reg(3), 0U);                   // branch skipped the addi
}

TEST(Rv32Threaded, branchNotTakenFallsThrough)
{
  using test_program::branch;
  // x1=1, x2=2; beq x1,x2,+8 (NOT taken) -> next addi sets x3=99 executes.
  const std::vector<uint32_t> words = {addi(1, 0, 1), addi(2, 0, 2),
                                       branch(0, 1, 2, 8), addi(3, 0, 99)};
  auto program = threaded_from_words(words);
  ThreadedMachine machine(*program, 100);
  RecordingHost host;
  EXPECT_EQ(machine.run(host), StepResult::kTrap);
  EXPECT_EQ(machine.reg(3), 99U);
}

TEST(Rv32Threaded, jalLinksAndJumps)
{
  using test_program::j_type;
  // jal x1,+8 writes link (pc+4=4) to x1 and jumps over the addi at pc=4.
  const std::vector<uint32_t> words = {j_type(1, 8), addi(4, 0, 7),
                                       addi(3, 0, 9)};
  auto program = threaded_from_words(words);
  ThreadedMachine machine(*program, 100);
  RecordingHost host;
  EXPECT_EQ(machine.run(host), StepResult::kTrap);
  EXPECT_EQ(machine.reg(1), 4U);
  EXPECT_EQ(machine.reg(4), 0U); // skipped
  EXPECT_EQ(machine.reg(3), 9U); // target executed
}

TEST(Rv32Threaded, jalBadTargetTrapsAfterGas)
{
  using test_program::j_type;
  const std::vector<uint32_t> words = {j_type(0, 4096)}; // target out of range
  auto program = threaded_from_words(words);
  ThreadedMachine machine(*program, 100);
  RecordingHost host;
  EXPECT_EQ(machine.run(host), StepResult::kTrap);
  EXPECT_EQ(machine.trap(), Trap::kBadPc);
  // JAL gas is charged before the trap.
  EXPECT_EQ(machine.gas_remaining(), 100 - kDirectJumpGas);
}

TEST(Rv32Threaded, branchBadTargetTakenTrapsBadPc)
{
  using test_program::branch;
  // beq x0,x0,+4096: target is out of range, so op_branch_bad_target (baked
  // with beq_cmp) handles it; the comparison is equal, so the taken path traps
  // kBadPc rather than falling through.
  const std::vector<uint32_t> words = {branch(0, 0, 0, 4096)};
  auto program = threaded_from_words(words);
  ThreadedMachine machine(*program, 100);
  RecordingHost host;
  EXPECT_EQ(machine.run(host), StepResult::kTrap);
  EXPECT_EQ(machine.trap(), Trap::kBadPc);
}

TEST(Rv32Threaded, branchBadTargetNotTakenFallsThrough)
{
  using test_program::branch;
  // x1=1, x2=2; beq x1,x2,+4096 has an out-of-range target (bad_target handler,
  // beq_cmp), but 1 != 2 so the branch is not taken: it falls through to the
  // addi, which runs (x3=99). Exercises the not-taken path's baked Cmp.
  const std::vector<uint32_t> words = {addi(1, 0, 1), addi(2, 0, 2),
                                       branch(0, 1, 2, 4096), addi(3, 0, 99)};
  auto program = threaded_from_words(words);
  ThreadedMachine machine(*program, 100);
  RecordingHost host;
  EXPECT_EQ(machine.run(host), StepResult::kTrap); // falls off end after addi
  EXPECT_EQ(machine.reg(3), 99U);                  // fall-through executed
}

TEST(Rv32Threaded, outOfGasMidRunSettlesAtNextSeam)
{
  using test_program::branch;
  // Run head at pc=0: [addi x5 (body), beq x0,x0,+8 (barrier)] -> target pc=12.
  // Every instruction costs 1 gas, so the run (body + barrier) costs 2. With a
  // budget of 1 the run does not fit: enter_run records a gas_deficit_ and
  // executes the run speculatively. The next seam -- the enter_run at the
  // branch target -- settles the deficit and reports OOG with zero gas. The
  // consensus-visible pair (classification, gas)
  // matches the canonical Machine exactly; trap pc and the speculative body's
  // register writes are frame-local state a trap discards, and differ.
  const std::vector<uint32_t> words = {addi(5, 0, 1), branch(0, 0, 0, 8),
                                       addi(6, 0, 99), addi(7, 0, 42)};
  const auto canonical =
      make_program(std::span<const uint32_t>(words.data(), words.size()));
  ASSERT_NE(canonical, nullptr);
  Machine cmachine(canonical, 1024, /*gas=*/1);
  RecordingHost chost;
  EXPECT_EQ(cmachine.run(chost), StepResult::kTrap);
  EXPECT_EQ(cmachine.trap(), Trap::kOutOfGas);
  EXPECT_EQ(cmachine.pc(), 4U); // affordable prefix ran, then beq OOGed
  EXPECT_EQ(cmachine.gas_remaining(), 0U);
  EXPECT_EQ(cmachine.reg(5), 1U);

  auto program = threaded_from_words(words);
  ThreadedMachine machine(*program, /*gas=*/1);
  RecordingHost host;
  EXPECT_EQ(machine.run(host), StepResult::kTrap);
  EXPECT_EQ(machine.trap(), Trap::kOutOfGas);
  EXPECT_EQ(machine.pc(), 12U); // deficit caught at the branch target's head
  EXPECT_EQ(machine.gas_remaining(), 0U);
  EXPECT_EQ(machine.reg(5), 1U); // body executed speculatively
  EXPECT_EQ(machine.reg(7), 0U); // the deficit run's successor did not
}

TEST(Rv32Threaded, fusedRunGasMatchesPerInstructionAccountingOnOutOfGas)
{
  // Compare the same ADDI stream under block and per-instruction metering.
  // JAL is no longer a one-gas barrier, so use the canonical interpreter as
  // the per-instruction oracle instead of changing the instruction stream.
  constexpr uint32_t kWork = 6;

  std::vector<uint32_t> fused_words;
  fused_words.reserve(kWork);
  for (uint32_t i = 0; i < kWork; ++i) {
    fused_words.push_back(addi(0, 0, 0)); // nop: x0 = x0 + 0
  }
  auto fused_program = threaded_from_words(fused_words);

  const auto per_instr_program = make_program(fused_words);
  ASSERT_NE(per_instr_program, nullptr);

  // Sweep every budget from starved through comfortably past the work.
  for (uint64_t gas = 0; gas <= kWork + 2; ++gas) {
    ThreadedMachine fused_machine(*fused_program, gas);
    Machine per_instr_machine(per_instr_program, 1024, gas);
    RecordingHost host;
    const StepResult fused_result = fused_machine.run(host);
    const StepResult per_instr_result = per_instr_machine.run(host);

    EXPECT_EQ(fused_machine.gas_remaining(), per_instr_machine.gas_remaining())
        << "gas budget " << gas;
    EXPECT_EQ(fused_result, per_instr_result) << "gas budget " << gas;
    EXPECT_EQ(fused_machine.trap(), per_instr_machine.trap())
        << "gas budget " << gas;
  }
}

TEST(Rv32Threaded, tightSelfLoopRunsOutOfGas)
{
  using test_program::branch;
  // beq x0,x0,0 branches to itself: an empty-body loop whose only gas is the
  // branch's own. The branch is its own run head, so enter_run charges its gas
  // every iteration and the loop terminates with kOutOfGas (rather than
  // spinning forever once the per-barrier self-charge is gone).
  const std::vector<uint32_t> words = {branch(0, 0, 0, 0)};
  auto program = threaded_from_words(words);
  ThreadedMachine machine(*program, /*gas=*/8);
  RecordingHost host;
  EXPECT_EQ(machine.run(host), StepResult::kTrap);
  EXPECT_EQ(machine.trap(), Trap::kOutOfGas);
  EXPECT_EQ(machine.gas_remaining(),
            0U); // all 8 gas consumed, one per iteration
}

// jalr and auipc are corpus blind spots: the generators exclude jalr (computed
// target) and auipc/linking-jal (pc-relative register writes the Spike oracle
// can't model), so the capstone diff never reaches them. Cover them directly.
TEST(Rv32Threaded, jalrLinksAndJumpsToComputedTarget)
{
  using test_program::jalr;
  // x1=12; jalr x5,x1,0 -> link=pc+4=8 to x5, target=(12)&~1=12 (skips pc=8).
  const std::vector<uint32_t> words = {addi(1, 0, 12), jalr(5, 1, 0),
                                       addi(3, 0, 99), addi(4, 0, 9)};
  auto program = threaded_from_words(words);
  ThreadedMachine machine(*program, 100);
  RecordingHost host;
  EXPECT_EQ(machine.run(host),
            StepResult::kTrap);  // falls off after target
  EXPECT_EQ(machine.reg(5), 8U); // link = pc_of_jalr (4) + 4
  EXPECT_EQ(machine.reg(3), 0U); // pc=8 skipped
  EXPECT_EQ(machine.reg(4), 9U); // target pc=12 executed
}

TEST(Rv32Threaded, auipcIsPcRelative)
{
  using test_program::u_type;
  // nop at pc=0; auipc x1, 0 at pc=4 -> x1 = pc(4) + (0 << 12) = 4.
  const std::vector<uint32_t> words = {addi(0, 0, 0), u_type(0x17U, 1, 0)};
  auto program = threaded_from_words(words);
  ThreadedMachine machine(*program, 100);
  RecordingHost host;
  EXPECT_EQ(machine.run(host), StepResult::kTrap);
  EXPECT_EQ(machine.reg(1), 4U);
}

TEST(Rv32Threaded, storeThenLoadRoundTrips)
{
  using test_program::load;
  using test_program::store;
  // x1=0 (base); x3=0x7ff (data); sw x3,16(x1); lw x4,16(x1). x4 should read
  // back 0x7ff. (x2 avoided: it is the initialized stack pointer.)
  const std::vector<uint32_t> words = {addi(1, 0, 0), addi(3, 0, 0x7ff),
                                       store(1, 3, 16, 2), load(4, 2, 1, 16)};
  auto program = threaded_from_words(words);
  ThreadedMachine machine(*program, 100);
  RecordingHost host;
  EXPECT_EQ(machine.run(host), StepResult::kTrap); // falls off end
  EXPECT_EQ(machine.reg(4), 0x7ffU);
}

TEST(Rv32Threaded, signedByteLoadSignExtends)
{
  using test_program::load;
  using test_program::store;
  // Store byte 0x80 at addr 8; lb sign-extends to 0xffffff80; lbu zero-extends
  // to 0x80. This is the one path the SignExtend template parameter governs.
  const std::vector<uint32_t> words = {addi(1, 0, 0), addi(3, 0, 0x80),
                                       store(1, 3, 8, 0), // sb
                                       load(4, 0, 1, 8),  // lb
                                       load(5, 4, 1, 8)}; // lbu
  auto program = threaded_from_words(words);
  ThreadedMachine machine(*program, 100);
  RecordingHost host;
  EXPECT_EQ(machine.run(host), StepResult::kTrap);
  EXPECT_EQ(machine.reg(4), 0xffffff80U); // lb: sign-extended
  EXPECT_EQ(machine.reg(5), 0x80U);       // lbu: zero-extended
}

TEST(Rv32Threaded, unalignedLoadReassemblesLittleEndian)
{
  using test_program::load;
  using test_program::store;
  // sw x3 (0x100) at 16 and sw x5 (0x77) at 20, then lw at 17: bytes 17..20
  // are 01 00 00 77 -> x4 = 0x77000001. The nonzero byte at 20 pins the
  // cross-boundary read (a zero there could not tell "read" from "zeroed").
  const std::vector<uint32_t> words = {
      addi(1, 0, 16),    // x1 = 16
      addi(3, 0, 0x100), // x3 = 0x100
      store(1, 3, 0, 2), // sw x3, 0(x1)
      addi(5, 0, 0x77),  // x5 = 0x77
      store(1, 5, 4, 2), // sw x5, 4(x1) -> nonzero sentinel at 20
      addi(2, 1, 1),     // x2 = 17
      load(4, 2, 2, 0),  // lw x4, 0(x2) -> unaligned address 17
  };
  auto program = threaded_from_words(words);
  ThreadedMachine machine(*program, 100);
  RecordingHost host;
  EXPECT_EQ(machine.run(host), StepResult::kTrap); // falls off end
  EXPECT_EQ(machine.trap(), Trap::kBadPc);
  EXPECT_EQ(machine.reg(4), 0x77000001U);
}

TEST(Rv32Threaded, unalignedStoreWritesExactBytes)
{
  using test_program::load;
  using test_program::store;
  using test_program::u_type;
  // Pre-fill words at 0 and 4 with 0x11111111, then sw x3 (0x1ff) at address
  // 1: bytes 0..7 become 11 ff 01 00 00 11 11 11. The nonzero fill proves the
  // store wrote exactly bytes 1..4 (byte 4's 0x00 came from the store, not
  // from untouched memory).
  const std::vector<uint32_t> words = {
      addi(6, 0, 0x111),             // x6 = 0x111
      u_type(0x37U, 7, 0x11111000U), // lui x7, 0x11111
      op(6, 7, 6, 0, 0),             // add x6, x7, x6 -> x6 = 0x11111111
      store(0, 6, 0, 2),             // sw x6, 0(x0)
      store(0, 6, 4, 2),             // sw x6, 4(x0)
      addi(3, 0, 0x1ff),             // x3 = 0x1ff
      store(0, 3, 1, 2),             // sw x3, 1(x0) -> unaligned address 1
      load(4, 2, 0, 0),              // lw x4, 0(x0) -> bytes 0..3 = 11 ff 01 00
      load(5, 2, 0, 4),              // lw x5, 4(x0) -> bytes 4..7 = 00 11 11 11
  };
  auto program = threaded_from_words(words);
  ThreadedMachine machine(*program, 100);
  RecordingHost host;
  EXPECT_EQ(machine.run(host), StepResult::kTrap); // falls off end
  EXPECT_EQ(machine.trap(), Trap::kBadPc);
  EXPECT_EQ(machine.reg(4), 0x0001ff11U);
  EXPECT_EQ(machine.reg(5), 0x11111100U);
}

TEST(Rv32Threaded, outOfBoundsStoreTraps)
{
  using test_program::store;
  // x1=0; sw x3, 2044(x1) -> address 2044 >= memory size 256 -> kBadMemory.
  // 2044 + 4 overruns the 256-byte memory, so the bounds check fires.
  const std::vector<uint32_t> words = {addi(1, 0, 0), store(1, 3, 2044, 2)};
  auto program = threaded_from_words(words);
  ThreadedMachine machine(*program, 100);
  RecordingHost host;
  EXPECT_EQ(machine.run(host), StepResult::kTrap);
  EXPECT_EQ(machine.trap(), Trap::kBadMemory);
}

TEST(Rv32Threaded, endOverlapLoadTraps)
{
  using test_program::load;
  // x1=254; lw x4,0(x1): 254 is in [0,256) but 254+4 overruns the 256-byte
  // memory -> kBadMemory (unaligned end-overlap; alignment itself is legal).
  const std::vector<uint32_t> words = {addi(1, 0, 254), load(4, 2, 1, 0)};
  auto program = threaded_from_words(words);
  ThreadedMachine machine(*program, 100);
  RecordingHost host;
  EXPECT_EQ(machine.run(host), StepResult::kTrap);
  EXPECT_EQ(machine.trap(), Trap::kBadMemory);
  EXPECT_EQ(machine.reg(4), 0U); // load never wrote
}

// --- load + reg-arith fusion -----------------------------
// A lw immediately followed by a fusible R-type runs through op_load_rr (one
// dispatch for the pair). The corpus differential test is the broad net; these
// pin the three behaviors fusion must preserve: fall-through result, a branch
// landing on the fused tail, and a faulting load suppressing the rr.

TEST(Rv32Threaded, fusedLoadFeedsRegArith)
{
  using test_program::load;
  using test_program::op;
  using test_program::store;
  // Store 0x100 at addr 16; lw x4,16(x1); add x5,x4,x6 (x6=7) -> x5=0x107. The
  // lw+add is the fused pair and the load result feeds the add.
  const std::vector<uint32_t> words = {
      addi(1, 0, 0),      // x1 = 0 (base)
      addi(3, 0, 0x100),  // x3 = 0x100 (data)
      addi(6, 0, 7),      // x6 = 7
      store(1, 3, 16, 2), // sw x3, 16(x1)
      load(4, 2, 1, 16),  // lw x4, 16(x1)   <- fused head
      op(5, 4, 6, 0, 0),  // add x5, x4, x6  <- fused tail
  };
  auto program = threaded_from_words(words);
  ThreadedMachine machine(*program, 100);
  RecordingHost host;
  EXPECT_EQ(machine.run(host), StepResult::kTrap); // falls off end
  EXPECT_EQ(machine.reg(4), 0x100U);
  EXPECT_EQ(machine.reg(5), 0x107U);
}

TEST(Rv32Threaded, fusedLoadFeedsRs1OfNonCommutativeOp)
{
  using test_program::load;
  using test_program::op;
  using test_program::store;
  // Store 0x100 @16; lw x4,16(x1); sub x5,x4,x6 (x6=7) -> x5 = 0x100-7 = 0xf9.
  // The loaded value is rs1 of a non-commutative op, so operand order matters:
  // a wrong substitution (v as rs2) would give 7-0x100. funct7=0x20 -> sub.
  const std::vector<uint32_t> words = {
      addi(1, 0, 0),        // x1 = 0 (base)
      addi(3, 0, 0x100),    // x3 = 0x100 (data)
      addi(6, 0, 7),        // x6 = 7
      store(1, 3, 16, 2),   // sw x3, 16(x1)
      load(4, 2, 1, 16),    // lw x4, 16(x1)     <- fused head
      op(5, 4, 6, 0, 0x20), // sub x5, x4, x6 (x4 is rs1)  <- fused tail
  };
  auto program = threaded_from_words(words);
  ThreadedMachine machine(*program, 100);
  RecordingHost host;
  EXPECT_EQ(machine.run(host), StepResult::kTrap); // falls off end
  EXPECT_EQ(machine.reg(5), 0xf9U);
}

TEST(Rv32Threaded, fusedLoadFeedsRs2OfNonCommutativeOp)
{
  using test_program::load;
  using test_program::op;
  using test_program::store;
  // Store 0x100 @16; lw x4,16(x1); sub x5,x6,x4 (x6=0x200) -> x5 = 0x200-0x100.
  // The loaded value is rs2 here (fib's `add a0,a0,t1` shape, non-commutative
  // to catch operand-order bugs). funct7=0x20 -> sub.
  const std::vector<uint32_t> words = {
      addi(1, 0, 0),        // x1 = 0 (base)
      addi(3, 0, 0x100),    // x3 = 0x100 (data)
      addi(6, 0, 0x200),    // x6 = 0x200
      store(1, 3, 16, 2),   // sw x3, 16(x1)
      load(4, 2, 1, 16),    // lw x4, 16(x1)     <- fused head
      op(5, 6, 4, 0, 0x20), // sub x5, x6, x4 (x4 is rs2)  <- fused tail
  };
  auto program = threaded_from_words(words);
  ThreadedMachine machine(*program, 100);
  RecordingHost host;
  EXPECT_EQ(machine.run(host), StepResult::kTrap); // falls off end
  EXPECT_EQ(machine.reg(5), 0x100U);
}

TEST(Rv32Threaded, branchOntoFusedRrSlotExecutesStandalone)
{
  using test_program::branch;
  using test_program::load;
  using test_program::op;
  // beq x0,x0,+8 jumps over the lw and lands directly on the add (the fused
  // pair's tail). The pair is a load->use (add reads x4, the load's dest) so it
  // fuses; the add must still run standalone via the slot's own handler. x4
  // stays 0 (lw skipped); add x5,x4,x6 (x4=0, x6=5) -> x5=5.
  const std::vector<uint32_t> words = {
      addi(6, 0, 5),      // x6 = 5
      branch(0, 0, 0, 8), // beq x0,x0,+8 -> skip lw, land on add
      load(4, 2, 6, 0),   // lw x4, 0(x6)   (skipped)         <- fused head
      op(5, 4, 6, 0, 0),  // add x5, x4, x6 (branch target)   <- fused tail
  };
  auto program = threaded_from_words(words);
  ThreadedMachine machine(*program, 100);
  RecordingHost host;
  EXPECT_EQ(machine.run(host), StepResult::kTrap); // falls off end after add
  EXPECT_EQ(machine.reg(4), 0U);                   // lw was skipped
  EXPECT_EQ(machine.reg(5), 5U); // add ran standalone (x4=0 + x6=5)
}

TEST(Rv32Threaded, fusedLoadFaultSuppressesRegArith)
{
  using test_program::load;
  using test_program::op;
  // Out-of-bounds lw (addr 1024 >= memory size 256) fused with a load->use add
  // x5,x4,x6 (reads x4, the load's dest). The load faults (kBadMemory) and the
  // add must NOT execute -> x5 stays 0.
  const std::vector<uint32_t> words = {
      addi(1, 0, 1024),  // x1 = 1024 (out of bounds base)
      addi(6, 0, 5),     // x6 = 5
      load(4, 2, 1, 0),  // lw x4, 0(x1) -> addr 1024, OOB  <- fused head
      op(5, 4, 6, 0, 0), // add x5, x4, x6 (uses x4)        <- fused tail
  };
  auto program = threaded_from_words(words);
  ThreadedMachine machine(*program, 100);
  RecordingHost host;
  EXPECT_EQ(machine.run(host), StepResult::kTrap);
  EXPECT_EQ(machine.trap(), Trap::kBadMemory);
  EXPECT_EQ(machine.reg(4), 0U); // load never wrote
  EXPECT_EQ(machine.reg(5), 0U); // add never ran (fault is terminal)
}

TEST(Rv32Threaded, fusedLoadFeedsImmArith)
{
  using test_program::load;
  using test_program::store;
  // Store 0x100 at addr 16; lw x4,16(x1); addi x4,x4,-2 -> x4=0xfe. The lw+addi
  // is the I-type fused pair (op_load_ri); the load result feeds the addi. This
  // mirrors fib's `lw a0,8(sp); addi a0,a0,-2` hot pair.
  const std::vector<uint32_t> words = {
      addi(1, 0, 0),      // x1 = 0 (base)
      addi(3, 0, 0x100),  // x3 = 0x100 (data)
      store(1, 3, 16, 2), // sw x3, 16(x1)
      load(4, 2, 1, 16),  // lw x4, 16(x1)    <- fused head
      addi(4, 4, -2),     // addi x4, x4, -2  <- fused tail (I-type)
  };
  auto program = threaded_from_words(words);
  ThreadedMachine machine(*program, 100);
  RecordingHost host;
  EXPECT_EQ(machine.run(host), StepResult::kTrap); // falls off end
  EXPECT_EQ(machine.reg(4), 0xfeU);
}

TEST(Rv32Threaded, ebreakTraps)
{
  // ebreak followed by an addi. ebreak is a barrier, so its run's gas_to_run
  // is only its own gas (kBaseInstructionGas=1); the addi's gas must NOT be
  // pre-charged. Starting gas=100 -> gas_remaining=99 after the run fires.
  // If ebreak were not a barrier, gas_to_run would be 2 (ebreak+addi) and
  // gas_remaining would be 98 -- detecting removal of is_barrier(Op::kEbreak).
  const std::vector<uint32_t> words = {0x00100073U,
                                       addi(1, 0, 1)}; // ebreak, addi x1,x0,1
  auto program = threaded_from_words(words);
  ThreadedMachine machine(*program, 100);
  RecordingHost host;
  EXPECT_EQ(machine.run(host), StepResult::kTrap);
  EXPECT_EQ(machine.trap(), Trap::kBreakpoint);
  EXPECT_EQ(machine.gas_remaining(), 99U); // only ebreak's own gas charged
}

TEST(Rv32Threaded, unimpTraps)
{
  // unimp followed by an addi. unimp is a barrier, so its run's gas_to_run
  // is only its own gas (kBaseInstructionGas=1); the addi's gas must NOT be
  // pre-charged. Starting gas=100 -> gas_remaining=99 after the run fires.
  // If unimp were not a barrier, gas_to_run would be 2 (unimp+addi) and
  // gas_remaining would be 98 -- detecting removal of is_barrier(Op::kUnimp).
  const std::vector<uint32_t> words = {0xc0001073U,
                                       addi(1, 0, 1)}; // unimp, addi x1,x0,1
  auto program = threaded_from_words(words);
  ThreadedMachine machine(*program, 100);
  RecordingHost host;
  EXPECT_EQ(machine.run(host), StepResult::kTrap);
  EXPECT_EQ(machine.trap(), Trap::kInvalidInstruction);
  EXPECT_EQ(machine.gas_remaining(), 99U); // only unimp's own gas charged
}

TEST(Rv32Threaded, unimpDecodesToKUnimp)
{
  // 0xc0001073 is the canonical RISC-V `unimp` word (csrrw x0, cycle, x0).
  // Pin that ThreadedProgram accepts it and decodes it to Op::kUnimp.
  const std::vector<uint32_t> words = {0xc0001073U};
  const std::vector<uint8_t> bytes = words_to_bytes(words);
  const auto prog = ThreadedProgram::create(bytes);
  ASSERT_TRUE(prog.has_value());
  const auto decoded = prog->instruction_at(0);
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(decoded->op, Op::kUnimp);
}

TEST(Rv32Threaded, unimpTrapsInvalidInstruction)
{
  const std::vector<uint32_t> words = {0xc0001073U}; // unimp
  auto program = threaded_from_words(words);
  ThreadedMachine machine(*program, 100);
  RecordingHost host;
  EXPECT_EQ(machine.run(host), StepResult::kTrap);
  EXPECT_EQ(machine.trap(), Trap::kInvalidInstruction);
  EXPECT_EQ(machine.pc(), 0U);
  EXPECT_EQ(machine.gas_remaining(), 99U);

  ThreadedMachine out_of_gas(*program, 0);
  EXPECT_EQ(out_of_gas.run(host), StepResult::kTrap);
  EXPECT_EQ(out_of_gas.trap(), Trap::kOutOfGas);
  EXPECT_EQ(out_of_gas.pc(), 0U);
  EXPECT_EQ(out_of_gas.gas_remaining(), 0U);
}

TEST(Rv32Threaded, ecallHaltsWithA0)
{
  // x10(a0)=7, then ecall. RecordingHost default halts with a0.
  const std::vector<uint32_t> words = {addi(10, 0, 7), 0x00000073U};
  auto program = threaded_from_words(words);
  ThreadedMachine machine(*program, 100);
  RecordingHost host;
  EXPECT_EQ(machine.run(host), StepResult::kHalted);
  EXPECT_EQ(machine.halt_code(), 7U);
  ASSERT_EQ(host.call_count(), 1U);
  EXPECT_EQ(host.calls()[0].a0, 7U);
}

TEST(Rv32Threaded, ecallContinueWritesA0AndAdvances)
{
  const std::vector<uint32_t> words = {addi(10, 0, 1), 0x00000073U,
                                       addi(11, 0, 5)};
  auto program = threaded_from_words(words);
  ThreadedMachine machine(*program, 100);
  RecordingHost host(RecordingHost::OnEcall::kContinue);
  EXPECT_EQ(machine.run(host), StepResult::kTrap); // falls off after addi
  EXPECT_EQ(machine.reg(10), 0U); // continue_with(0) wrote a0=0
  EXPECT_EQ(machine.reg(11), 5U); // execution continued past ecall
}

// Far above any corpus program's need (body_len 96 -> ~97 instructions), so
// runs are never gas-limited and the diff reflects pure ISA semantics.
constexpr uint64_t kCorpusGasBudget = 1'000'000;

TEST(Rv32Threaded, matchesCanonicalMachineOverCorpus)
{
  auto check = [](const std::vector<uint32_t> &words, uint64_t seed,
                  const char *kind, uint32_t memory_bytes) {
    const std::vector<uint8_t> bytes = words_to_bytes(words);

    // Canonical reference trace.
    const auto canonical =
        make_program(std::span<const uint32_t>(words.data(), words.size()));
    ASSERT_NE(canonical, nullptr) << kind << " seed " << seed;
    Machine cmachine(canonical, memory_bytes, kCorpusGasBudget);
    RecordingHost chost;
    const ExecTrace ctrace = trace_execution(cmachine, chost);

    // Threaded trace (same program, same memory size and gas -> a fair diff).
    auto threaded = threaded_from_words(words, memory_bytes, /*trace=*/true);
    ThreadedMachine tmachine(*threaded, kCorpusGasBudget);
    RecordingHost thost;
    TraceObserver tobs;
    tmachine.run(thost, tobs);

    // The threaded machine meters gas at start-of-run (block granularity), so
    // its intermediate gas_remaining runs ahead of the canonical machine's
    // per-instruction trajectory. Everything else -- pc, regs, memory, control
    // flow, per-step result -- is byte-identical, and the total gas consumed
    // matches (gas charged up to any barrier is the same under either scheme).
    // So normalize intermediate gas_remaining out of the per-step comparison
    // and check the final gas_remaining separately.
    const ExecTrace cstripped = strip_trace_gas(ctrace);
    const ExecTrace tstripped = strip_trace_gas(tobs.trace());

    EXPECT_EQ(describe_trace_divergence(cstripped, tstripped), "")
        << kind << " seed " << seed;
    // describe_trace_divergence compares step.state (post-step) and step.result
    // but NOT step.state_before, so check that field separately -- it's the
    // guard against observer state-chaining bugs.
    ASSERT_EQ(tstripped.steps.size(), cstripped.steps.size())
        << kind << " seed " << seed;
    for (size_t i = 0; i < cstripped.steps.size(); ++i) {
      EXPECT_EQ(tstripped.steps[i].state_before,
                cstripped.steps[i].state_before)
          << kind << " seed " << seed << " step " << i;
    }
    // Total gas consumed must match: gas at every barrier (incl. the terminal
    // ecall) is identical under block vs per-instruction metering.
    ASSERT_FALSE(ctrace.steps.empty());
    EXPECT_EQ(tobs.trace().steps.back().state.gas_remaining,
              ctrace.steps.back().state.gas_remaining)
        << kind << " seed " << seed;
  };

  // 64 seeds (more than the decode test's 16: execution is the primary
  // differential signal). Register-only programs never touch memory, so 4096 is
  // arbitrary-but-sufficient; memory programs need the corpus data region.
  for (uint64_t seed = 0; seed < 64; ++seed) {
    check(test_corpus::generate_register_only_program(seed, 96), seed, "reg",
          4096);
    check(test_corpus::generate_memory_program(seed, 96), seed, "mem",
          test_corpus::kCorpusMemoryBytes);
  }
}

TEST(Rv32Threaded, matchesCanonicalMachineOverEngineOnlyCorpus)
{
  constexpr uint32_t kMemoryBytes = 4096;
  auto check_exact = [](const std::vector<uint32_t> &words, uint64_t seed) {
    const auto canonical =
        make_program(std::span<const uint32_t>(words.data(), words.size()));
    ASSERT_NE(canonical, nullptr) << "engine seed " << seed;
    Machine cmachine(canonical, kMemoryBytes, kCorpusGasBudget);
    RecordingHost chost(RecordingHost::OnEcall::kContinue);
    const ExecTrace ctrace = trace_execution(cmachine, chost);

    auto threaded = threaded_from_words(words, kMemoryBytes, /*trace=*/true);
    expect_engine_only_fusion_coverage(*threaded, seed);
    ThreadedMachine tmachine(*threaded, kCorpusGasBudget);
    RecordingHost thost(RecordingHost::OnEcall::kContinue);
    TraceObserver tobs;
    tmachine.run(thost, tobs);

    const ExecTrace cstripped = strip_trace_gas(ctrace);
    const ExecTrace tstripped = strip_trace_gas(tobs.trace());

    EXPECT_EQ(describe_trace_divergence(cstripped, tstripped), "")
        << "engine seed " << seed;
    ASSERT_EQ(tstripped.steps.size(), cstripped.steps.size())
        << "engine seed " << seed;
    for (size_t i = 0; i < cstripped.steps.size(); ++i) {
      EXPECT_EQ(tstripped.steps[i].state_before,
                cstripped.steps[i].state_before)
          << "engine seed " << seed << " step " << i;
    }
    EXPECT_EQ(tobs.trace().steps.back().state.gas_remaining,
              ctrace.steps.back().state.gas_remaining)
        << "engine seed " << seed;
    EXPECT_EQ(thost.call_count(), chost.call_count()) << "engine seed " << seed;
  };

  for (uint64_t seed = 0; seed < 64; ++seed) {
    check_exact(test_corpus::generate_engine_only_program(seed), seed);
  }
}

TEST(Rv32Threaded, engineOnlyCorpusGasBudgetSweep)
{
  constexpr uint32_t kMemoryBytes = 4096;
  auto add_budget = [](std::vector<uint64_t> &budgets, uint64_t budget) {
    if (std::ranges::find(budgets, budget) == budgets.end()) {
      budgets.push_back(budget);
    }
  };

  auto check_budget = [](const std::vector<uint32_t> &words,
                         const ThreadedMachinePreInstantiation &threaded,
                         uint64_t seed, uint64_t budget) {
    const auto canonical =
        make_program(std::span<const uint32_t>(words.data(), words.size()));
    ASSERT_NE(canonical, nullptr) << "engine seed " << seed;
    Machine cmachine(canonical, kMemoryBytes, budget);
    RecordingHost chost(RecordingHost::OnEcall::kContinue);
    const ExecTrace ctrace = trace_execution(cmachine, chost);

    ThreadedMachine tmachine(threaded, budget);
    RecordingHost thost(RecordingHost::OnEcall::kContinue);
    TraceObserver tobs;
    const StepResult tresult = tmachine.run(thost, tobs);

    const bool canonical_oog = cmachine.trap() == Trap::kOutOfGas;
    const bool threaded_oog = tmachine.trap() == Trap::kOutOfGas;
    EXPECT_EQ(threaded_oog, canonical_oog)
        << "engine seed " << seed << " gas budget " << budget;
    if (canonical_oog || threaded_oog) {
      if (canonical_oog) {
        EXPECT_EQ(cmachine.gas_remaining(), 0U)
            << "engine seed " << seed << " gas budget " << budget;
      }
      if (threaded_oog) {
        EXPECT_EQ(tmachine.gas_remaining(), 0U)
            << "engine seed " << seed << " gas budget " << budget;
      }
      EXPECT_EQ(ctrace.final_result, StepResult::kTrap)
          << "engine seed " << seed << " gas budget " << budget;
      EXPECT_EQ(tresult, StepResult::kTrap)
          << "engine seed " << seed << " gas budget " << budget;
      return;
    }

    const ExecTrace cstripped = strip_trace_gas(ctrace);
    const ExecTrace tstripped = strip_trace_gas(tobs.trace());
    EXPECT_EQ(describe_trace_divergence(cstripped, tstripped), "")
        << "engine seed " << seed << " gas budget " << budget;
    EXPECT_EQ(tobs.trace().steps.back().state.gas_remaining,
              ctrace.steps.back().state.gas_remaining)
        << "engine seed " << seed << " gas budget " << budget;
    EXPECT_EQ(thost.call_count(), chost.call_count())
        << "engine seed " << seed << " gas budget " << budget;
  };

  for (uint64_t seed = 0; seed < 32; ++seed) {
    const std::vector<uint32_t> words =
        test_corpus::generate_engine_only_program(seed);
    auto threaded = threaded_from_words(words, kMemoryBytes, /*trace=*/true);
    expect_engine_only_fusion_coverage(*threaded, seed);

    const auto canonical =
        make_program(std::span<const uint32_t>(words.data(), words.size()));
    ASSERT_NE(canonical, nullptr) << "engine seed " << seed;
    Machine full_machine(canonical, kMemoryBytes, kCorpusGasBudget);
    RecordingHost full_host(RecordingHost::OnEcall::kContinue);
    const ExecTrace full_trace = trace_execution(full_machine, full_host);
    ASSERT_FALSE(full_trace.steps.empty()) << "engine seed " << seed;
    const uint64_t full_cost =
        kCorpusGasBudget - full_trace.steps.back().state.gas_remaining;

    std::vector<uint64_t> budgets;
    add_budget(budgets, 0);
    add_budget(budgets, 1);
    add_budget(budgets, full_cost / 2);
    if (full_cost > 0) {
      add_budget(budgets, full_cost - 1);
    }
    add_budget(budgets, full_cost);
    add_budget(budgets, full_cost + 1);

    std::mt19937_64 rng(seed ^ 0x9e3779b97f4a7c15ULL);
    for (size_t i = 0; i < 8; ++i) {
      add_budget(budgets, rng() % (full_cost + 16));
    }

    for (uint64_t budget : budgets) {
      check_budget(words, *threaded, seed, budget);
    }
  }
}

TEST(Rv32Threaded, seedsMethodIdIntoA0A1)
{
  // Mirrors Rv32MachineSeed.seedsMethodIdIntoA0A1 for the canonical Machine.
  auto program = threaded_from_words(std::vector<uint32_t>{addi(0, 0, 0)});
  ThreadedMachine machine(*program, /*gas=*/100);
  machine.seed_method_id(0xCA571C66A719DD56ULL);
  EXPECT_EQ(machine.reg(10), 0xA719DD56U); // a0 = low 32 bits
  EXPECT_EQ(machine.reg(11), 0xCA571C66U); // a1 = high 32 bits
}

TEST(Rv32Threaded, seededMethodIdIsLiveAtExecutionStart)
{
  // The v4 guest dispatcher reads the method id from a0 at _start, so a seed
  // set before run() must be visible to executing instructions. x5 := a0.
  const std::vector<uint32_t> words = {addi(5, 10, 0)};
  auto program = threaded_from_words(words);
  ThreadedMachine machine(*program, /*gas=*/100);
  machine.seed_method_id(0x00000000DEADBEEFULL);
  RecordingHost host;
  EXPECT_EQ(machine.run(host), StepResult::kTrap); // falls off end -> bad pc
  EXPECT_EQ(machine.reg(5), 0xDEADBEEFU);
}

TEST(Rv32Threaded, untracedRunCompletes)
{
  // The zero-cost production path (run(host), untraced handlers) builds and
  // runs to the ecall halt.
  const std::vector<uint32_t> words =
      test_corpus::generate_register_only_program(123, 64);
  auto program = threaded_from_words(words, /*total_memory_size=*/4096);
  ThreadedMachine machine(*program, kCorpusGasBudget);
  RecordingHost host;
  EXPECT_EQ(machine.run(host),
            StepResult::kHalted); // corpus ends in ecall
}

TEST(Rv32ThreadedYieldApi, startYieldsEcallThenResumeContinues)
{
  // a0=1 ; ecall ; a1=5 -> resume_from_ecall(continue_with(9)) writes a0, runs
  // on.
  const std::vector<uint32_t> words = {addi(10, 0, 1), 0x00000073U,
                                       addi(11, 0, 5)};
  auto program = threaded_from_words(words);
  ThreadedMachine machine(*program, 100);

  EXPECT_EQ(machine.start(), StepResult::kEcall);
  ASSERT_TRUE(machine.pending_ecall().has_value());
  EXPECT_EQ(machine.pending_ecall()->a0, 1U);

  const StepResult r = machine.resume_from_ecall(HostResult::continue_with(9));
  EXPECT_EQ(r, StepResult::kTrap); // falls off the end after addi a1
  EXPECT_EQ(machine.trap(), Trap::kBadPc);
  EXPECT_EQ(machine.reg(10), 9U);
  EXPECT_EQ(machine.reg(11), 5U);
}

TEST(Rv32ThreadedYieldApi, resumeFromEcallHaltIsTerminal)
{
  const std::vector<uint32_t> words = {addi(10, 0, 7), 0x00000073U};
  auto program = threaded_from_words(words);
  ThreadedMachine machine(*program, 100);
  EXPECT_EQ(machine.start(), StepResult::kEcall);
  EXPECT_EQ(machine.resume_from_ecall(HostResult::halt(7)),
            StepResult::kHalted);
  EXPECT_EQ(machine.halt_code(), 7U);
}

TEST(Rv32ThreadedYieldApi, resumeFromEcallRejectsHostTrap)
{
  // The threaded ecall seam does not support host traps: unlike baseline
  // Machine it has no host_trap_payload_ to carry the deterministic-vs-fatal
  // kind/code that runtime_context relies on, and its only production driver
  // (rv32_contract.cc) resolves host errors itself and never feeds a kTrap
  // HostResult back in. So a kTrap result is a contract violation and aborts
  // rather than silently collapsing to a payload-less kHostTrap.
  const std::vector<uint32_t> words = {0x00000073U};
  auto program = threaded_from_words(words);
  ThreadedMachine machine(*program, 100);
  EXPECT_EQ(machine.start(), StepResult::kEcall);
  X23_EXPECT_DEATH(
      {
        [[maybe_unused]] const StepResult ignored =
            machine.resume_from_ecall(HostResult::trap());
      },
      "");
}

TEST(Rv32ThreadedYieldApi, startResumeMatchesRunForSameHost)
{
  // RecordingHost's default (kHaltWithA0) returns halt(view.reg(10)), so this
  // program (a0=7 ; ecall) halts with code 7 under both drivers.
  const std::vector<uint32_t> words = {addi(10, 0, 7), 0x00000073U};

  auto p1 = threaded_from_words(words);
  ThreadedMachine driven(*p1, 100);
  RecordingHost manual_host;
  StepResult r = driven.start();
  // Mid-flight: assert the suspend state run() hides.
  EXPECT_EQ(r, StepResult::kEcall);
  ASSERT_TRUE(driven.pending_ecall().has_value());
  while (r == StepResult::kEcall) {
    r = driven.resume_from_ecall(
        manual_host.ecall(driven.view(), driven.pending_ecall().value()));
  }

  auto p2 = threaded_from_words(words);
  ThreadedMachine ran(*p2, 100);
  RecordingHost run_host;
  const StepResult rr = ran.run(run_host);

  EXPECT_EQ(r, rr);
  EXPECT_EQ(r, StepResult::kHalted); // default host halts with a0=7
  EXPECT_EQ(driven.halt_code(), ran.halt_code());
  EXPECT_EQ(driven.halt_code(), 7U);
  EXPECT_EQ(driven.pc(), ran.pc());
  EXPECT_EQ(driven.gas_remaining(), ran.gas_remaining());
}

TEST(Rv32ThreadedYieldApi, hostMemoryWritePersistsOnContinue)
{
  // a0=1 ; ecall ; a1=5. The host writes 4 bytes at offset 4 through view(),
  // then continues. The writes must be observable in machine.memory() after the
  // run completes (no per-ecall rollback).
  const std::vector<uint32_t> words = {addi(10, 0, 1), 0x00000073U,
                                       addi(11, 0, 5)};
  auto program = threaded_from_words(words);
  ThreadedMachine machine(*program, /*gas=*/100);

  ThreadedMemoryHost host(ThreadedMemoryHost::Outcome::kContinue);
  const StepResult result = machine.run(host);

  EXPECT_EQ(result, StepResult::kTrap); // falls off the end after addi a1
  EXPECT_TRUE(host.wrote);
  EXPECT_EQ(machine.memory()[4], 0xaaU);
  EXPECT_EQ(machine.memory()[7], 0xddU);
}

TEST(Rv32ThreadedYieldApi, hostMemoryWritePersistsOnOutOfGas)
{
  // ecall as the first instruction. The host writes 4 bytes at offset 4 through
  // view(), then reports OutOfGas. The headline semantic: the OOG trap fires
  // AND the host write persists -- there is NO per-ecall rollback.
  const std::vector<uint32_t> words = {0x00000073U};
  auto program = threaded_from_words(words);
  ThreadedMachine machine(*program, /*gas=*/100);

  ThreadedMemoryHost host(ThreadedMemoryHost::Outcome::kOutOfGas);
  const StepResult result = machine.run(host);

  EXPECT_EQ(result, StepResult::kTrap);
  EXPECT_EQ(machine.trap(), Trap::kOutOfGas);
  EXPECT_EQ(machine.gas_remaining(), 0U);
  EXPECT_TRUE(host.wrote);
  // The write happened before the OOG trap and is NOT rolled back.
  EXPECT_EQ(machine.memory()[4], 0xaaU);
  EXPECT_EQ(machine.memory()[7], 0xddU);
}

TEST(Rv32Threaded, placesInitialMemoryAtStartOffset)
{
  // lw x1, 8(x0); lw x2, 0(x0). No terminator: falls off the end into the
  // bad-pc sentinel, same shape as the run-and-report tests above.
  using test_program::load;
  const std::vector<uint32_t> words = {load(1, 2, 0, 8), load(2, 2, 0, 0)};
  const std::array<uint8_t, 4> stored = {0x78, 0x56, 0x34, 0x12};
  const auto created =
      ThreadedMachinePreInstantiation::create(words_to_bytes(words), stored,
                                              /*memory_start=*/8,
                                              /*total_memory_size=*/16,
                                              /*trace=*/false);
  ASSERT_TRUE(created.has_value());
  ThreadedMachine machine(*created, /*gas=*/100);

  RecordingHost host;
  const StepResult result = machine.run(host);
  EXPECT_EQ(result, StepResult::kTrap);
  EXPECT_EQ(machine.trap(), Trap::kBadPc);
  EXPECT_EQ(machine.reg(1), 0x12345678U); // image landed at VA 8
  EXPECT_EQ(machine.reg(2), 0U);          // below start is zero-filled
}

TEST(Rv32Threaded, createRejectsImagePastTotalMemory)
{
  const std::vector<uint32_t> words = {addi(1, 0, 5)};
  const std::array<uint8_t, 4> stored = {1, 2, 3, 4};
  EXPECT_EQ(ThreadedMachinePreInstantiation::create(words_to_bytes(words),
                                                    stored, /*memory_start=*/13,
                                                    /*total_memory_size=*/16,
                                                    /*trace=*/false)
                .error(),
            ProgramError::kMemoryTooLarge);
}

TEST(Rv32Threaded, createRejectsTotalMemoryAboveLimitAcceptsAtLimit)
{
  const std::vector<uint32_t> words = {addi(1, 0, 5)};
  EXPECT_EQ(ThreadedMachinePreInstantiation::create(
                words_to_bytes(words), /*memory=*/{}, /*memory_start=*/0,
                /*total_memory_size=*/kMemoryCeilingBytes + 1,
                /*trace=*/false)
                .error(),
            ProgramError::kMemoryTooLarge);
  EXPECT_TRUE(ThreadedMachinePreInstantiation::create(
                  words_to_bytes(words), /*memory=*/{}, /*memory_start=*/0,
                  /*total_memory_size=*/kMemoryCeilingBytes, /*trace=*/false)
                  .has_value());
}

TEST(Rv32Threaded, createRejectsCodeTooLargeAndUnsupportedLikeCanonical)
{
  // The remaining two ProgramError values the production gate must report
  // identically to canonical decode (the other three are pinned above).
  const std::vector<uint32_t> oversized(
      (kCodeCeilingBytes / kInstructionBytes) + 1, addi(0, 0, 0));
  EXPECT_EQ(ThreadedMachinePreInstantiation::create(
                words_to_bytes(oversized), /*memory=*/{}, /*memory_start=*/0,
                /*total_memory_size=*/256, /*trace=*/false)
                .error(),
            ProgramError::kCodeTooLarge);

  const std::vector<uint32_t> fp_instruction = {0x00000053U};
  EXPECT_EQ(ThreadedMachinePreInstantiation::create(
                words_to_bytes(fp_instruction), /*memory=*/{},
                /*memory_start=*/0, /*total_memory_size=*/256, /*trace=*/false)
                .error(),
            ProgramError::kUnsupportedInstruction);
}

// --- Trap-time gas parity
// ----------------------------------------------------
//
// A trapped frame's gas_remaining is consensus-visible: rv32_contract.cc
// reports total_gas_consumed = gas_limit - gas_remaining to the caller, and a
// TryInvoke parent continues executing with the remainder. So on every trap
// class, the production ThreadedMachine must leave exactly the gas the
// canonical per-instruction Machine leaves: every instruction through and
// including the trapping one is charged, nothing after it.
//
// For the block-metered threaded engine that means a memory fault mid-run --
// the only trap class that can fire after enter_run charged past it -- must
// refund the run's unexecuted suffix. All other trap sources (bad branch
// target, out-of-range jal/jalr, fall-off, ebreak, unimp) sit at
// run-terminating slots where the run charge already stops at the trapping
// instruction; those cases are pinned here so they stay exact.

constexpr uint32_t kEcallWord = 0x00000073U;  // ecall
constexpr uint32_t kEbreakWord = 0x00100073U; // ebreak
constexpr uint32_t kUnimpWord = 0xc0001073U;  // unimp (csrrw x0, cycle, x0)

// Run `words` to a trap on the canonical Machine, the untraced (production)
// ThreadedMachine, and the traced ThreadedMachine; expect all three to agree
// on the trap classification and gas_remaining. `expected_gas_remaining` is
// the per-instruction ground truth: gas_limit minus the gas of every
// instruction charged through and including the trapping one. `check_pc`
// additionally requires engine pc agreement (true for memory faults, which
// trap at the faulting instruction's own pc in both engines; kBadPc trap pcs
// are not part of the shared invariant).
void
expect_trap_gas_parity(std::span<const uint32_t> words, Trap expected_trap,
                       uint64_t expected_gas_remaining, bool check_pc = true,
                       uint64_t gas_limit = 100, uint32_t memory_bytes = 256)
{
  const auto canonical = make_program(words);
  ASSERT_NE(canonical, nullptr);
  Machine cmachine(canonical, memory_bytes, gas_limit);
  RecordingHost chost;
  EXPECT_EQ(cmachine.run(chost), StepResult::kTrap);
  EXPECT_EQ(cmachine.trap(), expected_trap);
  EXPECT_EQ(cmachine.gas_remaining(), expected_gas_remaining);

  auto threaded = threaded_from_words(words, memory_bytes);
  ThreadedMachine tmachine(*threaded, gas_limit);
  RecordingHost thost;
  EXPECT_EQ(tmachine.run(thost), StepResult::kTrap);
  EXPECT_EQ(tmachine.trap(), expected_trap);
  EXPECT_EQ(tmachine.gas_remaining(), expected_gas_remaining);
  if (check_pc) {
    EXPECT_EQ(tmachine.pc(), cmachine.pc());
  }

  // The traced instantiations share the trap paths but are separate handler
  // templates; hold them to the same invariant.
  auto traced = threaded_from_words(words, memory_bytes, /*trace=*/true);
  ThreadedMachine trmachine(*traced, gas_limit);
  RecordingHost trhost;
  TraceObserver tobs;
  EXPECT_EQ(trmachine.run(trhost, tobs), StepResult::kTrap);
  EXPECT_EQ(trmachine.trap(), expected_trap);
  EXPECT_EQ(trmachine.gas_remaining(), expected_gas_remaining);
}

TEST(Rv32ThreadedTrapGas, misalignedControlFlowTargetsTrapLikeCanonical)
{
  using test_program::branch;
  using test_program::j_type;
  using test_program::jalr;
  // In-range but misaligned (2 mod 4) targets must trap kBadPc on both
  // engines; a range-only bound would wrongly accept them.
  {
    const std::vector<uint32_t> words = {j_type(0, 6), addi(1, 0, 1)};
    expect_trap_gas_parity(words, Trap::kBadPc,
                           /*expected_gas_remaining=*/100 - kDirectJumpGas,
                           /*check_pc=*/false);
  }
  {
    const std::vector<uint32_t> words = {branch(0, 0, 0, 6), addi(1, 0, 1)};
    expect_trap_gas_parity(words, Trap::kBadPc,
                           /*expected_gas_remaining=*/100 -
                               kBranchInstructionGas,
                           /*check_pc=*/false);
  }
  {
    // jalr clears bit 0 (target 7 -> 6) and must still reject 2 mod 4.
    const std::vector<uint32_t> words = {addi(1, 0, 7), jalr(0, 1, 0),
                                         addi(3, 0, 9)};
    expect_trap_gas_parity(words, Trap::kBadPc,
                           /*expected_gas_remaining=*/100 -
                               (kBaseInstructionGas + kIndirectJumpGas),
                           /*check_pc=*/false);
  }
}

TEST(Rv32ThreadedTrapGas, jumpToExactCodeEndTrapsLikeCanonical)
{
  using test_program::j_type;
  using test_program::jalr;
  // The first byte past the last instruction (max_pc) is a fall-off boundary,
  // not a valid jump target; max_pc is computed independently of
  // ThreadedProgram::contains_pc, so pin it at the runtime check too.
  {
    const std::vector<uint32_t> words = {addi(1, 0, 1), j_type(0, 4)};
    expect_trap_gas_parity(words, Trap::kBadPc,
                           /*expected_gas_remaining=*/100 -
                               (kBaseInstructionGas + kDirectJumpGas),
                           /*check_pc=*/false);
  }
  {
    const std::vector<uint32_t> words = {addi(1, 0, 8), jalr(0, 1, 0)};
    expect_trap_gas_parity(words, Trap::kBadPc,
                           /*expected_gas_remaining=*/100 -
                               (kBaseInstructionGas + kIndirectJumpGas),
                           /*check_pc=*/false);
  }
}

TEST(Rv32ThreadedTrapGas, emptyCodeTrapsBadPcLikeCanonical)
{
  // A machine that never executed anything charges nothing on either engine.
  expect_trap_gas_parity(std::vector<uint32_t>{}, Trap::kBadPc,
                         /*expected_gas_remaining=*/100, /*check_pc=*/false);
}

TEST(Rv32ThreadedTrapGas, plainLoadFaultMidRunChargesExecutedPrefix)
{
  using test_program::load;
  // One straight-line run of 5 instructions; the plain lw (slot 2) faults OOB.
  // Charged: addi, addi, lw. The run's unexecuted
  // suffix (the two adds) must not stay charged. Slots 0+1 fuse (addi;addi),
  // so the lw's predecessor cannot absorb it; the add after it neither reads
  // x4 nor is a store, so the lw stays a plain op_load.
  const std::vector<uint32_t> words = {
      addi(1, 0, 1024),  // x1 = 1024 (OOB base; memory is 256)
      addi(6, 0, 5),     // x6 = 5
      load(4, 2, 1, 0),  // lw x4, 0(x1) -> FAULT
      op(7, 6, 6, 0, 0), // add x7, x6, x6 (never runs)
      op(8, 6, 6, 0, 0), // add x8, x6, x6 (never runs)
  };
  auto threaded = threaded_from_words(words);
  EXPECT_EQ(ThreadedMachinePreInstantiationTestPeer::handler_at(*threaded, 2),
            (&op_load<false, 4, false>));
  expect_trap_gas_parity(words, Trap::kBadMemory,
                         /*expected_gas_remaining=*/100 -
                             ((2 * kBaseInstructionGas) + kWideLoadGas));
}

TEST(Rv32ThreadedTrapGas, plainStoreFaultMidRunChargesExecutedPrefix)
{
  using test_program::store;
  // As above with a plain sw (successor is an add, not an addi, so no
  // store_alu fusion). Charged: addi, addi, sw = 3 -> 97 left.
  const std::vector<uint32_t> words = {
      addi(1, 0, 1024),  // x1 = 1024 (OOB base)
      addi(2, 0, 7),     // x2 = 7
      store(1, 2, 0, 2), // sw x2, 0(x1) -> FAULT
      op(7, 6, 6, 0, 0), // add x7, x6, x6 (never runs)
      op(8, 6, 6, 0, 0), // add x8, x6, x6 (never runs)
  };
  auto threaded = threaded_from_words(words);
  EXPECT_EQ(ThreadedMachinePreInstantiationTestPeer::handler_at(*threaded, 2),
            (&op_store<false, 4>));
  expect_trap_gas_parity(words, Trap::kBadMemory,
                         /*expected_gas_remaining=*/97);
}

TEST(Rv32ThreadedTrapGas, loadFaultAtProgramEntryRunHead)
{
  using test_program::load;
  // The very first instruction of the entry run faults: only the lw itself is
  // charged; the whole rest of the run is unexecuted suffix.
  const std::vector<uint32_t> words = {
      load(4, 2, 0, 2047), // lw x4, 2047(x0) -> FAULT (2047 >= 256)
      op(7, 6, 6, 0, 0),   // add x7, x6, x6 (never runs)
      op(8, 6, 6, 0, 0),   // add x8, x6, x6 (never runs)
  };
  expect_trap_gas_parity(words, Trap::kBadMemory,
                         /*expected_gas_remaining=*/100 - kWideLoadGas);
}

TEST(Rv32ThreadedTrapGas, loadFaultJustBeforeBarrierRefundsBarrierGas)
{
  using test_program::load;
  // The faulting lw is the last body instruction; the unexecuted suffix is
  // exactly the run-terminating barrier (ecall). Charged: add, lw.
  const std::vector<uint32_t> words = {
      op(6, 0, 0, 0, 0),   // add x6, x0, x0
      load(4, 2, 0, 2047), // lw x4, 2047(x0) -> FAULT
      kEcallWord,          // barrier (never runs)
  };
  expect_trap_gas_parity(words, Trap::kBadMemory,
                         /*expected_gas_remaining=*/100 -
                             (kBaseInstructionGas + kWideLoadGas));
}

TEST(Rv32ThreadedTrapGas, loadFaultOnLastInstructionHasNoSuffix)
{
  using test_program::load;
  // Boundary pin: the faulting lw is the final real instruction, so the
  // refundable suffix is the fall-off sentinel's zero gas. Already exact
  // today; must stay exact with the refund in place. Charged: add, lw.
  const std::vector<uint32_t> words = {
      op(6, 0, 0, 0, 0),   // add x6, x0, x0
      load(4, 2, 0, 2047), // lw x4, 2047(x0) -> FAULT
  };
  expect_trap_gas_parity(words, Trap::kBadMemory,
                         /*expected_gas_remaining=*/100 -
                             (kBaseInstructionGas + kWideLoadGas));
}

TEST(Rv32ThreadedTrapGas, branchIntoMidRunLoadFaultChargesFromBranchInPoint)
{
  using test_program::branch;
  using test_program::load;
  // A taken branch lands directly on the lw at slot 2 -- which is also the
  // preserved standalone tail of an alu_load fusion (slots 1+2) -- so
  // enter_run charges gas_to_run[2] (lw + both adds). Charged: beq, lw = 2 ->
  // the two adds are unexecuted suffix.
  const std::vector<uint32_t> words = {
      branch(0, 0, 0, 8),  // beq x0, x0, +8 -> lands on the lw
      addi(6, 0, 1),       // skipped (fuses alu_load with the lw)
      load(4, 2, 0, 2047), // lw x4, 2047(x0) -> FAULT (branch-in run head)
      op(7, 6, 6, 0, 0),   // add x7, x6, x6 (never runs)
      op(8, 6, 6, 0, 0),   // add x8, x6, x6 (never runs)
  };
  auto threaded = threaded_from_words(words);
  EXPECT_EQ(ThreadedMachinePreInstantiationTestPeer::handler_at(*threaded, 1),
            alu_load_handler<false>(Op::kAddi, Op::kLw));
  EXPECT_EQ(ThreadedMachinePreInstantiationTestPeer::handler_at(*threaded, 2),
            (&op_load<false, 4, false>));
  expect_trap_gas_parity(words, Trap::kBadMemory,
                         /*expected_gas_remaining=*/100 -
                             (kBranchInstructionGas + kWideLoadGas));
}

TEST(Rv32ThreadedTrapGas, fusedLoadRrHeadFault)
{
  using test_program::load;
  // lw;add with the loaded register as the add's rs1 -> op_load_rr installed
  // on the lw's slot. The fused head faults; the consumed add tail and the
  // trailing add are unexecuted suffix. Charged: addi, addi, lw.
  const std::vector<uint32_t> words = {
      addi(1, 0, 1024),  // x1 = 1024 (OOB base)
      addi(6, 0, 5),     // x6 = 5
      load(4, 2, 1, 0),  // lw x4, 0(x1) -> FAULT (fused head)
      op(5, 4, 6, 0, 0), // add x5, x4, x6 (fused tail, never runs)
      op(7, 6, 6, 0, 0), // add x7, x6, x6 (never runs)
  };
  auto threaded = threaded_from_words(words);
  EXPECT_EQ(ThreadedMachinePreInstantiationTestPeer::handler_at(*threaded, 2),
            (&op_load_rr<false, 4, false, true, add_op>));
  expect_trap_gas_parity(words, Trap::kBadMemory,
                         /*expected_gas_remaining=*/100 -
                             ((2 * kBaseInstructionGas) + kWideLoadGas));
}

TEST(Rv32ThreadedTrapGas, fusedLoadRiHeadFault)
{
  using test_program::load;
  // lw;addi consuming the loaded register -> op_load_ri on the lw's slot.
  // Charged: addi, addi, lw.
  const std::vector<uint32_t> words = {
      addi(1, 0, 1024),  // x1 = 1024 (OOB base)
      addi(6, 0, 5),     // x6 = 5
      load(4, 2, 1, 0),  // lw x4, 0(x1) -> FAULT (fused head)
      addi(5, 4, 1),     // addi x5, x4, 1 (fused tail, never runs)
      op(7, 6, 6, 0, 0), // add x7, x6, x6 (never runs)
  };
  auto threaded = threaded_from_words(words);
  EXPECT_EQ(ThreadedMachinePreInstantiationTestPeer::handler_at(*threaded, 2),
            (&op_load_ri<false, 4, false, add_op>));
  expect_trap_gas_parity(words, Trap::kBadMemory,
                         /*expected_gas_remaining=*/100 -
                             ((2 * kBaseInstructionGas) + kWideLoadGas));
}

TEST(Rv32ThreadedTrapGas, fusedAluLoadTailFault)
{
  using test_program::load;
  // addi;lw -> op_alu_load on the addi's slot; the *tail* lw faults at its
  // own pc after the addi retired. Charged: add, addi, lw.
  const std::vector<uint32_t> words = {
      op(6, 0, 0, 0, 0), // add x6, x0, x0
      addi(1, 0, 1024),  // x1 = 1024 (fused head, retires)
      load(4, 2, 1, 0),  // lw x4, 0(x1) -> FAULT (fused tail)
      op(7, 6, 6, 0, 0), // add x7, x6, x6 (never runs)
      op(8, 6, 6, 0, 0), // add x8, x6, x6 (never runs)
  };
  auto threaded = threaded_from_words(words);
  EXPECT_EQ(ThreadedMachinePreInstantiationTestPeer::handler_at(*threaded, 1),
            alu_load_handler<false>(Op::kAddi, Op::kLw));
  expect_trap_gas_parity(words, Trap::kBadMemory,
                         /*expected_gas_remaining=*/100 -
                             ((2 * kBaseInstructionGas) + kWideLoadGas));
}

TEST(Rv32ThreadedTrapGas, fusedAluStoreTailFault)
{
  using test_program::store;
  // addi;sw -> op_alu_store on the addi's slot; the tail sw faults at its own
  // pc after the addi retired. Charged: add, addi, sw = 3 -> 97.
  const std::vector<uint32_t> words = {
      op(6, 0, 0, 0, 0), // add x6, x0, x0
      addi(1, 0, 1024),  // x1 = 1024 (fused head, retires)
      store(1, 1, 0, 2), // sw x1, 0(x1) -> FAULT (fused tail)
      op(7, 6, 6, 0, 0), // add x7, x6, x6 (never runs)
      op(8, 6, 6, 0, 0), // add x8, x6, x6 (never runs)
  };
  auto threaded = threaded_from_words(words);
  EXPECT_EQ(ThreadedMachinePreInstantiationTestPeer::handler_at(*threaded, 1),
            alu_store_handler<false>(Op::kAddi, Op::kSw));
  expect_trap_gas_parity(words, Trap::kBadMemory,
                         /*expected_gas_remaining=*/97);
}

TEST(Rv32ThreadedTrapGas, fusedStoreAluHeadFault)
{
  using test_program::store;
  using test_program::u_type;
  // sw;addi -> op_store_alu on the sw's slot; the *head* sw faults before the
  // addi tail runs. The lui predecessor cannot fuse with a sw, so the sw
  // stays the pair's head. Charged: lui, sw = 2 -> 98.
  const std::vector<uint32_t> words = {
      u_type(0x37U, 1, 4096), // lui x1, 1 -> x1 = 4096 (OOB base)
      store(1, 1, 0, 2),      // sw x1, 0(x1) -> FAULT (fused head)
      addi(7, 7, 4),          // addi x7, x7, 4 (fused tail, never runs)
      op(8, 6, 6, 0, 0),      // add x8, x6, x6 (never runs)
  };
  auto threaded = threaded_from_words(words);
  EXPECT_EQ(ThreadedMachinePreInstantiationTestPeer::handler_at(*threaded, 1),
            store_alu_handler<false>(Op::kSw, Op::kAddi));
  expect_trap_gas_parity(words, Trap::kBadMemory,
                         /*expected_gas_remaining=*/98);
}

TEST(Rv32ThreadedTrapGas, fusedLoadStoreHeadLoadFault)
{
  using test_program::load;
  using test_program::store;
  // lw;sw -> op_load_store on the lw's slot; the head lw faults before the sw
  // tail runs. Charged: lw.
  const std::vector<uint32_t> words = {
      load(4, 2, 0, 2047), // lw x4, 2047(x0) -> FAULT (fused head)
      store(0, 4, 0, 2),   // sw x4, 0(x0) (fused tail, never runs)
      op(7, 6, 6, 0, 0),   // add x7, x6, x6 (never runs)
      op(8, 6, 6, 0, 0),   // add x8, x6, x6 (never runs)
  };
  auto threaded = threaded_from_words(words);
  EXPECT_EQ(ThreadedMachinePreInstantiationTestPeer::handler_at(*threaded, 0),
            (&op_load_store<false, 4, false, 4>));
  expect_trap_gas_parity(words, Trap::kBadMemory,
                         /*expected_gas_remaining=*/100 - kWideLoadGas);
}

TEST(Rv32ThreadedTrapGas, fusedLoadStoreTailStoreFault)
{
  using test_program::load;
  using test_program::store;
  // lw;sw where the in-bounds lw succeeds and the tail sw faults at its own
  // pc. Charged: lw, sw.
  const std::vector<uint32_t> words = {
      load(4, 2, 0, 4),     // lw x4, 4(x0) (in bounds, succeeds)
      store(0, 4, 2044, 2), // sw x4, 2044(x0) -> FAULT (fused tail)
      op(7, 6, 6, 0, 0),    // add x7, x6, x6 (never runs)
      op(8, 6, 6, 0, 0),    // add x8, x6, x6 (never runs)
  };
  auto threaded = threaded_from_words(words);
  EXPECT_EQ(ThreadedMachinePreInstantiationTestPeer::handler_at(*threaded, 0),
            (&op_load_store<false, 4, false, 4>));
  expect_trap_gas_parity(words, Trap::kBadMemory,
                         /*expected_gas_remaining=*/100 -
                             (kWideLoadGas + kBaseInstructionGas));
}

TEST(Rv32ThreadedTrapGas, endOverlapStoreFaultMidRun)
{
  using test_program::store;
  // The store's base address is in bounds but the 4-byte access crosses the
  // end of memory (254 + 4 > 256): same kBadMemory class, same refund rule.
  // Charged: addi, addi, sw = 3 -> 97.
  const std::vector<uint32_t> words = {
      addi(1, 0, 254),   // x1 = 254 (in bounds; 4-byte store overlaps end)
      addi(2, 0, 7),     // x2 = 7
      store(1, 2, 0, 2), // sw x2, 0(x1) -> FAULT (end overlap)
      op(7, 6, 6, 0, 0), // add x7, x6, x6 (never runs)
  };
  expect_trap_gas_parity(words, Trap::kBadMemory,
                         /*expected_gas_remaining=*/97);
}

TEST(Rv32ThreadedTrapGas, gasBudgetSweepAcrossMidRunFaultingProgram)
{
  using test_program::load;
  // The plain-load program: one run, faulting partway in. The visible pair
  // (trap classification, gas_remaining) must match the canonical Machine at
  // EVERY budget:
  //   gas >= prefix (fault affordable): both engines fault kBadMemory with the
  //     executed prefix charged -> gas - prefix left. Between the prefix and
  //     the whole run the run does not fit, so threaded reaches the fault in
  //     deficit and the suffix refund brings the balance back to the canonical
  //     value.
  //   gas < prefix (fault not affordable): both engines OOG with zero left --
  //     canonical at the first unpayable instruction, threaded when the
  //     fault's refund cannot clear the deficit.
  //
  // Charged through and including the faulting lw:
  constexpr uint64_t kPrefixGas = (2 * kBaseInstructionGas) + kWideLoadGas;
  // The whole run: that prefix plus the two adds it never reaches.
  constexpr uint64_t kRunGas = kPrefixGas + (2 * kBaseInstructionGas);
  const std::vector<uint32_t> words = {
      addi(1, 0, 1024),  // x1 = 1024 (OOB base)
      addi(6, 0, 5),     // x6 = 5
      load(4, 2, 1, 0),  // lw x4, 0(x1) -> FAULT
      op(7, 6, 6, 0, 0), // add x7, x6, x6
      op(8, 6, 6, 0, 0), // add x8, x6, x6
  };
  const auto canonical = make_program(words);
  ASSERT_NE(canonical, nullptr);
  auto threaded = threaded_from_words(words);

  for (uint64_t gas = 0; gas <= kRunGas + 3; ++gas) {
    Machine cmachine(canonical, 256, gas);
    RecordingHost chost;
    EXPECT_EQ(cmachine.run(chost), StepResult::kTrap) << "gas budget " << gas;

    ThreadedMachine tmachine(*threaded, gas);
    RecordingHost thost;
    EXPECT_EQ(tmachine.run(thost), StepResult::kTrap) << "gas budget " << gas;

    const Trap expected_trap =
        gas >= kPrefixGas ? Trap::kBadMemory : Trap::kOutOfGas;
    const uint64_t expected_gas = gas >= kPrefixGas ? gas - kPrefixGas : 0;
    EXPECT_EQ(cmachine.trap(), expected_trap) << "gas budget " << gas;
    EXPECT_EQ(tmachine.trap(), expected_trap) << "gas budget " << gas;
    EXPECT_EQ(cmachine.gas_remaining(), expected_gas) << "gas budget " << gas;
    EXPECT_EQ(tmachine.gas_remaining(), expected_gas) << "gas budget " << gas;
  }
}

TEST(Rv32ThreadedTrapGas, splitRunBudgetSweepMatchesCanonical)
{
  using test_program::op;
  // Compare chunk metering with canonical per-instruction metering across
  // budgets that exhaust the first chunk, a later chunk, or complete the run.
  constexpr size_t kDivCount = 8200;
  std::vector<uint32_t> words(kDivCount, op(3, 1, 2, 4, 0x01)); // div x3,x1,x2
  words.push_back(kEcallWord);                                  // halts

  const auto canonical = make_program(words);
  ASSERT_NE(canonical, nullptr);
  auto threaded = threaded_from_words(words);

  const uint64_t total = (kDivCount * kDivInstructionGas) + 1; // includes ecall
  const uint64_t budgets[] = {
      0,     1,     8,         9999,  10000,     10001,           59999,
      60000, 60001, total - 1, total, total + 1, 1'000'000'000ULL};
  for (const uint64_t budget : budgets) {
    Machine cmachine(canonical, 256, budget);
    RecordingHost chost;
    const StepResult cresult = cmachine.run(chost);

    ThreadedMachine tmachine(*threaded, budget);
    RecordingHost thost;
    const StepResult tresult = tmachine.run(thost);

    EXPECT_EQ(tresult, cresult) << "budget " << budget;
    EXPECT_EQ(tmachine.trap(), cmachine.trap()) << "budget " << budget;
    EXPECT_EQ(tmachine.gas_remaining(), cmachine.gas_remaining())
        << "budget " << budget;
  }
}

TEST(Rv32ThreadedTrapGas, chunkAtCapBeforeBarrierDoesNotExceedCap)
{
  using test_program::op;
  // A DIV sequence filling kMaxRunGas still needs a split when followed by
  // ECALL: the barrier's gas counts toward the cap. Check canonical gas parity
  // at and around completion.
  constexpr size_t kDivCount = kMaxRunGas / kDivInstructionGas;
  std::vector<uint32_t> words(kDivCount, op(3, 1, 2, 4, 0x01)); // div x3,x1,x2
  words.push_back(kEcallWord); // barrier (halts via RecordingHost)

  const auto canonical = make_program(words);
  ASSERT_NE(canonical, nullptr);
  auto threaded = threaded_from_words(words); // create() must not trip on cap

  const uint64_t total = (kDivCount * kDivInstructionGas) + 1; // 10001
  const uint64_t budgets[] = {total - 1, total, total + 5};
  for (const uint64_t budget : budgets) {
    Machine cmachine(canonical, 256, budget);
    RecordingHost chost;
    const StepResult cresult = cmachine.run(chost);

    ThreadedMachine tmachine(*threaded, budget);
    RecordingHost thost;
    const StepResult tresult = tmachine.run(thost);

    EXPECT_EQ(tresult, cresult) << "budget " << budget;
    EXPECT_EQ(tmachine.trap(), cmachine.trap()) << "budget " << budget;
    EXPECT_EQ(tmachine.gas_remaining(), cmachine.gas_remaining())
        << "budget " << budget;
  }
}

// --- Deficit (overdraft) seams
// -----------------------------------------------
//
// enter_run enters an unaffordable run anyway (recording the shortfall as a
// deficit) and the run executes speculatively; the deficit is settled at the
// next seam: enter_run at the following run head, op_ecall before yielding
// to the host, or trap_at / trap_bad_memory at a trap. Every seam must
// report (kOutOfGas, 0) -- what the canonical Machine reported when it
// stopped at the first unpayable instruction -- and, critically, a
// speculative run must never leak a side effect past the frame (no syscall
// may reach the host). Speculative register/memory writes and the trap pc
// are frame-local state a trap discards; they intentionally differ from
// canonical.

TEST(Rv32ThreadedTrapGas, hugeGasBudgetRunsNormally)
{
  // Regression (#2888 CI): callers use UINT64_MAX as an effectively
  // unlimited budget, so balances legitimately occupy the full uint64 range
  // -- the deficit tracking must not repurpose the top bit (or any in-band
  // range) of the balance as a sign. The program must halt via the host
  // with exactly 3 gas consumed under budgets at and around 2^63.
  const std::vector<uint32_t> words = {
      addi(5, 0, 1), // x5 = 1
      addi(6, 0, 2), // x6 = 2
      kEcallWord,    // halts via RecordingHost
  };
  const auto canonical = make_program(words);
  ASSERT_NE(canonical, nullptr);
  auto threaded = threaded_from_words(words);

  const uint64_t budgets[] = {std::numeric_limits<uint64_t>::max(),
                              uint64_t{1} << 63, (uint64_t{1} << 63) - 1};
  for (const uint64_t budget : budgets) {
    Machine cmachine(canonical, 256, budget);
    RecordingHost chost;
    EXPECT_EQ(cmachine.run(chost), StepResult::kHalted) << "budget " << budget;
    EXPECT_EQ(cmachine.gas_remaining(), budget - 3) << "budget " << budget;
    EXPECT_EQ(chost.call_count(), 1U) << "budget " << budget;

    ThreadedMachine tmachine(*threaded, budget);
    RecordingHost thost;
    EXPECT_EQ(tmachine.run(thost), StepResult::kHalted) << "budget " << budget;
    EXPECT_EQ(tmachine.gas_remaining(), budget - 3) << "budget " << budget;
    EXPECT_EQ(thost.call_count(), 1U) << "budget " << budget;
  }
}

TEST(Rv32ThreadedTrapGas, deficitRunEndingInEcallSuppressesSyscall)
{
  // Run = [addi, addi (fused), ecall] costing 3; budget 1. Canonical OOGs at
  // the second addi having called no syscall. Threaded executes the run in
  // deficit and must settle at the op_ecall seam WITHOUT yielding to the
  // host: a speculative syscall would have effects outside the frame.
  const std::vector<uint32_t> words = {
      addi(5, 0, 1), // x5 = 1
      addi(6, 0, 2), // x6 = 2 (canonical OOGs here)
      kEcallWord,    // must not reach the host
  };
  const auto canonical = make_program(words);
  ASSERT_NE(canonical, nullptr);
  Machine cmachine(canonical, 256, /*gas=*/1);
  RecordingHost chost;
  EXPECT_EQ(cmachine.run(chost), StepResult::kTrap);
  EXPECT_EQ(cmachine.trap(), Trap::kOutOfGas);
  EXPECT_EQ(cmachine.gas_remaining(), 0U);
  EXPECT_EQ(chost.call_count(), 0U);

  auto threaded = threaded_from_words(words);
  ThreadedMachine tmachine(*threaded, /*gas=*/1);
  RecordingHost thost;
  EXPECT_EQ(tmachine.run(thost), StepResult::kTrap);
  EXPECT_EQ(tmachine.trap(), Trap::kOutOfGas);
  EXPECT_EQ(tmachine.gas_remaining(), 0U);
  EXPECT_EQ(thost.call_count(), 0U); // syscall suppressed
}

TEST(Rv32ThreadedTrapGas, ecallAtExactBudgetStillReachesHost)
{
  // Guard against over-suppression: with the budget exactly covering the run
  // (3), the balance at the ecall is zero -- not negative -- and the syscall
  // must reach the host in both engines.
  const std::vector<uint32_t> words = {
      addi(5, 0, 1), // x5 = 1
      addi(6, 0, 2), // x6 = 2
      kEcallWord,    // executes with 0 gas left
  };
  const auto canonical = make_program(words);
  ASSERT_NE(canonical, nullptr);
  Machine cmachine(canonical, 256, /*gas=*/3);
  RecordingHost chost;
  EXPECT_EQ(cmachine.run(chost), StepResult::kHalted);
  EXPECT_EQ(cmachine.gas_remaining(), 0U);
  EXPECT_EQ(chost.call_count(), 1U);

  auto threaded = threaded_from_words(words);
  ThreadedMachine tmachine(*threaded, /*gas=*/3);
  RecordingHost thost;
  EXPECT_EQ(tmachine.run(thost), StepResult::kHalted);
  EXPECT_EQ(tmachine.gas_remaining(), 0U);
  EXPECT_EQ(thost.call_count(), 1U);
}

TEST(Rv32ThreadedTrapGas, ecallProgramBudgetSweepMatchesCanonical)
{
  // Sweep the ecall-terminated program across every budget: below 3 both
  // engines OOG with zero gas and zero syscalls; at and above 3 both halt
  // via the host with gas - 3 left and exactly one syscall.
  const std::vector<uint32_t> words = {
      addi(5, 0, 1), // x5 = 1
      addi(6, 0, 2), // x6 = 2
      kEcallWord,    // halts via RecordingHost
  };
  const auto canonical = make_program(words);
  ASSERT_NE(canonical, nullptr);
  auto threaded = threaded_from_words(words);

  for (uint64_t gas = 0; gas <= 5; ++gas) {
    Machine cmachine(canonical, 256, gas);
    RecordingHost chost;
    const StepResult cresult = cmachine.run(chost);

    ThreadedMachine tmachine(*threaded, gas);
    RecordingHost thost;
    const StepResult tresult = tmachine.run(thost);

    EXPECT_EQ(tresult, cresult) << "gas budget " << gas;
    EXPECT_EQ(tmachine.trap(), cmachine.trap()) << "gas budget " << gas;
    EXPECT_EQ(tmachine.gas_remaining(), cmachine.gas_remaining())
        << "gas budget " << gas;
    EXPECT_EQ(thost.call_count(), chost.call_count()) << "gas budget " << gas;
    if (gas >= 3) {
      EXPECT_EQ(cresult, StepResult::kHalted) << "gas budget " << gas;
      EXPECT_EQ(chost.call_count(), 1U) << "gas budget " << gas;
    }
    else {
      EXPECT_EQ(cresult, StepResult::kTrap) << "gas budget " << gas;
      EXPECT_EQ(cmachine.trap(), Trap::kOutOfGas) << "gas budget " << gas;
      EXPECT_EQ(chost.call_count(), 0U) << "gas budget " << gas;
    }
  }
}

TEST(Rv32ThreadedTrapGas, postHostDeficitResumeMatchesCanonicalConsensusState)
{
  // #3832: a recoverable invalid-syscall host debit leaves a partial budget, so
  // the resumed post-ecall run [addi; ori] (two standalone I-type slots, cost
  // 2) is unaffordable with one gas remaining and executes speculatively in
  // deficit. The speculative run writes x12 and advances pc past the canonical
  // failing boundary -- but that state is frame-local: a trap discards it, and
  // the RV32 runtime propagates only the trap classification and gas consumed
  // (rv32_contract.cc invoke_internal reads neither pc nor registers on a
  // trap). The consensus-visible pair (trap, gas_remaining) must therefore
  // match canonical even though pc/regs diverge -- the same guarantee
  // outOfGasMidRunSettlesAtNextSeam documents for the non-resume case, here on
  // the post-host resume path.
  const std::vector<uint32_t> words = {
      addi(10, 0, -1),                          // x10 = -1 (bad syscall number)
      kEcallWord,                               // routes to a 10-gas NoSyscall
      addi(11, 0, 5),                           // resumed run head
      test_program::i_type(0x13U, 12, 6, 0, 7), // ori x12, x0, 7 (speculative)
  };

  const auto canonical = make_program(words);
  ASSERT_NE(canonical, nullptr);
  Machine cmachine(canonical, /*memory_bytes=*/256, /*gas=*/13);
  GasHost chost(/*gas_per_call=*/10);
  const StepResult cresult = cmachine.run(chost);

  auto threaded = threaded_from_words(words);
  ASSERT_NE(threaded, nullptr);
  ThreadedMachine tmachine(*threaded, /*gas=*/13);
  GasHost thost(/*gas_per_call=*/10);
  const StepResult tresult = tmachine.run(thost);

  // Consensus-visible outputs agree between the two engines.
  EXPECT_EQ(tresult, cresult);
  EXPECT_EQ(cresult, StepResult::kTrap);
  EXPECT_EQ(tmachine.trap(), cmachine.trap());
  EXPECT_EQ(cmachine.trap(), Trap::kOutOfGas);
  EXPECT_EQ(tmachine.gas_remaining(), cmachine.gas_remaining());
  EXPECT_EQ(cmachine.gas_remaining(), 0U);
  EXPECT_EQ(thost.call_count(), chost.call_count());
  EXPECT_EQ(chost.call_count(), 1U);

  // Frame-local, trap-discarded state legitimately diverges: canonical stops at
  // the ori boundary (pc 12, x12 untouched); the threaded deficit run also ran
  // the unpayable ori (pc 16, x12 = 7). Neither pc nor x12 is consensus-visible
  // after a trap, so this divergence is by design, not a consensus fault.
  EXPECT_EQ(cmachine.pc(), 12U);
  EXPECT_EQ(cmachine.reg(12), 0U);
  EXPECT_EQ(tmachine.pc(), 16U);
  EXPECT_EQ(tmachine.reg(12), 7U);
}

TEST(Rv32ThreadedTrapGas, deficitRunEndingInEbreakReportsOutOfGas)
{
  // The speculative run reaches its ebreak barrier, but canonical never got
  // there: the deficit settles as kOutOfGas, not kBreakpoint.
  const std::vector<uint32_t> words = {
      addi(5, 0, 1), // x5 = 1 (canonical spends its whole budget here)
      kEbreakWord,   // reached only speculatively
  };
  expect_trap_gas_parity(words, Trap::kOutOfGas,
                         /*expected_gas_remaining=*/0, /*check_pc=*/false,
                         /*gas_limit=*/1);
}

TEST(Rv32ThreadedTrapGas, deficitRunEndingInUnimpReportsOutOfGas)
{
  const std::vector<uint32_t> words = {
      addi(5, 0, 1), // x5 = 1
      kUnimpWord,    // reached only speculatively
  };
  expect_trap_gas_parity(words, Trap::kOutOfGas,
                         /*expected_gas_remaining=*/0, /*check_pc=*/false,
                         /*gas_limit=*/1);
}

TEST(Rv32ThreadedTrapGas, deficitTakenBranchToBadTargetReportsOutOfGas)
{
  using test_program::branch;
  // The speculative run's barrier is a taken branch to an out-of-range
  // target; the baked bad-target handler must settle the deficit as
  // kOutOfGas, not kBadPc.
  const std::vector<uint32_t> words = {
      addi(5, 0, 1),         // x5 = 1
      branch(0, 0, 0, 4096), // beq taken to OOB target, speculative
  };
  expect_trap_gas_parity(words, Trap::kOutOfGas,
                         /*expected_gas_remaining=*/0, /*check_pc=*/false,
                         /*gas_limit=*/1);
}

TEST(Rv32ThreadedTrapGas, deficitJalOutOfRangeReportsOutOfGas)
{
  using test_program::j_type;
  const std::vector<uint32_t> words = {
      addi(5, 0, 1),   // x5 = 1
      j_type(1, 4096), // jal to OOB target, speculative
  };
  expect_trap_gas_parity(words, Trap::kOutOfGas,
                         /*expected_gas_remaining=*/0, /*check_pc=*/false,
                         /*gas_limit=*/1);
}

TEST(Rv32ThreadedTrapGas, deficitFallOffEndReportsOutOfGas)
{
  // The speculative run falls off the end of the program; the sentinel must
  // settle the deficit as kOutOfGas, not kBadPc.
  const std::vector<uint32_t> words = {
      addi(5, 0, 1), // x5 = 1
      addi(6, 0, 2), // fused with the first; speculative
  };
  expect_trap_gas_parity(words, Trap::kOutOfGas,
                         /*expected_gas_remaining=*/0, /*check_pc=*/false,
                         /*gas_limit=*/1);
}

TEST(Rv32ThreadedTrapGas, deficitMemoryFaultPastFenceReportsOutOfGas)
{
  using test_program::load;
  // The lw faults during speculation, but canonical OOGed before reaching
  // it: the suffix refund cannot clear the deficit (1 - 4 + 2 < 0), so the
  // fault settles as kOutOfGas with zero gas, not kBadMemory.
  const std::vector<uint32_t> words = {
      addi(1, 0, 1024),  // x1 = 1024 (canonical spends its budget here)
      load(4, 2, 1, 0),  // lw x4, 0(x1) -> faults speculatively
      op(7, 6, 6, 0, 0), // add x7, x6, x6 (refunded suffix)
      op(8, 6, 6, 0, 0), // add x8, x6, x6 (refunded suffix)
  };
  expect_trap_gas_parity(words, Trap::kOutOfGas,
                         /*expected_gas_remaining=*/0, /*check_pc=*/false,
                         /*gas_limit=*/1);
}

TEST(Rv32ThreadedTrapGas, deficitFusedAluBranchSettlesAtTargetHead)
{
  using test_program::branch;
  // The deficit run ends in a fused addi;bne whose taken edge enters the
  // target run via enter_run -- the seam that catches the negative balance.
  const std::vector<uint32_t> words = {
      addi(1, 1, 1),      // x1 += 1 (fused head)
      branch(1, 1, 0, 8), // bne x1, x0, +8 -> taken (fused tail)
      addi(6, 0, 99),     // skipped
      addi(7, 0, 42),     // target head; deficit caught here
  };
  auto threaded = threaded_from_words(words);
  EXPECT_EQ(ThreadedMachinePreInstantiationTestPeer::handler_at(*threaded, 0),
            alu_branch_handler<false>(Op::kAddi, Op::kBne));
  expect_trap_gas_parity(words, Trap::kOutOfGas,
                         /*expected_gas_remaining=*/0, /*check_pc=*/false,
                         /*gas_limit=*/1);
}

TEST(Rv32ThreadedTrapGas, deficitFusedAuipcJalrSettlesAtTargetHead)
{
  using test_program::jalr;
  using test_program::u_type;
  // The deficit run ends in a fused auipc;jalr far call; the static target's
  // enter_run catches the negative balance.
  const std::vector<uint32_t> words = {
      addi(5, 0, 1),       // x5 = 1 (canonical OOGs at the auipc)
      u_type(0x17U, 1, 0), // auipc x1, 0 (fused head)
      jalr(2, 1, 8),       // jalr x2, 8(x1) -> pc 12 (fused tail)
      addi(6, 0, 7),       // target head; deficit caught here
  };
  auto threaded = threaded_from_words(words);
  EXPECT_EQ(ThreadedMachinePreInstantiationTestPeer::handler_at(*threaded, 1),
            (&op_auipc_jalr<false>));
  expect_trap_gas_parity(words, Trap::kOutOfGas,
                         /*expected_gas_remaining=*/0, /*check_pc=*/false,
                         /*gas_limit=*/1);
}

// --- Non-memory trap classes: already exact, pinned so they stay exact.
// A blanket refund in trap_at would over-credit these (the next slot's
// gas_to_run belongs to the *next*, never-charged run at a barrier).

TEST(Rv32ThreadedTrapGas, takenBranchToBadTargetGasParity)
{
  using test_program::branch;
  // The branch is a barrier: its run charge already ends at the branch.
  // Charged: addi, beq. (Trap pcs are not part of the invariant.)
  const std::vector<uint32_t> words = {
      addi(5, 0, 1),         // x5 = 1
      branch(0, 0, 0, 4096), // beq x0, x0, +4096 -> taken, target OOB
  };
  expect_trap_gas_parity(words, Trap::kBadPc,
                         /*expected_gas_remaining=*/100 -
                             (kBaseInstructionGas + kBranchInstructionGas),
                         /*check_pc=*/false);
}

TEST(Rv32ThreadedTrapGas, jalOutOfRangeGasParity)
{
  using test_program::j_type;
  // Out-of-range jal bakes trap_at<kBadPc> as the slot's own handler; jal is
  // a barrier so its run charge is exact. Charged: addi, jal = 4 -> 96.
  const std::vector<uint32_t> words = {
      addi(5, 0, 1),   // x5 = 1
      j_type(1, 4096), // jal x1, +4096 -> target OOB
  };
  expect_trap_gas_parity(words, Trap::kBadPc,
                         /*expected_gas_remaining=*/100 -
                             (kBaseInstructionGas + kDirectJumpGas),
                         /*check_pc=*/false);
}

TEST(Rv32ThreadedTrapGas, fallOffEndGasParity)
{
  // Sequential fall-off past the last instruction: the sentinel charges
  // nothing in either engine. Charged: both addis = 2 -> 98.
  const std::vector<uint32_t> words = {
      addi(5, 0, 1), // x5 = 1
      addi(6, 0, 2), // x6 = 2
  };
  expect_trap_gas_parity(words, Trap::kBadPc,
                         /*expected_gas_remaining=*/98);
}

TEST(Rv32ThreadedTrapGas, ebreakGasParity)
{
  // ebreak is a barrier charged as its own run; the instruction after it is
  // never charged. Charged: addi, ebreak = 2 -> 98.
  const std::vector<uint32_t> words = {
      addi(5, 0, 1), // x5 = 1
      kEbreakWord,   // ebreak -> kBreakpoint
      addi(6, 0, 2), // never charged
  };
  expect_trap_gas_parity(words, Trap::kBreakpoint,
                         /*expected_gas_remaining=*/98);
}

TEST(Rv32ThreadedTrapGas, unimpGasParity)
{
  // unimp is a barrier charged as its own run. Charged: addi, unimp = 2 ->
  // 98.
  const std::vector<uint32_t> words = {
      addi(5, 0, 1), // x5 = 1
      kUnimpWord,    // unimp -> kInvalidInstruction
      addi(6, 0, 2), // never charged
  };
  expect_trap_gas_parity(words, Trap::kInvalidInstruction,
                         /*expected_gas_remaining=*/98);
}

// --- Host-consumed ecall gas
// ----------------------------------------------------
//
// GasHost charges a fixed cost per ECALL to exercise host debits, host-induced
// out-of-gas, and deficits after resuming guest execution.

// Drive `words` through the canonical Machine and both (untraced/traced)
// ThreadedMachine instantiations under the same gas-consuming host, and require
// the consensus-visible outcome (result, trap, gas_remaining) and the host-call
// count to agree.
void
expect_ecall_gas_parity(std::span<const uint32_t> words, uint64_t host_gas,
                        uint64_t gas_limit, uint32_t memory_bytes = 256)
{
  const auto canonical = make_program(words);
  ASSERT_NE(canonical, nullptr);
  Machine cmachine(canonical, memory_bytes, gas_limit);
  GasHost chost(host_gas);
  const StepResult cresult = cmachine.run(chost);

  auto threaded = threaded_from_words(words, memory_bytes);
  ThreadedMachine tmachine(*threaded, gas_limit);
  GasHost thost(host_gas);
  const StepResult tresult = tmachine.run(thost);

  EXPECT_EQ(tresult, cresult) << "gas_limit " << gas_limit;
  EXPECT_EQ(tmachine.trap(), cmachine.trap()) << "gas_limit " << gas_limit;
  EXPECT_EQ(tmachine.gas_remaining(), cmachine.gas_remaining())
      << "gas_limit " << gas_limit;
  EXPECT_EQ(thost.call_count(), chost.call_count())
      << "gas_limit " << gas_limit;

  auto traced = threaded_from_words(words, memory_bytes, /*trace=*/true);
  ThreadedMachine trmachine(*traced, gas_limit);
  GasHost trhost(host_gas);
  TraceObserver tobs;
  const StepResult trresult = trmachine.run(trhost, tobs);
  EXPECT_EQ(trresult, cresult) << "traced gas_limit " << gas_limit;
  EXPECT_EQ(trmachine.trap(), cmachine.trap())
      << "traced gas_limit " << gas_limit;
  EXPECT_EQ(trmachine.gas_remaining(), cmachine.gas_remaining())
      << "traced gas_limit " << gas_limit;
  EXPECT_EQ(trhost.call_count(), chost.call_count())
      << "traced gas_limit " << gas_limit;
}

TEST(Rv32ThreadedTrapGas, hostConsumedGasChargedIdenticallyOnContinue)
{
  // a0=1 ; ecall (host debits 20, continues) ; a1=5 ; a2=7 -> fall off (bad
  // pc). Charged: run1 [addi,ecall]=2, host=20, run2 [addi,addi]=2 -> 24 total.
  // Both engines must reflect the host's 20 gas in the final gas_remaining.
  const std::vector<uint32_t> words = {
      addi(10, 0, 1),
      kEcallWord,
      addi(11, 0, 5),
      addi(12, 0, 7),
  };
  const auto canonical = make_program(words);
  ASSERT_NE(canonical, nullptr);
  Machine cmachine(canonical, 256, /*gas=*/100);
  GasHost chost(/*gas_per_call=*/20);
  EXPECT_EQ(cmachine.run(chost), StepResult::kTrap);
  EXPECT_EQ(cmachine.trap(), Trap::kBadPc);
  EXPECT_EQ(cmachine.gas_remaining(), 76U); // 100 - 24
  EXPECT_EQ(chost.call_count(), 1U);

  auto threaded = threaded_from_words(words);
  ThreadedMachine tmachine(*threaded, /*gas=*/100);
  GasHost thost(/*gas_per_call=*/20);
  EXPECT_EQ(tmachine.run(thost), StepResult::kTrap);
  EXPECT_EQ(tmachine.trap(), Trap::kBadPc);
  EXPECT_EQ(tmachine.gas_remaining(), 76U); // must match: host gas debited too
  EXPECT_EQ(thost.call_count(), 1U);
}

TEST(Rv32ThreadedTrapGas, hostGasExhaustionTrapsOutOfGasInBothEngines)
{
  // The budget covers run1 [addi,ecall]=2 and reaches the host, but not the
  // host's 20-gas charge: both engines settle (kOutOfGas, 0) AFTER the one host
  // call. This is the only test that hits ThreadedMachine::apply_ecall's
  // host-gas out-of-gas branch (gas_remaining_ < result.gas_consumed).
  const std::vector<uint32_t> words = {addi(10, 0, 1), kEcallWord,
                                       addi(11, 0, 5)};
  const auto canonical = make_program(words);
  ASSERT_NE(canonical, nullptr);
  Machine cmachine(canonical, 256, /*gas=*/10);
  GasHost chost(/*gas_per_call=*/20);
  EXPECT_EQ(cmachine.run(chost), StepResult::kTrap);
  EXPECT_EQ(cmachine.trap(), Trap::kOutOfGas);
  EXPECT_EQ(cmachine.gas_remaining(), 0U);
  EXPECT_EQ(chost.call_count(), 1U); // host was reached before it OOGed

  auto threaded = threaded_from_words(words);
  ThreadedMachine tmachine(*threaded, /*gas=*/10);
  GasHost thost(/*gas_per_call=*/20);
  EXPECT_EQ(tmachine.run(thost), StepResult::kTrap);
  EXPECT_EQ(tmachine.trap(), Trap::kOutOfGas);
  EXPECT_EQ(tmachine.gas_remaining(), 0U);
  EXPECT_EQ(thost.call_count(), 1U);
}

TEST(Rv32ThreadedTrapGas, deficitRunAfterEcallResumeReportsOutOfGas)
{
  // The deficit machinery engaging on a run AFTER an ecall resume. run1
  // [addi,ecall]=2 + host 20 = 22 consumed, leaving 1; the resumed run2
  // [addi,addi] costs 2, so it is unaffordable. Canonical OOGs at run2's second
  // addi; the threaded engine executes run2 in deficit and settles (kOutOfGas,
  // 0) at the fall-off seam -- with the syscall already committed exactly once
  // (the resumed run's deficit must not re-drive or suppress the prior ecall).
  const std::vector<uint32_t> words = {
      addi(10, 0, 1),
      kEcallWord,
      addi(11, 0, 5),
      addi(12, 0, 7),
  };
  const auto canonical = make_program(words);
  ASSERT_NE(canonical, nullptr);
  Machine cmachine(canonical, 256, /*gas=*/23);
  GasHost chost(/*gas_per_call=*/20);
  EXPECT_EQ(cmachine.run(chost), StepResult::kTrap);
  EXPECT_EQ(cmachine.trap(), Trap::kOutOfGas);
  EXPECT_EQ(cmachine.gas_remaining(), 0U);
  EXPECT_EQ(chost.call_count(), 1U);

  auto threaded = threaded_from_words(words);
  ThreadedMachine tmachine(*threaded, /*gas=*/23);
  GasHost thost(/*gas_per_call=*/20);
  EXPECT_EQ(tmachine.run(thost), StepResult::kTrap);
  EXPECT_EQ(tmachine.trap(), Trap::kOutOfGas);
  EXPECT_EQ(tmachine.gas_remaining(), 0U);
  EXPECT_EQ(thost.call_count(), 1U); // syscall committed once, not re-run
}

TEST(Rv32ThreadedTrapGas, hostConsumedGasParityBudgetSweep)
{
  // Sweep every budget across the ecall-continuing program with a 20-gas host:
  // below the run-1 charge (deficit ecall, syscall suppressed), through the
  // host-gas OOG window (one call, then kOutOfGas), through the post-resume
  // deficit window, up to full completion (kBadPc). Every budget must match the
  // canonical per-instruction ground truth.
  const std::vector<uint32_t> words = {
      addi(10, 0, 1),
      kEcallWord,
      addi(11, 0, 5),
      addi(12, 0, 7),
  };
  for (uint64_t gas = 0; gas <= 28; ++gas) {
    expect_ecall_gas_parity(words, /*host_gas=*/20, /*gas_limit=*/gas);
  }
}

TEST(Rv32ThreadedTrapGas, loadBreakCarrierFaultRefundsNoSuffix)
{
  using test_program::load;
  using test_program::op;
  // Make a faulting lw the break carrier of its chunk. As many divs as fit
  // alongside one lw, then that faulting lw, form the lead chunk; a FULL
  // kMaxRunGas chunk of divs follows. The lowering places breaks greedily from
  // the tail: the trailing divs fill one chunk exactly, and the lw cannot fold
  // into it (its own gas + kMaxRunGas > kMaxRunGas), so the lw becomes the
  // break carrier. Every lead div executes; the lw faults. Canonical charges
  // the lead chunk in full; the threaded break-variant lw must refund NO suffix
  // (its successor heads the next, uncharged chunk), leaving the same amount
  // charged. A non-Brk refund would credit the next chunk's whole kMaxRunGas.
  constexpr size_t kLeadDivs = (kMaxRunGas - kWideLoadGas) / kDivInstructionGas;
  constexpr size_t kTrailDivs = kMaxRunGas / kDivInstructionGas;
  std::vector<uint32_t> words(kLeadDivs, op(3, 1, 2, 4, 0x01)); // valid divs
  words.push_back(load(4, 2, 0,
                       2047)); // lw x4, 2047(x0) -> OOB fault at break carrier
  words.insert(words.end(), kTrailDivs,
               op(3, 1, 2, 4, 0x01)); // full trailing chunk (never reached)

  auto threaded = threaded_from_words(words);
  EXPECT_EQ(ThreadedMachinePreInstantiationTestPeer::handler_at(*threaded,
                                                                kLeadDivs),
            (&op_load<false, 4, false, true>));

  const uint64_t charged = (kLeadDivs * kDivInstructionGas) + kWideLoadGas;
  expect_trap_gas_parity(words, Trap::kBadMemory,
                         /*expected_gas_remaining=*/20000 - charged,
                         /*check_pc=*/true, /*gas_limit=*/20000);
}

TEST(Rv32ThreadedTrapGas, storeBreakCarrierFaultRefundsNoSuffix)
{
  using test_program::op;
  using test_program::store;
  // As above, but the break carrier is a faulting sw. Same chunk arithmetic:
  // as many divs as fit alongside one store, then that store, then a FULL
  // kMaxRunGas chunk the tail-greedy lowering cannot fold the store into, so
  // the store is the break carrier. The whole lead chunk is charged; the
  // break-variant sw refunds no suffix.
  constexpr size_t kLeadDivs =
      (kMaxRunGas - kBaseInstructionGas) / kDivInstructionGas;
  constexpr size_t kTrailDivs = kMaxRunGas / kDivInstructionGas;
  std::vector<uint32_t> words(kLeadDivs, op(3, 1, 2, 4, 0x01)); // valid divs
  words.push_back(store(0, 2, 2047,
                        2)); // sw x2, 2047(x0) -> OOB fault at break carrier
  words.insert(words.end(), kTrailDivs,
               op(3, 1, 2, 4, 0x01)); // full trailing chunk (never reached)

  auto threaded = threaded_from_words(words);
  EXPECT_EQ(ThreadedMachinePreInstantiationTestPeer::handler_at(*threaded,
                                                                kLeadDivs),
            (&op_store<false, 4, true>));

  const uint64_t charged =
      (kLeadDivs * kDivInstructionGas) + kBaseInstructionGas;
  expect_trap_gas_parity(words, Trap::kBadMemory,
                         /*expected_gas_remaining=*/20000 - charged,
                         /*check_pc=*/true, /*gas_limit=*/20000);
}

// Sweep every budget 0..max_budget over `words` lowered with a non-default
// chunk cap `max_run_gas`, holding the untraced and traced threaded engines to
// the canonical (StepResult, trap, gas_remaining) at each budget. The small
// cap places break carriers inside short programs, so the carrier refund and
// deficit seams get swept without kMaxRunGas-scale div chains.
void
expect_budget_sweep_parity_capped(std::span<const uint32_t> words,
                                  uint32_t max_run_gas, uint64_t max_budget)
{
  const auto canonical = make_program(words);
  ASSERT_NE(canonical, nullptr);
  auto threaded = threaded_from_words(words, /*total_memory_size=*/256,
                                      /*trace=*/false, max_run_gas);
  auto traced = threaded_from_words(words, /*total_memory_size=*/256,
                                    /*trace=*/true, max_run_gas);
  for (uint64_t budget = 0; budget <= max_budget; ++budget) {
    Machine cmachine(canonical, 256, budget);
    RecordingHost chost;
    const StepResult cresult = cmachine.run(chost);

    ThreadedMachine tmachine(*threaded, budget);
    RecordingHost thost;
    EXPECT_EQ(tmachine.run(thost), cresult) << "budget " << budget;
    EXPECT_EQ(tmachine.trap(), cmachine.trap()) << "budget " << budget;
    EXPECT_EQ(tmachine.gas_remaining(), cmachine.gas_remaining())
        << "budget " << budget;

    ThreadedMachine trmachine(*traced, budget);
    RecordingHost trhost;
    TraceObserver tobs;
    EXPECT_EQ(trmachine.run(trhost, tobs), cresult) << "budget " << budget;
    EXPECT_EQ(trmachine.trap(), cmachine.trap()) << "budget " << budget;
    EXPECT_EQ(trmachine.gas_remaining(), cmachine.gas_remaining())
        << "budget " << budget;
  }
}

// The smallest cap create() accepts: it clamps to at least kMaxInstructionGas
// so a valid split exists for every single instruction.
constexpr uint32_t kMinRunGasCap = static_cast<uint32_t>(kMaxInstructionGas);

TEST(Rv32ThreadedTrapGas, cappedLoadFaultOnCarrierBudgetSweep)
{
  using test_program::load;
  // At kMinRunGasCap, LW fills a chunk by itself. Its break-carrier fault
  // refunds no suffix gas. Sweep budgets across the prefix and faulting load.
  std::vector<uint32_t> words(7, addi(1, 0, 1));
  words.push_back(load(5, 2, 0, 300)); // slot 7: OOB lw -> carrier
  words.insert(words.end(), 7, addi(2, 0, 2));
  words.push_back(kEcallWord);
  auto threaded = threaded_from_words(words, /*total_memory_size=*/256,
                                      /*trace=*/false, kMinRunGasCap);
  EXPECT_EQ(ThreadedMachinePreInstantiationTestPeer::handler_at(*threaded, 7),
            (&op_load<false, 4, false, true>));
  expect_budget_sweep_parity_capped(words, kMinRunGasCap, /*max_budget=*/20);
}

TEST(Rv32ThreadedTrapGas, cappedLoadFaultAtChunkHeadAfterCarrierBudgetSweep)
{
  using test_program::load;
  // At kMinRunGasCap, LW fills a chunk by itself. The preceding ADDI must
  // carry a break, so the fault follows enter_run's charge for the load.
  std::vector<uint32_t> words(8, addi(1, 0, 1));
  words.push_back(load(5, 2, 0, 300)); // slot 8: OOB lw at a chunk head
  words.insert(words.end(), 6, addi(2, 0, 2));
  words.push_back(kEcallWord);
  auto threaded = threaded_from_words(words, /*total_memory_size=*/256,
                                      /*trace=*/false, kMinRunGasCap);
  EXPECT_EQ(ThreadedMachinePreInstantiationTestPeer::handler_at(*threaded, 7),
            (&op_ri<false, add_op, true>));
  expect_budget_sweep_parity_capped(words, kMinRunGasCap, /*max_budget=*/20);
}

TEST(Rv32ThreadedTrapGas, cappedLoadFaultMidSecondChunkBudgetSweep)
{
  using test_program::load;
  // [9 addi][LW][5 addi][ecall] (16 slots) under a cap chosen so the faulting
  // lw sits MID-chunk in the second chunk, past a break carrier. Budgets that
  // enter that chunk in deficit leave the fault in the unaffordable suffix
  // (canonical OOGs at or before the lw -> kOutOfGas, 0); the budget that pays
  // exactly through the lw must still settle to kBadMemory with zero
  // remaining; larger budgets refund the unexecuted suffix.
  //
  // Not kMinRunGasCap: that floor is one instruction's worth of gas, and a wide
  // load fills a whole chunk on its own there, which would make the lw a chunk
  // head and stop testing the mid-chunk case. Size the cap off the load
  // instead, so it keeps holding the load plus neighbours on both sides.
  constexpr uint32_t kCap = 4 * kWideLoadGas;
  static_assert(kCap >= kMaxInstructionGas, "every instruction must fit a run");
  std::vector<uint32_t> words(9, addi(1, 0, 1));
  words.push_back(load(5, 2, 0, 300)); // slot 9: OOB lw mid chunk 2
  words.insert(words.end(), 5, addi(2, 0, 2));
  words.push_back(kEcallWord);
  auto threaded = threaded_from_words(words, /*total_memory_size=*/256,
                                      /*trace=*/false, kCap);
  EXPECT_EQ(ThreadedMachinePreInstantiationTestPeer::handler_at(*threaded, 5),
            (&op_ri<false, add_op, true>));
  expect_budget_sweep_parity_capped(words, kCap, /*max_budget=*/20);
}

TEST(Rv32ThreadedTrapGas, addressWraparoundTrapsLikeCanonical)
{
  using test_program::load;
  using test_program::store;
  // Accesses whose [addr, addr+width) wraps past 2^32 must trap kBadMemory in
  // both engines. The two bounds predicates are different forms of the same
  // check (canonical: subtraction, host.h:15; threaded: uint64 widening,
  // host.h:30), so the wrap seam -- where a naive uint32 addr+width would
  // wrap to a small in-bounds value -- is pinned here explicitly.
  {
    // lw at 0xFFFFFFFE: [0xFFFFFFFE, +4) wraps.
    const std::vector<uint32_t> words = {addi(1, 0, -2), load(2, 2, 1, 0)};
    expect_trap_gas_parity(words, Trap::kBadMemory,
                           /*expected_gas_remaining=*/
                           100 - (kBaseInstructionGas + kWideLoadGas));
  }
  {
    // sw at 0xFFFFFFFE.
    const std::vector<uint32_t> words = {addi(1, 0, -2), store(1, 2, 0, 2)};
    expect_trap_gas_parity(words, Trap::kBadMemory,
                           /*expected_gas_remaining=*/98);
  }
  {
    // lh at 0xFFFFFFFF: the two-byte range crosses zero.
    const std::vector<uint32_t> words = {addi(1, 0, -1), load(2, 1, 1, 0)};
    expect_trap_gas_parity(words, Trap::kBadMemory,
                           /*expected_gas_remaining=*/
                           100 - (kBaseInstructionGas + kWideLoadGas));
  }
  {
    // lb at 0xFFFFFFFF: addr+1 lands exactly on 2^32.
    const std::vector<uint32_t> words = {addi(1, 0, -1), load(2, 0, 1, 0)};
    expect_trap_gas_parity(words, Trap::kBadMemory,
                           /*expected_gas_remaining=*/98);
  }
  {
    // base+imm wraps mod 2^32 before the bounds check: 1 + (-2) = 0xFFFFFFFF.
    const std::vector<uint32_t> words = {addi(1, 0, 1), load(2, 0, 1, -2)};
    expect_trap_gas_parity(words, Trap::kBadMemory,
                           /*expected_gas_remaining=*/98);
  }
}

// --- Load/store runs: invariants for wider memory fusion ---------------------
//
// Long load/store runs, held to canonical at every budget under every lowering.
// A fault charges through the faulting member and refunds the rest of its
// chunk, so a fused group must trap at that member, not at its head.

// Caps each memory-run program is lowered with: the production cap, and small
// caps that move break carriers through the run.
constexpr std::array<uint32_t, 6> kMemoryRunCaps = {kMinRunGasCap, 4, 5, 7, 11,
                                                    kMaxRunGas};
constexpr std::array<uint32_t, 1> kProductionCapOnly = {kMaxRunGas};

struct MemoryRunProgram {
  std::vector<uint32_t> words;
  std::vector<uint8_t> image; // initial data memory, placed at address 0
  uint32_t memory_bytes = 256;
  RecordingHost::OnEcall on_ecall = RecordingHost::OnEcall::kHaltWithA0;
};

// Gas for executing each of `words` once, from the canonical price table.
uint64_t
static_gas(std::span<const uint32_t> words)
{
  uint64_t gas = 0;
  for (const uint32_t word : words) {
    const DecodeResult decoded = decode_instruction(word);
    EXPECT_TRUE(decoded.has_value());
    gas += decoded.value().gas_cost;
  }
  return gas;
}

std::vector<uint8_t>
patterned_image(uint32_t bytes)
{
  std::vector<uint8_t> image(bytes);
  for (uint32_t i = 0; i < bytes; ++i) {
    image[i] = static_cast<uint8_t>((i * 37U) + 11U);
  }
  return image;
}

// A load or store whose base register the caller supplies, so a test can send
// one member of a run out of bounds without changing its cost.
struct MemOp {
  bool is_store;
  uint8_t funct3; // one of the kFunct3* values below
  uint8_t reg;    // load destination or store source
  int16_t offset;

  static constexpr MemOp load(uint8_t f3, uint8_t rd, int16_t imm)
  {
    return MemOp{.is_store = false, .funct3 = f3, .reg = rd, .offset = imm};
  }

  static constexpr MemOp store(uint8_t f3, uint8_t rs2, int16_t imm)
  {
    return MemOp{.is_store = true, .funct3 = f3, .reg = rs2, .offset = imm};
  }

  [[nodiscard]] uint32_t encode(uint8_t base) const
  {
    return is_store ? test_program::store(base, reg, offset, funct3)
                    : test_program::load(reg, funct3, base, offset);
  }
};

constexpr uint8_t kFunct3Lb = 0;
constexpr uint8_t kFunct3Lh = 1;
constexpr uint8_t kFunct3Lw = 2;
constexpr uint8_t kFunct3Lbu = 4;
constexpr uint8_t kFunct3Lhu = 5;
constexpr uint8_t kFunct3Sb = 0;
constexpr uint8_t kFunct3Sh = 1;
constexpr uint8_t kFunct3Sw = 2;

// One program, its canonical Machine, and every threaded lowering of it: each
// cap, fused and unfused, untraced (the production handlers) and, unless
// `traced` is false, traced.
class MemoryRunHarness {
public:
  explicit MemoryRunHarness(MemoryRunProgram program,
                            std::span<const uint32_t> caps = kMemoryRunCaps,
                            bool traced = true)
    : program_(std::move(program)), canonical_(make_program(program_.words))
  {
    const std::vector<uint8_t> code = words_to_bytes(program_.words);
    for (const uint32_t cap : caps) {
      for (const bool fuse : {true, false}) {
        for (const bool trace : {false, true}) {
          if (trace && !traced) {
            continue;
          }
          auto pre =
              ThreadedMachinePreInstantiation::create(code, program_.image,
                                                      /*memory_start=*/0,
                                                      program_.memory_bytes,
                                                      trace, cap, fuse);
          EXPECT_TRUE(pre.has_value()) << "cap " << cap;
          if (pre.has_value()) {
            lowerings_.push_back(Lowering{
                .max_run_gas = cap,
                .fuse = fuse,
                .trace = trace,
                .pre = std::make_shared<const ThreadedMachinePreInstantiation>(
                    std::move(*pre))});
          }
        }
      }
    }
  }

  [[nodiscard]] bool ok() const
  {
    return canonical_ != nullptr && !lowerings_.empty();
  }

  // Canonical's outcome when the budget never binds.
  struct Unbounded {
    Trap trap;
    uint64_t charge; // gas consumed
    uint32_t pc;     // the trapping instruction's pc on a memory fault
  };
  [[nodiscard]] Unbounded unbounded() const
  {
    Machine machine = canonical_machine(kAmpleGas);
    RecordingHost host(program_.on_ecall);
    (void)machine.run(host);
    return Unbounded{.trap = machine.trap(),
                     .charge = kAmpleGas - machine.gas_remaining(),
                     .pc = machine.pc()};
  }

  // The gas charged through the fault of a program whose unbounded run ends
  // in kBadMemory.
  [[nodiscard]] uint64_t fault_charge() const
  {
    const Unbounded run = unbounded();
    EXPECT_EQ(run.trap, Trap::kBadMemory);
    return run.charge;
  }

  // Hold every lowering to canonical at `budget`. Given `fault_charge` P,
  // canonical must also end (kBadMemory, budget - P) if budget >= P, else
  // (kOutOfGas, 0).
  void expect_at(uint64_t budget,
                 std::optional<uint64_t> fault_charge = std::nullopt) const
  {
    Machine cmachine = canonical_machine(budget);
    RecordingHost chost(program_.on_ecall);
    const StepResult cresult = cmachine.run(chost);
    if (fault_charge.has_value()) {
      const bool affordable = budget >= *fault_charge;
      EXPECT_EQ(cmachine.trap(),
                affordable ? Trap::kBadMemory : Trap::kOutOfGas)
          << "canonical, budget " << budget;
      EXPECT_EQ(cmachine.gas_remaining(),
                affordable ? budget - *fault_charge : 0)
          << "canonical, budget " << budget;
    }
    for (const Lowering &lowering : lowerings_) {
      ThreadedMachine tmachine(*lowering.pre, budget);
      RecordingHost thost(program_.on_ecall);
      TraceObserver observer;
      const StepResult tresult =
          lowering.trace ? tmachine.run(thost, observer) : tmachine.run(thost);
      const std::string where = "budget " + std::to_string(budget) + ", cap " +
                                std::to_string(lowering.max_run_gas) +
                                (lowering.fuse ? ", fused" : ", unfused") +
                                (lowering.trace ? ", traced" : ", untraced");
      EXPECT_EQ(tresult, cresult) << where;
      EXPECT_EQ(tmachine.trap(), cmachine.trap()) << where;
      EXPECT_EQ(tmachine.gas_remaining(), cmachine.gas_remaining()) << where;
      EXPECT_EQ(thost.call_count(), chost.call_count()) << where;
      if (cmachine.trap() == Trap::kOutOfGas) {
        continue; // an OOG frame may hold speculative state
      }
      EXPECT_EQ(tmachine.halted(), cmachine.halted()) << where;
      EXPECT_EQ(tmachine.halt_code(), cmachine.halt_code()) << where;
      EXPECT_EQ(tmachine.pc(), cmachine.pc()) << where;
      for (size_t r = 1; r < kRegisterCount; ++r) {
        EXPECT_EQ(tmachine.reg(r), cmachine.reg(r)) << where << ", x" << r;
      }
      EXPECT_TRUE(std::ranges::equal(tmachine.memory(), cmachine.memory()))
          << where << ": memory differs";
    }
  }

  // expect_at for every budget 0..max_budget, stopping after the first budget
  // that fails.
  void expect_sweep(uint64_t max_budget,
                    std::optional<uint64_t> fault_charge = std::nullopt) const
  {
    for (uint64_t budget = 0; budget <= max_budget; ++budget) {
      expect_at(budget, fault_charge);
      if (::testing::Test::HasFailure()) {
        return;
      }
    }
  }

  // Whether the fused and unfused production lowerings differ at any slot. A
  // test meant to exercise fused handlers checks this, so it fails loudly if a
  // rule change leaves its program unfused.
  [[nodiscard]] bool fusion_engaged() const
  {
    const ThreadedMachinePreInstantiation *fused = nullptr;
    const ThreadedMachinePreInstantiation *unfused = nullptr;
    for (const Lowering &lowering : lowerings_) {
      if (lowering.max_run_gas == kMaxRunGas && !lowering.trace) {
        (lowering.fuse ? fused : unfused) = lowering.pre.get();
      }
    }
    if (fused == nullptr || unfused == nullptr) {
      return false;
    }
    for (size_t i = 0; i < program_.words.size(); ++i) {
      if (ThreadedMachinePreInstantiationTestPeer::handler_at(*fused, i) !=
          ThreadedMachinePreInstantiationTestPeer::handler_at(*unfused, i)) {
        return true;
      }
    }
    return false;
  }

private:
  static constexpr uint64_t kAmpleGas = 1'000'000;

  struct Lowering {
    uint32_t max_run_gas;
    bool fuse;
    bool trace;
    std::shared_ptr<const ThreadedMachinePreInstantiation> pre;
  };

  [[nodiscard]] Machine canonical_machine(uint64_t budget) const
  {
    Machine machine(canonical_, program_.memory_bytes, budget);
    std::ranges::copy(program_.image, machine.memory().begin());
    return machine;
  }

  MemoryRunProgram program_;
  std::shared_ptr<const Program> canonical_;
  std::vector<Lowering> lowerings_;
};

TEST(Rv32ThreadedMemoryRunGas, faultAtEveryPositionOfLoadStoreRunEveryBudget)
{
  // One run holding every adjacent load/store grouping a fusion might take;
  // each op in turn goes out of bounds, swept over every budget.
  constexpr uint8_t kBase = 1;    // x1 = 64: every access in bounds
  constexpr uint8_t kOobBase = 9; // x9 = 1024: every access out of bounds
  const std::array<MemOp, 24> body = {
      MemOp::load(kFunct3Lw, 3, 0),   // lw x3, 0(b)
      MemOp::load(kFunct3Lw, 4, 4),   // lw x4, 4(b)
      MemOp::store(kFunct3Sw, 3, 32), // sw x3, 32(b)
      MemOp::store(kFunct3Sw, 4, 36), // sw x4, 36(b)
      MemOp::load(kFunct3Lw, 5, 8),   // lw x5, 8(b)
      MemOp::store(kFunct3Sw, 5, 40), // sw x5, 40(b)
      MemOp::load(kFunct3Lh, 6, 12),  // lh x6, 12(b)
      MemOp::load(kFunct3Lhu, 7, 14), // lhu x7, 14(b)
      MemOp::store(kFunct3Sh, 6, 44), // sh x6, 44(b)
      MemOp::store(kFunct3Sh, 7, 46), // sh x7, 46(b)
      MemOp::load(kFunct3Lb, 3, 16),  // lb x3, 16(b)
      MemOp::load(kFunct3Lbu, 4, 17), // lbu x4, 17(b)
      MemOp::store(kFunct3Sb, 3, 48), // sb x3, 48(b)
      MemOp::store(kFunct3Sb, 4, 49), // sb x4, 49(b)
      MemOp::load(kFunct3Lw, 5, 20),  // lw x5, 20(b)
      MemOp::load(kFunct3Lw, 6, 24),  // lw x6, 24(b)
      MemOp::load(kFunct3Lw, 7, 28),  // lw x7, 28(b)
      MemOp::store(kFunct3Sw, 5, 52), // sw x5, 52(b)
      MemOp::store(kFunct3Sw, 6, 56), // sw x6, 56(b)
      MemOp::store(kFunct3Sw, 7, 60), // sw x7, 60(b)
      MemOp::load(kFunct3Lw, 8, 32),  // lw x8, 32(b): reads the sw x3 above
      MemOp::store(kFunct3Sw, 8, 64), // sw x8, 64(b)
      MemOp::store(kFunct3Sh, 8, 68), // sh x8, 68(b)
      MemOp::load(kFunct3Lw, 3, 36),  // lw x3, 36(b)
  };
  constexpr size_t kSetup = 2;
  const auto build = [&](std::optional<size_t> fault_at) {
    MemoryRunProgram program{.image = patterned_image(256)};
    program.words = {addi(kBase, 0, 64), addi(kOobBase, 0, 1024)};
    for (size_t i = 0; i < body.size(); ++i) {
      program.words.push_back(body[i].encode(i == fault_at ? kOobBase : kBase));
    }
    program.words.push_back(addi(10, 0, 0));
    program.words.push_back(kEcallWord);
    return program;
  };

  {
    const MemoryRunProgram program = build(std::nullopt);
    const MemoryRunHarness clean(program);
    ASSERT_TRUE(clean.ok());
    EXPECT_TRUE(clean.fusion_engaged());
    const MemoryRunHarness::Unbounded run = clean.unbounded();
    EXPECT_EQ(run.trap, Trap::kNone);
    EXPECT_EQ(run.charge, static_gas(program.words));
    clean.expect_sweep(run.charge + 3);
  }
  for (size_t k = 0; k < body.size(); ++k) {
    SCOPED_TRACE("out-of-bounds body op " + std::to_string(k));
    const MemoryRunProgram program = build(k);
    const MemoryRunHarness harness(program);
    ASSERT_TRUE(harness.ok());
    // Charged: the setup and every op through the faulting one.
    const uint64_t charge =
        static_gas(std::span(program.words).first(kSetup + k + 1));
    EXPECT_EQ(harness.fault_charge(), charge);
    harness.expect_sweep(static_gas(program.words) + 3, charge);
    if (HasFailure()) {
      return;
    }
  }
}

TEST(Rv32ThreadedMemoryRunGas, faultsAroundProductionChunkSeamOfLongCopyRun)
{
  // A ~10.8k-gas copy run split into two production chunks, faulting near the
  // seam and at the tail. Untraced only: a traced step copies all of memory.
  constexpr uint8_t kSrc = 1; // x1 = 0
  constexpr uint8_t kDst = 2; // x2 = 128
  constexpr uint8_t kOob = 9; // x9 = 1024
  constexpr size_t kBlocks = 900;
  const std::array<MemOp, 6> block = {
      MemOp::load(kFunct3Lw, 3, 0),  // lw x3, 0(src)
      MemOp::load(kFunct3Lw, 4, 4),  // lw x4, 4(src)
      MemOp::store(kFunct3Sw, 3, 0), // sw x3, 0(dst)
      MemOp::store(kFunct3Sw, 4, 4), // sw x4, 4(dst)
      MemOp::load(kFunct3Lw, 5, 8),  // lw x5, 8(src)
      MemOp::store(kFunct3Sw, 5, 8), // sw x5, 8(dst)
  };
  const auto build = [&](std::optional<size_t> fault_at) {
    MemoryRunProgram program{.image = patterned_image(256)};
    program.words = {addi(kSrc, 0, 0), addi(kDst, 0, 128), addi(kOob, 0, 1024)};
    for (size_t b = 0; b < kBlocks; ++b) {
      for (const MemOp &m : block) {
        uint8_t base = m.is_store ? kDst : kSrc;
        if (program.words.size() == fault_at) {
          base = kOob;
        }
        program.words.push_back(m.encode(base));
      }
    }
    program.words.push_back(addi(10, 0, 0));
    program.words.push_back(kEcallWord);
    return program;
  };

  const MemoryRunProgram clean_program = build(std::nullopt);
  const std::span<const uint32_t> words(clean_program.words);
  const size_t n = words.size();
  // Lowering splits greedily from the tail: the last chunk is the longest
  // suffix that fits kMaxRunGas, and the slot before it carries the break.
  size_t seam = n;
  uint64_t tail_gas = 0;
  while (seam > 0 &&
         tail_gas + static_gas(words.subspan(seam - 1, 1)) <= kMaxRunGas) {
    tail_gas += static_gas(words.subspan(seam - 1, 1));
    --seam;
  }
  const uint64_t head_gas = static_gas(words.first(seam));
  const uint64_t total_gas = head_gas + tail_gas;
  ASSERT_GT(seam, 3U + 8U);        // the seam window stays inside the body
  ASSERT_LE(head_gas, kMaxRunGas); // exactly two chunks

  {
    const MemoryRunHarness clean(clean_program, kProductionCapOnly,
                                 /*traced=*/false);
    ASSERT_TRUE(clean.ok());
    for (const uint64_t budget : {head_gas - 1, head_gas, head_gas + 1,
                                  total_gas - 1, total_gas, total_gas + 1}) {
      clean.expect_at(budget);
    }
  }

  std::vector<size_t> fault_positions;
  for (size_t k = seam - 8; k <= seam + 8; ++k) {
    fault_positions.push_back(k);
  }
  for (size_t k = n - 6; k <= n - 3; ++k) { // n-2 and n-1 are addi;ecall
    fault_positions.push_back(k);
  }
  for (const size_t k : fault_positions) {
    SCOPED_TRACE("out-of-bounds op at slot " + std::to_string(k) +
                 ", seam at slot " + std::to_string(seam));
    const MemoryRunHarness harness(build(k), kProductionCapOnly,
                                   /*traced=*/false);
    ASSERT_TRUE(harness.ok());
    const uint64_t charge = harness.fault_charge();
    EXPECT_EQ(charge, static_gas(words.first(k + 1)));
    // A dense window below the fault near the seam; deeper in, only boundary
    // budgets, since each one re-executes thousands of ops.
    std::vector<uint64_t> budgets = {
        0, 1, head_gas - 1, head_gas, head_gas + 1, (head_gas + charge) / 2};
    const uint64_t window = k <= seam + 8 ? 40 : 2;
    for (uint64_t budget = charge > window ? charge - window : 0;
         budget <= charge + 2; ++budget) {
      budgets.push_back(budget);
    }
    for (const uint64_t budget : budgets) {
      harness.expect_at(budget, charge);
    }
    if (HasFailure()) {
      return;
    }
  }
}

TEST(Rv32ThreadedMemoryRunGas, faultOnAddressLoadedEarlierInTheSameRun)
{
  using test_program::load;
  using test_program::store;
  // Follows the chain 0 -> 16 -> ... -> 112 -> 0x1000 with x5 = load(x5), so
  // the faulting address comes from an earlier member of the same run.
  std::vector<uint8_t> image(256, 0);
  for (uint32_t node = 0; node < 8; ++node) {
    store_u32_le(image, node * 16U, node < 7 ? (node + 1) * 16U : 0x1000U);
  }
  const std::vector<std::vector<uint32_t>> patterns = {
      // lw x5, 0(x5): a load whose base is the previous load's result.
      {load(5, 2, 5, 0)},
      // ... then sw x5, 4(x5): a store through the loaded pointer.
      {load(5, 2, 5, 0), store(5, 5, 4, 2)},
      // ... then lbu x6, 3(x5): a narrow load through it.
      {load(5, 2, 5, 0), load(6, 4, 5, 3)},
      // ... then lw x6, 4(x5); sw x6, 8(x5): the middle of three faults.
      {load(5, 2, 5, 0), load(6, 2, 5, 4), store(5, 6, 8, 2)},
  };
  for (size_t p = 0; p < patterns.size(); ++p) {
    SCOPED_TRACE("pattern " + std::to_string(p));
    MemoryRunProgram program{.image = image};
    program.words = {addi(5, 0, 0)};
    for (int rep = 0; rep < 9; ++rep) {
      program.words.insert(program.words.end(), patterns[p].begin(),
                           patterns[p].end());
    }
    program.words.push_back(addi(10, 0, 0));
    program.words.push_back(kEcallWord);
    const MemoryRunHarness harness(program);
    ASSERT_TRUE(harness.ok());
    harness.expect_sweep(static_gas(program.words) + 3, harness.fault_charge());
    if (HasFailure()) {
      return;
    }
  }
}

TEST(Rv32ThreadedMemoryRunGas, copyLoopOverrunAfterEnteringMidGroup)
{
  using test_program::j_type;
  using test_program::load;
  using test_program::store;
  // A copy loop that overruns its destination or source on a later pass; the
  // first pass enters at each of the first four members in turn.
  struct Overrun {
    const char *pointer;
    int32_t src;
    int32_t dst;
  };
  const std::array<Overrun, 2> overruns = {{
      // Eighth pass: sw x3, 0(x2) at x2 = 256.
      {.pointer = "destination", .src = 0, .dst = 200},
      // Fifth pass: lw x4, 4(x1) at x1 = 252.
      {.pointer = "source", .src = 220, .dst = 0},
  }};
  for (const Overrun &overrun : overruns) {
    for (int32_t entry = 0; entry < 4; ++entry) {
      SCOPED_TRACE(std::string(overrun.pointer) + " overrun, first pass " +
                   "enters loop member " + std::to_string(entry));
      MemoryRunProgram program{.image = patterned_image(256)};
      program.words = {
          addi(1, 0, overrun.src),
          addi(2, 0, overrun.dst),
          j_type(0, 4 * (1 + entry)), // jal x0, loop + 4 * entry
          load(3, 2, 1, 0),           // loop: lw x3, 0(x1)
          load(4, 2, 1, 4),           // lw x4, 4(x1)
          store(2, 3, 0, 2),          // sw x3, 0(x2)
          store(2, 4, 4, 2),          // sw x4, 4(x2)
          addi(1, 1, 8),              // x1 += 8
          addi(2, 2, 8),              // x2 += 8
          j_type(0, -24),             // jal x0, loop
      };
      const MemoryRunHarness harness(program);
      ASSERT_TRUE(harness.ok());
      // A pass is one run, so the budgets past the fault that still enter
      // its run in deficit end within one pass's gas.
      const uint64_t charge = harness.fault_charge();
      harness.expect_sweep(charge + static_gas(program.words), charge);
      if (HasFailure()) {
        return;
      }
    }
  }
}

TEST(Rv32ThreadedMemoryRunGas, randomLoadStoreRunsMatchCanonicalAtEveryBudget)
{
  using test_program::branch;
  using test_program::load;
  using test_program::store;
  // Seeded programs, mostly loads and stores, with in-bounds, straddling,
  // far-out-of-bounds, and loaded bases, and varied terminators.
  std::mt19937_64 rng(0x6d656d72756eULL); // "memrun"
  const auto pick = [&](uint32_t n) {
    return static_cast<uint32_t>(rng() % n);
  };
  const auto reg = [&](uint32_t first, uint32_t count) {
    return static_cast<uint8_t>(first + pick(count));
  };
  const auto mem_op = [&] {
    constexpr std::array<uint8_t, 9> kBases = {1, 1, 1, 2, 9, 3, 4, 5, 6};
    constexpr std::array<uint8_t, 5> kLoads = {kFunct3Lb, kFunct3Lh, kFunct3Lw,
                                               kFunct3Lbu, kFunct3Lhu};
    constexpr std::array<uint8_t, 3> kStores = {kFunct3Sb, kFunct3Sh,
                                                kFunct3Sw};
    const uint8_t base = kBases[pick(kBases.size())];
    const auto offset = static_cast<int32_t>(pick(16));
    return pick(2) == 0
               ? load(reg(3, 4), kLoads[pick(kLoads.size())], base, offset)
               : store(base, reg(3, 4), offset, kStores[pick(kStores.size())]);
  };
  for (int index = 0; index < 120; ++index) {
    MemoryRunProgram program{.image = std::vector<uint8_t>(256)};
    for (uint8_t &byte : program.image) {
      byte = static_cast<uint8_t>(pick(64));
    }
    program.words = {
        addi(1, 0, static_cast<int32_t>(pick(128))),     // x1: in bounds
        addi(2, 0, static_cast<int32_t>(255 - pick(4))), // x2: straddles end
        addi(9, 0, 1024),                                // x9: out of bounds
    };
    const uint32_t body = 8 + pick(33);
    for (uint32_t i = 0; i < body; ++i) {
      switch (pick(20)) {
      case 0: // pointer bump
        program.words.push_back(
            addi(reg(3, 4), reg(1, 6), static_cast<int32_t>(pick(32))));
        break;
      case 1: // short forward bne, possibly past the end
        program.words.push_back(
            branch(1, reg(3, 4), 0, 4 * static_cast<int32_t>(1 + pick(3))));
        break;
      default:
        program.words.push_back(mem_op());
        break;
      }
    }
    switch (pick(4)) {
    case 0:
      program.words.push_back(addi(10, 0, 0));
      program.words.push_back(kEcallWord);
      break;
    case 1:
      program.words.push_back(kEbreakWord);
      break;
    case 2:
      break; // falls off the end
    default:
      program.on_ecall = RecordingHost::OnEcall::kContinue;
      program.words.push_back(kEcallWord);
      program.words.push_back(mem_op());
      program.words.push_back(mem_op());
      program.words.push_back(kEbreakWord);
      break;
    }
    SCOPED_TRACE("program " + std::to_string(index));
    const MemoryRunHarness harness(program);
    ASSERT_TRUE(harness.ok());
    harness.expect_sweep(harness.unbounded().charge + 3);
    if (HasFailure()) {
      return;
    }
  }
}

// --- Wide load runs: shapes from compiled contracts
// ---------------------------
//
// Runs of eight or more lw transcribed from contracts built with thruput
// 0.48.0. One base can only fault at the ends of its offset range, so sweeping
// each base across both ends of memory reaches every fault a group can take.

// RV32 ABI register numbers, so the transcribed runs read like disassembly.
enum AbiReg : uint8_t {
  kRa = 1,
  kSp = 2,
  kT0 = 5,
  kT1 = 6,
  kT2 = 7,
  kS0 = 8,
  kS1 = 9,
  kA0 = 10,
  kA1 = 11,
  kA2 = 12,
  kA3 = 13,
  kA4 = 14,
  kA5 = 15,
  kA6 = 16,
  kA7 = 17,
  kS2 = 18,
  kS3 = 19,
  kS4 = 20,
  kS5 = 21,
  kS6 = 22,
  kS7 = 23,
  kS8 = 24,
  kS9 = 25,
  kS10 = 26,
  kS11 = 27,
  kT3 = 28,
  kT4 = 29,
  kT5 = 30,
  kT6 = 31,
};

uint32_t
lw(uint8_t rd, int32_t offset, uint8_t base)
{
  return test_program::load(rd, kFunct3Lw, base, offset);
}

uint32_t
sw(uint8_t rs2, int32_t offset, uint8_t base)
{
  return test_program::store(base, rs2, offset, kFunct3Sw);
}

struct WideRun {
  const char *source; // contract@slot it was transcribed from
  std::vector<uint32_t> words;
};

std::vector<WideRun>
real_wide_runs()
{
  return {
      {.source = "erc165_probe@51: halves; the last load rewrites its base",
       .words = {lw(kA5, 16, kA0), lw(kA6, 20, kA0), lw(kA7, 24, kA0),
                 lw(kT0, 28, kA0), lw(kA3, 0, kA0), lw(kA2, 4, kA0),
                 lw(kA1, 8, kA0), lw(kA0, 12, kA0)}},
      {.source = "itc_erc20@1004: two bases; member 5 rewrites the first",
       .words = {lw(kA1, 0, kT1), lw(kA6, 4, kT1), lw(kA3, 8, kT1),
                 lw(kA4, 12, kT1), lw(kA0, 40, kSp), lw(kT1, 44, kSp),
                 lw(kA7, 48, kSp), lw(kA2, 52, kSp)}},
      {.source = "math_syscall_test@1940: twelve loads from two bases",
       .words = {lw(kS0, 8, kSp), lw(kS1, 12, kSp), lw(kS2, 16, kSp),
                 lw(kS3, 20, kSp), lw(kA2, 16, kT0), lw(kA3, 20, kT0),
                 lw(kA4, 24, kT0), lw(kA5, 28, kT0), lw(kA6, 0, kT0),
                 lw(kA7, 4, kT0), lw(kT1, 8, kT0), lw(kT0, 12, kT0)}},
      {.source = "math_syscall_test@3648: sixteen loads from three bases",
       .words = {lw(kA0, 0, kA0), lw(kA1, 4, kS2), lw(kA2, 8, kS2),
                 lw(kA3, 12, kS2), lw(kA4, 16, kS2), lw(kA5, 20, kS2),
                 lw(kA6, 24, kS2), lw(kA7, 28, kS2), lw(kT0, 0, kS1),
                 lw(kT1, 4, kS1), lw(kT2, 8, kS1), lw(kT3, 12, kS1),
                 lw(kT4, 16, kS1), lw(kT5, 20, kS1), lw(kT6, 24, kS1),
                 lw(kS4, 28, kS1)}},
      {.source = "default_wallet@739: thirteen-load epilogue",
       .words = {lw(kRa, 204, kSp), lw(kS0, 200, kSp), lw(kS1, 196, kSp),
                 lw(kS2, 192, kSp), lw(kS3, 188, kSp), lw(kS4, 184, kSp),
                 lw(kS5, 180, kSp), lw(kS6, 176, kSp), lw(kS7, 172, kSp),
                 lw(kS8, 168, kSp), lw(kS9, 164, kSp), lw(kS10, 160, kSp),
                 lw(kS11, 156, kSp)}},
      {.source = "airdrop_faucet@234: unaligned halves",
       .words = {lw(kA1, 17, kS5), lw(kA3, 21, kS5), lw(kT1, 25, kS5),
                 lw(kT2, 29, kS5), lw(kT3, 1, kS5), lw(kT4, 5, kS5),
                 lw(kT5, 9, kS5), lw(kT6, 13, kS5)}},
      {.source = "default_wallet@2068: seven interleaved lw;sw pairs",
       .words = {lw(kA4, 0, kA3), sw(kA4, 0, kS6), lw(kA4, 4, kA3),
                 sw(kA4, 4, kS6), lw(kA4, 8, kA3), sw(kA4, 8, kS6),
                 lw(kA4, 12, kA3), sw(kA4, 12, kS6), lw(kA4, 16, kA3),
                 sw(kA4, 16, kS6), lw(kA4, 20, kA3), sw(kA4, 20, kS6),
                 lw(kA4, 24, kA3), sw(kA4, 24, kS6)}},
  };
}

struct MemberAccess {
  uint8_t base;
  int32_t offset;
  uint32_t width;
};

MemberAccess
member_access(uint32_t word)
{
  const DecodedInstruction d = decode_instruction(word).value();
  uint32_t width = 4;
  if (d.op == Op::kLb || d.op == Op::kLbu || d.op == Op::kSb) {
    width = 1;
  }
  else if (d.op == Op::kLh || d.op == Op::kLhu || d.op == Op::kSh) {
    width = 2;
  }
  return MemberAccess{.base = d.rs1, .offset = d.immediate, .width = width};
}

// The first member of `run` that leaves [0, memory_bytes) with each base
// register at its value in `regs`, by plain arithmetic. Valid for runs that,
// like the compiled ones, never read a base after a member rewrites it.
std::optional<size_t>
first_out_of_bounds(std::span<const uint32_t> run,
                    const std::array<int32_t, kRegisterCount> &regs,
                    uint32_t memory_bytes)
{
  for (size_t i = 0; i < run.size(); ++i) {
    const MemberAccess a = member_access(run[i]);
    const auto address = static_cast<uint32_t>(regs[a.base] + a.offset);
    if (uint64_t{address} + a.width > memory_bytes) {
      return i;
    }
  }
  return std::nullopt;
}

// `run` with each of its base registers set first, then an ecall to halt.
MemoryRunProgram
wide_run_program(std::span<const uint32_t> run,
                 const std::array<int32_t, kRegisterCount> &regs,
                 std::span<const uint8_t> bases)
{
  MemoryRunProgram program{.image = patterned_image(256)};
  for (const uint8_t base : bases) {
    program.words.push_back(addi(base, 0, regs[base]));
  }
  program.words.insert(program.words.end(), run.begin(), run.end());
  program.words.push_back(kEcallWord);
  return program;
}

// Base registers of `run` in order of first use.
std::vector<uint8_t>
bases_of(std::span<const uint32_t> run)
{
  std::vector<uint8_t> bases;
  for (const uint32_t word : run) {
    const uint8_t base = member_access(word).base;
    if (std::ranges::find(bases, base) == bases.end()) {
      bases.push_back(base);
    }
  }
  return bases;
}

// In-bounds starting values: each base gets its own 80-byte region.
std::array<int32_t, kRegisterCount>
default_bases(std::span<const uint8_t> bases)
{
  std::array<int32_t, kRegisterCount> regs = {};
  for (size_t k = 0; k < bases.size(); ++k) {
    regs[bases[k]] = static_cast<int32_t>(80 * k);
  }
  return regs;
}

// Every value of `base` that puts the end of memory, or address zero, inside
// or next to the range of offsets the run reads or writes through it.
std::vector<int32_t>
boundary_values(std::span<const uint32_t> run, uint8_t base,
                uint32_t memory_bytes)
{
  int32_t lo = std::numeric_limits<int32_t>::max();
  int32_t hi = std::numeric_limits<int32_t>::min();
  for (const uint32_t word : run) {
    const MemberAccess a = member_access(word);
    if (a.base == base) {
      lo = std::min(lo, a.offset);
      hi = std::max(hi, a.offset + static_cast<int32_t>(a.width));
    }
  }
  const auto top = static_cast<int32_t>(memory_bytes);
  std::vector<int32_t> values;
  for (int32_t v = top - hi - 1; v <= top - lo + 1; ++v) {
    values.push_back(v);
  }
  for (int32_t v = -hi - 1; v <= -lo + 1; ++v) {
    values.push_back(v);
  }
  return values;
}

TEST(Rv32ThreadedMemoryRunGas, realWideLoadRunsFaultWhereverTheirBasesReach)
{
  // Each base, swept alone, takes every fault its group can reach. Canonical's
  // trap pc must name the member the arithmetic picks, and every lowering must
  // match canonical at every budget. Untraced only, for time; the
  // data-dependency test runs traced lowerings through wide-group faults.
  constexpr uint32_t kMemory = 256;
  constexpr std::array<uint32_t, 2> kCaps = {kMaxRunGas, 13};
  for (const WideRun &run : real_wide_runs()) {
    SCOPED_TRACE(run.source);
    const std::vector<uint8_t> bases = bases_of(run.words);
    for (const uint8_t swept : bases) {
      for (const int32_t value : boundary_values(run.words, swept, kMemory)) {
        SCOPED_TRACE("x" + std::to_string(swept) + " = " +
                     std::to_string(value));
        std::array<int32_t, kRegisterCount> regs = default_bases(bases);
        regs[swept] = value;
        const MemoryRunProgram program =
            wide_run_program(run.words, regs, bases);
        const MemoryRunHarness harness(program, kCaps, /*traced=*/false);
        ASSERT_TRUE(harness.ok());
        const MemoryRunHarness::Unbounded unbounded = harness.unbounded();
        const std::optional<size_t> faulting =
            first_out_of_bounds(run.words, regs, kMemory);
        if (faulting.has_value()) {
          EXPECT_EQ(unbounded.trap, Trap::kBadMemory);
          EXPECT_EQ(unbounded.pc,
                    (bases.size() + *faulting) * kInstructionBytes);
          harness.expect_sweep(static_gas(program.words) + 3, unbounded.charge);
        }
        else {
          EXPECT_EQ(unbounded.trap, Trap::kNone);
          harness.expect_sweep(unbounded.charge + 3);
        }
        if (HasFailure()) {
          return;
        }
      }
    }
  }
}

TEST(Rv32ThreadedMemoryRunGas, wideLoadRunDataDependencies)
{
  // Dependencies compiled code avoids but an eight-load matcher could accept:
  // a member rewriting the base later members use, repeated and x0
  // destinations, and copies whose source and destination overlap.
  constexpr int32_t kSrc = 64;
  std::vector<MemoryRunProgram> programs;
  for (int32_t j = 0; j < 7; ++j) {
    for (const uint32_t loaded : {128U, 0x1000U}) {
      MemoryRunProgram program{.image = patterned_image(256)};
      // Member j loads the base the members after it use.
      store_u32_le(program.image,
                   static_cast<size_t>(kSrc) + (4 * static_cast<size_t>(j)),
                   loaded);
      program.words = {addi(kA0, 0, kSrc)};
      for (int32_t i = 0; i < 8; ++i) {
        const auto rd = static_cast<uint8_t>(i == j ? kA0 : kA1 + i);
        program.words.push_back(lw(rd, 4 * i, kA0));
      }
      program.words.push_back(kEcallWord);
      programs.push_back(std::move(program));
    }
  }
  {
    MemoryRunProgram program{.image = patterned_image(256)};
    program.words = {addi(kA0, 0, kSrc), lw(kA1, 0, kA0), lw(kA2, 4, kA0),
                     lw(kA1, 8, kA0),    lw(0, 12, kA0),  lw(kA3, 16, kA0),
                     lw(kA2, 20, kA0),   lw(0, 24, kA0),  lw(kA1, 28, kA0),
                     kEcallWord};
    programs.push_back(std::move(program));
  }
  for (const int32_t delta : {-8, -4, -1, 1, 4, 8}) {
    // Interleaved pairs: each store can feed a later load.
    MemoryRunProgram pairs{.image = patterned_image(256)};
    pairs.words = {addi(kA3, 0, kSrc), addi(kS6, 0, kSrc + delta)};
    for (int32_t i = 0; i < 8; ++i) {
      pairs.words.push_back(lw(kA4, 4 * i, kA3));
      pairs.words.push_back(sw(kA4, 4 * i, kS6));
    }
    pairs.words.push_back(kEcallWord);
    programs.push_back(std::move(pairs));
    // The erc165_probe loads, then a store of each register back to its
    // offset: every load precedes every store.
    MemoryRunProgram split{.image = patterned_image(256)};
    split.words = {addi(kA0, 0, kSrc), addi(kS6, 0, kSrc + delta)};
    const std::vector<uint32_t> loads = real_wide_runs()[0].words;
    split.words.insert(split.words.end(), loads.begin(), loads.end());
    for (const uint32_t load : loads) {
      const DecodedInstruction d = decode_instruction(load).value();
      split.words.push_back(sw(d.rd, d.immediate, kS6));
    }
    split.words.push_back(kEcallWord);
    programs.push_back(std::move(split));
  }
  for (size_t p = 0; p < programs.size(); ++p) {
    SCOPED_TRACE("program " + std::to_string(p));
    const MemoryRunHarness harness(programs[p]);
    ASSERT_TRUE(harness.ok());
    const MemoryRunHarness::Unbounded unbounded = harness.unbounded();
    if (unbounded.trap == Trap::kBadMemory) {
      harness.expect_sweep(static_gas(programs[p].words) + 3, unbounded.charge);
    }
    else {
      harness.expect_sweep(unbounded.charge + 3);
    }
    if (HasFailure()) {
      return;
    }
  }
}

TEST(Rv32ThreadedMemoryRunGas, wideLoadRunSplitBeforeEachMemberAtProductionCap)
{
  // The erc165_probe run with the production chunk split placed before each
  // member in turn and after the last, clean and faulting at every reachable
  // member. A trailing run of addi sets where the split falls.
  constexpr uint32_t kMemory = 256;
  const std::vector<uint32_t> group = real_wide_runs()[0].words;
  const std::vector<uint8_t> bases = {kA0};
  for (size_t j = 0; j <= group.size(); ++j) {
    SCOPED_TRACE("split before member " + std::to_string(j));
    const uint64_t tail_after_split =
        static_gas(std::span(group).subspan(j)) + 1; // + the ecall
    const size_t padding = kMaxRunGas - tail_after_split;
    // Reachable faults: one base value for each member that can fault first.
    std::vector<std::array<int32_t, kRegisterCount>> cases = {
        default_bases(bases)};
    std::vector<size_t> covered;
    for (const int32_t value : boundary_values(group, kA0, kMemory)) {
      std::array<int32_t, kRegisterCount> regs = default_bases(bases);
      regs[kA0] = value;
      const std::optional<size_t> m = first_out_of_bounds(group, regs, kMemory);
      if (m.has_value() && std::ranges::find(covered, *m) == covered.end()) {
        covered.push_back(*m);
        cases.push_back(regs);
      }
    }
    EXPECT_EQ(covered.size(), 5U); // members 0-4 of the halves layout
    for (const auto &regs : cases) {
      MemoryRunProgram program = wide_run_program(group, regs, bases);
      program.words.insert(program.words.end() - 1, padding,
                           addi(kT3, kT3, 1)); // before the ecall
      const std::span<const uint32_t> words(program.words);
      // Lowering splits greedily from the tail; check the split landed.
      size_t seam = words.size();
      uint64_t tail = 0;
      while (seam > 0 &&
             tail + static_gas(words.subspan(seam - 1, 1)) <= kMaxRunGas) {
        tail += static_gas(words.subspan(seam - 1, 1));
        --seam;
      }
      ASSERT_EQ(seam, bases.size() + j);
      const uint64_t head_gas = static_gas(words.first(seam));
      const uint64_t total_gas = head_gas + tail;
      const MemoryRunHarness harness(program, kProductionCapOnly,
                                     /*traced=*/false);
      ASSERT_TRUE(harness.ok());
      const MemoryRunHarness::Unbounded unbounded = harness.unbounded();
      if (unbounded.trap == Trap::kBadMemory) {
        const uint64_t charge = unbounded.charge;
        for (const uint64_t budget :
             {uint64_t{0}, uint64_t{1}, head_gas - 1, head_gas, head_gas + 1,
              (head_gas + charge) / 2, charge - 1, charge, charge + 1,
              charge + 2}) {
          harness.expect_at(budget, charge);
        }
      }
      else {
        for (const uint64_t budget :
             {head_gas - 1, head_gas, head_gas + 1, total_gas - 1, total_gas,
              total_gas + 1}) {
          harness.expect_at(budget);
        }
      }
      if (HasFailure()) {
        return;
      }
    }
  }
}

// --- lw runs ----------------------------------------------------------------

// `words` lowered over patterned_image(memory_bytes).
std::shared_ptr<const ThreadedMachinePreInstantiation>
lowered_over_pattern(std::span<const uint32_t> words, uint32_t memory_bytes,
                     bool trace, uint32_t max_run_gas, bool fuse)
{
  auto pre_instantiation =
      ThreadedMachinePreInstantiation::create(words_to_bytes(words),
                                              patterned_image(memory_bytes),
                                              /*memory_start=*/0, memory_bytes,
                                              trace, max_run_gas, fuse);
  EXPECT_TRUE(pre_instantiation.has_value());
  return std::make_shared<const ThreadedMachinePreInstantiation>(
      std::move(pre_instantiation.value()));
}

std::vector<Handler>
handlers_of(std::span<const uint32_t> words, uint32_t memory_bytes = 256,
            uint32_t max_run_gas = kMaxRunGas, bool fuse = true)
{
  auto pre_instantiation = ThreadedMachinePreInstantiation::create(
      words_to_bytes(words), /*memory=*/{}, /*memory_start=*/0, memory_bytes,
      /*trace=*/false, max_run_gas, fuse);
  EXPECT_TRUE(pre_instantiation.has_value());
  std::vector<Handler> handlers;
  handlers.reserve(words.size());
  for (size_t i = 0; i < words.size(); ++i) {
    handlers.push_back(
        ThreadedMachinePreInstantiationTestPeer::handler_at(*pre_instantiation,
                                                            i));
  }
  return handlers;
}

// `count` lw at ascending words from `offset` off `base` into x6, x7, ...,
// then an ecall.
std::vector<uint32_t>
ascending_load_words(int32_t count, uint8_t base, int32_t offset)
{
  std::vector<uint32_t> words;
  words.reserve(static_cast<size_t>(count) + 1);
  for (int32_t k = 0; k < count; ++k) {
    words.push_back(test_program::load(static_cast<uint8_t>(6 + k), 2, base,
                                       offset + (4 * k)));
  }
  words.push_back(kEcallWord);
  return words;
}

// The untraced lw-run handler.
Handler
run_of(uint32_t n, bool descending = false)
{
  return load_run_handler(n, descending, /*trace=*/false);
}

// Runs `words` on the canonical Machine and on all four lowerings, which must
// match it exactly, all starting from patterned_image(memory_bytes) so that
// loading the wrong word shows. Returns the canonical trap.
Trap
expect_matches_canonical(std::span<const uint32_t> words, uint32_t memory_bytes,
                         uint64_t gas, uint32_t max_run_gas = kMaxRunGas)
{
  const auto program = make_program(words);
  EXPECT_NE(program, nullptr);
  if (program == nullptr) {
    return Trap::kNone;
  }
  Machine canonical(program, memory_bytes, gas);
  std::ranges::copy(patterned_image(memory_bytes), canonical.memory().begin());
  RecordingHost canonical_host;
  const ExecTrace canonical_trace = trace_execution(canonical, canonical_host);
  for (const bool fuse : {true, false}) {
    for (const bool trace : {false, true}) {
      SCOPED_TRACE(::testing::Message() << (fuse ? "fused" : "unfused")
                                        << (trace ? ", traced" : ""));
      const auto lowered =
          lowered_over_pattern(words, memory_bytes, trace, max_run_gas, fuse);
      ThreadedMachine machine(*lowered, gas);
      RecordingHost host;
      TraceObserver observer;
      EXPECT_EQ(trace ? machine.run(host, observer) : machine.run(host),
                canonical_trace.final_result);
      EXPECT_EQ(machine.trap(), canonical.trap());
      EXPECT_EQ(machine.gas_remaining(), canonical.gas_remaining());
      EXPECT_EQ(host.call_count(), canonical_host.call_count());
      if (canonical.trap() == Trap::kOutOfGas) {
        continue; // The rest is speculative state a failed call discards.
      }
      EXPECT_EQ(machine.pc(), canonical.pc());
      EXPECT_EQ(machine.halted(), canonical.halted());
      EXPECT_EQ(machine.halt_code(), canonical.halt_code());
      for (size_t r = 0; r < kRegisterCount; ++r) {
        EXPECT_EQ(machine.reg(r), canonical.reg(r)) << "x" << r;
      }
      EXPECT_TRUE(std::ranges::equal(machine.memory(), canonical.memory()));
      if (trace) {
        const ExecTrace expected = strip_trace_gas(canonical_trace);
        const ExecTrace actual = strip_trace_gas(observer.trace());
        EXPECT_EQ(describe_trace_divergence(expected, actual), "");
        for (size_t i = 0; i < expected.steps.size() && i < actual.steps.size();
             ++i) {
          EXPECT_EQ(actual.steps[i].state_before,
                    expected.steps[i].state_before)
              << "step " << i;
        }
      }
    }
  }
  return canonical.trap();
}

TEST(Rv32ThreadedLoadRun, preparationSelectsTheRunStartingAtEachSlot)
{
  using test_program::load;
  const Handler plain = &op_load<false, 4, false>;
  {
    // Four ascending words: each slot heads the run of its suffix, so a
    // branch into the middle still runs fused; the last lw stays plain.
    const std::vector<uint32_t> words = {load(6, 2, 5, 0), load(7, 2, 5, 4),
                                         load(8, 2, 5, 8), load(9, 2, 5, 12),
                                         kEcallWord};
    const auto h = handlers_of(words);
    EXPECT_EQ(h[0], run_of(4));
    EXPECT_EQ(h[1], run_of(3));
    EXPECT_EQ(h[2], run_of(2));
    EXPECT_EQ(h[3], plain);
  }
  {
    // Descending, as an epilogue restoring ra, s0, s1 from sp.
    const std::vector<uint32_t> words = {load(1, 2, 2, 28), load(8, 2, 2, 24),
                                         load(9, 2, 2, 20), kEcallWord};
    const auto h = handlers_of(words);
    EXPECT_EQ(h[0], run_of(3, /*descending=*/true));
    EXPECT_EQ(h[1], run_of(2, /*descending=*/true));
    EXPECT_EQ(h[2], plain);
  }
  {
    // Twenty words: a head covers at most kMaxLoadRun loads, and the next
    // dispatched head continues the run.
    const auto h = handlers_of(ascending_load_words(20, 5, 0));
    EXPECT_EQ(h[0], run_of(16));
    EXPECT_EQ(h[4], run_of(16));
    EXPECT_EQ(h[5], run_of(15));
    EXPECT_EQ(h[16], run_of(4));
    EXPECT_EQ(h[18], run_of(2));
    EXPECT_EQ(h[19], plain);
  }
  {
    // A load that overwrites the base can only end a run.
    const std::vector<uint32_t> words = {load(6, 2, 5, 0), load(5, 2, 5, 4),
                                         load(7, 2, 5, 8), kEcallWord};
    const auto h = handlers_of(words);
    EXPECT_EQ(h[0], run_of(2));
    EXPECT_EQ(h[1], plain);
    EXPECT_EQ(h[2], plain);
  }
  {
    // Destinations may repeat: the loads retire in program order.
    const std::vector<uint32_t> words = {load(6, 2, 5, 0), load(7, 2, 5, 4),
                                         load(6, 2, 5, 8), kEcallWord};
    EXPECT_EQ(handlers_of(words)[0], run_of(3));
  }
  {
    // The last member of an ascending run can head a descending one.
    const std::vector<uint32_t> words = {load(6, 2, 5, 4), load(7, 2, 5, 8),
                                         load(8, 2, 5, 4), load(9, 2, 5, 0),
                                         kEcallWord};
    const auto h = handlers_of(words);
    EXPECT_EQ(h[0], run_of(2));
    EXPECT_EQ(h[1], run_of(3, /*descending=*/true));
    EXPECT_EQ(h[2], run_of(2, /*descending=*/true));
  }
  {
    // x0 is an ordinary base for runs.
    const std::vector<uint32_t> words = {load(6, 2, 0, 0), load(7, 2, 0, 4),
                                         kEcallWord};
    EXPECT_EQ(handlers_of(words)[0], run_of(2));
  }
  {
    // Not runs: stride 8, a different base, the same word twice, and a
    // narrower load in between.
    const std::vector<uint32_t> words = {load(6, 2, 5, 0),   load(7, 2, 5, 8),
                                         load(8, 2, 6, 12),  load(9, 2, 5, 12),
                                         load(10, 2, 5, 12), load(14, 1, 5, 16),
                                         load(15, 2, 5, 20), kEcallWord};
    const auto h = handlers_of(words);
    for (size_t i = 0; i < 7; ++i) {
      for (uint32_t n = 2; n <= kMaxLoadRun; ++n) {
        EXPECT_NE(h[i], run_of(n)) << "slot " << i;
        EXPECT_NE(h[i], run_of(n, /*descending=*/true)) << "slot " << i;
      }
    }
  }
  {
    // A memory too small to hold two words, and calibration's unfused
    // lowering, form no runs.
    const std::vector<uint32_t> words = {load(6, 2, 5, 0), load(7, 2, 5, 4),
                                         kEcallWord};
    EXPECT_EQ(handlers_of(words, /*memory_bytes=*/7)[0], plain);
    EXPECT_EQ(handlers_of(words, 256, kMaxRunGas, /*fuse=*/false)[0], plain);
    EXPECT_EQ(handlers_of(words, /*memory_bytes=*/8)[0], run_of(2));
  }
  {
    // Under a 9-gas cap, chunks split this run after slot 2, which becomes a
    // break carrier; no run includes it.
    const auto h =
        handlers_of(ascending_load_words(5, 5, 0), 256, 3 * kWideLoadGas);
    EXPECT_EQ(h[0], run_of(2));
    EXPECT_EQ(h[1], plain);
    EXPECT_EQ(h[2], (&op_load<false, 4, false, true>));
    EXPECT_EQ(h[3], run_of(2));
    EXPECT_EQ(h[4], plain);
  }
}

TEST(Rv32ThreadedLoadRun, loweringEndsRunsAtASlotItDidNotSee)
{
  using test_program::load;
  // Slots 1 and 3 load consecutive words; slot 2 is not a load.
  const std::vector<uint32_t> words = {load(6, 2, 5, 0), load(7, 2, 5, 4),
                                       op(9, 9, 9, 0, 0), load(8, 2, 5, 8)};
  const std::vector<uint8_t> code = words_to_bytes(words);
  const auto program = ThreadedProgram::create(code);
  ASSERT_TRUE(program.has_value());
  std::vector<Instr> d;
  d.reserve(words.size());
  for (size_t i = 0; i < words.size(); ++i) {
    d.push_back(program->instruction_at(i).value());
  }
  {
    MemoryRunLowering runs(256, /*trace=*/false);
    EXPECT_EQ(runs.lower(3, d[3], true), nullptr);
    EXPECT_EQ(runs.lower(2, d[2], true), nullptr);
    EXPECT_EQ(runs.lower(1, d[1], true), nullptr);
    EXPECT_EQ(runs.lower(0, d[0], true), run_of(2));
  }
  {
    // Slot 2 skipped, as if another rule had taken it. Slot 1 must not link
    // to slot 3: that run would execute slot 2 as a load.
    MemoryRunLowering runs(256, /*trace=*/false);
    EXPECT_EQ(runs.lower(3, d[3], true), nullptr);
    EXPECT_EQ(runs.lower(1, d[1], true), nullptr);
    EXPECT_EQ(runs.lower(0, d[0], true), run_of(2));
  }
  {
    // A slot that may not join (a break carrier) ends runs before it.
    MemoryRunLowering runs(256, /*trace=*/false);
    EXPECT_EQ(runs.lower(1, d[1], false), nullptr);
    EXPECT_EQ(runs.lower(0, d[0], true), nullptr);
  }
}

TEST(Rv32ThreadedLoadRun, runTakesALastLoadThatHeadsALoadUsePair)
{
  using test_program::load;
  // lw x8 and the add reading it form a load-use pair. The run still takes
  // all three loads; the pair stays installed for entries at lw x8.
  const std::vector<uint32_t> words = {load(6, 2, 5, 0), load(7, 2, 5, 4),
                                       load(8, 2, 5, 8), op(9, 8, 6, 0, 0),
                                       kEcallWord};
  const auto h = handlers_of(words);
  EXPECT_EQ(h[0], run_of(3));
  EXPECT_EQ(h[1], run_of(2));
  EXPECT_EQ(h[2], (fused_load_handler<false>(Op::kLw, Op::kAdd, true)));
  EXPECT_EQ(expect_matches_canonical(words, 256, 100), Trap::kNone);
}

// x5 = 64; distinct words over [64, 128); then x5 = base.
std::vector<uint32_t>
load_run_prelude(int32_t base)
{
  using test_program::store;
  std::vector<uint32_t> words = {addi(5, 0, 64)};
  for (int32_t k = 0; k < 16; ++k) {
    words.push_back(addi(10, 0, 0x100 + (k * 0x11)));
    words.push_back(store(5, 10, 4 * k, 2));
  }
  words.push_back(addi(5, 0, base));
  return words;
}

TEST(Rv32ThreadedLoadRun, inBoundsRunsMatchCanonical)
{
  using test_program::load;
  std::vector<uint32_t> words = load_run_prelude(64);
  // Ascending, then descending, runs of every length 2..16, each ended by a
  // separator add.
  for (const bool descending : {false, true}) {
    for (int32_t n = 2; n <= 16; ++n) {
      for (int32_t k = 0; k < n; ++k) {
        const int32_t offset = descending ? 60 - (4 * k) : 4 * k;
        words.push_back(load(static_cast<uint8_t>(6 + k), 2, 5, offset));
      }
      words.push_back(op(3, 0, 0, 0, 0));
    }
  }
  // An x0 destination, unaligned words, a repeated destination, and a run
  // ended by a load into its base.
  words.push_back(load(0, 2, 5, 0));
  words.push_back(load(7, 2, 5, 4));
  words.push_back(op(3, 0, 0, 0, 0));
  words.push_back(load(8, 2, 5, 1));
  words.push_back(load(9, 2, 5, 5));
  words.push_back(load(10, 2, 5, 9));
  words.push_back(op(3, 0, 0, 0, 0));
  words.push_back(load(12, 2, 5, 24));
  words.push_back(load(13, 2, 5, 28));
  words.push_back(load(12, 2, 5, 32));
  words.push_back(op(3, 0, 0, 0, 0));
  words.push_back(load(11, 2, 5, 16));
  words.push_back(load(5, 2, 5, 20));
  words.push_back(kEcallWord);
  EXPECT_EQ(expect_matches_canonical(words, 256, 10'000), Trap::kNone);
}

TEST(Rv32ThreadedLoadRun, failingRunTrapsAtItsFirstOutOfBoundsLoad)
{
  using test_program::load;
  // An add, the run, and two adds (unexecuted suffix to refund). The run
  // traps at its first out-of-bounds load, having charged the add and every
  // load up to that one.
  struct Case {
    int32_t base;
    std::vector<int32_t> offsets;
    uint32_t memory_bytes;
    uint32_t faulting_load;
  };
  const std::vector<Case> cases = {
      {244, {0, 4, 8, 12}, 256, 3},  // last load straddles the end
      {256, {0, 4, 8}, 256, 0},      // first load past the end
      {250, {0, 4}, 256, 1},         // unaligned: [254, 258) straddles
      {0, {8, 4, 0, -4}, 256, 3},    // descending into 0xfffffffc
      {-8, {0, 4, 8}, 256, 0},       // starts at 0xfffffff8
      {-4, {0, 4}, 256, 0},          // 0xfffffffc, then wraps to 0
      {0, {0, -4}, 256, 1},          // descending wraps after 0
      {252, {4, 0, -4, -8}, 256, 0}, // descending, head past the end
      {4, {0, 4}, 8, 1},             // memory holds only the first word
  };
  for (const Case &c : cases) {
    SCOPED_TRACE(::testing::Message()
                 << "base " << c.base << " head offset " << c.offsets[0]);
    std::vector<uint32_t> words = {addi(5, 0, c.base)};
    for (size_t k = 0; k < c.offsets.size(); ++k) {
      words.push_back(load(static_cast<uint8_t>(6 + k), 2, 5, c.offsets[k]));
    }
    words.push_back(op(20, 0, 0, 0, 0));
    words.push_back(op(21, 0, 0, 0, 0));
    EXPECT_EQ(handlers_of(words, c.memory_bytes)[1],
              run_of(static_cast<uint32_t>(c.offsets.size()),
                     c.offsets[1] < c.offsets[0]))
        << "the run did not fuse";
    for (const bool trace : {false, true}) {
      auto threaded = threaded_from_words(words, c.memory_bytes, trace);
      ThreadedMachine machine(*threaded, 100);
      RecordingHost host;
      TraceObserver observer;
      EXPECT_EQ(trace ? machine.run(host, observer) : machine.run(host),
                StepResult::kTrap);
      EXPECT_EQ(machine.trap(), Trap::kBadMemory);
      EXPECT_EQ(machine.pc(), (1 + c.faulting_load) * kInstructionBytes);
      EXPECT_EQ(machine.gas_remaining(),
                100 - (kBaseInstructionGas +
                       ((c.faulting_load + 1) * kWideLoadGas)));
    }
    EXPECT_EQ(expect_matches_canonical(words, c.memory_bytes, 100),
              Trap::kBadMemory);
    // Budgets that run out before, at, and after the faulting load.
    for (uint64_t gas = 0; gas <= 20; ++gas) {
      SCOPED_TRACE(gas);
      expect_matches_canonical(words, c.memory_bytes, gas);
    }
  }
}

TEST(Rv32ThreadedLoadRun, outOfGasInsideARunMatchesCanonical)
{
  using test_program::load;
  // Every budget from zero to past the program's cost, so execution runs out
  // before, inside and after an in-bounds run of eight, in both directions.
  for (const bool descending : {false, true}) {
    SCOPED_TRACE(descending ? "descending" : "ascending");
    std::vector<uint32_t> words = {addi(5, 0, 64)};
    for (int32_t k = 0; k < 8; ++k) {
      words.push_back(load(static_cast<uint8_t>(6 + k), 2, 5,
                           descending ? 28 - (4 * k) : 4 * k));
    }
    words.push_back(op(20, 6, 7, 0, 0));
    words.push_back(kEcallWord);
    EXPECT_EQ(handlers_of(words)[1], run_of(8, descending));
    // addi, eight lw, add, ecall.
    constexpr uint64_t kCost = (3 * kBaseInstructionGas) + (8 * kWideLoadGas);
    for (uint64_t gas = 0; gas <= kCost + 2; ++gas) {
      SCOPED_TRACE(gas);
      EXPECT_EQ(expect_matches_canonical(words, 256, gas),
                gas < kCost ? Trap::kOutOfGas : Trap::kNone);
    }
  }
}

TEST(Rv32ThreadedLoadRun, wrappedRunWithinBoundsRunsFused)
{
  using test_program::load;
  using test_program::store;
  // base 0xfffffff8: offsets 8, 12, 16 address words 0, 4, 8 after wrapping.
  // The check sees the wrapped head and stays on the fused path.
  std::vector<uint32_t> words = load_run_prelude(-8);
  for (int32_t k = 0; k < 3; ++k) {
    words.push_back(addi(10, 0, 0x7a0 + k));
    words.push_back(store(0, 10, 4 * k, 2)); // seed words 0, 4, 8
  }
  const size_t head = words.size();
  words.push_back(load(6, 2, 5, 8));
  words.push_back(load(7, 2, 5, 12));
  words.push_back(load(8, 2, 5, 16));
  words.push_back(kEcallWord);
  EXPECT_EQ(handlers_of(words)[head], run_of(3));
  EXPECT_EQ(expect_matches_canonical(words, 256, 1000), Trap::kNone);
}

TEST(Rv32ThreadedLoadRun, branchIntoTheMiddleOfARun)
{
  using test_program::branch;
  using test_program::load;
  // The branch skips two loads and lands on the third, which heads the run of
  // the remaining two. With base 64 every word is in bounds; with base 252
  // the run entered at the third straddles the end and faults at the fourth.
  for (const int32_t base : {64, 252}) {
    SCOPED_TRACE(base);
    std::vector<uint32_t> words = load_run_prelude(base);
    const size_t first = words.size() + 1;
    words.push_back(branch(0, 0, 0, 12));
    words.push_back(load(6, 2, 5, -8));
    words.push_back(load(7, 2, 5, -4));
    words.push_back(load(8, 2, 5, 0)); // branch target
    words.push_back(load(9, 2, 5, 4));
    words.push_back(kEcallWord);
    const auto h = handlers_of(words);
    EXPECT_EQ(h[first], run_of(4));
    EXPECT_EQ(h[first + 2], run_of(2));
    EXPECT_EQ(expect_matches_canonical(words, 256, 1000),
              base == 252 ? Trap::kBadMemory : Trap::kNone);
  }
}

TEST(Rv32ThreadedLoadRun, overlappingRunsMatchCanonical)
{
  using test_program::load;
  // The run at slot 1 covers four words, the last out of bounds; its fallback
  // continues through the members' own runs to the faulting load.
  const std::vector<uint32_t> straddling = {
      addi(5, 0, 244),   load(6, 2, 5, 0),   load(7, 2, 5, 4), load(8, 2, 5, 8),
      load(6, 2, 5, 12), op(20, 0, 0, 0, 0), kEcallWord};
  EXPECT_EQ(expect_matches_canonical(straddling, 256, 100), Trap::kBadMemory);
  // The last member of an in-bounds ascending run heads a descending run
  // that wraps below 0; the engine dispatches the next slot's descending run,
  // which fails its check and faults at slot 4 like canonical execution.
  const std::vector<uint32_t> turning = {addi(5, 0, -4),   load(6, 2, 5, 4),
                                         load(7, 2, 5, 8), load(8, 2, 5, 4),
                                         load(9, 2, 5, 0), op(20, 0, 0, 0, 0),
                                         kEcallWord};
  EXPECT_EQ(expect_matches_canonical(turning, 256, 100), Trap::kBadMemory);
  auto threaded = threaded_from_words(turning, 256);
  ThreadedMachine machine(*threaded, 100);
  RecordingHost host;
  EXPECT_EQ(machine.run(host), StepResult::kTrap);
  EXPECT_EQ(machine.pc(), 4 * kInstructionBytes);
}

TEST(Rv32ThreadedLoadRun, loopOverRunsMatchesCanonical)
{
  using test_program::j_type;
  using test_program::load;
  // Each pass moves the base up a word and runs a two-load run, then a
  // four-load run. When the base reaches 244 the four-load run's last word is
  // out of bounds while the two-load run is still in bounds; both engines
  // trap at that fourth load.
  const std::vector<uint32_t> words = {
      addi(5, 5, 4),     load(6, 2, 5, 0),   load(7, 2, 5, 4),
      op(3, 0, 0, 0, 0), load(8, 2, 5, 0),   load(9, 2, 5, 4),
      load(10, 2, 5, 8), load(11, 2, 5, 12), j_type(0, -32),
  };
  EXPECT_EQ(expect_matches_canonical(words, 256, 10'000), Trap::kBadMemory);
  auto threaded = threaded_from_words(words, 256);
  ThreadedMachine machine(*threaded, 10'000);
  RecordingHost host;
  EXPECT_EQ(machine.run(host), StepResult::kTrap);
  EXPECT_EQ(machine.pc(), 7 * kInstructionBytes);
  EXPECT_EQ(machine.reg(5), 244U);
}

TEST(Rv32ThreadedLoadRun, breakCarrierSplitBudgetSweep)
{
  // The 9-gas-cap layout from the selection test (runs at slots 0 and 3, a
  // carrier at slot 2), in bounds and with the last word out of bounds.
  for (const int32_t base : {64, 256 - 16}) {
    SCOPED_TRACE(base);
    const std::vector<uint32_t> words = ascending_load_words(5, 0, base);
    for (uint64_t gas = 0; gas <= 24; ++gas) {
      SCOPED_TRACE(gas);
      expect_matches_canonical(words, 256, gas, 3 * kWideLoadGas);
    }
  }
}

// Random programs dense in same-base lw runs, over patterned memory: random
// directions, lengths, direction changes, unaligned and wrapping bases,
// destinations that repeat or overwrite the base, stores and forward branches
// between runs, small memories, and budgets small enough to stop mid-run.
TEST(Rv32ThreadedLoadRun, randomProgramsMatchCanonical)
{
  using test_program::branch;
  using test_program::load;
  using test_program::store;
  using test_program::u_type;
  constexpr std::array<uint32_t, 8> kMemorySizes = {0,   7,   16,   64,
                                                    255, 256, 1024, 4096};
  size_t faulted = 0;
  for (uint64_t seed = 0; seed < 400; ++seed) {
    std::mt19937_64 rng((seed * 0xd1b54a32d192ed03ULL) + 7);
    const uint32_t memory_bytes = kMemorySizes[rng() % kMemorySizes.size()];
    auto base_value = [&]() -> uint32_t {
      switch (rng() % 4) {
      case 0: // near the end of memory
        return memory_bytes - 32 + static_cast<uint32_t>(rng() % 48);
      case 1: // near zero, either side
        return static_cast<uint32_t>(static_cast<int32_t>(rng() % 64) - 32);
      default:
        return static_cast<uint32_t>(rng() % (memory_bytes + 16));
      }
    };
    std::vector<uint32_t> words;
    for (uint8_t base = 5; base <= 7; ++base) {
      const uint32_t v = base_value();
      const uint32_t hi = (v + 0x800U) & 0xfffff000U;
      words.push_back(u_type(0x37, base, hi));
      words.push_back(addi(base, base, static_cast<int32_t>(v - hi)));
    }
    const size_t groups = 4 + (rng() % 8);
    for (size_t g = 0; g < groups; ++g) {
      const auto base = static_cast<uint8_t>(5 + (rng() % 3));
      int32_t step = (rng() % 3 == 0) ? -4 : 4;
      const size_t length = 1 + (rng() % 18);
      int32_t offset = static_cast<int32_t>(rng() % 64) - 24;
      for (size_t k = 0; k < length; ++k) {
        // Mostly fresh destinations; sometimes the base or a repeat.
        auto rd = static_cast<uint8_t>(8 + ((k + g) % 20));
        if (rng() % 10 == 0) {
          rd = base;
        }
        else if (rng() % 10 == 0) {
          rd = static_cast<uint8_t>(8 + (rng() % 20));
        }
        words.push_back(load(rd, 2, base, offset));
        if (rng() % 12 == 0) {
          step = -step; // turn around mid-run
        }
        offset += step;
      }
      switch (rng() % 4) {
      case 0:
        words.push_back(store(base, static_cast<uint8_t>(8 + (rng() % 20)),
                              static_cast<int32_t>(rng() % 32), 2));
        break;
      case 1:
        // Forward skip of one or two instructions, possibly into a run.
        words.push_back(
            branch(0, 0, 0, static_cast<int32_t>(4 * (2 + (rng() % 2)))));
        break;
      default:
        words.push_back(op(3, 0, 0, 0, 0));
        break;
      }
    }
    words.insert(words.end(), 3, kEcallWord);
    const uint64_t gas = (rng() % 4 == 0) ? rng() % 40 : 10'000;
    SCOPED_TRACE(::testing::Message() << "seed " << seed << " memory "
                                      << memory_bytes << " gas " << gas);
    if (expect_matches_canonical(words, memory_bytes, gas) ==
        Trap::kBadMemory) {
      ++faulted;
    }
  }
  // Failing runs must actually be exercised, not just in-bounds ones.
  EXPECT_GE(faulted, 40U);
}

// --- sw runs ----------------------------------------------------------------

// The untraced sw-run handler.
Handler
store_run_of(uint32_t n, bool descending = false)
{
  return store_run_handler(n, descending, /*trace=*/false);
}

// x6..x21 = distinct values to store; then x5 = base.
std::vector<uint32_t>
store_run_prelude(int32_t base)
{
  std::vector<uint32_t> words;
  words.reserve(17);
  for (int32_t k = 0; k < 16; ++k) {
    words.push_back(addi(static_cast<uint8_t>(6 + k), 0, 0x101 + (k * 0x23)));
  }
  words.push_back(addi(5, 0, base));
  return words;
}

TEST(Rv32ThreadedStoreRun, preparationSelectsTheRunStartingAtEachSlot)
{
  using test_program::load;
  using test_program::store;
  const Handler plain = &op_store<false, 4>;
  {
    // Four ascending words: each slot heads the run of its suffix.
    const std::vector<uint32_t> words = {store(5, 6, 0, 2), store(5, 7, 4, 2),
                                         store(5, 8, 8, 2), store(5, 9, 12, 2),
                                         kEcallWord};
    const auto h = handlers_of(words);
    EXPECT_EQ(h[0], store_run_of(4));
    EXPECT_EQ(h[1], store_run_of(3));
    EXPECT_EQ(h[2], store_run_of(2));
    EXPECT_EQ(h[3], plain);
  }
  {
    // Descending, as a prologue saving ra, s0, s1 to sp.
    const std::vector<uint32_t> words = {store(2, 1, 28, 2), store(2, 8, 24, 2),
                                         store(2, 9, 20, 2), kEcallWord};
    const auto h = handlers_of(words);
    EXPECT_EQ(h[0], store_run_of(3, /*descending=*/true));
    EXPECT_EQ(h[1], store_run_of(2, /*descending=*/true));
    EXPECT_EQ(h[2], plain);
  }
  {
    // Twenty words: a head covers at most kMaxStoreRun stores, and the next
    // dispatched head continues the run.
    std::vector<uint32_t> words;
    words.reserve(21);
    for (int32_t k = 0; k < 20; ++k) {
      words.push_back(store(5, static_cast<uint8_t>(6 + (k % 16)), 4 * k, 2));
    }
    words.push_back(kEcallWord);
    const auto h = handlers_of(words);
    EXPECT_EQ(h[0], store_run_of(16));
    EXPECT_EQ(h[4], store_run_of(16));
    EXPECT_EQ(h[16], store_run_of(4));
    EXPECT_EQ(h[19], plain);
  }
  {
    // Stores write no register: storing the base itself, or x0, or through
    // an x0 base, keeps the run going.
    const std::vector<uint32_t> words = {store(5, 6, 0, 2), store(5, 5, 4, 2),
                                         store(5, 0, 8, 2), kEcallWord};
    EXPECT_EQ(handlers_of(words)[0], store_run_of(3));
    const std::vector<uint32_t> x0_base = {store(0, 6, 0, 2), store(0, 7, 4, 2),
                                           kEcallWord};
    EXPECT_EQ(handlers_of(x0_base)[0], store_run_of(2));
  }
  {
    // Not runs: stride 8, a different base, the same word twice, a narrower
    // store in between, and an lw at the next word.
    const std::vector<uint32_t> words = {
        store(5, 6, 0, 2),   store(5, 7, 8, 2),   store(6, 8, 12, 2),
        store(5, 9, 12, 2),  store(5, 10, 12, 2), store(5, 11, 16, 1),
        store(5, 12, 20, 2), load(13, 2, 5, 24),  kEcallWord};
    const auto h = handlers_of(words);
    for (size_t i = 0; i < 8; ++i) {
      for (uint32_t n = 2; n <= kMaxStoreRun; ++n) {
        EXPECT_NE(h[i], store_run_of(n)) << "slot " << i;
        EXPECT_NE(h[i], store_run_of(n, /*descending=*/true)) << "slot " << i;
        EXPECT_NE(h[i], run_of(n)) << "slot " << i;
        EXPECT_NE(h[i], run_of(n, /*descending=*/true)) << "slot " << i;
      }
    }
  }
  {
    // A memory too small to hold two words, and calibration's unfused
    // lowering, form no runs.
    const std::vector<uint32_t> words = {store(5, 6, 0, 2), store(5, 7, 4, 2),
                                         kEcallWord};
    EXPECT_EQ(handlers_of(words, /*memory_bytes=*/7)[0], plain);
    EXPECT_EQ(handlers_of(words, 256, kMaxRunGas, /*fuse=*/false)[0], plain);
    EXPECT_EQ(handlers_of(words, /*memory_bytes=*/8)[0], store_run_of(2));
  }
  {
    // Under a 3-gas cap, chunks split this run after slot 2, which becomes a
    // break carrier; no run includes it.
    std::vector<uint32_t> words;
    words.reserve(6);
    for (int32_t k = 0; k < 5; ++k) {
      words.push_back(store(5, static_cast<uint8_t>(6 + k), 4 * k, 2));
    }
    words.push_back(kEcallWord);
    const auto h = handlers_of(words, 256, 3 * kBaseInstructionGas);
    EXPECT_EQ(h[0], store_run_of(2));
    EXPECT_EQ(h[1], plain);
    EXPECT_EQ(h[2], (&op_store<false, 4, true>));
    EXPECT_EQ(h[3], store_run_of(2));
    EXPECT_EQ(h[4], plain);
  }
}

TEST(Rv32ThreadedStoreRun, loweringNeverMixesLoadsAndStores)
{
  using test_program::load;
  using test_program::store;
  // sw and lw at consecutive words off one base, each followed by the other.
  const std::vector<uint32_t> words = {store(5, 6, 0, 2), load(7, 2, 5, 4),
                                       store(5, 8, 8, 2), kEcallWord};
  const auto h = handlers_of(words);
  EXPECT_EQ(h[0], (&op_store<false, 4>));
  EXPECT_EQ(h[2], (&op_store<false, 4>));
  // And the lowering ends a store run at a slot it did not see.
  const std::vector<uint32_t> skip = {store(5, 6, 0, 2), store(5, 7, 4, 2),
                                      op(9, 9, 9, 0, 0), store(5, 8, 8, 2)};
  const std::vector<uint8_t> code = words_to_bytes(skip);
  const auto program = ThreadedProgram::create(code);
  ASSERT_TRUE(program.has_value());
  std::vector<Instr> d;
  d.reserve(skip.size());
  for (size_t i = 0; i < skip.size(); ++i) {
    d.push_back(program->instruction_at(i).value());
  }
  MemoryRunLowering runs(256, /*trace=*/false);
  EXPECT_EQ(runs.lower(3, d[3], true), nullptr);
  EXPECT_EQ(runs.lower(1, d[1], true), nullptr); // slot 2 skipped
  EXPECT_EQ(runs.lower(0, d[0], true), store_run_of(2));
}

TEST(Rv32ThreadedStoreRun, inBoundsRunsMatchCanonical)
{
  using test_program::store;
  std::vector<uint32_t> words = store_run_prelude(64);
  // Ascending, then descending, runs of every length 2..16, each ended by a
  // separator add.
  for (const bool descending : {false, true}) {
    for (int32_t n = 2; n <= 16; ++n) {
      for (int32_t k = 0; k < n; ++k) {
        const int32_t offset = descending ? 60 - (4 * k) : 4 * k;
        words.push_back(
            store(5, static_cast<uint8_t>(6 + ((k + n) % 16)), offset, 2));
      }
      words.push_back(op(3, 0, 0, 0, 0));
    }
  }
  // The base and x0 as values, unaligned words, and words a later run
  // overwrites.
  words.push_back(store(5, 5, 64, 2));
  words.push_back(store(5, 0, 68, 2));
  words.push_back(op(3, 0, 0, 0, 0));
  words.push_back(store(5, 9, 73, 2));
  words.push_back(store(5, 10, 77, 2));
  words.push_back(store(5, 11, 81, 2));
  words.push_back(kEcallWord);
  EXPECT_EQ(expect_matches_canonical(words, 256, 10'000), Trap::kNone);
}

TEST(Rv32ThreadedStoreRun, failingRunTrapsAtItsFirstOutOfBoundsStore)
{
  using test_program::store;
  // Values, the base, the run, and two adds (unexecuted suffix to refund).
  // The run stores every in-bounds word before the first out-of-bounds one,
  // then traps there, having charged every instruction up to it.
  struct Case {
    int32_t base;
    std::vector<int32_t> offsets;
    uint32_t memory_bytes;
    uint32_t faulting_store;
  };
  const std::vector<Case> cases = {
      {244, {0, 4, 8, 12}, 256, 3},  // last store straddles the end
      {256, {0, 4, 8}, 256, 0},      // first store past the end
      {250, {0, 4}, 256, 1},         // unaligned: [254, 258) straddles
      {0, {8, 4, 0, -4}, 256, 3},    // descending into 0xfffffffc
      {-8, {0, 4, 8}, 256, 0},       // starts at 0xfffffff8
      {-4, {0, 4}, 256, 0},          // 0xfffffffc, then wraps to 0
      {0, {0, -4}, 256, 1},          // descending wraps after 0
      {252, {4, 0, -4, -8}, 256, 0}, // descending, head past the end
      {4, {0, 4}, 8, 1},             // memory holds only the first word
  };
  constexpr uint32_t kPrefix = 5; // four values and the base
  for (const Case &c : cases) {
    SCOPED_TRACE(::testing::Message()
                 << "base " << c.base << " head offset " << c.offsets[0]);
    std::vector<uint32_t> words = {addi(6, 0, 0x111), addi(7, 0, 0x222),
                                   addi(8, 0, 0x333), addi(9, 0, 0x444),
                                   addi(5, 0, c.base)};
    for (size_t k = 0; k < c.offsets.size(); ++k) {
      words.push_back(store(5, static_cast<uint8_t>(6 + k), c.offsets[k], 2));
    }
    words.push_back(op(20, 0, 0, 0, 0));
    words.push_back(op(21, 0, 0, 0, 0));
    EXPECT_EQ(handlers_of(words, c.memory_bytes)[kPrefix],
              store_run_of(static_cast<uint32_t>(c.offsets.size()),
                           c.offsets[1] < c.offsets[0]))
        << "the run did not fuse";
    for (const bool trace : {false, true}) {
      auto threaded = threaded_from_words(words, c.memory_bytes, trace);
      ThreadedMachine machine(*threaded, 100);
      RecordingHost host;
      TraceObserver observer;
      EXPECT_EQ(trace ? machine.run(host, observer) : machine.run(host),
                StepResult::kTrap);
      EXPECT_EQ(machine.trap(), Trap::kBadMemory);
      EXPECT_EQ(machine.pc(), (kPrefix + c.faulting_store) * kInstructionBytes);
      EXPECT_EQ(machine.gas_remaining(),
                100 - ((kPrefix + c.faulting_store + 1) * kBaseInstructionGas));
    }
    // Registers, pc, gas and memory (the stores before the fault) as canonical.
    EXPECT_EQ(expect_matches_canonical(words, c.memory_bytes, 100),
              Trap::kBadMemory);
    for (uint64_t gas = 0; gas <= 14; ++gas) {
      SCOPED_TRACE(gas);
      expect_matches_canonical(words, c.memory_bytes, gas);
    }
  }
}

TEST(Rv32ThreadedStoreRun, outOfGasInsideARunMatchesCanonical)
{
  using test_program::store;
  // Every budget from zero to past the program's cost, so execution runs out
  // before, inside and after an in-bounds run of eight, in both directions.
  for (const bool descending : {false, true}) {
    SCOPED_TRACE(descending ? "descending" : "ascending");
    std::vector<uint32_t> words = store_run_prelude(64);
    const size_t head = words.size();
    for (int32_t k = 0; k < 8; ++k) {
      words.push_back(store(5, static_cast<uint8_t>(6 + k),
                            descending ? 28 - (4 * k) : 4 * k, 2));
    }
    words.push_back(op(20, 6, 7, 0, 0));
    words.push_back(kEcallWord);
    EXPECT_EQ(handlers_of(words)[head], store_run_of(8, descending));
    const uint64_t cost = words.size() * kBaseInstructionGas;
    for (uint64_t gas = 0; gas <= cost + 2; ++gas) {
      SCOPED_TRACE(gas);
      EXPECT_EQ(expect_matches_canonical(words, 256, gas),
                gas < cost ? Trap::kOutOfGas : Trap::kNone);
    }
  }
}

TEST(Rv32ThreadedStoreRun, storeAndLoadRunsTogether)
{
  using test_program::load;
  using test_program::store;
  // A u256 copy (an lw run, then an sw run), a run that stores the words a
  // following lw run reads back, and a branch into the middle of a store run.
  std::vector<uint32_t> words = store_run_prelude(64);
  words.push_back(addi(4, 0, 160));
  for (int32_t k = 0; k < 8; ++k) {
    words.push_back(load(static_cast<uint8_t>(6 + k), 2, 5, 4 * k));
  }
  for (int32_t k = 0; k < 8; ++k) {
    words.push_back(store(4, static_cast<uint8_t>(6 + k), 4 * k, 2));
  }
  for (int32_t k = 0; k < 4; ++k) {
    words.push_back(store(5, static_cast<uint8_t>(13 - k), 32 + (4 * k), 2));
  }
  for (int32_t k = 0; k < 4; ++k) {
    words.push_back(load(static_cast<uint8_t>(16 + k), 2, 5, 32 + (4 * k)));
  }
  words.push_back(test_program::branch(0, 0, 0, 12));
  for (int32_t k = 0; k < 4; ++k) {
    words.push_back(store(4, static_cast<uint8_t>(16 + k), 32 + (4 * k), 2));
  }
  words.push_back(kEcallWord);
  EXPECT_EQ(expect_matches_canonical(words, 256, 10'000), Trap::kNone);
}

// Random programs of same-base lw, sw and sb runs over patterned memory, with
// distinct register values to store: random directions, lengths, direction
// changes, unaligned and wrapping bases, loads into the base, branches into
// runs, small memories, and budgets small enough to stop mid-run.
TEST(Rv32ThreadedStoreRun, randomProgramsMatchCanonical)
{
  using test_program::branch;
  using test_program::load;
  using test_program::store;
  using test_program::u_type;
  constexpr std::array<uint32_t, 8> kMemorySizes = {0,   7,   16,   64,
                                                    255, 256, 1024, 4096};
  size_t faulted = 0;
  size_t store_runs = 0;
  size_t byte_store_runs = 0;
  for (uint64_t seed = 0; seed < 400; ++seed) {
    std::mt19937_64 rng((seed * 0x9e3779b97f4a7c15ULL) + 11);
    const uint32_t memory_bytes = kMemorySizes[rng() % kMemorySizes.size()];
    auto base_value = [&]() -> uint32_t {
      switch (rng() % 4) {
      case 0: // near the end of memory
        return memory_bytes - 32 + static_cast<uint32_t>(rng() % 48);
      case 1: // near zero, either side
        return static_cast<uint32_t>(static_cast<int32_t>(rng() % 64) - 32);
      default:
        return static_cast<uint32_t>(rng() % (memory_bytes + 16));
      }
    };
    std::vector<uint32_t> words;
    for (uint8_t r = 8; r < 28; ++r) {
      words.push_back(addi(r, 0, static_cast<int32_t>(rng() % 2048) - 1024));
    }
    for (uint8_t base = 5; base <= 7; ++base) {
      const uint32_t v = base_value();
      const uint32_t hi = (v + 0x800U) & 0xfffff000U;
      words.push_back(u_type(0x37, base, hi));
      words.push_back(addi(base, base, static_cast<int32_t>(v - hi)));
    }
    const size_t groups = 4 + (rng() % 8);
    for (size_t g = 0; g < groups; ++g) {
      const auto base = static_cast<uint8_t>(5 + (rng() % 3));
      // lw, sw or sb, each at its own stride.
      const uint32_t kind = rng() % 3;
      const int32_t width = kind == 2 ? 1 : 4;
      int32_t step = (rng() % 3 == 0) ? -width : width;
      const size_t length = 1 + (rng() % 18);
      int32_t offset = static_cast<int32_t>(rng() % 64) - 24;
      for (size_t k = 0; k < length; ++k) {
        auto r = static_cast<uint8_t>(8 + ((k + g) % 20));
        if (rng() % 10 == 0) {
          r = base; // a load into the base, or a store of it
        }
        if (kind == 0) {
          words.push_back(load(r, 2, base, offset));
        }
        else {
          words.push_back(store(base, r, offset, kind == 1 ? 2 : 0));
        }
        if (rng() % 12 == 0) {
          step = -step; // turn around mid-run
        }
        offset += step;
      }
      switch (rng() % 3) {
      case 0:
        // Forward skip of one or two instructions, possibly into a run.
        words.push_back(
            branch(0, 0, 0, static_cast<int32_t>(4 * (2 + (rng() % 2)))));
        break;
      default:
        words.push_back(op(3, 0, 0, 0, 0));
        break;
      }
    }
    words.insert(words.end(), 3, kEcallWord);
    for (const Handler h : handlers_of(words, memory_bytes)) {
      for (uint32_t n = 2; n <= kMaxStoreRun; ++n) {
        if (h == store_run_of(n) || h == store_run_of(n, true)) {
          ++store_runs;
        }
        if (h == byte_store_run_handler(n, false, false) ||
            h == byte_store_run_handler(n, true, false)) {
          ++byte_store_runs;
        }
      }
    }
    const uint64_t gas = (rng() % 4 == 0) ? rng() % 60 : 10'000;
    SCOPED_TRACE(::testing::Message() << "seed " << seed << " memory "
                                      << memory_bytes << " gas " << gas);
    if (expect_matches_canonical(words, memory_bytes, gas) ==
        Trap::kBadMemory) {
      ++faulted;
    }
  }
  // Store runs of both widths and failing runs must actually be exercised.
  EXPECT_GE(store_runs, 300U);
  EXPECT_GE(byte_store_runs, 300U);
  EXPECT_GE(faulted, 40U);
}

// --- sb runs ----------------------------------------------------------------

// The untraced sb-run handler.
Handler
byte_run_of(uint32_t n, bool descending = false)
{
  return byte_store_run_handler(n, descending, /*trace=*/false);
}

TEST(Rv32ThreadedByteStoreRun, preparationSelectsTheRunStartingAtEachSlot)
{
  using test_program::store;
  const Handler plain = &op_store<false, 1>;
  {
    // Four ascending bytes: each slot heads the run of its suffix.
    const std::vector<uint32_t> words = {store(5, 6, 0, 0), store(5, 7, 1, 0),
                                         store(5, 8, 2, 0), store(5, 9, 3, 0),
                                         kEcallWord};
    const auto h = handlers_of(words);
    EXPECT_EQ(h[0], byte_run_of(4));
    EXPECT_EQ(h[1], byte_run_of(3));
    EXPECT_EQ(h[2], byte_run_of(2));
    EXPECT_EQ(h[3], plain);
  }
  {
    // Descending, and the cap: twenty bytes chain as runs of 16 and 4.
    const std::vector<uint32_t> down = {store(5, 6, 3, 0), store(5, 7, 2, 0),
                                        store(5, 8, 1, 0), kEcallWord};
    EXPECT_EQ(handlers_of(down)[0], byte_run_of(3, /*descending=*/true));
    std::vector<uint32_t> words;
    words.reserve(21);
    for (int32_t k = 0; k < 20; ++k) {
      words.push_back(store(5, static_cast<uint8_t>(6 + (k % 16)), k, 0));
    }
    words.push_back(kEcallWord);
    const auto h = handlers_of(words);
    EXPECT_EQ(h[0], byte_run_of(16));
    EXPECT_EQ(h[16], byte_run_of(4));
  }
  {
    // Not runs: bytes two apart, the same byte twice, and sb next to sh or sw
    // at adjacent addresses (widths never mix).
    const std::vector<uint32_t> words = {store(5, 6, 0, 0),  store(5, 7, 2, 0),
                                         store(5, 8, 2, 0),  store(5, 9, 3, 1),
                                         store(5, 10, 5, 0), store(5, 11, 6, 2),
                                         kEcallWord};
    const auto h = handlers_of(words);
    for (size_t i = 0; i < 6; ++i) {
      for (uint32_t n = 2; n <= kMaxStoreRun; ++n) {
        EXPECT_NE(h[i], byte_run_of(n)) << "slot " << i;
        EXPECT_NE(h[i], byte_run_of(n, /*descending=*/true)) << "slot " << i;
        EXPECT_NE(h[i], store_run_of(n)) << "slot " << i;
      }
    }
  }
}

TEST(Rv32ThreadedByteStoreRun, inBoundsRunsMatchCanonical)
{
  using test_program::store;
  // Values whose upper bytes differ from their low byte, so a store of more
  // than one byte would show in memory.
  std::vector<uint32_t> words = store_run_prelude(64);
  for (const bool descending : {false, true}) {
    for (int32_t n = 2; n <= 16; ++n) {
      for (int32_t k = 0; k < n; ++k) {
        const int32_t offset = descending ? 40 - k : 3 + k;
        words.push_back(
            store(5, static_cast<uint8_t>(6 + ((k + n) % 16)), offset, 0));
      }
      words.push_back(op(3, 0, 0, 0, 0));
    }
  }
  words.push_back(store(5, 5, 100, 0)); // the base's low byte
  words.push_back(store(5, 0, 101, 0)); // x0
  words.push_back(kEcallWord);
  EXPECT_EQ(expect_matches_canonical(words, 256, 10'000), Trap::kNone);
}

TEST(Rv32ThreadedByteStoreRun, failingRunTrapsAtItsFirstOutOfBoundsByte)
{
  using test_program::store;
  struct Case {
    int32_t base;
    int32_t head;
    bool descending;
    uint32_t length;
    uint32_t memory_bytes;
    uint32_t faulting_store;
  };
  const std::vector<Case> cases = {
      {.base = 250,
       .head = 0,
       .descending = false,
       .length = 8,
       .memory_bytes = 256,
       .faulting_store = 6}, // byte 256
      {.base = 256,
       .head = 0,
       .descending = false,
       .length = 3,
       .memory_bytes = 256,
       .faulting_store = 0},
      {.base = -2,
       .head = 0,
       .descending = false,
       .length = 4,
       .memory_bytes = 256,
       .faulting_store = 0}, // 0xfffffffe, then wraps to 0
      {.base = 0,
       .head = 1,
       .descending = true,
       .length = 4,
       .memory_bytes = 256,
       .faulting_store = 2}, // 1, 0, then 0xffffffff
      {.base = 6,
       .head = 0,
       .descending = false,
       .length = 4,
       .memory_bytes = 8,
       .faulting_store = 2}, // memory holds bytes 6 and 7
  };
  constexpr uint32_t kPrefix = 17; // sixteen values and the base
  for (const Case &c : cases) {
    SCOPED_TRACE(::testing::Message()
                 << "base " << c.base << " length " << c.length);
    std::vector<uint32_t> words = store_run_prelude(c.base);
    for (uint32_t k = 0; k < c.length; ++k) {
      const int32_t step = c.descending ? -1 : 1;
      words.push_back(store(5, static_cast<uint8_t>(6 + k),
                            c.head + (step * static_cast<int32_t>(k)), 0));
    }
    words.push_back(op(20, 0, 0, 0, 0));
    words.push_back(op(21, 0, 0, 0, 0));
    EXPECT_EQ(handlers_of(words, c.memory_bytes)[kPrefix],
              byte_run_of(c.length, c.descending))
        << "the run did not fuse";
    auto threaded = threaded_from_words(words, c.memory_bytes);
    ThreadedMachine machine(*threaded, 100);
    RecordingHost host;
    EXPECT_EQ(machine.run(host), StepResult::kTrap);
    EXPECT_EQ(machine.trap(), Trap::kBadMemory);
    EXPECT_EQ(machine.pc(), (kPrefix + c.faulting_store) * kInstructionBytes);
    EXPECT_EQ(machine.gas_remaining(),
              100 - ((kPrefix + c.faulting_store + 1) * kBaseInstructionGas));
    EXPECT_EQ(expect_matches_canonical(words, c.memory_bytes, 100),
              Trap::kBadMemory);
    for (uint64_t gas = 14; gas <= 28; ++gas) {
      SCOPED_TRACE(gas);
      expect_matches_canonical(words, c.memory_bytes, gas);
    }
  }
}

TEST(Rv32ThreadedByteStoreRun, outOfGasInsideARunMatchesCanonical)
{
  using test_program::store;
  for (const bool descending : {false, true}) {
    SCOPED_TRACE(descending ? "descending" : "ascending");
    std::vector<uint32_t> words = store_run_prelude(64);
    const size_t head = words.size();
    for (int32_t k = 0; k < 8; ++k) {
      words.push_back(
          store(5, static_cast<uint8_t>(6 + k), descending ? 7 - k : k, 0));
    }
    words.push_back(op(20, 6, 7, 0, 0));
    words.push_back(kEcallWord);
    EXPECT_EQ(handlers_of(words)[head], byte_run_of(8, descending));
    const uint64_t cost = words.size() * kBaseInstructionGas;
    for (uint64_t gas = 0; gas <= cost + 2; ++gas) {
      SCOPED_TRACE(gas);
      EXPECT_EQ(expect_matches_canonical(words, 256, gas),
                gas < cost ? Trap::kOutOfGas : Trap::kNone);
    }
  }
}

#if HOGD_RV32_STACK_USAGE_ENABLED

// --- Guest stack-usage diagnostic (HOGD_RV32_STACK_USAGE, Debug only) --------
//
// write_rd records the first value the handlers store to sp (x2) and lowers
// sp_min to every one. These pin what the per-invocation record in
// rv32_contract.cc relies on: the initial value is the first store, the
// minimum covers every architectural sp write, other registers never count,
// and both start at kSpUnwritten.

TEST(Rv32ThreadedStackUsage, recordsMinimumOfEverySpWrite)
{
  using test_program::store;
  using test_program::u_type;
  // Establish sp at 4096, push two frames (16 then 32 bytes), pop both, then
  // push 8 bytes and stop. The deepest point, 4048, is reached mid-run and
  // restored before any barrier, so only a per-write record can see it. The
  // addi x1 between lui and the first addi sp keeps them from lowering to
  // op_lui_addi; the alu;alu, alu;store and store;alu pairs the lowering does
  // form all write their members' rd individually.
  const std::vector<uint32_t> words = {
      u_type(0x37U, 2, 0x1000U), // lui  sp, 1       -> 4096
      addi(1, 0, 5),             // addi x1, x0, 5   (not sp)
      addi(2, 2, -16),           // addi sp, sp, -16 -> 4080
      store(2, 1, 0, 2),         // sw   x1, 0(sp)
      addi(2, 2, -32),           // addi sp, sp, -32 -> 4048 (deepest)
      addi(2, 2, 48),            // addi sp, sp, 48  -> 4096
      addi(2, 2, -8),            // addi sp, sp, -8  -> 4088
      kEbreakWord,
  };
  auto program = threaded_from_words(words, /*total_memory_size=*/8192);
  ThreadedMachine machine(*program, /*gas=*/100);
  RecordingHost host;
  EXPECT_EQ(machine.run(host), StepResult::kTrap);
  EXPECT_EQ(machine.trap(), Trap::kBreakpoint);
  EXPECT_EQ(machine.reg(2), 4088U);
  EXPECT_EQ(machine.sp_initial(), 4096U);
  EXPECT_EQ(machine.sp_min(), 4048U);
}

TEST(Rv32ThreadedStackUsage, loadsIntoSpAreRecorded)
{
  using test_program::load;
  using test_program::store;
  // Save sp to memory, then restore a lower value with lw sp, 0(x1): the load
  // handlers (plain and fused) write rd through the same hook as the ALU ones.
  const std::vector<uint32_t> words = {
      addi(2, 0, 128),   // sp = 128
      addi(1, 0, 8),     // x1 = 8
      addi(3, 0, 64),    // x3 = 64
      store(1, 3, 0, 2), // sw x3, 0(x1)
      load(2, 2, 1, 0),  // lw sp, 0(x1) -> 64 (deepest)
      addi(2, 2, 32),    // sp = 96
      kEbreakWord,
  };
  auto program = threaded_from_words(words);
  ThreadedMachine machine(*program, /*gas=*/100);
  RecordingHost host;
  EXPECT_EQ(machine.run(host), StepResult::kTrap);
  EXPECT_EQ(machine.reg(2), 96U);
  EXPECT_EQ(machine.sp_initial(), 128U);
  EXPECT_EQ(machine.sp_min(), 64U);
}

TEST(Rv32ThreadedStackUsage, ignoresOtherRegistersAndStartsUnwritten)
{
  // Writes to x1, x3, x4 and x0 (the regs_[0] trash sink) leave the record at
  // kSpUnwritten, which is how the report tells "never wrote sp" apart from a
  // genuine minimum.
  const std::vector<uint32_t> words = {addi(1, 0, 5), addi(3, 1, 7),
                                       addi(0, 1, 1), op(4, 1, 3, 0, 0),
                                       kEbreakWord};
  auto program = threaded_from_words(words);
  ThreadedMachine machine(*program, /*gas=*/100);
  EXPECT_EQ(machine.sp_initial(), kSpUnwritten);
  EXPECT_EQ(machine.sp_min(), kSpUnwritten);
  RecordingHost host;
  EXPECT_EQ(machine.run(host), StepResult::kTrap);
  EXPECT_EQ(machine.reg(4), 17U);
  EXPECT_EQ(machine.sp_initial(), kSpUnwritten);
  EXPECT_EQ(machine.sp_min(), kSpUnwritten);
}

TEST(Rv32ThreadedStackUsage, resetClearsTheRecord)
{
  const std::vector<uint32_t> words = {addi(2, 0, 64), addi(2, 2, -16),
                                       kEbreakWord};
  auto program = threaded_from_words(words);
  ThreadedMachine machine(*program, /*gas=*/100);
  RecordingHost host;
  EXPECT_EQ(machine.run(host), StepResult::kTrap);
  EXPECT_EQ(machine.sp_initial(), 64U);
  EXPECT_EQ(machine.sp_min(), 48U);

  machine.reset(/*gas=*/100);
  EXPECT_EQ(machine.sp_initial(), kSpUnwritten);
  EXPECT_EQ(machine.sp_min(), kSpUnwritten);
}

TEST(Rv32ThreadedStackUsage, fusedLuiAddiRecordsTheMaterializedConstant)
{
  using test_program::u_type;
  // lui sp ; addi sp, sp, -16 lowers to op_lui_addi, which on the untraced
  // (production) path stores only the pair's final value. That skips the lui's
  // higher intermediate: the initial value is the constant the pair
  // materializes, and the minimum is the same as on the traced path, where
  // both architectural writes retire and the initial value is the lui's.
  const std::vector<uint32_t> words = {u_type(0x37U, 2, 0x1000U),
                                       addi(2, 2, -16), kEbreakWord};
  {
    auto program = threaded_from_words(words);
    ASSERT_EQ(ThreadedMachinePreInstantiationTestPeer::handler_at(*program, 0),
              (&op_lui_addi<false>));
    ThreadedMachine machine(*program, /*gas=*/100);
    RecordingHost host;
    EXPECT_EQ(machine.run(host), StepResult::kTrap);
    EXPECT_EQ(machine.sp_initial(), 4080U);
    EXPECT_EQ(machine.sp_min(), 4080U);
  }
  {
    auto program = threaded_from_words(words, /*total_memory_size=*/256,
                                       /*trace=*/true);
    ThreadedMachine machine(*program, /*gas=*/100);
    RecordingHost host;
    TraceObserver obs;
    EXPECT_EQ(machine.run(host, obs), StepResult::kTrap);
    EXPECT_EQ(machine.sp_initial(), 4096U);
    EXPECT_EQ(machine.sp_min(), 4080U);
  }
}

#endif // HOGD_RV32_STACK_USAGE_ENABLED

// Compare full retirement traces with ample gas, and trap/gas outcomes across
// insufficient budgets (where the threaded engine can execute speculatively).
void
expect_multiply_fusion_parity(std::span<const uint32_t> words)
{
  for (const uint32_t cap : {kMinRunGasCap, kMaxRunGas}) {
    expect_budget_sweep_parity_capped(words, cap, 25);
    auto canonical = make_program(words);
    Machine cmachine(canonical, 256, 1000);
    RecordingHost chost;
    const ExecTrace expected = trace_execution(cmachine, chost);
    for (const bool trace : {false, true}) {
      auto program = threaded_from_words(words, 256, trace, cap);
      ThreadedMachine machine(*program, 1000);
      RecordingHost host;
      if (trace) {
        TraceObserver observer;
        machine.run(host, observer);
        const ExecTrace actual = strip_trace_gas(observer.trace());
        const ExecTrace stripped = strip_trace_gas(expected);
        EXPECT_EQ(describe_trace_divergence(stripped, actual), "");
        ASSERT_EQ(actual.steps.size(), stripped.steps.size());
        for (size_t i = 0; i < actual.steps.size(); ++i) {
          EXPECT_EQ(actual.steps[i].state_before,
                    stripped.steps[i].state_before);
        }
      }
      else {
        EXPECT_EQ(machine.run(host), expected.final_result);
      }
      EXPECT_EQ(machine.trap(), cmachine.trap());
      EXPECT_EQ(machine.gas_remaining(), cmachine.gas_remaining());
      for (uint32_t r = 0; r < kRegisterCount; ++r) {
        EXPECT_EQ(machine.reg(r), cmachine.reg(r));
      }
    }
  }
}

TEST(Rv32Threaded, multiplyFusionsSelectLoadConsumersAndAllMultiplyAddPairs)
{
  using test_program::load;
  using test_program::op;
  for (const bool loads : {false, true}) {
    for (const uint8_t rd : {0, 3}) {
      for (const uint8_t rs1 : {0, 3, 4}) {
        for (const uint8_t rs2 : {0, 3, 4}) {
          const std::vector<uint32_t> words = {loads ? load(rd, 2, 0, 128)
                                                     : op(rd, 3, 4, 0, 1),
                                               op(5, rs1, rs2, 0,
                                                  loads ? 1 : 0)};
          for (const bool trace : {false, true}) {
            auto program = threaded_from_words(words, 256, trace);
            const bool fusible =
                !loads || (rd != 0 && (rs1 == rd || rs2 == rd));
            Handler expected =
                pick_handler(loads ? Op::kLw : Op::kMul, trace, false);
            if (fusible) {
              if (loads) {
                expected = trace ? fused_load_handler<true>(Op::kLw, Op::kMul,
                                                            rs1 == rd)
                                 : fused_load_handler<false>(Op::kLw, Op::kMul,
                                                             rs1 == rd);
              }
              else {
                expected = trace ? alu_alu_handler<true>(Op::kMul, Op::kAdd)
                                 : alu_alu_handler<false>(Op::kMul, Op::kAdd);
              }
            }
            EXPECT_EQ(ThreadedMachinePreInstantiationTestPeer::handler_at(
                          *program, 0),
                      expected);
          }
        }
      }
    }
  }
}

TEST(Rv32Threaded, multiplyFusionsPreserveAliasesFaultsGasAndTrace)
{
  using test_program::load;
  using test_program::op;
  using test_program::store;
  for (const bool loads : {false, true}) {
    for (const uint8_t rd : {0, 3, 4}) {
      for (const uint8_t rs1 : {0, 3, 4}) {
        for (const uint8_t rs2 : {0, 3, 4}) {
          for (const int32_t offset : {128, 254}) {
            const std::vector<uint32_t> words = {addi(3, 0, -7),
                                                 addi(4, 0, 11),
                                                 store(0, 3, 128, 2),
                                                 loads ? load(rd, 2, 0, offset)
                                                       : op(rd, 3, 4, 0, 1),
                                                 op(rd, rs1, rs2, 0,
                                                    loads ? 1 : 0),
                                                 0x00100073U};
            expect_multiply_fusion_parity(words);
          }
        }
      }
    }
  }
}

TEST(Rv32Threaded, multiplyFusionTailsRemainBranchTargets)
{
  using test_program::branch;
  using test_program::load;
  using test_program::op;
  for (const bool loads : {false, true}) {
    const std::vector<uint32_t> words = {addi(3, 0, -7),
                                         addi(4, 0, 11),
                                         branch(0, 0, 0, 8),
                                         loads ? load(3, 2, 0, 254)
                                               : op(3, 3, 4, 0, 1),
                                         op(5, 3, 4, 0, loads ? 1 : 0),
                                         0x00100073U};
    expect_multiply_fusion_parity(words);
  }
}

TEST(Rv32Threaded, multiplyFusionsRespectChunkBreaksAndDoNotOverlap)
{
  using test_program::load;
  using test_program::op;
  const std::vector<uint32_t> chain = {load(3, 2, 0, 128), op(4, 3, 4, 0, 1),
                                       op(5, 4, 5, 0, 0)};
  auto program = threaded_from_words(chain);
  EXPECT_EQ(ThreadedMachinePreInstantiationTestPeer::handler_at(*program, 0),
            (handler_for<false, false>(Op::kLw)));
  EXPECT_EQ(ThreadedMachinePreInstantiationTestPeer::handler_at(*program, 1),
            alu_alu_handler<false>(Op::kMul, Op::kAdd));
  expect_multiply_fusion_parity(chain);
  for (const bool loads : {false, true}) {
    for (const bool tail_break : {false, true}) {
      // DIV leaves room for the tail, making the head carry a break. LW
      // fills the chunk, forcing the tail itself to carry a break instead.
      const std::vector<uint32_t> words = {loads ? load(3, 2, 0, 128)
                                                 : op(3, 3, 4, 0, 1),
                                           op(4, 3, 4, 0, loads ? 1 : 0),
                                           tail_break ? load(5, 2, 0, 128)
                                                      : op(5, 4, 4, 4, 1)};
      auto capped = threaded_from_words(words, 256, false, kMinRunGasCap);
      EXPECT_EQ(ThreadedMachinePreInstantiationTestPeer::handler_at(*capped, 1),
                pick_handler(loads ? Op::kMul : Op::kAdd, false, tail_break));
      EXPECT_EQ(ThreadedMachinePreInstantiationTestPeer::handler_at(*capped, 0),
                pick_handler(loads ? Op::kLw : Op::kMul, false,
                             loads || !tail_break));
      expect_multiply_fusion_parity(words);
    }
  }
}

// NOLINTEND(bugprone-unchecked-optional-access)

} // namespace
} // namespace hogd::rv32
