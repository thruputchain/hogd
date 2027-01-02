#pragma once

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <unordered_map>
#include <utility>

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

// Runs native contracts that call one another, each with one method.
class NativeContractsTest : public ::testing::Test,
                            public NativeContractTestFramework {
protected:
  // Deploys a contract for each body, the i-th at make_contract_address(i).
  void deploy(auto... bodies)
  {
    std::unordered_map<int32_t, std::unique_ptr<NativeContract>> contracts;
    int32_t id = 0;
    (
        [&] {
          std::unordered_map<Runtime::MethodID, NativeContract::function_t> fns;
          fns.emplace(0, std::move(bodies));
          contracts.emplace(id,
                            std::make_unique<NativeContract>(std::move(fns)));

          auto contract = make_native_contract(id);
          auto address = make_contract_address(id);
          write_contract(contract);
          write_deployment(address, contract);
          // Large enough that no test here runs out.
          setup_grant_storage_token(address, 1'000'000'000);
          ++id;
        }(),
        ...);
    context_ = std::make_unique<NativeContext>(std::move(contracts));
  }

  // A handler for a transaction that invokes the contract at `address`.
  SystemCallHandler make_handler(ContractAddress const &address)
  {
    return make_new_system_call_handler(
        Transaction{.invocation =
                        Invocation{.invoked_address = address,
                                   .entrypoint = entrypoint_from_method_id(0),
                                   .gas_limit = kDefaultMaxTxGas,
                                   .calldata = {}},
                    .uniquifier = make_new_uniquifier()},
        *context_);
  }

private:
  std::unique_ptr<NativeContext> context_;
};

} // namespace hogd
