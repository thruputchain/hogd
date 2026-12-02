#include "hogd/hog_exec/runtime/syscall_inner.h"

#include <utility>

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

MaybeAsyncSyscallInnerResult
syscall_GetContractHash_inner(SystemCallHandler &syscall_handler,
                              const ContractAddress *optional_input_address,
                              SHA256Hash &output_contract_hash,
                              bool &output_deployed)
{
  // With an address, what an Invoke of it would run. Without one, what the
  // current frame runs, which differs only in a root frame running the
  // default wallet at an address with no deployment.
  auto status = optional_input_address
                    ? co_await syscall_handler.get_deployed_code_hash(
                          *optional_input_address)
                    : co_await syscall_handler.get_current_code_hash();
  if (!status) {
    co_return SyscallInnerResult{status.error().to_host_fn_error(),
                                 WrappedGasAmount{0}};
  }
  // All zeros when nothing is deployed. A native caller's output is its own
  // variable, not one staged at zero, so write it either way.
  output_contract_hash = status->value_or(SHA256Hash{});
  output_deployed = status->has_value();

  if (auto *trace_data =
          syscall_handler
              .get_syscall_trace_data<SyscallNo::kGetContractHash>()) {
    trace_data->outputs.emplace(SyscallGetContractHashOutputs());
    if (output_deployed) {
      trace_data->outputs->contract_hash = output_contract_hash;
    }
  }
  co_return SyscallInnerResult{SyscallErrorCode::kSyscallErrorCodeNone,
                               WrappedGasAmount{0}};
}

} // namespace hogd
