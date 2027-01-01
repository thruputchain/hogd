#pragma once

#include <ranges>

#include "hogd/base/log.h"
#include "hogd/base/xdr_util.h"
#include "parallel.hh"
#include "x23/async.h"

namespace hogd {

// Convenience overload for constructing valid test fixtures.
template<std::ranges::contiguous_range R>
[[nodiscard]] inline x23::Async<ParallelBatch>
t_to_parallel_batch(const R &objs)
{
  ParallelBatch batch;
  auto status = co_await t_to_parallel_batch(objs, batch);
  CHECK(status.has_value());
  co_return batch;
}

} // namespace hogd
