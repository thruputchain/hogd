#pragma once

#include <optional>
#include <string_view>

#include "ffi_enums.hh"
#include "hogd/base/types.h"
#include "hogd/base/xdr_util.h"
#include "hogd/hog_exec/common/status.h"
#include "hogd/hog_exec/runtime/syscall_tests/native_method_test.h"
#include "storage_item.hh"

namespace hogd {

class NNIntTest : public NativeMethodTest {
protected:
  static InvokeStatus<void>
  check_nnint_get_result(std::optional<int128_t> res_base, int128_t res_add,
                         std::optional<int128_t> expected_base,
                         int128_t expected_add)
  {
    if (res_base != expected_base) {
      return InvokeError{InvokeErrorCode::Deterministic};
    }
    if (res_add != expected_add) {
      return InvokeError{InvokeErrorCode::Deterministic};
    }
    return {};
  }

  // The integer the database holds at [key], or nullopt if it holds none.
  std::optional<int128_t> stored_nnint(std::string_view key)
  {
    auto item = lookup_storage_item_from_db(
        make_contract_data_addrkey(kContractAddress, key));
    if (!item.has_value() ||
        item->type() != StorageItemType::kItemTypeNonnegativeInt) {
      return std::nullopt;
    }
    return from_xdr(item->nnint());
  }
};

} // namespace hogd
