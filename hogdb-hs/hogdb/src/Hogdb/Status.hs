-- | Error codes and results of hog_db operations (@hog_db/status.h@).
module Hogdb.Status
  ( HogDbCode (..)
  , HogDbStatus
  , hogDbMessage
  , fromDbCode
    -- * Working in @ExceptT HogDbCode IO@
  , DbIO
  , liftStatus
  , runDbIO
  , throwCode
  , orNotFound
  ) where

import Control.Monad.Trans.Except
import Ramdb qualified

-- | The first nine codes mirror ramdb's; the rest are hog_db's own.
data HogDbCode
  = ENotFound -- ^ The item was not found.
  | EExists -- ^ The item already exists.
  | ETypeMismatch -- ^ The requested item type did not match the stored type.
  | ETooBig -- ^ The item exceeds the size limit.
  | ENoMemory -- ^ Out of memory.
  | EInternal -- ^ An internal error occurred.
  | EIO -- ^ An I/O error (e.g. disk failure) occurred.
  | ECorruption -- ^ Data corruption detected.
  | EBusy -- ^ The operation conflicts with one already in progress.
  | EOverflow -- ^ Integer overflow.
  | EConflict -- ^ A transaction conflict occurred.
  | -- | The executor produced a delta that violates internal invariants.
    -- Only a dishonest proposer, or the replay of a dishonest block, can
    -- cause this.
    EInvalidExecutorBehavior
  | -- | The block's snapshot is stale: a sibling block committed and changed
    -- state this block already read.  The block should be abandoned.
    EStaleBlock
  deriving (Eq, Ord, Show, Enum, Bounded)

type HogDbStatus a = Either HogDbCode a

hogDbMessage :: HogDbCode -> String
hogDbMessage = \case
  ENotFound -> "Not Found"
  EExists -> "Exists"
  ETypeMismatch -> "Type Mismatch"
  ETooBig -> "Too Big"
  ENoMemory -> "Out of Memory"
  EInternal -> "Internal Error"
  EIO -> "Input/Output Error"
  ECorruption -> "Data Corruption"
  EBusy -> "Busy"
  EOverflow -> "Overflow"
  EConflict -> "Conflict"
  EInvalidExecutorBehavior -> "Invalid Executor Behavior"
  EStaleBlock -> "Stale Block"

fromDbCode :: Ramdb.DBCode -> HogDbCode
fromDbCode = \case
  Ramdb.NotFound -> ENotFound
  Ramdb.Exists -> EExists
  Ramdb.TypeMismatch -> ETypeMismatch
  Ramdb.TooBig -> ETooBig
  Ramdb.NoMemory -> ENoMemory
  Ramdb.Internal -> EInternal
  Ramdb.IO -> EIO
  Ramdb.Corruption -> ECorruption
  Ramdb.Busy -> EBusy

-- | Sequencing of operations that stop at the first error.
type DbIO = ExceptT HogDbCode IO

liftStatus :: IO (HogDbStatus a) -> DbIO a
liftStatus = ExceptT

runDbIO :: DbIO a -> IO (HogDbStatus a)
runDbIO = runExceptT

throwCode :: HogDbCode -> DbIO a
throwCode = throwE

-- | Turn "not found" into 'Nothing'; other errors propagate.
orNotFound :: IO (HogDbStatus a) -> DbIO (Maybe a)
orNotFound act = ExceptT $ fmap classify act
  where
    classify = \case
      Right a -> Right (Just a)
      Left ENotFound -> Right Nothing
      Left e -> Left e
