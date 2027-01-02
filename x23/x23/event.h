// -*- C++ -*-

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <sys/socket.h>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>

#include <x23/async.h>
#include <x23/cleanup.h>
#include <x23/config.h>
#include <x23/corosync.h>
#include <x23/corotrace.h>
#include <x23/cpumap.h>
#include <x23/debug.h>
#include <x23/err.h>
#include <x23/mvar.h>
#include <x23/refcnt.h>
#include <x23/signal.h>
#include <x23/sockio.h>
#include <x23/testlock.h>
#include <x23/threadpool.h>
#include <x23/uiobuf.h>
#include <x23/utility.h>
#include <x23/vec.h>

#if USE_EPOLL
#include <sys/epoll.h>
#else // !USE_EPOLL
#include <poll.h>
#include <unordered_map>
#endif // !USE_EPOLL

#ifndef X23_FD_TRACE
#ifdef DEBUG
#define X23_FD_TRACE 1
#else // !DEBUG
#define X23_FD_TRACE 0
#endif // !DEBUG
#endif // !X23_FD_TRACE
#ifdef NDEBUG
#undef X23_FD_TRACE
#define X23_FD_TRACE 0
#endif // NDEBUG

namespace x23 {

// Should just fix Async<T>::return_value to take a T instead of a
// references<T>.  This is a placeholder to deal with
// std::Async<std::expected<void, E>> until then.
constexpr struct {
  template<typename E> constexpr operator std::expected<void, E>() const
  {
    return std::expected<void, E>{};
  }
} expected_void;

class CoroPoll;

namespace detail {

template<std::constructible_from T> class OnDemandSharedPtr {
public:
  constexpr OnDemandSharedPtr() noexcept = default;
  OnDemandSharedPtr(OnDemandSharedPtr &&other) noexcept
  {
    t_.store(other.t_.exchange(nullptr));
  }
  OnDemandSharedPtr &operator=(OnDemandSharedPtr &&other) noexcept
  {
    if (this != &other)
      t_.store(other.t_.exchange(nullptr));
    return *this;
  }

  RefPtr<T> get()
  {
    auto ret = t_.load();
    if (!ret) {
      ret = *new T{};
      t_.compare_exchange(ret, nullptr);
    }
    return ret;
  }
  void reset() { t_.store(nullptr); }

private:
  AtomicRefPtr<T> t_;
};

template<std::size_t StructSize> struct GenReadBuffer : RefCount {
  static constexpr bool kAllowRefPtrConversion = true;
  static constexpr size_t kStructSize = StructSize;
  using PosType = std::conditional_t<
      kStructSize <= 0xff, std::uint8_t,
      std::conditional_t<kStructSize <= 0xffff, std::uint16_t,
                         std::conditional_t<kStructSize <= 0xffffffff,
                                            std::uint32_t, size_t>>>;
  static constexpr size_t kTrimSize = sizeof(RefCount) + (2 * sizeof(PosType));
  static_assert(kStructSize > kTrimSize);
  using Mem = std::array<char, kStructSize - kTrimSize>;

  PosType start_{};
  PosType stop_{};
  Mem m_;

  GenReadBuffer() noexcept = default;
  GenReadBuffer(const GenReadBuffer &) = delete;

  size_t nbuffered() const noexcept { return stop_ - start_; }

  ssize_t operator()(int fd, void *buf, size_t len)
  {
    if (len == 0)
      return 0;
    x23assert(len <= PTRDIFF_MAX);

    if (size_t buflen = nbuffered()) {
      size_t n = std::min(len, buflen);
      memcpy(buf, m_.data() + start_, n);
      start_ += n;
      return n;
    }

    start_ = stop_ = 0;

    struct iovec iov[2];
    iov[0].iov_base = buf;
    iov[0].iov_len = len;
    iov[1].iov_base = m_.data();
    iov[1].iov_len = m_.size();
    auto n = ::readv(fd, iov, 2);
    if (debug && n == -1 && errno != EAGAIN) {
      int old_errno = errno;
      debug("readv(fd {}): {}", fd, Errno{});
      errno = old_errno;
    }

    if (n <= ptrdiff_t(len))
      return n;
    stop_ = n - len;
    return len;
  }

  [[nodiscard]] std::expected<size_t, Errno>
  read(BorrowedFd fd, is_bytevec auto *buf, size_t len)
  {
    return x23::read(fd, buf, len, this);
  }
};
using ReadBuffer = GenReadBuffer<0x10000>;

struct WriteBuffer : RefCount {
  static constexpr bool kAllowRefPtrConversion = true;
  static constexpr size_t kFlushThreshold = ReadBuffer::kStructSize;

