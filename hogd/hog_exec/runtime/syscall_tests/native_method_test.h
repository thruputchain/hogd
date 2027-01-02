#pragma once

#include <gtest/gtest.h>

#include <memory>
#include <unordered_map>
#include <utility>

#include "exec_result.hh"
#include "hogd/base/network_config_params.h"
#include "hogd/base/types.h"
#include "hogd/hog_exec/components/contract_trait.h"
#include "hogd/hog_exec/runtime/native_contract_test_framework.h"
#include "hogd/hog_exec/runtime/native_runtime.h"
#include "hogd/hog_exec/runtime/runtime.h"
#include "hogd/hog_exec/runtime/syscall_handler.h"
#include "transaction.hh"
#include "types.hh"

namespace hogd {

// Runs the methods of one native contract, deployed at kContractAddress.
class NativeMethodTest : public ::testing::Test,
                         public NativeContractTestFramework {
protected:
  using Methods =
      std::unordered_map<Runtime::MethodID, NativeContract::function_t>;

  static constexpr ContractAddress kContractAddress = make_contract_address(0);

  void deploy(Methods methods)
  {
    std::unordered_map<int32_t, std::unique_ptr<NativeContract>> contracts;
    contracts.emplace(0, std::make_unique<NativeContract>(std::move(methods)));
    context_ = std::make_unique<NativeContext>(std::move(contracts));

    auto contract = make_native_contract(0);
    write_contract(contract);
    write_deployment(kContractAddress, contract);
    // Large enough that no test here runs out.
    setup_grant_storage_token(kContractAddress, 1'000'000'000);
  }

  // A handler for a transaction that invokes [method] of the deployed contract.
  SystemCallHandler make_handler(Runtime::MethodID method)
  {
    return make_new_system_call_handler(
        Transaction{.invocation =
                        Invocation{.invoked_address = kContractAddress,
                                   .entrypoint =
                                       entrypoint_from_method_id(method),
                                   .gas_limit = kDefaultMaxTxGas,
                                   .calldata = {}},
                    .uniquifier = make_new_uniquifier()},
        *context_);
  }

  // Deploys a contract with this one method, then runs and commits it.
  void run(NativeContract::function_t method)
  {
    Methods methods;
    methods.emplace(0, std::move(method));
    deploy(std::move(methods));
    auto handler = make_handler(0);
    ASSERT_TRUE(handler.root_invoke()().is_root_success());
    ASSERT_EQ(handler.try_commit_transaction()(), ExecResult::ExecResultOK);
  }

private:
  std::unique_ptr<NativeContext> context_;
};

} // namespace hogd
