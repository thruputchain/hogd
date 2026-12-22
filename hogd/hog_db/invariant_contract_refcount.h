#pragma once

#include <cstddef>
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

// Checks that a block moves each code hash's refcount row by exactly as much as
// the number of address metadata rows naming that hash.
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

  // The code hash a metadata row names, or the item's error (kNotFound for no
  // row).
  static HogDbStatus<SHA256Hash> deployed_hash(HogDbStatus<DBItem> const &item);
  // The count a refcount row holds, or the item's error.
  static HogDbStatus<uint64_t> refcount(HogDbStatus<DBItem> const &item);

  x23::MVar<std::unordered_map<SHA256Hash, Entry, SipHash24Hasher>> entries_;
};

} // namespace hogd
