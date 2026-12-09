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
#include "hogd/hog_exec/runtime/native_contract_test_framework.h"
#include "hogd/hog_exec/runtime/native_runtime.h"
#include "hogd/hog_exec/runtime/native_syscall_context.h"
#include "hogd/hog_exec/runtime/runtime.h"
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

// NOLINTNEXTLINE(misc-use-internal-linkage)
class GetContractHashTest : public ::testing::Test,
                            public NativeContractTestFramework {
public:
  GetContractHashTest()
    : NativeContractTestFramework(
          false, BlockExecutionMode::kBlockExecutionModeProposal)
  {}

protected:
  using Methods =
      std::unordered_map<Runtime::MethodID, NativeContract::function_t>;

  // What GetContractHash returned, and what its output holds afterwards.
  using Lookup = std::pair<SyscallErrorCode, SHA256Hash>;

  // The output before the call, so a miss shows it was left untouched.
  static constexpr SHA256Hash kUntouched = []() {
    SHA256Hash hash{};
    hash.fill(0xab);
    return hash;
  }();
  static constexpr Lookup kNothingDeployed{
      SyscallErrorCode::kSyscallErrorCodeStorageKeyNotExist, kUntouched};
  static Lookup found(SHA256Hash const &hash)
  {
    return {SyscallErrorCode::kSyscallErrorCodeNone, hash};
  }

  // The native contract each test gives methods to, deployed at two addresses.
  static constexpr int32_t kNativeId = 0;
  static constexpr ContractAddress kCallerAddress = make_contract_address(1);
  static constexpr ContractAddress kDeployerAddress = make_contract_address(2);
  // The built no_syscall_test contract.
  static constexpr ContractAddress kRv32Address = make_contract_address(3);
  static constexpr ContractAddress kEmptyAddress = make_contract_address(9);
  static constexpr SHA256Hash kDeployNonce{7};

  void SetUp() override
  {
    write_contract(native_);
    write_deployment(kCallerAddress, native_);
    write_deployment(kDeployerAddress, native_);
    write_contract(rv32_);
    write_deployment(kRv32Address, rv32_);
    for (auto const &address : {kCallerAddress, kDeployerAddress, kEmptyAddress,
                                deployed_address()}) {
      setup_grant_storage_token(address, 1'000'000'000);
    }
  }

  // Where kDeployerAddress deploys the rv32 contract.
  ContractAddress deployed_address() const
  {
    return SystemCallHandler::static_get_deploy_address(kDeployerAddress,
                                                        kDeployNonce,
                                                        rv32_hash_);
  }

  // Runs a method at address as a transaction of its own, and commits it.
  // methods are native contract native_id's: the deployed native contract's,
  // or the default wallet's.
  void run(Methods methods, ContractAddress const &address,
           Runtime::MethodID method, int32_t native_id = kNativeId)
  {
    std::unordered_map<int32_t, std::unique_ptr<NativeContract>> contracts;
    contracts.emplace(native_id,
                      std::make_unique<NativeContract>(std::move(methods)));
    NativeContext context(std::move(contracts));
    auto handler = make_new_system_call_handler(
        Transaction{.invocation =
                        Invocation{.invoked_address = address,
                                   .entrypoint =
                                       entrypoint_from_method_id(method),
                                   .gas_limit = kDefaultMaxTxGas,
                                   .calldata = {}},
                    .uniquifier = make_new_uniquifier()},
        context);
    ASSERT_TRUE(handler.root_invoke()().is_root_success());
    ASSERT_EQ(handler.try_commit_transaction()(), ExecResult::ExecResultOK);
  }

  static x23::Async<Lookup> get_contract_hash(NativeSyscallContext &ctx,
                                              ContractAddress const *address)
  {
    SHA256Hash out = kUntouched;
    auto status =
        co_await ctx.syscall<SyscallNo::kGetContractHash>(address, out);
    EXPECT_TRUE(status.has_value());
    co_return Lookup{status.value_or(SyscallErrorCode::kSyscallErrorCodeNone),
                     out};
  }

  // From a method at kDeployerAddress, deploys the rv32 contract.
  x23::Async<void> deploy(NativeSyscallContext &ctx) const
  {
    ContractAddress out{};
    auto status =
        co_await ctx.syscall<SyscallNo::kDeployContract>(kDeployNonce,
                                                         rv32_hash_, out);
    EXPECT_TRUE(status.has_value() &&
                *status == SyscallErrorCode::kSyscallErrorCodeNone);
    EXPECT_EQ(out, deployed_address());
  }

  std::shared_ptr<const Contract> native_ = make_native_contract(kNativeId);
  std::shared_ptr<const Contract> rv32_ =
      ContractTraitMeta<no_syscall_test::NoSyscallTest>::load_rv32();
  SHA256Hash native_hash_ = sha256(*native_);
  SHA256Hash rv32_hash_ = sha256(*rv32_);
};

// GetContractHash reads the deployment, not the code it names: a deployment
// whose code no longer translates still has its hash to report.
TEST_F(GetContractHashTest, DoesNotLoadTheCode)
{
  auto bad = std::make_shared<Contract>(ContractType::kRv32);
  bad->rv32_contract().data.append_range(
      std::vector<uint8_t>{0xde, 0xad, 0xbe, 0xef});
  constexpr ContractAddress kBadAddress = make_contract_address(5);
  write_contract(bad);
  write_deployment(kBadAddress, bad);
  const SHA256Hash bad_hash = sha256(*bad);

  Methods methods;
  methods.emplace(
      0, [&](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
        EXPECT_EQ(co_await get_contract_hash(ctx, &kBadAddress),
                  found(bad_hash));
        co_return InvokeStatus<void>{};
      });
  run(std::move(methods), kCallerAddress, 0);
}

// The deployment at the address, native or rv32, or StorageKeyNotExist. Without
// an address, the deployment at the current one.
TEST_F(GetContractHashTest, ReportsDeployments)
{
  Methods methods;
  methods.emplace(
      0, [this](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
        EXPECT_EQ(co_await get_contract_hash(ctx, nullptr),
                  found(native_hash_));
        EXPECT_EQ(co_await get_contract_hash(ctx, &kCallerAddress),
                  found(native_hash_));
        EXPECT_EQ(co_await get_contract_hash(ctx, &kRv32Address),
                  found(rv32_hash_));
        EXPECT_EQ(co_await get_contract_hash(ctx, &kEmptyAddress),
                  kNothingDeployed);
        co_return InvokeStatus<void>{};
      });
  run(std::move(methods), kCallerAddress, 0);
}

// Omitting the address is passing the current one, even where the default
// wallet runs.
TEST_F(GetContractHashTest, DefaultWalletAtEmptyAddressSeesNothingDeployed)
{
  Methods methods;
  methods.emplace(
      0, [](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
        EXPECT_EQ(co_await get_contract_hash(ctx, nullptr), kNothingDeployed);
        EXPECT_EQ(co_await get_contract_hash(ctx, &kEmptyAddress),
                  kNothingDeployed);
        co_return InvokeStatus<void>{};
      });
  // Run as the default wallet.
  run(std::move(methods), kEmptyAddress, 0,
      std::to_underlying(
          HogexecPrecompiledNativeContracts::kNativeContractDefaultWallet));
}

// A deployment is visible to the rest of its transaction once made, and is
// discarded with a frame that rolls back.
TEST_F(GetContractHashTest, SeesDeploymentsOfItsTransaction)
{
  const ContractAddress deployed = deployed_address();
  Methods methods;
  // At kCallerAddress: calls method 1 at kDeployerAddress, which rolls back.
  methods.emplace(
      0,
      [deployed](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
        CopyableInvokeInputs inputs{
            .entrypoint_id = 1,
            .gas_limit = std::numeric_limits<uint64_t>::max(),
            .flags = std::to_underlying(InvokeFlag::None),
        };
        CopyableInvokeOutputs outputs{};
        auto status = co_await ctx.syscall<SyscallNo::kInvoke>(
            kDeployerAddress, std::span<const std::byte>{},
            std::span<uint32_t>{}, inputs, outputs);
        EXPECT_TRUE(status.has_value() &&
                    *status == SyscallErrorCode::kSyscallErrorCodeNone);
        EXPECT_EQ(outputs.frame_status, InvocationFrameStatusCode::Abort);
        EXPECT_EQ(co_await get_contract_hash(ctx, &deployed), kNothingDeployed);
        co_return InvokeStatus<void>{};
      });
  // At kDeployerAddress: deploys, then rolls back.
  methods.emplace(1,
                  [this, deployed](NativeSyscallContext &ctx)
                      -> x23::Async<InvokeStatus<void>> {
                    EXPECT_EQ(co_await get_contract_hash(ctx, &deployed),
                              kNothingDeployed);
                    co_await deploy(ctx);
                    EXPECT_EQ(co_await get_contract_hash(ctx, &deployed),
                              found(rv32_hash_));
                    ctx.handler().set_return_buffer(ReturnBuffer{}, true, {});
                    co_return InvokeStatus<void>{};
                  });
  run(std::move(methods), kCallerAddress, 0);
}

// A committed deployment is not visible to another transaction of its block,
// which runs against the block's snapshot, and is from the next block.
TEST_F(GetContractHashTest, SeesCommittedDeploymentFromTheNextBlock)
{
  const ContractAddress deployed = deployed_address();
  Lookup expected = kNothingDeployed;
  auto methods = [&]() {
    Methods methods;
    // Deploys.
    methods.emplace(
        0, [this](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
          co_await deploy(ctx);
          co_return InvokeStatus<void>{};
        });
    // Looks.
    methods.emplace(1,
                    [&expected, deployed](NativeSyscallContext &ctx)
                        -> x23::Async<InvokeStatus<void>> {
                      EXPECT_EQ(co_await get_contract_hash(ctx, &deployed),
                                expected);
                      co_return InvokeStatus<void>{};
                    });
    return methods;
  };

  run(methods(), kDeployerAddress, 0);
  run(methods(), kDeployerAddress, 1);
  advance_block();
  expected = found(rv32_hash_);
  run(methods(), kDeployerAddress, 1);
}

} // namespace hogd
