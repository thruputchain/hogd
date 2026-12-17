-- | An in-memory key-value store made durable by a write-ahead log and
-- snapshots, with the on-disk format of the C++ @ramdb@ engine in
-- @hogd/ramdb@: either implementation opens the files the other writes.
--
-- The constructors of 'DBCode' have short, common names ('NotFound', 'IO',
-- ...), so this module is best imported qualified.
--
-- See "Ramdb.Database" for the storage and concurrency model, "Ramdb.Format"
-- for the file format, and "Ramdb.Reader" for the recovery rules.
module Ramdb
  ( -- * Results
    DBCode (..)
  , dbCodeMessage
  , DBItem (..)
    -- * Opening
  , Database
  , Options (..)
  , defaultOptions
  , OpenMode (..)
  , check
  , open
  , openLsn
  , openTruncate
  , openWith
  , close
    -- * Reading
  , get
  , getIfType
  , getIfTypeSized
  , getSize
  , getType
  , getEach
  , getEachParallel
    -- * Writing
  , itemFits
  , put
  , remove
  , sync
    -- * Snapshots
  , Snapshot
  , syncAndSnapshot
  , awaitSnapshot
  , pollSnapshot
  , snapshotRecommended
    -- * Statistics
  , currentLsn
  , itemCount
  , heapBytesUsed
  , diskBytesWritten
  , snapshotBytesWritten
  , uncoveredWalBytes
  , lastSnapshotBytes
  , snapshotInProgress
  ) where

import Ramdb.Database
import Ramdb.Types
