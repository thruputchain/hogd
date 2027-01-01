#pragma once

#include <exception>
#include <ranges>
#include <span>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "x23/async.h"

namespace hogd {

// Awaits a group of started calls that share the caller's buffers.
class AsyncJoin {
public:
  AsyncJoin() = delete;

  // Resolves once every call has finished, with their results in order if they
  // have any. If calls throw, rethrows the first exception only then: an Async
  // destroyed while it runs could still write into a buffer the caller frees.
  template<std::ranges::contiguous_range Calls>
  [[nodiscard]] static auto all(Calls &calls)
  {
    return join(std::span<std::ranges::range_value_t<Calls>>(calls));
  }

private:
  template<typename T>
  using results_t = std::conditional_t<
      std::is_void_v<T>, void,
      std::vector<std::conditional_t<std::is_void_v<T>, std::monostate, T>>>;

  template<typename T>
  static x23::Async<results_t<T>> join(std::span<x23::Async<T>> calls)
  {
    std::conditional_t<std::is_void_v<T>, std::monostate, results_t<T>> results;
    if constexpr (!std::is_void_v<T>) {
      results.reserve(calls.size());
    }
#ifdef __cpp_exceptions
    std::exception_ptr failure;
#endif
    for (x23::Async<T> &call : calls) {
#ifdef __cpp_exceptions
      try {
#endif
        if constexpr (std::is_void_v<T>) {
          co_await call;
        }
        else {
          results.push_back(co_await call);
        }
#ifdef __cpp_exceptions
      } catch (...) {
        if (!failure) {
          failure = std::current_exception();
        }
      }
#endif
    }
#ifdef __cpp_exceptions
    if (failure) {
      std::rethrow_exception(failure);
    }
#endif
    if constexpr (!std::is_void_v<T>) {
      co_return results;
    }
  }
};

} // namespace hogd
