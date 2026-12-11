#include <gtest/gtest.h>

#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "contract.hh"
#include "ffi_enums.hh"
#include "hogd/base/network_config_params.h"
#include "hogd/base/types.h"
#include "hogd/crypto/crypto.h"
#include "hogd/hog_exec/common/status.h"
#include "hogd/hog_exec/components/contract_trait.h"
#include "hogd/hog_exec/components/execution_mode.h"
#include "hogd/hog_exec/components/serialize_calldata.h"
#include "hogd/hog_exec/precompiles/native_contract_builder.h"
#include "hogd/hog_exec/runtime/event_server_proxy.h"
#include "hogd/hog_exec/runtime/gas_cost_table.h"
#include "hogd/hog_exec/runtime/item/database_proxy.h"
#include "hogd/hog_exec/runtime/item/storage_snapshot_cache.h"
#include "hogd/hog_exec/runtime/native_contract_test_framework.h"
#include "hogd/hog_exec/runtime/native_runtime.h"
#include "hogd/hog_exec/runtime/native_syscall_context.h"
#include "hogd/hog_exec/runtime/runtime.h"
#include "hogd/hog_exec/runtime/syscall_handler.h"
#include "hogd/hog_exec/runtime/test_util/block_snapshot_server.h"
#include "hogd/hog_exec/runtime/test_util/test_event_aggregator.h"
#include "invoke_args.hh"
#include "invoke_flag.hh"
#include "precompiles.hh"
#include "rpc_types.hh"
#include "storage_item.hh"
#include "syscall.hh"
#include "syscall_error.hh"
#include "transaction.hh"
#include "types.hh"
#include "x23/async.h"
#include "x23/sockio.h"
#include "x23/vec.h"
#include "x23/x23.h"

namespace hogd {
// NOLINTBEGIN(bugprone-exception-escape)

// The mock serves a genesis tip at height 0, so the executing block is 1.
constexpr BlockExecutionContext kTestBlockExecution{
    .block_height = 1,
    .block_timepoint = 1'700'000'000,
};

// NOLINTNEXTLINE(misc-use-internal-linkage)
class NativeContractTest : public ::testing::Test {
protected:
  void SetUp() override
  {
    snapshot_server_.start_server(/*port=*/0);

    auto event_exec_port = event_server_exec_server_.start_server(0);

    db_proxy_ = std::make_unique<DatabaseProxy>(
        LocalMockDB{.read_port_number_ = snapshot_server_.port()});
    event_server_proxy_ = std::make_unique<EventServerProxy>(
        x23::HostPort{"localhost", event_exec_port});
    event_server_.open_block(0)();
  }

  BlockSnapshotServer snapshot_server_ = BlockSnapshotServer(/*block_id=*/0);
  TestEventAggregator event_server_;
  TestEventAggregatorExecServer event_server_exec_server_ =
      TestEventAggregatorExecServer(event_server_);

  std::unique_ptr<DatabaseProxy> db_proxy_;
  std::unique_ptr<EventServerProxy> event_server_proxy_;

  // The handler borrows tx.contracts_to_deploy for its whole lifetime, so the
  // fixture keeps every transaction alive here (call sites pass temporaries
  // freely). A deque so growth never moves earlier entries a live handler
  // still references.
  std::deque<Transaction> handler_txs_;

