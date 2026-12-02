#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <ostream>
#include <span>
#include <unordered_map>
#include <utility>

#include "contract.hh"
#include "exec_result.hh"
#include "ffi_enums.hh"
#include "hogd/base/network_config_params.h"
#include "hogd/base/types.h"
#include "hogd/crypto/crypto.h"
#include "hogd/hog_exec/common/limits.h"
#include "hogd/hog_exec/common/status.h"
#include "hogd/hog_exec/components/contract_trait.h"
#include "hogd/hog_exec/runtime/item/deployed_contract.h"
#include "hogd/hog_exec/runtime/multiplexed_context.h"
#include "hogd/hog_exec/runtime/native_contract_test_framework.h"
#include "hogd/hog_exec/runtime/native_runtime.h"
#include "hogd/hog_exec/runtime/native_syscall_context.h"
#include "hogd/hog_exec/runtime/prepared_contract.h"
#include "hogd/hog_exec/runtime/runtime.h"
#include "hogd/hog_exec/runtime/rv32/rv32_contract.h"
#include "hogd/hog_exec/runtime/rv32/test_artifact_builder.h"
#include "hogd/hog_exec/runtime/rv32/test_program_builder.h"
#include "hogd/hog_exec/runtime/syscall_handler.h"
#include "hogd/hog_exec/runtime/syscall_inner.h"
#include "invoke_args.hh"
#include "invoke_flag.hh"
#include "rpc_types.hh"
#include "syscall.hh"
#include "syscall_error.hh"
#include "transaction.hh"
#include "types.hh"
#include "x23/async.h"

namespace hogd {
// NOLINTBEGIN(bugprone-exception-escape)

// NOLINTNEXTLINE(misc-use-internal-linkage)
class GetContractHashTest : public ::testing::Test,
                            public NativeContractTestFramework {
public:
  GetContractHashTest()
    : NativeContractTestFramework(
          false, BlockExecutionMode::kBlockExecutionModeProposal)
  {}
};

namespace {

// What one GetContractHash call reports.
struct HashLookup {
  SHA256Hash contract_hash{};
  bool deployed = false;

  bool operator==(HashLookup const &) const = default;
};

void
PrintTo(HashLookup const &lookup, std::ostream *os)
{
  *os << "{deployed=" << lookup.deployed
      << ", contract_hash[0]=" << static_cast<int>(lookup.contract_hash[0])
      << "}";
}

constexpr HashLookup kNothingDeployed{};

// Fills an output with a value the syscall must overwrite, so a test sees
// that a miss writes zeros rather than leaving the caller's bytes.
SHA256Hash
garbage_hash()
{
  SHA256Hash out{};
  out.fill(0xAB);
  return out;
}

// Calls GetContractHash from a native contract body. nullopt, after recording
// a failure, if the syscall did not succeed.
x23::Async<std::optional<HashLookup>>
get_contract_hash(NativeSyscallContext &ctx, ContractAddress const *address)
{
  HashLookup out{.contract_hash = garbage_hash(), .deployed = true};
  auto status =
      co_await ctx.syscall<SyscallNo::kGetContractHash>(address,
                                                        out.contract_hash,
                                                        out.deployed);
  if (!status.has_value()) {
    ADD_FAILURE() << "GetContractHash host error: "
                  << status.error().error_code().message();
    co_return std::nullopt;
  }
  if (*status != SyscallErrorCode::kSyscallErrorCodeNone) {
    ADD_FAILURE() << "GetContractHash syscall error "
                  << std::to_underlying(*status);
    co_return std::nullopt;
  }
  co_return out;
}

// Runs GetContractHash's body directly against the handler's active frame.
HashLookup
get_contract_hash_direct(SystemCallHandler &handler,
                         ContractAddress const *address)
{
  HashLookup out{.contract_hash = garbage_hash(), .deployed = true};
  auto [status, gas] =
      syscall_GetContractHash_inner(handler, address, out.contract_hash,
                                    out.deployed)();
  EXPECT_TRUE(status.has_value());
  if (status.has_value()) {
    EXPECT_EQ(*status, SyscallErrorCode::kSyscallErrorCodeNone);
  }
  return out;
}

// A valid RV32 artifact: a deployment of it in the snapshot is translated when
// it loads, so placeholder bytes would not do.
Contract
make_rv32_contract()
{
  Contract contract(ContractType::kRv32);
  contract.rv32_contract().data.append_range(
      rv32::test_artifact::build_artifact({rv32::test_program::addi(0, 0, 0)},
                                          std::span<const uint8_t>{}));
  return contract;
}

// Accepts any rv32 contract without running it. These tests deploy rv32 code
// only to look up its hash, never to invoke it.
class NoopRv32Context : public RuntimeContext {
public:
  InvokeErrorCode verify_contract(
      Contract const &contract, NetworkConfigParams const & /*params*/,
      PreparedContract &out,
      std::optional<ContractRejectCode> & /*rejection*/) const override
  {
    out.rv32.emplace(*Rv32Contract::create(contract.rv32_contract(),
                                           rv32::Rv32Limits::defaults()));
    return InvokeErrorCode::None;
  }