  // This is true if we are waiting for a read, in which case don't
  // buffer writes.
  std::atomic_bool waiting_for_read_{false};

  Errno write(CoroPoll &cp, BorrowedFd fd, Buf buf)
  {
    auto ptr = writer_.take();
    append(ptr, std::move(buf));
    ptr.reset();
    return flush(cp, fd);
  }
  Errno buffer(CoroPoll &cp, BorrowedFd fd, Buf buf)
  {
    if (auto bufsz = buf.size(); bufsz < kFlushThreshold)
      if (auto ptr = writer_.take(); ptr->nbytes() < kFlushThreshold - bufsz) {
        append(ptr, std::move(buf));
        return 0;
      }
    return write(cp, fd, std::move(buf));
  }
  inline Errno flush(CoroPoll &cp, BorrowedFd fd);

  // Bytes appended and not yet taken by the kernel.
  size_t queued() const noexcept
  {
    const size_t taken = taken_.load(std::memory_order_acquire);
    return appended_.load(std::memory_order_relaxed) - taken;
  }
  // Wait until at most limit bytes are queued, or fd fails.
  Async<Errno> drain(CoroPoll &cp, BorrowedFd fd, size_t limit);

private:
  std::atomic_bool want_write_{false};
  TestLock service_lock_;
  MVar<BufVec> writer_;
  // Only the writer_ lock holder changes appended_, so it needs no RMW.
  // The writer bumps taken_ per writev, so it gets its own cache line.
  std::atomic_size_t appended_{0};
  alignas(64) std::atomic_size_t taken_{0};
  // Changes whenever taken_ does, but only while drainers_ counts
  // coroutines waiting in drain().
  CoroFutex<std::uint64_t> drained_{0};
  std::atomic_uint drainers_{0};
  // Only the service lock holder touches work_.  Swapping it with writer_
  // returns the drained batch's capacity to producers.
  BufVec work_;

  class Service;
  void append(MVar<BufVec>::Ptr &writer, Buf buf)
  {
    appended_.store(appended_.load(std::memory_order_relaxed) + buf.size(),
                    std::memory_order_relaxed);
    writer->append(std::move(buf));
  }
};

struct BufHolder {
  OnDemandSharedPtr<ReadBuffer> reader_;
  OnDemandSharedPtr<WriteBuffer> writer_;

  auto reader() { return reader_.get(); }
  auto writer() { return writer_.get(); }
  auto buf_clear()
  {
    reader_.reset();
    writer_.reset();
  }
};

template<typename T>
concept has_syscall_result =
    (std::signed_integral<T> && sizeof(T) >= sizeof(int)) ||
    std::same_as<T, Errno> ||
    requires(T t) { []<typename U>(std::expected<U, Errno> &) {}(t); };

template<has_syscall_result T>
inline bool
is_eagain(T res)
{
  if constexpr (std::signed_integral<T>)
    return res == -1 && errno == EAGAIN;
  else {
    if constexpr (requires {
                    bool(res);
                    { *res } -> decays_to<IoResult>;
                  })
      if (res)
        return *res == IoResult::kAgain;
    return res == Errno{EAGAIN};
  }
}

class CoroPollImpl : public DestroyInhibit {
public:
  using WorkItem = CpuHinted<CoroCB<Errno>>;
  ThreadPool &pool_;

