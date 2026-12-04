#include <gtest/gtest.h>

#include <cstdint>
#include <memory>

#include "built_contracts/contract_loader.h"
#include "built_contracts/fibonacci_call.h"
#include "exec_result.hh"
#include "hogd/base/network_config_params.h"
#include "hogd/base/types.h"
#include "hogd/hog_exec/precompiles/context.h"
#include "hogd/hog_exec/runtime/contract_trait_client.h"
#include "hogd/hog_exec/runtime/gas_cost_table.h"
#include "hogd/hog_exec/runtime/native_contract_test_framework.h"
#include "hogd/hog_exec/runtime/runtime.h"
#include "rpc_types.hh"
#include "syscall.hh"
#include "transaction.hh"
#include "transaction_trace.hh"
#include "types.hh"

namespace hogd {

class CrossCallTests : public ::testing::Test,
                       public NativeContractTestFramework {
public:
  CrossCallTests()
    : NativeContractTestFramework(
          false, BlockExecutionMode::kBlockExecutionModeProposal)
  {}

protected:
  void SetUp() override
  {
    auto fibonacci_contract = hogd::load_rv32_contract("fibonacci.rv32a");
    auto fibonacci_caller_contract =
        hogd::load_rv32_contract("fibonacci_call.rv32a");

    write_contract(fibonacci_contract);
    write_contract(fibonacci_caller_contract);
    write_deployment(fibonacci_contract_address_, fibonacci_contract);
    write_deployment(fibonacci_caller_contract_address_,
                     fibonacci_caller_contract);

    setup_grant_storage_token(fibonacci_contract_address_, 1'000'000'000);
    setup_grant_storage_token(fibonacci_caller_contract_address_,
                              1'000'000'000);
  }

  const ContractAddress fibonacci_contract_address_ = make_contract_address(0);
  const ContractAddress fibonacci_caller_contract_address_ =
      make_contract_address(1);

  ContractTraitClient<fibonacci_call::FibonacciCaller>
      fibonacci_caller_client_ =
          ContractTraitClient<fibonacci_call::FibonacciCaller>(
              fibonacci_caller_contract_address_);

  std::unique_ptr<RuntimeContext> runtime_context_ = make_hog_exec_context();

  void initialize_fibonacci_caller()
  {
    auto handler = make_new_system_call_handler(
        SignedTransaction{
            .tx =
                Transaction{.invocation = fibonacci_caller_client_
                                              .make_invocation<u8"initialize">(
                                                  kDefaultMaxTxGas,
                                                  fibonacci_contract_address_),
                            .uniquifier = make_new_uniquifier()}},
        *runtime_context_);
    auto res = handler.root_invoke()();
    ASSERT_TRUE(res.is_root_success());
    auto commit_res = handler.try_commit_transaction()();
    ASSERT_EQ(commit_res, ExecResult::ExecResultOK);

    advance_block();
  }
};

TEST_F(CrossCallTests, CrossCallNoGasLimit)
{

  initialize_fibonacci_caller();

  {
    auto handler = make_new_system_call_handler(
        SignedTransaction{
            .tx = Transaction{.invocation =
                                  fibonacci_caller_client_
                                      .make_invocation<u8"call_fibonacci">(
                                          kDefaultMaxTxGas, uint32_t{5},
                                          UINT64_MAX),
                              .uniquifier = make_new_uniquifier()}},
        *runtime_context_);
    auto res = handler.root_invoke()();
    ASSERT_TRUE(res.is_root_success());
    auto commit_res = handler.try_commit_transaction()();
    ASSERT_EQ(commit_res, ExecResult::ExecResultOK);
  }

  {
    // try again with larger number
    auto handler = make_new_system_call_handler(
        SignedTransaction{
            .tx = Transaction{.invocation =
                                  fibonacci_caller_client_
                                      .make_invocation<u8"call_fibonacci">(
                                          kDefaultMaxTxGas, uint32_t{20},
                                          UINT64_MAX),
                              .uniquifier = make_new_uniquifier()}},
        *runtime_context_);
    auto res = handler.root_invoke()();
    ASSERT_TRUE(res.is_root_success());
    auto commit_res = handler.try_commit_transaction()();
    ASSERT_EQ(commit_res, ExecResult::ExecResultOK);
  }
}

TEST_F(CrossCallTests, LowGasCausesDeterministicRevert)
{
  initialize_fibonacci_caller();

  {
    auto handler = make_new_system_call_handler(
        SignedTransaction{
            .tx = Transaction{.invocation =
                                  fibonacci_caller_client_
                                      .make_invocation<u8"call_fibonacci">(
                                          kDefaultMaxTxGas, uint32_t{20},
                                          uint64_t{1000}),
                              .uniquifier = make_new_uniquifier()}},
        *runtime_context_);
    auto res = handler.root_invoke()();
    // inner call OOG => caller using the non-try client hits unreachable
    ASSERT_FALSE(res.is_root_success());
  }
}

TEST_F(CrossCallTests, LowOverallGasPropagates)
{
  initialize_fibonacci_caller();

  // Enough to load both contracts and for the caller to reach its cross-call
  // (under 40'000, mostly the cold read of the fibonacci address), leaving
  // the child a few thousand of the UINT64_MAX it asks for: too little for
  // fibonacci(20).
  constexpr GasAmount kGasLimit = (2 * kContractLoadGas) + 40'000 + 1000;
  {
    auto handler = make_new_system_call_handler(
        SignedTransaction{
            .tx = Transaction{.invocation =
                                  fibonacci_caller_client_
                                      .make_invocation<u8"call_fibonacci">(
                                          kGasLimit, uint32_t{20}, UINT64_MAX),
                              .uniquifier = make_new_uniquifier()}},
        *runtime_context_);
    handler.enable_tracing();
    auto res = handler.root_invoke()();
    ASSERT_FALSE(res.is_root_success());
    ASSERT_EQ(res.gas_consumed_, kGasLimit);

    // The child ran on what the caller had left, not the UINT64_MAX it asked
    // for, and ran out.
    auto const *trace = handler.get_trace();
    ASSERT_NE(trace, nullptr);
    SyscallTrace const *invoke = nullptr;
    for (auto const &sc : trace->system_calls) {
      if (sc.body.syscall_number() == SyscallNo::kInvoke) {
        invoke = &sc;
      }
    }
    ASSERT_NE(invoke, nullptr);
    ASSERT_NE(invoke->body.invoke().outputs, nullptr);
    ASSERT_NE(invoke->body.invoke().outputs->child_trace, nullptr);
    auto const &child = *invoke->body.invoke().outputs->child_trace;
    EXPECT_EQ(child.invocation.gas_limit, invoke->gas_remaining_at_start -
                                              kSyscallBaseCost -
                                              kContractLoadGas);
    EXPECT_EQ(child.status.status_code(), InvocationFrameStatusCode::Fault);
  }
}

TEST_F(CrossCallTests, ExpectOutOfGas)
{
  initialize_fibonacci_caller();

  uint64_t gas_consumed_1 = 0, gas_consumed_2 = 0;

  {
    auto handler = make_new_system_call_handler(
        SignedTransaction{
            .tx = Transaction{.invocation =
                                  fibonacci_caller_client_.make_invocation<
                                      u8"call_fibonacci_expect_out_of_gas">(
                                      kDefaultMaxTxGas, uint32_t{20},
                                      uint64_t{1000}),
                              .uniquifier = make_new_uniquifier()}},
        *runtime_context_);
    auto res = handler.root_invoke()();
    ASSERT_TRUE(res.is_root_success());
    auto commit_res = handler.try_commit_transaction()();
    ASSERT_EQ(commit_res, ExecResult::ExecResultOK);
    ASSERT_GE(res.gas_consumed_, 1000);
    gas_consumed_1 = res.gas_consumed_;
  }

  {
    auto handler = make_new_system_call_handler(
        SignedTransaction{
            .tx = Transaction{.invocation =
                                  fibonacci_caller_client_.make_invocation<
                                      u8"call_fibonacci_expect_out_of_gas">(
                                      kDefaultMaxTxGas, uint32_t{20},
                                      uint64_t{1010}),
                              .uniquifier = make_new_uniquifier()}},
        *runtime_context_);
    auto res = handler.root_invoke()();
    ASSERT_TRUE(res.is_root_success());
    auto commit_res = handler.try_commit_transaction()();
    ASSERT_EQ(commit_res, ExecResult::ExecResultOK);
    ASSERT_GE(res.gas_consumed_, 1010);
    gas_consumed_2 = res.gas_consumed_;
  }

  ASSERT_EQ(gas_consumed_1 + 10, gas_consumed_2);
}

} // namespace hogd
