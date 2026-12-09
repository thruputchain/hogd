#include "hogd/hog_exec/runtime/syscall_inner.h"

#include <utility>

#include "ffi_enums.hh"
#include "hogd/hog_exec/common/status.h"
#include "hogd/hog_exec/runtime/syscall_handler.h"
#include "hogd/hog_exec/runtime/syscall_types.h"
#include "syscall.hh"
#include "syscall_error.hh"
#include "transaction_trace.hh"
#include "types.hh"

namespace hogd {

std::pair<HostFnStatus<SyscallErrorCode>, WrappedGasAmount>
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
                             WrappedGasAmount remaining_gas,
                             const SHA256Hash &input_nonce,
                             const SHA256Hash &input_contract_hash,
                             ContractAddress &output_deployed_address)
{
  auto [status, load_gas] =
      co_await syscall_handler.deploy_contract(input_nonce, input_contract_hash,
                                               remaining_gas.get());
  if (!status) {
    co_return SyscallInnerResult{status.error().to_host_fn_error(),
                                 WrappedGasAmount{0}};
  }
  if (load_gas >= remaining_gas.get()) {
    // A load it could not pay for was not made.
    co_return SyscallInnerResult{HostFnError{HostFnErrorCode::OutOfGas},
                                 remaining_gas};
  }
  auto &deploy_status = *status;
  if (!deploy_status) {
    co_return SyscallInnerResult{deploy_status.error().code(),
                                 WrappedGasAmount{load_gas}};
  }
  output_deployed_address = *deploy_status;

  if (auto *trace_data =
          syscall_handler
              .get_syscall_trace_data<SyscallNo::kDeployContract>()) {
    trace_data->outputs.emplace(SyscallDeployContractOutputs{
        .deployed_address = output_deployed_address});
  }

  co_return SyscallInnerResult{SyscallErrorCode::kSyscallErrorCodeNone,
                               WrappedGasAmount{load_gas}};
}

MaybeAsyncSyscallInnerResult
syscall_GetContractHash_inner(SystemCallHandler &syscall_handler,
                              WrappedGasAmount remaining_gas,
                              const ContractAddress *optional_input_address,
                              SHA256Hash &output_contract_hash)
{
  auto [status, load_gas] =
      co_await syscall_handler.get_contract_hash(optional_input_address,
                                                 remaining_gas.get());
  if (!status) {
    co_return SyscallInnerResult{status.error().to_host_fn_error(),
                                 WrappedGasAmount{0}};
  }
  if (load_gas >= remaining_gas.get()) {
    // A load it could not pay for was not made.
    co_return SyscallInnerResult{HostFnError{HostFnErrorCode::OutOfGas},
                                 remaining_gas};
  }
  auto &hash_status = *status;
  if (!hash_status) {
    co_return SyscallInnerResult{hash_status.error().code(),
                                 WrappedGasAmount{load_gas}};
  }
  output_contract_hash = *hash_status;

  if (auto *trace_data =
          syscall_handler
              .get_syscall_trace_data<SyscallNo::kGetContractHash>()) {
    trace_data->outputs.emplace(
        SyscallGetContractHashOutputs{.contract_hash = output_contract_hash});
  }
  co_return SyscallInnerResult{SyscallErrorCode::kSyscallErrorCodeNone,
                               WrappedGasAmount{load_gas}};
}

} // namespace hogd