  template<bool Write> class WaitToken : private BorrowedFd {
  public:
    WaitToken() noexcept : BorrowedFd(kInvalidFd) {}
    using BorrowedFd::get;
    explicit operator bool() const noexcept { return get() != kInvalidFd; }
    void reset() noexcept { *this = WaitToken{}; }

    // You can pass a system call result through WaitToken to disable
    // the token in the event that the result wasn't EAGAIN.
    template<has_syscall_result T> T operator()(T res)
    {
      if (!is_eagain(res))
        reset();
      return res;
    }

  private:
    using BorrowedFd::BorrowedFd;
    WaitToken(const BorrowedFd &fd) : BorrowedFd(fd) {}
    friend class CoroPollImpl;
  };
  using ReadToken = WaitToken<false>;
  using WriteToken = WaitToken<true>;

  CoroPollImpl(ThreadPool &pool) : pool_(pool) {}
  ~CoroPollImpl();

  ReadToken read_clear(BorrowedFd fd)
  {
    clear(fd, false);
    return fd;
  }

  // Do a tok = read_clear(fd) before a read operation on an fd that
  // might return EAGAIN.  If it does return EAGAIN, then co_await
  // read_wait(tok) to wait for the file descriptor to be readable
  // again.
  Async<Errno> read_wait(ReadToken fd)
  {
    auto [async, cb] = make_async<Errno>();
    setcb(fd, false, {cb, cpuid()});
    return std::move(async);
  }

  // Like read_wait(tok), but without the coroutine frame that
  // make_async allocates: completes a caller-owned Awaitable, which
  // the caller must then co_await.  Used by CoroPoll::ReadSome.
  void read_wait(ReadToken fd, Awaitable<Errno> &a)
  {
    setcb(fd, false, {CoroCB<Errno>{a}, cpuid()});
  }

  WriteToken write_clear(BorrowedFd fd)
  {
    clear(fd, true);
    return fd;
  }

  // Do a tok = write_clear(fd) before a write operation on an fd that
  // might return EAGAIN.  If it does return EAGAIN, then co_await
  // write_wait(tok) to wait for the file descriptor to be writable
  // again.
  Async<Errno> write_wait(WriteToken fd)
  {
    auto [async, cb] = make_async<Errno>();
    setcb(fd, true, {cb, cpuid()});
    return std::move(async);
  }

  // You must reset a file descriptor before closing it if you have
  // ever called read_clear(), write_clear(), or poison() on it, even
  // if there are not any currently active callbacks.  This is
  // required to remove any epoll events.  If you don't call reset,
  // there could still be epoll events registered, or if you called
  // poison(), the file descriptor number could still be poisoned when
  // it is recycled by another socket.
  void reset(BorrowedFd fd);

  // Reset and close a file descriptor
  void close(BorrowedFd fd)
  {
    reset(fd);
    ::close(fd.get());
  }

  // The generation number (if non-zero) changes every time a file
  // descriptor is recycled.  If a file descriptor is in a reset state
  // and make is true (the default), generation will activate the file
  // descriptor (which may involve memory allocation or setting edge
  // triggered modes in epoll).  make can be set to false to read the
  // generation number without activating the file descriptor.
  uint64_t generation(BorrowedFd fd, bool make = true);

  // Make any pending and future callbacks return with EBADF until
  // reset() is called.  Pending callbacks are made asynchronously, so
  // may still be running after poison() returns.  The second version
  // poisons the file descriptor only if generation() is still
  // generation_number.
  void poison(BorrowedFd fd);
  void poison(BorrowedFd fd, uint64_t generation_number);

  // True if reads and writes on fd now fail with EBADF, because it
  // was poisoned or the CoroPoll is shutting down.
  bool poisoned(BorrowedFd fd);

  // If there's a callback for reading (write == false) or writing
  // (write == true) on file descriptor fd, then immediately make the
  // callback with condition err, even though the awaited condition
  // does not hold yet.
  void abort(BorrowedFd fd, bool write, int err = ETIMEDOUT);

protected:
  [[nodiscard]] Errno try_init();
  [[nodiscard]] Errno try_check(int timeout = -1);
  void check(int timeout = -1);
  bool stop_requested() { return ss_.stop_requested(); }
  void request_stop()
  {
#if USE_EPOLL
    std::lock_guard _lk(resize_lock_);
#else  // !USE_EPOLL
    auto _s = state_.take();
#endif // !USE_EPOLL
    ss_.request_stop();
  }
  bool time_to_stop();
  int get_max_fd();
  void wake();
  RefPtr<ReadBuffer> get_reader(BorrowedFd fd);
  RefPtr<WriteBuffer> get_writer(BorrowedFd fd);
  std::pair<RefPtr<ReadBuffer>, RefPtr<WriteBuffer>> get_rw(BorrowedFd fd);

private:
  std::stop_source ss_;
  void clear(BorrowedFd fd, bool write);
  void setcb(BorrowedFd fd, bool write, WorkItem h);

#if USE_EPOLL
  static inline constexpr std::uint32_t epflags[2] = {EPOLLIN | EPOLLHUP |
                                                          EPOLLERR,
                                                      EPOLLOUT | EPOLLERR};

