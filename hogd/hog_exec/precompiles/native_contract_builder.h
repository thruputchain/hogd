#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>

#include "contract.hh"
#include "ffi_enums.hh"
#include "hogd/base/cpputil.h"
#include "hogd/base/log.h"
#include "hogd/base/types.h"
#include "hogd/hog_exec/common/status.h"
#include "hogd/hog_exec/components/contract_result.h"
#include "hogd/hog_exec/components/contract_trait.h"
#include "hogd/hog_exec/components/library_exception.hh"
#include "hogd/hog_exec/components/serialize_calldata.h"
#include "hogd/hog_exec/runtime/native_runtime.h"
#include "hogd/hog_exec/runtime/native_syscall_context.h"
#include "hogd/hog_exec/runtime/runtime.h"
#include "syscall.hh"
#include "syscall_error.hh"
#include "transaction.hh"
#include "types.hh"
#include "x23/async.h"
#include "x23/serialize.h"
#include "x23/serialize_cxs.h"
#include "x23/vec.h"
#include "x23/x23.h"

namespace hogd {

namespace detail {

template<typename Expected, typename Actual>
struct TupleSerializesLike : std::false_type {};

template<typename... Es, typename... As>
requires (sizeof...(Es) == sizeof...(As))
struct TupleSerializesLike<std::tuple<Es...>, std::tuple<As...>>
  : std::bool_constant<(x23::serializes_like<As, Es> && ...)> {};

template<typename T> struct NativeContractArgs;

// Contract bodies that await syscalls are coroutines, so they return
// x23::Async<InvokeStatus<R>> rather than InvokeStatus<R>.
template<typename R, typename... Args>
struct NativeContractArgs<
    x23::Async<InvokeStatus<R>> (*)(NativeSyscallContext &, Args...)> {
  using return_t = R;
  using args_t = std::tuple<Args...>;
  static constexpr bool kSynchronous = false;

  static auto extra_args(NativeSyscallContext &ctx)
  {
    return std::tuple<NativeSyscallContext &>{ctx};
  }
};

template<typename R, typename... Args>
struct NativeContractArgs<x23::Async<InvokeStatus<R>> (*)(Args...)> {
  using return_t = R;
  using args_t = std::tuple<Args...>;
  static constexpr bool kSynchronous = false;

  static auto extra_args(NativeSyscallContext & /*unused*/)
  {
    return std::tuple{};
  }
};

// A body that never waits (it makes no syscall, or only direct_syscall()s)
// returns InvokeStatus<R> directly. Neither it nor its wrapper is a
// coroutine, so a call allocates no frame. It may take its arguments by const
// reference: the decoded tuple holds them by value.
template<typename R, typename... Args>
struct NativeContractArgs<InvokeStatus<R> (*)(NativeSyscallContext &,
                                              Args...)> {
  using return_t = R;
  using args_t = std::tuple<std::remove_cvref_t<Args>...>;
  static constexpr bool kSynchronous = true;

  static auto extra_args(NativeSyscallContext &ctx)
  {
    return std::tuple<NativeSyscallContext &>{ctx};
  }
};

template<typename R, typename... Args>
struct NativeContractArgs<InvokeStatus<R> (*)(Args...)> {
  using return_t = R;
  using args_t = std::tuple<std::remove_cvref_t<Args>...>;
  static constexpr bool kSynchronous = true;

