{-# LANGUAGE DataKinds #-}
{-# LANGUAGE DuplicateRecordFields #-}
{-# LANGUAGE NoFieldSelectors #-}
{-# LANGUAGE PatternSynonyms #-}
{-# LANGUAGE TemplateHaskell #-}

-- | The Thruput protocol as hogdb speaks it: the XDR types and RPC programs
-- of the repository's @protocol@ submodule, compiled at build time.
--
-- Nothing in this module is written by hand.  The five specifications named
-- below are the RPC programs hogdb serves or calls; the rest follows from
-- their @%#include@ lines.  See "X23.Xdr.TH" for what each construct of the
-- XDR language becomes.
module Hogd.Protocol
  ( module Hogd.Protocol
  , module X23.Xdr
  ) where

import Hogd.Protocol.TH (execConstants, protocolSpecs, syscallApiConstants)
import X23.Xdr

$( protocolSpecs
     [ "auth_rpc"
     , "db_gateway"
     , "db_sched"
     , "executor_to_db_rpc"
     , "sched_db"
     ]
 )

$(execConstants)

$(syscallApiConstants)
