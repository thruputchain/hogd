#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>

#include "auth_claim.hh"
#include "hogd/base/cpputil.h"
#include "hogd/crypto/crypto.h"
#include "preimage.hh"
#include "types.hh"
#include "x23/serialize_cxs.h"

namespace hogd {

// Build a DomainSeparator from a name literal. The name must be a `char8_t`
// (`u8""`) literal, not an ordinary `char` one: these bytes are hashed into a
// transaction-auth address, so they must be the standard's UTF-8 encoding
// rather than implementation-defined ordinary-literal code units, which depend
// on the execution character set (`-fexec-charset`) and could diverge across
// honest builds. See hogd issues #2573 and #2579 for the same fix elsewhere.
template<size_t N>
consteval DomainSeparator
make_domain_separator(const char8_t (&name)[N])
{
  return {
      .ext = ExtensionPoint(0),
      .domain_separator = x23::Vec<std::uint8_t, 256>(name, name + N - 1),
  };
}

// CXS-encode a DomainSeparator built from Name. Array size is cxs_size of that
// concrete value (not a type-level bound). Name must be a `u8""` literal, so
// `make_domain_separator` binds it (an ordinary `char` StringLiteral does not).
template<StringLiteral Name>
consteval auto
domain_separator_cxs()
{
  return x23::serialize_cxs_array<x23::cxs_size(
      make_domain_separator(Name.buf))>(make_domain_separator(Name.buf));
}

constexpr static auto kPubkeyAuthDomainSeparatorCxs =
    domain_separator_cxs<u8"PubkeyAccount">();

constexpr static auto kPublicKeyHashDomainSeparatorCxs =
    domain_separator_cxs<u8"PublicKey">();

constexpr static auto kTransactionSignatureDomainSeparatorCxs =
    domain_separator_cxs<u8"Transaction">();

// Prefix the ProposalTxsHash of a ConsensusValue and the hash of each of its
// ParallelBatches (see hogd/xdr/proposal_hash.h).
constexpr static auto kProposalTxsDomainSeparatorCxs =
    domain_separator_cxs<u8"ProposalTxs">();

constexpr static auto kParallelBatchDomainSeparatorCxs =
    domain_separator_cxs<u8"ParallelBatch">();

// Prefixes each leaf of a block's tree of outbound messages (see
// hogd/container/merkle/outbound_tree.h).
constexpr static auto kOutboundMessageDomainSeparatorCxs =
    domain_separator_cxs<u8"OutboundMessage">();

// Hashes a public key, scheme included, into the PublicKeyHash that names it
// in a PubkeyAccountPreimage: SHA256(domain_separator || cxs(key)). Returns
// std::nullopt if the key cannot be CXS-serialized (e.g. an unrecognized
// scheme), so callers on the (guest-reachable) auth-verification path can
// reject it instead of aborting the process.
inline std::optional<PublicKeyHash>
public_key_hash(PublicKey const &key)
{
  auto serialized = x23::serialize_cxs(key);
  if (!serialized.has_value()) {
    return std::nullopt;
  }
  SHA256Hasher hasher;
  hasher.update(kPublicKeyHashDomainSeparatorCxs);
  hasher.update(*serialized);
  PublicKeyHash hash = hasher.finalize();
  return hash;
}

// Builds the PubkeyAccountPreimage naming key, which must be of a known scheme
// (a trusted key, not one from a transaction): an unknown one throws
// std::logic_error.
inline PubkeyAccountPreimage
make_pubkey_account_preimage(PublicKey const &key, uint64_t nonce)
{
  std::optional<PublicKeyHash> hash = public_key_hash(key);
  if (!hash.has_value()) {
    throw std::logic_error("public key of an unknown scheme");
  }
  return {.pubkey_hash = *hash, .nonce = nonce};
}

// Derives the address of a standalone-pubkey account:
// SHA256(domain_separator || cxs(preimage)). Returns std::nullopt if the
// preimage cannot be CXS-serialized (e.g. an unrecognized pubkey scheme),
// so callers on the (guest-reachable) auth-verification path can reject the
// claim instead of aborting the process.
inline std::optional<ContractAddress>
pubkey_auth_address(PubkeyAccountPreimage const &preimage)
{
  auto serialized = x23::serialize_cxs(preimage);
  if (!serialized.has_value()) {
    return std::nullopt;
  }
  SHA256Hasher hasher;
  hasher.update(kPubkeyAuthDomainSeparatorCxs);
  hasher.update(*serialized);
  ContractAddress address = hasher.finalize();
  return address;
}

} // namespace hogd
