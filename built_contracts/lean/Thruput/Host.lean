/-! The chain as a contract sees it. -/

namespace Thruput

abbrev addressSize : Nat := 32

abbrev Address := { bytes : ByteArray // bytes.size = addressSize }

inductive Slot where
  | supply
  | balance (owner : Address)
deriving DecidableEq

/-- What a contract may do. `Thruput.Guest` implements it with syscalls and
`Thruput.Model` with a pure state, so the code proved is the code compiled. -/
class Host (m : Type → Type) where
  sender : m Address
  /-- A slot's value, 0 if it was never written. -/
  read : Slot → m UInt64
  /-- Writes a slot that was never written, and reverts if it was. At most one
  transaction in a block can claim a slot. -/
  claim : Slot → UInt64 → m Unit
  credit : Slot → UInt64 → m Unit
  /-- Check first that the slot holds `amount`: the chain only rejects a
  transaction whose net change takes a slot below zero. -/
  debit : Slot → UInt64 → m Unit
  /-- Ends the call and undoes its writes. -/
  revert : m Unit

end Thruput
