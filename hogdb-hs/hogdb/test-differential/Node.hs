-- | Running a @hog-db@ process, C++ or Haskell, and talking to it.
module Node
  ( Impl (..)
  , Node (..)
  , findBinary
  , withNode
  , startNode
  , stopNode
  , connectExec
  , connectPort
  , timed
  , withTempDir
  , FakePeers (..)
  , withFakePeers
  ) where

import Control.Concurrent
import Control.Exception
import Control.Monad
import Data.ByteString.Char8 qualified as BC
import Data.IORef
import Data.Map.Strict qualified as M
import GHC.Clock (getMonotonicTime)
import System.IO.Unsafe (unsafePerformIO)
import Data.List (isInfixOf, isPrefixOf)
import Data.Word (Word16)
import Hogd.Protocol
import System.Directory
import System.Environment (getEnvironment, lookupEnv)
import System.FilePath ((</>))
import System.IO
import System.Process
import X23.Rpc

data Impl = Cxx | Haskell
  deriving (Eq, Show)

-- | Run a step; with @HOGDB_DIFF_SLOW=seconds@ set, report on standard error
-- when it took longer than that, and every few seconds while it is still
-- running past that.  For finding what a slow or stuck run waits on.
timed :: String -> IO a -> IO a
timed label act = case slowThreshold of
  Nothing -> act
  Just limit -> do
    t0 <- getMonotonicTime
    key <- atomicModifyIORef' stepCounter (\n -> (n + 1, n))
    atomicModifyIORef' stepsRunning (\m -> (M.insert key (label, t0) m, ()))
    let done suffix = do
          atomicModifyIORef' stepsRunning (\m -> (M.delete key m, ()))
          t1 <- getMonotonicTime
          when (t1 - t0 > limit) (say ("SLOW " ++ seconds (t1 - t0) ++ " " ++ label ++ suffix))
    r <- act `onException` done " (failed)"
    r <$ done ""

say :: String -> IO ()
say = BC.hPutStrLn stderr . BC.pack

seconds :: Double -> String
seconds t = show (fromIntegral (round (t * 10) :: Int) / 10 :: Double) ++ "s"

