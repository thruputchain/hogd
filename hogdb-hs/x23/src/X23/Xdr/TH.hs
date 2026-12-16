{-# LANGUAGE TemplateHaskell #-}

-- | Compile an XDR specification into Haskell declarations at compile time.
--
-- > {-# LANGUAGE DataKinds, DuplicateRecordFields, NoFieldSelectors,
-- >              OverloadedRecordDot, PatternSynonyms, TemplateHaskell #-}
-- > module Protocol.Types where
-- > import X23.Xdr.TH
-- > $(xdrFile "protocol/types.x")
--
-- A specification that @%#include@s another needs the Haskell module compiled
-- from that other specification in scope: generated code refers to imported
-- types and their codecs by name.
--
-- = What is generated
--
-- [@const k = 3;@] @k :: Num a => a@.
--
-- [@enum E { A = 0, kB = 1 };@] @newtype E = E Int32@ with bidirectional
-- pattern synonyms @E'A@ and @E'kB@.  The newtype is deliberate: x23 decodes
-- any 32-bit value into an enum, and a faithful peer must carry unknown
-- values through unchanged.
--
-- [@struct S { T a; U b; };@] @data S = S { a :: !T, b :: !U }@, an 'Xdr'
-- instance, and a 'SetField' instance per field (records share field names,
-- so the modules that splice these use @DuplicateRecordFields@,
-- @NoFieldSelectors@ and @OverloadedRecordDot@).
--
-- [@union U switch (E d) { case A: T x; case kB: void; default: void; };@]
-- @data U = U'A !T | U'kB | U'default !E@: one constructor per case label,
-- named after the label, plus @U'default@ carrying the discriminant.
-- @disc_U@ returns a value's discriminant.
--
-- [@typedef T Name\<n\>;@] @type Name = Vector T@.  Opaque data and strings
-- are 'ByteString', optional data is 'Maybe', arrays are 'Vector'.
--
-- Every named type @T@ also gets @put_T :: T -> Builder@ and
-- @get_T :: Get T@, which is what carries the length bounds of typedefs, and
-- @def_T :: T@, the value a value-initialised C++ object of the type holds:
-- zero numbers, empty vectors, absent optionals, zero-filled fixed opaques.
--
-- [@program P { version V { R p(A, B) = 1; } = 1; } = 99;@]
-- @v'p :: Procedure (A, B) R@ for clients, a record @V@ with one handler
-- field per procedure, and @vService :: V -> Service@ for servers.
module X23.Xdr.TH
  ( xdrFile
  , xdrSource
  , hsTypeName
  , hsTagName
  ) where

import Control.Monad (forM, unless, when)
import Data.Char (isUpper, toLower, toUpper)
import Data.List (nub)
import Data.Map.Strict (Map)
import Data.Map.Strict qualified as M
import Data.Maybe (mapMaybe)
import Data.Set (Set)
import Data.Set qualified as S
import Language.Haskell.TH
import Language.Haskell.TH.Syntax (addDependentFile)
import System.IO
import X23.Rpc.Types
import X23.Xdr
import X23.Xdr.Syntax

-- | Compile the specification in a file.  Relative paths are resolved
-- against the directory the compiler runs in (the package root under cabal).
xdrFile :: FilePath -> Q [Dec]
xdrFile path = do
  addDependentFile path
  src <- runIO $ withFile path ReadMode $ \h -> do
    hSetEncoding h utf8
    s <- hGetContents h
    length s `seq` pure s
  xdrSource path src

-- | Compile specification text; the first argument names it in errors.
xdrSource :: String -> String -> Q [Dec]
xdrSource name src = case parseSpec src of
  Left err -> fail (name ++ ": " ++ err)
  Right spec -> genSpec name spec

--------------------------------------------------------------------------------
-- Names

capitalize, uncapitalize :: String -> String
capitalize (c : cs) = toUpper c : cs
capitalize [] = []
uncapitalize (c : cs) = toLower c : cs
uncapitalize [] = []

-- | The Haskell type for an XDR type name.
hsTypeName :: String -> String
hsTypeName = capitalize

-- | The pattern synonym for a tag of an enum: @Enum'tag@, mirroring the
-- scoped @Enum::tag@ of the C++ bindings (tags of different enums may share
-- a name).
hsTagName :: String -> String -> String
hsTagName enum tag = hsTypeName enum ++ "'" ++ tag

tagN :: String -> String -> Name
tagN enum tag = mkName (hsTagName enum tag)

tyN, conN, putN, getN, defN, constN, fieldN :: String -> Name
tyN = mkName . hsTypeName
conN = mkName . hsTypeName
defN s = mkName ("def_" ++ s)
putN s = mkName ("put_" ++ s)
getN s = mkName ("get_" ++ s)
constN = mkName . uncapitalize
fieldN = mkName . hsFieldName

hsKeywords :: [String]
hsKeywords =
  [ "case", "class", "data", "default", "deriving", "do", "else", "forall"
  , "foreign", "if", "import", "in", "infix", "infixl", "infixr", "instance"
  , "let", "module", "newtype", "of", "then", "type", "where", "mdo", "rec"
  , "proc", "pattern", "role", "family", "qualified", "as", "hiding"
  ]

hsFieldName :: String -> String
hsFieldName s
  | s' `elem` hsKeywords = s' ++ "_"
  | otherwise = s'
  where
    s' = case s of
      (c : _) | isUpper c -> uncapitalize s
      _ -> s

--------------------------------------------------------------------------------
-- Environment

data Env = Env
  { envValues :: Map String Integer
    -- ^ Constants and enum tags defined in this specification, for array
    -- bounds and numbers.  Constants win over tags; a tag name shared by
    -- several enums resolves to the first.
  , envEnums :: Map String (Map String Integer)
    -- ^ The tags of each enum defined in this specification.
  , envRecursive :: Set String
    -- ^ Structs and unions that contain themselves.
  }

-- Hoist anonymous struct/union/enum types out of declarations, naming them
-- after the enclosing definition and the field.
hoist :: [Definition] -> [Definition]
hoist = concatMap go
  where
    go = \case
      DTypedef d ->
        let (d', extra) = hoistDecl (declNameOr "" d) d
         in extra ++ [DTypedef d']
      DStruct n ds ->
        let (ds', extras) = unzip (map (hoistDecl n) ds)
         in concat extras ++ [DStruct n ds']
      DUnion n ub ->
        let (ub', extra) = hoistUnion n ub
         in extra ++ [DUnion n ub']
      other -> [other]

    declNameOr def = \case
      Decl _ n _ -> n
      DeclVoid -> def

    hoistDecl :: String -> Decl -> (Decl, [Definition])
    hoistDecl _ DeclVoid = (DeclVoid, [])
    hoistDecl parent (Decl t n q) =
      let anon = if null parent || parent == n then n ++ "_t" else parent ++ "_" ++ n
       in case t of
            TAnonEnum tags -> (Decl (TNamed anon) n q, [DEnum anon tags])
            TAnonStruct ds -> (Decl (TNamed anon) n q, go (DStruct anon ds))
            TAnonUnion ub -> (Decl (TNamed anon) n q, go (DUnion anon ub))
            _ -> (Decl t n q, [])

    hoistUnion :: String -> UnionBody -> (UnionBody, [Definition])
    hoistUnion parent ub =
      let (arms, extras) =
            unzip
              [ (arm {armDecl = d'}, extra)
              | arm <- unionArms ub
              , let (d', extra) = hoistDecl parent (armDecl arm)
              ]
       in (ub {unionArms = arms}, concat extras)

buildEnv :: String -> [Definition] -> Q Env
buildEnv file defs = do
  let consts = M.fromList [(n, v) | DConst n v <- defs]
      enums = [(n, ts) | DEnum n ts <- defs]
      allTags = M.fromListWith (\_ old -> old) (reverse (concatMap snd enums))
      -- A tag's value: a number, or the name of a tag of the same enum, a
      -- constant, or a tag of another enum.
      resolve own seen = \case
        VNum n -> Just n
        VId s
          | s `elem` seen -> Nothing
          | Just v <- lookup s own -> resolve own (s : seen) v
          | Just n <- M.lookup s consts -> Just n
          | otherwise -> M.lookup s allTags >>= resolve [] (s : seen)
  resolved <- forM enums $ \(n, ts) -> do
    vals <- forM ts $ \(tag, v) -> case resolve ts [tag] v of
      Just k -> pure (tag, k)
      Nothing ->
        fail (file ++ ": cannot resolve enum tag " ++ n ++ "::" ++ tag ++ " (tags defined by another specification's constants are not supported)")
    pure (n, M.fromList vals)
  let tagValues = M.unionsWith (\old _ -> old) (map snd resolved)
  pure
    Env
      { envValues = M.union consts tagValues
      , envEnums = M.fromList resolved
      , envRecursive = recursiveTypes defs
      }

-- A struct or union is recursive when it can reach itself through the types
-- of its fields.  Only definitions in the same specification can take part:
-- an included specification cannot refer back to this one.
recursiveTypes :: [Definition] -> Set String
recursiveTypes defs = S.fromList [n | n <- aggregates, n `S.member` reach n]
  where
    aggregates = [n | DStruct n _ <- defs] ++ [n | DUnion n _ <- defs]
    edges :: Map String [String]
    edges =
      M.fromList $
        [(n, concatMap declRefs ds) | DStruct n ds <- defs]
          ++ [(n, concatMap (declRefs . armDecl) (unionArms ub)) | DUnion n ub <- defs]
          ++ [(n, declRefs d) | DTypedef d@(Decl _ n _) <- defs]
    declRefs = \case
      Decl (TNamed t) _ _ -> [t]
      _ -> []
    reach start = go S.empty (M.findWithDefault [] start edges)
      where
        go seen [] = seen
        go seen (x : xs)
          | x `S.member` seen = go seen xs
          | otherwise = go (S.insert x seen) (M.findWithDefault [] x edges ++ xs)

--------------------------------------------------------------------------------
-- Types and codecs of declarations

litInteger :: Integer -> Exp
litInteger n
  | n < 0 = AppE (VarE 'negate) (LitE (IntegerL (negate n)))
  | otherwise = LitE (IntegerL n)

-- A numeric bound or program number: a literal, a local constant's value, or
-- a reference to a constant imported from another specification.
valueExp :: Env -> Value -> Exp
valueExp env = \case
  VNum n -> litInteger n
  VId s -> case M.lookup s (envValues env) of
    Just n -> litInteger n
    Nothing -> VarE (constN s)

scalarType :: String -> TypeSpec -> Q (Type, Exp, Exp)
scalarType ctx t = (\(ty, p, g, _) -> (ty, p, g)) <$> scalarTypeD ctx t

-- As 'scalarType', with an expression for the type's zero value.
scalarTypeD :: String -> TypeSpec -> Q (Type, Exp, Exp, Exp)
scalarTypeD ctx = \case
  TInt -> pure (ConT ''Int32, VarE 'putInt32, VarE 'getInt32, zero)
  TUInt -> pure (ConT ''Word32, VarE 'putWord32, VarE 'getWord32, zero)
  THyper -> pure (ConT ''Int64, VarE 'putInt64, VarE 'getInt64, zero)
  TUHyper -> pure (ConT ''Word64, VarE 'putWord64, VarE 'getWord64, zero)
  TBool -> pure (ConT ''Bool, VarE 'putBool, VarE 'getBool, ConE 'False)
  TFloat -> pure (ConT ''Float, VarE 'putFloat, VarE 'getFloat, zero)
  TDouble -> pure (ConT ''Double, VarE 'putDouble, VarE 'getDouble, zero)
  TNamed s -> pure (ConT (tyN s), VarE (putN s), VarE (getN s), VarE (defN s))
  TQuadruple -> fail (ctx ++ ": quadruple is not supported")
  TOpaque -> fail (ctx ++ ": opaque must be an array or a vector")
  TString -> fail (ctx ++ ": string must be a vector")
  _ -> fail (ctx ++ ": internal error: anonymous type was not hoisted")
  where
    zero = LitE (IntegerL 0)

-- The Haskell type of a declaration and expressions for its encoder
-- (@a -> Builder@) and decoder (@Get a@).
declCodec :: Env -> String -> Decl -> Q (Type, Exp, Exp)
declCodec env ctx d = (\(ty, p, g, _) -> (ty, p, g)) <$> declCodecD env ctx d

-- As 'declCodec', with an expression for the declaration's zero value: what
-- a value-initialised C++ object of the type holds.
declCodecD :: Env -> String -> Decl -> Q (Type, Exp, Exp, Exp)
declCodecD _ ctx DeclVoid = fail (ctx ++ ": internal error: void declaration has no codec")
declCodecD env ctx (Decl t n q) = case (t, q) of
  (TOpaque, QArray v) -> do
    let len = valueExp env v
    pure
      ( ConT ''ByteString
      , AppE (VarE 'putFixedOpaque) len
      , AppE (VarE 'getFixedOpaque) len
      , VarE 'zeroBytes `AppE` len
      )
  (TOpaque, QVec mb) -> bytes mb
  (TString, QVec mb) -> bytes mb
  (TOpaque, _) -> fail (here ++ ": opaque must be an array or a vector")
  (TString, _) -> fail (here ++ ": string must be a vector")
  (_, QScalar) -> scalarTypeD here t
  (_, QPtr) -> do
    (ty, p, g, _) <- scalarTypeD here t
    pure (AppT (ConT ''Maybe) ty, AppE (VarE 'putOptional) p, AppE (VarE 'getOptional) g, ConE 'Nothing)
  (_, QArray v) -> do
    (ty, p, g, dflt) <- scalarTypeD here t
    let len = valueExp env v
    pure
      ( AppT (ConT ''Vector) ty
      , VarE 'putFixedArray `AppE` len `AppE` p
      , VarE 'getFixedArray `AppE` len `AppE` g
      , VarE 'zeroArray `AppE` len `AppE` dflt
      )
  (_, QVec mb) -> do
    (ty, p, g, _) <- scalarTypeD here t
    let b = bound mb
    pure
      ( AppT (ConT ''Vector) ty
      , VarE 'putVarArray `AppE` b `AppE` p
      , VarE 'getVarArray `AppE` b `AppE` g
      , VarE 'mempty
      )
  where
    here = ctx ++ "." ++ n
    bound = maybe (VarE 'noBound) (valueExp env)
    bytes mb =
      let b = bound mb
       in pure (ConT ''ByteString, AppE (VarE 'putVarOpaque) b, AppE (VarE 'getVarOpaque) b, VarE 'mempty)

strict :: Type -> BangType
strict ty = (Bang NoSourceUnpackedness SourceStrict, ty)

derivStock :: [Name] -> DerivClause
derivStock classes = DerivClause Nothing (map ConT classes)

-- @put_T = xdrPut@ and @get_T = xdrGet@ for a type with an 'Xdr' instance.
namedCodecs :: String -> [Dec]
namedCodecs n =
  [ SigD (putN n) (AppT (AppT ArrowT (ConT (tyN n))) (ConT ''Builder))
  , ValD (VarP (putN n)) (NormalB (VarE 'xdrPut)) []
  , SigD (getN n) (AppT (ConT ''Get) (ConT (tyN n)))
  , ValD (VarP (getN n)) (NormalB (VarE 'xdrGet)) []
  ]

-- @def_T :: T@.
defaultDecl :: String -> Exp -> [Dec]
defaultDecl n e =
  [ SigD (defN n) (ConT (tyN n))
  , ValD (VarP (defN n)) (NormalB e) []
  ]

wrapRecursive :: Env -> String -> Exp -> Exp
wrapRecursive env n e
  | n `S.member` envRecursive env = AppE (VarE 'recursive) e
  | otherwise = e

mappendAll :: [Exp] -> Exp
mappendAll [] = VarE 'mempty
mappendAll es = foldr1 (\a b -> InfixE (Just a) (VarE '(<>)) (Just b)) es

-- @f <$> g1 <*> g2 ...@, or @pure f@ with no arguments.
applicative :: Exp -> [Exp] -> Exp
applicative f [] = AppE (VarE 'pure) f
applicative f (g : gs) =
  foldl
    (\acc x -> InfixE (Just acc) (VarE '(<*>)) (Just x))
    (InfixE (Just f) (VarE '(<$>)) (Just g))
    gs

--------------------------------------------------------------------------------
-- Definitions

genSpec :: String -> Spec -> Q [Dec]
genSpec file spec = do
  let defs = hoist (specDefs spec)
      names = map definitionName defs
      dups = nub [n | n <- names, length (filter (== n) names) > 1]
  unless (null dups) $ fail (file ++ ": duplicate definitions: " ++ show dups)
  env <- buildEnv file defs
  concat <$> mapM (genDef file env) defs

genDef :: String -> Env -> Definition -> Q [Dec]
genDef file env = \case
  DConst n v -> genConst n v
  DEnum n tags -> genEnum file env n tags
  DStruct n ds -> genStruct file env n ds
  DUnion n ub -> genUnion file env n ub
  DTypedef d -> genTypedef file env d
  DProgram p -> genProgram file env p

genConst :: String -> Integer -> Q [Dec]
genConst n v = do
  a <- newName "a"
  pure
    [ SigD (constN n) (ForallT [PlainTV a SpecifiedSpec] [AppT (ConT ''Num) (VarT a)] (VarT a))
    , ValD (VarP (constN n)) (NormalB (litInteger v)) []
    ]

genEnum :: String -> Env -> String -> [(String, Value)] -> Q [Dec]
genEnum file env n tags = do
  resolved <- forM tags $ \(tag, _) -> case M.lookup n (envEnums env) >>= M.lookup tag of
    Just v -> pure (tag, v)
    Nothing -> fail (file ++ ": cannot resolve the value of enum tag " ++ tag)
  let ty = ConT (tyN n)
      con = conN n
      newtypeDec =
        NewtypeD [] (tyN n) [] Nothing (NormalC con [(Bang NoSourceUnpackedness NoSourceStrictness, ConT ''Int32)])
          [derivStock [''Eq, ''Ord]]
      pats =
        concat
          [ [ PatSynSigD (tagN n tag) ty
            , PatSynD (tagN n tag) (PrefixPatSyn []) ImplBidir (ConP con [] [LitP (IntegerL v)])
            ]
          | (tag, v) <- resolved
          ]
      table = ListE [TupE [Just (litInteger v), Just (LitE (StringL (hsTagName n tag)))] | (tag, v) <- resolved]
  p <- newName "p"
  v <- newName "v"
  let showInst =
        InstanceD Nothing [] (AppT (ConT ''Show) ty)
          [ FunD 'showsPrec
              [ Clause [VarP p, ConP con [] [VarP v]]
                  (NormalB (VarE 'showsEnum `AppE` LitE (StringL (hsTypeName n)) `AppE` table `AppE` VarE p `AppE` VarE v))
                  []
              ]
          ]
      xdrInst =
        InstanceD Nothing [] (AppT (ConT ''Xdr) ty)
          [ FunD 'xdrPut [Clause [ConP con [] [VarP v]] (NormalB (AppE (VarE 'putInt32) (VarE v))) []]
          , ValD (VarP 'xdrGet) (NormalB (InfixE (Just (ConE con)) (VarE '(<$>)) (Just (VarE 'getInt32)))) []
          ]
      discInst =
        InstanceD Nothing [] (AppT (ConT ''XdrDisc) ty)
          [ ValD (VarP 'discFromInteger)
              (NormalB (InfixE (Just (ConE con)) (VarE '(.)) (Just (VarE 'fromInteger))))
              []
          , FunD 'discToInteger [Clause [ConP con [] [VarP v]] (NormalB (AppE (VarE 'toInteger) (VarE v))) []]
          ]
  pure ([newtypeDec] ++ pats ++ [showInst, xdrInst, discInst] ++ namedCodecs n ++ defaultDecl n (AppE (ConE con) (LitE (IntegerL 0))))

genStruct :: String -> Env -> String -> [Decl] -> Q [Dec]
genStruct file env n decls = do
  let ctx = file ++ ": struct " ++ n
      fields = [d | d@Decl {} <- decls]
  codecsD <- mapM (declCodecD env ctx) fields
  let codecs = [(ty_, p, g) | (ty_, p, g, _) <- codecsD]
      zeroValue = foldl AppE (ConE (conN n)) [z | (_, _, _, z) <- codecsD]
  vars <- mapM (\d -> newName (hsFieldName (declName d))) fields
  let ty = ConT (tyN n)
      con = conN n
      fieldNames = map (fieldN . declName) fields
      dataDec =
        DataD [] (tyN n) [] Nothing
          [ RecC con [(fn, Bang NoSourceUnpackedness SourceStrict, fty) | (fn, (fty, _, _)) <- zip fieldNames codecs]
          ]
          [derivStock [''Eq, ''Ord, ''Show]]
      putBody = mappendAll [AppE p (VarE v) | (v, (_, p, _)) <- zip vars codecs]
      getBody = wrapRecursive env n (applicative (ConE con) [g | (_, _, g) <- codecs])
      xdrInst =
        InstanceD Nothing [] (AppT (ConT ''Xdr) ty)
          [ FunD 'xdrPut [Clause [ConP con [] (map VarP vars)] (NormalB putBody) []]
          , ValD (VarP 'xdrGet) (NormalB getBody) []
          ]
  new <- newName "new"
  let setters =
        [ InstanceD Nothing []
            (ConT ''SetField `AppT` LitT (StrTyLit (hsFieldName (declName d))) `AppT` ty `AppT` fty)
            [ FunD 'setField
                [ Clause
                    [ VarP new
                    , ConP con [] [if j == i then WildP else VarP v | (j, v) <- zip [0 :: Int ..] vars]
                    ]
                    (NormalB (foldl AppE (ConE con) [VarE (if j == i then new else v) | (j, v) <- zip [0 ..] vars]))
                    []
                ]
            ]
        | (i, d, (fty, _, _)) <- zip3 [0 :: Int ..] fields codecs
        ]
  pure ([dataDec, xdrInst] ++ setters ++ namedCodecs n ++ defaultDecl n zeroValue)

genTypedef :: String -> Env -> Decl -> Q [Dec]
genTypedef file _ DeclVoid = fail (file ++ ": typedef void")
genTypedef file env d@(Decl _ n _) = do
  (ty, p, g, z) <- declCodecD env (file ++ ": typedef") d
  pure $
    [ TySynD (tyN n) [] ty
    , SigD (putN n) (AppT (AppT ArrowT (ConT (tyN n))) (ConT ''Builder))
    , ValD (VarP (putN n)) (NormalB p) []
    , SigD (getN n) (AppT (ConT ''Get) (ConT (tyN n)))
    , ValD (VarP (getN n)) (NormalB g) []
    ]
      ++ defaultDecl n z

-- One alternative of a union: a case label (or the default) and its payload.
data Alt = Alt
  { altCon :: Name
  , altLabel :: Maybe Exp -- ^ The discriminant value; 'Nothing' for default.
  , altPayload :: Maybe (Type, Exp, Exp)
  , altZero :: Maybe Exp -- ^ The payload's zero value, when there is one.
  }

genUnion :: String -> Env -> String -> UnionBody -> Q [Dec]
genUnion file env n ub = do
  let ctx = file ++ ": union " ++ n
      ty = ConT (tyN n)
  (discTy, discPut, discGet, discZero0) <- scalarTypeD ctx (unionDiscType ub)
  let discZero = SigE discZero0 discTy
  when (length (filter armIsDefault (unionArms ub)) > 1) $ fail (ctx ++ ": more than one default arm")
  alts <- fmap concat $ forM (unionArms ub) $ \arm -> do
    payloadD <- case armDecl arm of
      DeclVoid -> pure Nothing
      d -> Just <$> declCodecD env ctx d
    let payload = (\(t, p, g, _) -> (t, p, g)) <$> payloadD
        zeroOf = (\(_, _, _, z) -> z) <$> payloadD
    labelled <- forM (armCases arm) $ \v -> do
      e <- labelExp ctx v
      pure Alt {altCon = mkName (hsTypeName n ++ "'" ++ labelText v), altLabel = Just e, altPayload = payload, altZero = zeroOf}
    let dflt = [Alt {altCon = mkName (hsTypeName n ++ "'default"), altLabel = Nothing, altPayload = payload, altZero = zeroOf} | armIsDefault arm]
    pure (labelled ++ dflt)
  let conNames = map altCon alts
  unless (length (nub conNames) == length conNames) $ fail (ctx ++ ": repeated case label")
  let conDec a =
        NormalC (altCon a) $
          [strict discTy | Nothing <- [altLabel a]] ++ [strict pty | Just (pty, _, _) <- [altPayload a]]
      dataDec = DataD [] (tyN n) [] Nothing (map conDec alts) [derivStock [''Eq, ''Show]]
  d <- newName "d"
  x <- newName "x"
  y <- newName "y"
  let -- Patterns binding the discriminant (default only) and payload.
      altPat a dv pv =
        ConP (altCon a) [] $
          [maybe WildP VarP dv | Nothing <- [altLabel a]] ++ [maybe WildP VarP pv | Just _ <- [altPayload a]]
      discOf a = maybe (VarE d) id (altLabel a)
      putClause a =
        Clause [altPat a (Just d) (Just x)]
          (NormalB (mappendAll (AppE discPut (discOf a) : [AppE p (VarE x) | Just (_, p, _) <- [altPayload a]])))
          []
      discClause a = Clause [altPat a (Just d) Nothing] (NormalB (discOf a)) []
      build a = case altLabel a of
        Just _ -> applicative (ConE (altCon a)) [g | Just (_, _, g) <- [altPayload a]]
        Nothing -> applicative (AppE (ConE (altCon a)) (VarE d)) [g | Just (_, _, g) <- [altPayload a]]
      labelled = [a | a@Alt {altLabel = Just _} <- alts]
      dflt = [a | a@Alt {altLabel = Nothing} <- alts]
      fallback = case dflt of
        (a : _) -> build a
        [] ->
          VarE 'failGet
            `AppE` InfixE
              (Just (LitE (StringL "Bad discriminant ")))
              (VarE '(++))
              ( Just
                  ( InfixE
                      (Just (AppE (VarE 'show) (AppE (VarE 'discToInteger) (VarE d))))
                      (VarE '(++))
                      (Just (LitE (StringL (" deserializing " ++ n))))
                  )
              )
      chain =
        foldr
          ( \a rest ->
              CondE (InfixE (Just (VarE d)) (VarE '(==)) (Just (discOf a))) (build a) rest
          )
          fallback
          labelled
      getBody =
        wrapRecursive env n $
          InfixE (Just discGet) (VarE '(>>=)) (Just (LamE [VarP d] chain))
      xdrInst =
        InstanceD Nothing [] (AppT (ConT ''Xdr) ty)
          [ FunD 'xdrPut (map putClause alts)
          , ValD (VarP 'xdrGet) (NormalB getBody) []
          ]
      discName = mkName ("disc_" ++ n)
      discDecs =
        [ SigD discName (AppT (AppT ArrowT ty) discTy)
        , FunD discName (map discClause alts)
        ]
      -- Order by discriminant, then by payload, as the C++ comparison does.
      payloadClause a = case altPayload a of
        Just _ ->
          Just $
            Clause [altPat a Nothing (Just x), altPat a Nothing (Just y)]
              (NormalB (VarE 'compare `AppE` VarE x `AppE` VarE y))
              []
        Nothing -> Nothing
      cmpPayload = mkName "cmpPayload"
      ordInst =
        InstanceD Nothing [] (AppT (ConT ''Ord) ty)
          [ FunD 'compare
              [ Clause [VarP x, VarP y]
                  ( NormalB
                      ( InfixE
                          (Just (VarE 'compare `AppE` AppE (VarE discName) (VarE x) `AppE` AppE (VarE discName) (VarE y)))
                          (VarE '(<>))
                          (Just (VarE cmpPayload `AppE` VarE x `AppE` VarE y))
                      )
                  )
                  [FunD cmpPayload (mapMaybe payloadClause alts ++ [Clause [WildP, WildP] (NormalB (ConE 'EQ)) []])]
              ]
          ]
  -- The zero value: the arm a zero discriminant selects.  A union with no
  -- such arm has no valid zero value in C++ either (it holds discriminant 0
  -- with no arm, and cannot be encoded); the first arm stands in for it.
  let zeroAlt a = case altLabel a of
        Just _ -> foldl AppE (ConE (altCon a)) [z | Just z <- [altZero a]]
        Nothing -> foldl AppE (AppE (ConE (altCon a)) discZero) [z | Just z <- [altZero a]]
      zeroFallback = case (dflt, alts) of
        (a : _, _) -> zeroAlt a
        ([], a : _) -> zeroAlt a
        ([], []) -> VarE 'undefined
      zeroValue =
        foldr
          (\a rest -> CondE (InfixE (Just discZero) (VarE '(==)) (Just (discOf' a))) (zeroAlt a) rest)
          zeroFallback
          labelled
      discOf' a = maybe discZero id (altLabel a)
  pure ([dataDec, xdrInst] ++ discDecs ++ [ordInst] ++ namedCodecs n ++ defaultDecl n zeroValue)
  where
    labelText = \case
      VId s -> s
      VNum v
        | v < 0 -> "neg" ++ show (negate v)
        | otherwise -> show v

    -- The discriminant value a case label denotes, as an expression of the
    -- discriminant's type.
    labelExp ctx v = case (unionDiscType ub, v) of
      (TBool, VId s)
        | s `elem` ["TRUE", "true"] -> pure (ConE 'True)
        | s `elem` ["FALSE", "false"] -> pure (ConE 'False)
      (TBool, VNum 0) -> pure (ConE 'False)
      (TBool, VNum 1) -> pure (ConE 'True)
      (TBool, _) -> fail (ctx ++ ": bad bool case label")
      (_, VNum k) -> pure (AppE (VarE 'discFromInteger) (litInteger k))
      (TNamed enum, VId s)
        -- A tag of the discriminant's enum, here or in another specification.
        | maybe (not (M.member s (envValues env))) (M.member s) (M.lookup enum (envEnums env)) ->
            pure (ConE (tagN enum s))
      (_, VId s) -> case M.lookup s (envValues env) of
        Just k -> pure (AppE (VarE 'discFromInteger) (litInteger k))
        Nothing -> pure (VarE (constN s))

--------------------------------------------------------------------------------
-- Programs

genProgram :: String -> Env -> Program -> Q [Dec]
genProgram file env prog = fmap concat $ forM (programVersions prog) $ \vers -> do
  let vname = versionName vers
      ctx = file ++ ": version " ++ vname
      progNum = valueExp env (programNumber prog)
      versNum = valueExp env (versionNumber vers)
      procVar p = mkName (uncapitalize vname ++ "'" ++ rpcProcName p)
  procs <- forM (versionProcs vers) $ \p -> do
    args <- mapM (scalarType (ctx ++ "." ++ rpcProcName p)) (rpcProcArgs p)
    res <- case rpcProcResult p of
      Nothing -> pure (TupleT 0, VarE 'putVoid, VarE 'getVoid)
      Just t -> scalarType (ctx ++ "." ++ rpcProcName p) t
    pure (p, args, res)
  descriptors <- fmap concat $ forM procs $ \(p, args, (resTy, resPut, resGet)) -> do
    vars <- mapM (const (newName "a")) args
    let argTy = case args of
          [] -> TupleT 0
          [(t, _, _)] -> t
          _ -> foldl AppT (TupleT (length args)) [t | (t, _, _) <- args]
        argPat = case vars of
          [] -> WildP
          [v] -> VarP v
          _ -> TupP (map VarP vars)
        putArgs = LamE [argPat] (mappendAll [AppE pe (VarE v) | (v, (_, pe, _)) <- zip vars args])
        getArgs = case args of
          [] -> VarE 'getVoid
          [(_, _, g)] -> g
          _ -> applicative (ConE (tupleDataName (length args))) [g | (_, _, g) <- args]
        body =
          RecConE 'Procedure
            [ ('procProgram, progNum)
            , ('procVersion, versNum)
            , ('procNumber, valueExp env (rpcProcNumber p))
            , ('procName, LitE (StringL (rpcProcName p)))
            , ('procVersionName, LitE (StringL vname))
            , ('procPutArgs, putArgs)
            , ('procGetArgs, getArgs)
            , ('procPutResult, resPut)
            , ('procGetResult, resGet)
            ]
    pure
      [ SigD (procVar p) (ConT ''Procedure `AppT` argTy `AppT` resTy)
      , ValD (VarP (procVar p)) (NormalB body) []
      ]
  -- The server side: a record of handlers and a function making a Service.
  let recName = mkName (hsTypeName vname)
      handlerTy args resTy =
        foldr (\(t, _, _) acc -> AppT (AppT ArrowT t) acc) (AppT (ConT ''IO) (AppT (ConT ''Reply) resTy)) args
      recDec =
        DataD [] recName [] Nothing
          [ RecC recName
              [ (fieldN (rpcProcName p), Bang NoSourceUnpackedness NoSourceStrictness, handlerTy args resTy)
              | (p, args, (resTy, _, _)) <- procs
              ]
          ]
          []
  hvars <- mapM (\(p, _, _) -> newName (hsFieldName (rpcProcName p))) procs
  handlers <- forM (zip hvars procs) $ \(h, (p, args, _)) -> do
    vars <- mapM (const (newName "a")) args
    let argPat = case vars of
          [] -> WildP
          [v] -> VarP v
          _ -> TupP (map VarP vars)
    pure (ConE 'Handler `AppE` VarE (procVar p) `AppE` LamE [argPat] (foldl AppE (VarE h) (map VarE vars)))
  let svcName = mkName (uncapitalize vname ++ "Service")
      svcDecs =
        [ SigD svcName (AppT (AppT ArrowT (ConT recName)) (ConT ''Service))
        , FunD svcName
            [ Clause [ConP recName [] (map VarP hvars)]
                (NormalB (VarE 'mkService `AppE` LitE (StringL vname) `AppE` progNum `AppE` versNum `AppE` ListE handlers))
                []
            ]
        ]
  pure (descriptors ++ [recDec] ++ svcDecs)