  static auto extra_args(NativeSyscallContext & /*unused*/)
  {
    return std::tuple{};
  }
};

// SignedToken arguments are supported at the top level of a method's argument
// list only: the SDK assigns handles to `Signed` fields in declaration order
// through every nested type, and nothing here walks nested types.
template<typename Arg>
constexpr bool kArgNestsSignedToken = [] {
  if constexpr (std::is_same_v<Arg, SignedToken>) {
    return false;
  }
  else {
    return x23::detail::xdr_contains<Arg, SignedToken>();
  }
}();

// Assign the parent-supplied auth-token handles, the frame's ids 0..N-1, to
// `args`' SignedToken arguments in declaration order; false when the counts
// differ.
template<typename... Args>
bool
assign_auth_handles(std::tuple<Args...> &args, uint32_t handle_count)
{
  static_assert(!(kArgNestsSignedToken<Args> || ...),
                "SignedToken nested inside an argument type is unsupported");
  constexpr size_t kSignedCount =
      (size_t{std::is_same_v<Args, SignedToken>} + ... + 0);
  if (handle_count != kSignedCount) {
    return false;
  }
  uint32_t next = 0;
  std::apply(
      [&](auto &...arg) {
        (
            [&](auto &a) {
              if constexpr (std::is_same_v<std::remove_cvref_t<decltype(a)>,
                                           SignedToken>) {
                a.handle = next++;
              }
            }(arg),
            ...);
      },
      args);
  return true;
}

// The fewest bytes an X can encode in. Vectors, optionals, unions and byte
// strings can all be a single byte (an empty length, an absent pointer, a
// void arm); fixed byte arrays are their length; structs sum their fields.
template<typename X>
consteval size_t
min_encoded_bytes()
{
  using enum x23::XdrCategory;
  if constexpr (x23::is_boxed_leaf<X>) {
    return min_encoded_bytes<typename X::value_type>();
  }
  else if constexpr (x23::is_xdr_cat<X, kOpaqueArray>) {
    return std::tuple_size_v<X>;
  }
  else if constexpr (x23::is_xdr_cat<X, kArray>) {
    return std::tuple_size_v<X> * min_encoded_bytes<typename X::value_type>();
  }
  else if constexpr (x23::is_xdr_cat<X, kStruct>) {
    return []<size_t... I>(std::index_sequence<I...>) {
      return (size_t{0} + ... +
              min_encoded_bytes<std::tuple_element_t<I, X>>());
    }(std::make_index_sequence<std::tuple_size_v<X>>{});
  }
  else {
    return 1;
  }
}

// decode_gas bills per byte, but decoding costs per element, so long vectors of
// one- or two-byte elements are refused. Byte strings decode as one copy.
inline constexpr size_t kMaxDenseVectorLen = 64;
inline constexpr size_t kMinVectorElementBytes = 16;

template<typename X, typename... Stop>
consteval bool
has_dense_vector()
{
  if constexpr (x23::is_one_of<X, Stop...> || !x23::is_xdr_type<X>) {
    return false;
  }
  else {
    bool dense = false;
    if constexpr (x23::is_xdr_cat<X, x23::XdrCategory::kVec>) {
      dense =
          X::max_size() > kMaxDenseVectorLen &&
          min_encoded_bytes<typename X::value_type>() < kMinVectorElementBytes;
    }
    return dense || []<typename... T>(x23::detail::type_sequence<T...>) {
      return (has_dense_vector<T, Stop..., X>() || ...);
    }(x23::detail::get_field_types<X>());
  }
}

template<typename Args> constexpr bool kArgsHaveDenseVector = false;
template<typename... Args>
constexpr bool kArgsHaveDenseVector<std::tuple<Args...>> =
    (has_dense_vector<Args>() || ...);

template<is_contract_trait ContractTrait, StringLiteral Name, GasAmount Gas>
struct AlwaysErrorMethod {
  using meta_t = ContractTraitMeta<ContractTrait>;
  using args_t = meta_t::template args_t<Name>;
  using return_t = meta_t::template return_t<Name>;

  constexpr static auto make_lambda()
  {
    return []<size_t... Is>(std::index_sequence<Is...> /*unused*/) {
      return [](NativeSyscallContext &ctx,
                std::tuple_element_t<Is, args_t> const &.../*unused*/)
                 -> InvokeStatus<return_t> {
        // Fails either way; an unaffordable charge just exhausts the frame.
        std::ignore = ctx.consume_gas(Gas);
        return InvokeError{InvokeErrorCode::Deterministic};
      };
    }(std::make_index_sequence<std::tuple_size_v<args_t>>());
  }
};

} // namespace detail

template<is_contract_trait ContractTrait, StringLiteral Name, GasAmount Gas>
constexpr static auto kAlwaysErrorMethod =
    detail::AlwaysErrorMethod<ContractTrait, Name, Gas>::make_lambda();

class NativeContractBuilder {
public:
  constexpr static SerializationFormat kDefaultSerializationFormat =
      SerializationFormat::kTxs;

