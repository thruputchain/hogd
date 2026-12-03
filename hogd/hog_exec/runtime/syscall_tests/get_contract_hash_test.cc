#include <gtest/gtest.h>

#include <memory>
#include <utility>

#include "built_contracts/no_syscall_test.h"
#include "exec_result.hh"
#include "ffi_enums.hh"
#include "hogd/base/network_config_params.h"
#include "hogd/base/types.h"
#include "hogd/crypto/crypto.h"
#include "hogd/genesis/genesis_configuration.h"
#include "hogd/hog_exec/common/status.h"
#include "hogd/hog_exec/components/contract_trait.h"
#include "hogd/hog_exec/precompiles/context.h"
#include "hogd/hog_exec/runtime/native_contract_test_framework.h"
#include "hogd/hog_exec/runtime/runtime.h"
#include "hogd/hog_exec/runtime/syscall_handler.h"
#include "hogd/hog_exec/runtime/syscall_inner.h"
#include "invoke_flag.hh"
#include "rpc_types.hh"
#include "syscall_error.hh"
#include "transaction.hh"
#include "types.hh"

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

  static constexpr ContractAddress kContractAddress = make_contract_address(1);
  static constexpr ContractAddress kEmptyAddress = make_contract_address(9);
  static constexpr SHA256Hash kDeployNonce{7};

  void SetUp() override
  {
    contract_ = ContractTraitMeta<no_syscall_test::NoSyscallTest>::load_rv32();
    contract_hash_ = sha256(*contract_);
    write_contract(contract_);
    write_deployment(kContractAddress, contract_);
    deployed_address_ =
        SystemCallHandler::static_get_deploy_address(kContractAddress,
                                                     kDeployNonce,
                                                     contract_hash_);
    setup_grant_storage_token(kContractAddress, 1'000'000'000);
    setup_grant_storage_token(deployed_address_, 1'000'000'000);
    runtime_context_ = make_hog_exec_context();
  }

  static Invocation invocation(ContractAddress const &address)
  {
    return Invocation{.invoked_address = address,
                      .entrypoint = {},
                      .gas_limit = kDefaultMaxTxGas,
                      .calldata = {}};
  }

  // A transaction whose root invocation is of address.
  SystemCallHandler make_handler(ContractAddress const &address)
  {
    return make_new_system_call_handler(Transaction{.invocation =
                                                        invocation(address),
                                                    .uniquifier =
                                                        make_new_uniquifier()},
                                        *runtime_context_);
  }

  // Opens a frame at address, the root frame if none is open yet.
  static std::unique_ptr<InvocationFrameTrace>
  open_frame(SystemCallHandler &handler, ContractAddress const &address)
  {
    return handler
        .start_frame(invocation(address), std::to_underlying(InvokeFlag::None),
                     ValidatedAuthTokens{})
        .value();
  }

  static void close_frame(SystemCallHandler &handler,
                          std::unique_ptr<InvocationFrameTrace> parent_trace,
                          InvokeStatus<void> result = {})
  {
    auto finished =
        handler.finish_frame(std::move(result), std::move(parent_trace))();
    ASSERT_TRUE(finished.has_value());
    if (handler.last_frame_finished()) {
      // What root_invoke() does after the root frame, so the transaction can
      // commit.
      EXPECT_TRUE(handler.finalize_after_root_frame(std::move(finished->first))
                      .is_root_success());
    }
  }

  // From a frame at kContractAddress, deploys the contract at
  // deployed_address_.
  void deploy(SystemCallHandler &handler) const
  {
    auto status = handler.deploy_contract(kDeployNonce, contract_hash_)();
    ASSERT_TRUE(status.has_value() && status->has_value());
    EXPECT_EQ(**status, deployed_address_);
  }

  static Lookup get_contract_hash(SystemCallHandler &handler,
                                  ContractAddress const *address)
  {
    SHA256Hash out = kUntouched;
    auto status = syscall_GetContractHash_inner(handler, address, out)().first;
    EXPECT_TRUE(status.has_value());
    return {status.value_or(SyscallErrorCode::kSyscallErrorCodeNone), out};
  }

  std::shared_ptr<const Contract> contract_;
  SHA256Hash contract_hash_{};
  ContractAddress deployed_address_{};
  std::unique_ptr<RuntimeContext> runtime_context_;
};

// With an address, the deployment there, or StorageKeyNotExist. Without one,
// the code the current frame runs.
TEST_F(GetContractHashTest, ReportsDeploymentsAndRunningCode)
{
  auto handler = make_handler(kContractAddress);
  auto root = open_frame(handler, kContractAddress);
  EXPECT_EQ(get_contract_hash(handler, nullptr), found(contract_hash_));
  EXPECT_EQ(get_contract_hash(handler, &kContractAddress),
            found(contract_hash_));
  EXPECT_EQ(get_contract_hash(handler, &kEmptyAddress), kNothingDeployed);
  close_frame(handler, std::move(root));
}

// A root frame at an address with nothing deployed runs the default wallet, so
// that is the code it reports. Given explicitly, the address still has nothing
// deployed, as an Invoke of it would find.
TEST_F(GetContractHashTest, RootFrameWithNothingDeployedReportsDefaultWallet)
{
  auto handler = make_handler(kEmptyAddress);
  auto root = open_frame(handler, kEmptyAddress);
  EXPECT_EQ(get_contract_hash(handler, nullptr),
            found(native_default_wallet_hash().hash));
  EXPECT_EQ(get_contract_hash(handler, &kEmptyAddress), kNothingDeployed);
  close_frame(handler, std::move(root));
}

// A deployment is visible to the rest of its transaction once made, and is
// discarded with a frame that rolls back.
TEST_F(GetContractHashTest, SeesDeploymentsOfItsTransaction)
{
  auto handler = make_handler(kContractAddress);
  auto root = open_frame(handler, kContractAddress);

  auto child = open_frame(handler, kContractAddress);
  EXPECT_EQ(get_contract_hash(handler, &deployed_address_), kNothingDeployed);
  deploy(handler);
  EXPECT_EQ(get_contract_hash(handler, &deployed_address_),
            found(contract_hash_));
  close_frame(handler, std::move(child),
              InvokeError{InvokeErrorCode::Deterministic});
  EXPECT_EQ(get_contract_hash(handler, &deployed_address_), kNothingDeployed);

  deploy(handler);
  EXPECT_EQ(get_contract_hash(handler, &deployed_address_),
            found(contract_hash_));
  close_frame(handler, std::move(root));
}

// A committed deployment is not visible to another transaction of its block,
// which runs against the block's snapshot, and is from the next block.
TEST_F(GetContractHashTest, SeesCommittedDeploymentFromTheNextBlock)
{
  {
    auto handler = make_handler(kContractAddress);
    auto root = open_frame(handler, kContractAddress);
    deploy(handler);
    close_frame(handler, std::move(root));
    ASSERT_EQ(handler.try_commit_transaction()(), ExecResult::ExecResultOK);
  }
  auto look = [this]() {
    auto handler = make_handler(kContractAddress);
    auto root = open_frame(handler, kContractAddress);
    auto lookup = get_contract_hash(handler, &deployed_address_);
    close_frame(handler, std::move(root));
    return lookup;
  };
  EXPECT_EQ(look(), kNothingDeployed);
  advance_block();
  EXPECT_EQ(look(), found(contract_hash_));
}

} // namespace hogd
