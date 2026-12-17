{-# LANGUAGE DuplicateRecordFields #-}
{-# LANGUAGE OverloadedRecordDot #-}
{-# LANGUAGE PatternSynonyms #-}

-- | ONC RPC (RFC 5531) over record-marked TCP, interoperable with the C++
-- x23 library.
--
-- A 'Stream' is one connection.  Like an x23 @RpcStream@ it is symmetric:
-- either end may serve programs on it, call the other end over it, or both.
-- One reader thread per stream decodes records in arrival order; calls are
-- dispatched on that thread (see 'Reply'), replies are matched to waiting
-- callers by transaction id.  Outgoing records go through one writer thread
-- per stream, so a slow peer never blocks the reader.
--
-- The behaviour on bad input matches x23's:
--
-- * a record (the sum of its fragments) larger than the stream's message
--   size limit, or one whose header does not decode, fails the connection;
-- * a call for RPC version other than 2 is denied with @RPC_MISMATCH@;
-- * an unknown program gets @PROG_UNAVAIL@, a known program at an unserved
--   version @PROG_MISMATCH@ with the served range, an unknown procedure
--   @PROC_UNAVAIL@;
-- * arguments that do not decode exactly get @GARBAGE_ARGS@;
-- * an exception in a handler gets @SYSTEM_ERR@.
module X23.Rpc.Stream
  ( -- * Streams
    Stream
  , streamPeer
  , defaultMaxMessageSize
  , maxRecordPayloadSize
  , newStream
  , runStream
  , closeStream
  , streamClosed
  , waitStreamClosed
    -- * Calling
  , call
  , RpcError (..)
    -- * Connecting
  , connect
  , connectAddr
  , connectHostPort
  , parseHostPort
  , formatHostPort
    -- * Listening
  , Listener
  , listenerPort
  , listen
  , stopListener
  , resolveBindAddr
  ) where

import Control.Concurrent
import Control.Concurrent.STM
import Control.Exception hiding (Handler)
import Control.Monad
import Data.Bits
import Data.ByteString qualified as BS
import Data.ByteString.Builder qualified as B
import Data.ByteString.Lazy qualified as BL
import Data.IORef
import Data.Map.Strict (Map)
import Data.Map.Strict qualified as M
import Data.Word (Word16)
import Network.Socket qualified as N
import Network.Socket.ByteString qualified as NB
import Network.Socket.ByteString.Lazy qualified as NBL
import GHC.IO.Handle.FD (fdToHandle)
import System.Environment (lookupEnv)
import System.IO (BufferMode (..), Handle, hPutStrLn, hSetBuffering, stderr, stdout)
import System.IO.Unsafe (unsafePerformIO)
import Text.Read (readMaybe)
import X23.Rpc.Msg
import X23.Rpc.Types
import X23.Xdr

-- | The message size limit of a stream unless configured otherwise: 16 MiB
-- (@x23::default_max_message_size@).
defaultMaxMessageSize :: Int
defaultMaxMessageSize = 0x1000000

-- | The most a single-fragment record can carry; no limit may exceed it.
maxRecordPayloadSize :: Int
maxRecordPayloadSize = 0x7fffffff

lastFragment :: Word32
lastFragment = 0x80000000

data RpcError
  = -- | The connection failed before the reply arrived, or had failed already.
    RpcConnectionClosed String
  | -- | The peer answered with something other than success.
    RpcCallFailed String Rpc_msg
  | -- | The reply did not decode.
    RpcBadReply String String
  | -- | The call's record would exceed the stream's message size limit.
    RpcMessageTooLarge String Int Int
  deriving (Show)

instance Exception RpcError where
  displayException = \case
    RpcConnectionClosed what -> what
    RpcCallFailed name msg -> name ++ ": " ++ showStat msg
    RpcBadReply name what -> name ++ ": " ++ what
    RpcMessageTooLarge name size limit ->
      name ++ ": message size " ++ show size ++ " exceeds maximum " ++ show limit

data Stream = Stream
  { sSock :: N.Socket
  , sPeer :: N.SockAddr
  , sMaxMessage :: !Int
  , sServices :: Map (Word32, Word32) Service
  , sPending :: MVar (Maybe (Map Word32 (MVar (Maybe ByteString))))
    -- ^ Callers awaiting replies; 'Nothing' once the stream has failed.
  , sNextXid :: IORef Word32
  , sOutbox :: TQueue BL.ByteString
  , sClosed :: TVar Bool
  , sName :: String
    -- ^ The peer as trace lines name it.
  }

-- | Two handles are equal when they are the same connection.
instance Eq Stream where
  a == b = sClosed a == sClosed b

streamPeer :: Stream -> N.SockAddr
streamPeer = sPeer

-- | Wrap a connected socket.  Nothing happens until 'runStream'.
newStream :: N.Socket -> Int -> [Service] -> IO Stream
newStream sock maxMessage services = do
  when (maxMessage > maxRecordPayloadSize || maxMessage < 0) $
    throwIO $
      RpcMessageTooLarge "max_message_size" maxMessage maxRecordPayloadSize
  peer <- N.getPeerName sock `catch` \(_ :: IOException) -> pure (N.SockAddrInet 0 0)
  fd <- N.unsafeFdSocket sock
  let name = show peer ++ " (fd " ++ show fd ++ ")"
  forM_ traceHandle $ \_ -> do
    local <- (show <$> N.getSocketName sock) `catch` \(_ :: IOException) -> pure "?"
    traceText name ("local address " ++ local)
  pending <- newMVar (Just M.empty)
  xid <- newIORef 0
  outbox <- newTQueueIO
  closed <- newTVarIO False
  pure
    Stream
      { sSock = sock
      , sPeer = peer
      , sMaxMessage = maxMessage
      , sServices = M.fromList [((s.serviceProgram, s.serviceVersion), s) | s <- services]
      , sPending = pending
      , sNextXid = xid
      , sOutbox = outbox
      , sClosed = closed
      , sName = name
      }

--------------------------------------------------------------------------------
-- Tracing

-- | Where trace lines go: the file descriptor named by the environment
-- variable @X23TRACE@, as for the C++ library's @x23::RpcLogger@, or nowhere.
traceHandle :: Maybe Handle
traceHandle = unsafePerformIO $ do
  value <- lookupEnv "X23TRACE"
  case value >>= readMaybe of
    Just (1 :: Int) -> pure (Just stdout)
    Just 2 -> pure (Just stderr)
    Just n | n > 2 -> do
      opened <- try (fdToHandle (fromIntegral n))
      case opened of
        Left (_ :: IOException) -> pure Nothing
        Right h -> Just h <$ hSetBuffering h LineBuffering
    _ -> pure Nothing
{-# NOINLINE traceHandle #-}

traceText :: String -> String -> IO ()
traceText name text =
  forM_ traceHandle $ \h -> hPutStrLn h (name ++ " " ++ text) `catch` \(_ :: IOException) -> pure ()

-- | One line for a message sent or received: the header the C++ logger
-- writes (peer, direction, xid, kind, and the procedure of a call or the
-- status of a failed reply), without the payload.
traceMsg :: Stream -> Bool -> Rpc_msg -> String -> IO ()
traceMsg s amServer msg procedure =
  forM_ traceHandle $ \_ ->
    traceText (sName s) $
      (if amServer == isCall then "==>" else "<==") ++ " xid=" ++ show msg.xid ++ " " ++ kind
  where
    isCall = case msg.body of
      Rpc_msg_body'CALL _ -> True
      _ -> False
    kind
      | isCall = "CALL " ++ procedure
      | isSuccess msg = "REPLY"
      | otherwise = "REPLY FAIL " ++ showStat msg

streamClosed :: Stream -> IO Bool
streamClosed = readTVarIO . sClosed

waitStreamClosed :: Stream -> IO ()
waitStreamClosed s = atomically (readTVar (sClosed s) >>= check)

-- | Fail the stream: wake every waiting caller with an error and shut the
-- connection down.  Idempotent, and safe from any thread.
--
-- The descriptor is not released here but by 'runStream', once its reader
-- and writer have stopped.  A reader that has just found nothing to read is
-- about to wait on the descriptor's number; were the descriptor closed under
-- it, that number could pass to a new connection first, and the old reader
-- would then take that connection's data.
closeStream :: Stream -> IO ()
closeStream s = do
  already <- atomically (swapTVar (sClosed s) True)
  unless already $ do
    waiters <- modifyMVar (sPending s) (\m -> pure (Nothing, maybe [] M.elems m))
    forM_ waiters (\w -> void (tryPutMVar w Nothing))
    -- Ends the reader's wait with an end of stream.
    N.shutdown (sSock s) N.ShutdownBoth `catch` \(_ :: IOException) -> pure ()

enqueue :: Stream -> BL.ByteString -> IO ()
enqueue s rec_ = atomically (writeTQueue (sOutbox s) rec_)

-- | One record: a marker with the last-fragment bit and the length, then
-- the message.
record :: B.Builder -> BL.ByteString
record payload =
  let body = B.toLazyByteString payload
      len = BL.length body
   in B.toLazyByteString (B.word32BE (lastFragment .|. fromIntegral len)) <> body

-- | Run the stream's reader and writer until the connection ends, then
-- release the socket.  Returns when the peer closes, the connection fails,
-- or 'closeStream' is called.  A stream is run once, and nothing may use its
-- socket afterwards.
runStream :: Stream -> IO ()
runStream s = do
  writer <- forkIO (writerLoop s)
  (readerLoop s `catch` \(_ :: IOException) -> pure ())
    `finally` do
      closeStream s
      -- Returns once the writer has stopped, so no thread is left that
      -- could use the descriptor after it is released.
      killThread writer
      N.close (sSock s) `catch` \(_ :: IOException) -> pure ()

writerLoop :: Stream -> IO ()
writerLoop s = loop `catch` \(_ :: IOException) -> closeStream s
  where
    loop = do
      batch <- atomically $ do
        first <- readTQueue (sOutbox s)
        rest <- flushTQueue (sOutbox s)
        pure (first : rest)
      NBL.sendAll (sSock s) (mconcat batch)
      loop

-- | Bytes received but not yet consumed, and a way to get more.
data Input = Input {inBuf :: IORef ByteString, inSock :: N.Socket}

-- Exactly @n@ bytes, or 'Nothing' at end of stream.
readExactly :: Input -> Int -> IO (Maybe ByteString)
readExactly inp n = do
  buf <- readIORef (inBuf inp)
  if BS.length buf >= n
    then do
      let (a, rest) = BS.splitAt n buf
      writeIORef (inBuf inp) rest
      pure (Just a)
    else go [buf] (BS.length buf)
  where
    go acc have
      | have >= n = do
          let whole = BS.concat (reverse acc)
              (a, rest) = BS.splitAt n whole
          writeIORef (inBuf inp) rest
          pure (Just a)
      | otherwise = do
          chunk <- NB.recv (inSock inp) (max 0x10000 (min (n - have) 0x100000))
          if BS.null chunk
            then writeIORef (inBuf inp) BS.empty >> pure Nothing
            else go (chunk : acc) (have + BS.length chunk)

-- One complete record, its fragments joined; 'Nothing' when the connection
-- ended or a record exceeded the limit.
readRecord :: Stream -> Input -> IO (Maybe ByteString)
readRecord s inp = go [] 0
  where
    go frags total =
      readExactly inp 4 >>= \case
        Nothing -> pure Nothing
        Just hdr -> do
          let marker =
                BS.foldl' (\acc b -> (acc `shiftL` 8) .|. fromIntegral b) (0 :: Word32) hdr
              len = fromIntegral (marker .&. complement lastFragment) :: Int
              total' = total + len
          if total' > sMaxMessage s
            then pure Nothing
            else
              readExactly inp len >>= \case
                Nothing -> pure Nothing
                Just frag
                  | marker .&. lastFragment /= 0 ->
                      pure (Just (if null frags then frag else BS.concat (reverse (frag : frags))))
                  | otherwise -> go (frag : frags) total'

readerLoop :: Stream -> IO ()
readerLoop s = do
  buf <- newIORef BS.empty
  let inp = Input buf (sSock s)
      loop =
        readRecord s inp >>= \case
          Nothing -> pure ()
          Just rec_ -> case decodePrefix rec_ of
            Left _ -> pure () -- an undecodable header fails the connection
            Right (msg :: Rpc_msg, rest) -> do
              case msg.body of
                Rpc_msg_body'REPLY _ -> deliverReply s msg.xid rec_
                Rpc_msg_body'CALL cbody -> do
                  traceMsg s True msg (calledName s cbody)
                  dispatch s msg.xid cbody rest
              closed <- streamClosed s
              unless closed loop
  loop

deliverReply :: Stream -> Word32 -> ByteString -> IO ()
deliverReply s xid rec_ = do
  waiter <- modifyMVar (sPending s) $ \case
    Nothing -> pure (Nothing, Nothing)
    Just m -> pure (Just (M.delete xid m), M.lookup xid m)
  -- A reply nobody is waiting for is dropped.
  forM_ waiter (\w -> tryPutMVar w (Just rec_))

-- | A call's procedure for a trace line: by name where this stream serves
-- it, by number otherwise.
calledName :: Stream -> Call_body -> String
calledName s cbody = case M.lookup (cbody.prog, cbody.vers) (sServices s) of
  Just svc -> case M.lookup cbody.proc_ svc.serviceHandlers of
    Just (Handler p _) -> p.procVersionName ++ "::" ++ p.procName
    Nothing -> svc.serviceName ++ "::<proc#" ++ show cbody.proc_ ++ ">"
  Nothing -> "<prog#" ++ show cbody.prog ++ ",vers#" ++ show cbody.vers ++ ">::<proc#" ++ show cbody.proc_ ++ ">"

-- | Send a reply without a result.
sendReply :: Stream -> Rpc_msg -> IO ()
sendReply s msg = do
  traceMsg s True msg ""
  enqueue s (record (xdrPut msg))

dispatch :: Stream -> Word32 -> Call_body -> ByteString -> IO ()
dispatch s xid cbody args
  | cbody.rpcvers /= 2 = sendMsg (rpcMismatchMsg xid)
  | otherwise = case M.lookup (cbody.prog, cbody.vers) (sServices s) of
      Just svc -> case M.lookup cbody.proc_ svc.serviceHandlers of
        Nothing -> sendMsg (acceptErrorMsg xid Accept_stat'PROC_UNAVAIL)
        Just h -> runHandler s xid h args
      Nothing ->
        case [v | (p, v) <- M.keys (sServices s), p == cbody.prog] of
          [] -> sendMsg (acceptErrorMsg xid Accept_stat'PROG_UNAVAIL)
          versions -> sendMsg (progMismatchMsg xid (minimum versions) (maximum versions))
  where
    sendMsg = sendReply s

runHandler :: Stream -> Word32 -> Handler -> ByteString -> IO ()
runHandler s xid (Handler p impl) argBytes =
  case decodeWith p.procGetArgs argBytes of
    Left _ -> sendReply s (acceptErrorMsg xid Accept_stat'GARBAGE_ARGS)
    Right args -> do
      started <- try (impl args)
      case started of
        Left e -> failure e
        Right (Now r) -> finish r
        Right (Later action) ->
          void . forkIO $
            try action >>= \case
              Left e -> failure e
              Right r -> finish r
  where
    finish r = do
      -- Encoding can fail (a result that breaks a declared bound), so force
      -- the whole record before committing to a successful reply.
      let rec_ = record (xdrPut (successMsg xid) <> p.procPutResult r)
      forced <- try (evaluate (BL.length rec_))
      case forced of
        Left e -> failure e
        Right (_ :: Int64) -> traceMsg s True (successMsg xid) "" >> enqueue s rec_
    failure :: SomeException -> IO ()
    failure e = case fromException e of
      Just (ae :: SomeAsyncException) -> throwIO ae
      Nothing -> do
        hPutStrLn stderr (p.procVersionName ++ "::" ++ p.procName ++ ": " ++ displayException e)
        sendReply s (acceptErrorMsg xid Accept_stat'SYSTEM_ERR)

-- | Call a procedure on the peer and wait for its reply.  Throws 'RpcError'.
-- Safe to use from many threads at once.
call :: Stream -> Procedure a r -> a -> IO r
call s p args = do
  slot <- newEmptyMVar
  xid <- modifyMVar (sPending s) $ \case
    Nothing -> throwIO (RpcConnectionClosed "RPC call on failed file descriptor")
    Just m -> do
      xid <- atomicModifyIORef' (sNextXid s) (\x -> let x' = x + 1 in (x', x'))
      pure (Just (M.insert xid slot m), xid)
  let unregister = modifyMVar_ (sPending s) (pure . fmap (M.delete xid))
      callHeader = callMsg xid p.procProgram p.procVersion p.procNumber
      rec_ = record (xdrPut callHeader <> p.procPutArgs args)
      size = fromIntegral (BL.length rec_) - 4 :: Int
  flip onException unregister $ do
    when (size > sMaxMessage s) $ throwIO (RpcMessageTooLarge p.procName size (sMaxMessage s))
    traceMsg s False callHeader (p.procVersionName ++ "::" ++ p.procName)
    enqueue s rec_
    takeMVar slot >>= \case
      Nothing -> throwIO (RpcConnectionClosed (p.procName ++ ": RPC connection closed before reply"))
      Just reply -> case decodePrefix reply of
        Left (XdrError e) -> throwIO (RpcBadReply p.procName e)
        Right (msg, rest) -> do
          traceMsg s False msg ""
          if not (isSuccess msg)
            then throwIO (RpcCallFailed p.procName msg)
            else case decodeWith p.procGetResult rest of
              Left (XdrError e) -> throwIO (RpcBadReply p.procName e)
              Right r -> pure r

--------------------------------------------------------------------------------
-- Connecting and listening

setNoDelay :: N.Socket -> IO ()
setNoDelay sock = N.setSocketOption sock N.NoDelay 1 `catch` \(_ :: IOException) -> pure ()

-- | Connect to @host:port@ (names are resolved) and start the stream.  The
-- stream serves the given services to the peer, if any.
connect :: String -> Word16 -> Int -> [Service] -> IO Stream
connect host port maxMessage services = do
  let hints = N.defaultHints {N.addrSocketType = N.Stream}
  addrs <- N.getAddrInfo (Just hints) (Just host) (Just (show port))
  case addrs of
    [] -> throwIO (userError ("cannot resolve " ++ host))
    (a : _) -> connectAddr (N.addrAddress a) maxMessage services

-- | Split @host:port@ at its last colon; an IPv6 host may be bracketed.
-- 'Nothing' without a colon, or with nothing before it.
parseHostPort :: String -> Maybe (String, String)
parseHostPort s = case break (== ':') (reverse s) of
  (_, []) -> Nothing
  (revPort, _ : revHost)
    | null revHost -> Nothing
    | otherwise ->
        let host = reverse revHost
            unbracketed = case host of
              '[' : rest | not (null rest), last rest == ']' -> init rest
              _ -> host
         in Just (unbracketed, reverse revPort)

-- | The inverse of 'parseHostPort': an IPv6 literal is bracketed.
formatHostPort :: String -> Word16 -> String
formatHostPort host port
  | ':' `elem` host = "[" ++ host ++ "]:" ++ show port
  | otherwise = host ++ ":" ++ show port

-- | Connect to an address written as @host:port@.
connectHostPort :: String -> Int -> [Service] -> IO Stream
connectHostPort hostPort maxMessage services = case parseHostPort hostPort of
  Nothing -> throwIO (userError ("cannot parse address " ++ hostPort))
  Just (host, port) -> do
    let hints = N.defaultHints {N.addrSocketType = N.Stream}
    addrs <- N.getAddrInfo (Just hints) (Just host) (Just port)
    case addrs of
      [] -> throwIO (userError ("cannot resolve " ++ hostPort))
      (a : _) -> connectAddr (N.addrAddress a) maxMessage services

connectAddr :: N.SockAddr -> Int -> [Service] -> IO Stream
connectAddr addr maxMessage services = do
  let family = case addr of
        N.SockAddrInet {} -> N.AF_INET
        N.SockAddrInet6 {} -> N.AF_INET6
        N.SockAddrUnix {} -> N.AF_UNIX
  sock <- N.socket family N.Stream N.defaultProtocol
  (N.connect sock addr >> setNoDelay sock) `onException` N.close sock
  s <- newStream sock maxMessage services
  _ <- forkIO (runStream s)
  pure s

data Listener = Listener
  { lSock :: N.Socket
  , lPort :: !Word16
  , lThread :: ThreadId
  , lStreams :: MVar (Map Int Stream)
  }

listenerPort :: Listener -> Word16
listenerPort = lPort

-- | A numeric address to bind to; names are not resolved.
resolveBindAddr :: String -> Word16 -> IO N.SockAddr
resolveBindAddr host port = do
  let hints =
        N.defaultHints
          { N.addrFlags = [N.AI_NUMERICHOST, N.AI_NUMERICSERV, N.AI_PASSIVE]
          , N.addrSocketType = N.Stream
          }
  addrs <- N.getAddrInfo (Just hints) (Just host) (Just (show port))
  case addrs of
    [] -> throwIO (userError ("cannot parse bind address " ++ host))
    (a : _) -> pure (N.addrAddress a)

-- | Listen on an address (port 0 picks a free port) and serve every
-- connection.  The callback runs once per accepted connection, before any
-- of its records are read, and returns the services to offer on it; it also
-- receives the stream, over which the server may call the peer back.
listen :: N.SockAddr -> Int -> (Stream -> IO [Service]) -> IO Listener
listen addr maxMessage configure = do
  let family = case addr of
        N.SockAddrInet {} -> N.AF_INET
        N.SockAddrInet6 {} -> N.AF_INET6
        N.SockAddrUnix {} -> N.AF_UNIX
  sock <- N.socket family N.Stream N.defaultProtocol
  flip onException (N.close sock) $ do
    N.setSocketOption sock N.ReuseAddr 1
    N.bind sock addr
    caps <- getNumCapabilities
    N.listen sock (5 + caps)
  port <-
    N.getSocketName sock >>= \case
      N.SockAddrInet p _ -> pure (fromIntegral p)
      N.SockAddrInet6 p _ _ _ -> pure (fromIntegral p)
      _ -> pure 0
  streams <- newMVar M.empty
  counter <- newIORef (0 :: Int)
  let accept = forever $ do
        (conn, _) <- N.accept sock
        setNoDelay conn
        void . forkIO $ do
          -- The services depend on the stream, and the stream is built with
          -- its services: tie the knot through a placeholder stream.  Until
          -- the stream runs, the socket is this thread's to release.
          prepared <- try $ do
            bare <- newStream conn maxMessage []
            services <- configure bare
            pure bare {sServices = M.fromList [((v.serviceProgram, v.serviceVersion), v) | v <- services]}
          case prepared of
            Left (_ :: SomeException) -> N.close conn `catch` \(_ :: IOException) -> pure ()
            Right s -> do
              key <- atomicModifyIORef' counter (\n -> (n + 1, n))
              modifyMVar_ streams (pure . M.insert key s)
              runStream s `finally` modifyMVar_ streams (pure . M.delete key)
  thread <- forkIO (accept `catch` \(_ :: IOException) -> pure ())
  pure Listener {lSock = sock, lPort = port, lThread = thread, lStreams = streams}

-- | Stop accepting and fail every connection accepted so far.
stopListener :: Listener -> IO ()
stopListener l = do
  killThread (lThread l)
  N.close (lSock l) `catch` \(_ :: IOException) -> pure ()
  open <- readMVar (lStreams l)
  mapM_ closeStream (M.elems open)
