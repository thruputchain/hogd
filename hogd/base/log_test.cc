#include "hogd/base/log.h"

#include <format>
#include <new>
#include <source_location>
#include <string>

#include <gtest/gtest.h>

#include "hogd/base/test_support/alloc_fault.h"
#include "x23/debug.h"
#include "x23/progname.h"
#include "x23/tests/death_test.h"

namespace hogd {
namespace {

TEST(LogTest, ConsoleLoggerWritesWithoutAllocating)
{
#if HOGD_SANITIZER_OWNS_OPERATOR_NEW
  GTEST_SKIP() << "the sanitizer runtime owns operator new";
#else
  ConsoleLogger logger(LogLevel::kInfo);
  int value = 42;
  testing::internal::CaptureStderr();
  {
    test::ScopedAllocationFailure fail_next_allocation(0);
    logger.vlog(LogLevel::kInfo, "value={}", std::source_location::current(),
                std::make_format_args(value));
    // Still armed, so the log allocated nothing.
    EXPECT_THROW(::operator delete(::operator new(1)), std::bad_alloc);
  }
  EXPECT_TRUE(testing::internal::GetCapturedStderr().ends_with("value=42\n"));
#endif
}

TEST(LogTest, ConsoleLoggerCutsLongRecords)
{
  ConsoleLogger logger(LogLevel::kInfo);
  std::string message(64 * 1024, 'x');
  testing::internal::CaptureStderr();
  logger.vlog(LogLevel::kInfo, "{}", std::source_location::current(),
              std::make_format_args(message));
  std::string record = testing::internal::GetCapturedStderr();
  EXPECT_LT(record.size(), message.size());
  EXPECT_TRUE(record.ends_with("x...\n"));
}

TEST(LogTest, PanicReportsWithoutAllocating)
{
#if HOGD_SANITIZER_OWNS_OPERATOR_NEW
  GTEST_SKIP() << "the sanitizer runtime owns operator new";
#else
  X23_EXPECT_DEATH(
      {
        test::ScopedAllocationFailure fail_next_allocation(0);
        panic("panic while allocation fails");
      },
      "panic while allocation fails");
#endif
}

TEST(LogTest, X23PanicReportsWithoutAllocating)
{
#if HOGD_SANITIZER_OWNS_OPERATOR_NEW
  GTEST_SKIP() << "the sanitizer runtime owns operator new";
#else
  // getprogname() allocates only on its first call.
  static_cast<void>(x23::getprogname());
  X23_EXPECT_DEATH(
      {
        test::ScopedAllocationFailure fail_next_allocation(0);
        x23::panic("x23 panic while allocation fails");
      },
      "PANIC: x23 panic while allocation fails");
#endif
}

} // namespace
} // namespace hogd
