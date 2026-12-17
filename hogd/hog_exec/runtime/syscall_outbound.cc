#include "hogd/hog_exec/runtime/syscall_inner.h"

#include "hogd/hog_exec/runtime/syscall_handler.h"
#include "hogd/hog_exec/runtime/syscall_types.h"
#include "outbound_queue.hh"
#include "syscall_error.hh"

namespace hogd {

// The insert reaches HogDb as a count, the current contract's
// kDeltaTypeOutboundQueueInsert delta.
// TODO(geoff): send [message_id] to the event service, which builds the
// block's trie of outbound messages (ProposalHeader::outbound_hash).
SyscallInnerResult
syscall_OutboundQueueInsert_inner(SystemCallHandler &syscall_handler,
                                  OutboundMessageId const & /*message_id*/)
{
  auto status = syscall_handler.insert_outbound_message();
  if (!status) {
    return SyscallInnerResult{status.error().to_host_fn_error(),
                              WrappedGasAmount{0}};
  }
  if (auto const &insert_status = *status; !insert_status) {
    return SyscallInnerResult{insert_status.error().code(),
                              WrappedGasAmount{0}};
  }
  return SyscallInnerResult{SyscallErrorCode::kSyscallErrorCodeNone,
                            WrappedGasAmount{0}};
}

} // namespace hogd
