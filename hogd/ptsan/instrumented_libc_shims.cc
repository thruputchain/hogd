// instrumented_libc_shims.cc - PointerTagSanitizer shims for the instrumented
// glibc
//
// See shim.h. This file is built instead of libc_shims.cc when
// HOGD_PTSAN_CONFIG names a configuration that links the instrumented glibc,
// the one PTSan compiles itself. That glibc takes PTSan's pointers, so the
// calls of instrumented code into it need no shims. The Rust crypto crate
// calls it too, though, and PTSan did not compile the crate.
//
// dlsym() faults in this glibc's dynamic loader (PTSan 0.5.1), whoever calls
// it. The Rust getrandom crate looks getrandom() up with it before it
// produces its first random number. hogd's own code does not call dlsym().
// The wrapper below answers the one lookup and reports any other symbol as
// missing, which is what a caller of dlsym() has to be prepared for anyway.

#include <dlfcn.h>
#include <sys/random.h>

#include <cstring>

#include "hogd/ptsan/shim.h"

using hogd::ptsan::raw;

HOGD_PTSAN_WRAPPED(dlsym);

extern "C" void *
__wrap_dlsym(void *handle, const char *name) noexcept
{
  if (handle == RTLD_DEFAULT && std::strcmp(raw(name), "getrandom") == 0)
    return reinterpret_cast<void *>(&getrandom);
  return nullptr;
}
