#include "hogd/hog_db/item_lock/new_contract_lock.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

#include "hogd/base/log.h"
#include "hogd/base/types.h"
#include "hogd/container/merkle/allocator.h"
#include "hogd/hog_db/change_set.h"
#include "hogd/hog_db/hog_db_dao.h"
#include "hogd/hog_db/hog_types.h"
#include "hogd/hog_db/item_change.h"
#include "hogd/hog_db/item_lock/concepts.h"
#include "hogd/hog_db/status.h"
#include "types.hh"
#include "x23/serialize.h"
#include "x23/vec.h"

namespace hogd {

x23::Buf
NewContractLock::publish(const NewContractData &change, const LockContext &ctx)
{
  // At most 255 chunks and a head (for_each_contract_code_item).
  static_assert(256 * sizeof(CodeItem) <= ValueArena::kPerThreadAllocLength);
  CHECK_PTR(ctx.arena);
  auto buf = x23::serialize(change.new_contract());
  auto bytes = std::as_bytes(std::span(buf));
  SHA256Hash code_hash = ctx.key.get_contract_code_hash();

  size_t count = 0;
  for_each_contract_code_item(code_hash, bytes,
                              [&count](auto /*key*/, uint8_t /*type*/,
                                       auto /*value*/) { ++count; });
  auto *items = static_cast<CodeItem *>(
      ctx.arena->alloc_bytes(count * sizeof(CodeItem), alignof(CodeItem)));
  size_t i = 0;
  for_each_contract_code_item(
      code_hash, bytes,
      [&](std::span<const std::byte> key, uint8_t type,
          std::span<const std::byte> value) {
        std::construct_at(&items[i++],
                          CodeItem{.key = ctx.arena->alloc_copy(key),
                                   .value = ctx.arena->alloc_copy(value),
                                   .type = type});
      });
  items_ = {items, count};
  return buf;
}

HogDbStatus<void>
NewContractLock::stage_committed_changes(const LockContext & /*ctx*/,
                                         ChangeSet &changes) const
{
  // Every committed lock published its items.
  CHECK(!items_.empty());
  for (auto const &item : items_) {
    changes.put(item.key, item.type, item.value);
  }
  return {};
}

} // namespace hogd
