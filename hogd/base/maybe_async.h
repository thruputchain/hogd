#pragma once

#include <functional>
#include <type_traits>
#include <utility>

#include "x23/async.h"

namespace hogd {

namespace maybe_async_detail {

template<typename R, typename T, typename F>
x23::Async<R>
finish_then(x23::MaybeAsync<T> pending, F f)
{
  co_return std::invoke(std::move(f), co_await pending);
}

} // namespace maybe_async_detail

// Applies [f] to the result of [pending]. When [pending] already holds its
// value, [f] runs here and its result comes back in the value arm, with no
// coroutine frame. Otherwise a coroutine awaits [pending] and then runs [f].
//
// [f] is moved into that coroutine, so whatever it captures by reference must
// outlive the returned MaybeAsync. Capture spans and other locals by value.
template<typename T, typename F, typename R = std::invoke_result_t<F, T>>
requires (!std::is_void_v<T>)
x23::MaybeAsync<R>
map_maybe_async(x23::MaybeAsync<T> pending, F f)
{
  if (pending.has_value()) {
    return std::invoke(std::move(f), pending());
  }
  return maybe_async_detail::finish_then<R>(std::move(pending), std::move(f));
}

} // namespace hogd
