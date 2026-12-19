
#include <cerrno>
#include <csignal>
#include <cstring>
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
#include "x23/wstats.h"

namespace x23 {

namespace detail {

Errno
WriteBuffer::Service::write(BufVec &work)
{
  tok_ = cp_->write_clear(fd_);
  auto res = work.write(fd_);
  if (res) {
    if (*res != IoResult::kAgain)
      tok_.reset();
  }
  else {
    cp_->poison(fd_);
    return res.error();
  }
  return 0;
}

Errno
WriteBuffer::Service::go()
{
  wb_->want_write_ = true;
  wstats().add(kWsFlushCalls);
  if (!lk_.try_lock()) {
    wstats().add(kWsFlushBusy);
    return 0;
  }
  // Time this thread spends as the connection's writer before go() returns.
  struct ServiceTimer {
    uint64_t t0 = wstats_now_ns();
    uint64_t works0 = wstats().v[kWsGetWorks].load(std::memory_order_relaxed);
    ~ServiceTimer()
    {
      auto &ws = wstats();
      const uint64_t dt = wstats_now_ns() - t0;
      ws.add(kWsServiceNs, dt);
      ws.max(kWsMaxServiceNs, dt);
      ws.max(kWsMaxServiceBatches,
             ws.v[kWsGetWorks].load(std::memory_order_relaxed) - works0);
      if (wstats_in_reader > 0) {
        ws.add(kWsServiceInReader);
        ws.add(kWsServiceInReaderNs, dt);
        ws.max(kWsMaxServiceInReaderNs, dt);
      }
    }
  } service_timer;
  get_work();
  auto &work = wb_->work_;
  if (work.empty())
    wstats().add(kWsEmptyWorks);
  // Try writing once before allocating coroutine
  if (work.empty() && !work_needed())
    return 0;
  if (auto err = write(work))
    return err;
  if (!work.empty() || work_needed()) {
    wstats().add(kWsWorkers);
    worker(std::move(*this));
  }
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
      if (self.tok_)
        wstats().add(kWsWriteWaits);
      if (self.tok_ && co_await self.cp_->write_wait(self.tok_)) {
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

CoroPoll::CoroPoll(ThreadPool &pool) : CoroPoll(pool, no_loop_thread{})
{
  pollthread_ = std::thread(&CoroPoll::loop, this);
}

CoroPoll::CoroPoll(ThreadPool &pool, no_loop_thread /*unused*/)
  : CoroPollImpl(pool)
{
  if (ignore_sigpipe.exchange(false, std::memory_order_relaxed)) {
    std::signal(SIGPIPE, SIG_IGN);
  }
}

CoroPoll::~CoroPoll()
{
  request_stop();
  for (int i = 0, e = get_max_fd(); i < e; ++i)
    reset(i);
  wake();
  if (pollthread_.joinable())
    pollthread_.join();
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
    check();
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
  {
    const int ws_errno = errno;
    wstats().add(kWsReadAttempts);
    if (n > 0)
      wstats().add(kWsReadBytes, size_t(n));
    else if (n < 0 && ws_errno == EAGAIN)
      wstats().add(kWsReadEagains);
    errno = ws_errno;
  }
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
  wstats().add(kWsAwrites);
  return w->write(*this, fd, std::move(data));
}

Errno
CoroPoll::dwrite(BorrowedFd fd, Buf data)
{
  auto w = get_writer(fd);
  if (!w)
    return EBADF;
  wstats().add(kWsDwrites);
  if (Errno err = w->buffer(*this, fd, std::move(data)))
    return err;
  if (w->waiting_for_read_) {
    wstats().add(kWsDwriteFlushNow);
    return w->flush(*this, fd);
  }
  return 0;
}

Async<std::expected<void, Errno>>
CoroPoll::connect(BorrowedFd fd, const sockaddr *sa, socklen_t len SLOC_ARG)
{
  if (stop_requested())
    co_return Errno{EBADF};
  set_nonblock(fd);
  set_nodelay(fd);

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
      Errno{}.raise("SO_ERROR");
    if (!err) {
      sockaddr_storage peer;
      len = sizeof(peer);
      if (getpeername(fd.get(), reinterpret_cast<sockaddr *>(&peer), &len) ==
          -1) {
        if (errno != ENOTCONN)
          Errno{}.raise("getpeername({}): after SO_ERROR 0", fd.get());
        err = EINPROGRESS;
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
