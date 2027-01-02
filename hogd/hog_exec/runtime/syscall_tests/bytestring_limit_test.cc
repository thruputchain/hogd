#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "ffi_enums.hh"
#include "hogd/base/network_config_params.h"
#include "hogd/base/types.h"
#include "hogd/genesis/genesis_configuration.h"
#include "hogd/hog_exec/common/status.h"
#include "hogd/hog_exec/components/contract_trait.h"
#include "hogd/hog_exec/precompiles/context.h"
#include "hogd/hog_exec/runtime/gas_cost_table.h"
#include "hogd/hog_exec/runtime/native_contract_test_framework.h"
#include "hogd/hog_exec/runtime/native_runtime.h"
#include "hogd/hog_exec/runtime/native_syscall_context.h"
#include "hogd/hog_exec/runtime/runtime.h"
#include "hogd/hog_exec/runtime/runtime_exports.h"
#include "hogd/hog_exec/runtime/syscall_entry_outer.h"
#include "hogd/hog_exec/runtime/syscall_handler.h"
#include "hogd/hog_exec/runtime/syscall_meta.h"
#include "hogd/hog_exec/runtime/test_util/wire_item.h"
#include "invoke_flag.hh"
#include "network_config.hh"
#include "rpc_types.hh"
#include "storage_item.hh"
#include "syscall.hh"
#include "syscall_error.hh"
#include "transaction.hh"
#include "types.hh"
#include "x23/async.h"

