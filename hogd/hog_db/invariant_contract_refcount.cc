#include "hogd/hog_db/invariant_contract_refcount.h"

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <limits>
#include <optional>
#include <span>

#include "contract.hh"
#include "types.hh"

#include "hogd/base/log.h"
#include "hogd/base/string.h"
#include "hogd/base/types.h"
#include "hogd/hog_db/hog_db_dao.h"
#include "hogd/hog_db/status.h"
#include "hogd/ramdb/db_status.h"
#include "x23/serialize.h"
#include "x23/vec.h"

namespace hogd {

bool
ContractRefcountInvariant::check()
{
  bool ok = true;
  state_.with([&ok](State &state) {
    if (state.undecodable) {
      error("contract refcount invariant: the block wrote a metadata or "
            "refcount row that does not decode");
      ok = false;
    }
    for (auto const &[hash, entry] : state.entries) {
      if (entry.deployments != entry.refcount) {
        error("contract refcount invariant violated for code hash {}: "
              "metadata rows naming it changed by {}, its refcount by {}",
              encode_hex(std::as_bytes(std::span(hash))), entry.deployments,
              entry.refcount);
        ok = false;
      }
    }
  });
  return ok;
}

void
ContractRefcountInvariant::log_item_change(std::span<const std::byte> key,
                                           HogDbStatus<DBItem> const &before,
                                           HogDbStatus<DBItem> const &after)
{
  switch (static_cast<Prefix>(key[0])) {
  case Prefix::kAddressMetadata:
  {
    auto old_hash = deployed_hash(before);
    auto new_hash = deployed_hash(after);
    state_.with([&](State &state) {
      if (!old_hash || !new_hash) {
        state.undecodable = true;
        return;
      }
      if (*old_hash == *new_hash) {
        return;
      }
      if (old_hash->has_value()) {
        state.entries[**old_hash].deployments -= 1;
      }
      if (new_hash->has_value()) {
        state.entries[**new_hash].deployments += 1;
      }
    });
    return;
  }
  case Prefix::kContractRefcount:
  {
    // Refcount rows are keyed (kContractRefcount || code hash).
    SHA256Hash hash{};
    if (key.size() != hash.size() + 1) {
      state_.with([](State &state) { state.undecodable = true; });
      return;
    }
    std::ranges::copy(key.subspan(1),
                      std::begin(std::as_writable_bytes(std::span(hash))));
    auto old_count = refcount(before);
    auto new_count = refcount(after);
    state_.with([&](State &state) {
      if (!old_count || !new_count) {
        state.undecodable = true;
        return;
      }
      // Counts are at most UINT64_MAX, so the difference fits an int128.
      const int128_t delta = int128_t{*new_count} - int128_t{*old_count};
      if (delta < std::numeric_limits<int64_t>::min() ||
          delta > std::numeric_limits<int64_t>::max()) {
        state.undecodable = true;
        return;
      }
      state.entries[hash].refcount += static_cast<int64_t>(delta);
    });
    return;
  }
  default:
    return;
  }
}

HogDbStatus<std::optional<SHA256Hash>>
ContractRefcountInvariant::deployed_hash(HogDbStatus<DBItem> const &item)
{
  if (!item) {
    if (item.error() == HogDbCode::kNotFound) {
      return std::optional<SHA256Hash>{};
    }
    return item.error();
  }
  DeployedContractHash deployed{};
  try {
    x23::deserialize(&deployed, x23::BufViewEnd(item->value));
  } catch (x23::XdrException &) {
    return HogDbError(HogDbCode::kCorruption);
  }
  return std::optional<SHA256Hash>{deployed.hash};
}

HogDbStatus<uint64_t>
ContractRefcountInvariant::refcount(HogDbStatus<DBItem> const &item)
{
  if (!item) {
    if (item.error() == HogDbCode::kNotFound) {
      return uint64_t{0};
    }
    return item.error();
  }
  return contract_refcount_from_item(item->type, item->value);
}

} // namespace hogd
