#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

#include "built_contracts/no_syscall_test.h"
#include "contract.hh"
#include "exec_result.hh"
#include "hogd/base/network_config_params.h"
#include "hogd/base/types.h"
#include "hogd/crypto/crypto.h"
#include "hogd/hog_exec/common/status.h"
#include "hogd/hog_exec/components/contract_trait.h"
#include "hogd/hog_exec/runtime/gas_cost_table.h"
#include "hogd/hog_exec/runtime/multiplexed_context.h"
#include "hogd/hog_exec/runtime/native_contract_test_framework.h"
#include "hogd/hog_exec/runtime/native_runtime.h"
#include "hogd/hog_exec/runtime/native_syscall_context.h"
#include "hogd/hog_exec/runtime/runtime.h"
#include "hogd/hog_exec/runtime/rv32/rv32_contract.h"
#include "hogd/hog_exec/runtime/syscall_handler.h"
#include "invoke_args.hh"
#include "invoke_flag.hh"
#include "rpc_types.hh"
#include "syscall.hh"
#include "syscall_error.hh"
#include "transaction.hh"
#include "types.hh"
#include "x23/async.h"
#include "x23/vec.h"

namespace hogd {

// What looking up a contract's deployment or code from hog_db costs: kDBRPCCost
// for each the first time a transaction loads it, whatever the block's snapshot
// cache already holds, and nothing after.
//
// NOLINTNEXTLINE(misc-use-internal-linkage)
class ContractLoadGasTest : public ::testing::Test,
                            public NativeContractTestFramework {
public:
  ContractLoadGasTest()
    : NativeContractTestFramework(
          false, BlockExecutionMode::kBlockExecutionModeProposal)
  {}

protected:
  using Methods =
      std::unordered_map<Runtime::MethodID, NativeContract::function_t>;
  // What a syscall reported, and the gas it charged the calling frame.
  using Charge = std::pair<SyscallErrorCode, GasAmount>;

  static constexpr SyscallErrorCode kOk =
      SyscallErrorCode::kSyscallErrorCodeNone;
  static constexpr GasAmount kBase = kSyscallBaseCost;
  static constexpr GasAmount kLoad = kDBRPCCost;

  // Code A runs at kCaller and kOtherA, code B at kB and kOtherB. Method 1 of
  // each does nothing; the tests put what they check in method 0 of code A,
  // which every transaction runs at kCaller.
  static constexpr int32_t kNativeA = 0;
  static constexpr int32_t kNativeB = 1;
  static constexpr Runtime::MethodID kNoop = 1;
  static constexpr ContractAddress kCaller = make_contract_address(1);
  static constexpr ContractAddress kOtherA = make_contract_address(2);
  static constexpr ContractAddress kB = make_contract_address(3);
  static constexpr ContractAddress kOtherB = make_contract_address(4);
  static constexpr ContractAddress kEmpty = make_contract_address(9);

  void SetUp() override
  {
    write_contract(code_a_);
    write_contract(code_b_);
    write_contract(rv32_);
    write_deployment(kCaller, code_a_);
    write_deployment(kOtherA, code_a_);
    write_deployment(kB, code_b_);
    write_deployment(kOtherB, code_b_);
    for (auto const &address : {kCaller, kOtherA, kB, kOtherB, kEmpty}) {
      setup_grant_storage_token(address, 1'000'000'000);
    }
  }

  static Methods with_noop(Methods methods)
  {
    methods.emplace(
        kNoop, [](NativeSyscallContext &) -> x23::Async<InvokeStatus<void>> {
          co_return InvokeStatus<void>{};
        });
    return methods;
  }

  // Runs method 0 at kCaller as a transaction of its own and finishes it.
  // a_methods and b_methods are codes A's and B's, each given a no-op method 1.
  InvokeResult run(Methods a_methods, Methods b_methods = {},
                   GasAmount gas_limit = kDefaultMaxTxGas,
                   x23::Vec<Contract> attachments = {})
  {
    std::unordered_map<int32_t, std::unique_ptr<NativeContract>> contracts;
    contracts.emplace(kNativeA, std::make_unique<NativeContract>(
                                    with_noop(std::move(a_methods))));
    contracts.emplace(kNativeB, std::make_unique<NativeContract>(
                                    with_noop(std::move(b_methods))));
    NativeContext native(std::move(contracts));
    // RV32 too, to verify an attached RV32 contract.
    MultiplexedContext context(
        std::unordered_map<ContractType,
                           std::pair<RuntimeContext const *, bool>>{
            {ContractType::kNative, {&native, false}},
            {ContractType::kRv32, {new Rv32Context(), true}},
        });
    Transaction tx{.invocation =
                       Invocation{.invoked_address = kCaller,
                                  .entrypoint = entrypoint_from_method_id(0),
                                  .gas_limit = gas_limit,
                                  .calldata = {}},
                   .uniquifier = make_new_uniquifier()};
    tx.contracts_to_deploy = std::move(attachments);
    auto handler = make_new_system_call_handler(std::move(tx), context);
    InvokeResult result = handler.root_invoke()();
    std::ignore = handler.try_commit_transaction()();
    return result;
  }

  static Charge charge(HostFnStatus<SyscallErrorCode> const &status,
                       GasAmount before, NativeSyscallContext const &ctx)
  {
    EXPECT_TRUE(status.has_value());
    return {status.value_or(kOk), ctx.total_gas_consumed() - before};
  }

  static x23::Async<Charge> get_contract_hash(NativeSyscallContext &ctx,
                                              ContractAddress const *address)
  {
    const GasAmount before = ctx.total_gas_consumed();
    SHA256Hash out{};
    auto status =
        co_await ctx.syscall<SyscallNo::kGetContractHash>(address, out);
    co_return charge(status, before, ctx);
  }

  static x23::Async<HostFnStatus<SyscallErrorCode>>
  invoke_status(NativeSyscallContext &ctx, ContractAddress const &address,
                Runtime::MethodID method, GasAmount gas_limit)
  {
    CopyableInvokeInputs inputs{
        .entrypoint_id = method,
        .gas_limit = gas_limit,
        .flags = std::to_underlying(InvokeFlag::None),
    };
    CopyableInvokeOutputs outputs{};
    co_return co_await ctx.syscall<SyscallNo::kInvoke>(
        address, std::span<const std::byte>{}, std::span<uint32_t>{}, inputs,
        outputs);
  }

  static x23::Async<Charge>
  invoke(NativeSyscallContext &ctx, ContractAddress const &address,
         Runtime::MethodID method = kNoop,
         GasAmount gas_limit = std::numeric_limits<GasAmount>::max())
  {
    const GasAmount before = ctx.total_gas_consumed();
    auto status = co_await invoke_status(ctx, address, method, gas_limit);
    co_return charge(status, before, ctx);
  }

  x23::Async<Charge> deploy(NativeSyscallContext &ctx, uint8_t nonce) const
  {
    const GasAmount before = ctx.total_gas_consumed();
    ContractAddress out{};
    auto status =
        co_await ctx.syscall<SyscallNo::kDeployContract>(SHA256Hash{nonce},
                                                         rv32_hash_, out);
    co_return charge(status, before, ctx);
  }

  ContractAddress deployed_address(uint8_t nonce) const
  {
    return SystemCallHandler::static_get_deploy_address(kCaller,
                                                        SHA256Hash{nonce},
                                                        rv32_hash_);
  }

  std::shared_ptr<const Contract> code_a_ = make_native_contract(kNativeA);
  std::shared_ptr<const Contract> code_b_ = make_native_contract(kNativeB);
  std::shared_ptr<const Contract> rv32_ =
      ContractTraitMeta<no_syscall_test::NoSyscallTest>::load_rv32();
  SHA256Hash rv32_hash_ = sha256(*rv32_);
};

// GetContractHash loads an address's deployment, found or not, and no code.
TEST_F(ContractLoadGasTest, GetContractHashPaysOneLoadPerAddress)
{
  Methods a;
  a.emplace(0, [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
    EXPECT_EQ(co_await get_contract_hash(ctx, &kB), Charge(kOk, kBase + kLoad));
    EXPECT_EQ(co_await get_contract_hash(ctx, &kB), Charge(kOk, kBase));
    // Code B is not loaded: kOtherB pays for its deployment alone.
    EXPECT_EQ(co_await get_contract_hash(ctx, &kOtherB),
              Charge(kOk, kBase + kLoad));
    constexpr auto kMiss =
        SyscallErrorCode::kSyscallErrorCodeStorageKeyNotExist;
    EXPECT_EQ(co_await get_contract_hash(ctx, &kEmpty),
              Charge(kMiss, kBase + kLoad));
    EXPECT_EQ(co_await get_contract_hash(ctx, &kEmpty), Charge(kMiss, kBase));
    co_return InvokeStatus<void>{};
  });
  EXPECT_TRUE(run(std::move(a)).is_root_success());
}

// The root invocation loaded the deployment it runs, so the frame's own address
// is already paid for, named or omitted.
TEST_F(ContractLoadGasTest, GetContractHashOfTheRunningAddressIsLoaded)
{
  Methods a;
  a.emplace(0, [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
    EXPECT_EQ(co_await get_contract_hash(ctx, nullptr), Charge(kOk, kBase));
    EXPECT_EQ(co_await get_contract_hash(ctx, &kCaller), Charge(kOk, kBase));
    co_return InvokeStatus<void>{};
  });
  EXPECT_TRUE(run(std::move(a)).is_root_success());
}

// The charge depends on what the transaction loaded, not on what the block's
// snapshot cache holds: an earlier transaction warming it changes nothing.
TEST_F(ContractLoadGasTest, EveryTransactionPaysForItsOwnLoads)
{
  auto methods = []() {
    Methods a;
    a.emplace(0,
              [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
                EXPECT_EQ(co_await get_contract_hash(ctx, &kB),
                          Charge(kOk, kBase + kLoad));
                // The deployment is loaded; code B is not.
                EXPECT_EQ(co_await invoke(ctx, kB), Charge(kOk, kBase + kLoad));
                co_return InvokeStatus<void>{};
              });
    return a;
  };
  EXPECT_TRUE(run(methods()).is_root_success());
  EXPECT_TRUE(run(methods()).is_root_success());
}

// GetContractHash reads the deployment alone. Code that no longer translates
// fails an Invoke as a node fault, but its hash is still there to report.
TEST_F(ContractLoadGasTest, GetContractHashLoadsNoCode)
{
  auto bad = std::make_shared<Contract>(ContractType::kRv32);
  bad->rv32_contract().data.append_range(
      std::vector<uint8_t>{0xde, 0xad, 0xbe, 0xef});
  const ContractAddress bad_address = make_contract_address(5);
  write_contract(bad);
  write_deployment(bad_address, bad);

  Methods a;
  a.emplace(0,
            [&](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
              SHA256Hash out{};
              auto status = co_await ctx.syscall<SyscallNo::kGetContractHash>(
                  &bad_address, out);
              EXPECT_TRUE(status.has_value() && *status == kOk);
              EXPECT_EQ(out, sha256(*bad));
              co_return InvokeStatus<void>{};
            });
  EXPECT_TRUE(run(std::move(a)).is_root_success());
}

// Invoke loads the deployment, then the code it names; each is paid for once.
TEST_F(ContractLoadGasTest, InvokePaysForDeploymentAndCodeOnFirstTouch)
{
  Methods a;
  a.emplace(0, [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
    EXPECT_EQ(co_await invoke(ctx, kB), Charge(kOk, kBase + 2 * kLoad));
    EXPECT_EQ(co_await invoke(ctx, kB), Charge(kOk, kBase));
    // Code B is loaded; kOtherB's deployment is not.
    EXPECT_EQ(co_await invoke(ctx, kOtherB), Charge(kOk, kBase + kLoad));
    // Code A was loaded to run the root.
    EXPECT_EQ(co_await invoke(ctx, kOtherA), Charge(kOk, kBase + kLoad));
    co_return InvokeStatus<void>{};
  });
  EXPECT_TRUE(run(std::move(a)).is_root_success());
}

// An Invoke of an address with nothing deployed paid for the lookup that found
// so.
TEST_F(ContractLoadGasTest, InvokeOfAnEmptyAddressPaysForTheLookup)
{
  Methods a;
  a.emplace(0, [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
    constexpr auto kRejected =
        SyscallErrorCode::kSyscallErrorCodeInvalidSyscallInput;
    EXPECT_EQ(co_await invoke(ctx, kEmpty), Charge(kRejected, kBase + kLoad));
    EXPECT_EQ(co_await invoke(ctx, kEmpty), Charge(kRejected, kBase));
    co_return InvokeStatus<void>{};
  });
  EXPECT_TRUE(run(std::move(a)).is_root_success());
}

// A load is the Invoke's own cost, paid by the caller: the child still gets the
// limit it was given.
TEST_F(ContractLoadGasTest, LoadsAreNotTakenFromTheChildsLimit)
{
  GasAmount child_limit = 0;
  Methods b;
  b.emplace(2,
            [&](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
              child_limit = ctx.gas_remaining();
              co_return InvokeStatus<void>{};
            });
  Methods a;
  a.emplace(0, [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
    EXPECT_EQ(co_await invoke(ctx, kB, 2, 1000),
              Charge(kOk, kBase + 2 * kLoad));
    co_return InvokeStatus<void>{};
  });
  EXPECT_TRUE(run(std::move(a), std::move(b)).is_root_success());
  EXPECT_EQ(child_limit, 1000);
}

// A caller left unable to pay for the loads runs out of gas, and the child
// never starts.
TEST_F(ContractLoadGasTest, CallerThatCannotPayForTheLoadsRunsOutOfGas)
{
  bool child_ran = false;
  Methods b;
  b.emplace(2, [&](NativeSyscallContext &) -> x23::Async<InvokeStatus<void>> {
    child_ran = true;
    co_return InvokeStatus<void>{};
  });
  Methods a;
  a.emplace(0, [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
    auto status = co_await invoke_status(ctx, kB, 2,
                                         std::numeric_limits<GasAmount>::max());
    EXPECT_FALSE(status.has_value());
    if (!status.has_value()) {
      EXPECT_EQ(status.error().code(), HostFnErrorCode::OutOfGas);
    }
    co_return InvokeError{InvokeErrorCode::OutOfGas};
  });
  // The root pays for its own two loads, then has one load and a crossing
  // left: one load short of what the Invoke needs.
  const GasAmount gas_limit = 2 * kLoad + kBase + kLoad;
  InvokeResult result = run(std::move(a), std::move(b), gas_limit);
  EXPECT_FALSE(result.is_root_success());
  EXPECT_EQ(result.gas_consumed_, gas_limit);
  EXPECT_FALSE(child_ran);
}

// A frame that rolls back keeps nothing it wrote, but the transaction did load
// what it loaded, and does not pay for it again.
TEST_F(ContractLoadGasTest, LoadsOfARolledBackFrameAreNotChargedAgain)
{
  Methods b;
  b.emplace(2, [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
    EXPECT_EQ(co_await get_contract_hash(ctx, &kOtherB),
              Charge(kOk, kBase + kLoad));
    ctx.handler().set_return_buffer(ReturnBuffer{}, true, {});
    co_return InvokeStatus<void>{};
  });
  Methods a;
  a.emplace(0, [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
    // kB's deployment and code B, then the child's kOtherB.
    const GasAmount before = ctx.total_gas_consumed();
    auto status = co_await invoke_status(ctx, kB, 2,
                                         std::numeric_limits<GasAmount>::max());
    EXPECT_TRUE(status.has_value() && *status == kOk);
    EXPECT_EQ(ctx.total_gas_consumed() - before,
              kBase + 2 * kLoad + kBase + kLoad);
    EXPECT_EQ(co_await get_contract_hash(ctx, &kOtherB), Charge(kOk, kBase));
    EXPECT_EQ(co_await invoke(ctx, kB), Charge(kOk, kBase));
    co_return InvokeStatus<void>{};
  });
  EXPECT_TRUE(run(std::move(a), std::move(b)).is_root_success());
}

// The root invocation pays for the deployment and code it runs, as any Invoke.
TEST_F(ContractLoadGasTest, RootInvocationPaysForItsLoads)
{
  Methods a;
  a.emplace(0, [](NativeSyscallContext &) -> x23::Async<InvokeStatus<void>> {
    co_return InvokeStatus<void>{};
  });
  InvokeResult result = run(std::move(a));
  EXPECT_TRUE(result.is_root_success());
  EXPECT_EQ(result.gas_consumed_, 2 * kLoad);
}

// A root that cannot pay for its loads does not run, and spends its limit.
TEST_F(ContractLoadGasTest, RootThatCannotPayForItsLoadsDoesNotRun)
{
  bool ran = false;
  Methods a;
  a.emplace(0, [&](NativeSyscallContext &) -> x23::Async<InvokeStatus<void>> {
    ran = true;
    co_return InvokeStatus<void>{};
  });
  const GasAmount gas_limit = 2 * kLoad - 1;
  InvokeResult result = run(std::move(a), {}, gas_limit);
  EXPECT_FALSE(result.is_root_success());
  EXPECT_EQ(result.gas_consumed_, gas_limit);
  EXPECT_FALSE(ran);
}

// DeployContract loads the code it is given, unless the transaction attached
// it, and the deployment at the address it computes.
TEST_F(ContractLoadGasTest, DeployContractPaysForCodeAndAddress)
{
  Methods a;
  a.emplace(
      0, [this](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
        EXPECT_EQ(co_await deploy(ctx, 1), Charge(kOk, kBase + 2 * kLoad));
        EXPECT_EQ(co_await deploy(ctx, 2), Charge(kOk, kBase + kLoad));
        // Checking the address loaded its deployment.
        const ContractAddress deployed = deployed_address(1);
        EXPECT_EQ(co_await get_contract_hash(ctx, &deployed),
                  Charge(kOk, kBase));
        co_return InvokeStatus<void>{};
      });
  EXPECT_TRUE(run(std::move(a)).is_root_success());
}

TEST_F(ContractLoadGasTest, DeployingAnAttachedContractPaysOnlyForTheAddress)
{
  Methods a;
  a.emplace(0,
            [this](
                NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
              EXPECT_EQ(co_await deploy(ctx, 1), Charge(kOk, kBase + kLoad));
              co_return InvokeStatus<void>{};
            });
  x23::Vec<Contract> attachments;
  attachments.push_back(*rv32_);
  EXPECT_TRUE(run(std::move(a), {}, kDefaultMaxTxGas, std::move(attachments))
                  .is_root_success());
}

} // namespace hogd
