// Syscalls made through the C API with no transaction open.

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <string_view>
#include <utility>

#include <gtest/gtest.h>

#include "exec_result.hh"
#include "ffi_enums.hh"
#include "hogd/base/types.h"
#include "hogd/crypto/crypto.h"
#include "hogd/hog_exec/components/contract_trait.h"
#include "hogd/hog_exec/runtime/gas_cost_table.h"
#include "hogd/test_ffi/test_bindings.h"
#include "hogd/test_ffi/tests/test_ffi_test_helpers.h"
#include "syscall.hh"
#include "syscall_error.hh"
#include "transaction.hh"
#include "x23/cleanup.h"

namespace hogd {
namespace {

template<typename T> struct MulDivRemCall {
  T a;
  T b;
  T divisor;
};

template<typename T> struct MulDivRemOutcome {
  int32_t panic;
  int32_t result_code;
  T quotient_lo;
  T quotient_hi;
  T remainder;

  bool operator==(MulDivRemOutcome const &) const = default;
};

using U256Bytes = std::array<uint8_t, 32>;

constexpr uint128_t kMaxU128 = std::numeric_limits<uint128_t>::max();
constexpr U256Bytes kMaxU256 = [] {
  U256Bytes out{};
  out.fill(0xff);
  return out;
}();

// Exact, inexact, widest product, overflowing quotient, zero divisor.
constexpr std::array<MulDivRemCall<uint128_t>, 5> kU128Calls{{
    {.a = 6, .b = 7, .divisor = 21},
    {.a = 7, .b = 10, .divisor = 4},
    {.a = kMaxU128, .b = kMaxU128, .divisor = kMaxU128},
    {.a = kMaxU128, .b = 3, .divisor = 2},
    {.a = 1, .b = 1, .divisor = 0},
}};
// A short initializer sets the low bytes and zeroes the rest.
constexpr std::array<MulDivRemCall<U256Bytes>, 5> kU256Calls{{
    {.a = {6}, .b = {7}, .divisor = {21}},
    {.a = {7}, .b = {10}, .divisor = {4}},
    {.a = kMaxU256, .b = kMaxU256, .divisor = kMaxU256},
    {.a = kMaxU256, .b = {3}, .divisor = {2}},
    {.a = {1}, .b = {1}, .divisor = {}},
}};

constexpr std::string_view kMessage = "abc";

class StatelessSyscallTest : public ::testing::Test {
protected:
  struct Status {
    int32_t panic;
    int32_t result_code;

    bool operator==(Status const &) const = default;
  };

  struct AllOutcomes {
    std::array<MulDivRemOutcome<uint128_t>, kU128Calls.size()> u128;
    std::array<MulDivRemOutcome<U256Bytes>, kU256Calls.size()> u256;
    std::pair<Status, uint128_t> sqrt;
    std::pair<Status, SHA256Hash> sha256;
    Status valid_signature;
    Status invalid_signature;

    bool operator==(AllOutcomes const &) const = default;
  };

  template<typename T>
  static MulDivRemOutcome<T> mul_div_rem(SyscallNo syscall,
                                         MulDivRemCall<T> const &call)
  {
    MulDivRemOutcome<T> out{};
    auto const ptr = [](auto &value) {
      return reinterpret_cast<uint64_t>(&value);
    };
    auto const res =
        mock_syscall_entrypoint(std::to_underlying(syscall), ptr(call.a),
                                ptr(call.b), ptr(call.divisor),
                                ptr(out.quotient_lo), ptr(out.quotient_hi),
                                ptr(out.remainder), 0);
    out.panic = res.panic;
    out.result_code = res.result_code;
    return out;
  }

  static std::pair<Status, uint128_t> sqrt(U256Bytes const &value)
  {
    uint128_t root = 0;
    auto const res =
        mock_syscall_entrypoint(std::to_underlying(SyscallNo::kU256Sqrt),
                                reinterpret_cast<uint64_t>(&value),
                                reinterpret_cast<uint64_t>(&root), 0, 0, 0, 0,
                                0);
    return {Status{res.panic, res.result_code}, root};
  }

