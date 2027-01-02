
#include <cerrno>
#include <csignal>
#include <cstring>
#include <exception>
#include <expected>
#include <fcntl.h>
#include <mutex>
#include <netdb.h>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <sys/uio.h>
#include <system_error>
#include <thread>
#include <utility>

#include "x23/async.h"
#include "x23/cleanup.h"
#include "x23/corotrace.h"
#include "x23/err.h"
#include "x23/event.h"
#include "x23/refcnt.h"
#include "x23/sockio.h"
#include "x23/threadpool.h"
#include "x23/uiobuf.h"
#include "x23/utility.h"
#include "x23/vec.h"

namespace x23 {

namespace detail {

Errno
WriteBuffer::Service::write(BufVec &work)
{
  tok_ = cp_->write_clear(fd_);
  const size_t before = work.nbytes();
  auto res = work.write(fd_);
  // Poison first, so that drain() sees the failure when it wakes.
  if (!res)
    cp_->poison(fd_);
  dequeue(before - work.nbytes());
  if (!res)
    return res.error();
  if (*res != IoResult::kAgain)
    tok_.reset();
  return 0;
}

void
WriteBuffer::Service::dequeue(size_t n)
{
  wb_->taken_ += n;
  if (wb_->drainers_) {
    wb_->drained_.rmw([](auto &gen) { ++gen; });
    wb_->drained_.broadcast(&cp_->pool_);
  }
}

Async<Errno>
WriteBuffer::drain(CoroPoll &cp, BorrowedFd fd, size_t limit)
{
  // Register before reading taken_: a writer that misses us has
  // already updated it, and poisoned the fd if it gave up.
  ++drainers_;
  Defer _done([this] { --drainers_; });
  for (;;) {
    auto gen = drained_.load();
    const size_t taken = taken_;
    const size_t queued = appended_.load(std::memory_order_relaxed) - taken;
    if (cp.poisoned(fd))
      co_return EBADF;
    if (queued <= limit)
      co_return 0;
    // Bytes dwrite delayed have no writer to wake us.
    if (Errno err = flush(cp, fd))
      co_return err;
    co_await drained_.wait(gen);
  }
}

Errno
WriteBuffer::Service::go()
{
  wb_->want_write_ = true;
  if (!lk_.try_lock())
    return 0;
  get_work();
  auto &work = wb_->work_;
  // Try writing once before allocating coroutine
  if (work.empty() && !work_needed())
    return 0;
  if (auto err = write(work))
    return err;
  if (!work.empty() || work_needed())
    worker(std::move(*this));
  return 0;
}

Detached
WriteBuffer::Service::worker(Service self)
{
  RefPtr<WriteBuffer> wbref(*self.wb_);
  auto &work = wbref->work_;
  // We need to release the mutex before destroying wbref, since wb_
  // could be destroyed as soon as wbref goes out of scope.
  Defer _unlock([&lk = self.lk_] { lk = {}; });
  for (;;) {
    while (!work.empty()) {
      if (self.tok_ && co_await self.cp_->write_wait(self.tok_)) {
        self.dequeue(work.nbytes());
        work.clear();
        co_return;
      }
      if (self.write(work))
        co_return;
    }

    if (!self.work_needed())
      co_return;
    self.get_work();
  }
}

} // namespace detail

void
detail::CoroPollImpl::check(int timeout)
{
  if (auto err = try_check(timeout))
    err.raise("CoroPoll::check");
}

CoroPoll::CoroPoll(ThreadPool &pool) : CoroPoll(pool, Unstarted{})
{
  if (auto err = try_init())
    err.raise("CoroPoll");
  pollthread_ = std::thread(&CoroPoll::loop, this);
  initialized_ = true;
}

CoroPoll::CoroPoll(ThreadPool &pool, no_loop_thread /*unused*/)
  : CoroPollImpl(pool)
{
  if (auto err = try_init())
    err.raise("CoroPoll");
  initialized_ = true;
}

Errno
CoroPoll::try_init()
{
  if (auto err = CoroPollImpl::try_init())
    return err;
  if (ignore_sigpipe.exchange(false, std::memory_order_relaxed)) {
    std::signal(SIGPIPE, SIG_IGN);
  }
  return 0;
}

std::expected<std::unique_ptr<CoroPoll>, Errno>
CoroPoll::try_make(ThreadPool &pool)
{
  auto cp = std::unique_ptr<CoroPoll>(new CoroPoll(pool, Unstarted{}));
  if (auto err = cp->try_init())
    return err;
  cp->pollthread_ = std::thread(&CoroPoll::loop, cp.get());
  cp->initialized_ = true;
  return cp;
}

CoroPoll::~CoroPoll()
{
  // Failed setup has not submitted poller work to the pool.
  if (!initialized_)
    return;
  request_stop();
  for (int i = 0, e = get_max_fd(); i < e; ++i)
    reset(i);
  if (pollthread_.joinable()) {
    wake();
    pollthread_.join();
  }
  destroy_wait();
  // It could be that some coroutines were woken up by the reset
  // calls, which cause read_wait/write_wait to return EBADF.  If
  // those coroutines then try to poison or reset the file descriptor
  // they were waiting on, the methods will immediately return without
  // doing anything since stop_requested() is true.  But, if we've
  // destroyed the CoroPoll, it's still UB to call a method on a
  // destroyed object, and a UAF to check stop_requested().  So we
  // drain the thread pool a second time here.
  pool_.drain();
}

void
CoroPoll::loop()
{
  while (!time_to_stop())
#ifdef __cpp_exceptions
    check();
#else
    if (auto err = try_check()) [[unlikely]] {
      debug.err("CoroPoll::check: {}", err);
      std::terminate();
    }
#endif
}

Async<std::expected<size_t, Errno>>
CoroPoll::read(BorrowedFd fd, Buf *out, size_t len, bool full,
               bool sync SLOC_ARG)
{
  if (stop_requested())
    co_return Errno{EBADF};
  size_t startsize = out->size();
  while (len > 0) {
    auto tok = read_clear(fd);
    RefPtr<detail::ReadBuffer> r{nullptr};
    RefPtr<detail::WriteBuffer> w{nullptr};
    if (sync)
      std::tie(r, w) = get_rw(fd);
    else
      r = get_reader(fd);
    if (!r)
      co_return Errno{EBADF};
    Defer flush;
    if (sync && len > r->nbuffered())
      flush.reset([this, &w, &fd] { w->flush(*this, fd); });
    if (auto res = r->read(fd, out, len)) {
      len -= *res;
      if (*res == 0 || !full)
        break;
    }
    else if (res.error() == EAGAIN) {
      if (sync) {
        w->waiting_for_read_ = true;
        // flush now before going to sleep
        flush.reset([&w] { w->waiting_for_read_ = false; });
      }
      if (Errno err = co_await read_wait(tok))
        co_return err;
    }
    else
      co_return res;
  }
  co_return out->size() - startsize;
}

// Make one attempt to read.  As in read() with sync set, delayed
// writes are flushed every time we go to the kernel for input.
std::expected<size_t, Errno>
CoroPoll::ReadSome::attempt()
{
  if (cp_.stop_requested())
    return Errno{EBADF};
  tok_ = cp_.read_clear(fd_);
  auto [r, w] = cp_.get_rw(fd_);
  if (!r)
    return Errno{EBADF};
  w_ = std::move(w);

  // We read straight into buf_, but must not skip over bytes that an
  // earlier read() on this file descriptor left in its ReadBuffer.
  // This only copies, so cannot fail.
  if (r->nbuffered()) [[unlikely]]
    return size_t((*r)(fd_.get(), buf_, len_));

  ssize_t n = ::read(fd_.get(), buf_, len_);
  if (detail::is_eagain(n))
    // The flush is up to await_ready(), which must first tell writers
    // not to delay.
    return Errno{EAGAIN};
  const Errno err{}; // before flush() can change errno
  // Trace read errors, as ReadBuffer does for read().
  if (debug && n == -1)
    debug("read(fd {}): {}", fd_.get(), err);
  w_->flush(cp_, fd_);
  if (n < 0)
    return err;
  return size_t(n);
}

bool
CoroPoll::ReadSome::await_ready()
{
  res_ = attempt();
  if (res_ || res_.error() != EAGAIN)
    return true;
  // attempt() got as far as the kernel, so w_ is set.
  w_->waiting_for_read_ = true;
  w_->flush(cp_, fd_);
  return false;
}

std::expected<size_t, Errno>
CoroPoll::ReadSome::await_resume()
{
  if (suspended_) {
    Errno err = readable_.await_resume();
    w_->waiting_for_read_ = false;
    if (err)
      return err;
    // If this hits EAGAIN again, the caller's next read_some() flushes.
    res_ = attempt();
  }
  return res_;
}

Async<std::expected<size_t, Errno>>
CoroPoll::write(BorrowedFd fd, BufView data SLOC_ARG)
{
  size_t len = data.size();
  while (!data.empty()) {
    write_clear(fd);
    auto n = ::write(fd.get(), data.data(), data.size());
    if (n > 0)
      data = data.subspan(n);
    else if (errno == EAGAIN) {
      if (Errno err = co_await write_wait(fd.get()))
        co_return err;
    }
    else
      co_return Errno{};
  }
  co_return len;
}

Errno
CoroPoll::awrite(BorrowedFd fd, Buf data)
{
  auto w = get_writer(fd);
  if (!w)
    return EBADF;
  return w->write(*this, fd, std::move(data));
}

Errno
CoroPoll::dwrite(BorrowedFd fd, Buf data)
{
  auto w = get_writer(fd);
  if (!w)
    return EBADF;
  if (Errno err = w->buffer(*this, fd, std::move(data)))
    return err;
  if (w->waiting_for_read_)
    return w->flush(*this, fd);
  return 0;
}

Async<std::expected<void, Errno>>
CoroPoll::connect(BorrowedFd fd, const sockaddr *sa, socklen_t len SLOC_ARG)
{
  if (stop_requested())
    co_return Errno{EBADF};
  if (auto err = try_set_nonblock(fd))
    co_return err;
  if (auto err = try_set_nodelay(fd))
    co_return err;

  int err = 0;
  reset(fd);
  auto tok = write_clear(fd);
  if (::connect(fd.get(), sa, len) == -1) {
    err = errno;
  }

  for (;;) {
    if (err == 0)
      co_return expected_void;
    if (err != EINPROGRESS) {
      reset(fd);
      co_return Errno{err};
    }

    if (auto e = co_await write_wait(tok); e)
      co_return e;
    tok = write_clear(fd);

    len = sizeof(err);
    if (getsockopt(fd.get(), SOL_SOCKET, SO_ERROR, &err, &len) == -1)
      err = errno;
    if (!err) {
      sockaddr_storage peer;
      len = sizeof(peer);
      if (getpeername(fd.get(), reinterpret_cast<sockaddr *>(&peer), &len) ==
          -1) {
        err = errno == ENOTCONN ? EINPROGRESS : errno;
      }
    }
  }
}

Async<std::expected<int, Errno>>
CoroPoll::tcpconnect(const sockaddr *sa, socklen_t len SLOC_ARG)
{
  if (stop_requested())
    co_return Errno{EBADF};
  UniqueFd fd{cloexec_stream_socket(sa->sa_family)};
  if (!fd)
    co_return Errno{};
  auto res = co_await connect(fd, sa, len X23_IFTRACE(, SLOC_VAR));
  if (res)
    co_return fd.release();
  reset(fd);
  co_return res.error();
}

Async<std::expected<int, std::system_error>>
CoroPoll::tcpconnect(std::string host, std::string port SLOC_ARG)
{
  if (stop_requested())
    co_return std::unexpected{
        std::system_error{Errno{EBADF}, "CoroPoll shutting down"}};
  RefPtr _r(*this);

  ManagedPtr<freeaddrinfo> ai(nullptr);
  addrinfo hints;
  memset(&hints, 0, sizeof(hints));
  hints.ai_flags = AI_ADDRCONFIG;
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;

  int status = co_await pool_.async(getaddrinfo, host.c_str(), port.c_str(),
                                    &hints, &ai);
  if (status)
    co_return std::unexpected{std::system_error{status, gai_category(), host}};
  if (auto res = co_await tcpconnect(ai->ai_addr, ai->ai_addrlen))
    co_return *res;
  else
    co_return std::unexpected{std::system_error{res.error(), host}};
}

} // namespace x23
