#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <initializer_list>
#include <memory>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "auth_claim.hh"
#include "contract.hh"
#include "ffi_enums.hh"
#include "hogd/base/types.h"
#include "hogd/crypto/crypto.h"
#include "hogd/hog_exec/common/status.h"
#include "hogd/hog_exec/precompiles/context.h"
#include "hogd/hog_exec/runtime/gas_cost_table.h"
#include "hogd/hog_exec/runtime/native_contract_test_framework.h"
#include "hogd/hog_exec/runtime/runtime.h"
#include "hogd/hog_exec/runtime/runtime_exports.h"
#include "hogd/hog_exec/runtime/rv32/host.h"
#include "hogd/hog_exec/runtime/rv32/machine.h"
#include "hogd/hog_exec/runtime/rv32/program.h"
#include "hogd/hog_exec/runtime/rv32/syscall_bridge.h"
#include "hogd/hog_exec/runtime/rv32/threaded_machine.h"
#include "hogd/hog_exec/runtime/syscall_entry.h"
#include "hogd/hog_exec/runtime/syscall_meta.h"
#include "invoke_args.hh"
#include "invoke_flag.hh"
#include "rpc_types.hh"
#include "syscall.hh"
#include "syscall_error.hh"
#include "transaction.hh"
#include "transaction_trace.hh"
#include "types.hh"

// Integration test fixtures use descriptive local constexpr names; keep the
// code close to the syscall frame vocabulary.
// NOLINTBEGIN(readability-identifier-naming)

namespace {

constexpr uint32_t kInputAddress = 128;
constexpr uint32_t kOutputAddress = 192;
constexpr uint64_t kPlentyOfGas = 1'000'000;
constexpr size_t kRv32SyscallArgumentWords = 7;

static_assert(std::is_standard_layout_v<hogd::rv32::EcallArgs>);
static_assert(sizeof(hogd::rv32::EcallArgs) ==
              (1 + kRv32SyscallArgumentWords) * sizeof(uint32_t));
static_assert(offsetof(hogd::rv32::EcallArgs, a0) == 0 * sizeof(uint32_t));
static_assert(offsetof(hogd::rv32::EcallArgs, a1) == 1 * sizeof(uint32_t));
static_assert(offsetof(hogd::rv32::EcallArgs, a7) == 7 * sizeof(uint32_t));

// Register-native ABI: the syscall number and up to seven argument words are
// placed in a0..a7. Build the EcallArgs the bridge consumes from raw register
// contents.
hogd::rv32::EcallArgs
make_ecall_args(std::span<const uint32_t> words)
{
  hogd::rv32::EcallArgs args = {};
  uint32_t *slots[] = {&args.a0, &args.a1, &args.a2, &args.a3,
                       &args.a4, &args.a5, &args.a6, &args.a7};
  constexpr size_t kMaxArgs = 1 + kRv32SyscallArgumentWords;
  EXPECT_LE(words.size(), kMaxArgs);
  for (size_t i = 0; i < words.size() && i < kMaxArgs; ++i) {
    *slots[i] = words[i];
  }
  return args;
}

} // namespace

