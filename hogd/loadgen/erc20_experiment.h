#pragma once

#include <cassert>
#include <memory>
#include <vector>

#include "hogd/base/types.h"
#include "hogd/crypto/mldsa_signer.h"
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
    : config_(config), mldsa_(uses_mldsa_wallet(scheme))
  {}

  x23::Async<LoadgenStatus<LoadgenSuccessResult>> generate_experiment();

  x23::Async<LoadgenStatus<LoadgenExtension>>
  extend_experiment(uint64_t num_txs, BlockHeight expiry_height) const override;

  ~ERC20ExperimentState() override = default;

private:
  ERC20PaymentsConfig config_;
  // simple_wallet_mldsa with ML-DSA-65 keys, else simple_wallet with Ed25519.
  const bool mldsa_;

  // Whether [scheme] signs through simple_wallet_mldsa. Panics on a scheme
  // with no wallet here, a caller bug.
  static bool uses_mldsa_wallet(CryptographicScheme scheme);

  bool check_config_valid() const { return config_.num_addresses >= 2; }

  // Outer gas limit for a wallet do_action tx. rv32 meters one gas per
  // instruction, so the same do_action + cross-called erc20 transfer/mint costs
  // ~2.4x what the former wasm build did (measured ~29k for a transfer vs
  // ~12k on wasm).
  //
  // The envelope is dominated by storage now that kDBRPCCost prices the load
  // from the database: a transfer measures 134,716, of which three cold keys
  // are ~112k. Sized with room for the mint path's extra touch rather than
  // trimmed to the measurement. The ML-DSA-65 wallet's transfer measures
  // 171,676: its signature check costs about 37k more.
  static GasAmount work_gas_limit() { return GasAmount{250'000}; }

  void initialize_wallets(SHA256Hash const &wallet_contract_hash);

  ContractAddress get_owner_address() const
  {
    // must be initialized by initialize_wallet_addresses
    assert(!wallets_.empty());
    return wallets_[0].address;
  }

  struct WalletInfo {
    // Set for Ed25519 only.
    Ed25519PublicKey public_key;
    Ed25519SecretKey secret_key;
    // Set for MlDsa65 only. On the heap, so the 6 KiB key does not grow
    // every Ed25519 wallet.
    std::unique_ptr<const MlDsa65SigningKey> mldsa_key;
    ContractAddress address;
    SHA256Hash initial_nonce;
  };

  // simple_wallet's or simple_wallet_mldsa's do_action, per [mldsa_].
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
