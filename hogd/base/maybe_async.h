#pragma once

#include <functional>
#include <type_traits>
#include <utility>

#include "x23/async.h"

namespace hogd {

class MaybeAsyncOps {
public:
  MaybeAsyncOps() = delete;

  // Applies [f] to the result of [pending]. [f] runs inline when the value is
  // ready, otherwise inside a coroutine, so anything it captures by reference
  // must outlive the returned MaybeAsync.
  template<typename T, typename F, typename R = std::invoke_result_t<F, T>>
  requires (!std::is_void_v<T>)
  static x23::MaybeAsync<R> map(x23::MaybeAsync<T> pending, F f)
  {
    if (pending.has_value()) {
      return std::invoke(std::move(f), pending());
    }
    return finish_then<R>(std::move(pending), std::move(f));
  }

private:
  template<typename R, typename T, typename F>
  static x23::Async<R> finish_then(x23::MaybeAsync<T> pending, F f)
  {
    co_return std::invoke(std::move(f), co_await pending);
  }
};

} // namespace hogd