  struct FdPtr;
  struct FdState : BufHolder {
    using AtomicWorkItem = CpuHinted<std::atomic<WorkItem::value_type>>;
    enum Mode { kFree, kActive, kPoisoned, kLocked };
    std::atomic<Mode> mode_{kFree};
    std::atomic_uint32_t ready_{0};
    std::atomic_uint64_t generation_{0};
    // callbacks: [0] = reader, [1] = writer
    std::array<AtomicWorkItem, 2> callbacks_{};
#if X23_FD_TRACE
    MVar<std::string> info_;
#endif // X23_FD_TRACE

    FdState() noexcept = default;
    FdState(FdState &&other) noexcept
      : BufHolder(std::move(other))
#if X23_FD_TRACE
        ,
        info_(std::move(*other.info_.take()))
#endif // X23_FD_TRACE
    {
      copy_fields(other);
    }
    FdState &operator=(FdState &&other) noexcept
    {
      BufHolder::operator=(std::move(other));
      copy_fields(other);
      return *this;
    }
    Mode mode() const
    {
      for (;;) {
        if (Mode m = mode_; m != kLocked)
          return m;
        mode_.wait(kLocked, std::memory_order_relaxed);
      }
    }

    void copy_fields(const FdState &other)
    {
      mode_ = other.mode();
      ready_ = other.ready_.load();
      generation_ = other.generation_.load();
      for (size_t i = 0; i < callbacks_.size(); ++i) {
        callbacks_[i].value = other.callbacks_[i].value.load();
        callbacks_[i].cpuhint = other.callbacks_[i].cpuhint.load();
      }
    }
  };

  UniqueFd epollfd_;
  UniqueFd eventfd_;

  SharedLock resize_lock_{*core_map};
  std::atomic<FdState *> state_{nullptr};
  std::atomic_size_t state_size_{0};
  std::atomic_uint numcoro_{0};
  AutoSignalCbHandle sigcb_;

  struct FdPtr {
    FdState *p_;
    SharedLock::SharedHolder lk_;
    FdState *get() const { return p_; }
    FdState *operator->() const { return p_; }
  };
  FdPtr getfd(BorrowedFd fd);

  std::string showfd(const FdPtr &fdp);
  void debug_dump();

  void setmode(const FdPtr &fd, FdState::Mode mode) noexcept;
  void docb(const FdPtr &fdp, bool write)
  {
    using enum FdState::Mode;
    FdState::Mode mode = fdp->mode();
    if ((fdp->ready_ & epflags[write]) || mode != kActive)
      if (WorkItem wi = fdp->callbacks_[write].exchange({})) {
        --numcoro_;
        // Need to run in another thread in case the callback needs a
        // shared resize_lock_ and someone is trying to lock it
        // exclusively.
        pool_.make_callback(wi, mode == kActive ? 0 : EBADF);
      }
  }
  void docbs(const FdPtr &fdp)
  {
    docb(fdp, false);
    docb(fdp, true);
  }

#else  // !USE_EPOLL
  static inline constexpr short pollflags[2] = {POLLIN | POLLHUP | POLLERR,
                                                POLLOUT | POLLHUP | POLLERR};
  struct FdState : BufHolder {
    bool poisoned{false};
    uint64_t generation =
        std::chrono::steady_clock::now().time_since_epoch().count();
    std::array<WorkItem, 2> callbacks;
    short events() const
    {
      short ret = 0;
      for (size_t write = 0; write < 2; ++write)
        if (callbacks[write])
          ret |= pollflags[write];
      return ret;
    }
  };
  MVar<std::unordered_map<int, FdState>> state_;
  UniqueFd selfpipe_[2];

