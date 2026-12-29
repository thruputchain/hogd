// -*-C++-*-

#pragma once

#include <filesystem>
#include <span>
#include <utility>

#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

#include <x23/cleanup.h>
#include <x23/err.h>
#include <x23/utility.h>
#include <x23/vec.h>

namespace x23 {

template<is_bytevec BufT, typename Read = decltype(&::read)>
[[nodiscard]] std::expected<size_t, Errno>
read(BorrowedFd fd, BufT *buf, size_t len, Read readfn = &::read)
    requires requires(int f, void *b, size_t l) {
      { read(f, b, l) } -> std::convertible_to<ssize_t>;
    }
{
  size_t old_size = buf->size();
  std::expected<ssize_t, Errno> ret;
  buf->resize_and_overwrite(old_size + len, [fd = fd.get(), len, &readfn,
                                             old_size,
                                             &ret](auto *p, size_t count) {
    if (ssize_t n = (*readfn)(fd, p + old_size, len); n >= 0) {
      ret = n;
      return old_size + n;
    }
    ret = Errno{};
    return old_size;
  });
  return ret;
}

// Keep reading until you have read len bytes.  Returns ECONNRESET on
// a premature EOF.
template<is_bytevec BufT>
[[nodiscard]] std::expected<size_t, Errno>
fullread(BorrowedFd fd, BufT *buf, size_t len, bool eofok = false)
{
  size_t nread = 0;
  while (len) {
    auto r = read(fd, buf, len);
    if (!r)
      return r.error();
    if (!*r) {
      if (eofok)
        return nread;
      else
        return Errno{ECONNRESET};
    }
    nread += *r;
    len -= *r;
  }
  return nread;
}

struct SeekBounds {
  off_t cur;
  off_t end;
};
[[nodiscard]] std::expected<SeekBounds, Errno> seek_bounds(BorrowedFd fd);

template<is_bytevec BufT>
[[nodiscard]] std::expected<size_t, Errno>
readall(BorrowedFd fd, BufT *buf)
{
  if (auto sb = seek_bounds(fd);
      sb && sb->cur < sb->end &&
      std::cmp_less_equal(sb->end - sb->cur, buf->max_size() - buf->size()))
    // Files can shrink after seeking, so set eofok. Directory and pseudo-file
    // offsets need not be byte counts; ignore unusable bounds.
    return fullread(fd, buf, sb->end - sb->cur, true);

  size_t nread{};
  for (;;) {
    if (auto r = read(fd, buf, 4096UZ)) {
      if (!*r)
        return nread;
      nread += *r;
    }
    else
      return r.error();
  }
}

template<is_bytevec BufT = Str>
[[nodiscard]] std::expected<BufT, Errno>
readfile(std::filesystem::path p)
{
  UniqueFd fd(open(p.c_str(), O_RDONLY));
  if (!fd)
    return Errno{};
  BufT buf;
  return readall(fd, &buf).transform([&buf](size_t) { return std::move(buf); });
}

[[nodiscard]] std::expected<void, Errno> fullwrite(BorrowedFd fd, BufView buf);

// Writes every byte of `iov`, in order, with as few writev() calls as
// IOV_MAX allows. Consumes `iov`: entries are advanced past what has been
// written, so its contents are unspecified afterward.
[[nodiscard]] std::expected<void, Errno> fullwritev(BorrowedFd fd,
                                                    std::span<iovec> iov);

[[nodiscard]] std::expected<void, Errno>
writefile(const std::filesystem::path &p, BufView buf, bool sync = false,
          int mode = 0666);

} // namespace x23
