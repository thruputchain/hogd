#pragma once

#include <cstddef>
#include <optional>
#include <span>
#include <tuple>
#include <type_traits>
#include <utility>

#include "hogd/base/log.h"
#include "hogd/base/types.h"
#include "transaction.hh"
#include "x23/serialize.h"
#include "x23/serialize_cxs.h"
#include "x23/vec.h"

namespace hogd {

// Group methods for de/serializing calldata into once location, with a common
// interface.
enum class SerializationFormat { kTxs, kCxs };

namespace detail {
template<typename... Args>
using deserialize_return_t = std::optional<std::conditional_t<
    sizeof...(Args) == 1,
    std::tuple_element_t<0, std::tuple<std::remove_cvref_t<Args>...>>,
    std::tuple<std::remove_cvref_t<Args>...>>>;
} // namespace detail

template<SerializationFormat Format> struct Serializer;

template<> struct Serializer<SerializationFormat::kTxs> {
  template<typename... Args>
  static std::optional<Calldata> serialize(Args const &...args)
  {
    Calldata serialized;
    if (auto status = x23::try_serialize_to(&serialized, args...); !status) {
      trace("TXS Serialize failed: {}", status.error());
      return std::nullopt;
    }
    return serialized;
  }

  template<typename... Args>
  static auto deserialize(std::span<const std::byte> data)
      -> detail::deserialize_return_t<Args...>
  {
    auto args = std::tuple<std::remove_cvref_t<Args>...>{};
    if (auto status = x23::try_deserialize(&args, x23::BufView{data});
        !status) {
      trace("TXS Deserialize failed: {}", status.error());
      return std::nullopt;
    }

    if constexpr (sizeof...(Args) == 1) {
      return std::move(std::get<0>(args));
    }
    else {
      return args;
    }
  }
};

template<> struct Serializer<SerializationFormat::kCxs> {
  template<typename... Args>
  static std::optional<Calldata> serialize(Args const &...args)
  {
    auto serialized = x23::serialize_cxs(args...);
    if (!serialized) {
      trace("CXS Serialize failed: {}", serialized.error());
      return std::nullopt;
    }
    return std::move(*serialized);
  }

  template<typename... Args>
  static auto deserialize(std::span<const std::byte> data)
      -> detail::deserialize_return_t<Args...>
  {
    auto args = std::tuple<std::remove_cvref_t<Args>...>{};
    auto status = x23::deserialize_cxs(
        &args, {reinterpret_cast<const uint8_t *>(data.data()), data.size()});
    if (!status) {
      trace("CXS Deserialize failed: {}", status.error());
      return std::nullopt;
    }
    if constexpr (sizeof...(Args) == 1) {
      return std::move(std::get<0>(args));
    }
    else {
      return args;
    }
  }
};

} // namespace hogd