  static std::pair<Status, SHA256Hash> hash_message()
  {
    SHA256Hash hash{};
    auto const res =
        mock_syscall_entrypoint(std::to_underlying(SyscallNo::kSHA256),
                                reinterpret_cast<uint64_t>(kMessage.data()),
                                kMessage.size(),
                                reinterpret_cast<uint64_t>(&hash), 0, 0, 0, 0);
    return {Status{res.panic, res.result_code}, hash};
  }

  Status verify(Ed25519Signature const &signature) const
  {
    auto const res = mock_syscall_entrypoint(
        std::to_underlying(SyscallNo::kVerifySignature),
        std::to_underlying(CryptographicScheme::Ed25519),
        reinterpret_cast<uint64_t>(&signature), sizeof(signature),
        reinterpret_cast<uint64_t>(&keys_.first), sizeof(keys_.first),
        reinterpret_cast<uint64_t>(kMessage.data()), kMessage.size());
    return {res.panic, res.result_code};
  }

  AllOutcomes run_all_calls() const
  {
    AllOutcomes out{};
    std::ranges::transform(kU128Calls, out.u128.begin(), [](auto const &call) {
      return mul_div_rem(SyscallNo::kU128MulDivRem, call);
    });
    std::ranges::transform(kU256Calls, out.u256.begin(), [](auto const &call) {
      return mul_div_rem(SyscallNo::kU256MulDivRem, call);
    });
    out.sqrt = sqrt(kMaxU256);
    out.sha256 = hash_message();
    out.valid_signature = verify(signature_);
    out.invalid_signature = verify(Ed25519Signature{});
    return out;
  }

