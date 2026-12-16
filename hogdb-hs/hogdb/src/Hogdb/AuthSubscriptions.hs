-- | The auth servers subscribed to this database's auth-data changes
-- (@hog_db/auth_change_subscription_manager.h@).
--
-- An auth server introduces itself with a card naming the address it
-- listens on; the database connects back to that address and, after every
-- committed block, sends the block's key changes there as a run of chunks.
module Hogdb.AuthSubscriptions
  ( AuthSubscriptions
  , newAuthSubscriptions
  , kMaxKeyChangesPerChunk
  , kBulkRpcMaxMessageSize
  , addFullAuthChangeSubscriber
  , publishAuthChanges
  , detachedPublishAuthChanges
  , subscriberCount
  ) where

import Control.Concurrent
import Control.Exception
import Control.Monad
import Data.ByteString.Char8 qualified as BC
import Data.IORef
import Data.Map.Strict (Map)
import Data.Map.Strict qualified as M
import Data.Vector (Vector)
import Hogd.Base.Log
import Hogd.Protocol
import Hogdb.ChunkRun
import X23.Rpc

-- | Key changes per chunk: as many as are certain to fit 15 MiB, a
-- 'KeyChange' being at most 41292 bytes on the wire (an address, and an
-- optional auth row of 21 optional ML-DSA keys with their weights).
kMaxKeyChangesPerChunk :: Int
kMaxKeyChangesPerChunk = (15 * 1024 * 1024) `div` 41292

-- | The message size limit of links that forward bulk database state: the
-- most one record can carry.  A committed block can exceed the 16 MiB
-- default.
kBulkRpcMaxMessageSize :: Int
kBulkRpcMaxMessageSize = maxRecordPayloadSize

-- | One subscriber's connection.  A run in flight keeps using the
-- connection it started on even if the subscriber has been replaced in the
-- meantime, so a replaced connection is closed only once idle.
data Client = Client
  { clientStream :: !Stream
  , clientUsers :: !(IORef Int)
  , clientRetired :: !(IORef Bool)
  }

data State = State
  { clients :: !(Map AuthCard Client)
  , lastPublishedHeight :: !BlockHeight
    -- ^ The highest height handed to a publish so far, -1 if none.  A new
    -- subscriber learns from it which publish it may have just missed.
  }

data AuthSubscriptions = AuthSubscriptions
  { maxPerChunk :: !Int
  , state :: !(MVar State)
  }

-- | The chunk size is a parameter for tests; production passes
-- 'kMaxKeyChangesPerChunk'.
newAuthSubscriptions :: Int -> IO AuthSubscriptions
newAuthSubscriptions perChunk = AuthSubscriptions perChunk <$> newMVar (State M.empty (-1))

subscriberCount :: AuthSubscriptions -> IO Int
subscriberCount subs = M.size . clients <$> readMVar (state subs)

retire :: Client -> IO ()
retire c = do
  writeIORef (clientRetired c) True
  users <- readIORef (clientUsers c)
  when (users == 0) (closeStream (clientStream c))

release :: Client -> IO ()
release c = do
  users <- atomicModifyIORef' (clientUsers c) (\n -> (n - 1, n - 1))
  retired <- readIORef (clientRetired c)
  when (users == 0 && retired) (closeStream (clientStream c))

-- | Add a subscriber, replacing any with the same card.  'Nothing' on
-- failure.  On success, the highest height already dispatched to other
-- subscribers when this one was inserted (-1 if none): the caller must
-- report an intro height at least that high, or the new subscriber would
-- wait forever on a height whose publish it missed.
addFullAuthChangeSubscriber :: AuthSubscriptions -> AuthCard -> IO (Maybe BlockHeight)
addFullAuthChangeSubscriber subs card = do
  let address = BC.unpack card.address_for_db
  case parseHostPort address of
    Nothing -> do
      logError ("AuthChangeSubscriptionManager: Failed to parse address " ++ address)
      pure Nothing
    Just _ -> do
      info ("make_rpc_client: connecting to " ++ address)
      connected <- try (connectHostPort address kBulkRpcMaxMessageSize [])
      case connected of
        Left (e :: IOException) -> do
          logError ("AuthChangeSubscriptionManager: Failed to create RPC client for " ++ address ++ ": " ++ displayException e)
          logError ("AuthChangeSubscriptionManager: Failed to create client for " ++ address)
          pure Nothing
        Right stream -> do
          client <- Client stream <$> newIORef 0 <*> newIORef False
          modifyMVar (state subs) $ \s -> do
            mapM_ retire (M.lookup card (clients s))
            pure (s {clients = M.insert card client (clients s)}, Just (lastPublishedHeight s))

-- | Send a committed block's auth-data changes to every subscriber as a run
-- of chunks, and return once every subscriber has acknowledged every chunk.
-- A subscriber whose connection fails is logged and dropped.
publishAuthChanges :: AuthSubscriptions -> BlockHeight -> [Vector KeyChange] -> IO ()
publishAuthChanges subs height parts = do
  let chunks = chunkRun (maxPerChunk subs) parts
  inFlight <- getNumCapabilities
  -- The watermark and the subscriber set are captured together: a
  -- subscriber inserted after this point has missed this height, and its
  -- insert reports the watermark.  Publishes can run out of order, so the
  -- watermark is a maximum.
  targets <- modifyMVar (state subs) $ \s -> do
    forM_ (clients s) (\c -> atomicModifyIORef' (clientUsers c) (\n -> (n + 1, ())))
    pure (s {lastPublishedHeight = max (lastPublishedHeight s) height}, M.toList (clients s))
  pending <- forM targets $ \(card, client) -> do
    done <- newEmptyMVar
    let send index count changes =
          call (clientStream client) authDB1'authdb_forward_key_changes_chunk $
            KeyChangeChunk {height = height, chunk_index = index, chunk_count = count, changes = changes}
    _ <- forkIO (try (sendRun inFlight chunks send) >>= putMVar done)
    pure (card, client, done)
  forM_ pending $ \(card, client, done) -> do
    outcome <- takeMVar done
    case outcome of
      Right () -> pure ()
      Left (e :: SomeException) -> case fromException e of
        Just (rpcError :: RpcError) -> do
          logError $
            "AuthChangeSubscriptionManager: Bad response from auth server "
              ++ show card
              ++ ": "
              ++ displayException rpcError
              ++ ".  Closing connection."
          -- Drop the entry only if it still holds this connection: a
          -- subscriber may have reconnected in the meantime.
          modifyMVar_ (state subs) $ \s -> case M.lookup card (clients s) of
            Just current | clientStream current == clientStream client -> do
              retire current
              pure s {clients = M.delete card (clients s)}
            _ -> pure s
        Nothing -> release client >> throwIO e
    release client

-- | 'publishAuthChanges' on a thread of its own.
detachedPublishAuthChanges :: AuthSubscriptions -> BlockHeight -> [Vector KeyChange] -> IO ()
detachedPublishAuthChanges subs height parts = void (forkIO (publishAuthChanges subs height parts))
