#include <chrono>
#include <semaphore>

#include <sys/resource.h>

#include "x23/threadpool.h"

using namespace x23;
using namespace std::chrono;

#ifdef __cpp_exceptions
#error This consumer test requires exceptions to be disabled.
#endif

int
main()
{
  rlimit original;
  if (getrlimit(RLIMIT_NOFILE, &original))
    return 1;
  auto limited = original;
  limited.rlim_cur = 0;
  if (setrlimit(RLIMIT_NOFILE, &limited))
    return 2;
  auto failed = ThreadPool::try_make(8);
  if (setrlimit(RLIMIT_NOFILE, &original))
    return 3;
  if (failed || failed.error() != EMFILE)
    return 4;

  std::binary_semaphore quiesced(0);
  auto pool = ThreadPool::try_make(8);
  if (!pool)
    return 5;
  auto work = [](ThreadPool &pool) -> Async<int> {
    co_await pool.bg();
    co_return ThreadPool::get_thread_pool() == &pool ? 42 : 0;
  };
  if (work(**pool)() != 42)
    return 6;
  (*pool)->on_quiesce([&]() noexcept { quiesced.release(); });
  if (!quiesced.try_acquire_for(seconds(5)))
    return 7;
}