  std::vector<ThreadPool::Job> report_badfd(FdState &fds);
#endif // !USE_EPOLL
};

} // namespace detail

class CoroPoll : public detail::CoroPollImpl {
public:
  static constexpr bool kAllowRefPtrConversion = true;
  static inline std::atomic<bool> ignore_sigpipe{true};

  CoroPoll(ThreadPool &pool);
  [[nodiscard]] static std::expected<std::unique_ptr<CoroPoll>, Errno>
  try_make(ThreadPool &pool);
  ~CoroPoll();

  // Read len bytes from fd and append them to *out.  If full is true,
  // will only read less than n bytes if there is an EOF.  Otherwise,
  // if full is false, it will return however many bytes it got from
  // the first successful call to read.  If sync is true, then will
  // flush any delayed writes when the read buffer is empty.
  Async<std::expected<size_t, Errno>> read(BorrowedFd fd, Buf *out, size_t len,
                                           bool full = true,
                                           bool sync = false SLOC_DECL);

  // Write all of data to file descriptor fd.  The coroutine keeps
  // suspending itself until the entirety of data has been written or
  // an error occurs.  Always returns either data.size() or an Errno
  // other than EAGAIN.  No synchronization is performed, so calling
  // this concurrently in two threads will likely lead to a mishmash
  // of data.
  Async<std::expected<size_t, Errno>> write(BorrowedFd fd,
                                            BufView data SLOC_DECL);

  // Read up to len bytes into a caller-owned buffer, returning as
  // soon as any are available (0 means EOF).  Flushes delayed writes
  // like read() with sync set.  Unlike read() this is not a coroutine,
  // so awaiting it allocates nothing, but it cannot wait twice: after
  // a spurious wakeup it returns EAGAIN and the caller tries again.
  class ReadSome;
  [[nodiscard]] ReadSome read_some(BorrowedFd fd, void *buf, size_t len);

  // Asynchronous write.  Writes data to fd, but returns immediately
  // if some or all of the data will continue to be written in the
  // background.  Returns EINVAL if the file descriptor is poisoned,
  // but otherwise doesn't guarantee to return an error if the write
  // fails, as the write could happen after it returns.  Unlike write,
  // it is safe to call this function concurrently; the writes will be
  // sequenced one after the other.
  Errno awrite(BorrowedFd fd, Buf data);

  // Delayed write will enqueue data but not flush it until the next
  // write or unbuffered sread.  Like dwrite, multiple threads can
  // call this function simultaneously.
  Errno dwrite(BorrowedFd fd, Buf data);

  using CoroPollImpl::get_writer;

  // Accept a connection, suspending until one is available.
  // Close connections whose socket setup fails and keep accepting.
  template<typename Addr = std::nullptr_t>
  Async<std::expected<int, Errno>> accept(BorrowedFd lfd, Addr *addr = nullptr,
                                          socklen_t *addrlen = nullptr,
                                          bool close_on_exec = true SLOC_DECL)
  {
    while (!stop_requested()) {
      socklen_t ignoredlen;
      if constexpr (!std::same_as<decltype(addr), std::nullptr_t>) {
        if (!addrlen)
          addrlen = &ignoredlen;
        *addrlen = sizeof(*addr);
      }
      auto tok = read_clear(lfd);
#if HAVE_ACCEPT4
      UniqueFd fd(accept4(lfd.get(), reinterpret_cast<sockaddr *>(addr),
                          addrlen,
                          close_on_exec ? SOCK_NONBLOCK | SOCK_CLOEXEC
                                        : SOCK_NONBLOCK));
#else  // !HAVE_ACCEPT4
      UniqueFd fd(
          ::accept(lfd.get(), reinterpret_cast<sockaddr *>(addr), addrlen));
#endif // !HAVE_ACCEPT4
      if (fd) {
#if !HAVE_ACCEPT4
        if (try_set_nonblock(fd))
          continue;
        if (close_on_exec && fcntl(fd.get(), F_SETFD, FD_CLOEXEC) == -1)
          continue;
#endif
        if (try_set_nodelay(fd))
          continue;
        reset(fd);
        co_return fd.release();
      }
      if (Errno err{}; err != EAGAIN)
        co_return err;
      if (auto err = co_await read_wait(tok))
        co_return err;
    }
    co_return Errno{EBADF};
  }

