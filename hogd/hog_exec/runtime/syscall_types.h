#pragma once

#include <utility>

#include "hogd/hog_exec/common/status.h"
#include "syscall_error.hh"
#include "types.hh"
#include "x23/async.h"

namespace hogd {

class WrappedGasAmount {
public:
  constexpr explicit WrappedGasAmount(GasAmount gas_amount)
    : gas_amount_(gas_amount)
  {}
  constexpr GasAmount get() const { return gas_amount_; }

private:
  GasAmount gas_amount_;
};

// What an inner syscall body produces: the host-function status the sandbox
// observes, plus the gas the body wants charged.
using SyscallInnerResult =
    std::pair<HostFnStatus<SyscallErrorCode>, WrappedGasAmount>;

// For a body that might wait, e.g. a read that can miss into a database RPC. A
// body that never waits should return a plain SyscallInnerResult: this type
// costs a coroutine frame on every call.
using MaybeAsyncSyscallInnerResult = x23::MaybeAsync<SyscallInnerResult>;

} // namespace hogd