stepCounter :: IORef Int
stepCounter = unsafePerformIO (newIORef 0)
{-# NOINLINE stepCounter #-}

-- The steps in progress; a watchdog thread reports the old ones.
stepsRunning :: IORef (M.Map Int (String, Double))
stepsRunning = unsafePerformIO $ do
  ref <- newIORef M.empty
  forM_ slowThreshold $ \limit -> forkIO . forever $ do
    threadDelay 5000000
    now <- getMonotonicTime
    running <- readIORef ref
    forM_ (M.elems running) $ \(label, t0) ->
      when (now - t0 > limit * 3) (say ("STUCK " ++ seconds (now - t0) ++ " " ++ label))
  pure ref
{-# NOINLINE stepsRunning #-}

slowThreshold :: Maybe Double
slowThreshold = unsafePerformIO (fmap read <$> lookupEnv "HOGDB_DIFF_SLOW")
{-# NOINLINE slowThreshold #-}

data Node = Node
  { nodeImpl :: Impl
  , nodeProcess :: ProcessHandle
  , nodeExec :: Stream
  , nodeSched :: Stream
  , nodeAuth :: Stream
  , nodeGateway :: Stream
  , nodeAuthPort :: Word16
  , nodeMetricsPort :: Word16
  , nodeExecPort :: Word16
  , nodePorts :: [(String, Word16)]
    -- ^ Every port the node announced, by name (exec, mempool, auth, ...).
  , nodeName :: String
    -- ^ The implementation and process id, for reports.
  }

-- | The binary of an implementation: @$HOGD_CXX_HOG_DB@ or the default CMake
-- build directory for the C++ one; @$HOGD_HS_HOG_DB@ or the @hog-db@ cabal
-- puts on the path for the Haskell one.
findBinary :: Impl -> IO (Maybe FilePath)
findBinary Cxx = do
  env <- lookupEnv "HOGD_CXX_HOG_DB"
  let candidates = maybe [] pure env ++ [".." </> ".." </> "build" </> "hogd" </> "hog_db" </> "hog-db"]
  existing <- filterM doesFileExist candidates
  mapM makeAbsolute (take 1 existing) >>= \case
    (p : _) -> pure (Just p)
    [] -> pure Nothing
findBinary Haskell =
  lookupEnv "HOGD_HS_HOG_DB" >>= \case
    Just p -> pure (Just p)
    Nothing -> findExecutable "hog-db"

parsePort :: String -> Maybe (String, Word16)
parsePort line = case [drop (length marker) t | t <- tails' line, marker `isPrefixOf` t] of
  (rest : _) ->
    let (name, value) = break (== '=') rest
     in case reads (drop 1 value) of
          [(n, _)] -> Just (name, n)
          _ -> Nothing
  [] -> Nothing
  where
    marker = "PORT hog_db."
    tails' [] = [[]]
    tails' s@(_ : xs) = s : tails' xs

-- | Start a node on a data directory, optionally pointing it at a
-- coordinator, and connect to its four programs.
startNode :: Impl -> FilePath -> FilePath -> Maybe String -> [String] -> IO Node
startNode impl bin dir coordinator extraArgs = timed ("start " ++ show impl) $ do
  let args =
        ["--db-path", dir, "--ram-bytes", "536870912", "--bind-ip", "127.0.0.1"]
          ++ maybe [] (\c -> ["--coordinator-addr", c]) coordinator
          ++ extraArgs
  -- HOGDB_DIFF_NODE_ENV="NAME=value ..." adds to the nodes' environment
  -- (X23TRACE=2, say) without changing this process's.
  extraEnv <- maybe [] (map (fmap (drop 1) . break (== '=')) . words) <$> lookupEnv "HOGDB_DIFF_NODE_ENV"
  inherited <- getEnvironment
  let environment = if null extraEnv then Nothing else Just (extraEnv ++ [e | e <- inherited, fst e `notElem` map fst extraEnv])
  -- HOGDB_DIFF_TRACE_DIR=dir has each node write its RPC trace (X23TRACE)
  -- straight to a file there, on a descriptor of its own.
  traceDir <- lookupEnv "HOGDB_DIFF_TRACE_DIR"
  serial <- atomicModifyIORef' stepCounter (\n -> (n + 1, n))
  let traceFile d = d </> ("starting-" ++ show serial ++ ".trace")
      command = case traceDir of
        Nothing -> proc bin args
        Just d -> proc "/bin/sh" (["-c", "exec \"$0\" \"$@\" 3>>'" ++ traceFile d ++ "'", bin] ++ args)
      traced = case traceDir of
        Nothing -> environment
        Just _ -> Just (("X23TRACE", "3") : [e | e <- maybe inherited Prelude.id environment, fst e /= "X23TRACE"])
  (_, _, Just err, ph) <- createProcess command {std_err = CreatePipe, std_out = NoStream, env = traced}
  pid <- maybe "?" show <$> getPid ph
  let name = show impl ++ "#" ++ pid
  forM_ traceDir $ \d -> void (try (renameFile (traceFile d) (d </> (name ++ ".trace"))) :: IO (Either IOException ()))
  -- HOGDB_DIFF_LOGDIR=dir keeps each node's log in a file of its own there.
  logDir <- lookupEnv "HOGDB_DIFF_LOGDIR"
  let keep line = forM_ logDir (\d -> appendFile (d </> (name ++ ".log")) (line ++ "\n"))
  ports <- newIORef []
  logLines <- newIORef []
  let loop = do
        line <- hGetLine err
        keep line
        modifyIORef' logLines (line :)
        forM_ (parsePort line) (\p -> modifyIORef' ports (p :))
        unless ("hog_db initialization complete" `isInfixOf` line) loop
  loop `catch` \(e :: IOException) -> do
    terminateProcess ph
    seen <- reverse <$> readIORef logLines
    throwIO (userError (show impl ++ " hog-db did not start: " ++ show e ++ "\n" ++ unlines seen))
  quiet <- lookupEnv "HOGDB_DIFF_VERBOSE"
  _ <- forkIO . void . (try :: IO () -> IO (Either IOException ())) . forever $ do
    line <- hGetLine err
    keep line
    when (quiet /= Nothing) (say ("[" ++ name ++ "] " ++ line))
  found <- readIORef ports
  let port which = maybe (throwIO (userError ("no port " ++ which))) pure (lookup which found)
      open which = port which >>= \p -> connect "127.0.0.1" p maxRecordPayloadSize []
  Node impl ph <$> open "exec" <*> open "mempool" <*> open "auth" <*> open "gateway" <*> port "auth" <*> port "metrics" <*> port "exec" <*> pure found <*> pure name

-- | One more connection to the executor program, as another executor worker
-- would hold.
connectExec :: Node -> IO Stream
connectExec n = connect "127.0.0.1" (nodeExecPort n) maxRecordPayloadSize []

-- | A new connection to one of the node's programs, by the name of its port.
connectPort :: Node -> String -> IO Stream
connectPort n name = case lookup name (nodePorts n) of
  Just p -> connect "127.0.0.1" p maxRecordPayloadSize []
  Nothing -> throwIO (userError ("no port " ++ name))

stopNode :: Node -> IO ()
stopNode n = timed ("stop " ++ show (nodeImpl n)) $ do
  mapM_ closeStream [nodeExec n, nodeSched n, nodeAuth n, nodeGateway n]
  terminateProcess (nodeProcess n)
  void (waitForProcess (nodeProcess n))

withNode :: Impl -> FilePath -> FilePath -> Maybe String -> [String] -> (Node -> IO a) -> IO a
withNode impl bin dir coordinator extraArgs = bracket (startNode impl bin dir coordinator extraArgs) stopNode

withTempDir :: String -> (FilePath -> IO a) -> IO a
withTempDir tag act = do
  tmp <- getTemporaryDirectory
  (path, h) <- openTempFile tmp tag
  hClose h
  removeFile path
  createDirectory path
  act path `finally` removePathForcibly path

-- | Stand-ins for the services a database calls: a coordinator, which
-- receives the shard's introduction and each block's balance deltas, and an
-- auth server, which receives each block's key changes.
data FakePeers = FakePeers
  { coordinatorAddress :: String
  , authServerAddress :: String
  , shardCards :: IORef [ShardCard]
  , transferChunks :: IORef [NativeTokensTransferredChunk]
  , keyChangeChunks :: IORef [KeyChangeChunk]
  }

withFakePeers :: (FakePeers -> IO a) -> IO a
withFakePeers act = do
  cards <- newIORef []
  transfers <- newIORef []
  keyChanges <- newIORef []
  addr <- resolveBindAddr "127.0.0.1" 0
  let record ref x = atomicModifyIORef' ref (\xs -> (x : xs, ()))
      coordinator =
        schedDb1Service
          SchedDb1
            { scheddb_intro_shard = \card -> Now <$> record cards card
            , scheddb_native_tokens_transferred_chunk = \chunk -> Now <$> record transfers chunk
            }
      authServer =
        authDB1Service
          AuthDB1 {authdb_forward_key_changes_chunk = \chunk -> Now <$> record keyChanges chunk}
  bracket (listen addr maxRecordPayloadSize (\_ -> pure [coordinator])) stopListener $ \cl ->
    bracket (listen addr maxRecordPayloadSize (\_ -> pure [authServer])) stopListener $ \al ->
      act
        FakePeers
          { coordinatorAddress = "127.0.0.1:" ++ show (listenerPort cl)
          , authServerAddress = "127.0.0.1:" ++ show (listenerPort al)
          , shardCards = cards
          , transferChunks = transfers
          , keyChangeChunks = keyChanges
          }