namespace hogd {
namespace {

void
append_u32(std::vector<uint8_t> &code, uint32_t word)
{
  code.push_back(static_cast<uint8_t>(word));
  code.push_back(static_cast<uint8_t>(word >> 8));
  code.push_back(static_cast<uint8_t>(word >> 16));
  code.push_back(static_cast<uint8_t>(word >> 24));
}

uint32_t
i_type(uint32_t opcode, uint8_t rd, uint8_t funct3, uint8_t rs1, int32_t imm)
{
  return (static_cast<uint32_t>(imm) & 0xfffU) << 20 | uint32_t{rs1} << 15 |
         uint32_t{funct3} << 12 | uint32_t{rd} << 7 | opcode;
}

uint32_t
addi(uint8_t rd, uint8_t rs1, int32_t imm)
{
  return i_type(0x13, rd, 0, rs1, imm);
}

uint32_t
ecall()
{
  return 0x00000073U;
}

// Build a program that loads the syscall number and arguments into a0.. via
// addi (immediates must fit a signed 12-bit field) and then executes ecall.
std::shared_ptr<const rv32::Program>
make_syscall_program(std::initializer_list<int32_t> arg_regs)
{
  std::vector<uint8_t> code;
  uint8_t reg = 10; // a0
  for (const int32_t imm : arg_regs) {
    append_u32(code, addi(reg, 0, imm));
    ++reg;
  }
  append_u32(code, ecall());
  auto result =
      rv32::Program::create(std::span<const uint8_t>(code.data(), code.size()));
  if (!result.has_value()) {
    ADD_FAILURE() << "failed to create test program";
    return {};
  }
  return std::make_shared<rv32::Program>(std::move(*result));
}

// NOLINTNEXTLINE(misc-multiple-inheritance)
class Rv32SyscallEntryBridgeTest : public ::testing::Test,
                                   public NativeContractTestFramework {
public:
  Rv32SyscallEntryBridgeTest()
    : NativeContractTestFramework(
          false, BlockExecutionMode::kBlockExecutionModeProposal)
  {}

protected:
  void SetUp() override { runtime_context_ = make_hog_exec_context(); }

  SystemCallHandler make_handler()
  {
    return make_new_system_call_handler(Transaction{}, *runtime_context_);
  }

  static std::unique_ptr<InvocationFrameTrace>
  start_frame(SystemCallHandler &handler)
  {
    auto stashed = handler.start_frame(
        Invocation{
            .invoked_address = make_contract_address(0),
            .entrypoint = ContractEntrypointID{},
            .gas_limit = kPlentyOfGas,
            .calldata = Calldata{},
        },
        std::to_underlying(InvokeFlag::None), ValidatedAuthTokens{});
    return std::move(stashed).value();
  }

  static void
  finish_frame(SystemCallHandler &handler,
               std::unique_ptr<InvocationFrameTrace> stashed_parent_trace,
               InvokeStatus<void> result = {})
  {
    auto status = handler.finish_frame(std::move(result),
                                       std::move(stashed_parent_trace))();
    ASSERT_TRUE(status.has_value());
  }

  // A guest built against this build's syscall API unless told otherwise.
  static rv32::HostResult
  call_bridge(std::span<uint8_t> memory, SystemCallHandler &handler,
              uint64_t gas_remaining, const rv32::EcallArgs &args,
              uint32_t syscall_api_minor = kSyscallApiMinor)
  {
    rv32::SyscallBridgeHost bridge(&handler, &syscall_entry,
                                   syscall_api_minor);
    std::array<uint32_t, rv32::kRegisterCount> registers{};
    rv32::MachineView view(0, gas_remaining, registers, memory);
    return bridge.ecall(view, args);
  }

  std::unique_ptr<RuntimeContext> runtime_context_;
};

TEST_F(Rv32SyscallEntryBridgeTest, Sha256UsesRealSyscallEntry)
{
  std::vector<uint8_t> memory(256);
  constexpr std::string_view input = "rv32 syscall bridge";
  std::ranges::copy(input, memory.begin() + kInputAddress);
  const std::array<uint32_t, 4> arg_words = {
      static_cast<uint32_t>(SyscallNo::kSHA256),
      kInputAddress,
      static_cast<uint32_t>(input.size()),
      kOutputAddress,
  };

  auto handler = make_handler();
  auto stashed_trace = start_frame(handler);
  rv32::HostResult result =
      call_bridge(memory, handler, kPlentyOfGas, make_ecall_args(arg_words));
  finish_frame(handler, std::move(stashed_trace));

  ASSERT_EQ(result.status, rv32::HostStatus::kContinue);
  EXPECT_EQ(result.continue_value(),
            static_cast<uint32_t>(SyscallErrorCode::kSyscallErrorCodeNone));
  EXPECT_GT(result.gas_consumed, 0U);
  const SHA256Hash expected = sha256(input);
  EXPECT_TRUE(
      std::ranges::equal(expected, std::span<const uint8_t>(memory).subspan(
                                       kOutputAddress, expected.size())));
}

TEST_F(Rv32SyscallEntryBridgeTest, MachineDebitsRealSha256SyscallGas)
{
  constexpr std::string_view input = "rv32 syscall bridge gas";
  const auto program = make_syscall_program({
      static_cast<int32_t>(SyscallNo::kSHA256),
      static_cast<int32_t>(kInputAddress),
      static_cast<int32_t>(input.size()),
      static_cast<int32_t>(kOutputAddress),
  });
  ASSERT_NE(program, nullptr);
  // Four argument loads plus the ecall instruction.
  constexpr uint64_t kSyscallInstructions = 5;

  rv32::Machine machine(program, 256, kPlentyOfGas);
  std::vector<uint8_t> memory(256);
  std::ranges::copy(input, memory.begin() + kInputAddress);
  ASSERT_TRUE(machine.view().write_memory(0, memory));

  auto handler = make_handler();
  rv32::SyscallBridgeHost bridge(&handler, &syscall_entry);
  auto stashed_trace = start_frame(handler);

  for (uint64_t i = 0; i + 1 < kSyscallInstructions; ++i) {
    EXPECT_EQ(machine.step(), rv32::StepResult::kContinue);
  }
  EXPECT_EQ(machine.step(), rv32::StepResult::kEcall);
  const auto pending_ecall = machine.pending_ecall();
  ASSERT_TRUE(pending_ecall.has_value());
  const uint64_t before_host = machine.gas_remaining();
  const rv32::HostResult host_result =
      bridge.ecall(machine.view(), pending_ecall.value_or(rv32::EcallArgs{}));
  ASSERT_EQ(host_result.status, rv32::HostStatus::kContinue);
  ASSERT_GT(host_result.gas_consumed, 0U);
  EXPECT_EQ(machine.complete_ecall(host_result), rv32::StepResult::kContinue);
  finish_frame(handler, std::move(stashed_trace));

  EXPECT_EQ(machine.gas_remaining(), before_host - host_result.gas_consumed);
  EXPECT_EQ(machine.gas_remaining(),
            kPlentyOfGas - (kSyscallInstructions * rv32::kBaseInstructionGas) -
                host_result.gas_consumed);
}

TEST_F(Rv32SyscallEntryBridgeTest, MachineExercisesRistretto255Msm)
{
  const auto program = make_syscall_program({
      static_cast<int32_t>(SyscallNo::kRistretto255Msm),
      static_cast<int32_t>(kInputAddress),
      64,
      static_cast<int32_t>(kOutputAddress),
  });
  ASSERT_NE(program, nullptr);
  constexpr uint64_t kInstructions = 5;
  constexpr std::array<uint8_t, 32> kPoint = {
      0xe2, 0xf2, 0xae, 0x0a, 0x6a, 0xbc, 0x4e, 0x71, 0xa8, 0x84, 0xa9,
      0x61, 0xc5, 0x00, 0x51, 0x5f, 0x58, 0xe3, 0x0b, 0x6a, 0xa5, 0x82,
      0xdd, 0x8d, 0xb6, 0xa6, 0x59, 0x45, 0xe0, 0x8d, 0x2d, 0x76,
  };
  rv32::Machine machine(program, 256, kPlentyOfGas);
  std::vector<uint8_t> memory(256);
  memory[kInputAddress] = 1;
  std::ranges::copy(kPoint, memory.begin() + kInputAddress + 32);
  std::fill_n(memory.begin() + kOutputAddress, 32, 0xA5);
  ASSERT_TRUE(machine.view().write_memory(0, memory));

  auto handler = make_handler();
  auto stashed_trace = start_frame(handler);
  rv32::SyscallBridgeHost bridge(&handler, &syscall_entry, kSyscallApiMinor);
  for (uint64_t i = 0; i + 1 < kInstructions; ++i) {
    ASSERT_EQ(machine.step(), rv32::StepResult::kContinue);
  }
  ASSERT_EQ(machine.step(), rv32::StepResult::kEcall);
  const auto pending = machine.pending_ecall();
  ASSERT_TRUE(pending.has_value());
  const auto result =
      bridge.ecall(machine.view(), pending.value_or(rv32::EcallArgs{}));
  ASSERT_EQ(result.status, rv32::HostStatus::kContinue);
  EXPECT_EQ(machine.complete_ecall(result), rv32::StepResult::kContinue);
  finish_frame(handler, std::move(stashed_trace));

  EXPECT_EQ(result.continue_value(),
            static_cast<uint32_t>(SyscallErrorCode::kSyscallErrorCodeNone));
  EXPECT_EQ(result.gas_consumed,
            kSyscallBaseCost + GasCost::ristretto255_msm(1));
  std::ranges::copy(kPoint, memory.begin() + kOutputAddress);
  EXPECT_TRUE(std::ranges::equal(machine.view().memory(), memory));
  EXPECT_EQ(machine.gas_remaining(),
            kPlentyOfGas - (kInstructions * rv32::kBaseInstructionGas) -
                result.gas_consumed);
}

TEST_F(Rv32SyscallEntryBridgeTest, Ristretto255ExactBudgetFaults)
{
  std::vector<uint8_t> memory(256);
  const GasAmount cost = kSyscallBaseCost + GasCost::ristretto255_msm(1);
  const std::array<uint32_t, 4> words = {static_cast<uint32_t>(
                                             SyscallNo::kRistretto255Msm),
                                         kInputAddress, 64, kOutputAddress};
  auto handler = make_handler();
  auto stashed_trace = start_frame(handler);
  const auto result =
      call_bridge(memory, handler, cost, make_ecall_args(words));
  finish_frame(handler, std::move(stashed_trace));
  EXPECT_EQ(result.status, rv32::HostStatus::kOutOfGas);
  EXPECT_EQ(result.gas_consumed, cost);
}

// U256Sqrt reads its value as 32 bytes, least significant first, writes the
// root's 16 the same way, and charges its flat price on top of the crossing.
TEST_F(Rv32SyscallEntryBridgeTest, U256SqrtChargesItsPrice)
{
  std::vector<uint8_t> memory(256, 0xA5);
  // 2^128, whose square root is 2^64.
  std::fill_n(memory.begin() + kInputAddress, 32, 0);
  memory[kInputAddress + 16] = 1;
  std::vector<uint8_t> expected = memory;
  std::fill_n(expected.begin() + kOutputAddress, 16, 0);
  expected[kOutputAddress + 8] = 1;
  const std::array<uint32_t, 3> words = {static_cast<uint32_t>(
                                             SyscallNo::kU256Sqrt),
                                         kInputAddress, kOutputAddress};

  auto handler = make_handler();
  auto stashed_trace = start_frame(handler);
  const auto result =
      call_bridge(memory, handler, kPlentyOfGas, make_ecall_args(words));
  finish_frame(handler, std::move(stashed_trace));

  ASSERT_EQ(result.status, rv32::HostStatus::kContinue);
  EXPECT_EQ(result.continue_value(),
            static_cast<uint32_t>(SyscallErrorCode::kSyscallErrorCodeNone));
  EXPECT_EQ(result.gas_consumed, kSyscallBaseCost + kU256SqrtCost);
  EXPECT_EQ(memory, expected);
}

// A budget that only just covers the price is out of gas, as for every priced
// syscall, and nothing is written. One more unit of gas is enough.
TEST_F(Rv32SyscallEntryBridgeTest, U256SqrtExactBudgetFaults)
{
  const GasAmount cost = kSyscallBaseCost + kU256SqrtCost;
  const std::array<uint32_t, 3> words = {static_cast<uint32_t>(
                                             SyscallNo::kU256Sqrt),
                                         kInputAddress, kOutputAddress};
  const std::vector<uint8_t> untouched(256, 0xA5);
  {
    std::vector<uint8_t> memory = untouched;
    auto handler = make_handler();
    auto stashed_trace = start_frame(handler);
    const auto result =
        call_bridge(memory, handler, cost, make_ecall_args(words));
    finish_frame(handler, std::move(stashed_trace));
    EXPECT_EQ(result.status, rv32::HostStatus::kOutOfGas);
    EXPECT_EQ(result.gas_consumed, cost);
    EXPECT_EQ(memory, untouched);
  }
  {
    std::vector<uint8_t> memory = untouched;
    auto handler = make_handler();
    auto stashed_trace = start_frame(handler);
    const auto result =
        call_bridge(memory, handler, cost + 1, make_ecall_args(words));
    finish_frame(handler, std::move(stashed_trace));
    EXPECT_EQ(result.status, rv32::HostStatus::kContinue);
    EXPECT_EQ(result.gas_consumed, cost);
    EXPECT_NE(memory, untouched);
  }
}

// ML-DSA-65 registration pays its key-copy price on every path (#4936).
TEST_F(Rv32SyscallEntryBridgeTest, ChangePublicKeyRegistrationChargesMlDsa65)
{
  constexpr uint32_t kSchemeAddress = 64;
  constexpr uint32_t kWeightAddress = 68;
  constexpr uint32_t kKeyAddress = 128;
  auto charge = [&](CryptographicScheme scheme, uint32_t key_len,
                    uint32_t index, SyscallErrorCode expected_code) {
    std::vector<uint8_t> memory(kKeyAddress + key_len, 0x5A);
    const int32_t scheme_value = std::to_underlying(scheme);
    const uint32_t weight = 1;
    std::memcpy(memory.data() + kSchemeAddress, &scheme_value,
                sizeof(scheme_value));
    std::memcpy(memory.data() + kWeightAddress, &weight, sizeof(weight));
    const std::array<uint32_t, 6> words = {
        static_cast<uint32_t>(SyscallNo::kChangePublicKeyRegistration),
        index,
        kSchemeAddress,
        kKeyAddress,
        key_len,
        kWeightAddress};
    auto handler = make_handler();
    auto stashed_trace = start_frame(handler);
    const auto result =
        call_bridge(memory, handler, kPlentyOfGas, make_ecall_args(words));
    finish_frame(handler, std::move(stashed_trace));
    EXPECT_EQ(result.status, rv32::HostStatus::kContinue);
    EXPECT_EQ(result.continue_value(), static_cast<uint32_t>(expected_code));
    return result.gas_consumed;
  };
  constexpr auto kOk = SyscallErrorCode::kSyscallErrorCodeNone;

  EXPECT_EQ(charge(CryptographicScheme::MlDsa65, sizeof(MlDsa65PublicKey), 0,
                   kOk),
            kSyscallBaseCost + kChangePublicKeyRegistrationMlDsa65Cost);
  EXPECT_EQ(charge(CryptographicScheme::MlDsa65, sizeof(MlDsa65PublicKey),
                   kMaxSigners,
                   SyscallErrorCode::kSyscallErrorCodeInvalidSyscallInput),
            kSyscallBaseCost + kChangePublicKeyRegistrationMlDsa65Cost);
  EXPECT_EQ(charge(CryptographicScheme::Ed25519, sizeof(Ed25519PublicKey), 0,
                   kOk),
            kSyscallBaseCost);
}

// The two MulDivRem calls, on one example at each width, W bits in `width`
// bytes:
//   a = 2^(W-1) + 2^64 + 5, b = 2^65 + 1, divisor = 2^64
// Dividing by 2^64 moves the product down a limb and leaves its low limb, so
//   a * b = (2^W + 2^(W-65) + 2^65 + 11) * 2^64 + 5
// The quotient does not fit W bits: quotient_hi is 1.
namespace {

struct MulDivRemCase {
  const char *name;
  SyscallNo syscall;
  uint32_t width;
  GasAmount price;
};

constexpr std::array<MulDivRemCase, 2> kMulDivRemCases = {{
    {.name = "U256MulDivRem",
     .syscall = SyscallNo::kU256MulDivRem,
     .width = 32,
     .price = kU256MulDivRemCost},
    {.name = "U128MulDivRem",
     .syscall = SyscallNo::kU128MulDivRem,
     .width = 16,
     .price = kU128MulDivRemCost},
}};

// Where the operands are: a, b and the divisor, then quotient_lo, quotient_hi
// and the remainder. 32 bytes apart, so either width fits.
constexpr uint32_t kMulDivRemA = 0;
constexpr uint32_t kMulDivRemB = 32;
constexpr uint32_t kMulDivRemDivisor = 64;
constexpr uint32_t kMulDivRemQuotientLo = 96;
constexpr uint32_t kMulDivRemQuotientHi = 128;
constexpr uint32_t kMulDivRemRemainder = 160;

std::array<uint32_t, 7>
mul_div_rem_words(SyscallNo syscall)
{
  return {static_cast<uint32_t>(syscall),
          kMulDivRemA,
          kMulDivRemB,
          kMulDivRemDivisor,
          kMulDivRemQuotientLo,
          kMulDivRemQuotientHi,
          kMulDivRemRemainder};
}

// `width` bytes at `address`, least significant first: zero but for the bytes
// named by their index.
void
put_value(std::vector<uint8_t> &memory, uint32_t address, uint32_t width,
          std::initializer_list<std::pair<uint32_t, uint8_t>> bytes)
{
  std::fill_n(memory.begin() + address, width, 0);
  for (const auto &[index, value] : bytes) {
    memory[address + index] = value;
  }
}

// Guest memory holding the example's operands.
std::vector<uint8_t>
mul_div_rem_operands(uint32_t width)
{
  std::vector<uint8_t> memory(256, 0xA5);
  put_value(memory, kMulDivRemA, width, {{0, 5}, {8, 1}, {width - 1, 0x80}});
  put_value(memory, kMulDivRemB, width, {{0, 1}, {8, 2}});
  put_value(memory, kMulDivRemDivisor, width, {{8, 1}});
  return memory;
}

// That memory once the call has written its three results. Bit W-65 is the
// top bit of byte width - 9.
std::vector<uint8_t>
mul_div_rem_results(std::vector<uint8_t> memory, uint32_t width)
{
  put_value(memory, kMulDivRemQuotientLo, width,
            {{0, 11}, {8, 2}, {width - 9, 0x80}});
  put_value(memory, kMulDivRemQuotientHi, width, {{0, 1}});
  put_value(memory, kMulDivRemRemainder, width, {{0, 5}});
  return memory;
}

} // namespace

// Each reads its operands least significant byte first, writes its results
// the same way, and charges its flat price on top of the crossing.
TEST_F(Rv32SyscallEntryBridgeTest, MulDivRemChargesItsPrice)
{
  for (const MulDivRemCase &c : kMulDivRemCases) {
    SCOPED_TRACE(c.name);
    std::vector<uint8_t> memory = mul_div_rem_operands(c.width);
    const std::vector<uint8_t> expected = mul_div_rem_results(memory, c.width);

    auto handler = make_handler();
    auto stashed_trace = start_frame(handler);
    const auto result =
        call_bridge(memory, handler, kPlentyOfGas,
                    make_ecall_args(mul_div_rem_words(c.syscall)));
    finish_frame(handler, std::move(stashed_trace));

    ASSERT_EQ(result.status, rv32::HostStatus::kContinue);
    EXPECT_EQ(result.continue_value(),
              static_cast<uint32_t>(SyscallErrorCode::kSyscallErrorCodeNone));
    EXPECT_EQ(result.gas_consumed, kSyscallBaseCost + c.price);
    EXPECT_EQ(memory, expected);
  }
}

// A budget that only just covers the price is out of gas and writes nothing.
// One more unit of gas is enough.
TEST_F(Rv32SyscallEntryBridgeTest, MulDivRemExactBudgetFaults)
{
  for (const MulDivRemCase &c : kMulDivRemCases) {
    SCOPED_TRACE(c.name);
    const GasAmount cost = kSyscallBaseCost + c.price;
    const std::vector<uint8_t> operands = mul_div_rem_operands(c.width);
    {
      std::vector<uint8_t> memory = operands;
      auto handler = make_handler();
      auto stashed_trace = start_frame(handler);
      const auto result =
          call_bridge(memory, handler, cost,
                      make_ecall_args(mul_div_rem_words(c.syscall)));
      finish_frame(handler, std::move(stashed_trace));
      EXPECT_EQ(result.status, rv32::HostStatus::kOutOfGas);
      EXPECT_EQ(result.gas_consumed, cost);
      EXPECT_EQ(memory, operands);
    }
    {
      std::vector<uint8_t> memory = operands;
      auto handler = make_handler();
      auto stashed_trace = start_frame(handler);
      const auto result =
          call_bridge(memory, handler, cost + 1,
                      make_ecall_args(mul_div_rem_words(c.syscall)));
      finish_frame(handler, std::move(stashed_trace));
      EXPECT_EQ(result.status, rv32::HostStatus::kContinue);
      EXPECT_EQ(result.gas_consumed, cost);
      EXPECT_EQ(memory, mul_div_rem_results(operands, c.width));
    }
  }
}

// A zero divisor is an invalid input. It writes nothing and pays for the
// crossing alone, and so does not need the price in hand.
TEST_F(Rv32SyscallEntryBridgeTest, MulDivRemZeroDivisorWritesNothing)
{
  for (const MulDivRemCase &c : kMulDivRemCases) {
    SCOPED_TRACE(c.name);
    std::vector<uint8_t> operands = mul_div_rem_operands(c.width);
    put_value(operands, kMulDivRemDivisor, c.width, {});
    for (const GasAmount budget : {kPlentyOfGas, kSyscallBaseCost + 1}) {
      std::vector<uint8_t> memory = operands;
      auto handler = make_handler();
      auto stashed_trace = start_frame(handler);
      const auto result =
          call_bridge(memory, handler, budget,
                      make_ecall_args(mul_div_rem_words(c.syscall)));
      finish_frame(handler, std::move(stashed_trace));

      ASSERT_EQ(result.status, rv32::HostStatus::kContinue);
      EXPECT_EQ(result.continue_value(),
                static_cast<uint32_t>(
                    SyscallErrorCode::kSyscallErrorCodeInvalidSyscallInput));
      EXPECT_EQ(result.gas_consumed, kSyscallBaseCost);
      EXPECT_EQ(memory, operands);
    }
  }
}

TEST_F(Rv32SyscallEntryBridgeTest, ParserFaultLeavesGuestMemoryUnchanged)
{
  std::vector<uint8_t> memory(256, 0xAA);
  constexpr std::string_view input = "fault";
  std::ranges::copy(input, memory.begin() + kInputAddress);
  const std::array<uint32_t, 4> arg_words = {
      static_cast<uint32_t>(SyscallNo::kSHA256),
      kInputAddress,
      static_cast<uint32_t>(input.size()),
      static_cast<uint32_t>(memory.size() - 1),
  };
  const std::vector<uint8_t> before = memory;

  auto handler = make_handler();
  auto stashed_trace = start_frame(handler);
  rv32::HostResult result =
      call_bridge(memory, handler, kPlentyOfGas, make_ecall_args(arg_words));
  finish_frame(handler, std::move(stashed_trace));

  ASSERT_EQ(result.status, rv32::HostStatus::kContinue);
  EXPECT_EQ(result.continue_value(),
            static_cast<uint32_t>(SyscallErrorCode::kSyscallErrorCodeFault));
  EXPECT_EQ(memory, before);
}

TEST_F(Rv32SyscallEntryBridgeTest,
       DirectEntryParserFaultLeavesGuestMemoryUnchanged)
{
  std::vector<uint8_t> memory(256, 0xAA);
  constexpr std::string_view input = "fault";
  std::ranges::copy(input, memory.begin() + kInputAddress);
  const std::vector<uint8_t> before = memory;

  auto handler = make_handler();
  auto stashed_trace = start_frame(handler);
  ExecutionContext context{
      .memory = std::as_writable_bytes(std::span<uint8_t>(memory)),
      .gas_remaining = kPlentyOfGas,
  };
  const auto result =
      syscall_entry(&handler, context,
                    static_cast<uint32_t>(SyscallNo::kSHA256), kInputAddress,
                    static_cast<uint32_t>(input.size()),
                    static_cast<uint32_t>(memory.size() - 1), 0, 0, 0, 0)();
  finish_frame(handler, std::move(stashed_trace));

  ASSERT_TRUE(result.first.has_value());
  EXPECT_EQ(*result.first, SyscallErrorCode::kSyscallErrorCodeFault);
  EXPECT_EQ(memory, before);
}

TEST_F(Rv32SyscallEntryBridgeTest,
       InvokeOutputsPointerFaultLeavesGuestMemoryUnchanged)
{
  std::vector<uint8_t> memory(512, 0xBB);
  constexpr uint32_t kAddress = 128;
  constexpr uint32_t kInputs = 256;
  // Zero the address and CopyableInvokeInputs regions (flags == None) so the
  // only ABI fault is the deliberately out-of-bounds outputs pointer, which is
  // the final Invoke argument under the reduced struct-pointer ABI.
  std::ranges::fill(std::span<uint8_t>(memory).subspan(kAddress,
                                                       sizeof(ContractAddress)),
                    0);
  std::ranges::fill(
      std::span<uint8_t>(memory).subspan(kInputs, sizeof(CopyableInvokeInputs)),
      0);
  const auto bad_outputs = static_cast<uint32_t>(memory.size() - 1);
  const std::array<uint32_t, 8> arg_words = {
      static_cast<uint32_t>(SyscallNo::kInvoke),
      kAddress,    // address pointer
      kAddress,    // calldata pointer (zero length)
      0,           // calldata length
      0,           // owned auth token pointer
      0,           // owned auth token length
      kInputs,     // CopyableInvokeInputs pointer
      bad_outputs, // CopyableInvokeOutputs pointer
  };
  const std::vector<uint8_t> before = memory;

  auto handler = make_handler();
  auto stashed_trace = start_frame(handler);
  rv32::HostResult result =
      call_bridge(memory, handler, kPlentyOfGas, make_ecall_args(arg_words));
  finish_frame(handler, std::move(stashed_trace));

  ASSERT_EQ(result.status, rv32::HostStatus::kContinue);
  EXPECT_EQ(result.continue_value(),
            static_cast<uint32_t>(SyscallErrorCode::kSyscallErrorCodeFault));
  EXPECT_EQ(memory, before);
}

TEST_F(Rv32SyscallEntryBridgeTest, InvalidSyscallUsesNoSyscallFallback)
{
  std::vector<uint8_t> memory(256);
  const std::array<uint32_t, 1> arg_words = {
      static_cast<uint32_t>(kSyscallCount),
  };

  auto handler = make_handler();
  handler.enable_transaction_stats();
  auto stashed_trace = start_frame(handler);
  rv32::HostResult result =
      call_bridge(memory, handler, kPlentyOfGas, make_ecall_args(arg_words));
  finish_frame(handler, std::move(stashed_trace));

  ASSERT_EQ(result.status, rv32::HostStatus::kContinue);
  EXPECT_EQ(result.continue_value(),
            static_cast<uint32_t>(
                SyscallErrorCode::kSyscallErrorCodeNoSyscall));
  ASSERT_NE(handler.get_transaction_stats(), nullptr);
  EXPECT_EQ(handler.get_transaction_stats()->invalid_syscall_count, 1);
}

// A syscall introduced after the minor a guest was built against does not
// exist for that guest: the call is indistinguishable from one to a number
// this host does not implement, in status, gas, output and stats, and the
// same call from a guest built against the introducing minor runs it.
TEST_F(Rv32SyscallEntryBridgeTest, SyscallNewerThanGuestMinorIsNoSyscall)
{
  constexpr auto kSyscall = SyscallNo::kRistretto255Msm;
  constexpr uint32_t kSince = SyscallMeta<kSyscall>::kSinceMinor;
  static_assert(kSince > 0, "needs a syscall some minor predates");

  struct Outcome {
    rv32::HostResult result;
    std::vector<uint8_t> memory;
    int64_t invalid_syscalls;
    int64_t syscall_count;
  };
  // Calls the empty Ristretto255 sum, which writes the identity, over output
  // memory that is not the identity.
  const auto call = [&](uint32_t syscall_no, uint32_t syscall_api_minor) {
    std::vector<uint8_t> memory(256, 0xA5);
    const std::array<uint32_t, 4> words = {syscall_no, kInputAddress, 0,
                                           kOutputAddress};
    auto handler = make_handler();
    handler.enable_transaction_stats();
    auto stashed_trace = start_frame(handler);
    const rv32::HostResult result =
        call_bridge(memory, handler, kPlentyOfGas, make_ecall_args(words),
                    syscall_api_minor);
    finish_frame(handler, std::move(stashed_trace));
    const auto *stats = handler.get_transaction_stats();
    EXPECT_NE(stats, nullptr);
    return Outcome{
        .result = result,
        .memory = std::move(memory),
        .invalid_syscalls = stats == nullptr ? -1 : stats->invalid_syscall_count,
        .syscall_count =
            stats == nullptr
                ? -1
                : stats->syscall_counts[static_cast<size_t>(kSyscall)],
    };
  };

  const Outcome unknown = call(static_cast<uint32_t>(kSyscallCount), kSince);
  const Outcome too_new = call(static_cast<uint32_t>(kSyscall), kSince - 1);
  ASSERT_EQ(too_new.result.status, rv32::HostStatus::kContinue);
  EXPECT_EQ(too_new.result.continue_value(),
            static_cast<uint32_t>(
                SyscallErrorCode::kSyscallErrorCodeNoSyscall));
  EXPECT_EQ(too_new.result.continue_value(), unknown.result.continue_value());
  EXPECT_EQ(too_new.result.gas_consumed, unknown.result.gas_consumed);
  EXPECT_EQ(too_new.memory, unknown.memory);
  EXPECT_EQ(too_new.invalid_syscalls, 1);
  EXPECT_EQ(too_new.syscall_count, 0);

  const Outcome current = call(static_cast<uint32_t>(kSyscall), kSince);
  ASSERT_EQ(current.result.status, rv32::HostStatus::kContinue);
  EXPECT_EQ(current.result.continue_value(),
            static_cast<uint32_t>(SyscallErrorCode::kSyscallErrorCodeNone));
  EXPECT_EQ(current.result.gas_consumed,
            kSyscallBaseCost + GasCost::ristretto255_msm(0));
  EXPECT_TRUE(std::ranges::all_of(
      std::span(current.memory).subspan(kOutputAddress, 32),
      [](uint8_t b) { return b == 0; }));
  EXPECT_EQ(current.invalid_syscalls, 0);
  EXPECT_EQ(current.syscall_count, 1);
}

TEST_F(Rv32SyscallEntryBridgeTest, GetReturnedBufferChargesForBytesCopied)
{
  // The saved child output can be read any number of times, so each read pays
  // for the bytes it copies into guest memory, not just the crossing (#4798).
  constexpr size_t kReturnedLen = 1024;
  auto handler = make_handler();
  auto parent_trace = start_frame(handler);
  auto child_trace = start_frame(handler);
  ReturnBuffer returned;
  returned.resize_uninitialized(kReturnedLen);
  std::ranges::fill(std::span(returned.data(), returned.size()), uint8_t{0x5A});
  handler.set_return_buffer(std::move(returned), false, {});
  finish_frame(handler, std::move(child_trace));

  // A guest buffer larger than the saved output, then the three length/range
  // outputs written past it.
  constexpr uint32_t kGuestLen = 1536;
  std::vector<uint8_t> memory(kGuestLen + (3 * sizeof(uint32_t)), 0);
  auto get_returned_buffer = [&](uint32_t buffer_len) {
    const std::array<uint32_t, 6> arg_words = {
        static_cast<uint32_t>(SyscallNo::kGetReturnedBuffer),
        0, // buffer ptr
        buffer_len,
        kGuestLen,                          // written_len ptr
        kGuestLen + sizeof(uint32_t),       // auth token start ptr
        kGuestLen + (2 * sizeof(uint32_t)), // auth token count ptr
    };
    const rv32::HostResult result =
        call_bridge(memory, handler, kPlentyOfGas, make_ecall_args(arg_words));
    EXPECT_EQ(result.status, rv32::HostStatus::kContinue);
    return result.gas_consumed;
  };

  // Nothing copied, truncated to one 512-byte block, then an oversized guest
  // buffer, which pays for the two blocks copied rather than the space offered.
  EXPECT_EQ(get_returned_buffer(0), kSyscallBaseCost);
  EXPECT_EQ(get_returned_buffer(500),
            kSyscallBaseCost + GasCost::guest_buffer_copy(500));
  EXPECT_EQ(get_returned_buffer(kGuestLen),
            kSyscallBaseCost + GasCost::guest_buffer_copy(kReturnedLen));

  finish_frame(handler, std::move(parent_trace));
}

TEST_F(Rv32SyscallEntryBridgeTest, GetCalldataChargesForBytesCopied)
{
  // Like GetReturnedBuffer: the frame's calldata can be read any number of
  // times, so each read pays for the bytes it copies.
  constexpr size_t kCalldataLen = 1024;
  auto handler = make_handler();
  Calldata calldata;
  calldata.resize_uninitialized(kCalldataLen);
  std::ranges::fill(std::span(calldata.data(), calldata.size()), uint8_t{0x5A});
  auto trace =
      handler.start_frame(Invocation{.invoked_address =
                                         make_contract_address(0),
                                     .entrypoint = ContractEntrypointID{},
                                     .gas_limit = kPlentyOfGas,
                                     .calldata = std::move(calldata)},
                          std::to_underlying(InvokeFlag::None),
                          ValidatedAuthTokens{});
  ASSERT_TRUE(trace.has_value());

  // A guest buffer larger than the calldata, then the two outputs past it.
  constexpr uint32_t kGuestLen = 1536;
  std::vector<uint8_t> memory(kGuestLen + (2 * sizeof(uint32_t)), 0);
  auto get_calldata = [&](uint32_t buffer_len) {
    const std::array<uint32_t, 5> arg_words = {
        static_cast<uint32_t>(SyscallNo::kGetCalldata),
        0, // buffer ptr
        buffer_len,
        kGuestLen,                    // written_len ptr
        kGuestLen + sizeof(uint32_t), // auth token count ptr
    };
    const rv32::HostResult result =
        call_bridge(memory, handler, kPlentyOfGas, make_ecall_args(arg_words));
    EXPECT_EQ(result.status, rv32::HostStatus::kContinue);
    return result.gas_consumed;
  };

  EXPECT_EQ(get_calldata(0), kSyscallBaseCost);
  EXPECT_EQ(get_calldata(500),
            kSyscallBaseCost + GasCost::guest_buffer_copy(500));
  EXPECT_EQ(get_calldata(kGuestLen),
            kSyscallBaseCost + GasCost::guest_buffer_copy(kCalldataLen));

  finish_frame(handler, std::move(trace).value());
}

TEST_F(Rv32SyscallEntryBridgeTest, OutOfGasDoesNotWriteBackGuestMemory)
{
  std::vector<uint8_t> memory(256, 0xCC);
  constexpr std::string_view input = "out of gas";
  std::ranges::copy(input, memory.begin() + kInputAddress);
  const std::array<uint32_t, 4> arg_words = {
      static_cast<uint32_t>(SyscallNo::kSHA256),
      kInputAddress,
      static_cast<uint32_t>(input.size()),
      kOutputAddress,
  };
  const std::vector<uint8_t> before = memory;

  auto handler = make_handler();
  auto stashed_trace = start_frame(handler);
  rv32::HostResult result = call_bridge(memory, handler, kSyscallBaseCost + 1,
                                        make_ecall_args(arg_words));
  finish_frame(handler, std::move(stashed_trace),
               std::unexpected(InvokeError{InvokeErrorCode::OutOfGas}));

  EXPECT_EQ(result.status, rv32::HostStatus::kOutOfGas);
  EXPECT_EQ(memory, before);
}

TEST_F(Rv32SyscallEntryBridgeTest, DirectEntryOutOfGasDoesNotComputeHash)
{
  // Rv32Runtime::invoke_internal calls syscall_entry with ExecutionContext
  // memory backed directly by ThreadedMachine memory; unlike
  // SyscallBridgeHost, there is no scratch copy between output spans and guest
  // memory.
  std::vector<uint8_t> memory(256, 0xCC);
  constexpr std::string_view input = "out of gas";
  std::ranges::copy(input, memory.begin() + kInputAddress);
  auto expected_memory = memory;
  std::fill_n(expected_memory.begin() + kOutputAddress, sizeof(SHA256Hash), 0);

  // Afford entry, but leave too little gas to hash the input.
  constexpr GasAmount kBudget = kSyscallBaseCost + 1;
  auto handler = make_handler();
  auto stashed_trace = start_frame(handler);
  ExecutionContext context{
      .memory = std::as_writable_bytes(std::span<uint8_t>(memory)),
      .gas_remaining = kBudget,
  };
  const auto result =
      syscall_entry(&handler, context,
                    static_cast<uint32_t>(SyscallNo::kSHA256), kInputAddress,
                    static_cast<uint32_t>(input.size()), kOutputAddress, 0, 0,
                    0, 0)();
  finish_frame(handler, std::move(stashed_trace),
               std::unexpected(InvokeError{InvokeErrorCode::OutOfGas}));

  ASSERT_FALSE(result.first.has_value());
  EXPECT_EQ(result.first.error().code(), HostFnErrorCode::OutOfGas);
  EXPECT_EQ(result.second, kBudget);
  // The output adapter flushes its zero-initialized staging value on a
  // frame fault, but no hash is computed.
  EXPECT_EQ(memory, expected_memory);
}

TEST_F(Rv32SyscallEntryBridgeTest,
       InterpretersAgreeOnObservableExactBudgetOutOfGas)
{
  // Both bridges reject exact exhaustion before hashing and agree on the
  // trap and gas remaining.
  constexpr std::string_view input = "out of gas";
  // Cover the four argument loads, ecall, crossing, and SHA256 body exactly.
  // The preflight gas check reports OutOfGas before the hash is computed.
  constexpr uint64_t kExactBudget = (5 * rv32::kBaseInstructionGas) +
                                    kSyscallBaseCost +
                                    GasCost::sha256_hash(input.size());

  std::vector<uint8_t> code;
  uint8_t reg = 10; // a0
  for (const int32_t imm :
       {static_cast<int32_t>(SyscallNo::kSHA256),
        static_cast<int32_t>(kInputAddress), static_cast<int32_t>(input.size()),
        static_cast<int32_t>(kOutputAddress)}) {
    append_u32(code, addi(reg, 0, imm));
    ++reg;
  }
  append_u32(code, ecall());

  std::vector<uint8_t> initial_memory(256, 0xCC);
  std::ranges::copy(input, initial_memory.begin() + kInputAddress);

  // Canonical per-instruction Machine driven through the scratch-buffer bridge.
  auto canonical_program =
      rv32::Program::create(std::span<const uint8_t>(code.data(), code.size()));
  ASSERT_TRUE(canonical_program.has_value());
  rv32::Machine canonical(std::make_shared<rv32::Program>(
                              std::move(*canonical_program)),
                          initial_memory.size(), kExactBudget);
  ASSERT_TRUE(canonical.view().write_memory(0, initial_memory));
  auto canonical_handler = make_handler();
  rv32::SyscallBridgeHost canonical_bridge(&canonical_handler, &syscall_entry);
  auto canonical_trace = start_frame(canonical_handler);
  const rv32::StepResult canonical_result = canonical.run(canonical_bridge);
  finish_frame(canonical_handler, std::move(canonical_trace),
               std::unexpected(InvokeError{InvokeErrorCode::OutOfGas}));

  // Threaded interpreter driven against live guest memory, exactly as
  // Rv32Runtime::invoke_internal does.
  auto pre_instantiation = rv32::ThreadedMachinePreInstantiation::create(
      std::span<const uint8_t>(code.data(), code.size()), initial_memory, 0,
      initial_memory.size(), false);
  ASSERT_TRUE(pre_instantiation.has_value());
  rv32::ThreadedMachine threaded(*pre_instantiation, kExactBudget);
  auto threaded_handler = make_handler();
  auto threaded_trace = start_frame(threaded_handler);
  ASSERT_EQ(threaded.start(), rv32::StepResult::kEcall);
  ASSERT_TRUE(threaded.pending_ecall().has_value());
  const rv32::EcallArgs ecall =
      threaded.pending_ecall().value_or(rv32::EcallArgs{});
  ExecutionContext threaded_context{
      .memory = std::as_writable_bytes(threaded.memory()),
      .gas_remaining = threaded.gas_remaining(),
  };
  const auto threaded_syscall =
      syscall_entry(&threaded_handler, threaded_context, ecall.a0, ecall.a1,
                    ecall.a2, ecall.a3, ecall.a4, ecall.a5, ecall.a6,
                    ecall.a7)();
  const rv32::StepResult threaded_result = threaded.resume_from_ecall(
      rv32::HostResult::out_of_gas(threaded_syscall.second));
  finish_frame(threaded_handler, std::move(threaded_trace),
               std::unexpected(InvokeError{InvokeErrorCode::OutOfGas}));

  // The consensus-visible result is identical on both interpreters.
  EXPECT_EQ(canonical_result, rv32::StepResult::kTrap);
  EXPECT_EQ(canonical.trap(), rv32::Trap::kOutOfGas);
  EXPECT_EQ(canonical.gas_remaining(), 0U);
  EXPECT_EQ(threaded_result, rv32::StepResult::kTrap);
  EXPECT_EQ(threaded.trap(), rv32::Trap::kOutOfGas);
  EXPECT_EQ(threaded.gas_remaining(), 0U);
  auto expected_memory = initial_memory;
  std::fill_n(expected_memory.begin() + kOutputAddress, sizeof(SHA256Hash), 0);
  EXPECT_TRUE(std::ranges::equal(threaded.memory(), expected_memory));
}

TEST_F(Rv32SyscallEntryBridgeTest, MachineRunCompletesRealReturnSyscall)
{
  // Return with an empty buffer and no owned auth tokens: a0 = kReturn and the
  // remaining argument registers default to zero (empty spans, revert false).
  const auto program =
      make_syscall_program({static_cast<int32_t>(SyscallNo::kReturn)});
  ASSERT_NE(program, nullptr);

  rv32::Machine machine(program, 256, kPlentyOfGas);

  auto handler = make_handler();
  rv32::SyscallBridgeHost bridge(&handler, &syscall_entry);
  auto stashed_trace = start_frame(handler);
  const rv32::StepResult result = machine.run(bridge);
  finish_frame(handler, std::move(stashed_trace));

  EXPECT_EQ(result, rv32::StepResult::kHalted);
  EXPECT_TRUE(machine.halted());
  EXPECT_EQ(machine.halt_code(), 0U);
}

} // namespace
} // namespace hogd

// NOLINTEND(readability-identifier-naming)
