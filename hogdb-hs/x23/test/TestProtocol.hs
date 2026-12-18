{-# LANGUAGE DataKinds #-}
{-# LANGUAGE DuplicateRecordFields #-}
{-# LANGUAGE NoFieldSelectors #-}
{-# LANGUAGE OverloadedRecordDot #-}
{-# LANGUAGE PatternSynonyms #-}
{-# LANGUAGE TemplateHaskell #-}

-- | Declarations compiled from @test/test.x@.
module TestProtocol (module TestProtocol) where

import X23.Xdr.TH (xdrFile)

$(xdrFile "test/test.x")
