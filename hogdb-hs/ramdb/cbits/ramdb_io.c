/* Thin wrappers over the POSIX file calls ramdb needs.
 *
 * They exist so the Haskell side sees fixed-width argument types and never
 * calls a variadic function (open) through the FFI.  Every function returns
 * -1 and leaves errno set on failure, like the calls it wraps.
 */

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdint.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

/* Open flags, independent of the platform's O_* values. */
#define RAMDB_O_WRONLY 1
#define RAMDB_O_RDWR 2
#define RAMDB_O_CREAT 4
#define RAMDB_O_TRUNC 8
#define RAMDB_O_DIRECTORY 16

int ramdb_open(const char *path, int flags, int mode)
{
  int f = O_RDONLY;
  if (flags & RAMDB_O_WRONLY)
    f = O_WRONLY;
  if (flags & RAMDB_O_RDWR)
    f = O_RDWR;
  if (flags & RAMDB_O_CREAT)
    f |= O_CREAT;
  if (flags & RAMDB_O_TRUNC)
    f |= O_TRUNC;
  if (flags & RAMDB_O_DIRECTORY)
    f |= O_DIRECTORY;
#ifdef O_CLOEXEC
  f |= O_CLOEXEC;
#endif
  int fd;
  do {
    fd = open(path, f, (mode_t)mode);
  } while (fd == -1 && errno == EINTR);
  return fd;
}

int ramdb_close(int fd)
{
  return close(fd);
}

int64_t ramdb_read(int fd, void *buf, uint64_t len)
{
  ssize_t n;
  do {
    n = read(fd, buf, (size_t)len);
  } while (n == -1 && errno == EINTR);
  return (int64_t)n;
}

int64_t ramdb_write(int fd, const void *buf, uint64_t len)
{
  ssize_t n;
  do {
    n = write(fd, buf, (size_t)len);
  } while (n == -1 && errno == EINTR);
  return (int64_t)n;
}

int ramdb_fsync(int fd)
{
  int r;
  do {
    r = fsync(fd);
  } while (r == -1 && errno == EINTR);
  return r;
}

int ramdb_ftruncate(int fd, int64_t length)
{
  int r;
  do {
    r = ftruncate(fd, (off_t)length);
  } while (r == -1 && errno == EINTR);
  return r;
}

int ramdb_mkdir(const char *path, int mode)
{
  return mkdir(path, (mode_t)mode);
}

int ramdb_exists(const char *path)
{
  return access(path, F_OK);
}

int ramdb_unlink(const char *path)
{
  return unlink(path);
}

int ramdb_rename(const char *from, const char *to)
{
  return rename(from, to);
}

int ramdb_file_size(const char *path, int64_t *size)
{
  struct stat st;
  if (stat(path, &st) == -1)
    return -1;
  *size = (int64_t)st.st_size;
  return 0;
}