namespace hogd {
// NOLINTBEGIN(bugprone-exception-escape)

namespace {

// Small enough that the over-limit cases stay cheap, and far below
// kBytestringCeilingLen so the two bounds cannot be confused for each other.
constexpr uint32_t kMaxBytestringLen = 256;

// Stands in for an item admitted when a higher limit was in force. Over the
// configured limit, under the ceiling -- which is the only combination that
// distinguishes the write bound from the decode bound.
constexpr size_t kLegacyItemLen = 4 * kMaxBytestringLen;

constexpr std::string_view kKeyName = "bytestring";
constexpr StorageKeyContractData kKey =
    NativeContractTestFramework::make_storage_key(kKeyName);

} // namespace

// kConfigParamMaxBytestringLen bounds what a contract may write, and nothing
// else. These pin the asymmetry that makes the parameter safe to lower: a
// write over the limit is refused, while an item already larger than it stays
// readable, because a contract has no way to shrink state it can no longer
// rewrite.
class BytestringLimitTest : public ::testing::Test,
                            public NativeContractTestFramework {
protected:
  BytestringLimitTest()
    : NativeContractTestFramework(
          /*log=*/false, BlockExecutionMode::kBlockExecutionModeProposal,
          /*empty_genesis=*/true, /*genesis_cost_model=*/std::nullopt,
          genesis_network_config())
  {}

  void SetUp() override
  {
    setup_grant_storage_token(make_contract_address(0), 1'000'000'000);
  }

  // Puts an item larger than the configured limit at kKey and commits it.
  // write_item goes straight to the database, bypassing the syscall check the
  // same way an item admitted under a higher limit already would.
  Bytestring seed_over_limit_item(char byte)
  {
    auto value = make_bytestring(std::string(kLegacyItemLen, byte));
    write_item(make_contract_data_addrkey(make_contract_address(0), kKeyName),
               make_bytestring_item(value));
    advance_block();
    return value;
  }

  // Runs `probe` as contract 0's entrypoint 0. The probe reports through
  // ADD_FAILURE and by failing its own frame, so a successful root is the pass
  // condition.
  void run_probe(NativeContract::function_t probe)
  {
    auto contract_obj = make_native_contract(0);
    write_contract(contract_obj);
    write_deployment(make_contract_address(0), contract_obj);

    std::unordered_map<Runtime::MethodID, NativeContract::function_t> fns;
    fns.emplace(0, std::move(probe));
    std::unordered_map<int32_t, std::unique_ptr<NativeContract>> contract_map;
    contract_map.emplace(0, std::make_unique<NativeContract>(std::move(fns)));

    auto runtime_context =
        std::make_unique<NativeContext>(std::move(contract_map));
    auto handler = make_new_system_call_handler(
        Transaction{.invocation =
                        Invocation{.invoked_address = make_contract_address(0),
                                   .entrypoint = entrypoint_from_method_id(0),
                                   .gas_limit = kDefaultMaxTxGas,
                                   .calldata = {}},
                    .uniquifier = make_new_uniquifier()},
        *runtime_context);
    ASSERT_TRUE(handler.root_invoke()().result_);
  }

private:
  static NetworkConfig genesis_network_config()
  {
    NetworkConfig config = stock_network_config();
    NetworkConfigParams::set_param(config,
                                   ConfigParamID::kConfigParamMaxBytestringLen,
                                   kMaxBytestringLen);
    return config;
  }
};

// The limit is inclusive: the largest value a chain states is writable.
TEST_F(BytestringLimitTest, WriteAtConfiguredLimitIsAccepted)
{
  run_probe([](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
    auto value = make_bytestring(std::string(kMaxBytestringLen, 'a'));
    auto res = co_await ctx.syscall<SyscallNo::kBytestringSet>(
        kKey, std::as_bytes(std::span(value)));
    if (!res.has_value() ||
        res.value() != SyscallErrorCode::kSyscallErrorCodeNone) {
      ADD_FAILURE() << "a write at the configured limit must be accepted";
      co_return InvokeError{InvokeErrorCode::Deterministic};
    }
    co_return InvokeStatus<void>{};
  });
}

// One byte past the limit is refused as bad input rather than truncated or
// charged, and leaves no item behind.
TEST_F(BytestringLimitTest, WriteOverConfiguredLimitIsRejected)
{
  run_probe([](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
    auto value = make_bytestring(std::string(kMaxBytestringLen + 1, 'b'));
    auto res = co_await ctx.syscall<SyscallNo::kBytestringSet>(
        kKey, std::as_bytes(std::span(value)));
    if (!res.has_value()) {
      ADD_FAILURE() << "an over-limit write must be a syscall error, not a "
                       "system error";
      co_return InvokeError{InvokeErrorCode::Deterministic};
    }
    if (res.value() != SyscallErrorCode::kSyscallErrorCodeInvalidSyscallInput) {
      ADD_FAILURE() << "an over-limit write must be rejected as invalid input";
      co_return InvokeError{InvokeErrorCode::Deterministic};
    }

    // The rejection is a no-op: no item is left at the key to read.
    std::vector<uint8_t> buffer(kMaxBytestringLen);
    RuntimeMemoryLength written_len = 0;
    auto after = co_await ctx.syscall<SyscallNo::kBytestringGet>(
        kKey, std::as_writable_bytes(std::span(buffer)), written_len);
    if (!after.has_value() ||
        after.value() == SyscallErrorCode::kSyscallErrorCodeNone) {
      ADD_FAILURE() << "a rejected write must leave no item behind";
      co_return InvokeError{InvokeErrorCode::Deterministic};
    }
    co_return InvokeStatus<void>{};
  });
}

// An item already larger than the limit in force stays readable in full. This
// is what lets a chain lower the parameter without stranding state: the write
// bound is the configured limit, the decode bound is kBytestringCeilingLen.
TEST_F(BytestringLimitTest, ItemOverConfiguredLimitStaysReadable)
{
  auto seeded = seed_over_limit_item('c');

  run_probe([&seeded](
                NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
    std::vector<uint8_t> buffer(kLegacyItemLen);
    RuntimeMemoryLength written_len = 0;
    auto res = co_await ctx.syscall<SyscallNo::kBytestringGet>(
        kKey, std::as_writable_bytes(std::span(buffer)), written_len);
    if (!res.has_value() ||
        res.value() != SyscallErrorCode::kSyscallErrorCodeNone) {
      ADD_FAILURE() << "an item larger than the configured limit must still "
                       "be readable";
      co_return InvokeError{InvokeErrorCode::Deterministic};
    }
    if (written_len != kLegacyItemLen) {
      ADD_FAILURE() << "expected " << kLegacyItemLen << " bytes, got "
                    << written_len;
      co_return InvokeError{InvokeErrorCode::Deterministic};
    }
    if (!std::ranges::equal(buffer, seeded)) {
      ADD_FAILURE() << "the over-limit item must read back in full, not "
                       "truncated to the configured limit";
      co_return InvokeError{InvokeErrorCode::Deterministic};
    }
    co_return InvokeStatus<void>{};
  });
}

// A write the frame cannot pay for faults before the value is copied into
// storage, rather than after (#4674).
TEST_F(BytestringLimitTest, WriteChecksGasBeforeCopying)
{
  auto context = make_hog_exec_context();
  auto handler = make_new_system_call_handler(Transaction{}, *context);
  (void)handler.start_frame(Invocation{.invoked_address =
                                           make_contract_address(0),
                                       .entrypoint = {},
                                       .gas_limit = kDefaultMaxTxGas,
                                       .calldata = {}},
                            std::to_underlying(InvokeFlag::None),
                            ValidatedAuthTokens{});

  const GasAmount cost = kSyscallBaseCost +
                         GasCost::bytestring_set(kMaxBytestringLen) +
                         kCommitKeyCost;
  // Ascending, so only the last budget leaves an item behind.
  for (GasAmount budget : {kSyscallBaseCost + 1, cost - 1, cost, cost + 1}) {
    SCOPED_TRACE(::testing::Message() << "budget=" << budget);
    std::vector<std::byte> memory(sizeof(kKey) + kMaxBytestringLen,
                                  std::byte{0xab});
    std::memcpy(memory.data(), kKey.data(), sizeof(kKey));
    auto [result, charged] = wrap_outer<SyscallMeta<SyscallNo::kBytestringSet>>(
        handler, ExecutionContext{.memory = memory, .gas_remaining = budget},
        SyscallNo::kBytestringSet, 0, sizeof(kKey), kMaxBytestringLen, 0, 0, 0,
        0)();
    auto stored = handler.get_bytestring(kKey)();
    ASSERT_TRUE(stored.has_value());
    if (budget <= cost) {
      ASSERT_FALSE(result.has_value());
      EXPECT_EQ(result.error().code(), HostFnErrorCode::OutOfGas);
      EXPECT_EQ(charged, budget);
      EXPECT_FALSE(stored->result.has_value());
    }
    else {
      ASSERT_TRUE(result.has_value());
      EXPECT_EQ(*result, SyscallErrorCode::kSyscallErrorCodeNone);
      EXPECT_EQ(charged, cost);
      ASSERT_TRUE(stored->result.has_value());
      EXPECT_EQ(stored->result->size(), kMaxBytestringLen);
    }
  }
  EXPECT_TRUE(
      handler.finish_frame(InvokeStatus<void>{}, nullptr)().has_value());
}

// NOLINTEND(bugprone-exception-escape)
} // namespace hogd
