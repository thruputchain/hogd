// thread_checked_mutex.h - Mutex wrapper that catches coroutine misuse
//
// Use this to catch bugs where a lock is held across a co_await, and where a
// thread re-locks a mutex it already holds.

#pragma once

#include <atomic>
#include <cassert>
#include <thread>

#include <x23/blocking_lock.h>

#include "hogd/base/log.h"

namespace hogd {

// Wrapper around a mutex type that panics on three coroutine bugs:
//
//  * co_await while holding the lock. The lock reports itself through
//    x23::blocking_lock_acquired(), so in debug builds any co_await in an x23
//    coroutine panics while this thread holds it, whether or not the co_await
//    suspends. This includes CoroGuard::reset_and_return(): the frame and its
//    guards outlive the handoff to the next locker, which runs inline on this
//    thread.
//  * unlock() on a different thread than lock(), which is what holding the
//    lock across a co_await that resumes elsewhere looks like.
//  * lock() by the thread that already holds it, e.g. a coroutine resumed
//    inline (by a CoroLock handoff or an RPC reply) while an outer frame on
//    the same thread holds the lock. With std::mutex this deadlocks silently.
//
// Works with std::unique_lock, std::scoped_lock, std::lock_guard, etc.
//
// Example:
//   ThreadCheckedMutex<std::mutex> mtx_;
//   ...
//   std::scoped_lock g(mtx_);  // Will assert if unlocked on different thread
//
template<typename Mutex> class ThreadCheckedMutex {
public:
  ThreadCheckedMutex() = default;
  ~ThreadCheckedMutex() = default;

  ThreadCheckedMutex(const ThreadCheckedMutex &) = delete;
  ThreadCheckedMutex &operator=(const ThreadCheckedMutex &) = delete;
  ThreadCheckedMutex(ThreadCheckedMutex &&) = delete;
  ThreadCheckedMutex &operator=(ThreadCheckedMutex &&) = delete;

  void lock()
  {
    check_not_owner();
    mutex_.lock();
    locked();
  }

  void unlock()
  {
    check_owner();
    lock_owner_.store({}, std::memory_order_relaxed);
    x23::blocking_lock_released();
    mutex_.unlock();
  }

  bool try_lock()
  {
    if (mutex_.try_lock()) {
      locked();
      return true;
    }
    return false;
  }

private:
  void locked()
  {
    lock_owner_.store(std::this_thread::get_id(), std::memory_order_relaxed);
    x23::blocking_lock_acquired();
  }

  // Only this thread stores its own id, so a relaxed load suffices: it sees
  // this thread's id exactly when this thread holds the lock.
  void check_not_owner()
  {
    if (lock_owner_.load(std::memory_order_relaxed) ==
        std::this_thread::get_id()) [[unlikely]] {
      panic("ThreadCheckedMutex::lock() called by the thread that already "
            "holds it. Was a coroutine resumed inline while an outer frame "
            "held the lock?");
    }
  }

  void check_owner()
  {
    if (std::this_thread::get_id() !=
        lock_owner_.load(std::memory_order_relaxed)) [[unlikely]] {
      // std::thread::id may not be formattable in all compilers,
      // so we just print a generic message
      panic("ThreadCheckedMutex::unlock() called from different thread than "
            "lock(). "
            "Did you hold a lock across co_await?");
    }
  }

  Mutex mutex_;
  std::atomic<std::thread::id> lock_owner_;
};

} // namespace hogd
