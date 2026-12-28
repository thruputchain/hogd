// -*-C++-*-

// Debug-build check that a coroutine never awaits while its thread
// holds a lock that blocks the thread (a std::mutex and the like).
//
// Holding one across a suspension point is wrong even when the
// coroutine resumes on the same thread.  Handoffs such as
// CoroLock::unlock_and_return run the next locker inline on this
// thread, and an Async frame is destroyed only when its caller
// resumes, possibly much later on another worker.  Any RAII guard in
// the frame keeps its lock until then.  If the inline coroutine, or
// the next coroutine to run on any worker, takes the same lock, it
// blocks the thread, and once every worker that could resume the
// caller is blocked, nothing ever releases the lock.
//
// Lock wrappers report their locks with blocking_lock_acquired() and
// blocking_lock_released().  In debug builds, every co_await in a
// coroutine whose promise derives from PromiseBase (Async, Detached,
// MaybeAsync, ...) panics if the current thread holds more of them
// than it did when the coroutine was created.  The check runs before
// await_ready(), so it fires whether or not that particular co_await
// would suspend.
//
// Locks held at creation belong to the creator, not to this frame:
// starting a coroutine (e.g., ThreadPool::spawn()) while holding a
// lock is fine.  It also fires when a thread holding a lock resumes
// a coroutine inline (e.g., by releasing a CoroLock) and that
// coroutine awaits, which is the same hazard seen from the other
// side.  It misses a lock taken by a coroutine that was created under
// a lock and later resumed on a thread holding fewer.  Release builds
// compile all of this away.

#pragma once

#include <source_location>
#include <utility>

#include <x23/debug.h>

namespace x23 {

#if NDEBUG

inline void
blocking_lock_acquired() noexcept
{}
inline void
blocking_lock_released() noexcept
{}
inline unsigned
blocking_locks_held() noexcept
{
  return 0;
}

struct AwaitLockCheck {};

#else // !NDEBUG

namespace detail {
inline thread_local unsigned blocking_locks_held;
} // namespace detail

inline void
blocking_lock_acquired() noexcept
{
  ++detail::blocking_locks_held;
}
inline void
blocking_lock_released() noexcept
{
  x23assert(detail::blocking_locks_held > 0);
  --detail::blocking_locks_held;
}
inline unsigned
blocking_locks_held() noexcept
{
  return detail::blocking_locks_held;
}

// Promise base that checks blocking_locks_held() at every co_await.
struct AwaitLockCheck {
  unsigned locks_at_creation_ = detail::blocking_locks_held;

  template<typename A>
  A &&await_transform(A &&a, std::source_location sloc =
                                 std::source_location::current()) noexcept
  {
    if (detail::blocking_locks_held > locks_at_creation_) [[unlikely]]
      detail::do_panic("co_await while this thread holds {} blocking lock(s)."
                       " Release std::mutex-style locks (e.g., the guard"
                       " from PerThread::lock_threads()) before any"
                       " co_await, including reset_and_return()",
                       std::make_format_args(detail::blocking_locks_held),
                       sloc);
    return std::forward<A>(a);
  }
};

#endif // !NDEBUG

} // namespace x23