  x23::Async<SystemStatus<std::unique_ptr<Runtime>>>
  make_new_runtime(DeployedContract const & /*unused*/,
                   SystemCallHandler * /*unused*/) const override
  {
    co_return nullptr;
  }
};

constexpr SHA256Hash kDeployNonce = []() {
  SHA256Hash nonce{};
  nonce[0] = 7;
  return nonce;
}();

SignedTransaction
make_tx(ContractAddress const &address, Runtime::MethodID method,
        Uniquifier uniquifier, x23::Vec<Contract> contracts_to_deploy = {})
{
  return SignedTransaction{
      .tx = Transaction{
          .invocation =
              Invocation{.invoked_address = address,
                         .entrypoint = entrypoint_from_method_id(method),
                         .gas_limit = kDefaultMaxTxGas,
                         .calldata = {}},
          .uniquifier = std::move(uniquifier),
          .contracts_to_deploy = std::move(contracts_to_deploy),
      }};
}

} // namespace

// NOLINTBEGIN(bugprone-unchecked-optional-access)

// With an address, the syscall reports the deployment there, or that nothing
// is deployed. Without one, it reports the code the current frame runs, which
// for an ordinary deployment is what its own address reports.
TEST_F(GetContractHashTest, ReportsSnapshotDeploymentsAndRunningCode)
{
  auto prober_addr = make_contract_address(1);
  auto other_addr = make_contract_address(2);
  auto empty_addr = make_contract_address(9);
  auto prober_contract = make_native_contract(0);
  auto other_contract = make_native_contract(1);
  const HashLookup prober{.contract_hash = sha256(*prober_contract),
                          .deployed = true};
  const HashLookup other{.contract_hash = sha256(*other_contract),
                         .deployed = true};
  ASSERT_NE(prober.contract_hash, other.contract_hash);

  std::unordered_map<Runtime::MethodID, NativeContract::function_t> fns;
  fns.emplace(0,
              [=](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
                EXPECT_EQ(co_await get_contract_hash(ctx, &other_addr), other);
                EXPECT_EQ(co_await get_contract_hash(ctx, &empty_addr),
                          kNothingDeployed);
                EXPECT_EQ(co_await get_contract_hash(ctx, nullptr), prober);
                EXPECT_EQ(co_await get_contract_hash(ctx, &prober_addr),
                          prober);
                co_return InvokeStatus<void>{};
              });
  std::unordered_map<int32_t, std::unique_ptr<NativeContract>> contract_map;
  contract_map.emplace(0, std::make_unique<NativeContract>(std::move(fns)));
  contract_map.emplace(
      1,
      std::make_unique<NativeContract>(
          std::unordered_map<Runtime::MethodID, NativeContract::function_t>{}));
  NativeContext context(std::move(contract_map));

  write_contract(prober_contract);
  write_contract(other_contract);
  write_deployment(prober_addr, prober_contract);
  write_deployment(other_addr, other_contract);
  setup_grant_storage_token(prober_addr, 1'000'000'000);

  auto handler = make_new_system_call_handler(make_tx(prober_addr, 0,
                                                      make_new_uniquifier()),
                                              context);
  ASSERT_TRUE(handler.root_invoke()().is_root_success());
}

// A deployment is visible to the rest of its transaction as soon as it is
// made, to no other transaction of its block, and to every transaction of
// later blocks.
TEST_F(GetContractHashTest, SeesDeploymentLikeAStorageWrite)
{
  auto deployer_addr = make_contract_address(1);
  auto deployer_contract = make_native_contract(0);
  auto rv32 = make_rv32_contract();
  const HashLookup deployed_lookup{.contract_hash = sha256(rv32),
                                   .deployed = true};
  auto deployed_addr = SystemCallHandler::static_get_deploy_address(
      deployer_addr, kDeployNonce, deployed_lookup.contract_hash);

  std::unordered_map<Runtime::MethodID, NativeContract::function_t> fns;
  // Method 0 deploys, looking before and after.
  fns.emplace(0,
              [=](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
                EXPECT_EQ(co_await get_contract_hash(ctx, &deployed_addr),
                          kNothingDeployed);
                ContractAddress out{};
                auto deploy = co_await ctx.syscall<SyscallNo::kDeployContract>(
                    kDeployNonce, deployed_lookup.contract_hash, out);
                EXPECT_TRUE(deploy.has_value() &&
                            *deploy == SyscallErrorCode::kSyscallErrorCodeNone);
                EXPECT_EQ(out, deployed_addr);
                EXPECT_EQ(co_await get_contract_hash(ctx, &deployed_addr),
                          deployed_lookup);
                co_return InvokeStatus<void>{};
              });
  // Method 1 only looks, recording what it saw for the test to check.
  auto saw_deployment = std::make_shared<std::optional<HashLookup>>();
  fns.emplace(1,
              [=](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
                *saw_deployment =
                    co_await get_contract_hash(ctx, &deployed_addr);
                co_return InvokeStatus<void>{};
              });
  std::unordered_map<int32_t, std::unique_ptr<NativeContract>> contract_map;
  contract_map.emplace(0, std::make_unique<NativeContract>(std::move(fns)));
  NativeContext native_context(std::move(contract_map));
  NoopRv32Context rv32_context;
  MultiplexedContext context(
      std::unordered_map<ContractType, std::pair<RuntimeContext const *, bool>>{
          {ContractType::kNative, {&native_context, false}},
          {ContractType::kRv32, {&rv32_context, false}}});

  write_contract(deployer_contract);
  write_deployment(deployer_addr, deployer_contract);
  setup_grant_storage_token(deployer_addr, 1'000'000'000);
  setup_grant_storage_token(deployed_addr, 1'000'000'000);

  {
    auto handler = make_new_system_call_handler(
        make_tx(deployer_addr, 0, make_new_uniquifier(), {rv32}), context);
    ASSERT_TRUE(handler.root_invoke()().is_root_success());
    ASSERT_EQ(handler.try_commit_transaction()(), ExecResult::ExecResultOK);
  }
  {
    // Another transaction in the same block runs against the snapshot.
    auto handler = make_new_system_call_handler(make_tx(deployer_addr, 1,
                                                        make_new_uniquifier()),
                                                context);
    ASSERT_TRUE(handler.root_invoke()().is_root_success());
    EXPECT_EQ(*saw_deployment, kNothingDeployed);
  }

  advance_block();
  saw_deployment->reset();
  {
    auto handler = make_new_system_call_handler(make_tx(deployer_addr, 1,
                                                        make_new_uniquifier()),
                                                context);
    ASSERT_TRUE(handler.root_invoke()().is_root_success());
    EXPECT_EQ(*saw_deployment, deployed_lookup);
  }
}

// A deployment made in a frame that rolls back is discarded with it, so the
// caller that catches the rollback sees nothing deployed.
TEST_F(GetContractHashTest, DiscardsDeploymentOfRevertedFrame)
{
  auto caller_addr = make_contract_address(1);
  auto deployer_addr = make_contract_address(2);
  auto caller_contract = make_native_contract(0);
  auto deployer_contract = make_native_contract(1);
  auto rv32 = make_rv32_contract();
  auto rv32_hash = sha256(rv32);
  auto deployed_addr =
      SystemCallHandler::static_get_deploy_address(deployer_addr, kDeployNonce,
                                                   rv32_hash);

  std::unordered_map<Runtime::MethodID, NativeContract::function_t> caller_fns;
  caller_fns.emplace(
      0, [=](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
        CopyableInvokeInputs inputs{
            .entrypoint_id = 0,
            .gas_limit = UINT64_MAX,
            .flags = std::to_underlying(InvokeFlag::None),
        };
        CopyableInvokeOutputs outputs{};
        auto r = co_await ctx.syscall<SyscallNo::kInvoke>(
            deployer_addr, std::span<const std::byte>{}, std::span<uint32_t>{},
            inputs, outputs);
        EXPECT_TRUE(r.has_value() &&
                    *r == SyscallErrorCode::kSyscallErrorCodeNone);
        EXPECT_EQ(outputs.frame_status, InvocationFrameStatusCode::Abort);
        EXPECT_EQ(co_await get_contract_hash(ctx, &deployed_addr),
                  kNothingDeployed);
        co_return InvokeStatus<void>{};
      });
  std::unordered_map<Runtime::MethodID, NativeContract::function_t>
      deployer_fns;
  deployer_fns.emplace(
      0, [=](NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
        ContractAddress out{};
        auto deploy =
            co_await ctx.syscall<SyscallNo::kDeployContract>(kDeployNonce,
                                                             rv32_hash, out);
        EXPECT_TRUE(deploy.has_value() &&
                    *deploy == SyscallErrorCode::kSyscallErrorCodeNone);
        EXPECT_EQ(co_await get_contract_hash(ctx, &deployed_addr),
                  (HashLookup{.contract_hash = rv32_hash, .deployed = true}));
        ctx.handler().set_return_buffer(ReturnBuffer{}, true, {});
        co_return InvokeStatus<void>{};
      });
  std::unordered_map<int32_t, std::unique_ptr<NativeContract>> contract_map;
  contract_map.emplace(0,
                       std::make_unique<NativeContract>(std::move(caller_fns)));
  contract_map.emplace(1, std::make_unique<NativeContract>(
                              std::move(deployer_fns)));
  NativeContext native_context(std::move(contract_map));
  NoopRv32Context rv32_context;
  MultiplexedContext context(
      std::unordered_map<ContractType, std::pair<RuntimeContext const *, bool>>{
          {ContractType::kNative, {&native_context, false}},
          {ContractType::kRv32, {&rv32_context, false}}});

  write_contract(caller_contract);
  write_contract(deployer_contract);
  write_deployment(caller_addr, caller_contract);
  write_deployment(deployer_addr, deployer_contract);
  setup_grant_storage_token(caller_addr, 1'000'000'000);
  setup_grant_storage_token(deployer_addr, 1'000'000'000);
  setup_grant_storage_token(deployed_addr, 1'000'000'000);

  auto handler = make_new_system_call_handler(
      make_tx(caller_addr, 0, make_new_uniquifier(), {rv32}), context);
  ASSERT_TRUE(handler.root_invoke()().is_root_success());
}

// The address-less form reports the hash the frame recorded when it started,
// not the address's deployment. invoke() records the code it resolved; here
// the frame is opened by hand with a hash that differs from the deployment, to
// tell the two apart.
TEST_F(GetContractHashTest, OmittedAddressReportsTheFrameRecordedHash)
{
  auto addr = make_contract_address(1);
  auto deployed_contract = make_native_contract(0);
  write_contract(deployed_contract);
  write_deployment(addr, deployed_contract);
  const HashLookup deployed{.contract_hash = sha256(*deployed_contract),
                            .deployed = true};
  HashLookup running{.contract_hash = {}, .deployed = true};
  running.contract_hash.fill(0x5C);
  ASSERT_NE(running, deployed);

  NativeContext context(
      std::unordered_map<int32_t, std::unique_ptr<NativeContract>>{});
  auto handler = make_new_system_call_handler(Transaction{}, context);
  auto frame =
      handler.start_frame(Invocation{.invoked_address = addr,
                                     .entrypoint = {},
                                     .gas_limit = kDefaultMaxTxGas,
                                     .calldata = {}},
                          std::to_underlying(InvokeFlag::None),
                          ValidatedAuthTokens{}, running.contract_hash);
  ASSERT_TRUE(frame.has_value());

  EXPECT_EQ(get_contract_hash_direct(handler, nullptr), running);
  EXPECT_EQ(get_contract_hash_direct(handler, &addr), deployed);

  ASSERT_TRUE(
      handler.finish_frame(InvokeStatus<void>{}, nullptr)().has_value());
}

// A frame a test opens with no code behind it reports its address's
// deployment, or nothing.
TEST_F(GetContractHashTest, FrameWithoutCodeReportsItsDeployment)
{
  auto deployed_addr = make_contract_address(1);
  auto empty_addr = make_contract_address(9);
  auto deployed_contract = make_native_contract(0);
  write_contract(deployed_contract);
  write_deployment(deployed_addr, deployed_contract);
  const HashLookup deployed{.contract_hash = sha256(*deployed_contract),
                            .deployed = true};

  NativeContext context(
      std::unordered_map<int32_t, std::unique_ptr<NativeContract>>{});
  for (auto [addr, expected] : {std::pair{deployed_addr, deployed},
                                std::pair{empty_addr, kNothingDeployed}}) {
    auto handler = make_new_system_call_handler(Transaction{}, context);
    auto frame = handler.start_frame(Invocation{.invoked_address = addr,
                                                .entrypoint = {},
                                                .gas_limit = kDefaultMaxTxGas,
                                                .calldata = {}},
                                     std::to_underlying(InvokeFlag::None),
                                     ValidatedAuthTokens{});
    ASSERT_TRUE(frame.has_value());
    EXPECT_EQ(get_contract_hash_direct(handler, nullptr), expected);
    ASSERT_TRUE(
        handler.finish_frame(InvokeStatus<void>{}, nullptr)().has_value());
  }
}

// NOLINTEND(bugprone-unchecked-optional-access)
// NOLINTEND(bugprone-exception-escape)
} // namespace hogd
