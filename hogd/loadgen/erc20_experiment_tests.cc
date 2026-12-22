#include <gtest/gtest.h>

#include <algorithm>
#include <memory>
#include <optional>
#include <set>
#include <span>

#include "exec_result.hh"
#include "hogd/base/string.h"
#include "hogd/base/types.h"
#include "hogd/base/xdr_util.h"
#include "hogd/crypto/crypto.h"
#include "hogd/hog_exec/precompiles/context.h"
#include "hogd/hog_exec/runtime/native_contract_test_framework.h"
#include "hogd/hog_exec/runtime/runtime.h"
#include "hogd/hog_exec/test_main.h"
#include "hogd/loadgen/erc20_basic_auth_experiment.h"
#include "hogd/loadgen/erc20_experiment.h"
#include "hogd/loadgen/loadgen_server.h"
#include "hogd/loadgen/status.h"
#include "loadgen.hh"
#include "rpc_types.hh"
#include "transaction.hh"
#include "types.hh"

namespace hogd {

// NOLINTNEXTLINE(misc-use-internal-linkage)
class ERC20ExperimentTest : public ::testing::Test,
                            public NativeContractTestFramework {
public:
  ERC20ExperimentTest()
    : NativeContractTestFramework(
          /*log=*/false, BlockExecutionMode::kBlockExecutionModeProposal,
          /*empty_genesis=*/false)
  {}

protected:
  std::set<Uniquifier> uniquifiers_;

  void check_uniquifier(const Uniquifier &uniquifier)
  {
    EXPECT_TRUE(uniquifiers_.insert(uniquifier).second);
  }

  void run_initialization_block(InitializationBlock const &block)
  {
    for (auto const &tx : block) {
      check_uniquifier(tx.tx.uniquifier);
      auto handler = make_new_system_call_handler(tx, *runtime_context_);
      auto invoke_res = handler.root_invoke()();
      ASSERT_TRUE(invoke_res.is_root_success())
          << "invoke error: " << invoke_res.result_.error().raw_code()
          << ", gas consumed: " << invoke_res.gas_consumed_;
      auto res = handler.try_commit_transaction()();
      ASSERT_TRUE(res == ExecResult::ExecResultOK);
      ASSERT_TRUE(handler.emit_events(ExecResult::ExecResultOK,
                                      ProposedTransaction{.signed_tx = tx})());
    }
    advance_block();
  }

  void run_initialization(LoadgenSuccessResult const &result)
  {
    run_genesis_initialization(result.genesis_configuration);
    run_initialization_block(result.genesis_ceremony_txs);
    for (auto const &init_block : result.initialization_txs) {
      run_initialization_block(init_block);
    }
  }

  std::unique_ptr<RuntimeContext> runtime_context_;

  void SetUp() override { runtime_context_ = make_hog_exec_context(); }

  // Runs the erc20 payments experiment's genesis and initialization/mint
  // blocks in-process, then returns 100 wallet-authorized transfer work txs.
  SignedTransactionBatch make_payments_work_txs(CryptographicScheme scheme)
  {
    auto state = std::make_shared<ERC20ExperimentState>(
        ERC20PaymentsConfig{
            .num_addresses = 10,
        },
        scheme);
    auto result = state->generate_experiment();
    EXPECT_TRUE(result.has_value());
    if (!result.has_value()) {
      return {};
    }
    run_initialization(result.value());

    LoadgenStatus<LoadgenExtension> work_txs_raw =
        state->extend_experiment(100, 10)();
    EXPECT_TRUE(work_txs_raw.has_value());
    if (!work_txs_raw.has_value()) {
      return {};
    }
    SignedTransactionBatch work_txs;
    parallel_batch_to_t(work_txs_raw.value().work_txs, work_txs,
                        kNoBatchSizeLimit)();
    EXPECT_EQ(work_txs.size(), 100);
    return work_txs;
  }

  // Runs the full erc20 payments experiment in-process: genesis deploy, the
  // initialization/mint blocks, then 100 wallet-authorized transfer work txs.
  void run_payments_experiment(
      CryptographicScheme scheme = CryptographicScheme::Ed25519)
  {
    SignedTransactionBatch work_txs = make_payments_work_txs(scheme);
    ASSERT_EQ(work_txs.size(), 100);

    std::optional<GasAmount> gas_used;

    for (auto &tx : work_txs) {
      check_uniquifier(tx.tx.uniquifier);
      auto handler = make_new_system_call_handler(tx, *runtime_context_);
      auto invoke_res = handler.root_invoke()();
      ASSERT_TRUE(invoke_res.is_root_success());
      // The wallet ignores how its inner call ends, so check that the ERC20
      // transfer ran: it, not the wallet, emits the root frame's events.
      auto events = handler.copy_last_frame_emissions().events;
      ASSERT_TRUE(std::ranges::any_of(events, [&](const auto &event) {
        return event.contract_address != tx.tx.invocation.invoked_address;
      }));
      auto res = handler.try_commit_transaction()();
      ASSERT_TRUE(res == ExecResult::ExecResultOK);
      if (!gas_used) {
        gas_used = invoke_res.gas_consumed_;
      }
      ASSERT_EQ(invoke_res.gas_consumed_, gas_used.value());
      ASSERT_TRUE(handler.emit_events(ExecResult::ExecResultOK,
                                      ProposedTransaction{.signed_tx = tx})());
    }
  }
};

// Same payments workload, but the erc20 and wallet contracts are the compiled
// rv32 artifacts run through the RV32 runtime. Exercises the rv32 wallet
// do_action -> ed25519 verify -> cross-call erc20 transfer path end to end.
TEST_F(ERC20ExperimentTest, BasicRv32)
{
  run_payments_experiment();
}

// The same payments workload with ML-DSA-65 wallets: simple_wallet_mldsa
// checks each payment's ML-DSA-65 signature in the contract.
TEST_F(ERC20ExperimentTest, MlDsa65Rv32)
{
  run_payments_experiment(CryptographicScheme::MlDsa65);
}

// simple_wallet_mldsa checks the signature, not just its shape: a payment
// sent to a wallet whose owner did not sign it, or with a corrupted
// signature, reverts the root frame (a contract throw is an Abort, which
// root_invoke still reports as root success).
TEST_F(ERC20ExperimentTest, MlDsa65WalletRejectsBadSignatures)
{
  SignedTransactionBatch work_txs =
      make_payments_work_txs(CryptographicScheme::MlDsa65);
  ASSERT_EQ(work_txs.size(), 100);

  auto commit_result = [&](SignedTransaction const &tx) {
    auto handler = make_new_system_call_handler(tx, *runtime_context_);
    auto invoke_res = handler.root_invoke()();
    EXPECT_TRUE(invoke_res.is_root_success());
    ExecResult res = handler.try_commit_transaction()();
    EXPECT_TRUE(
        handler.emit_events(res, ProposedTransaction{.signed_tx = tx})());
    return res;
  };

  SignedTransaction other_owner = work_txs[0];
  auto other = std::ranges::find_if(work_txs, [&](const auto &t) {
    return t.tx.invocation.invoked_address !=
           other_owner.tx.invocation.invoked_address;
  });
  ASSERT_NE(other, work_txs.end());
  other_owner.tx.invocation.invoked_address =
      other->tx.invocation.invoked_address;
  EXPECT_EQ(commit_result(other_owner),
            ExecResult::ExecResultTxRootFrameReverted);

  // The do_action calldata leads with the 3,309-byte signature.
  SignedTransaction corrupted = work_txs[0];
  ASSERT_GT(corrupted.tx.invocation.calldata.size(), 3'309U);
  corrupted.tx.invocation.calldata[1'000] ^= 0x01;
  EXPECT_EQ(commit_result(corrupted),
            ExecResult::ExecResultTxRootFrameReverted);

  // An untouched payment still goes through. (work_txs[0]'s uniquifier is
  // spent: a reverted transaction still consumes it.)
  EXPECT_EQ(commit_result(work_txs.back()), ExecResult::ExecResultOK);
}

// The in-process LoadgenRpc entry point signs in the scheme it is given, and
// the RPC one keeps Ed25519.
TEST_F(ERC20ExperimentTest, LoadgenRpcSignsPaymentsInTheGivenScheme)
{
  const ERC20PaymentsConfig config{.num_addresses = 10, .network_hash = {}};
  auto do_action_signature_bytes = [](LoadgenRpc &loadgen,
                                      const LoadgenResult &generated) {
    EXPECT_EQ(generated.error(), LoadgenRPCError::kLoadgenRPCErrorOK);
    LoadgenExtensionResult extended =
        loadgen.extend_experiment(generated.success().context_id, 1, 10)();
    EXPECT_EQ(extended.error(), LoadgenRPCError::kLoadgenRPCErrorOK);
    SignedTransactionBatch txs;
    parallel_batch_to_t(extended.success().work_txs, txs, kNoBatchSizeLimit)();
    EXPECT_EQ(txs.size(), 1);
    return txs.empty() ? 0 : txs[0].tx.invocation.calldata.size();
  };

  LoadgenRpc loadgen;
  ExperimentConfig rpc_config(ExperimentType::kExperimentTypeERC20Payments);
  rpc_config.erc20_payments() = config;
  const size_t ed25519_bytes =
      do_action_signature_bytes(loadgen,
                                loadgen.generate_experiment(rpc_config));
  const size_t mldsa_bytes =
      do_action_signature_bytes(loadgen,
                                loadgen.generate_erc20_payments_experiment(
                                    config, CryptographicScheme::MlDsa65));
  // The same payment, with a 3,309-byte signature in place of a 64-byte one.
  EXPECT_EQ(mldsa_bytes - ed25519_bytes, 3'309U - 64U);
}

TEST_F(ERC20ExperimentTest, BasicAuth)
{
  auto state =
      std::make_shared<ERC20BasicAuthExperimentState>(ERC20PaymentsConfig{
          // Cross the genesis ceremony's per-transaction distribution limit
          // so this test exercises a multi-transaction ceremony.
          .num_addresses = 17,
      });
  auto result = state->generate_experiment();
  ASSERT_TRUE(result.has_value());

  run_initialization(result.value());

  std::optional<GasAmount> gas_used;

  LoadgenStatus<LoadgenExtension> work_txs_raw =
      state->extend_experiment(100, 10)();
  ASSERT_TRUE(work_txs_raw.has_value());

  SignedTransactionBatch work_txs;
  parallel_batch_to_t(work_txs_raw.value().work_txs, work_txs,
                      kNoBatchSizeLimit)();
  ASSERT_EQ(work_txs.size(), 100);
  for (auto &tx : work_txs) {
    check_uniquifier(tx.tx.uniquifier);
    auto handler = make_new_system_call_handler(tx, *runtime_context_);
    auto invoke_res = handler.root_invoke()();
    ASSERT_TRUE(invoke_res.is_root_success());
    auto res = handler.try_commit_transaction()();
    ASSERT_TRUE(res == ExecResult::ExecResultOK);
    if (!gas_used) {
      gas_used = invoke_res.gas_consumed_;
    }
    ASSERT_EQ(invoke_res.gas_consumed_, gas_used.value());
    ASSERT_TRUE(handler.emit_events(ExecResult::ExecResultOK,
                                    ProposedTransaction{.signed_tx = tx})());
  }
}

TEST_F(ERC20ExperimentTest, BasicAuthGenesisIsStableAcrossRegeneration)
{
  ERC20PaymentsConfig config{.num_addresses = 10};

  auto state1 = std::make_shared<ERC20BasicAuthExperimentState>(config);
  auto state2 = std::make_shared<ERC20BasicAuthExperimentState>(config);

  auto result1 = state1->generate_experiment();
  auto result2 = state2->generate_experiment();

  ASSERT_TRUE(result1.has_value());
  ASSERT_TRUE(result2.has_value());
  EXPECT_EQ(result1.value().genesis_configuration,
            result2.value().genesis_configuration);
  EXPECT_EQ(result1.value().genesis_ceremony_txs,
            result2.value().genesis_ceremony_txs);
  EXPECT_EQ(result1.value().initialization_txs,
            result2.value().initialization_txs);
}

TEST_F(ERC20ExperimentTest, DISABLED_ManyAccounts)
{
  auto state = std::make_shared<ERC20ExperimentState>(ERC20PaymentsConfig{
      .num_addresses = 1000,
  });
  auto result = state->generate_experiment();
  ASSERT_TRUE(result.has_value());

  run_initialization(result.value());

  std::optional<GasAmount> gas_used;

  LoadgenStatus<LoadgenExtension> work_txs_raw =
      state->extend_experiment(10000, 10)();
  ASSERT_TRUE(work_txs_raw.has_value());

  SignedTransactionBatch work_txs;
  parallel_batch_to_t(work_txs_raw.value().work_txs, work_txs,
                      kNoBatchSizeLimit)();
  for (auto &tx : work_txs) {
    check_uniquifier(tx.tx.uniquifier);
    auto handler = make_new_system_call_handler(tx, *runtime_context_);
    auto invoke_res = handler.root_invoke()();
    ASSERT_TRUE(invoke_res.is_root_success());
    auto res = handler.try_commit_transaction()();
    ASSERT_TRUE(res == ExecResult::ExecResultOK);
    if (!gas_used) {
      gas_used = invoke_res.gas_consumed_;
    }
    ASSERT_EQ(invoke_res.gas_consumed_, gas_used.value());
    ASSERT_TRUE(handler.emit_events(ExecResult::ExecResultOK,
                                    ProposedTransaction{.signed_tx = tx})());
  }
}

// The Ed25519 erc20_payments experiment, which the long-running loadgen
// benchmarks use, keeps the genesis and initialization bytes it had before
// the ML-DSA-65 wallet. The digests were taken from that code, and move
// only when the built contracts do (last: SDK 0.68.0-rc.3) or, for the genesis
// configuration, the stock network config does.
TEST_F(ERC20ExperimentTest, Ed25519ExperimentKeepsItsBytes)
{
  auto state = std::make_shared<ERC20ExperimentState>(ERC20PaymentsConfig{
      .num_addresses = 10,
  });
  auto result = state->generate_experiment();
  ASSERT_TRUE(result.has_value());
  auto hex = [](const SHA256Hash &h) {
    return encode_hex(std::as_bytes(std::span(h)));
  };
  EXPECT_EQ(hex(sha256(result->genesis_configuration)),
            "809acd5530ec36238fcacf0c4776c56761ea28020973fd634efc832c78752cbb");
  EXPECT_EQ(hex(sha256(result->genesis_ceremony_txs)),
            "5b872fac841a4af0d85a6f52ffef470b956874e3f5623ef2658e15d33f072400");
  EXPECT_EQ(hex(sha256(result->initialization_txs)),
            "1f3fb1f8d73d61adab68561235b22c0fb5ed094666e662fd77b9d2a468d283dc");
}

} // namespace hogd

int
main(int argc, char *argv[]) // NOLINT(bugprone-exception-escape)
{
  return hogd::run_hog_exec_tests(argc, argv);
}
