#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>

#include "hogd/base/types.h"
#include "hogd/base/xdr_util.h"
#include "parallel.hh"
#include "x23/serialize.h"
#include "x23/vec.h"

namespace hogd {
namespace {

struct SizedBytes {
  size_t size;
  std::atomic<bool> *started{};
  std::atomic<bool> *release{};
  std::atomic<bool> *finished{};
};

void
xdr_serialize(auto &serializer, const SizedBytes &value)
{
  if (value.started) {
    value.started->store(true);
    while (!value.release->load()) {
      std::this_thread::yield();
    }
    value.finished->store(true);
  }
  const uint32_t payload = 0;
  serializer.putbytes(&payload, value.size);
}

TEST(ParallelBatchStatus, RoundTripsAndAppendsInOrder)
{
  ParallelBatch batch;
  const x23::XdrVec<uint32_t> first{1, 2}, second{3, 4};
  ASSERT_TRUE(try_t_to_parallel_batch(first, batch)());
  ASSERT_TRUE(try_append_to_parallel_batch(second, batch)());
  x23::XdrVec<uint32_t> decoded;
  ASSERT_TRUE(parallel_batch_to_t(batch, decoded, 4)());
  EXPECT_EQ(decoded, (x23::XdrVec<uint32_t>{1, 2, 3, 4}));
}

TEST(ParallelBatchStatus, ReplacementClearsExistingBatch)
{
  ParallelBatch batch;
  ASSERT_TRUE(try_t_to_parallel_batch(x23::XdrVec<uint32_t>{1}, batch)());
  ASSERT_TRUE(try_t_to_parallel_batch(x23::XdrVec<uint32_t>{}, batch)());
  EXPECT_TRUE(batch.xdr.empty());
  EXPECT_TRUE(batch.segment_tokens.empty());
  EXPECT_TRUE(batch.segment_bytes.empty());
}

TEST(ParallelBatchStatus, LengthErrorLeavesAppendDestinationUnchanged)
{
  ParallelBatch batch;
  ASSERT_TRUE(try_t_to_parallel_batch(x23::XdrVec<uint32_t>{7}, batch)());
  const ParallelBatch original = batch;
  const std::array oversized{
      SizedBytes{.size = sizeof(uint32_t)},
      SizedBytes{.size = size_t{UINT32_MAX} + 1},
  };
  auto result =
      try_append_to_parallel_batch(x23::span<const SizedBytes>(oversized),
                                   batch)();
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), x23::XdrErrorCode::kLengthExceeded);
  EXPECT_EQ(batch, original);
}

TEST(ParallelBatchStatus, FailureWaitsForOtherWorkers)
{
  std::atomic<bool> started{false}, release{false}, finished{false};
  const std::array values{
      SizedBytes{.size = size_t{UINT32_MAX} + 1},
      SizedBytes{
          .size = 0,
          .started = &started,
          .release = &release,
          .finished = &finished,
      },
  };
  ParallelBatch batch;
  auto pending =
      try_append_to_parallel_batch(x23::span<const SizedBytes>(values), batch);
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (!started.load() && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::yield();
  }
  EXPECT_TRUE(started.load());
  EXPECT_FALSE(pending.operator co_await().await_ready());
  release.store(true);
  auto result = pending();
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), x23::XdrErrorCode::kLengthExceeded);
  EXPECT_TRUE(finished.load());
  EXPECT_TRUE(batch.xdr.empty());
  EXPECT_TRUE(batch.segment_tokens.empty());
}

#ifdef __cpp_exceptions
TEST(ParallelBatchStatus, ThrowingWrapperReportsLengthError)
{
  const std::array values{SizedBytes{.size = size_t{UINT32_MAX} + 1}};
  ParallelBatch batch;
  EXPECT_THROW(append_to_parallel_batch(x23::span<const SizedBytes>(values),
                                        batch)(),
               x23::XdrLengthError);
}
#endif

} // namespace
} // namespace hogd
