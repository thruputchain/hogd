#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>

#include "hogd/base/types.h"
#include "hogd/container/flat_key_set.h"
#include "hogd/hog_exec/runtime/item/contract_load_key.h"
#include "types.hh"

namespace hogd {
namespace {

ContractAddress
id_of(uint8_t seed)
{
  ContractAddress id{};
  for (size_t i = 0; i < id.size(); ++i) {
    id[i] = static_cast<uint8_t>(seed + i);
  }
  return id;
}

// Keys built separately from the same parts are the same key.
TEST(ContractLoadKeyTest, EqualPartsMakeEqualKeys)
{
  EXPECT_EQ(ContractLoadKey::deployment(id_of(1)),
            ContractLoadKey::deployment(id_of(1)));
  EXPECT_EQ(ContractLoadKey::deployment(id_of(1)).hash(),
            ContractLoadKey::deployment(id_of(1)).hash());
  EXPECT_EQ(ContractLoadKey::code(id_of(1)), ContractLoadKey::code(id_of(1)));
}

// An address and a code hash with the same bytes are different loads.
TEST(ContractLoadKeyTest, DistinguishesKindAndId)
{
  const ContractLoadKey base = ContractLoadKey::deployment(id_of(1));
  EXPECT_NE(base, ContractLoadKey::code(id_of(1)));
  EXPECT_NE(base, ContractLoadKey::deployment(id_of(2)));
  EXPECT_NE(ContractLoadKey::code(id_of(1)), ContractLoadKey::code(id_of(2)));
}

// The set a transaction records its loads in holds both kinds side by side.
TEST(ContractLoadKeyTest, OneSetHoldsBothKinds)
{
  FlatKeySet<ContractLoadKey> loaded;
  EXPECT_TRUE(loaded.insert(ContractLoadKey::deployment(id_of(3))));
  EXPECT_TRUE(loaded.insert(ContractLoadKey::code(id_of(3))));
  EXPECT_FALSE(loaded.insert(ContractLoadKey::deployment(id_of(3))));
  EXPECT_FALSE(loaded.insert(ContractLoadKey::code(id_of(3))));
  EXPECT_FALSE(loaded.contains(ContractLoadKey::code(id_of(4))));
  EXPECT_EQ(loaded.size(), 2U);
}

} // namespace
} // namespace hogd
