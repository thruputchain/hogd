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

// Tentative changes travel from DB to auth on the subscription connection.
program SnapshotPush {
  version SnapshotPush1 {
    bool stage_snapshot_auth(BlockID, BlockID, KeyChangeChunk) = 1;
    void discard_snapshot_auth(BlockID) = 2;
  } = 1;
} = 0x1111766c;

struct SnapshotAuthParent {
  BlockID tip;
  BlockID parent;
};

program SnapshotAuth {
  version SnapshotAuth2 {
    AuthErrorCodeBatch verify_snapshot_transactions(SnapshotAuthParent, SignedTransactionBatch) = 1;
  } = 2;
} = 0x1111766b;

} // namespace hogd
