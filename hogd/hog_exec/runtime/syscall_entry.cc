#include "hogd/hog_exec/runtime/syscall_entry.h"

#include <array>
#include <cassert>
#include <concepts>
#include <cstdint>
#include <type_traits>
#include <utility>

#include "hogd/base/types.h"
#include "hogd/hog_exec/runtime/runtime.h"
#include "hogd/hog_exec/runtime/runtime_exports.h"
#include "hogd/hog_exec/runtime/syscall_entry_outer.h"
#include "hogd/hog_exec/runtime/syscall_fallback.h"
#include "hogd/hog_exec/runtime/syscall_inner.h"
#include "hogd/hog_exec/runtime/syscall_meta.h"
#include "syscall.hh"
#include "syscall_error.hh"

namespace hogd {

namespace {

using SyscallFunc = MaybeAsyncSyscallResult (*)(SystemCallHandler &,
                                                ExecutionContext, SyscallNo,
                                                uint32_t, uint32_t, uint32_t,
                                                uint32_t, uint32_t, uint32_t,
                                                uint32_t) noexcept;

static_assert(
    std::same_as<decltype(&wrap_outer<NoSyscallFuncMeta>), SyscallFunc>,
    "wrap_outer<NoSyscallFuncMeta> is not a SyscallFunc");

// kSyscallTable[n] handles SyscallNo n.
constexpr auto kSyscallTable = []<size_t... Is>(std::index_sequence<Is...>) {
  return std::array<SyscallFunc, sizeof...(Is)>{
      &wrap_outer<SyscallMeta<static_cast<SyscallNo>(Is)>>...};
}(std::make_index_sequence<kSyscallCount>{});

static_assert(kSyscallTable.size() < INT32_MAX, "xdr enum overflow otherwise");

} // namespace

MaybeAsyncSyscallResult
syscall_entry(ExternHostCallContext call_context, ExecutionContext context,
              uint32_t arg0, uint32_t arg1, uint32_t arg2, uint32_t arg3,
              uint32_t arg4, uint32_t arg5, uint32_t arg6, uint32_t arg7)
{
  static_assert(std::same_as<std::underlying_type_t<SyscallErrorCode>, int32_t>,
                "type mismatch");

  auto *syscall_handler = static_cast<SystemCallHandler *>(call_context);
  assert(syscall_handler);
  auto *stats = syscall_handler->get_transaction_stats();
  const uint32_t syscall_no = arg0;

  SyscallFunc syscall_fn = &wrap_outer<NoSyscallFuncMeta>;
  if (syscall_no < kSyscallTable.size()) {
    syscall_fn = kSyscallTable[syscall_no];
    if (stats != nullptr) {
      stats->syscall_counts[syscall_no]++;
    }
  }
  else if (stats != nullptr) {
    stats->invalid_syscall_count++;
  }

  return syscall_fn(*syscall_handler, context,
                    static_cast<SyscallNo>(syscall_no), arg1, arg2, arg3, arg4,
                    arg5, arg6, arg7);
}

} // namespace hogd