  // Charged before decoding a frame's calldata, at or above what RV32 glue pays
  // to decode the same argument (#4236). add() rejects dense-vector arguments.
  // What the RV32 glue pays includes the syscall base for each billed syscall
  // it makes before rejecting the calldata, and this charge has no such part,
  // so it is raised by hand when the syscall base rises. It was 750 when that
  // base was 50. At 60 the RV32 wallet spends 1230 gas rejecting a 46-byte
  // call, 20 more than 750 + 10 * 46, so this must be at least 770. 800 leaves
  // 30 over.
  constexpr static GasAmount kDecodeBaseGas = 800;
  constexpr static GasAmount kDecodeByteGas = 10;

  static constexpr GasAmount decode_gas(size_t calldata_len)
  {
    return kDecodeBaseGas + (kDecodeByteGas * calldata_len);
  }

  template<is_contract_trait ContractTrait, StringLiteral Name>
  void add(auto lambda)
  {
    add<ContractTrait, Name>(+lambda);
  }

  // Asserts that the arguments to the supplied lambda match the spec, before
  // adding the lambda
  template<is_contract_trait ContractTrait, StringLiteral Name, typename R,
           typename... Args>
  void add(R (*lambda)(Args...))
  {
    using fn_t = decltype(lambda);
    using args_t = typename detail::NativeContractArgs<fn_t>::args_t;
    using return_t = typename detail::NativeContractArgs<fn_t>::return_t;

    using meta_t = ContractTraitMeta<ContractTrait>;

    using expected_args_t = meta_t::template args_t<Name>;
    static_assert(
        detail::TupleSerializesLike<expected_args_t, args_t>::value,
        "Argument mismatch (types must be same or serialize-equivalent)");

    using expected_return_t = meta_t::template return_t<Name>;
    if constexpr (std::is_void_v<return_t>) {
      static_assert(std::is_same_v<expected_return_t, std::tuple<>>,
                    "Return type mismatch");
    }
    else {
      static_assert(std::is_same_v<return_t, expected_return_t>,
                    "Return type mismatch");
    }

    // Key the table off the canonical method id, not charset-dependent string
    // literals (#2579).
    Runtime::MethodID id = meta_t::template method_id<Name>();

    constexpr auto kFormat = meta_t::kSerializationFormat;
    add<kFormat>(id, std::forward<decltype(lambda)>(lambda));
  }

  template<SerializationFormat Format>
  void add(Runtime::MethodID id, auto lambda)
  {
    add<Format>(id, +lambda);
  }

