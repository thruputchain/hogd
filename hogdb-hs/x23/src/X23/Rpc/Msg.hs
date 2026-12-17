{-# LANGUAGE DataKinds #-}
{-# LANGUAGE DuplicateRecordFields #-}
{-# LANGUAGE NoFieldSelectors #-}
{-# LANGUAGE OverloadedRecordDot #-}
{-# LANGUAGE PatternSynonyms #-}
{-# LANGUAGE TemplateHaskell #-}

-- | The ONC RPC message header (RFC 5531), compiled from the same
-- @rpc_msg.x@ the C++ library uses, plus the replies a server builds.
module X23.Rpc.Msg
  ( module X23.Rpc.Msg
  ) where

import X23.Xdr
import X23.Xdr.TH (xdrFile)

$(xdrFile "../../x23/x23/rpc_msg.x")

-- | No authentication: the only flavour x23 sends or expects.
authNone :: Opaque_auth
authNone = Opaque_auth {flavor = Auth_flavor'AUTH_NONE, body = mempty}

-- | The header of a call.
callMsg :: Word32 -> Word32 -> Word32 -> Word32 -> Rpc_msg
callMsg xid prog vers proc_ =
  Rpc_msg
    { xid = xid
    , body =
        Rpc_msg_body'CALL
          Call_body {rpcvers = 2, prog = prog, vers = vers, proc_ = proc_, cred = authNone, verf = authNone}
    }

accepted :: Word32 -> Accepted_reply_reply_data -> Rpc_msg
accepted xid replyData =
  Rpc_msg
    { xid = xid
    , body = Rpc_msg_body'REPLY (Reply_body'MSG_ACCEPTED Accepted_reply {verf = authNone, reply_data = replyData})
    }

-- | The header of a successful reply; the result follows it.
successMsg :: Word32 -> Rpc_msg
successMsg xid = accepted xid (Accepted_reply_reply_data'SUCCESS mempty)

-- | An accepted call that failed with a status other than @SUCCESS@ or
-- @PROG_MISMATCH@.
acceptErrorMsg :: Word32 -> Accept_stat -> Rpc_msg
acceptErrorMsg xid stat = accepted xid (Accepted_reply_reply_data'default stat)

progMismatchMsg :: Word32 -> Word32 -> Word32 -> Rpc_msg
progMismatchMsg xid low high =
  accepted xid (Accepted_reply_reply_data'PROG_MISMATCH Accepted_reply_reply_data_mismatch_info {low = low, high = high})

-- | The call used an RPC version other than 2.
rpcMismatchMsg :: Word32 -> Rpc_msg
rpcMismatchMsg xid =
  Rpc_msg
    { xid = xid
    , body =
        Rpc_msg_body'REPLY
          (Reply_body'MSG_DENIED (Rejected_reply'RPC_MISMATCH Rejected_reply_mismatch_info {low = 2, high = 2}))
    }

isSuccess :: Rpc_msg -> Bool
isSuccess msg = case msg.body of
  Rpc_msg_body'REPLY (Reply_body'MSG_ACCEPTED a) -> case a.reply_data of
    Accepted_reply_reply_data'SUCCESS _ -> True
    _ -> False
  _ -> False

-- | A short description of a reply's status, as @x23::msg_show_stat@ gives.
showStat :: Rpc_msg -> String
showStat msg = case msg.body of
  Rpc_msg_body'CALL _ -> "CALL"
  Rpc_msg_body'REPLY (Reply_body'MSG_ACCEPTED a) -> case a.reply_data of
    Accepted_reply_reply_data'SUCCESS _ -> "SUCCESS"
    Accepted_reply_reply_data'PROG_MISMATCH m ->
      "PROG_MISMATCH[low=" ++ show m.low ++ ",high=" ++ show m.high ++ "]"
    Accepted_reply_reply_data'default s -> tag (show s)
  Rpc_msg_body'REPLY (Reply_body'MSG_DENIED r) -> case r of
    Rejected_reply'RPC_MISMATCH _ -> "RPC_MISMATCH"
    Rejected_reply'AUTH_ERROR why -> tag (show why)
  where
    -- An enumerator by its own name, without its type's.
    tag shown = case break (== '\'') shown of
      (_, _ : name) -> name
      _ -> shown