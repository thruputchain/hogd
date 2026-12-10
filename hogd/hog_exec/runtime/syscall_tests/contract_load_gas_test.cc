#include <gtest/gtest.h>

#include <cstddef>
#include <limits>
#include <memory>
#include <span>
#include <unordered_map>
#include <utility>

#include "built_contracts/no_syscall_test.h"
#include "contract.hh"
#include "ffi_enums.hh"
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
#include "precompiles.hh"
#include "rpc_types.hh"
#include "syscall.hh"
#include "syscall_error.hh"
#include "transaction.hh"
#include "types.hh"
#include "x23/async.h"

namespace hogd {

// What loading a contract's deployment or code from hog_db costs: kDBRPCCost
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
  // The genesis default wallet, whose methods run_as_default_wallet() sets.
  static constexpr int32_t kNativeWallet = std::to_underlying(
      HogexecPrecompiledNativeContracts::kNativeContractDefaultWallet);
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
    write_contract(make_native_contract(kNativeWallet));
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
                   decltype(Transaction::contracts_to_deploy) attached = {})
  {
    std::unordered_map<int32_t, Methods> codes;
    codes.emplace(kNativeA, std::move(a_methods));
    codes.emplace(kNativeB, std::move(b_methods));
    return run_at(kCaller, std::move(codes), gas_limit, std::move(attached));
  }

  // Runs method 0 at kEmpty, where nothing is deployed, so the root runs the
  // default wallet, whose methods are wallet_methods.
  InvokeResult run_as_default_wallet(Methods wallet_methods,
                                     GasAmount gas_limit)
  {
    std::unordered_map<int32_t, Methods> codes;
    codes.emplace(kNativeWallet, std::move(wallet_methods));
    return run_at(kEmpty, std::move(codes), gas_limit, {});
  }

  InvokeResult run_at(ContractAddress const &root,
                      std::unordered_map<int32_t, Methods> codes,
                      GasAmount gas_limit,
                      decltype(Transaction::contracts_to_deploy) attached)
  {
    std::unordered_map<int32_t, std::unique_ptr<NativeContract>> contracts;
    for (auto &[id, methods] : codes) {
      contracts.emplace(id, std::make_unique<NativeContract>(
                                with_noop(std::move(methods))));
    }
    NativeContext native(std::move(contracts));
    // RV32 too, for the contract DeployContract deploys.
    auto rv32_context = std::make_unique<Rv32Context>();
    MultiplexedContext context(
        std::unordered_map<ContractType,
                           std::pair<RuntimeContext const *, bool>>{
            {ContractType::kNative, {&native, false}},
            {ContractType::kRv32, {rv32_context.release(), true}},
        });
    Transaction tx{.invocation =
                       Invocation{.invoked_address = root,
                                  .entrypoint = entrypoint_from_method_id(0),
                                  .gas_limit = gas_limit,
                                  .calldata = {}},
                   .uniquifier = make_new_uniquifier(),
                   .contracts_to_deploy = std::move(attached)};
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

  x23::Async<HostFnStatus<SyscallErrorCode>>
  deploy_status(NativeSyscallContext &ctx, uint8_t nonce) const
  {
    ContractAddress out{};
    co_return co_await ctx.syscall<SyscallNo::kDeployContract>(
        SHA256Hash{nonce}, rv32_hash_, out);
  }

  x23::Async<Charge> deploy(NativeSyscallContext &ctx, uint8_t nonce) const
  {
    const GasAmount before = ctx.total_gas_consumed();
    auto status = co_await deploy_status(ctx, nonce);
    co_return charge(status, before, ctx);
  }

  ContractAddress
  deployed_address(uint8_t nonce,
                   ContractAddress const &deployer = kCaller) const
  {
    return SystemCallHandler::static_get_deploy_address(deployer,
                                                        SHA256Hash{nonce},
                                                        rv32_hash_);
  }

  // Checks that a syscall ran out of gas, and fails the frame for it.
  static InvokeStatus<void>
  out_of_gas(HostFnStatus<SyscallErrorCode> const &status)
  {
    EXPECT_FALSE(status.has_value());
    if (!status.has_value()) {
      EXPECT_EQ(status.error().code(), HostFnErrorCode::OutOfGas);
    }
    return InvokeError{InvokeErrorCode::OutOfGas};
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

// Invoke loads the deployment, then the code it names; each is paid for once.
TEST_F(ContractLoadGasTest, InvokeLoadsDeploymentAndCodeOnFirstTouch)
{
  Methods a;
  a.emplace(0, [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
    EXPECT_EQ(co_await invoke(ctx, kB), Charge(kOk, kBase + (2 * kLoad)));
    EXPECT_EQ(co_await invoke(ctx, kB), Charge(kOk, kBase));
    // Code B is loaded; kOtherB's deployment is not.
    EXPECT_EQ(co_await invoke(ctx, kOtherB), Charge(kOk, kBase + kLoad));
    // Code A was loaded to run the root.
    EXPECT_EQ(co_await invoke(ctx, kOtherA), Charge(kOk, kBase + kLoad));
    co_return InvokeStatus<void>{};
  });
  EXPECT_TRUE(run(std::move(a)).is_root_success());
}

// Invoke and GetContractHash load an address's deployment the same way, so
// whichever comes first pays for both.
TEST_F(ContractLoadGasTest, InvokeAndGetContractHashShareDeploymentLoads)
{
  Methods a;
  a.emplace(0, [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
    EXPECT_EQ(co_await invoke(ctx, kB), Charge(kOk, kBase + (2 * kLoad)));
    EXPECT_EQ(co_await get_contract_hash(ctx, &kB), Charge(kOk, kBase));
    // The root's deployment was loaded to run it.
    EXPECT_EQ(co_await get_contract_hash(ctx, nullptr), Charge(kOk, kBase));
    EXPECT_EQ(co_await get_contract_hash(ctx, &kCaller), Charge(kOk, kBase));
    co_return InvokeStatus<void>{};
  });
  EXPECT_TRUE(run(std::move(a)).is_root_success());
}

// A deployment and code are separate loads, even when the address and the
// code hash are the same bytes.
TEST_F(ContractLoadGasTest, DeploymentAndCodeLoadsAreDistinct)
{
  Methods a;
  a.emplace(
      0, [this](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
        constexpr auto kMiss =
            SyscallErrorCode::kSyscallErrorCodeStorageKeyNotExist;
        // Code A was loaded to run the root; the address spelled like its
        // hash was not.
        const ContractAddress like_code_a = sha256(*code_a_);
        EXPECT_EQ(co_await get_contract_hash(ctx, &like_code_a),
                  Charge(kMiss, kBase + kLoad));
        // Nor does loading the address spelled like code B's hash load code
        // B.
        const ContractAddress like_code_b = sha256(*code_b_);
        EXPECT_EQ(co_await get_contract_hash(ctx, &like_code_b),
                  Charge(kMiss, kBase + kLoad));
        EXPECT_EQ(co_await invoke(ctx, kB), Charge(kOk, kBase + (2 * kLoad)));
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

// The root of an address with nothing deployed runs the default wallet. It
// pays out of the transaction's limit for the lookup that found nothing and
// for the wallet's code.
TEST_F(ContractLoadGasTest, RootDefaultWalletPaysForTheLookupAndItsCode)
{
  GasAmount wallet_gas = 0;
  Methods wallet;
  wallet.emplace(
      0, [&](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
        wallet_gas = ctx.gas_remaining();
        co_return InvokeStatus<void>{};
      });
  EXPECT_TRUE(run_as_default_wallet(std::move(wallet), (2 * kLoad) + 1000)
                  .is_root_success());
  EXPECT_EQ(wallet_gas, 1000);
}

// The child pays for loading its contract out of the limit it is given, and
// runs with what is left.
TEST_F(ContractLoadGasTest, ChildPaysForItsLoadsOutOfItsLimit)
{
  GasAmount child_gas = 0;
  Methods b;
  b.emplace(2,
            [&](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
              child_gas = ctx.gas_remaining();
              co_return InvokeStatus<void>{};
            });
  Methods a;
  a.emplace(0, [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
    EXPECT_EQ(co_await invoke(ctx, kB, 2, (2 * kLoad) + 1000),
              Charge(kOk, kBase + (2 * kLoad)));
    co_return InvokeStatus<void>{};
  });
  EXPECT_TRUE(run(std::move(a), std::move(b)).is_root_success());
  EXPECT_EQ(child_gas, 1000);
}

// A child that cannot pay for a load faults out of gas without running, and
// the caller goes on. It pays for what it can: here kB's deployment, not code
// B, which is left for the next Invoke to pay for.
TEST_F(ContractLoadGasTest, ChildThatCannotPayForALoadRunsOutOfGas)
{
  bool child_ran = false;
  Methods b;
  b.emplace(2, [&](NativeSyscallContext &) -> x23::Async<InvokeStatus<void>> {
    child_ran = true;
    co_return InvokeStatus<void>{};
  });
  Methods a;
  a.emplace(0,
            [&](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
              constexpr GasAmount kChildLimit = kLoad + 1;
              CopyableInvokeInputs inputs{
                  .entrypoint_id = 2,
                  .gas_limit = kChildLimit,
                  .flags = std::to_underlying(InvokeFlag::None),
              };
              CopyableInvokeOutputs outputs{};
              const GasAmount before = ctx.total_gas_consumed();
              auto status = co_await ctx.syscall<SyscallNo::kInvoke>(
                  kB, std::span<const std::byte>{}, std::span<uint32_t>{},
                  inputs, outputs);
              EXPECT_EQ(charge(status, before, ctx),
                        Charge(kOk, kBase + kChildLimit));
              EXPECT_EQ(outputs.frame_status, InvocationFrameStatusCode::Fault);
              EXPECT_FALSE(child_ran);

              EXPECT_EQ(co_await invoke(ctx, kB, 2),
                        Charge(kOk, kBase + kLoad));
              EXPECT_TRUE(child_ran);
              co_return InvokeStatus<void>{};
            });
  EXPECT_TRUE(run(std::move(a), std::move(b)).is_root_success());
}

// A frame with too little gas for a load can still use one already paid for.
TEST_F(ContractLoadGasTest, LoadsAlreadyPaidForNeedNoGas)
{
  GasAmount child_gas = 0;
  Methods b;
  b.emplace(2,
            [&](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
              child_gas = ctx.gas_remaining();
              co_return InvokeStatus<void>{};
            });
  Methods a;
  a.emplace(0, [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
    EXPECT_EQ(co_await invoke(ctx, kB), Charge(kOk, kBase + (2 * kLoad)));
    EXPECT_EQ(co_await invoke(ctx, kB, 2, 1000), Charge(kOk, kBase));
    co_return InvokeStatus<void>{};
  });
  EXPECT_TRUE(run(std::move(a), std::move(b)).is_root_success());
  EXPECT_EQ(child_gas, 1000);
}

// Loads stay paid when the frame that paid for them fails: rolling it back
// does not roll back the block's snapshot cache, which still holds what they
// loaded.
TEST_F(ContractLoadGasTest, LoadsPaidByAFailedFrameStayPaid)
{
  Methods a;
  a.emplace(2, [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
    EXPECT_EQ(co_await invoke(ctx, kB), Charge(kOk, kBase + (2 * kLoad)));
    EXPECT_EQ(co_await get_contract_hash(ctx, &kOtherB),
              Charge(kOk, kBase + kLoad));
    co_return InvokeError{InvokeErrorCode::Deterministic};
  });
  a.emplace(0, [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
    CopyableInvokeInputs inputs{
        .entrypoint_id = 2,
        .gas_limit = 10 * kLoad,
        .flags = std::to_underlying(InvokeFlag::None),
    };
    CopyableInvokeOutputs outputs{};
    auto status =
        co_await ctx.syscall<SyscallNo::kInvoke>(kOtherA,
                                                 std::span<const std::byte>{},
                                                 std::span<uint32_t>{}, inputs,
                                                 outputs);
    EXPECT_TRUE(status.has_value());
    EXPECT_EQ(outputs.frame_status, InvocationFrameStatusCode::Fault);

    EXPECT_EQ(co_await invoke(ctx, kB), Charge(kOk, kBase));
    EXPECT_EQ(co_await invoke(ctx, kOtherB), Charge(kOk, kBase));
    co_return InvokeStatus<void>{};
  });
  EXPECT_TRUE(run(std::move(a)).is_root_success());
}

// Likewise the root: a transaction whose limit cannot pay for its contract's
// loads runs out of gas without running it.
TEST_F(ContractLoadGasTest, RootThatCannotPayForItsLoadsRunsOutOfGas)
{
  bool root_ran = false;
  Methods a;
  a.emplace(0, [&](NativeSyscallContext &) -> x23::Async<InvokeStatus<void>> {
    root_ran = true;
    co_return InvokeStatus<void>{};
  });
  // Exactly the two loads, which would leave the root nothing to run with.
  InvokeResult result = run(std::move(a), {}, kContractLoadGas);
  EXPECT_FALSE(result.is_root_success());
  EXPECT_EQ(result.gas_consumed_, kContractLoadGas);
  EXPECT_FALSE(root_ran);
}

// DeployContract loads the code it is given and the deployment at the address
// it computes.
TEST_F(ContractLoadGasTest, DeployContractPaysForCodeAndAddress)
{
  Methods a;
  a.emplace(
      0, [this](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
        EXPECT_EQ(co_await deploy(ctx, 1), Charge(kOk, kBase + (2 * kLoad)));
        EXPECT_EQ(co_await deploy(ctx, 2), Charge(kOk, kBase + kLoad));
        // Checking the address loaded its deployment.
        const ContractAddress deployed = deployed_address(1);
        EXPECT_EQ(co_await get_contract_hash(ctx, &deployed),
                  Charge(kOk, kBase));
        co_return InvokeStatus<void>{};
      });
  EXPECT_TRUE(run(std::move(a)).is_root_success());
}

// Code the transaction attached costs what any other code does.
TEST_F(ContractLoadGasTest, DeployingAttachedCodePaysForCodeAndAddress)
{
  Methods a;
  a.emplace(
      0, [this](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
        EXPECT_EQ(co_await deploy(ctx, 1), Charge(kOk, kBase + (2 * kLoad)));
        co_return InvokeStatus<void>{};
      });
  EXPECT_TRUE(
      run(std::move(a), {}, kDefaultMaxTxGas, {*rv32_}).is_root_success());
}

// DeployContract pays to look up the code it is given, found or not.
TEST_F(ContractLoadGasTest, DeployContractPaysToLookUpUnknownCode)
{
  Methods a;
  a.emplace(0, [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
    constexpr auto kRejected =
        SyscallErrorCode::kSyscallErrorCodeInvalidSyscallInput;
    const SHA256Hash unknown{0xFF};
    ContractAddress out{};
    GasAmount before = ctx.total_gas_consumed();
    auto status =
        co_await ctx.syscall<SyscallNo::kDeployContract>(SHA256Hash{1}, unknown,
                                                         out);
    EXPECT_EQ(charge(status, before, ctx), Charge(kRejected, kBase + kLoad));
    before = ctx.total_gas_consumed();
    status = co_await ctx.syscall<SyscallNo::kDeployContract>(SHA256Hash{1},
                                                              unknown, out);
    EXPECT_EQ(charge(status, before, ctx), Charge(kRejected, kBase));
    co_return InvokeStatus<void>{};
  });
  EXPECT_TRUE(run(std::move(a)).is_root_success());
}

// DeployContract pays for both loads an Invoke of the contract it deploys
// makes, so the first Invoke costs what any later one does.
TEST_F(ContractLoadGasTest, InvokingANewDeploymentLoadsNothing)
{
  Methods a;
  a.emplace(
      0, [this](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
        EXPECT_EQ(co_await deploy(ctx, 1), Charge(kOk, kBase + (2 * kLoad)));
        const ContractAddress deployed = deployed_address(1);
        constexpr GasAmount kLimit = 10 * kLoad;
        const Charge first = co_await invoke(ctx, deployed, 0, kLimit);
        const Charge second = co_await invoke(ctx, deployed, 0, kLimit);
        EXPECT_EQ(first, second);
        // Not out of gas, which would have spent the limit either way.
        EXPECT_LT(first.second, kBase + kLimit);
        co_return InvokeStatus<void>{};
      });
  EXPECT_TRUE(run(std::move(a)).is_root_success());
}

// A frame that cannot pay for a load runs out of gas without making it, so the
// load is still there for the next to pay for. Each test runs the underfunded
// frame as method 2 of code A at kOtherA, whose code the root loaded: its limit
// pays kLoad for kOtherA's deployment, and the rest is what the frame runs
// with.

TEST_F(ContractLoadGasTest, UnderfundedGetContractHashLoadsNothing)
{
  Methods a;
  a.emplace(2, [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
    SHA256Hash out{};
    co_return out_of_gas(
        co_await ctx.syscall<SyscallNo::kGetContractHash>(&kB, out));
  });
  a.emplace(0, [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
    // Room for the crossing, not the load.
    constexpr GasAmount kChildLimit = kLoad + kBase + kLoad;
    EXPECT_EQ(co_await invoke(ctx, kOtherA, 2, kChildLimit),
              Charge(kOk, kBase + kChildLimit));
    EXPECT_EQ(co_await get_contract_hash(ctx, &kB), Charge(kOk, kBase + kLoad));
    co_return InvokeStatus<void>{};
  });
  EXPECT_TRUE(run(std::move(a)).is_root_success());
}

// DeployContract checks each load before it makes it: this frame pays for the
// code and then cannot pay to check the address.
TEST_F(ContractLoadGasTest, UnderfundedDeployContractLoadsWhatItPaysFor)
{
  Methods a;
  a.emplace(2,
            [this](
                NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
              co_return out_of_gas(co_await deploy_status(ctx, 1));
            });
  a.emplace(
      0, [this](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
        constexpr GasAmount kChildLimit = kLoad + kBase + kLoad + 1;
        EXPECT_EQ(co_await invoke(ctx, kOtherA, 2, kChildLimit),
                  Charge(kOk, kBase + kChildLimit));
        const ContractAddress unchecked = deployed_address(1, kOtherA);
        EXPECT_EQ(co_await get_contract_hash(ctx, &unchecked),
                  Charge(SyscallErrorCode::kSyscallErrorCodeStorageKeyNotExist,
                         kBase + kLoad));
        EXPECT_EQ(co_await deploy(ctx, 1), Charge(kOk, kBase + kLoad));
        co_return InvokeStatus<void>{};
      });
  EXPECT_TRUE(run(std::move(a)).is_root_success());
}

} // namespace hogd
