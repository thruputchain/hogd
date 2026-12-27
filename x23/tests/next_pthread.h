// -*-C++-*-

#pragma once

#include <dlfcn.h>
#include <pthread.h>

// Tests that interpose pthread_create or pthread_join must forward to the
// sanitizer's interceptor when there is one. Clang links the ThreadSanitizer
// runtime into the executable, so the test's own definition replaces the
// interceptor, and dlsym(RTLD_NEXT) then finds libc: threads started that way
// are unknown to the sanitizer, which crashes when they run instrumented code.
// The sanitizer runtimes export each interceptor as __interceptor_<name>; the
// weak references are null when no sanitizer runtime is linked.
extern "C" int __interceptor_pthread_create(pthread_t *, const pthread_attr_t *,
                                            void *(*)(void *), void *)
    __attribute__((weak));
extern "C" int __interceptor_pthread_join(pthread_t, void **)
    __attribute__((weak));

namespace x23::test {

inline auto
next_pthread_create()
{
  using Fn =
      int (*)(pthread_t *, const pthread_attr_t *, void *(*)(void *), void *);
  if (__interceptor_pthread_create)
    return &__interceptor_pthread_create;
  return reinterpret_cast<Fn>(dlsym(RTLD_NEXT, "pthread_create"));
}

inline auto
next_pthread_join()
{
  using Fn = int (*)(pthread_t, void **);
  if (__interceptor_pthread_join)
    return &__interceptor_pthread_join;
  return reinterpret_cast<Fn>(dlsym(RTLD_NEXT, "pthread_join"));
}

} // namespace x23::test
