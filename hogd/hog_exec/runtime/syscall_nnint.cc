#include "hogd/hog_exec/runtime/syscall_inner.h"

#include <cassert>
#include <optional>
#include <utility>

#include "hogd/base/maybe_async.h"
#include "hogd/base/types.h"
#include "hogd/base/xdr_util.h"
#include "hogd/hog_exec/common/status.h"
#include "hogd/hog_exec/runtime/gas_cost_table.h"
#include "hogd/hog_exec/runtime/syscall_handler.h"
#include "hogd/hog_exec/runtime/syscall_types.h"
#include "syscall.hh"
#include "syscall_error.hh"
#include "transaction_trace.hh"
#include "types.hh"

namespace hogd {

namespace {

SyscallInnerResult
nonnegative_int_get_result(
    SystemCallHandler &syscall_handler, bool input_force_load_from_snapshot,
    int128_t &output_current_set, bool &output_current_set_opt,
    int128_t &output_current_add,
    SystemStatus<
        StorageRead<std::pair<std::optional<int128_t>, int128_t>>> const
        &status)
{
  if (!status) {
    return SyscallInnerResult{status.error().to_host_fn_error(),
                              WrappedGasAmount{0}};
  }
  // Both syscall-visible exits pay the access: the frame walk and item lookup
  // happen before the read can tell whether the key exists or holds the right
  // type, so a miss is not cheaper work than a hit. The load is billed here
  // too -- the key is marked loaded either way, so nothing later recovers the
  // charge and a caller could otherwise probe cold storage for the base cost.
  auto const &[result, load_gas] = *status;
  if (!result.has_value()) {
    return SyscallInnerResult{result.error().code(),
                              WrappedGasAmount{kStorageAccessCost + load_gas}};
  }
  if (result->first.has_value()) {
    output_current_set = *(result->first);
    output_current_set_opt = true;
  }
  else {
    output_current_set_opt = false;
  }
  output_current_add = result->second;

  // If we load from the snapshot, we must have a set value.
  assert(!input_force_load_from_snapshot || output_current_set_opt);

  if (auto *trace_data =
          syscall_handler
              .get_syscall_trace_data<SyscallNo::kNonnegativeIntGet>()) {
    trace_data->outputs.emplace(SyscallNonnegativeIntGetOutputs());
    if (output_current_set_opt) {
      trace_data->outputs->current_set = to_xdr(output_current_set);
    }
    trace_data->outputs->current_add = to_xdr(output_current_add);
  }
  return SyscallInnerResult{SyscallErrorCode::kSyscallErrorCodeNone,
                            WrappedGasAmount{kStorageAccessCost + load_gas}};
}

} // namespace

// get_nnint() answers without a coroutine frame when the item is in the frame
// stack or the snapshot cache; only a cache miss hands off to one. The outputs
// live in the wrapper's argument tuple, which outlives the returned awaitable.
MaybeAsyncSyscallInnerResult
syscall_NonnegativeIntGet_inner(SystemCallHandler &syscall_handler,
                                const StorageKeyContractData &input_key,
                                bool input_force_load_from_snapshot,
                                int128_t &output_current_set,
                                bool &output_current_set_opt,
                                int128_t &output_current_add)
{
  return map_maybe_async(
      syscall_handler.get_nnint(input_key, input_force_load_from_snapshot),
      [&syscall_handler, input_force_load_from_snapshot, &output_current_set,
       &output_current_set_opt, &output_current_add](
          SystemStatus<
              StorageRead<std::pair<std::optional<int128_t>, int128_t>>>
              status) {
        return nonnegative_int_get_result(syscall_handler,
                                          input_force_load_from_snapshot,
                                          output_current_set,
                                          output_current_set_opt,
                                          output_current_add, status);
      });
}

SyscallInnerResult
syscall_NonnegativeIntSetAdd_inner(SystemCallHandler &syscall_handler,
                                   const StorageKeyContractData &input_key,
                                   const int128_t *optional_input_set_value,
                                   const int128_t &input_add_value)
{
  std::optional<int128_t> set_value = std::nullopt;
  if (optional_input_set_value) {
    set_value = *optional_input_set_value;
  }
  auto status =
      syscall_handler.set_nnint(input_key, set_value, input_add_value);
  if (!status.has_value()) {
    // Rejected writes pay the access too, as in the get above.
    return SyscallInnerResult{status.error().code(),
                              WrappedGasAmount{kStorageAccessCost}};
  }

  return SyscallInnerResult{SyscallErrorCode::kSyscallErrorCodeNone,
                            WrappedGasAmount{kStorageAccessCost}};
}

} // namespace hogd