  Async<std::expected<void, Errno>> connect(BorrowedFd fd, const sockaddr *sa,
                                            socklen_t len SLOC_DECL);
  Async<std::expected<void, Errno>>
  connect(BorrowedFd fd, const sockaddr_storage *ss SLOC_DECL)
  {
    return connect(fd, reinterpret_cast<const sockaddr *>(ss),
                   sockaddr_len(*ss) X23_IFTRACE(, sloc));
  }

  Async<std::expected<int, Errno>> tcpconnect(const sockaddr *sa,
                                              socklen_t len SLOC_DECL);
  Async<std::expected<int, Errno>>
  tcpconnect(const sockaddr_storage *ss SLOC_DECL)
  {
    return tcpconnect(reinterpret_cast<const sockaddr *>(ss),
                      sockaddr_len(*ss) X23_IFTRACE(, sloc));
  }

  // Connect and return a file descriptor or a system error.
  Async<std::expected<int, std::system_error>>
  tcpconnect(std::string host, std::string port SLOC_DECL);

protected:
  std::thread pollthread_;
  bool initialized_{};

  struct no_loop_thread {};
  CoroPoll(ThreadPool &pool, no_loop_thread);

  void loop();

  struct Unstarted {};
  CoroPoll(ThreadPool &pool, Unstarted) : CoroPollImpl(pool) {}
  [[nodiscard]] Errno try_init();
};

// Awaiter returned by CoroPoll::read_some().
class CoroPoll::ReadSome {
public:
  ReadSome(CoroPoll &cp, BorrowedFd fd, void *buf, size_t len) noexcept
    : cp_(cp), fd_(fd), buf_(buf), len_(len)
  {}
  ReadSome(const ReadSome &) = delete;

  bool await_ready();
  bool await_suspend(auto h SLOC_DECL)
  {
    suspended_ = true;
    cp_.read_wait(tok_, readable_);
    // Once readable_ knows about h, another thread can resume the
    // coroutine, so we must not touch *this after this call.
    return readable_.await_suspend(h SLOC_COMMA_VAR);
  }
  std::expected<size_t, Errno> await_resume();

private:
  std::expected<size_t, Errno> attempt();

  CoroPoll &cp_;
  BorrowedFd fd_;
  void *buf_;
  size_t len_;
  ReadToken tok_;
  RefPtr<detail::WriteBuffer> w_{nullptr};
  std::expected<size_t, Errno> res_;
  bool suspended_{false};
  Awaitable<Errno> readable_;
};

inline CoroPoll::ReadSome
CoroPoll::read_some(BorrowedFd fd, void *buf, size_t len)
{
  return ReadSome{*this, fd, buf, len};
}

namespace detail {
class WriteBuffer::Service {
public:
  [[nodiscard]]
  Service(WriteBuffer &wb, CoroPoll &cp, BorrowedFd fd)
    : wb_(&wb), cp_(&cp), fd_(fd), lk_(wb.service_lock_, std::defer_lock)
  {}

  Errno go();

private:
  WriteBuffer *wb_;
  CoroPoll *cp_;
  BorrowedFd fd_;
  std::unique_lock<TestLock> lk_;
  CoroPoll::WriteToken tok_;

  Service(Service &&) noexcept = default;
  bool work_needed()
  {
    if (wb_->want_write_)
      return true;
    lk_.unlock();
    return wb_->want_write_ && lk_.try_lock();
  }
  void get_work()
  {
    wb_->want_write_ = false;
    x23assert(wb_->work_.empty());
    wb_->writer_->swap(wb_->work_);
  }
  Errno write(BufVec &work);
  void dequeue(size_t n);
  static Detached worker(Service self);
};

inline Errno
WriteBuffer::flush(CoroPoll &cp, BorrowedFd fd)
{
  return Service{*this, cp, fd}.go();
}

} // namespace detail
} // namespace x23
