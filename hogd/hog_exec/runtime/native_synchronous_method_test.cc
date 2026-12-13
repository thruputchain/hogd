#include <gtest/gtest.h>

// Root-invokes a native method whose body returns InvokeStatus<R> directly,
// so NativeContract::invoke runs it on the stack and no coroutine frame is
// allocated. These cases cover the wrapper's early exits, which return from
// decode_args before the body runs: the decode charge running out of gas and
// calldata that does not decode.

#include <algorithm>
#include <array>
#include <initializer_list>
#include <memory>
#include <span>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "ffi_enums.hh"
#include "hogd/base/network_config_params.h"
#include "hogd/base/types.h"
#include "hogd/hog_exec/common/status.h"
#include "hogd/hog_exec/components/contract_result.h"
#include "hogd/hog_exec/components/contract_trait.h"
#include "hogd/hog_exec/components/library_exception.hh"
#include "hogd/hog_exec/components/method_id.h"
#include "hogd/hog_exec/components/serialize_calldata.h"
#include "hogd/hog_exec/precompiles/native_contract_builder.h"
#include "hogd/hog_exec/runtime/native_contract_test_framework.h"
#include "hogd/hog_exec/runtime/native_runtime.h"
#include "hogd/hog_exec/runtime/runtime.h"
#include "transaction.hh"
#include "types.hh"
#include "x23/serialize_cxs.h"

namespace hogd {

namespace {

constexpr ContractAddress kSyncContractAddr =
    NativeContractTestFramework::make_contract_address(0);

struct SyncContract {
  constexpr static std::u8string_view kTraitName = u8"SyncContract";
  constexpr static std::u8string_view kVersion = u8"0.0.0";

  constexpr static auto kExportNames = std::array<std::u8string_view, 1>{
      u8"echo",
  };
  // sha256("SyncContract::0.0.0::<name>")[:8], as the SDK derives them.
  constexpr static auto kEntrypoints =
      std::array<MethodID, 1>{0x617c66c08839dff9ULL};
  constexpr static SerializationFormat kSerializationFormat =
      SerializationFormat::kTxs;

  using export_types = std::tuple<int32_t (*)(int32_t)>;
};

using sync_meta = ContractTraitMeta<SyncContract>;

std::unique_ptr<NativeContract>
make_sync_contract()
{
  NativeContractBuilder builder;
  builder.add<SyncContract, u8"echo">(
      [](int32_t value) -> InvokeStatus<int32_t> { return value; });
  return builder.build();
}

std::vector<uint8_t>
decoding_args_abort_bytes()
{
  LibraryExn exn(LibraryExn::kLibraryExnHandling);
  exn.handling() = HandlingError(HandlingError::kHandlingDecodingArgs);
  auto buf = x23::serialize_cxs(kLibraryExceptionSelector, exn);
  EXPECT_TRUE(buf.has_value());
  return buf.has_value() ? std::vector<uint8_t>(buf->begin(), buf->end())
                         : std::vector<uint8_t>{};
}

} // namespace

// NOLINTNEXTLINE(misc-use-internal-linkage)
class NativeSynchronousMethodTest : public ::testing::Test,
                                    public NativeContractTestFramework {
protected:
  void SetUp() override
  {
    auto contract_xdr = make_native_contract(0);
    write_contract(contract_xdr);
    write_deployment(kSyncContractAddr, contract_xdr);
    setup_grant_storage_token(kSyncContractAddr, 1'000'000'000);

    std::unordered_map<int32_t, std::unique_ptr<NativeContract>> contracts;
    contracts.emplace(0, make_sync_contract());
    context_ = std::make_unique<NativeContext>(std::move(contracts));
  }

  static std::vector<uint8_t> echo_calldata(int32_t value)
  {
    auto calldata = sync_meta::make_calldata<u8"echo">(value);
    return {calldata.begin(), calldata.end()};
  }

  // Root-invokes echo with `calldata` and `gas_limit`. Returns the root
  // result and the root frame's output.
  std::pair<InvokeResult, InvocationFrameOutput>
  run_echo(std::vector<uint8_t> const &calldata, GasAmount gas_limit)
  {
    Invocation invocation{.invoked_address = kSyncContractAddr,
                          .entrypoint = entrypoint_from_method_id(
                              sync_meta::method_id<u8"echo">()),
                          .gas_limit = gas_limit,
                          .calldata = {}};
    invocation.calldata.append(calldata.begin(), calldata.end());
    auto handler = make_new_system_call_handler(
        Transaction{.invocation = std::move(invocation),
                    .uniquifier = make_new_uniquifier()},
        *context_);
    auto res = handler.root_invoke()();
    return {res, handler.get_most_recent_frame_output()};
  }

  std::unique_ptr<RuntimeContext> context_;
};

// Control: with gas to spare, the body runs and its result is returned, and
// the frame paid at least the decode charge.
TEST_F(NativeSynchronousMethodTest, ReturnsTheBodysResult)
{
  auto const calldata = echo_calldata(41);
  auto [res, output] = run_echo(calldata, kDefaultMaxTxGas);
  ASSERT_TRUE(res.is_root_success());
  EXPECT_GE(res.gas_consumed_,
            NativeContractBuilder::decode_gas(calldata.size()));
  ASSERT_EQ(output.status_code(), InvocationFrameStatusCode::Return);
  auto const &buf = output.return_buffer();
  auto decoded = sync_meta::decode_return<u8"echo">(
      std::as_bytes(std::span(buf.data(), buf.size())), false);
  EXPECT_EQ(decoded, 41);
}

// A frame whose whole limit goes to the decode charge runs out of gas there,
// before the calldata is decoded or the body runs, and consumes its limit. An
// out-of-gas frame faults, and the root reports a faulted frame as
// Deterministic; the spent limit is what marks it as out of gas.
TEST_F(NativeSynchronousMethodTest, RunsOutOfGasAtTheDecodeCharge)
{
  auto const calldata = echo_calldata(41);
  GasAmount const gas_limit =
      NativeContractBuilder::decode_gas(calldata.size());
  auto [res, output] = run_echo(calldata, gas_limit);
  ASSERT_FALSE(res.is_root_success());
  EXPECT_EQ(res.result_.error().code(), InvokeErrorCode::Deterministic);
  EXPECT_EQ(output.status_code(), InvocationFrameStatusCode::Fault);
  EXPECT_EQ(res.gas_consumed_, gas_limit);
}

// Calldata that does not decode aborts the frame with
// LibraryExn::Handling(DecodingArgs), as an RV32 contract's entrypoint glue
// does, without running the body.
TEST_F(NativeSynchronousMethodTest, AbortsOnCalldataThatDoesNotDecode)
{
  auto const expected = decoding_args_abort_bytes();
  auto truncated = echo_calldata(41);
  ASSERT_FALSE(truncated.empty());
  truncated.pop_back();
  for (auto const &calldata : {truncated, std::vector<uint8_t>{}}) {
    auto [res, output] = run_echo(calldata, kDefaultMaxTxGas);
    EXPECT_GE(res.gas_consumed_,
              NativeContractBuilder::decode_gas(calldata.size()));
    ASSERT_EQ(output.status_code(), InvocationFrameStatusCode::Abort);
    auto const &buf = output.abort_buffer();
    EXPECT_TRUE(std::ranges::equal(buf, expected));
  }
}

} // namespace hogd
