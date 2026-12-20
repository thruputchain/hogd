#include "hogd/hog_db/invariant_contract_refcount.h"

#include <algorithm>
#include <cstddef>
#include <iterator>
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
  entries_.with([&ok](auto &entries) {
    for (auto const &[hash, entry] : entries) {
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
    if (old_hash == new_hash) {
      return;
    }
    entries_.with([&](auto &entries) {
      if (old_hash) {
        entries[*old_hash].deployments -= 1;
      }
      if (new_hash) {
        entries[*new_hash].deployments += 1;
      }
    });
    return;
  }
  case Prefix::kContractRefcount:
  {
    // Refcount rows are keyed (kContractRefcount || code hash).
    SHA256Hash hash{};
    CHECK_EQ(key.size(), hash.size() + 1);
    std::ranges::copy(key.subspan(1),
                      std::begin(std::as_writable_bytes(std::span(hash))));
    // The unsigned difference wraps to the signed change in the count.
    auto delta = static_cast<int64_t>(refcount(after) - refcount(before));
    entries_.with([&](auto &entries) { entries[hash].refcount += delta; });
    return;
  }
  default:
    return;
  }
}

std::optional<SHA256Hash>
ContractRefcountInvariant::deployed_hash(HogDbStatus<DBItem> const &item)
{
  if (!item) {
    CHECK(item.error() == HogDbCode::kNotFound);
    return std::nullopt;
  }
  DeployedContractHash deployed{};
  x23::deserialize(&deployed, x23::BufViewEnd(item->value));
  return deployed.hash;
}

uint64_t
ContractRefcountInvariant::refcount(HogDbStatus<DBItem> const &item)
{
  if (!item) {
    CHECK(item.error() == HogDbCode::kNotFound);
    return 0;
  }
  auto count = contract_refcount_from_item(item->type, item->value);
  CHECK(count.has_value());
  return *count;
}

} // namespace hogd
