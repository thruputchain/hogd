#include <sys/resource.h>

#include "x23/event.h"

using namespace x23;

#ifdef __cpp_exceptions
#error This consumer test requires exceptions to be disabled.
#endif

int
main()
{
  auto pool = ThreadPool::try_make(8);
  if (!pool)
    return 1;
  rlimit original;
  if (getrlimit(RLIMIT_NOFILE, &original))
    return 2;
  auto limited = original;
  limited.rlim_cur = 0;
  if (setrlimit(RLIMIT_NOFILE, &limited))
    return 3;
  auto failed = CoroPoll::try_make(**pool);
  auto worker_failure =
      [&](this auto) -> Async<std::expected<std::unique_ptr<CoroPoll>, Errno>> {
    co_await (*pool)->bg();
    co_return CoroPoll::try_make(**pool);
  }();
  auto from_worker = worker_failure();
  if (setrlimit(RLIMIT_NOFILE, &original))
    return 4;
  if (failed || failed.error() != EMFILE || from_worker ||
      from_worker.error() != EMFILE)
    return 5;

  auto result = CoroPoll::try_make(**pool);
  if (!result)
    return 6;
  auto &cp = **result;
  int fds[2];
  if (pipe(fds))
    return 7;
  UniqueFd reader(fds[0]), writer(fds[1]);
  if (try_set_nonblock(reader))
    return 8;
  Defer reset{[&] { cp.reset(reader); }};
  Buf out;
  auto pending = cp.read(reader, &out, 1);
  Defer finish{[&] {
    cp.poison(reader);
    pending();
  }};
  if (::write(writer.get(), "x", 1) != 1)
    return 9;
  auto read = pending();
  finish.release();
  if (!read || *read != 1 || out.size() != 1 || out[0] != 'x')
    return 10;
  cp.poison(reader);
  auto poisoned = cp.read(reader, &out, 1)();
  if (poisoned || poisoned.error() != EBADF)
    return 11;
}
