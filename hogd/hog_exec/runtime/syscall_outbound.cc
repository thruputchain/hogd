#include "hogd/hog_exec/runtime/syscall_inner.h"

#include <cstddef>
#include <span>
#include <utility>

#include "hogd/hog_exec/common/status.h"
#include "hogd/hog_exec/runtime/syscall_types.h"
#include "syscall_error.hh"

namespace hogd {

// Not implemented yet: accepts any message and records nothing.
// ProposalHeader::outbound_hash is left zero.
std::pair<HostFnStatus<SyscallErrorCode>, WrappedGasAmount>
syscall_OutboundQueueInsert_inner(std::span<const std::byte> /*message*/)
{
  return {SyscallErrorCode::kSyscallErrorCodeNone, WrappedGasAmount{0}};
}

} // namespace hogd
