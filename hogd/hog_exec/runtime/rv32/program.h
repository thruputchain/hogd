#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <span>
#include <vector>

namespace hogd::rv32 {

constexpr uint32_t kInstructionBytes = 4;
constexpr uint32_t kRegisterCount = 32;

// The bounds in force when a chain's configuration states none: the protocol
// defaults, restated so the VM does not depend on the XDR headers
// (rv32_contract.cc pins them equal).
constexpr uint32_t kDefaultMaxMemoryBytes = 64 * 1024;
constexpr uint32_t kDefaultMaxCodeBytes = 256 * 1024;

// The most this VM provisions and translates: the ceilings on the configured
// bounds, checked at genesis load. Memory is copied in per invocation and a
// translation holds a Slot per instruction, neither charged to gas.
constexpr uint32_t kMemoryCeilingBytes = 16 * 1024 * 1024;
constexpr uint32_t kCodeCeilingBytes = 4 * 1024 * 1024;
static_assert(kDefaultMaxMemoryBytes <= kMemoryCeilingBytes);
static_assert(kDefaultMaxCodeBytes <= kCodeCeilingBytes);

// The bounds an artifact is admitted under: the chain's configuration at
// attachment, the ceilings when a deployed contract is instantiated.
struct Rv32Limits {
  uint32_t max_code_bytes;
  uint32_t max_memory_bytes;
  // Inclusive range of format versions admitted, among those the parser
  // reads. Unbounded unless a caller narrows it to its chain's configuration.
  uint32_t min_artifact_version = 0;
  uint32_t max_artifact_version = std::numeric_limits<uint32_t>::max();
  // Inclusive range of syscall API minor versions a v7 artifact may declare.
  // Unbounded unless a caller narrows it: attachment narrows it to the
  // chain's configuration, and a deployed contract was admitted under one.
  uint32_t min_syscall_api_minor = 0;
  uint32_t max_syscall_api_minor = std::numeric_limits<uint32_t>::max();

