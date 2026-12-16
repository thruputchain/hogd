#include "hogd/loadgen/token_experiment.h"

#include <algorithm>
#include <cassert>
#include <future>
#include <limits>
#include <memory>
#include <random>
#include <span>
#include <tuple>
#include <utility>
#include <vector>

#include "built_contracts/itc_token.h"
#include "built_contracts/simple_wallet.h"
#include "built_contracts/simple_wallet_mldsa.h"
#include "contract.hh"
#include "hogd/base/cleanup.h"
#include "hogd/base/log.h"
#include "hogd/base/types.h"
#include "hogd/base/worker_pool.h"
#include "hogd/base/xdr_util.h"
#include "hogd/crypto/crypto.h"
#include "hogd/crypto/mldsa_signer.h"
#include "hogd/genesis/genesis_configuration.h"
#include "hogd/hog_exec/components/contract_trait.h"
#include "hogd/loadgen/status.h"
#include "hogd/storage_cost/storage_cost_model.h"
#include "loadgen.hh"
#include "storage_item.hh"
#include "transaction.hh"
#include "types.hh"
#include "x23/async.h"
#include "x23/serialize.h"
#include "x23/vec.h"

namespace hogd {

namespace {
SHA256Hash
make_nonce(uint64_t value)
{
  return sha256(value);
}

BlockHeight
make_init_mint_expiry_height(size_t mint_index)
{
  // We cannot have more than [kReplayCacheNoncesMaxLen] uniquifiers per wallet
  // for a given expiry height. In other words, for all txs that expire at some
  // height x, no more than [kReplayCacheNoncesMaxLen] txs can be from the same
  // wallet. Any excess txs will fail with [ExecResultTxNonDeterministicError].
  constexpr size_t kInitMintUniquifiersPerHeight = kReplayCacheNoncesMaxLen;
  return BlockHeight{1'000'000'000} +
         static_cast<BlockHeight>(mint_index / kInitMintUniquifiersPerHeight);
}

std::tuple<int64_t, uint64_t>
make_amount(int128_t amount)
{
  return std::make_tuple(amount >> 64, amount & 0xffffffffffffffffULL);
}

SHA256Hash
make_wallet_seed(SHA256Hash const &wallet_contract_hash, size_t wallet_index)
{
  return sha256(x23::serialize(wallet_contract_hash,
                               static_cast<uint64_t>(wallet_index)));
}

using simple_wallet_meta = ContractTraitMeta<simple_wallet::SimpleWallet>;
using mldsa_wallet_meta =
    ContractTraitMeta<simple_wallet_mldsa::SimpleWalletMlDsa>;
} // namespace

Calldata
TokenExperimentState::wallet_initialize_calldata(const WalletInfo &wallet) const
{
  switch (scheme_) {
  case CryptographicScheme::Ed25519:
    return simple_wallet_meta::make_calldata<u8"initialize">(
        wallet.public_key.ed25519());
  case CryptographicScheme::MlDsa65:
    return mldsa_wallet_meta::make_calldata<u8"initialize">(
        *wallet.public_key.mldsa65());
  }
  panic("TokenExperimentState: no wallet for scheme {}",
        std::to_underlying(scheme_));
}

Calldata
TokenExperimentState::wallet_do_action_calldata(
    const WalletInfo &wallet, const Calldata &internal_calldata) const
{
  // NOLINTBEGIN(bugprone-unchecked-optional-access)
  switch (scheme_) {
  case CryptographicScheme::Ed25519:
    return simple_wallet_meta::make_calldata<u8"do_action">(
        ed25519_sign(wallet.secret_key.ed25519(), internal_calldata).value(),
        internal_calldata);
  case CryptographicScheme::MlDsa65:
    // Deterministic ML-DSA (zero rnd): the same experiment signs the same
    // bytes.
    return mldsa_wallet_meta::make_calldata<u8"do_action">(
        mldsa65_sign_with_rnd(*wallet.secret_key.mldsa65(), internal_calldata,
                              {}, MlDsaRnd{})
            .value(),
        internal_calldata);
  }
  // NOLINTEND(bugprone-unchecked-optional-access)
  panic("TokenExperimentState: no wallet for scheme {}",
        std::to_underlying(scheme_));
}

void
TokenExperimentState::initialize_wallets(SHA256Hash const &wallet_contract_hash)
{
  wallets_.reserve(config_.num_addresses + 1);
  for (size_t i = 0; i < config_.num_addresses + 1; ++i) {
    const SHA256Hash seed = make_wallet_seed(wallet_contract_hash, i);
    WalletInfo wallet{
        .address = calculate_genesis_deployment_address(wallet_contract_hash,
                                                        make_nonce(i)),
        .initial_nonce = make_nonce(i),
    };
    wallet.public_key = PublicKey(scheme_);
    wallet.secret_key = SecretKey(scheme_);
    switch (scheme_) {
    case CryptographicScheme::Ed25519:
      std::tie(wallet.public_key.ed25519(), wallet.secret_key.ed25519()) =
          ed25519_keygen_from_seed(std::as_bytes(std::span(seed)));
      break;
    case CryptographicScheme::MlDsa65:
    {
      const auto key = MlDsa65SigningKey::from_seed(seed);
      wallet.public_key.mldsa65() = key.public_key();
      wallet.secret_key.mldsa65() = key.secret_key();
      break;
    }
    }
    wallets_.push_back(std::move(wallet));
  }
}

LoadgenStatus<LoadgenSuccessResult>
TokenExperimentState::generate_experiment()
{
  using token_meta = ContractTraitMeta<itc_token::ThruputToken>;

  if (!check_config_valid()) {
    return LoadgenError{LoadgenRPCError::kLoadgenRPCErrorInvalidConfig};
  }

  auto token_contract = token_meta::load_rv32();
  std::shared_ptr<Contract> wallet_contract;
  ContractEntrypointID wallet_initialize{};
  switch (scheme_) {
  case CryptographicScheme::Ed25519:
    wallet_contract = simple_wallet_meta::load_rv32();
    wallet_initialize = simple_wallet_meta::entrypoint<u8"initialize">();
    do_action_entrypoint_ = simple_wallet_meta::entrypoint<u8"do_action">();
    break;
  case CryptographicScheme::MlDsa65:
    wallet_contract = mldsa_wallet_meta::load_rv32();
    wallet_initialize = mldsa_wallet_meta::entrypoint<u8"initialize">();
    do_action_entrypoint_ = mldsa_wallet_meta::entrypoint<u8"do_action">();
    break;
  }
  if (!wallet_contract) {
    panic("TokenExperimentState: no wallet contract for scheme {}",
          std::to_underlying(scheme_));
  }
  assert(token_contract);

  initialize_wallets(sha256(*wallet_contract));

  const ContractAddress owner_address = get_owner_address();

  constexpr int128_t kWalletInitialNativeTokensEpsilon = 100'000;
  const auto num_initial_allocations =
      static_cast<int128_t>(wallets_.size()) + 1;
  const int128_t wallet_initial_native_tokens =
      (std::numeric_limits<int128_t>::max() / num_initial_allocations) -
      kWalletInitialNativeTokensEpsilon;
  GenesisConfigurationBuilder builder;
  builder.add_distribution(
      token_contract, make_nonce(0),
      ContractTraitMeta<itc_token::FixtureInit>::entrypoint<u8"initialize">(),
      ContractTraitMeta<itc_token::FixtureInit>::make_calldata<u8"initialize">(
          owner_address),
      // The number of native tokens each wallet starts with.
      wallet_initial_native_tokens);
  token_address_ = calculate_genesis_deployment_address(sha256(*token_contract),
                                                        make_nonce(0));

  // initialize wallets
  for (auto const &wallet : wallets_) {
    // Initialize with an arbitrarily large amount, so that the wallets have
    // storage available to support their token balances. This will be changed
    // in the future, with whatever initialization procedures we use, but it
    // works for now.
    builder.add_distribution(wallet_contract, wallet.initial_nonce,
                             wallet_initialize,
                             wallet_initialize_calldata(wallet),
                             wallet_initial_native_tokens);
  }

  // make mint txs
  x23::Vec<SignedTransaction> mint_txs;
  mint_txs.reserve(config_.num_addresses);
  for (size_t i = 1; i <= config_.num_addresses; ++i) {

    // has to match the deserialized objects in simple_wallet::do_action
    Calldata internal_calldata = x23::serialize(
        token_address_,
        ContractTraitMeta<itc_token::ThruputTokenMint>::entrypoint<u8"mint">(),
        GasAmount{1'000'000},
        ContractTraitMeta<itc_token::ThruputTokenMint>::make_calldata<u8"mint">(
            wallets_[i].address, make_amount(int128_t{1'000'000'000})));

    auto calldata = wallet_do_action_calldata(wallets_[0], internal_calldata);

    auto tx = SignedTransaction{
        .tx =
            Transaction{
                .invocation =
                    Invocation{
                        .invoked_address = owner_address,
                        .entrypoint = do_action_entrypoint_,
                        .gas_limit = work_gas_limit(),
                        .calldata = std::move(calldata),
                    },
                .uniquifier =
                    Uniquifier{.block_expiry_height =
                                   make_init_mint_expiry_height(i - 1),
                               .nonce = i},
            },
    };
    mint_txs.push_back(tx);
  }

  x23::Vec<InitializationBlock> initialization_txs;
  initialization_txs.reserve(1);
  initialization_txs.emplace_back(std::move(mint_txs));

  const StorageCostModel cost_model = StorageCostModel::default_cost_model();
  auto root_contract = load_stock_genesis_root_contract();
  assert(root_contract);
  InitializationBlock genesis_ceremony_txs;
  genesis_ceremony_txs.append_range(
      builder.make_genesis_ceremony_transactions(cost_model));
  LoadgenSuccessResult result;
  result.genesis_configuration =
      builder.build(config_.network_hash, cost_model, *root_contract,
                    stock_network_config());
  result.genesis_ceremony_txs = std::move(genesis_ceremony_txs);
  result.initialization_txs = std::move(initialization_txs);
  return result;
}

x23::Async<LoadgenStatus<LoadgenExtension>>
TokenExperimentState::extend_experiment(uint64_t num_txs,
                                        BlockHeight expiry_height) const
{
  if (!check_config_valid()) {
    co_return LoadgenError{LoadgenRPCError::kLoadgenRPCErrorInvalidConfig};
  }

  x23::Vec<SignedTransaction> work_txs;
  work_txs.resize(num_txs);

  size_t nthread = WorkerPool::get_default_pool().worker_count();

  size_t batch_size = num_txs / nthread;
  if (num_txs % nthread != 0) {
    batch_size++;
  }

  std::vector<std::future<void>> futures;
  futures.reserve(nthread);
  // Wait for every submitted job before work_txs (captured by reference in the
  // jobs below) can be destroyed. Without this, an exception from submit()
  // partway through the loop would unwind the coroutine frame and free work_txs
  // while already-enqueued workers are still writing into it -> use-after-free.
  // Mirrors the drain guard in WorkerPool::for_each_parallel.
  Defer drain{[&futures] {
    for (auto &future : futures) {
      future.wait();
    }
  }};
  for (size_t i = 0; i < nthread; ++i) {
    size_t start = i * batch_size;
    size_t end = std::min<size_t>(start + batch_size, num_txs);
    if (i == nthread - 1) {
      assert(end == num_txs);
    }

    futures.emplace_back(WorkerPool::get_default_pool().submit(
        [this, &work_txs, start, end, expiry_height]() {
          std::random_device rd;
          std::mt19937 gen(rd());

          std::uniform_int_distribution<size_t> dist(1, config_.num_addresses);

          uint64_t base_nonce = std::uniform_int_distribution<uint64_t>(
              0, std::numeric_limits<uint64_t>::max())(gen);

          auto make_account_pair = [&]() -> std::pair<size_t, size_t> {
            auto sender = dist(gen);
            auto receiver = sender;
            while (receiver == sender) {
              receiver = dist(gen);
            }
            return std::make_pair(sender, receiver);
          };

          using token_meta = ContractTraitMeta<itc_token::ThruputToken>;

          for (size_t j = start; j < end; ++j) {
            auto [sender, receiver] = make_account_pair();
            uint128_t amount = 10;

            // has to match the deserialized objects in simple_wallet::do_action
            static auto entrypoint_transfer =
                token_meta::entrypoint<u8"transfer">();
            Calldata internal_calldata =
                x23::serialize(token_address_, entrypoint_transfer,
                               GasAmount{1'000'000},
                               token_meta::make_calldata<u8"transfer">(
                                   wallets_[receiver].address,
                                   make_amount(amount)));

            Invocation invocation = {
                .invoked_address = wallets_[sender].address,
                .entrypoint = do_action_entrypoint_,
                .gas_limit = work_gas_limit(),
                .calldata = wallet_do_action_calldata(wallets_[sender],
                                                      internal_calldata),
            };

            work_txs[j] = SignedTransaction{
                .tx =
                    Transaction{
                        .invocation = std::move(invocation),
                        .uniquifier =
                            Uniquifier{.block_expiry_height = expiry_height,
                                       .nonce = base_nonce + j},
                    },
            };
          }
        }));
  }

  // Fill workers must finish before t_to_parallel_batch reads work_txs below.
  drain.reset();

  LoadgenExtension ret;
  co_await t_to_parallel_batch(x23::span<const SignedTransaction>(work_txs),
                               ret.work_txs);
  co_return ret;
}

} // namespace hogd
