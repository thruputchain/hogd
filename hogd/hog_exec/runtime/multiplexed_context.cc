#include "hogd/hog_exec/runtime/multiplexed_context.h"
#include "hogd/base/network_config_params.h"
#include "hogd/hog_exec/runtime/item/deployed_contract.h"

#include <memory>
#include <optional>
#include <unordered_map>
#include <utility>

#include "contract.hh"
#include "db_conflict.hh"
#include "ffi_enums.hh"
#include "hogd/base/log.h"
#include "hogd/hog_exec/common/status.h"
#include "hogd/hog_exec/runtime/runtime.h"
#include "x23/async.h"

namespace hogd {

MultiplexedContext::MultiplexedContext(
    std::unordered_map<ContractType, std::pair<RuntimeContext const *, bool>>
        contexts)
  : contexts_(std::move(contexts))
{}

x23::Async<SystemStatus<std::unique_ptr<Runtime>>>
MultiplexedContext::make_new_runtime(DeployedContract const &deployed_contract,
                                     SystemCallHandler *syscall_handler) const
{
  auto it = contexts_.find(deployed_contract.hash.contract_type);
  if (it == contexts_.end()) {
    // verify_contract rejects unregistered types before deployment, so a
    // deployed contract with one is an internal inconsistency, not a
    // contract fault.
    error("Unrecoverable: no runtime context registered for contract type {}",
          deployed_contract.hash.contract_type);
    return x23::async_return(SystemStatus<std::unique_ptr<Runtime>>{
        SystemError{SystemErrorCode::Unrecoverable}});
  }
  // Not a coroutine: hand back the registered context's Async rather than
  // await it in a frame of our own, one per contract invocation.
  return it->second.first->make_new_runtime(deployed_contract, syscall_handler);
}

InvokeErrorCode
MultiplexedContext::verify_contract(
    Contract const &contract, NetworkConfigParams const &params,
    PreparedContract &out, std::optional<ContractRejectCode> &rejection) const
{
  auto it = contexts_.find(contract.contract_type());
  if (it == contexts_.end()) {
    rejection = ContractRejectCode::ContractRejectNotDeployable;
    return InvokeErrorCode::Deterministic;
  }
  return it->second.first->verify_contract(contract, params, out, rejection);
}
} // namespace hogd