  template<SerializationFormat Format, typename R, typename... Args>
  void add(Runtime::MethodID id, R (*lambda)(Args...))
  {
    using fn_t = decltype(lambda);
    using traits_t = detail::NativeContractArgs<fn_t>;
    using args_t = typename traits_t::args_t;
    using return_t = typename traits_t::return_t;
    static_assert(!detail::kArgsHaveDenseVector<args_t>,
                  "native arguments may not contain a long vector of small "
                  "elements: decode_gas would undercharge decoding it");

    NativeContract::Method method{.synchronous = traits_t::kSynchronous};
    if constexpr (traits_t::kSynchronous) {
      // The body returns its result directly, so this wrapper is not a
      // coroutine either and answers in MaybeAsync's value arm.
      method.fn = [f = lambda](NativeSyscallContext &ctx)
          -> x23::MaybeAsync<InvokeStatus<void>> {
        try {
          auto decoded = decode_args<Format, args_t>(ctx);
          if (auto *early = std::get_if<InvokeStatus<void>>(&decoded)) {
            return *early;
          }
          auto extra_args = traits_t::extra_args(ctx);
          return encode_result<Format, return_t>(
              ctx, call_body(f, extra_args, std::get<args_t>(decoded)));
        } catch (...) {
          error("unrecoverable: unexpected exception in native contract");
          return InvokeStatus<void>{
              InvokeError{InvokeErrorCode::Unrecoverable}};
        }
      };
    }
    else {
      // A coroutine, so not noexcept: NativeContract::invoke() re-establishes
      // that boundary around its frame allocation.
      method.fn =
          [f = lambda](
              NativeSyscallContext &ctx) -> x23::Async<InvokeStatus<void>> {
        try {
          auto decoded = decode_args<Format, args_t>(ctx);
          if (auto *early = std::get_if<InvokeStatus<void>>(&decoded)) {
            co_return *early;
          }

          // Invoke the body and await it. The decoded arguments and
          // extra_args live in this frame because the body holds references
          // into them across suspensions; call_body() only forwards the call,
          // so it is not itself a coroutine.
          auto extra_args = traits_t::extra_args(ctx);
          auto return_value =
              co_await call_body(f, extra_args, std::get<args_t>(decoded));
          co_return encode_result<Format, return_t>(ctx, return_value);
        } catch (...) {
          error("unrecoverable: unexpected exception in native contract");
          co_return InvokeError{InvokeErrorCode::Unrecoverable};
        }
      };
    }

    auto [_, inserted] = functions_.emplace(id, std::move(method));
    if (!inserted) {
      // Registration-time programming error: no untrusted input reaches here.
      panic("Method ID {} already exists", id);
    }
  }

  std::unique_ptr<NativeContract> build();

  template<is_contract_trait ContractTrait> bool check_methods()
  {
    // kEntrypoints holds the canonical ids that `add` keys on (#2579).
    return std::ranges::all_of(ContractTrait::kEntrypoints,
                               [this](Runtime::MethodID id) {
                                 return functions_.contains(id);
                               });
  }

  static InvokeError host_fn_error_conversion(HostFnError const &err)
  {
    switch (err.code()) {
    case HostFnErrorCode::OutOfGas:
      return InvokeError{InvokeErrorCode::OutOfGas};
    case HostFnErrorCode::Unrecoverable:
      return InvokeError{InvokeErrorCode::Unrecoverable};
    case HostFnErrorCode::Abandon:
      return InvokeError{InvokeErrorCode::Abandon};
    case HostFnErrorCode::ValidationFailure:
      return InvokeError{InvokeErrorCode::ValidationFailure};
    case HostFnErrorCode::Exit:
      return InvokeError{InvokeErrorCode::Deterministic};
    case HostFnErrorCode::Return:
      error("unrecoverable: contracts using the NativeContractBuilder should "
            "not call the Return syscall directly");
      return InvokeError{InvokeErrorCode::Unrecoverable};
    case HostFnErrorCode::NoneOrRecoverable:
      error("unrecoverable: host_fn_error_conversion: NoneOrRecoverable "
            "when error expected");
      return InvokeError{InvokeErrorCode::Unrecoverable};
    }
    error(
        "unrecoverable: host_fn_error_conversion: unknown HostFnErrorCode: {}",
        err.code());
    return InvokeError{InvokeErrorCode::Unrecoverable};
  }

