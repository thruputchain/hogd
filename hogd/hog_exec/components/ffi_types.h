#pragma once

// Hand-written FFI types for the syscall boundary.
// These must match the Rust repr(C) layout from thruput-xdr.
//
// cbindgen can't generate them: 0.29.2 emits invalid C++ (`(Constant)._0`) for
// enum discriminants taken from a Rust newtype's associated constants.

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>
#include <utility>

#include "auth_claim.hh"
#include "hogd/base/types.h"
#include "types.hh"

namespace hogd::generated {

// These types mirror Rust #[repr(i32)] enums with fields, whose layout is
// defined as a union of variant structs that each begin with the tag
// (Rust reference, "primitive representation of enums with fields").
// The seemingly cleaner `struct { Tag tag; union payload; }` form is NOT
// layout-equivalent: it would align every payload to the union's overall
// alignment, whereas the variant-struct form places each payload right
// after the tag per that variant's own alignment (e.g. AuthClaim's
// source-address payload sits at offset 4 while the pubkey payload sits at
// offset 8).
//
// The unions deliberately have no standalone scalar `Tag` member: reading
// one after a variant body was written is undefined behavior (the
// common-initial-sequence rule only covers struct members). Use the tag()
// accessor, which reads the discriminant out of the object representation
// with memcpy, well-defined for these trivially copyable types no matter
// which variant body is active or whether the value was copied in as raw
// bytes from guest memory.
//
// Every byte of these types is a named field: the gaps that the Rust layout
// leaves between a tag and its aligned payload, and the tail of a union left
// over by a variant shorter than the union, are spelled out as `reserved`
// members rather than left as implicit padding.
//
// This is required, not cosmetic. GetAuthClaim writes the whole object
// representation back into contract memory, and implicit padding bytes are
// indeterminate: they hold whatever the host stack last left there. Writing
// them back would leak host memory to an untrusted contract, and would make
// the bytes a contract observes depend on the compiler rather than on the
// value, so two honest validators could hand the same contract different
// bytes. Naming the gaps makes them ordinary fields, which aggregate
// initialization zeroes for us.
//
// The has_unique_object_representations_v asserts below are what keep this
// honest: they fail if any implicit padding is left anywhere in these types,
// including padding introduced later by a layout change. WritableOutput
// asserts the same property of every syscall output type, so a padded type
// cannot reach contract memory in the first place.
//
// On the input side these bytes carry no meaning: the Rust guest leaves the
// corresponding padding uninitialized, so to_cpp must (and does) ignore them.

// NOLINTBEGIN(readability-identifier-naming)

// PubkeyAccountPreimage names its key by hash, so the auth claim is the same
// size whatever the key's scheme.
struct PubkeyAccountPreimage {
  PublicKeyHash pubkey_hash;
  uint64_t nonce;
};

static_assert(std::is_trivially_copyable_v<PublicKeyHash>);
static_assert(std::is_trivially_copyable_v<PubkeyAccountPreimage>);
static_assert(std::is_standard_layout_v<PubkeyAccountPreimage>);
static_assert(std::has_unique_object_representations_v<PubkeyAccountPreimage>);
static_assert(sizeof(PubkeyAccountPreimage) ==
              sizeof(hogd::PubkeyAccountPreimage));
static_assert(offsetof(PubkeyAccountPreimage, pubkey_hash) == 0);
static_assert(offsetof(PubkeyAccountPreimage, nonce) ==
              offsetof(hogd::PubkeyAccountPreimage, nonce));

union AuthClaim {
  enum Tag : int32_t {
    AuthClaim_kSourceAddressAuthData =
        std::to_underlying(hogd::AuthClaimType::kSourceAddressAuthData),
    AuthClaim_kPubkeySignature =
        std::to_underlying(hogd::AuthClaimType::kPubkeySignature),
  };

  struct AuthClaim_kSourceAddressAuthData_Body {
    Tag tag;
    using source_claim_t = std::remove_cvref_t<
        decltype(std::declval<hogd::AuthClaim>().source_address_claim())>;
    static_assert(std::is_trivially_copyable_v<source_claim_t>);
    static_assert(std::has_unique_object_representations_v<source_claim_t>);
    source_claim_t source_address_claim;
    // This variant is shorter than the pubkey-signature one, so it would
    // otherwise leave the tail of the union unwritten. Name that tail too: the
    // whole union is copied into contract memory, not just the active variant.
    std::array<uint8_t, 36> reserved_tail;
  };

  struct AuthClaim_kPubkeySignature_Body {
    Tag tag;
    // pubkey_preimage is 8-aligned, leaving a 4-byte gap after the tag.
    uint32_t reserved;
    PubkeyAccountPreimage pubkey_preimage;
  };

  AuthClaim_kSourceAddressAuthData_Body k_source_address_auth_data;
  AuthClaim_kPubkeySignature_Body k_pubkey_signature;

  Tag tag() const noexcept
  {
    Tag out;
    std::memcpy(&out, this, sizeof(out));
    return out;
  }
};

static_assert(std::is_trivially_copyable_v<AuthClaim>);
static_assert(std::is_standard_layout_v<AuthClaim>);
static_assert(sizeof(AuthClaim) == sizeof(hogd::AuthClaim));
static_assert(alignof(AuthClaim) == alignof(hogd::AuthClaim));
static_assert(offsetof(AuthClaim::AuthClaim_kSourceAddressAuthData_Body, tag) ==
              0);
static_assert(offsetof(AuthClaim::AuthClaim_kPubkeySignature_Body, tag) == 0);
static_assert(offsetof(AuthClaim::AuthClaim_kSourceAddressAuthData_Body,
                       source_address_claim) == sizeof(AuthClaim::Tag));
static_assert(offsetof(AuthClaim::AuthClaim_kPubkeySignature_Body,
                       pubkey_preimage) == 8);

static_assert(std::has_unique_object_representations_v<AuthClaim>);
static_assert(sizeof(AuthClaim::AuthClaim_kSourceAddressAuthData_Body) ==
              sizeof(AuthClaim));
static_assert(sizeof(AuthClaim::AuthClaim_kPubkeySignature_Body) ==
              sizeof(AuthClaim));

// NOLINTEND(readability-identifier-naming)

} // namespace hogd::generated
