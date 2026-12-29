#pragma once

#include "hogd/base/types.h"
#include "hogd/storage_cost/storage_cost_model.h"

namespace hogd {

class GenesisTestUtil {
public:
  GenesisTestUtil() = delete;

  static int128_t funding_per_transaction(const StorageCostModel &cost_model)
  {
    return cost_model.get_balance_cost() + cost_model.get_replay_cache_cost(1) +
           cost_model.get_nnint_cost();
  }
};

} // namespace hogd
