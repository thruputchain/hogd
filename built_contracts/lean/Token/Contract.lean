import Thruput.Host

/-! A fixed-supply token. -/

namespace Token
open Thruput

variable {m : Type → Type} [Monad m] [Host m]

/-- Mints the whole supply to the caller, once. -/
@[specialize] def init (supply : UInt64) : m Unit := do
  let owner ← Host.sender
  Host.claim .supply supply
  Host.credit (.balance owner) supply

@[specialize] def transfer (to : Address) (amount : UInt64) : m Unit := do
  let owner ← Host.sender
  let balance ← Host.read (.balance owner)
  if balance < amount then Host.revert
  Host.debit (.balance owner) amount
  Host.credit (.balance to) amount

@[specialize] def balanceOf (owner : Address) : m UInt64 :=
  Host.read (.balance owner)

@[specialize] def totalSupply : m UInt64 :=
  Host.read .supply

end Token