  static constexpr Rv32Limits defaults()
  {
    return Rv32Limits{.max_code_bytes = kDefaultMaxCodeBytes,
                      .max_memory_bytes = kDefaultMaxMemoryBytes};
  }
  static constexpr Rv32Limits ceiling()
  {
    return Rv32Limits{.max_code_bytes = kCodeCeilingBytes,
                      .max_memory_bytes = kMemoryCeilingBytes};
  }
};

// An artifact's sections and declarations, as parse_threaded_artifact (in
// artifact.h) finds them; ThreadedMachinePreInstantiation prepares it whole.
// Plain data, so the core can take it without depending on the artifact
// format. It must not outlive the bytes it was parsed from.
struct ThreadedArtifactImage {
  std::span<const uint8_t> code;
  std::span<const uint8_t> initial_memory;
  // Data-space VA where initial_memory is placed; [0, start) zero-fills.
  uint32_t initial_memory_start = 0;
  uint32_t memory_bytes = kDefaultMaxMemoryBytes;
  // The syscall API minor the guest was built against: declared by v7,
  // kArtifactV5V6SyscallApiMinor for v5 and v6. It bounds which syscalls the
  // guest may call.
  uint32_t syscall_api_minor = 0;
};
// Gas tiers measured on hog10, normalized to baseline dispatch cost. Pricing
// uses the worst reachable measured context; see gas_calibration/README.md.
constexpr uint64_t kBaseInstructionGas = 1;
// Taken branches (1.38-1.42x) and integer divide (1.65-1.98x).
constexpr uint64_t kBranchInstructionGas = 2;
constexpr uint64_t kDivInstructionGas = 2;
// Direct jump: 4.8832 ns / 1.6213 ns = 3.012 units on hog10's largest
// shuffled layout. Use 3 gas; the 0.4% excess is measurement-scale variation.
constexpr uint64_t kDirectJumpGas = 3;
// Indirect jump (2.72x) and the loads that can carry a pointer (2.49-2.65x).
// LH/LHU/LW carry pointers: a dependent chain of them pays
// full cache latency the interpreter's dispatch cannot hide.
constexpr uint64_t kIndirectJumpGas = 3;
constexpr uint64_t kWideLoadGas = 3;

enum class ProgramError {
  kNone,
  kCodeSizeNotAligned,
  kCodeTooLarge,
  kMemoryTooLarge,
  kUnsupportedCompressedInstruction,
  kUnsupportedSystemInstruction,
  kUnsupportedInstruction,
};

enum class InstructionKind {
  kLui,
  kAuipc,
  kJal,
  kJalr,
  kBranch,
  kLoad,
  kStore,
  kOpImm,
  kOp,
  kFence,
  kEcall,
  kEbreak,
  kUnimp,
};

enum class Op : uint8_t {
  kLui,
  kAuipc,
  kJal,
  kJalr,
  kBeq,
  kBne,
  kBlt,
  kBge,
  kBltu,
  kBgeu,
  kLb,
  kLh,
  kLw,
  kLbu,
  kLhu,
  kSb,
  kSh,
  kSw,
  kAddi,
  kSlti,
  kSltiu,
  kXori,
  kOri,
  kAndi,
  kSlli,
  kSrli,
  kSrai,
  kAdd,
  kSub,
  kSll,
  kSlt,
  kSltu,
  kXor,
  kSrl,
  kSra,
  kOr,
  kAnd,
  kMul,
  kMulh,
  kMulhsu,
  kMulhu,
  kDiv,
  kDivu,
  kRem,
  kRemu,
  kFence,
  kEcall,
  kEbreak,
  kUnimp,
  kCount,
};

constexpr size_t kOpCount = static_cast<size_t>(Op::kCount);

struct InstructionGasEntry {
  Op op;
  // `u8"..."` literal, so the bytes are the standard's UTF-8 code units
  // rather than implementation-defined ordinary-literal bytes that depend on
  // the execution character set (`-fexec-charset`). See hogd issue #2689.
  const char8_t *name;
  uint64_t cost;
};

constexpr std::array<InstructionGasEntry, kOpCount> kInstructionGasSchedule = {{
    {.op = Op::kLui, .name = u8"LUI", .cost = kBaseInstructionGas},
    {.op = Op::kAuipc, .name = u8"AUIPC", .cost = kBaseInstructionGas},
    {.op = Op::kJal, .name = u8"JAL", .cost = kDirectJumpGas},
    {.op = Op::kJalr, .name = u8"JALR", .cost = kIndirectJumpGas},
    {.op = Op::kBeq, .name = u8"BEQ", .cost = kBranchInstructionGas},
    {.op = Op::kBne, .name = u8"BNE", .cost = kBranchInstructionGas},
    {.op = Op::kBlt, .name = u8"BLT", .cost = kBranchInstructionGas},
    {.op = Op::kBge, .name = u8"BGE", .cost = kBranchInstructionGas},
    {.op = Op::kBltu, .name = u8"BLTU", .cost = kBranchInstructionGas},
    {.op = Op::kBgeu, .name = u8"BGEU", .cost = kBranchInstructionGas},
    {.op = Op::kLb, .name = u8"LB", .cost = kBaseInstructionGas},
    {.op = Op::kLh, .name = u8"LH", .cost = kWideLoadGas},
    {.op = Op::kLw, .name = u8"LW", .cost = kWideLoadGas},
    {.op = Op::kLbu, .name = u8"LBU", .cost = kBaseInstructionGas},
    {.op = Op::kLhu, .name = u8"LHU", .cost = kWideLoadGas},
    {.op = Op::kSb, .name = u8"SB", .cost = kBaseInstructionGas},
    {.op = Op::kSh, .name = u8"SH", .cost = kBaseInstructionGas},
    {.op = Op::kSw, .name = u8"SW", .cost = kBaseInstructionGas},
    {.op = Op::kAddi, .name = u8"ADDI", .cost = kBaseInstructionGas},
    {.op = Op::kSlti, .name = u8"SLTI", .cost = kBaseInstructionGas},
    {.op = Op::kSltiu, .name = u8"SLTIU", .cost = kBaseInstructionGas},
    {.op = Op::kXori, .name = u8"XORI", .cost = kBaseInstructionGas},
    {.op = Op::kOri, .name = u8"ORI", .cost = kBaseInstructionGas},
    {.op = Op::kAndi, .name = u8"ANDI", .cost = kBaseInstructionGas},
    {.op = Op::kSlli, .name = u8"SLLI", .cost = kBaseInstructionGas},
    {.op = Op::kSrli, .name = u8"SRLI", .cost = kBaseInstructionGas},
    {.op = Op::kSrai, .name = u8"SRAI", .cost = kBaseInstructionGas},
    {.op = Op::kAdd, .name = u8"ADD", .cost = kBaseInstructionGas},
    {.op = Op::kSub, .name = u8"SUB", .cost = kBaseInstructionGas},
    {.op = Op::kSll, .name = u8"SLL", .cost = kBaseInstructionGas},
    {.op = Op::kSlt, .name = u8"SLT", .cost = kBaseInstructionGas},
    {.op = Op::kSltu, .name = u8"SLTU", .cost = kBaseInstructionGas},
    {.op = Op::kXor, .name = u8"XOR", .cost = kBaseInstructionGas},
    {.op = Op::kSrl, .name = u8"SRL", .cost = kBaseInstructionGas},
    {.op = Op::kSra, .name = u8"SRA", .cost = kBaseInstructionGas},
    {.op = Op::kOr, .name = u8"OR", .cost = kBaseInstructionGas},
    {.op = Op::kAnd, .name = u8"AND", .cost = kBaseInstructionGas},
    {.op = Op::kMul, .name = u8"MUL", .cost = kBaseInstructionGas},
    {.op = Op::kMulh, .name = u8"MULH", .cost = kBaseInstructionGas},
    {.op = Op::kMulhsu, .name = u8"MULHSU", .cost = kBaseInstructionGas},
    {.op = Op::kMulhu, .name = u8"MULHU", .cost = kBaseInstructionGas},
    {.op = Op::kDiv, .name = u8"DIV", .cost = kDivInstructionGas},
    {.op = Op::kDivu, .name = u8"DIVU", .cost = kDivInstructionGas},
    {.op = Op::kRem, .name = u8"REM", .cost = kDivInstructionGas},
    {.op = Op::kRemu, .name = u8"REMU", .cost = kDivInstructionGas},
    {.op = Op::kFence, .name = u8"FENCE", .cost = kBaseInstructionGas},
    {.op = Op::kEcall, .name = u8"ECALL", .cost = kBaseInstructionGas},
    {.op = Op::kEbreak, .name = u8"EBREAK", .cost = kBaseInstructionGas},
    {.op = Op::kUnimp, .name = u8"UNIMP", .cost = kBaseInstructionGas},
}};

constexpr bool
gas_schedule_shape_is_valid()
{
  for (size_t i = 0; i < kInstructionGasSchedule.size(); ++i) {
    if (static_cast<size_t>(kInstructionGasSchedule[i].op) != i ||
        kInstructionGasSchedule[i].cost == 0) {
      return false;
    }
  }
  return true;
}

static_assert(gas_schedule_shape_is_valid());

constexpr std::array<uint64_t, kOpCount>
make_instruction_gas_costs()
{
  std::array<uint64_t, kOpCount> costs = {};
  for (const auto &entry : kInstructionGasSchedule) {
    costs[static_cast<size_t>(entry.op)] = entry.cost;
  }
  return costs;
}

constexpr std::array<uint64_t, kOpCount> kInstructionGasCosts =
    make_instruction_gas_costs();

constexpr uint64_t
max_instruction_gas()
{
  uint64_t worst = 0;
  for (const auto &entry : kInstructionGasSchedule) {
    worst = entry.cost > worst ? entry.cost : worst;
  }
  return worst;
}

// The most any single instruction can cost. Derived rather than named after
// whichever opcode currently holds the title, so a repricing that moves the
// peak elsewhere does not leave a stale bound behind. The lowering's run-gas
// cap must not fall below it, or some instruction would not fit in any run.
constexpr uint64_t kMaxInstructionGas = max_instruction_gas();

constexpr uint64_t
gas_cost_for_op(Op op)
{
  return kInstructionGasCosts[static_cast<size_t>(op)];
}

struct DecodedInstruction {
  uint32_t word = 0;
  InstructionKind kind = InstructionKind::kOp;
  Op op = Op::kAdd;
  uint8_t rd = 0;
  uint8_t rs1 = 0;
  uint8_t rs2 = 0;
  uint8_t funct3 = 0;
  uint8_t funct7 = 0;
  int32_t immediate = 0;
  uint64_t gas_cost = kBaseInstructionGas;
};

struct DecodeResult {
  bool ok = false;
  ProgramError error = ProgramError::kNone;
  DecodedInstruction instruction = {};
};

DecodeResult decode_instruction(uint32_t word);

struct ProgramResult {
  bool ok = false;
  ProgramError error = ProgramError::kNone;
};

// Immutable, decoded RV32IM code for the canonical Machine. Guest memory cannot
// alias code. Production preparation uses ThreadedProgram.
class Program {
public:
  static ProgramResult validate(std::span<const uint8_t> code);
  static std::expected<Program, ProgramError>
  create(std::span<const uint8_t> code);

  [[nodiscard]] size_t instruction_count() const
  {
    return instructions_.size();
  }
  [[nodiscard]] size_t byte_size() const
  {
    return instructions_.size() * kInstructionBytes;
  }
  [[nodiscard]] bool contains_pc(uint32_t pc) const;
  [[nodiscard]] const DecodedInstruction &
  instruction_at_aligned_pc(uint32_t pc) const;

private:
  Program() = default;

  std::vector<DecodedInstruction> instructions_;
};

} // namespace hogd::rv32
