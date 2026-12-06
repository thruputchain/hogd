#pragma once

#include <cstddef>
#include <optional>
#include <span>
#include <unordered_map>

#include "types.hh"

#include "hogd/base/types.h"
#include "hogd/crypto/crypto.h"
#include "hogd/hog_db/invariant.h"
#include "hogd/hog_db/status.h"
#include "hogd/ramdb/db_status.h"
#include "x23/mvar.h"

namespace hogd {

// ContractRefcountInvariant checks that a block moves each code hash's
// refcount row by exactly as much as it moves the number of address metadata
// rows that name that hash. It sees only the block's own changes, so it holds
// whatever the parent state was.
class ContractRefcountInvariant : public HogdbInvariant {
public:
  bool check() override;
  void log_item_change(std::span<const std::byte> key,
                       HogDbStatus<DBItem> const &before,
                       HogDbStatus<DBItem> const &after) override;

private:
  struct Entry {
    // Change in the number of metadata rows that name the hash.
    int64_t deployments = 0;
    // Change in the hash's refcount.
    int64_t refcount = 0;
  };

  struct State {
    std::unordered_map<SHA256Hash, Entry, SipHash24Hasher> entries;
    // Set when a metadata or refcount row the block touched does not decode;
    // its hash or count is then unknown, so the check fails.
    bool undecodable = false;
  };

  // The code hash a metadata row names, nullopt for no row, or an error for a
  // row that does not decode.
  static HogDbStatus<std::optional<SHA256Hash>>
  deployed_hash(HogDbStatus<DBItem> const &item);
  // The count a refcount row holds: 0 for no row, or an error for a row that
  // is not a canonical count.
  static HogDbStatus<uint64_t> refcount(HogDbStatus<DBItem> const &item);

  x23::MVar<State> state_;
};

} // namespace hogd