  const std::pair<Ed25519PublicKey, Ed25519SecretKey> keys_ = ed25519_keygen();
  const Ed25519Signature signature_ =
      ed25519_sign(keys_.second, kMessage).value();
};

TEST_F(StatelessSyscallTest, MulDivRemNeedsNoTransaction)
{
  const auto none = std::to_underlying(HostFnErrorCode::NoneOrRecoverable);
  EXPECT_EQ(mul_div_rem(SyscallNo::kU128MulDivRem, kU128Calls[1]),
            (MulDivRemOutcome<uint128_t>{.panic = none,
                                         .result_code = 0,
                                         .quotient_lo = 17,
                                         .quotient_hi = 0,
                                         .remainder = 2}));
  EXPECT_EQ(mul_div_rem(SyscallNo::kU256MulDivRem, kU256Calls[1]),
            (MulDivRemOutcome<U256Bytes>{.panic = none,
                                         .result_code = 0,
                                         .quotient_lo = {17},
                                         .quotient_hi = {},
                                         .remainder = {2}}));
}

TEST_F(StatelessSyscallTest, SqrtAndCryptoNeedNoTransaction)
{
  const Status ok{.panic =
                      std::to_underlying(HostFnErrorCode::NoneOrRecoverable),
                  .result_code = std::to_underlying(
                      SyscallErrorCode::kSyscallErrorCodeNone)};
  const Status rejected{
      .panic = ok.panic,
      .result_code = std::to_underlying(
          SyscallErrorCode::kSyscallErrorCodeInvalidSyscallInput)};

  EXPECT_EQ(sqrt(kMaxU256), std::pair(ok, kMaxU128));
  EXPECT_EQ(hash_message(), std::pair(ok, sha256(kMessage)));
  EXPECT_EQ(verify(signature_), ok);
  EXPECT_EQ(verify(Ed25519Signature{}), rejected);
}

// A streaming hash lives in the frame that started it.
TEST_F(StatelessSyscallTest, StreamingSha256StillNeedsATransaction)
{
  auto res =
      mock_syscall_entrypoint(std::to_underlying(SyscallNo::kSHA256Update), 0,
                              reinterpret_cast<uint64_t>(kMessage.data()),
                              kMessage.size(), /*reset=*/1, 0, 0, 0);
  EXPECT_EQ(res.panic, std::to_underlying(HostFnErrorCode::Unrecoverable));
}

TEST_F(StatelessSyscallTest, MatchesInTransactionCallsAndOnlyThoseAreCharged)
{
  const auto outside = run_all_calls();

  auto *db = make_db();
  ASSERT_NE(db, nullptr);
  x23::Defer free_db_defer([db] { free_db(db); });
  auto *rc = make_runtime_context();
  ASSERT_NE(rc, nullptr);
  x23::Defer close_rc_defer([rc] { close_runtime_context(rc); });
  auto handler = make_mocked_handler(db, rc);
  ASSERT_EQ(handler.ffi_error_code, kTestFFIErrorCodeNone);
  ASSERT_EQ(open_frame(handler.syscall_handler,
                       Invocation{
                           .invoked_address = ContractAddress{0xA0},
                           .entrypoint = entrypoint_from_method_id(0x1111),
                           .gas_limit = 1'000'000,
                           .calldata = {},
                       }),
            kTestFFIErrorCodeNone);

  // An open frame whose context is not pushed is still outside.
  EXPECT_EQ(run_all_calls(), outside);

  ASSERT_EQ(push_context(handler.syscall_handler), kTestFFIErrorCodeNone);
  EXPECT_EQ(run_all_calls(), outside);
  ASSERT_EQ(pop_context(), kTestFFIErrorCodeNone);

  auto finish =
      finish_mock_invocation_frame(handler.syscall_handler,
                                   std::to_underlying(InvokeErrorCode::None));
  x23::Defer free_finish([&] {
    free_ffi_data_buffer(finish.serialized_output);
    free_ffi_data_buffer(finish.serialized_trace);
    free_ffi_data_buffer(finish.serialized_events);
  });
  ASSERT_EQ(finish.ffi_error_code, kTestFFIErrorCodeNone);
  // A zero divisor pays only for the crossing.
  const GasAmount mul_div_rem_gas =
      (kU128Calls.size() + kU256Calls.size()) * kSyscallBaseCost +
      (kU128Calls.size() - 1) * kU128MulDivRemCost +
      (kU256Calls.size() - 1) * kU256MulDivRemCost;
  const GasAmount sqrt_gas = kSyscallBaseCost + kU256SqrtCost;
  const GasAmount sha256_gas =
      kSyscallBaseCost + GasCost::sha256_hash(kMessage.size());
  const GasAmount verify_gas =
      kSyscallBaseCost + GasCost::verify_signature(kMessage.size());
  // One valid signature and one invalid.
  EXPECT_EQ(finish.gas_consumed,
            mul_div_rem_gas + sqrt_gas + sha256_gas + 2 * verify_gas);

  EXPECT_EQ(close_syscall_handler(handler.syscall_handler),
            kTestFFIErrorCodeNone);
}

TEST_F(StatelessSyscallTest, BadInputFaultsOutsideATransaction)
{
  uint128_t value = 1;
  const auto ptr = reinterpret_cast<uint64_t>(&value);
  // Every argument names the same memory, outputs included.
  auto res =
      mock_syscall_entrypoint(std::to_underlying(SyscallNo::kU128MulDivRem),
                              ptr, ptr, ptr, ptr, ptr, ptr, 0);
  EXPECT_EQ(res.panic, std::to_underlying(HostFnErrorCode::NoneOrRecoverable));
  EXPECT_EQ(res.result_code,
            std::to_underlying(SyscallErrorCode::kSyscallErrorCodeFault));
}

TEST_F(StatelessSyscallTest, StatefulSyscallStillNeedsATransaction)
{
  BlockHeight height{};
  auto res =
      mock_syscall_entrypoint(std::to_underlying(SyscallNo::kGetBlockHeight),
                              reinterpret_cast<uint64_t>(&height), 0, 0, 0, 0,
                              0, 0);
  EXPECT_EQ(res.panic, std::to_underlying(HostFnErrorCode::Unrecoverable));
}

} // namespace
} // namespace hogd
