#include <cstdint>
#include <cstdlib>
#include <expected>
#include <print>
#include <string>

#include "exec_result.hh"
#include "hogd/base/cli.h"
#include "hogd/base/log.h"
#include "hogd/base/types.h"
#include "hogd/base/xdr_util.h"
#include "hogd/hog_exec/precompiles/context.h"
#include "hogd/hog_exec/runtime/native_contract_test_framework.h"
#include "hogd/hog_exec/runtime/runtime.h"
#include "hogd/hog_exec/shared.h"
#include "hogd/init.h"
#include "hogd/loadgen/erc20_experiment.h"
#include "loadgen.hh"
#include "rpc_types.hh"
#include "transaction.hh"
#include "types.hh"

namespace hogd {
namespace {

std::expected<void, std::string>
run_gas_usage_metric(uint32_t num_accounts)
{
  // Set up test framework (spins up DB server, executor, etc. in-process)
  NativeContractTestFramework framework(
      /*log=*/false, BlockExecutionMode::kBlockExecutionModeProposal,
      /*empty_genesis=*/false);

  // Create ERC20 experiment
  auto exp = ERC20ExperimentState(ERC20PaymentsConfig{
      .num_addresses = num_accounts,
  });

  auto context = make_hog_exec_context();

  // Generate experiment (creates genesis configuration and init txs)
  auto init_result = exp.generate_experiment();
  if (!init_result.has_value()) {
    return std::unexpected<std::string>("Failed to generate ERC20 experiment");
  }

  // Run genesis configuration initialization
  framework.run_genesis_initialization(
      init_result.value().genesis_configuration);

  auto run_initialization_block =
      [&](auto const &init_block) -> std::expected<void, std::string> {
    for (auto const &tx : init_block) {
      // Create a new runtime context for each transaction (it's moved into
      // handler)
      auto handler = framework.make_new_system_call_handler(tx, *context);
      auto invoke_result = handler.root_invoke()();
      if (!invoke_result.is_root_success()) {
        return std::unexpected<std::string>(
            "Initialization transaction execution failed");
      }
      if (auto r = handler.try_commit_transaction()();
          r != ExecResult::ExecResultOK) {
        return std::unexpected<std::string>(
            "Failed to commit initialization transaction");
      }
    }
    framework.advance_block();
    return {};
  };

  // The ceremony deploys the configured contracts before the regular
  // initialization transactions mint the benchmark balances.
  if (auto ran =
          run_initialization_block(init_result.value().genesis_ceremony_txs);
      !ran) {
    return ran;
  }
  for (auto const &init_block : init_result.value().initialization_txs) {
    if (auto ran = run_initialization_block(init_block); !ran) {
      return ran;
    }
  }

  // Extend experiment to get one work transaction
  const BlockHeight expiry_height = 1'000'000;
  auto extend_result = exp.extend_experiment(1, expiry_height)();
  if (!extend_result.has_value()) {
    return std::unexpected<std::string>("Failed to extend ERC20 experiment");
  }

  SignedTransactionBatch work_txs;
  parallel_batch_to_t(extend_result.value().work_txs, work_txs,
                      kNoBatchSizeLimit)();
  if (work_txs.empty()) {
    return std::unexpected<std::string>(
        "No transactions generated from extend");
  }

  // Execute the first transaction from extend()
  auto const &tx = work_txs[0];
  std::println("Executing transaction...");

  // Create a new runtime context for the transaction (it's moved into handler)
  auto handler = framework.make_new_system_call_handler(tx, *context);
  auto invoke_result = handler.root_invoke()();

  if (!invoke_result.is_root_success()) {
    return std::unexpected<std::string>("Transaction execution failed");
  }

  // Commit the transaction
  if (auto r = handler.try_commit_transaction()();
      r != ExecResult::ExecResultOK) {
    return std::unexpected<std::string>("Failed to commit transaction");
  }

  // Print gas consumption
  std::println("ERC20 Payment Experiment: Gas consumed: {}",
               invoke_result.gas_consumed_);
  return {};
}

} // namespace
} // namespace hogd

namespace {
void
usage(char *argv[])
{
  std::println("Usage: {} [-a <num_accounts>]", argv[0]);
  std::println("  -a <num_accounts>  Number of accounts (default: 2)");
  exit(EXIT_FAILURE);
}
} // namespace

int
main(int argc, char *argv[]) // NOLINT(bugprone-exception-escape)
{
  auto ret = hogd::hogd_init(argc, argv);
  if (ret)
    return ret;

  // The commit path (HogexecMetrics::mark_tx_success) increments the executor
  // metric counters unconditionally, so they must be registered first.
  hogd::init_hog_exec_metrics();

  uint32_t num_accounts = 2; // default

  int opt;
  // NOLINTBEGIN(misc-include-cleaner)
  while ((opt = getopt(argc, argv, "a:h")) != -1) {
    switch (opt) {
    case 'a':
      num_accounts =
          hogd::parse_integer_arg<uint32_t>("-a", optarg, argv, usage);
      break;
    case 'h':
      usage(argv);
      break;
    default:
      usage(argv);
    }
  }
  // NOLINTEND(misc-include-cleaner)

  if (auto ran = hogd::run_gas_usage_metric(num_accounts); !ran) {
    hogd::error("{}", ran.error());
    return EXIT_FAILURE;
  }

  return EXIT_SUCCESS;
}
