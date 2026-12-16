#include "hogd/hog_exec/runtime/runtime.h"
#include "hogd/base/network_config_params.h"

#include <exception>
#include <optional>

#include "contract.hh"
#include "db_conflict.hh"
#include "ffi_enums.hh"
#include "hogd/base/log.h"
#include "hogd/base/types.h"
#include "hogd/hog_exec/common/status.h"
#include "hogd/hog_exec/runtime/prepared_contract.h"
#include "x23/async.h"
#include "x23/format.h"

namespace hogd {

InvokeErrorCode
RuntimeContext::verify_contract(Contract const &contract,
                                NetworkConfigParams const &params) const
{
  PreparedContract discarded;
  std::optional<ContractRejectCode> rejection;
  return verify_contract(contract, params, discarded, rejection);
}

x23::Async<InvokeResult>
Runtime::invoke(MethodID method_id, uint64_t gas_limit)
{

  // This runs on the child-Invoke path inside the noexcept syscall body. A
  // logger allocation/sink failure (typically std::bad_alloc out of memory)
  // must not throw across the noexcept boundary and terminate the process;
  // treat it as an unrecoverable invocation failure instead (issues #2713,
  // #2718).
  try {
    trace("Invoking method {} with gas limit {}", method_id, gas_limit);
  } catch (std::exception const &e) {
    report_dropped_log(e.what());
    co_return InvokeResult{.result_ =
                               InvokeError{InvokeErrorCode::Unrecoverable},
                           .gas_consumed_ = 0};
  } catch (...) {
    report_dropped_log("unknown exception");
    co_return InvokeResult{.result_ =
                               InvokeError{InvokeErrorCode::Unrecoverable},
                           .gas_consumed_ = 0};
  }
  auto [res, gas_consumed] = co_await invoke_internal(method_id, gas_limit);
  try {
    trace("Invoke result: {}, gas consumed: {}",
          res.has_value() ? "success" : x23::show(res.error().code()),
          gas_consumed);
  } catch (std::exception const &e) {
    report_dropped_log(e.what());
    co_return InvokeResult{.result_ =
                               InvokeError{InvokeErrorCode::Unrecoverable},
                           .gas_consumed_ = gas_consumed};
  } catch (...) {
    report_dropped_log("unknown exception");
    co_return InvokeResult{.result_ =
                               InvokeError{InvokeErrorCode::Unrecoverable},
                           .gas_consumed_ = gas_consumed};
  }

  // Interpreters that perform metering on a basic block level, instead of
  // instruction by instruction, might not actually charge for the last block.
  // (The gas-charge operation is generally placed at the top of a basic
  // block, as the RV32 threaded interpreter does.) We hide this detail by
  // charging for the entire gas limit, if we reach an OutOfGas error.
  //
  // This makes the behavior of the guest runtime consistent with the behavior
  // of consume_gas (rv32 Machine, NativeSyscallContext), which drains the
  // remaining gas when a charge does not fit.
  if (!res.has_value() && res.error().code() == InvokeErrorCode::OutOfGas) {
    gas_consumed = gas_limit;
  }

  CHECK(gas_consumed <= gas_limit);

  co_return InvokeResult{.result_ = res, .gas_consumed_ = gas_consumed};
}

Runtime::Runtime(SystemCallHandler *syscall_handler)
  : syscall_handler_(syscall_handler)
{}

} // namespace hogd
