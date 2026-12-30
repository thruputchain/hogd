#include "hogd/hog_exec/runtime/native_syscall_context.h"

#include "hogd/base/types.h"
#include "hogd/hog_exec/common/status.h"
#include "hogd/hog_exec/runtime/gas_cost_table.h"
#include "hogd/hog_exec/runtime/item/frame_item_key.h"
#include "hogd/hog_exec/runtime/runtime_exports.h"
#include "hogd/hog_exec/runtime/syscall_handler.h"
#include "syscall_error.hh"
#include "types.hh"
#include "x23/async.h"

#include <tuple>
#include <utility>

namespace hogd {

x23::MaybeAsync<SystemStatus<SyscallStatus<int128_t>>>
NativeSyscallContext::native_token_balance(ContractAddress const &address)
{
  using BalanceStatus = SystemStatus<SyscallStatus<int128_t>>;

  // Refuse the read unless the frame can pay its full cost, so an underfunded
  // child cannot force unpriced first-touch database work across fresh
  // addresses.
  const FrameItemKey item_key = FrameItemKey::native_token_balance(address);
  const GasAmount charge =
      kStorageAccessCost +
      handler_.peek_native_token_balance_load_gas(item_key);
  if (charge > gas_remaining()) {
    // Saturate the meter so the caller's error becomes an OutOfGas fault.
    std::ignore = consume_gas(charge);
    const SyscallStatus<int128_t> refused =
        SyscallError{SyscallErrorCode::kSyscallErrorCodeInvalidSyscallInput};
    return BalanceStatus{refused};
  }

  // The calling contract body awaits the result, so this context outlives it.
  return handler_.get_native_token_balance(item_key).transform(
      [this](SystemStatus<StorageRead<int128_t>> status) -> BalanceStatus {
        if (!status.has_value()) {
          return status.error();
        }
        // Match ordinary storage reads and the sibling write helper: the flat
        // access cost on top of load_gas, which is zero once the view is
        // loaded. Affordable: the refusal above checked the charge before the
        // read.
        std::ignore = consume_gas(kStorageAccessCost + status->load_gas);
        return std::move(status->result);
      });
}

SyscallStatus<void>
NativeSyscallContext::modify_native_token_balance(
    ContractAddress const &address, int128_t amount)
{
  // Refuse before staging the write so an exhausted frame cannot push balance
  // deltas past its gas budget (priced as kNonnegativeIntSetAdd, no load_gas).
  if (kStorageAccessCost > gas_remaining()) {
    // Saturate the meter so the caller's error becomes an OutOfGas fault.
    std::ignore = consume_gas(kStorageAccessCost);
    return SyscallError{SyscallErrorCode::kSyscallErrorCodeInvalidSyscallInput};
  }
  // Affordable: checked just above.
  std::ignore = consume_gas(kStorageAccessCost);
  return handler_.modify_native_token_balance(address, amount);
}

x23::Async<HostFnStatus<SyscallErrorCode>>
NativeSyscallContext::finish_awaited_syscall(MaybeAsyncSyscallResult pending)
{
  auto [res, gas_consumed] = co_await pending;
  // As in direct_syscall().
  std::ignore = consume_gas(gas_consumed);
  co_return res;
}

} // namespace hogd
