#include "hogd/hog_exec/runtime/syscall_inner.h"

#include <cstddef>
#include <span>
#include <utility>

#include "hogd/hog_exec/common/status.h"
#include "hogd/hog_exec/runtime/syscall_types.h"
#include "syscall_error.hh"

namespace hogd {

// Not implemented yet: accepts any message and records nothing, so every
// block's outbound trie is empty and its root is empty_outbound_hash().
std::pair<HostFnStatus<SyscallErrorCode>, WrappedGasAmount>
syscall_OutboundQueueInsert_inner(std::span<const std::byte> /*message*/)
{
  return {SyscallErrorCode::kSyscallErrorCodeNone, WrappedGasAmount{0}};
}

} // namespace hogd
