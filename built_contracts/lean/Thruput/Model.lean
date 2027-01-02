import Thruput.Host

/-! `Host` as a pure function of storage, for proofs. It models one transaction
at a time and assumes storage keys never collide. -/

namespace Thruput

/-- `none` is a slot that was never written. -/
abbrev Storage := Slot → Option Nat

/-- A call from a sender: `none` if it reverts or faults, which undoes it. -/
def Model (α : Type) := Address → Storage → Option (α × Storage)

namespace Model

instance : Monad Model where
  pure a := fun _ st => some (a, st)
  bind x f := fun sender st => (x sender st).bind fun (a, st') => f a sender st'

def value (st : Storage) (s : Slot) : Nat := (st s).getD 0

def write (st : Storage) (s : Slot) (v : Nat) : Storage :=
  fun s' => if s' = s then some v else st s'

instance : Host Model where
  sender := fun sender st => some (sender, st)
  read s := fun _ st =>
    if value st s < UInt64.size then some (.ofNat (value st s), st) else none
  claim s v := fun _ st => if st s = none then some ((), write st s v.toNat) else none
  credit s v := fun _ st => some ((), write st s (value st s + v.toNat))
  debit s v := fun _ st =>
    if v.toNat ≤ value st s then some ((), write st s (value st s - v.toNat)) else none
  revert := fun _ _ => none

end Model
end Thruput
