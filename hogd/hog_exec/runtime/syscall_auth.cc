

#include "hogd/hog_exec/runtime/syscall_inner.h"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <span>
#include <utility>

#include "address_auth.hh"
#include "auth_claim.hh"
#include "hogd/base/log.h"
#include "hogd/base/network_config_params.h"
#include "hogd/base/types.h"
#include "hogd/hog_exec/common/status.h"
#include "hogd/hog_exec/components/auth_subtoken.h"
#include "hogd/hog_exec/components/ffi_helpers.h"
#include "hogd/hog_exec/components/ffi_types.h"
#include "hogd/hog_exec/runtime/gas_cost_table.h"
#include "hogd/hog_exec/runtime/syscall_buffer.h"
#include "hogd/hog_exec/runtime/syscall_handler.h"
#include "hogd/hog_exec/runtime/syscall_types.h"
#include "hogd/ramdb/constants.h"
#include "syscall.hh"
#include "syscall_error.hh"
#include "transaction_trace.hh"
#include "types.hh"
#include "x23/serialize.h"
#include "x23/vec.h"
#include "x23/x23.h"

namespace hogd {

// An address's auth data is one ramdb item, so a full table of the largest
// registrable key must fit in one.
static_assert(std::max(sizeof(Ed25519PublicKey), sizeof(MlDsa65PublicKey)) *
                  kMaxSigners <=
              kBigItemThreshold);

std::pair<HostFnStatus<SyscallErrorCode>, WrappedGasAmount>
syscall_ChangePublicKeyRegistration_inner(
    SystemCallHandler &syscall_handler, uint32_t input_key_index,
    const int32_t *optional_input_key_scheme,
    std::span<const std::byte> input_key_bytes,
    const uint32_t *optional_input_key_weight)
{
  // Set once the key is built, so every later path pays for building it.
  WrappedGasAmount gas{0};
  SyscallStatus<PublicKeyConfigOpt> new_key =
      [&] -> SyscallStatus<PublicKeyConfigOpt> {
    // Either all of the args are empty (deleting the key) or they're all
    // present and valid
    if (optional_input_key_scheme == nullptr) {
      if (optional_input_key_weight != nullptr) {
        return SyscallError{
            SyscallErrorCode::kSyscallErrorCodeInvalidSyscallInput};
      }
      if (!input_key_bytes.empty()) {
        return SyscallError{
            SyscallErrorCode::kSyscallErrorCodeInvalidSyscallInput};
      }
      return {nullptr};
    }
    // the key must exist and be valid
    if (optional_input_key_weight == nullptr) {
      return SyscallError{
          SyscallErrorCode::kSyscallErrorCodeInvalidSyscallInput};
    }

    PublicKey key;

    switch (static_cast<CryptographicScheme>(*optional_input_key_scheme)) {
    case CryptographicScheme::Ed25519:
    {
      key.scheme(CryptographicScheme::Ed25519);
      if (input_key_bytes.size() != key.ed25519().size()) {
        return SyscallError{
            SyscallErrorCode::kSyscallErrorCodeInvalidSyscallInput};
      }
      std::memcpy(key.ed25519().data(), input_key_bytes.data(),
                  sizeof(Ed25519PublicKey));

      return {x23::Ptr<PublicKeyConfig>{
          new PublicKeyConfig{.key = key,
                              .max_weight = *optional_input_key_weight}}};
    }
    case CryptographicScheme::MlDsa65:
    {
      key.scheme(CryptographicScheme::MlDsa65);
      MlDsa65PublicKey &mldsa65 = *key.mldsa65();
      if (input_key_bytes.size() != mldsa65.size()) {
        return SyscallError{
            SyscallErrorCode::kSyscallErrorCodeInvalidSyscallInput};
      }
      std::memcpy(mldsa65.data(), input_key_bytes.data(),
                  sizeof(MlDsa65PublicKey));
      gas = WrappedGasAmount{kChangePublicKeyRegistrationMlDsa65Cost};

      return {x23::Ptr<PublicKeyConfig>{
          new PublicKeyConfig{.key = std::move(key),
                              .max_weight = *optional_input_key_weight}}};
    }
    default:
      trace("Received unknown cryptographic scheme in "
            "ChangePublicKeyRegistration: {}",
            *optional_input_key_scheme);
      return SyscallError{
          SyscallErrorCode::kSyscallErrorCodeInvalidSyscallInput};
    }
  }();

  if (!new_key) {
    return SyscallInnerResult{new_key.error().code(), gas};
  }

  auto status =
      syscall_handler.change_public_key_registration(input_key_index,
                                                     std::move(*new_key));
  if (!status) {
    return SyscallInnerResult{status.error().to_host_fn_error(), gas};
  }
  auto &registration_status = *status;
  if (!registration_status) {
    return SyscallInnerResult{registration_status.error().code(), gas};
  }

  return SyscallInnerResult{SyscallErrorCode::kSyscallErrorCodeNone, gas};
}

std::pair<HostFnStatus<SyscallErrorCode>, WrappedGasAmount>
syscall_WriteAddressRequiredWeight_inner(SystemCallHandler &syscall_handler,
                                         Weight input_required_weight)
{
  auto status =
      syscall_handler.set_address_required_weight(input_required_weight);
  if (!status) {
    return SyscallInnerResult{status.error().to_host_fn_error(),
                              WrappedGasAmount{0}};
  }
  auto &weight_status = *status;
  if (!weight_status) {
    return SyscallInnerResult{weight_status.error().code(),
                              WrappedGasAmount{0}};
  }
  return SyscallInnerResult{SyscallErrorCode::kSyscallErrorCodeNone,
                            WrappedGasAmount{0}};
}

std::pair<HostFnStatus<SyscallErrorCode>, WrappedGasAmount>
syscall_GetAuthClaim_inner(SystemCallHandler &syscall_handler,
                           generated::AuthClaim &output_auth_claim)
{
  auto const &claim = syscall_handler.get_auth_claim();
  output_auth_claim = FFIHelperType<generated::AuthClaim>::to_ffi(claim);

  if (auto *trace_data =
          syscall_handler.get_syscall_trace_data<SyscallNo::kGetAuthClaim>()) {
    trace_data->outputs.emplace(
        SyscallGetAuthClaimOutputs{.auth_claim = claim});
  }
  return {SyscallErrorCode::kSyscallErrorCodeNone, WrappedGasAmount{0}};
}

std::pair<HostFnStatus<SyscallErrorCode>, WrappedGasAmount>
syscall_MintAuthToken_inner(
    SystemCallHandler &syscall_handler, const BlockHeight &input_expiry_height,
    std::span<const std::byte> input_serialized_auth_token,
    uint32_t &output_token_id)
{
  RegisteredAuthToken auth_token{.mint_address =
                                     syscall_handler.get_current_address(),
                                 .expiry_height = input_expiry_height};

  // Check expiry height is in the future
  if (input_expiry_height < syscall_handler.get_block_height()) {
    return SyscallInnerResult{
        SyscallErrorCode::kSyscallErrorCodeInvalidSyscallInput,
        WrappedGasAmount{0}};
  }

  // Each mint retains a decoded tree for the base crossing charge, so the
  // count is capped before decoding (#4653).
  if (!syscall_handler.reserve_auth_token_mint()) {
    return SyscallInnerResult{
        SyscallErrorCode::kSyscallErrorCodeInvalidSyscallInput,
        WrappedGasAmount{0}};
  }

  // The wire type does not bound depth; decode under the chain's limit.
  try {
    x23::deserialize(&auth_token.root_node,
                     x23::BufView{input_serialized_auth_token},
                     size_t{
                         syscall_handler.config_params().max_auth_token_depth});
  } catch (x23::XdrException &e) {
    return SyscallInnerResult{
        SyscallErrorCode::kSyscallErrorCodeInvalidSyscallInput,
        WrappedGasAmount{0}};
  }

  auto status = syscall_handler.mint_auth_token(std::move(auth_token));
  if (!status) {
    return SyscallInnerResult{status.error().code(), WrappedGasAmount{0}};
  }
  output_token_id = *status;

  if (auto *trace_data =
          syscall_handler.get_syscall_trace_data<SyscallNo::kMintAuthToken>()) {
    trace_data->outputs.emplace(
        SyscallMintAuthTokenOutputs{.token_id = output_token_id});
  }

  return SyscallInnerResult{SyscallErrorCode::kSyscallErrorCodeNone,
                            WrappedGasAmount{0}};
}

std::pair<HostFnStatus<SyscallErrorCode>, WrappedGasAmount>
syscall_ConsumeAuthToken_inner(
    SystemCallHandler &syscall_handler, uint32_t input_token_id,
    std::span<std::byte> output_auth_payload,
    ContractAddress &output_token_minter,
    RuntimeMemoryLength &output_auth_payload_written_len,
    uint32_t &output_unwrapped_token_id_start,
    uint32_t &output_unwrapped_token_id_count)
{
  auto status =
      syscall_handler.consume_auth_token(input_token_id,
                                         syscall_handler.get_block_height());
  if (!status) {
    return SyscallInnerResult{status.error().code(), WrappedGasAmount{0}};
  }

  auto const &result = *status;
  auto const &payload = result.token.root_node->payload;

  output_token_minter = result.token.mint_address;

  auto payload_bytes =
      std::as_bytes(std::span<const uint8_t>{payload.data(), payload.size()});
  output_auth_payload_written_len =
      copy_to_guest_buffer(output_auth_payload, payload_bytes);

  output_unwrapped_token_id_start = result.new_token_id_start;
  output_unwrapped_token_id_count = result.new_token_id_count;

  if (auto *trace_data =
          syscall_handler
              .get_syscall_trace_data<SyscallNo::kConsumeAuthToken>()) {
    trace_data->outputs.emplace(SyscallConsumeAuthTokenOutputs{
        .payload = payload,
        .token_minter = result.token.mint_address,
        .auth_payload_written_len = output_auth_payload_written_len,
        .unwrapped_token_id_start = result.new_token_id_start,
        .unwrapped_token_id_count = result.new_token_id_count});
  }

  return SyscallInnerResult{SyscallErrorCode::kSyscallErrorCodeNone,
                            WrappedGasAmount{0}};
}

} // namespace hogd
