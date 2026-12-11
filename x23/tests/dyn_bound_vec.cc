#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <tuple>
#include <utility>

#include <x23/dyn_bound_vec.h>
#include <x23/rpc_common.h>
#include <x23/serialize.h>
#include <x23/vec.h>

namespace x23 {

namespace {

std::atomic<std::uint32_t> limit{2};

using Bytes = Vec<std::uint8_t>;
using Bounded = DynBoundVec<Bytes, limit>;

static_assert(serializes_like<Bounded, XdrVec<Bytes>>);
static_assert(serializes_like<std::tuple<Bounded>, std::tuple<XdrVec<Bytes>>>);
static_assert(!serializes_like<Bounded, XdrVec<Bytes, 2>>);

Buf
wire_with_count(std::uint32_t n)
{
  XdrVec<Bytes> v(n);
  return serialize(v);
}

// Stands in for a generated proc_meta whose argument is an unbounded vector.
struct FakeProc {
  using arg_type = std::tuple<XdrVec<Bytes>>;
};

} // namespace

template<> struct rpc_decode_as<FakeProc> {
  using type = std::tuple<Bounded>;
  static FakeProc::arg_type to_args(type &&args)
  {
    return {std::move(std::get<0>(args))};
  }
};

namespace {

TEST(DynBoundVec, DecodeEnforcesTheCurrentLimit)
{
  limit = 2;
  Bounded v;
  deserialize(&v, BufViewEnd(wire_with_count(2)));
  EXPECT_EQ(v.size(), 2U);

  // Rejected from the length prefix alone: no element bytes follow it.
  auto prefix = serialize(std::uint32_t{3});
  EXPECT_THROW(deserialize(&v, BufViewEnd(prefix)), XdrLengthError);

  limit = 3;
  deserialize(&v, BufViewEnd(wire_with_count(3)));
  EXPECT_EQ(v.size(), 3U);
}

TEST(DynBoundVec, RpcArgsDecodeThroughTheServerType)
{
  limit = 2;
  FakeProc::arg_type args;
  decode_rpc_args<FakeProc>(&args, BufViewEnd(wire_with_count(2)));
  EXPECT_EQ(std::get<0>(args).size(), 2U);

  EXPECT_THROW(decode_rpc_args<FakeProc>(&args, BufViewEnd(wire_with_count(3))),
               XdrLengthError);
}

} // namespace

} // namespace x23
