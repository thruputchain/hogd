// -*-C++-*-

// What the ViewGateway RPC decodes its queries into: the wire types, field for
// field, except that each query's forwarded_tokens is bounded by ViewConfig.

#pragma once

#include <cstddef>
#include <tuple>
#include <type_traits>
#include <utility>

#include "hogd/hog_exec/runtime/view/view_config.h"
#include "view.hh"
#include "view_gateway.hh"
#include "x23/rpc_common.h"

namespace hogd {

template<std::size_t I>
using ViewQueryField = std::tuple_element_t<I, TransactionViewQuery>;

static_assert(std::tuple_size_v<TransactionViewQuery> == 6);
static_assert(std::same_as<ViewQueryField<3>, x23::XdrVec<SerializedAuthToken>>,
              "field 3 must be forwarded_tokens");

using BoundedViewQuery =
    std::tuple<ViewQueryField<0>, ViewQueryField<1>, ViewQueryField<2>,
               ViewForwardedTokens, ViewQueryField<4>, ViewQueryField<5>>;

template<std::size_t I>
using ViewBatchField = std::tuple_element_t<I, ViewGatewayBatchQuery>;

static_assert(std::tuple_size_v<ViewGatewayBatchQuery> == 4);
static_assert(
    std::same_as<ViewBatchField<0>, x23::XdrVec<TransactionViewQuery>>,
    "field 0 must be calls");

using BoundedViewBatchQuery =
    std::tuple<x23::XdrVec<BoundedViewQuery>, ViewBatchField<1>,
               ViewBatchField<2>, ViewBatchField<3>>;

inline TransactionViewQuery
to_view_query(BoundedViewQuery &&q)
{
  auto &[invocation, parent, claim, tokens, flags, timepoint] = q;
  return {
      .invocation = std::move(invocation),
      .parent_address = std::move(parent),
      .auth_claim = std::move(claim),
      .forwarded_tokens = std::move(tokens),
      .invoke_flags = flags,
      .block_timepoint = timepoint,
  };
}

inline ViewGatewayBatchQuery
to_view_batch_query(BoundedViewBatchQuery &&q)
{
  auto &[calls, min_height, budget_millis, max_response_bytes] = q;
  ViewGatewayBatchQuery out{
      .calls = {},
      .min_height = std::move(min_height),
      .budget_millis = budget_millis,
      .max_response_bytes = max_response_bytes,
  };
  out.calls.reserve(calls.size());
  for (auto &call : calls)
    out.calls.push_back(to_view_query(std::move(call)));
  return out;
}

} // namespace hogd

template<>
struct x23::serialize_equiv<hogd::TransactionViewQuery, hogd::BoundedViewQuery>
  : std::true_type {};

template<>
struct x23::serialize_equiv<hogd::ViewGatewayBatchQuery,
                            hogd::BoundedViewBatchQuery> : std::true_type {};

template<>
struct x23::rpc_decode_as<hogd::ViewGateway1::proc_meta<std::to_underlying(
    hogd::ViewGateway1::procs::viewgateway_view)>> {
  using type = std::tuple<hogd::BoundedViewQuery>;
  static std::tuple<hogd::TransactionViewQuery> to_args(type &&args)
  {
    return {hogd::to_view_query(std::move(std::get<0>(args)))};
  }
};

template<>
struct x23::rpc_decode_as<hogd::ViewGateway1::proc_meta<std::to_underlying(
    hogd::ViewGateway1::procs::viewgateway_view_batch)>> {
  using type = std::tuple<hogd::BoundedViewBatchQuery>;
  static std::tuple<hogd::ViewGatewayBatchQuery> to_args(type &&args)
  {
    return {hogd::to_view_batch_query(std::move(std::get<0>(args)))};
  }
};
