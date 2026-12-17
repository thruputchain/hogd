#include "hogd/hog_exec/runtime/syscall_inner.h"

#include "hogd/hog_exec/runtime/syscall_handler.h"
#include "hogd/hog_exec/runtime/syscall_types.h"
#include "outbound_queue.hh"
#include "syscall_error.hh"

namespace hogd {

// The insert reaches HogDb as a count, the current contract's
// kDeltaTypeOutboundQueueInsert delta, and the message joins the frame's
// outbound messages, which go to the event server with its events.
SyscallInnerResult
syscall_OutboundQueueInsert_inner(SystemCallHandler &syscall_handler,
                                  OutboundMessageId const &message_id)
{
  if (auto status = syscall_handler.insert_outbound_message(message_id);
      !status) {
    return SyscallInnerResult{status.error().code(), WrappedGasAmount{0}};
  }
  return SyscallInnerResult{SyscallErrorCode::kSyscallErrorCodeNone,
                            WrappedGasAmount{0}};
}

} // namespace hogd
