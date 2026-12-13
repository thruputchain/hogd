#include "hogd/hog_exec/runtime/syscall_inner.h"

#include "hogd/base/maybe_async.h"
#include "hogd/hog_exec/common/status.h"
#include "hogd/hog_exec/runtime/syscall_handler.h"
#include "hogd/hog_exec/runtime/syscall_types.h"
#include "syscall.hh"
#include "syscall_error.hh"
#include "transaction_trace.hh"
#include "types.hh"

namespace hogd {

SyscallInnerResult
syscall_GetDeployAddress_inner(
    SystemCallHandler &syscall_handler,
    const ContractAddress *optional_input_caller_address,
    const SHA256Hash &input_nonce, const SHA256Hash &input_contract_hash,
    ContractAddress &output_to_be_deployed)
{
  if (optional_input_caller_address) {
    output_to_be_deployed = SystemCallHandler::static_get_deploy_address(
        *optional_input_caller_address, input_nonce, input_contract_hash);
  }
  else {
    output_to_be_deployed = SystemCallHandler::static_get_deploy_address(
        syscall_handler.get_current_address(), input_nonce,
        input_contract_hash);
  }

  if (auto *trace_data =
          syscall_handler
              .get_syscall_trace_data<SyscallNo::kGetDeployAddress>()) {
    trace_data->outputs.emplace(SyscallGetDeployAddressOutputs{
        .to_be_deployed = output_to_be_deployed});
  }
  return {SyscallErrorCode::kSyscallErrorCodeNone, WrappedGasAmount{0}};
}

MaybeAsyncSyscallInnerResult
syscall_DeployContract_inner(SystemCallHandler &syscall_handler,
                             const SHA256Hash &input_nonce,
                             const SHA256Hash &input_contract_hash,
                             ContractAddress &output_deployed_address)
{
  auto status = co_await syscall_handler.deploy_contract(input_nonce,
                                                         input_contract_hash);
  if (!status) {
    co_return SyscallInnerResult{status.error().to_host_fn_error(),
                                 WrappedGasAmount{0}};
  }
  auto &deploy_status = *status;
  if (!deploy_status) {
    co_return SyscallInnerResult{deploy_status.error().code(),
                                 WrappedGasAmount{0}};
  }
  output_deployed_address = *deploy_status;

  if (auto *trace_data =
          syscall_handler
              .get_syscall_trace_data<SyscallNo::kDeployContract>()) {
    trace_data->outputs.emplace(SyscallDeployContractOutputs{
        .deployed_address = output_deployed_address});
  }

  co_return SyscallInnerResult{SyscallErrorCode::kSyscallErrorCodeNone,
                               WrappedGasAmount{0}};
}

namespace {

SyscallInnerResult
contract_hash_result(SystemCallHandler &syscall_handler,
                     SHA256Hash &output_contract_hash,
                     SystemStatus<SyscallStatus<SHA256Hash>> const &status)
{
  if (!status) {
    return SyscallInnerResult{status.error().to_host_fn_error(),
                              WrappedGasAmount{0}};
  }
  auto const &hash_status = *status;
  if (!hash_status) {
    return SyscallInnerResult{hash_status.error().code(), WrappedGasAmount{0}};
  }
  output_contract_hash = *hash_status;

  if (auto *trace_data =
          syscall_handler
              .get_syscall_trace_data<SyscallNo::kGetContractHash>()) {
    trace_data->outputs.emplace(
        SyscallGetContractHashOutputs{.contract_hash = output_contract_hash});
  }
  return SyscallInnerResult{SyscallErrorCode::kSyscallErrorCodeNone,
                            WrappedGasAmount{0}};
}

} // namespace

// get_contract_hash() answers without a coroutine frame unless the deployment
// cache misses. The output lives in the wrapper's argument tuple, which
// outlives the returned awaitable.
MaybeAsyncSyscallInnerResult
syscall_GetContractHash_inner(SystemCallHandler &syscall_handler,
                              const ContractAddress *optional_input_address,
                              SHA256Hash &output_contract_hash)
{
  return map_maybe_async(syscall_handler.get_contract_hash(
                             optional_input_address),
                         [&syscall_handler, &output_contract_hash](
                             SystemStatus<SyscallStatus<SHA256Hash>> status) {
                           return contract_hash_result(syscall_handler,
                                                       output_contract_hash,
                                                       status);
                         });
}

} // namespace hogd
