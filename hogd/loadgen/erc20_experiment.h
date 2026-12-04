#pragma once

#include <cassert>
#include <vector>

#include "hogd/base/types.h"
#include "hogd/loadgen/experiment_state.h"
#include "hogd/loadgen/status.h"
#include "loadgen.hh"
#include "types.hh"
#include "x23/async.h"

namespace hogd {

class ERC20ExperimentState : public ExperimentState {
public:
  // [scheme] picks the wallet that signs the payments. Ed25519 drives
  // simple_wallet and MlDsa65 drives simple_wallet_mldsa; both check the
  // owner's signature inside the contract.
  explicit ERC20ExperimentState(
      const ERC20PaymentsConfig &config,
      CryptographicScheme scheme = CryptographicScheme::Ed25519)
    : config_(config), scheme_(scheme)
  {}

  x23::Async<LoadgenStatus<LoadgenSuccessResult>> generate_experiment();

  x23::Async<LoadgenStatus<LoadgenExtension>>
  extend_experiment(uint64_t num_txs, BlockHeight expiry_height) const override;

  ~ERC20ExperimentState() override = default;

private:
  ERC20PaymentsConfig config_;
  // The wallets' signature scheme, which also picks the wallet contract.
  const CryptographicScheme scheme_;

  bool check_config_valid() const { return config_.num_addresses >= 2; }

  // Outer gas limit for a wallet do_action tx. rv32 meters one gas per
  // instruction, so the same do_action + cross-called erc20 transfer/mint costs
  // ~2.4x what the former wasm build did (measured ~29k for a transfer vs
  // ~12k on wasm).
  //
  // The envelope is dominated by database loads, each priced at kDBRPCCost: a
  // transfer measures 284,149, of which three cold storage keys are ~112k and
  // the deployment and code of the wallet and the token another 149,200. Sized
  // with room above the mint path (284,416) rather than trimmed to it. The
  // ML-DSA-65 wallet's transfer measures 320,876 (mint 321,143): its signature
  // check costs about 37k more.
  static GasAmount work_gas_limit() { return GasAmount{400'000}; }

  void initialize_wallets(SHA256Hash const &wallet_contract_hash);

  ContractAddress get_owner_address() const
  {
    // must be initialized by initialize_wallet_addresses
    assert(!wallets_.empty());
    return wallets_[0].address;
  }

  struct WalletInfo {
    // The owner's key pair, in scheme_. The unions keep ML-DSA-65 keys on the
    // heap, so Ed25519 wallets stay small.
    PublicKey public_key;
    SecretKey secret_key;
    ContractAddress address;
    SHA256Hash initial_nonce;
  };

  // The wallet contract's do_action, per scheme_.
  ContractEntrypointID do_action_entrypoint_{};

  // The wallet contract's initialize calldata for [wallet]: its owner key.
  Calldata wallet_initialize_calldata(const WalletInfo &wallet) const;

  // The calldata of a wallet do_action that has [wallet]'s owner sign
  // [internal_calldata], the encoded call it authorizes.
  Calldata wallet_do_action_calldata(const WalletInfo &wallet,
                                     const Calldata &internal_calldata) const;

  // Owner wallet is wallet 0
  std::vector<WalletInfo> wallets_;
  ContractAddress erc20_address_;
};

} // namespace hogd
