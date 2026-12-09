#include "hogd/hog_exec/runtime/syscall_inner.h"

#include <utility>

#include "hogd/hog_exec/common/status.h"
#include "hogd/hog_exec/runtime/syscall_types.h"
#include "outbound_queue.hh"
#include "syscall_error.hh"

namespace hogd {

// Not implemented yet: accepts any message id and records nothing.
// ProposalHeader::outbound_hash is left zero.
std::pair<HostFnStatus<SyscallErrorCode>, WrappedGasAmount>
syscall_OutboundQueueInsert_inner(OutboundMessageId const & /*message_id*/)
{
  return {SyscallErrorCode::kSyscallErrorCodeNone, WrappedGasAmount{0}};
}

} // namespace hogd
