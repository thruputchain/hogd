%#include "auth_rpc.hh"
%#include "db_sched.hh"
%#include "rpc_types.hh"

namespace hogd {

// hogd-internal extensions on the existing scheduler, DB and auth connections.
struct SnapshotCloseResult {
  DbBlockResult closed;
  ContractAddressBatch accounts;
};

program SnapshotClose {
  version SnapshotClose1 {
    SnapshotCloseResult close_snapshot_with_auth(BlockID) = 1;
  } = 1;
} = 0x11117669;

program SnapshotDBAuth {
  version SnapshotDBAuth1 {
    DBAuthResultBatch snapshot_auth_rows(BlockID, ContractAddressBatch) = 1;
  } = 1;
} = 0x1111766a;

program SnapshotAuth {
  version SnapshotAuth1 {
    AuthErrorCodeBatch verify_snapshot_transactions(BlockID, SignedTransactionBatch) = 1;
  } = 1;
} = 0x1111766b;

} // namespace hogd
