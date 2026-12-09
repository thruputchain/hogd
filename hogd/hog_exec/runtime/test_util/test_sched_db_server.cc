#include "hogd/hog_exec/runtime/test_util/test_sched_db_server.h"

#include <map>
#include <mutex>

#include "hogd/base/types.h"
#include "rpc_types.hh"
#include "types.hh"

namespace hogd {

void
TestSchedDBServer::wait_for_native_token_transferred_height(BlockHeight height)
{
  std::unique_lock<std::mutex> lock(mtx_);
  cv_.wait(lock, [this, height] {
    return native_tokens_transferred_.contains(height);
  });
}

std::map<ContractAddress, int128_t>
TestSchedDBServer::get_native_tokens_transferred(BlockHeight height)
{
  std::unique_lock<std::mutex> lock(mtx_);
  return native_tokens_transferred_.at(height);
}
} // namespace hogd
