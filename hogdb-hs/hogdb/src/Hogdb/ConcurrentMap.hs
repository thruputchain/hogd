-- | A striped, insert-only concurrent hash map: the shape of the per-block
-- lock tables.  Lookups of present keys take no lock; a missing key is
-- created under its stripe's lock, so its constructor runs exactly once even
-- when many threads ask for it together.
module Hogdb.ConcurrentMap
  ( ConcurrentMap
  , new
  , lookup
  , getOrInsertWith
  , toList
  , size
  , forEachParallel
  ) where

import Control.Concurrent
import Control.Exception (SomeException, throwIO, try)
import Control.Monad
import Data.Bits ((.&.))
import Data.HashMap.Strict (HashMap)
import Data.HashMap.Strict qualified as HM
import Data.Hashable (Hashable, hash)
import Data.IORef
import Data.Vector (Vector)
import Data.Vector qualified as V
import Prelude hiding (lookup)

data Stripe k v = Stripe
  { stripeMap :: !(IORef (HashMap k v))
  , stripeLock :: !(MVar ())
  }

newtype ConcurrentMap k v = ConcurrentMap (Vector (Stripe k v))

stripeCount :: Int
stripeCount = 256

new :: IO (ConcurrentMap k v)
new = ConcurrentMap <$> V.replicateM stripeCount (Stripe <$> newIORef HM.empty <*> newMVar ())

stripeFor :: Hashable k => ConcurrentMap k v -> k -> Stripe k v
stripeFor (ConcurrentMap stripes) k = V.unsafeIndex stripes (hash k .&. (stripeCount - 1))

lookup :: Hashable k => ConcurrentMap k v -> k -> IO (Maybe v)
lookup m k = HM.lookup k <$> readIORef (stripeMap (stripeFor m k))

-- | The value for a key, creating it with the action if it is absent.
getOrInsertWith :: Hashable k => ConcurrentMap k v -> k -> IO v -> IO v
getOrInsertWith m k make = do
  let stripe = stripeFor m k
  found <- HM.lookup k <$> readIORef (stripeMap stripe)
  case found of
    Just v -> pure v
    Nothing -> withMVar (stripeLock stripe) $ \_ -> do
      again <- HM.lookup k <$> readIORef (stripeMap stripe)
      case again of
        Just v -> pure v
        Nothing -> do
          v <- make
          atomicModifyIORef' (stripeMap stripe) (\hm -> (HM.insert k v hm, ()))
          pure v

toList :: ConcurrentMap k v -> IO [(k, v)]
toList (ConcurrentMap stripes) = concat <$> mapM (fmap HM.toList . readIORef . stripeMap) (V.toList stripes)

size :: ConcurrentMap k v -> IO Int
size (ConcurrentMap stripes) = sum <$> mapM (fmap HM.size . readIORef . stripeMap) (V.toList stripes)

-- | Visit every entry, spreading the stripes over worker threads.  Each
-- worker is first given a context of its own (per-thread output buffers, for
-- instance); the first exception any worker raises is rethrown.
forEachParallel :: ConcurrentMap k v -> IO ctx -> (ctx -> k -> v -> IO ()) -> IO ()
forEachParallel (ConcurrentMap stripes) newContext visit = do
  workers <- max 1 <$> getNumCapabilities
  next <- newIORef 0
  results <- replicateM workers newEmptyMVar
  forM_ results $ \done -> forkIO $ do
    r <- try $ do
      ctx <- newContext
      let loop = do
            i <- atomicModifyIORef' next (\n -> (n + 1, n))
            when (i < V.length stripes) $ do
              entries <- readIORef (stripeMap (V.unsafeIndex stripes i))
              void (HM.traverseWithKey (visit ctx) entries)
              loop
      loop
    putMVar done r
  outcomes <- mapM takeMVar results
  forM_ outcomes $ \case
    Left (e :: SomeException) -> throwIO e
    Right () -> pure ()
