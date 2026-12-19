// Compile time tests
#include <array>
#include <cstddef>
#include <span>

#include "hogd/base/types.h"
#include "hogd/hog_exec/runtime/syscall_entry_outer.h"
#include "types.hh"

namespace hogd {

namespace {

static_assert(SyscallTypeParams<uint32_t, uint32_t, std::span<std::byte>,
                                SHA256Hash &, uint32_t>::kArgOffsets ==
              std::array<size_t, 5>{0, 1, 2, 4, 5});

static_assert(SyscallTypeParams<>::kArgOffsets.empty());

} // namespace

} // namespace hogd