  // The LibraryExn::Syscall abort the SDK throws when `call` reports `error`
  // (`or_syscall_throw`), so a native contract rejects a failed syscall
  // byte-identically to an RV32 one.
  static LibraryException syscall_exception(SyscallNo call,
                                            SyscallErrorCode error)
  {
    LibraryExn exn(LibraryExnKind::kLibraryExnSyscall);
    exn.syscall_exn() = SyscallExn{
        .call_number = static_cast<uint32_t>(std::to_underlying(call)),
        .err_number = static_cast<SysErr>(error),
    };
    return LibraryException{std::move(exn)};
  }

private:
  // Charges the decode, decodes the frame's calldata as [Args] and assigns
  // the forwarded auth handles. When that fails, returns the frame's result
  // instead of the arguments.
  template<SerializationFormat Format, typename Args>
  static std::variant<Args, InvokeStatus<void>>
  decode_args(NativeSyscallContext &ctx)
  {
    using decoded_t = std::variant<Args, InvokeStatus<void>>;

    // Mirror the sdk entrypoint glue: an args-decode failure (parse
    // error, trailing bytes) or a forwarded auth-handle count that does
    // not match the method's SignedToken arguments aborts the frame with
    // LibraryExn::Handling(DecodingArgs), byte-identical to an RV32
    // contract's wrapper — not a plain frame fault. See
    // default_wallet_parity_test.cc's malformed-calldata cases.
    auto decoding_args_abort = [&ctx]() -> decoded_t {
      LibraryExn exn(LibraryExn::kLibraryExnHandling);
      exn.handling() = HandlingError(HandlingError::kHandlingDecodingArgs);
      auto buf = x23::serialize_cxs(kLibraryExceptionSelector, exn);
      if (!buf) {
        return decoded_t{std::in_place_index<1>,
                         InvokeError{InvokeErrorCode::Deterministic}};
      }
      ctx.handler().set_return_buffer(ReturnBuffer(buf->begin(), buf->end()),
                                      true, {});
      return decoded_t{std::in_place_index<1>};
    };

    // Charge the decode before doing it, so a frame that cannot pay runs
    // out of gas without materializing anything.
    auto const &calldata = ctx.handler().get_calldata();
    if (!ctx.consume_gas(decode_gas(calldata.size()))) {
      return decoded_t{std::in_place_index<1>,
                       InvokeError{InvokeErrorCode::OutOfGas}};
    }
    auto args = Serializer<Format>::template deserialize<Args>(
        std::as_bytes(std::span(calldata)));
    if (!args.has_value()) {
      return decoding_args_abort();
    }
    if (!detail::assign_auth_handles(
            *args, ctx.handler().get_parent_supplied_auth_token_count())) {
      return decoding_args_abort();
    }
    return decoded_t{std::in_place_index<0>, std::move(*args)};
  }

  // Calls [f] with [extra_args] and then [args], each passed as an lvalue.
  template<typename F, typename Extra, typename Args>
  static auto call_body(F const &f, Extra &extra_args, Args &args)
  {
    return std::apply(
        [&](auto &...extra) {
          return std::apply([&](auto &...arg) { return f(extra..., arg...); },
                            args);
        },
        extra_args);
  }

  // Serializes a finished body's [return_value] into the frame's return or
  // revert buffer.
  template<SerializationFormat Format, typename Return>
  static InvokeStatus<void>
  encode_result(NativeSyscallContext &ctx,
                InvokeStatus<Return> const &return_value)
  {
    if (!return_value.has_value()) {
      return return_value.error();
    }

    // Now we check whether the return value is a plain value,
    // or a variant of Result<T,E>

    auto do_return = [&ctx](auto const &r) -> InvokeStatus<void> {
      auto return_buffer = Serializer<Format>::serialize(r);
      if (!return_buffer.has_value()) {
        return InvokeError{InvokeErrorCode::Deterministic};
      }
      ctx.handler().set_return_buffer(std::move(*return_buffer), false, {});
      return {};
    };

    // Serialize error as (u64 selector, CXS body) and set as revert buffer.
    auto do_revert = [&ctx](auto const &err_value) -> InvokeStatus<void> {
      auto buf = err_value.serialize();
      if (!buf)
        return InvokeError{InvokeErrorCode::Deterministic};
      ctx.handler().set_return_buffer(std::move(*buf), true, {});
      return {};
    };

    if constexpr (is_contract_result_type<Return>) {
      auto const &r = *return_value;

      if (r.is_ok()) {
        // void is so annoying
        if constexpr (std::is_same_v<decltype(r.ok()), void>) {
          return do_return(std::tuple<>{});
        }
        else {
          return do_return(r.ok());
        }
      }
      return do_revert(r.err());
    }
    else {
      // otherwise, return the received value
      if constexpr (std::is_same_v<decltype(*return_value), void>) {
        return do_return(std::tuple<>{});
      }
      else {
        return do_return(*return_value);
      }
    }
  }

  std::unordered_map<Runtime::MethodID, NativeContract::Method> functions_;
  bool built_ = false;
};

} // namespace hogd
