#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>

#include "built_contracts/contract_loader.h"
#include "built_contracts/fibonacci_call.h"
#include "exec_result.hh"
#include "hogd/base/cpputil.h"
#include "hogd/base/network_config_params.h"
#include "hogd/base/types.h"
#include "hogd/hog_exec/precompiles/context.h"
#include "hogd/hog_exec/runtime/contract_trait_client.h"
#include "hogd/hog_exec/runtime/native_contract_test_framework.h"
#include "hogd/hog_exec/runtime/runtime.h"
#include "hogd/hog_exec/runtime/syscall_handler.h"
#include "transaction.hh"
#include "types.hh"

namespace hogd {

class CrossCallTests : public ::testing::Test,
                       public NativeContractTestFramework {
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

  // A handler for a transaction that calls Method of the caller contract with
  // the default gas limit.
  template<StringLiteral Method> SystemCallHandler make_handler(auto... args)
  {
    return make_new_system_call_handler(
        Transaction{.invocation =
                        fibonacci_caller_client_.make_invocation<Method>(
                            kDefaultMaxTxGas, args...),
                    .uniquifier = make_new_uniquifier()},
        *runtime_context_);
  }

  // Runs and commits that transaction.
  template<StringLiteral Method> void call_and_commit(auto... args)
  {
    auto handler = make_handler<Method>(args...);
    auto res = handler.root_invoke()();
    ASSERT_TRUE(res.is_root_success());
    auto commit_res = handler.try_commit_transaction()();
    ASSERT_EQ(commit_res, ExecResult::ExecResultOK);
  }

  void initialize_fibonacci_caller()
  {
    ASSERT_NO_FATAL_FAILURE(
        call_and_commit<u8"initialize">(fibonacci_contract_address_));
    advance_block();
  }
};

TEST_F(CrossCallTests, CrossCallNoGasLimit)
{
  initialize_fibonacci_caller();

  for (uint32_t n : {5, 20}) {
    ASSERT_NO_FATAL_FAILURE(call_and_commit<u8"call_fibonacci">(n, UINT64_MAX));
  }
}

TEST_F(CrossCallTests, LowGasCausesDeterministicRevert)
{
  initialize_fibonacci_caller();

  auto handler = make_handler<u8"call_fibonacci">(uint32_t{20}, uint64_t{1000});
  // inner call OOG => caller using the non-try client hits unreachable
  auto res = handler.root_invoke()();
  ASSERT_FALSE(res.is_root_success());
}

TEST_F(CrossCallTests, LowOverallGasPropagates)
{
  initialize_fibonacci_caller();

  {
    auto handler = make_new_system_call_handler(
        SignedTransaction{
            .tx = Transaction{.invocation =
                                  fibonacci_caller_client_
                                      .make_invocation<u8"call_fibonacci">(
                                          1000, uint32_t{20}, UINT64_MAX),
                              .uniquifier = make_new_uniquifier()}},
        *runtime_context_);
    auto res = handler.root_invoke()();
    ASSERT_FALSE(res.is_root_success());
    ASSERT_EQ(res.gas_consumed_, 1000);
  }
}

TEST_F(CrossCallTests, ExpectOutOfGas)
{
  initialize_fibonacci_caller();

  constexpr std::array<uint64_t, 2> kChildGasLimits{1000, 1010};
  std::array<GasAmount, 2> gas_consumed{};
  for (size_t i = 0; i < kChildGasLimits.size(); ++i) {
    auto handler =
        make_handler<u8"call_fibonacci_expect_out_of_gas">(uint32_t{20},
                                                           kChildGasLimits[i]);
    auto res = handler.root_invoke()();
    ASSERT_TRUE(res.is_root_success());
    auto commit_res = handler.try_commit_transaction()();
    ASSERT_EQ(commit_res, ExecResult::ExecResultOK);
    ASSERT_GE(res.gas_consumed_, kChildGasLimits[i]);
    gas_consumed[i] = res.gas_consumed_;
  }

  ASSERT_EQ(gas_consumed[1] - gas_consumed[0],
            kChildGasLimits[1] - kChildGasLimits[0]);
}

} // namespace hogd