  SystemCallHandler make_handler(Transaction tx, StorageSnapshotCache &snapshot,
                                 BlockID block_id, TransactionID tx_id,
                                 RuntimeContext &runtime_context)
  {
    assert(db_proxy_ != nullptr);
    assert(event_server_proxy_ != nullptr);

    // None of these tests is about replay expiry, and a default-constructed
    // uniquifier expires at height 0. Leave an explicit choice alone.
    if (tx.uniquifier.block_expiry_height == 0) {
      tx.uniquifier.block_expiry_height = 1'000'000;
    }

    handler_txs_.push_back(std::move(tx));
    return SystemCallHandler(
        handler_txs_.back(), snapshot,
        PerTransactionDatabaseProxy(*db_proxy_, block_id, tx_id,
                                    snapshot.get_network_config_params()),
        PerTransactionEventServerProxy(*event_server_proxy_, block_id, tx_id),
        ProposalModeCtor{}, runtime_context);
  }
};

TEST_F(NativeContractTest, BasicInstantiate)
{
  StorageSnapshotCache snapshot(0, kTestBlockExecution, *db_proxy_);
  ASSERT_TRUE(snapshot.load_db_tip()().has_value());

  Contract contract(ContractType::kNative);
  contract.native_contract_id() =
      static_cast<HogexecPrecompiledNativeContracts>(0);

  auto make_context = []() -> std::unique_ptr<RuntimeContext> {
    std::unordered_map<Runtime::MethodID, NativeContract::function_t> fns_0;
    fns_0.emplace(0,
                  [](NativeSyscallContext & /*unused*/)
                      -> x23::Async<InvokeStatus<void>> {
                    co_return InvokeStatus<void>{};
                  });
    fns_0.emplace(1,
                  [](NativeSyscallContext & /*unused*/)
                      -> x23::Async<InvokeStatus<void>> {
                    co_return InvokeError{InvokeErrorCode::Deterministic};
                  });
    auto contract_0 = std::make_unique<NativeContract>(std::move(fns_0));

    // Invokes another contract, returns the error code of the other contract
    std::unordered_map<Runtime::MethodID, NativeContract::function_t> fns_1;
    fns_1.emplace(
        0, [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
          auto const &calldata = ctx.handler().get_calldata();

          if (calldata.size() !=
              sizeof(Runtime::MethodID) + sizeof(ContractAddress)) {
            co_return InvokeError{InvokeErrorCode::Deterministic};
          }
          Runtime::MethodID invoked_id =
              *reinterpret_cast<const Runtime::MethodID *>(calldata.data());
          ContractAddress invoked_addr;
          std::memcpy(invoked_addr.data(),
                      calldata.data() + sizeof(Runtime::MethodID),
                      invoked_addr.size());

          CopyableInvokeInputs inputs{
              .entrypoint_id = invoked_id,
              .gas_limit = std::numeric_limits<GasAmount>::max(),
              .flags = std::to_underlying(InvokeFlag::None),
          };
          auto invoke_res = co_await ctx.syscall<SyscallNo::kInvoke>(
              invoked_addr, std::span<const std::byte>{}, std::span<uint32_t>{},
              inputs, CopyableInvokeOutputs{});

          if (invoke_res) {
            co_return (invoke_res.value() ==
                       SyscallErrorCode::kSyscallErrorCodeNone)
                ? InvokeStatus<void>{}
                : InvokeError{InvokeErrorCode::Deterministic};
          }
          co_return InvokeError{InvokeErrorCode::Deterministic};
        });
    auto contract_1 = std::make_unique<NativeContract>(std::move(fns_1));

    std::unordered_map<int32_t, std::unique_ptr<NativeContract>> contract_map;
    contract_map.emplace(0, std::move(contract_0));
    contract_map.emplace(1, std::move(contract_1));
    return std::make_unique<NativeContext>(std::move(contract_map));
  };
  auto context = make_context();

  // Register the contract in the snapshot so make_new_runtime can resolve
  // it: initial validation now refuses any non-rv32 attachment, so a native
  // contract can no longer ride in via contracts_to_deploy.
  snapshot_server_->impl()->setup_create_contract(contract);

  SystemCallHandler handler =
      make_handler(Transaction{}, snapshot, 0, 0, *context);

  auto deployed_contract_hash = DeployedContractHash{
      .hash = sha256(contract),
      .contract_size = 0,
      .contract_type = ContractType::kNative,
  };

  // Built directly, not through an invoke, so pay for the load it makes.
  ASSERT_TRUE(handler
                  .pay_for_code_load(deployed_contract_hash.hash,
                                     std::numeric_limits<GasAmount>::max())
                  .has_value());
  auto runtime_res =
      context->make_new_runtime(deployed_contract_hash, &handler)();
  ASSERT_TRUE(runtime_res.has_value());
  auto runtime = std::move(runtime_res.value());
  ASSERT_TRUE(runtime != nullptr);

  auto res = runtime->invoke(0, UINT64_MAX)();

  ASSERT_TRUE(res.result_);

  res = runtime->invoke(1, UINT64_MAX)();

  ASSERT_FALSE(res.result_);
  ASSERT_EQ(res.result_.error(), InvokeErrorCode::Deterministic);
}

namespace {

// Distinct deployment addresses for multi-contract tests that do not use
// NativeContractTestFramework::make_contract_address.
constexpr ContractAddress
test_contract_address(uint8_t tag)
{
  ContractAddress a{};
  a[0] = tag;
  return a;
}

} // namespace

// add() refuses argument types whose decode cost decode_gas would undercharge:
// long vectors of elements that can each encode in a byte or two.
namespace dense_vector_guard {
using detail::kArgsHaveDenseVector;
constexpr uint32_t kUnbounded = UINT32_MAX;
using Address = std::array<uint8_t, 32>;

static_assert(kArgsHaveDenseVector<std::tuple<x23::Vec<uint32_t, kUnbounded>>>);
static_assert(kArgsHaveDenseVector<std::tuple<x23::Vec<bool, kUnbounded>>>);
static_assert(
    kArgsHaveDenseVector<std::tuple<x23::Vec<x23::Ptr<uint64_t>, kUnbounded>>>);
static_assert(kArgsHaveDenseVector<
              std::tuple<x23::Vec<x23::Vec<uint8_t, kUnbounded>, kUnbounded>>>);
static_assert(kArgsHaveDenseVector<
              std::tuple<x23::Vec<std::tuple<int64_t, uint64_t>, kUnbounded>>>);
// Found below the top level too.
static_assert(
    kArgsHaveDenseVector<
        std::tuple<uint32_t, std::tuple<Address, x23::Vec<uint64_t, 65>>>>);

static_assert(!kArgsHaveDenseVector<std::tuple<>>);
static_assert(!kArgsHaveDenseVector<std::tuple<uint32_t, Address>>);
static_assert(!kArgsHaveDenseVector<std::tuple<x23::Vec<uint8_t, kUnbounded>>>);
static_assert(!kArgsHaveDenseVector<std::tuple<x23::Vec<Address, kUnbounded>>>);
static_assert(!kArgsHaveDenseVector<std::tuple<x23::Vec<uint64_t, 64>>>);
static_assert(
    !kArgsHaveDenseVector<std::tuple<
        x23::Vec<std::tuple<Address, uint64_t, x23::Vec<uint8_t, kUnbounded>>,
                 kUnbounded>>>);
} // namespace dense_vector_guard

// Every NativeContractBuilder frame pays to decode its calldata before its
// body runs: the consumers here take a 4-byte u32, the callers no arguments.
constexpr GasAmount kDecodeU32Gas = NativeContractBuilder::decode_gas(4);
constexpr GasAmount kDecodeNoArgsGas = NativeContractBuilder::decode_gas(0);
constexpr GasAmount kContractLoadGas =
    NativeContractTestFramework::kContractLoadGas;

TEST_F(NativeContractTest, GasCostsAccumulate)
{
  // Verifies that gas spent in nested invocations is charged to the root
  // transaction: a leaf contract consumes configurable gas; a middle contract
  // invokes the leaf three times (100, 200, 150) and checks each delta; an
  // entry contract invokes the middle once and checks that the nested total
  // (450) matches the gas consumed for that subtree. The three roles are
  // deployed as separate native contracts at separate addresses.

  constexpr static ContractAddress kAddressConsumer = test_contract_address(0);
  constexpr static ContractAddress kAddressMiddle = test_contract_address(1);
  constexpr static ContractAddress kAddressEntry = test_contract_address(2);

  NativeContractBuilder builder_consumer;
  builder_consumer.add<NativeContractBuilder::kDefaultSerializationFormat>(
      0,
      [](NativeSyscallContext &runtime,
         uint32_t test_amount) -> x23::Async<InvokeStatus<int32_t>> {
        if (!runtime.consume_gas(test_amount)) {
          co_return InvokeError{InvokeErrorCode::OutOfGas};
        }
        co_return 0;
      });

  NativeContractBuilder builder_middle;
  builder_middle.add<NativeContractBuilder::kDefaultSerializationFormat>(
      0, [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<int32_t>> {
        // Invoke consumer method 0 three times, with various gas costs
        auto r1 = co_await
            [&]() -> x23::Async<
                      std::pair<HostFnStatus<SyscallErrorCode>, GasAmount>> {
          auto gas_before = ctx.gas_remaining();
          CopyableInvokeInputs inputs{
              .entrypoint_id = 0,
              .gas_limit = UINT64_MAX,
              .flags = std::to_underlying(InvokeFlag::None),
          };
          auto r = co_await ctx.syscall<SyscallNo::kInvoke>(
              kAddressConsumer,
              Serializer<NativeContractBuilder::kDefaultSerializationFormat>::
                  serialize<uint32_t>(100)
                      .value(),
              std::span<uint32_t>{}, inputs, CopyableInvokeOutputs{});
          co_return std::pair{r, gas_before - ctx.gas_remaining()};
        }();
        auto const &[r1_status, g1] = r1;
        if (!r1_status.has_value()) {
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }
        if (g1 != kContractLoadGas + 100 + kSyscallBaseCost + kDecodeU32Gas) {
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }

        auto r2 = co_await
            [&]() -> x23::Async<
                      std::pair<HostFnStatus<SyscallErrorCode>, GasAmount>> {
          auto gas_before = ctx.gas_remaining();
          CopyableInvokeInputs inputs{
              .entrypoint_id = 0,
              .gas_limit = UINT64_MAX,
              .flags = std::to_underlying(InvokeFlag::None),
          };
          auto r = co_await ctx.syscall<SyscallNo::kInvoke>(
              kAddressConsumer,
              Serializer<NativeContractBuilder::kDefaultSerializationFormat>::
                  serialize<uint32_t>(200)
                      .value(),
              std::span<uint32_t>{}, inputs, CopyableInvokeOutputs{});
          co_return std::pair{r, gas_before - ctx.gas_remaining()};
        }();
        auto const &[r2_status, g2] = r2;
        if (!r2_status.has_value()) {
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }
        if (g2 != 200 + kSyscallBaseCost + kDecodeU32Gas) {
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }

        auto r3 = co_await
            [&]() -> x23::Async<
                      std::pair<HostFnStatus<SyscallErrorCode>, GasAmount>> {
          auto gas_before = ctx.gas_remaining();
          CopyableInvokeInputs inputs{
              .entrypoint_id = 0,
              .gas_limit = UINT64_MAX,
              .flags = std::to_underlying(InvokeFlag::None),
          };
          auto r = co_await ctx.syscall<SyscallNo::kInvoke>(
              kAddressConsumer,
              Serializer<NativeContractBuilder::kDefaultSerializationFormat>::
                  serialize<uint32_t>(150)
                      .value(),
              std::span<uint32_t>{}, inputs, CopyableInvokeOutputs{});
          co_return std::pair{r, gas_before - ctx.gas_remaining()};
        }();
        auto const &[r3_status, g3] = r3;
        if (!r3_status.has_value()) {
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }
        if (g3 != 150 + kSyscallBaseCost + kDecodeU32Gas) {
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }

        co_return 0;
      });

  NativeContractBuilder builder_entry;
  builder_entry.add<NativeContractBuilder::kDefaultSerializationFormat>(
      0, [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<int32_t>> {
        auto r = co_await
            [&]() -> x23::Async<
                      std::pair<HostFnStatus<SyscallErrorCode>, GasAmount>> {
          auto gas_before = ctx.gas_remaining();
          CopyableInvokeInputs inputs{
              .entrypoint_id = 0,
              .gas_limit = UINT64_MAX,
              .flags = std::to_underlying(InvokeFlag::None),
          };
          auto invoke_status = co_await ctx.syscall<SyscallNo::kInvoke>(
              kAddressMiddle, std::span<const std::byte>{},
              std::span<uint32_t>{}, inputs, CopyableInvokeOutputs{});
          co_return std::pair{invoke_status, gas_before - ctx.gas_remaining()};
        }();
        auto const &[invoke_status, g] = r;
        if (!invoke_status.has_value()) {
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }
        if (g != (2 * kContractLoadGas) + 100 + 200 + 150 +
                     (4 * kSyscallBaseCost) + (3 * kDecodeU32Gas) +
                     kDecodeNoArgsGas) {
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }

        co_return 0;
      });

  std::unordered_map<int32_t, std::unique_ptr<NativeContract>> contract_map;
  contract_map.emplace(0, builder_consumer.build());
  contract_map.emplace(1, builder_middle.build());
  contract_map.emplace(2, builder_entry.build());

  auto runtime_context =
      std::make_unique<NativeContext>(std::move(contract_map));

  StorageSnapshotCache snapshot(0, kTestBlockExecution, *db_proxy_);
  ASSERT_TRUE(snapshot.load_db_tip()().has_value());

  ContractAddress const deployment_addrs[] = {kAddressConsumer, kAddressMiddle,
                                              kAddressEntry};
  for (int32_t i = 0; i < 3; ++i) {
    Contract contract(ContractType::kNative);
    contract.native_contract_id() =
        static_cast<HogexecPrecompiledNativeContracts>(i);
    snapshot_server_->impl()->setup_create_contract(contract);
    snapshot_server_->impl()->setup_create_deployment(
        deployment_addrs[i],
        DeployedContractHash{.hash = sha256(contract),
                             .contract_size = 0,
                             .contract_type = contract.contract_type()});
  }

  SystemCallHandler handler = make_handler(
      Transaction{
          .invocation =
              {
                  .invoked_address = kAddressEntry,
                  .entrypoint = entrypoint_from_method_id(0),
                  .gas_limit = kDefaultMaxTxGas,
                  .calldata = {},
              },
      },
      snapshot, 0, 0, *runtime_context);

  auto res = handler.root_invoke()();
  ASSERT_TRUE(res.result_);
  ASSERT_EQ(res.gas_consumed_,
            (3 * kContractLoadGas) + 100 + 200 + 150 + (4 * kSyscallBaseCost) +
                (3 * kDecodeU32Gas) + (2 * kDecodeNoArgsGas));
}

TEST_F(NativeContractTest, GasCostsAtBoundary)
{
  // A child that pays its decode then consumes 255 fits a limit one above that;
  // a limit of exactly that runs out of gas and is charged in full. The first
  // child also pays out of its limit for loading the consumer's contract.

  constexpr static ContractAddress kAddressConsumer = test_contract_address(0);
  constexpr static ContractAddress kAddressEntry = test_contract_address(1);

  NativeContractBuilder builder_consumer;
  builder_consumer.add<SerializationFormat::kTxs>(
      0,
      [](NativeSyscallContext &runtime,
         uint32_t test_amount) -> x23::Async<InvokeStatus<int32_t>> {
        if (!runtime.consume_gas(test_amount)) {
          co_return InvokeError{InvokeErrorCode::OutOfGas};
        }
        co_return 0;
      });

  NativeContractBuilder builder_entry;
  builder_entry.add<NativeContractBuilder::kDefaultSerializationFormat>(
      0, [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<int32_t>> {
        CopyableInvokeInputs inputs{
            .entrypoint_id = 0,
            .gas_limit = kContractLoadGas + kDecodeU32Gas + 256,
            .flags = std::to_underlying(InvokeFlag::None),
        };
        auto invoke_status = co_await ctx.syscall<SyscallNo::kInvoke>(
            kAddressConsumer, Calldata{0x00, 0x00, 0x00, 0xFF},
            std::span<uint32_t>{}, inputs, CopyableInvokeOutputs{});
        if (!invoke_status.has_value()) {
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }

        CopyableInvokeInputs inputs2{
            .entrypoint_id = 0,
            .gas_limit = kDecodeU32Gas + 255,
            .flags = std::to_underlying(InvokeFlag::None),
        };
        CopyableInvokeOutputs outputs2{};
        invoke_status = co_await ctx.syscall<SyscallNo::kInvoke>(
            kAddressConsumer, Calldata{0x00, 0x00, 0x00, 0xFF},
            std::span<uint32_t>{}, inputs2, outputs2);
        // A child frame that traps / runs out of gas now returns
        // kSyscallErrorCodeNone with frame_status == Fault.
        if (!invoke_status.has_value() ||
            invoke_status.value() != SyscallErrorCode::kSyscallErrorCodeNone ||
            outputs2.frame_status != InvocationFrameStatusCode::Fault) {
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }

        co_return InvokeStatus<int32_t>{};
      });

  std::unordered_map<int32_t, std::unique_ptr<NativeContract>> contract_map;
  contract_map.emplace(0, builder_consumer.build());
  contract_map.emplace(1, builder_entry.build());

  auto runtime_context =
      std::make_unique<NativeContext>(std::move(contract_map));

  StorageSnapshotCache snapshot(0, kTestBlockExecution, *db_proxy_);
  ASSERT_TRUE(snapshot.load_db_tip()().has_value());

  ContractAddress const deployment_addrs[] = {kAddressConsumer, kAddressEntry};
  for (int32_t i = 0; i < 2; ++i) {
    Contract contract(ContractType::kNative);
    contract.native_contract_id() =
        static_cast<HogexecPrecompiledNativeContracts>(i);
    snapshot_server_->impl()->setup_create_contract(contract);
    snapshot_server_->impl()->setup_create_deployment(
        deployment_addrs[i],
        DeployedContractHash{.hash = sha256(contract),
                             .contract_size = 0,
                             .contract_type = contract.contract_type()});
  }

  SystemCallHandler handler = make_handler(
      Transaction{
          .invocation =
              {
                  .invoked_address = kAddressEntry,
                  .entrypoint = entrypoint_from_method_id(0),
                  .gas_limit = kDefaultMaxTxGas,
                  .calldata = {},
              },
      },
      snapshot, 0, 0, *runtime_context);

  auto res = handler.root_invoke()();
  ASSERT_TRUE(res.result_);
  // Both contracts' loads, each child's decode plus 255, each invoke's
  // crossing, and the entry's own decode.
  ASSERT_EQ(res.gas_consumed_, (2 * kContractLoadGas) +
                                   (2 * (kDecodeU32Gas + 255)) +
                                   (2 * kSyscallBaseCost) + kDecodeNoArgsGas);
}

// NativeContract::invoke error-precedence lattice at exact gas exhaustion
// (gas_consumed == gas_limit): a fn returning success is upgraded to
// OutOfGas (frame Fault), while fn-returned Abandon / ValidationFailure /
// Unrecoverable pass through unchanged -- they must never be downgraded into
// a parent-catchable frame Fault by the exact-exhaustion upgrade.
TEST_F(NativeContractTest, ExactGasExhaustionErrorPrecedence)
{
  constexpr static ContractAddress kAddressConsumer = test_contract_address(0);
  constexpr static ContractAddress kAddressEntry = test_contract_address(1);
  // The child pays its decode, then consumes the remaining 256 exactly.
  constexpr static uint64_t kChildGas = kDecodeU32Gas + 256;
  // 256 as the kTxs-encoded big-endian u32 calldata.
  static const Calldata kAmount{0x00, 0x00, 0x01, 0x00};

  NativeContractBuilder builder_consumer;
  builder_consumer.add<SerializationFormat::kTxs>(
      0,
      [](NativeSyscallContext &runtime,
         uint32_t test_amount) -> x23::Async<InvokeStatus<int32_t>> {
        // Exhaust the limit exactly, then report success.
        std::ignore = runtime.consume_gas(test_amount);
        co_return 0;
      });
  builder_consumer.add<SerializationFormat::kTxs>(
      1,
      [](NativeSyscallContext &runtime,
         uint32_t test_amount) -> x23::Async<InvokeStatus<int32_t>> {
        std::ignore = runtime.consume_gas(test_amount);
        co_return InvokeError{InvokeErrorCode::Abandon};
      });
  builder_consumer.add<SerializationFormat::kTxs>(
      2,
      [](NativeSyscallContext &runtime,
         uint32_t test_amount) -> x23::Async<InvokeStatus<int32_t>> {
        std::ignore = runtime.consume_gas(test_amount);
        co_return InvokeError{InvokeErrorCode::ValidationFailure};
      });
  builder_consumer.add<SerializationFormat::kTxs>(
      3,
      [](NativeSyscallContext &runtime,
         uint32_t test_amount) -> x23::Async<InvokeStatus<int32_t>> {
        std::ignore = runtime.consume_gas(test_amount);
        co_return InvokeError{InvokeErrorCode::Unrecoverable};
      });

  NativeContractBuilder builder_entry;
  builder_entry.add<NativeContractBuilder::kDefaultSerializationFormat>(
      0, [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<int32_t>> {
        auto invoke_consumer = [&](Runtime::MethodID method,
                                   GasAmount gas_limit,
                                   CopyableInvokeOutputs &outputs)
            -> x23::Async<HostFnStatus<SyscallErrorCode>> {
          CopyableInvokeInputs inputs{
              .entrypoint_id = method,
              .gas_limit = gas_limit,
              .flags = std::to_underlying(InvokeFlag::None),
          };
          co_return co_await ctx.syscall<SyscallNo::kInvoke>(
              kAddressConsumer, kAmount, std::span<uint32_t>{}, inputs,
              outputs);
        };

        // Success at exact exhaustion: upgraded to OutOfGas -> frame Fault.
        // The first child also pays for loading the consumer's contract.
        CopyableInvokeOutputs success_outputs{};
        auto success = co_await invoke_consumer(0, kContractLoadGas + kChildGas,
                                                success_outputs);
        if (!success.has_value() ||
            success.value() != SyscallErrorCode::kSyscallErrorCodeNone ||
            success_outputs.frame_status != InvocationFrameStatusCode::Fault) {
          ADD_FAILURE() << "success at exact gas exhaustion must become an "
                           "OutOfGas frame Fault";
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }

        // Fatal codes at exact exhaustion stay themselves: the syscall
        // errors, no frame Fault is reported.
        CopyableInvokeOutputs fatal_outputs{};
        auto abandon = co_await invoke_consumer(1, kChildGas, fatal_outputs);
        if (abandon.has_value() ||
            abandon.error() != HostFnError{HostFnErrorCode::Abandon}) {
          ADD_FAILURE() << "Abandon at exact gas exhaustion must stay Abandon";
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }
        auto validation = co_await invoke_consumer(2, kChildGas, fatal_outputs);
        if (validation.has_value() ||
            validation.error() !=
                HostFnError{HostFnErrorCode::ValidationFailure}) {
          ADD_FAILURE() << "ValidationFailure at exact gas exhaustion must "
                           "stay ValidationFailure";
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }
        auto unrecoverable =
            co_await invoke_consumer(3, kChildGas, fatal_outputs);
        if (unrecoverable.has_value() ||
            unrecoverable.error() !=
                HostFnError{HostFnErrorCode::Unrecoverable}) {
          ADD_FAILURE() << "Unrecoverable at exact gas exhaustion must stay "
                           "Unrecoverable";
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }
        co_return InvokeStatus<int32_t>{};
      });

  std::unordered_map<int32_t, std::unique_ptr<NativeContract>> contract_map;
  contract_map.emplace(0, builder_consumer.build());
  contract_map.emplace(1, builder_entry.build());

  auto runtime_context =
      std::make_unique<NativeContext>(std::move(contract_map));

  StorageSnapshotCache snapshot(0, kTestBlockExecution, *db_proxy_);
  ASSERT_TRUE(snapshot.load_db_tip()().has_value());

  ContractAddress const deployment_addrs[] = {kAddressConsumer, kAddressEntry};
  for (int32_t i = 0; i < 2; ++i) {
    Contract contract(ContractType::kNative);
    contract.native_contract_id() =
        static_cast<HogexecPrecompiledNativeContracts>(i);
    snapshot_server_->impl()->setup_create_contract(contract);
    snapshot_server_->impl()->setup_create_deployment(
        deployment_addrs[i],
        DeployedContractHash{.hash = sha256(contract),
                             .contract_size = 0,
                             .contract_type = contract.contract_type()});
  }

  SystemCallHandler handler = make_handler(
      Transaction{
          .invocation =
              {
                  .invoked_address = kAddressEntry,
                  .entrypoint = entrypoint_from_method_id(0),
                  .gas_limit = kDefaultMaxTxGas,
                  .calldata = {},
              },
      },
      snapshot, 0, 0, *runtime_context);

  auto res = handler.root_invoke()();
  ASSERT_TRUE(res.result_);
}

namespace {
auto
make_bytestring(std::string_view str)
{
  Bytestring bytestring;
  bytestring.resize_uninitialized(str.size());
  std::memcpy(bytestring.data(), str.data(), str.size());
  return bytestring;
}
} // namespace

TEST_F(NativeContractTest, LazyLoadingBytestring)
{
  // Test to verify that items are loaded lazily
  NativeContractBuilder builder;
  ContractAddress address{};
  constexpr static StorageKeyContractData kBadKey{};
  StorageKey bad_full_key(StorageKeyType::ContractData);
  bad_full_key.contract_data_key() = kBadKey;

  builder.add<NativeContractBuilder::kDefaultSerializationFormat>(
      0, [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
        auto bstring = make_bytestring("bad");
        // comment this set_bytestring to verify that the test framework
        // does, in fact, throw errors if you get_bytestring from the snapshot
        auto res = co_await ctx.syscall<SyscallNo::kBytestringSet>(
            kBadKey, std::as_bytes(std::span(bstring)));
        if (!res.has_value() ||
            res.value() != SyscallErrorCode::kSyscallErrorCodeNone) {
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }

        // This would have failed if the bytestring was not loaded lazily:
        // we're getting the bytestring from the prior write, not the snapshot
        Bytestring read_back;
        read_back.resize(bstring.size());
        RuntimeMemoryLength written_len = 0;
        auto r2 = co_await ctx.syscall<SyscallNo::kBytestringGet>(
            kBadKey, std::as_writable_bytes(std::span(read_back)), written_len);
        if (!r2.has_value() ||
            r2.value() != SyscallErrorCode::kSyscallErrorCodeNone) {
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }
        if (written_len != bstring.size() || read_back != bstring) {
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }
        co_return InvokeStatus<void>{};
      });
  builder.add<NativeContractBuilder::kDefaultSerializationFormat>(
      1, [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
        std::vector<uint8_t> bstring(100);
        RuntimeMemoryLength written_len = 0;
        auto res = co_await ctx.syscall<SyscallNo::kBytestringGet>(
            kBadKey, std::as_writable_bytes(std::span(bstring)), written_len);
        // This test should fail because it accesses the bytestring the server
        // is configured to co_return an unrecoverable error on
        if (res.has_value() ||
            res.error().code() != HostFnErrorCode::Unrecoverable) {
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }
        co_return InvokeStatus<void>{};
      });

  auto native_contract = builder.build();

  std::unordered_map<int32_t, std::unique_ptr<NativeContract>> contract_map;
  contract_map.emplace(0, std::move(native_contract));

  auto runtime_context =
      std::make_unique<NativeContext>(std::move(contract_map));

  StorageSnapshotCache snapshot(0, kTestBlockExecution, *db_proxy_);
  ASSERT_TRUE(snapshot.load_db_tip()().has_value());

  Contract contract(ContractType::kNative);
  contract.native_contract_id() =
      static_cast<HogexecPrecompiledNativeContracts>(0);

  snapshot_server_->impl()->setup_create_contract(contract);
  snapshot_server_->impl()->setup_create_deployment(
      address, DeployedContractHash{.hash = sha256(contract),
                                    .contract_size = 0,
                                    .contract_type = contract.contract_type()});
  snapshot_server_->impl()->setup_ban_item(
      AddressAndKey{.address = address, .key = bad_full_key});

  SystemCallHandler handler = make_handler(
      Transaction{
          .invocation =
              {
                  .invoked_address = address,
                  .entrypoint = entrypoint_from_method_id(0),
                  .gas_limit = kDefaultMaxTxGas,
                  .calldata = {},
              },

      },
      snapshot, 0, 0, *runtime_context);

  auto res = handler.root_invoke()();
  ASSERT_TRUE(res.is_root_success());

  SystemCallHandler handler2 = make_handler(
      Transaction{
          .invocation =
              {
                  .invoked_address = address,
                  .entrypoint = entrypoint_from_method_id(1),
                  .gas_limit = kDefaultMaxTxGas,
                  .calldata = {},
              },
      },
      snapshot, 0, 0, *runtime_context);
  res = handler2.root_invoke()();
  ASSERT_TRUE(res.is_root_success());
}

TEST_F(NativeContractTest, LazyLoadingNNInt)
{
  // Test to verify that items are loaded lazily
  ContractAddress address{};
  constexpr static StorageKeyContractData kBadKey{};

  StorageKey bad_full_key(StorageKeyType::ContractData);
  bad_full_key.contract_data_key() = kBadKey;

  auto make_context = []() -> std::unique_ptr<RuntimeContext> {
    NativeContractBuilder builder;

    builder.add<NativeContractBuilder::kDefaultSerializationFormat>(
        0, [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
          // get_nnint() with force_load_from_snapshot=false from clean state
          // should not query db
          int128_t current_set = 0;
          bool current_set_opt = false;
          int128_t current_add = 0;
          auto r0 = co_await ctx.syscall<SyscallNo::kNonnegativeIntGet>(
              kBadKey, false, current_set, current_set_opt, current_add);
          if (!r0.has_value() ||
              r0.value() != SyscallErrorCode::kSyscallErrorCodeNone ||
              current_set_opt) {
            co_return InvokeError{InvokeErrorCode::Deterministic};
          }

          // add ops shouldn't query db
          auto r = co_await ctx.syscall<SyscallNo::kNonnegativeIntSetAdd>(
              kBadKey, static_cast<int128_t const *>(nullptr), int128_t{100});
          if (!r.has_value() ||
              r.value() != SyscallErrorCode::kSyscallErrorCodeNone) {
            co_return InvokeError{InvokeErrorCode::Deterministic};
          }

          auto r2 = co_await ctx.syscall<SyscallNo::kNonnegativeIntSetAdd>(
              kBadKey, static_cast<int128_t const *>(nullptr), int128_t{-200});
          if (!r2.has_value() ||
              r2.value() != SyscallErrorCode::kSyscallErrorCodeNone) {
            co_return InvokeError{InvokeErrorCode::Deterministic};
          }

          // assert that get_nnint() without a load doesn't query db
          auto r3 = co_await ctx.syscall<SyscallNo::kNonnegativeIntGet>(
              kBadKey, false, current_set, current_set_opt, current_add);
          if (!r3.has_value() ||
              r3.value() != SyscallErrorCode::kSyscallErrorCodeNone) {
            co_return InvokeError{InvokeErrorCode::Deterministic};
          }
          if (current_set_opt) {
            co_return InvokeError{InvokeErrorCode::Deterministic};
          }
          co_return InvokeStatus<void>{};
        });

    builder.add<NativeContractBuilder::kDefaultSerializationFormat>(
        1, [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
          int128_t set_value = 100;
          auto r = co_await ctx.syscall<SyscallNo::kNonnegativeIntSetAdd>(
              kBadKey, &set_value, int128_t{200});
          if (!r.has_value() ||
              r.value() != SyscallErrorCode::kSyscallErrorCodeNone) {
            co_return InvokeError{InvokeErrorCode::Deterministic};
          }

          // assert that get_nnint() after a set doesn't query db, even with
          // force_load_from_snapshot=true
          int128_t current_set = 0;
          bool current_set_opt = false;
          int128_t current_add = 0;
          auto r2 = co_await ctx.syscall<SyscallNo::kNonnegativeIntGet>(
              kBadKey, true, current_set, current_set_opt, current_add);
          if (!r2.has_value() ||
              r2.value() != SyscallErrorCode::kSyscallErrorCodeNone) {
            co_return InvokeError{InvokeErrorCode::Deterministic};
          }
          if (!current_set_opt) {
            co_return InvokeError{InvokeErrorCode::Deterministic};
          }

          // get_nnint() after a set with force_load_from_snapshot=false should
          // co_return the set value if it exists
          auto r3 = co_await ctx.syscall<SyscallNo::kNonnegativeIntGet>(
              kBadKey, false, current_set, current_set_opt, current_add);
          if (!r3.has_value() ||
              r3.value() != SyscallErrorCode::kSyscallErrorCodeNone) {
            co_return InvokeError{InvokeErrorCode::Deterministic};
          }
          if (!current_set_opt) {
            co_return InvokeError{InvokeErrorCode::Deterministic};
          }

          co_return InvokeStatus<void>{};
        });

    auto native_contract = builder.build();

    std::unordered_map<int32_t, std::unique_ptr<NativeContract>> contract_map;
    contract_map.emplace(0, std::move(native_contract));
    return std::make_unique<NativeContext>(std::move(contract_map));
  };

  auto context = make_context();

  StorageSnapshotCache snapshot(0, kTestBlockExecution, *db_proxy_);
  ASSERT_TRUE(snapshot.load_db_tip()().has_value());

  Contract contract(ContractType::kNative);
  contract.native_contract_id() =
      static_cast<HogexecPrecompiledNativeContracts>(0);

  snapshot_server_->impl()->setup_create_contract(contract);
  snapshot_server_->impl()->setup_create_deployment(
      address, DeployedContractHash{.hash = sha256(contract),
                                    .contract_size = 0,
                                    .contract_type = contract.contract_type()});
  snapshot_server_->impl()->setup_ban_item(
      AddressAndKey{.address = address, .key = bad_full_key});

  {
    SystemCallHandler handler = make_handler(
        Transaction{
            .invocation =
                {
                    .invoked_address = address,
                    .entrypoint = entrypoint_from_method_id(0),
                    .gas_limit = kDefaultMaxTxGas,
                    .calldata = {},
                },
        },
        snapshot, 0, 0, *context);

    auto res = handler.root_invoke()();
    ASSERT_TRUE(res.result_);
  }
  {
    SystemCallHandler handler = make_handler(
        Transaction{
            .invocation =
                {
                    .invoked_address = address,
                    .entrypoint = entrypoint_from_method_id(1),
                    .gas_limit = kDefaultMaxTxGas,
                    .calldata = {},
                },
        },
        snapshot, 0, 1, *context);

    auto res = handler.root_invoke()();
    ASSERT_TRUE(res.result_);
  }
}

// Regression test for issue #1512. An attached native contract with an
// unknown native_contract_id must be rejected during initial validation
// rather than reaching the panic in the deploy path. Attachments are now
// refused by contract type before verify_contract runs -- as a
// ValidationFailure: a non-rv32 attachment makes the transaction malformed,
// and malformed transactions are dropped -- so this no longer exercises that
// unknown-id branch, but it still pins what #1512 is about: the panic stays
// unreachable.
TEST_F(NativeContractTest, InvalidNativeContractIdRejectedBeforeDeploy)
{
  StorageSnapshotCache snapshot(0, kTestBlockExecution, *db_proxy_);
  ASSERT_TRUE(snapshot.load_db_tip()().has_value());

  Contract malicious_contract(ContractType::kNative);
  malicious_contract.native_contract_id() =
      static_cast<HogexecPrecompiledNativeContracts>(0x7fffffff);

  auto make_context = []() -> std::unique_ptr<RuntimeContext> {
    std::unordered_map<Runtime::MethodID, NativeContract::function_t> fns;
    fns.emplace(0,
                [](NativeSyscallContext & /*unused*/)
                    -> x23::Async<InvokeStatus<void>> {
                  co_return InvokeStatus<void>{};
                });
    auto deployer_contract = std::make_unique<NativeContract>(std::move(fns));

    std::unordered_map<int32_t, std::unique_ptr<NativeContract>> contract_map;
    contract_map.emplace(0, std::move(deployer_contract));
    return std::make_unique<NativeContext>(std::move(contract_map));
  };
  auto context = make_context();

  static constexpr ContractAddress kDeployerAddr = test_contract_address(99);
  Contract deployer_contract(ContractType::kNative);
  deployer_contract.native_contract_id() =
      static_cast<HogexecPrecompiledNativeContracts>(0);

  snapshot_server_->impl()->setup_create_contract(deployer_contract);
  snapshot_server_->impl()->setup_create_deployment(
      kDeployerAddr,
      DeployedContractHash{.hash = sha256(deployer_contract),
                           .contract_size = 0,
                           .contract_type = ContractType::kNative});

  SystemCallHandler handler = make_handler(
      Transaction{
          .invocation =
              {
                  .invoked_address = kDeployerAddr,
                  .entrypoint = entrypoint_from_method_id(0),
                  .gas_limit = kDefaultMaxTxGas,
                  .calldata = {},
              },
          .contracts_to_deploy = {malicious_contract},
      },
      snapshot, 0, 0, *context);

  auto res = handler.root_invoke()();
  ASSERT_FALSE(res.result_);
  ASSERT_EQ(res.result_.error(), InvokeErrorCode::ValidationFailure);
}

TEST_F(NativeContractTest, ManualRevertTryInvokeDoesNotProbeLocks)
{
  constexpr ContractAddress kAddrParent = test_contract_address(30);
  constexpr ContractAddress kAddrChild = test_contract_address(31);
  constexpr StorageKeyContractData kBannedDataKey{};

  StorageKey banned_full_key(StorageKeyType::ContractData);
  banned_full_key.contract_data_key() = kBannedDataKey;
  AddressAndKey banned_addrkey{.address = kAddrChild, .key = banned_full_key};

  // Ban the child's key in the subtransaction path — any lock probe touching
  // this key will return kRPCUnrecoverable.
  snapshot_server_->impl()->setup_ban_subtransaction_key(banned_addrkey);

  // Parent: TryInvoke the child, assert the frame aborted (manual revert).
  std::unordered_map<Runtime::MethodID, NativeContract::function_t> fns_parent;
  fns_parent
      .emplace(0,
               [kAddrChild](NativeSyscallContext &ctx)
                   -> x23::Async<InvokeStatus<void>> {
                 CopyableInvokeInputs inputs{
                     .entrypoint_id = 0,
                     .gas_limit = ctx.gas_remaining(),
                     .flags = std::to_underlying(InvokeFlag::TryInvoke),
                 };
                 CopyableInvokeOutputs outputs{};
                 auto r = co_await ctx.syscall<SyscallNo::kInvoke>(
                     kAddrChild, std::span<const std::byte>{},
                     std::span<uint32_t>{}, inputs, outputs);
                 if (!r.has_value()) {
                   ADD_FAILURE()
                       << "TryInvoke returned system error (lock probe reached "
                          "banned key?)";
                   co_return InvokeError{InvokeErrorCode::Deterministic};
                 }
                 if (r.value() != SyscallErrorCode::kSyscallErrorCodeNone) {
                   ADD_FAILURE() << "Expected kSyscallErrorCodeNone, got "
                                 << static_cast<int32_t>(r.value());
                   co_return InvokeError{InvokeErrorCode::Deterministic};
                 }
                 if (outputs.frame_status != InvocationFrameStatusCode::Abort) {
                   ADD_FAILURE() << "Expected frame_status Abort, got "
                                 << static_cast<int32_t>(outputs.frame_status);
                   co_return InvokeError{InvokeErrorCode::Deterministic};
                 }
                 co_return InvokeStatus<void>{};
               });
  auto contract_parent =
      std::make_unique<NativeContract>(std::move(fns_parent));

  // Child: write to the banned key, then manually revert.
  std::unordered_map<Runtime::MethodID, NativeContract::function_t> fns_child;
  fns_child.emplace(
      0, [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
        auto data = make_bytestring("child_write");
        constexpr StorageKeyContractData kKey{};
        auto res = co_await ctx.syscall<SyscallNo::kBytestringSet>(
            kKey, std::as_bytes(std::span(data)));
        if (!res.has_value() ||
            res.value() != SyscallErrorCode::kSyscallErrorCodeNone) {
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }
        ctx.handler().set_return_buffer(ReturnBuffer{}, true);
        co_return InvokeStatus<void>{};
      });
  auto contract_child = std::make_unique<NativeContract>(std::move(fns_child));

  std::unordered_map<int32_t, std::unique_ptr<NativeContract>> contract_map;
  contract_map.emplace(0, std::move(contract_parent));
  contract_map.emplace(1, std::move(contract_child));
  auto runtime_context =
      std::make_unique<NativeContext>(std::move(contract_map));

  StorageSnapshotCache snapshot(0, kTestBlockExecution, *db_proxy_);
  ASSERT_TRUE(snapshot.load_db_tip()().has_value());

  Contract parent_contract(ContractType::kNative);
  parent_contract.native_contract_id() =
      static_cast<HogexecPrecompiledNativeContracts>(0);
  Contract child_contract(ContractType::kNative);
  child_contract.native_contract_id() =
      static_cast<HogexecPrecompiledNativeContracts>(1);

  snapshot_server_->impl()->setup_create_contract(parent_contract);
  snapshot_server_->impl()->setup_create_deployment(
      kAddrParent,
      DeployedContractHash{.hash = sha256(parent_contract),
                           .contract_size = 0,
                           .contract_type = parent_contract.contract_type()});

  snapshot_server_->impl()->setup_create_contract(child_contract);
  snapshot_server_->impl()->setup_create_deployment(
      kAddrChild,
      DeployedContractHash{.hash = sha256(child_contract),
                           .contract_size = 0,
                           .contract_type = child_contract.contract_type()});

  Transaction tx{.invocation =
                     Invocation{.invoked_address = kAddrParent,
                                .entrypoint = entrypoint_from_method_id(0),
                                .gas_limit = kDefaultMaxTxGas,
                                .calldata = {}}};
  SystemCallHandler handler =
      make_handler(tx, snapshot, 0, 0, *runtime_context);

  auto res = handler.root_invoke()();
  ASSERT_TRUE(res.is_root_success());
}

// A contract that supplies a buffer shorter than the stored value must be told
// the FULL length of the value (so it can detect truncation), while only
// buffer-sized bytes are copied and bytes past the buffer are left untouched.
TEST_F(NativeContractTest, BytestringGetReportsFullLengthOnShortBuffer)
{
  constexpr static StorageKeyContractData kKey{};

  NativeContractBuilder builder;
  builder.add<NativeContractBuilder::kDefaultSerializationFormat>(
      0, [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
        auto value = make_bytestring("12345678"); // 8 bytes
        auto set_res = co_await ctx.syscall<SyscallNo::kBytestringSet>(
            kKey, std::as_bytes(std::span(value)));
        if (!set_res.has_value() ||
            set_res.value() != SyscallErrorCode::kSyscallErrorCodeNone) {
          ADD_FAILURE() << "BytestringSet failed";
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }

        // Read the 8-byte value into a 4-byte buffer (with a sentinel byte
        // just past the buffer to detect overruns).
        std::array<uint8_t, 5> backing;
        backing.fill(0xEE);
        std::span<std::byte> short_buf =
            std::as_writable_bytes(std::span(backing).first(4));
        RuntimeMemoryLength written_len = 0;
        auto get_res =
            co_await ctx.syscall<SyscallNo::kBytestringGet>(kKey, short_buf,
                                                            written_len);
        if (!get_res.has_value() ||
            get_res.value() != SyscallErrorCode::kSyscallErrorCodeNone) {
          ADD_FAILURE() << "BytestringGet failed";
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }
        if (written_len != 8) {
          ADD_FAILURE() << "expected full length 8, got " << written_len;
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }
        if (backing[0] != '1' || backing[3] != '4') {
          ADD_FAILURE() << "buffer prefix not copied";
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }
        if (backing[4] != 0xEE) {
          ADD_FAILURE() << "byte past buffer was overwritten";
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }
        co_return InvokeStatus<void>{};
      });

  auto native_contract = builder.build();
  std::unordered_map<int32_t, std::unique_ptr<NativeContract>> contract_map;
  contract_map.emplace(0, std::move(native_contract));
  auto runtime_context =
      std::make_unique<NativeContext>(std::move(contract_map));

  StorageSnapshotCache snapshot(0, kTestBlockExecution, *db_proxy_);
  ASSERT_TRUE(snapshot.load_db_tip()().has_value());
  ContractAddress address{};
  Contract contract(ContractType::kNative);
  contract.native_contract_id() =
      static_cast<HogexecPrecompiledNativeContracts>(0);
  snapshot_server_->impl()->setup_create_contract(contract);
  snapshot_server_->impl()->setup_create_deployment(
      address, DeployedContractHash{.hash = sha256(contract),
                                    .contract_size = 0,
                                    .contract_type = contract.contract_type()});

  SystemCallHandler handler = make_handler(
      Transaction{
          .invocation =
              {
                  .invoked_address = address,
                  .entrypoint = entrypoint_from_method_id(0),
                  .gas_limit = kDefaultMaxTxGas,
                  .calldata = {},
              },
      },
      snapshot, 0, 0, *runtime_context);

  auto res = handler.root_invoke()();
  ASSERT_TRUE(res.is_root_success());
}

// A native syscall output that overlaps another argument faults before the
// body runs; inputs that overlap each other, and disjoint arguments, do not.
TEST_F(NativeContractTest, SyscallArgumentsAreAliasChecked)
{
  NativeContractBuilder builder;
  builder.add<NativeContractBuilder::kDefaultSerializationFormat>(
      0, [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
        auto is_code = [](HostFnStatus<SyscallErrorCode> const &res,
                          SyscallErrorCode code) {
          return res.has_value() && res.value() == code;
        };

        std::array<std::byte, 8> message{};
        SHA256Hash digest{};

        // Input span over the output it would be hashed into.
        auto in_out = co_await ctx.syscall<SyscallNo::kSHA256>(
            std::as_bytes(std::span(digest.data(), digest.size())), digest);
        if (!is_code(in_out, SyscallErrorCode::kSyscallErrorCodeFault)) {
          ADD_FAILURE() << "input aliasing an output did not fault";
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }

        // Two outputs at the same address.
        uint32_t calldata_len = 0;
        auto out_out =
            co_await ctx.syscall<SyscallNo::kGetCalldataLen>(calldata_len,
                                                             calldata_len);
        if (!is_code(out_out, SyscallErrorCode::kSyscallErrorCodeFault)) {
          ADD_FAILURE() << "two outputs at one address did not fault";
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }

        // Two inputs at the same address are fine, and read the same as two
        // inputs holding the same bytes apart: neither is written.
        const SHA256Hash salt = sha256(std::span<const std::byte>(message));
        const SHA256Hash salt_copy = salt;
        const ContractAddress *no_caller = nullptr;
        ContractAddress shared{};
        ContractAddress apart{};
        auto in_in =
            co_await ctx.syscall<SyscallNo::kGetDeployAddress>(no_caller, salt,
                                                               salt, shared);
        auto in_apart =
            co_await ctx.syscall<SyscallNo::kGetDeployAddress>(no_caller, salt,
                                                               salt_copy,
                                                               apart);
        if (!is_code(in_in, SyscallErrorCode::kSyscallErrorCodeNone) ||
            !is_code(in_apart, SyscallErrorCode::kSyscallErrorCodeNone)) {
          ADD_FAILURE() << "two inputs at one address were rejected";
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }
        if (shared != apart || shared == ContractAddress{}) {
          ADD_FAILURE() << "a shared input was read differently";
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }

        auto disjoint = co_await ctx.syscall<SyscallNo::kSHA256>(
            std::span<const std::byte>(message), digest);
        if (!is_code(disjoint, SyscallErrorCode::kSyscallErrorCodeNone)) {
          ADD_FAILURE() << "disjoint arguments were rejected";
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }
        if (digest != sha256(std::span<const std::byte>(message))) {
          ADD_FAILURE() << "SHA256 output is wrong";
          co_return InvokeError{InvokeErrorCode::Deterministic};
        }
        co_return InvokeStatus<void>{};
      });

  auto native_contract = builder.build();
  std::unordered_map<int32_t, std::unique_ptr<NativeContract>> contract_map;
  contract_map.emplace(0, std::move(native_contract));
  auto runtime_context =
      std::make_unique<NativeContext>(std::move(contract_map));

  StorageSnapshotCache snapshot(0, kTestBlockExecution, *db_proxy_);
  ASSERT_TRUE(snapshot.load_db_tip()().has_value());
  ContractAddress address{};
  Contract contract(ContractType::kNative);
  contract.native_contract_id() =
      static_cast<HogexecPrecompiledNativeContracts>(0);
  snapshot_server_->impl()->setup_create_contract(contract);
  snapshot_server_->impl()->setup_create_deployment(
      address, DeployedContractHash{.hash = sha256(contract),
                                    .contract_size = 0,
                                    .contract_type = contract.contract_type()});

  SystemCallHandler handler = make_handler(
      Transaction{
          .invocation =
              {
                  .invoked_address = address,
                  .entrypoint = entrypoint_from_method_id(0),
                  .gas_limit = kDefaultMaxTxGas,
                  .calldata = {},
              },
      },
      snapshot, 0, 0, *runtime_context);
  handler.enable_transaction_stats();

  auto res = handler.root_invoke()();
  ASSERT_TRUE(res.is_root_success());

  // Each alias fault counts as a syscall fault, as on the guest path.
  auto *stats = handler.get_transaction_stats();
  ASSERT_NE(stats, nullptr);
  EXPECT_EQ(stats->syscall_fault_count, 2);
}

// NOLINTEND(bugprone-exception-escape)
} // namespace hogd
