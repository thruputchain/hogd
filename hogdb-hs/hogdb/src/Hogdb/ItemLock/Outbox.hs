-- | The lock for a contract's outbox (@item_lock/outbox_lock.h@).  It counts
-- the messages a block inserts into one contract's outbound queue and
-- refuses a reservation that would take the count past
-- @max_outbound_queue_block_entries@.  Nothing is written to the database:
-- every block starts from an empty outbox.
module Hogdb.ItemLock.Outbox
  ( OutboxLock
  , newOutboxLock
  , tryAtomicChangeLock
  , commitChange
  , stageCommittedChanges
  , heldMessageCount
  , committedMessageCount
  ) where

import Data.IORef
import Data.Word (Word64)
import Hogd.Base.Int128
import Hogd.Base.Panic
import Hogd.Protocol (pattern DbConflictCode'CapacityExceeded)
import Hogdb.ItemChange (OutboxIt (..))
import Hogdb.ItemLock.Context
import Hogdb.NetworkConfigParams (maxOutboundQueueBlockEntries)
import Hogdb.Status
import Hogdb.Types (isOutbox)

data OutboxLock = OutboxLock
  { held :: !(IORef Word64)
    -- ^ Messages of every transaction that holds this lock, committed or
    -- not.  Never exceeds the block's limit.
  , committed :: !(IORef Word64)
    -- ^ Messages from committed transactions.
  }

newOutboxLock :: IO OutboxLock
newOutboxLock = OutboxLock <$> newIORef 0 <*> newIORef 0

limitOf :: LockContext -> Word64
limitOf ctx = fromIntegral (maxOutboundQueueBlockEntries ctx.params)

-- | Move a transaction's hold from one count to another, refusing growth
-- past the limit with @CapacityExceeded@.  The reservation costs nothing.
--
-- Only growth is checked: a shrink gives capacity back and never fails.  A
-- validator pushes each transaction once, with its final count, so it
-- refuses only a block whose committed counts exceed the limit.
tryAtomicChangeLock :: OutboxLock -> Maybe OutboxIt -> Maybe OutboxIt -> LockContext -> IO (HogDbStatus Int128)
tryAtomicChangeLock l before after ctx
  | afterCount > limit = conflict ctx DbConflictCode'CapacityExceeded
  | otherwise = do
      current <- readIORef (held l)
      check (beforeCount <= current) "before_count <= held_count_"
      let count = current - beforeCount + afterCount
      if count > limit
        then conflict ctx DbConflictCode'CapacityExceeded
        else Right 0 <$ writeIORef (held l) count
  where
    beforeCount = maybe 0 outboxMessageCount before
    afterCount = maybe 0 outboxMessageCount after
    limit
      | afterCount > beforeCount = limitOf ctx
      | otherwise = maxBound

-- | Add a change's messages to the committed count.  Costs nothing: there
-- is never a stored item to price.
commitChange :: OutboxLock -> Int128 -> OutboxIt -> IO Int128
commitChange l snapshotCost change = do
  check (snapshotCost == 0) "snapshot_cost == 0"
  total <- atomicModifyIORef' (committed l) (\n -> let n' = n + outboxMessageCount change in (n', n'))
  -- Every committed message stays counted as held for the rest of the block.
  current <- readIORef (held l)
  check (total <= current) "committed_count_ <= held_count_"
  pure 0

-- | Stages nothing: the event service records the messages themselves.
stageCommittedChanges :: OutboxLock -> LockContext -> IO (HogDbStatus ())
stageCommittedChanges l ctx = do
  check (isOutbox ctx.key) "ctx.key.is_outbox()"
  -- Every lock that grew the count was checked against the limit.
  total <- readIORef (committed l)
  check (total <= limitOf ctx) "committed_message_count() <= limit_of(ctx)"
  pure (Right ())

heldMessageCount :: OutboxLock -> IO Word64
heldMessageCount = readIORef . held

committedMessageCount :: OutboxLock -> IO Word64
committedMessageCount = readIORef . committed
