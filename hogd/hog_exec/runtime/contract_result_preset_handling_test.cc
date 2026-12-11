#include <gtest/gtest.h>

#include <array>
#include <memory>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>

#include "exec_result.hh"
#include "ffi_enums.hh"
#include "hogd/base/types.h"
#include "hogd/hog_exec/common/status.h"
#include "hogd/hog_exec/components/method_id.h"
#include "hogd/hog_exec/components/serialize_calldata.h"
#include "hogd/hog_exec/precompiles/native_contract_builder.h"
#include "hogd/hog_exec/runtime/contract_trait_client.h"
#include "hogd/hog_exec/runtime/native_contract_test_framework.h"
#include "hogd/hog_exec/runtime/native_runtime.h"
#include "hogd/hog_exec/runtime/native_syscall_context.h"
#include "hogd/hog_exec/runtime/runtime.h"
#include "transaction.hh"
#include "types.hh"
#include "x23/async.h"

namespace hogd {

namespace {

constexpr ContractAddress kTestContractAddr =
    NativeContractTestFramework::make_contract_address(0);
constexpr ContractAddress kCallerContractAddr =
    NativeContractTestFramework::make_contract_address(1);

struct TestContract {
  constexpr static std::u8string_view kTraitName = u8"TestContract";
  constexpr static std::u8string_view kVersion = u8"0.0.0";

  constexpr static auto kExportNames =
      std::array<std::u8string_view, 2>{u8"return_ok_void", u8"return_ok_int"};
  // sha256("TestContract::0.0.0::<name>")[:8], as the SDK derives them.
  constexpr static auto kEntrypoints =
      std::array<MethodID, 2>{0x5ebdd25e09569c41ULL, 0x570a2ac7d3490512ULL};
  constexpr static SerializationFormat kSerializationFormat =
      SerializationFormat::kTxs;

  using export_types = std::tuple<void (*)(), int32_t (*)()>;
};

using test_contract_client_t = ContractTraitClient<TestContract>;

// Second contract that calls the methods from TestContract
struct CallerContract {
  constexpr static std::u8string_view kTraitName = u8"CallerContract";
  constexpr static std::u8string_view kVersion = u8"0.0.0";

  constexpr static auto kExportNames =
      std::array<std::u8string_view, 2>{u8"call_return_ok_void",
                                        u8"call_return_ok_int"};
  // sha256("CallerContract::0.0.0::<name>")[:8], as the SDK derives them.
  constexpr static auto kEntrypoints =
      std::array<MethodID, 2>{0x4f917d97b0c7e3f3ULL, 0x34f4de19e2c7f42eULL};
  constexpr static SerializationFormat kSerializationFormat =
      SerializationFormat::kTxs;

  using export_types = std::tuple<void (*)(), void (*)()>;
};

using caller_contract_client_t = ContractTraitClient<CallerContract>;

std::unique_ptr<NativeContract>
make_test_contract()
{
  NativeContractBuilder builder;
  builder.add<TestContract, u8"return_ok_void">(
      []() -> x23::Async<InvokeStatus<void>> {
        co_return InvokeStatus<void>{};
      });
  builder.add<TestContract, u8"return_ok_int">(
      []() -> x23::Async<InvokeStatus<int32_t>> {
        co_return InvokeStatus<int32_t>{123};
      });
  return builder.build();
}

std::unique_ptr<NativeContract>
make_caller_contract()
{
  NativeContractBuilder builder;

  // Call return_ok_void method from TestContract
  builder.add<CallerContract, u8"call_return_ok_void">(
      [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
        test_contract_client_t client(kTestContractAddr);
        auto result =
            co_await client.template invoke_opt<u8"return_ok_void">(ctx);
        if (!result.has_value() || !result.value().has_value()) {
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }
        co_return InvokeStatus<void>{};
      });

  // Call return_ok_int method from TestContract
  builder.add<CallerContract, u8"call_return_ok_int">(
      [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
        test_contract_client_t client(kTestContractAddr);
        auto result =
            co_await client.template invoke_opt<u8"return_ok_int">(ctx);
        if (!result.has_value() || !result.value().has_value()) {
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }
        if (result.value().value() != 123) {
          ADD_FAILURE() << "Return value is not the expected value";
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }
        co_return InvokeStatus<void>{};
      });

  return builder.build();
}

} // namespace

// NOLINTNEXTLINE(misc-use-internal-linkage)
class ContractResultPresetHandlingTest : public ::testing::Test,
                                         public NativeContractTestFramework {
protected:
  constexpr static GasAmount kGasLimit = (2 * kContractLoadGas) + 10'000;

  void SetUp() override { initialize(); }

  static std::unique_ptr<RuntimeContext> make_context()
  {
    auto test_contract = make_test_contract();
    auto caller_contract = make_caller_contract();

    std::unordered_map<int32_t, std::unique_ptr<NativeContract>> contract_map;
    contract_map.emplace(0, std::move(test_contract));
    contract_map.emplace(1, std::move(caller_contract));

    return std::make_unique<NativeContext>(std::move(contract_map));
  }

  void initialize()
  {
    // Set up contract addresses

    // Create and deploy the test contract (the one with the result methods)
    auto test_contract_xdr = make_native_contract(0);
    write_contract(test_contract_xdr);
    write_deployment(kTestContractAddr, test_contract_xdr);

    // Create and deploy the caller contract (calls methods from test contract)
    auto caller_contract_xdr = make_native_contract(1);
    write_contract(caller_contract_xdr);
    write_deployment(kCallerContractAddr, caller_contract_xdr);

    // Grant storage tokens to both contracts
    setup_grant_storage_token(kTestContractAddr, 1'000'000'000);
    setup_grant_storage_token(kCallerContractAddr, 1'000'000'000);
    context_ = make_context();
  }

  caller_contract_client_t caller_contract_client_ =
      caller_contract_client_t(kCallerContractAddr);

  std::unique_ptr<RuntimeContext> context_;
};

TEST_F(ContractResultPresetHandlingTest, TestGetOkVoid)
{
  initialize();

  auto handler = make_new_system_call_handler(
      SignedTransaction{
          .tx =
              Transaction{.invocation =
                              caller_contract_client_.template make_invocation<
                                  u8"call_return_ok_void">(kGasLimit),
                          .uniquifier = make_new_uniquifier()}},
      *context_);

  auto res = handler.root_invoke()();
  ASSERT_TRUE(res.is_root_success());
  auto commit_res = handler.try_commit_transaction()();
  ASSERT_EQ(commit_res, ExecResult::ExecResultOK);
}

TEST_F(ContractResultPresetHandlingTest, TestGetOkInt)
{
  initialize();

  auto handler = make_new_system_call_handler(
      SignedTransaction{
          .tx =
              Transaction{.invocation =
                              caller_contract_client_.template make_invocation<
                                  u8"call_return_ok_int">(kGasLimit),
                          .uniquifier = make_new_uniquifier()}},
      *context_);

  auto res = handler.root_invoke()();
  ASSERT_TRUE(res.is_root_success());
  auto commit_res = handler.try_commit_transaction()();
  ASSERT_EQ(commit_res, ExecResult::ExecResultOK);
}

} // namespace hogd
