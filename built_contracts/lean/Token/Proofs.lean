import Thruput.Model
import Token.Contract

/-! Balances always add up to the supply. -/

namespace Token
open Thruput Model

def balance (st : Storage) (a : Address) : Nat := value st (.balance a)

/-- `holders` hold everything, and it adds up to the supply. -/
structure BackedBy (st : Storage) (holders : List Address) : Prop where
  nodup : holders.Nodup
  rest : ∀ a, a ∉ holders → balance st a = 0
  sum : (holders.map (balance st)).sum = value st .supply

def Backed (st : Storage) : Prop := ∃ holders, BackedBy st holders

/-- Storage reachable from empty by successful calls, from any senders. -/
inductive Reachable : Storage → Prop
  | empty : Reachable fun _ => none
  | init : Reachable st → (init supply : Model Unit) sender st = some ((), st') → Reachable st'
  | transfer : Reachable st → (transfer to amount : Model Unit) sender st = some ((), st') →
      Reachable st'

private theorem sum_congr {f g : Address → Nat} :
    ∀ {l : List Address}, (∀ b ∈ l, f b = g b) → (l.map f).sum = (l.map g).sum
  | [], _ => rfl
  | a :: l, h => by
    have ih := sum_congr (l := l) fun b hb => h b (List.mem_cons_of_mem _ hb)
    simp only [List.map_cons, List.sum_cons, h a List.mem_cons_self, ih]

/-- Changing one account changes the sum by as much. -/
private theorem sum_change {f g : Address → Nat} {a : Address} :
    ∀ {l : List Address}, l.Nodup → a ∈ l → (∀ b, b ≠ a → g b = f b) →
      (l.map g).sum + f a = (l.map f).sum + g a
  | [], _, h, _ => by cases h
  | b :: l, nodup, mem, same => by
    have ⟨notMem, nodup⟩ := List.nodup_cons.mp nodup
    simp only [List.map_cons, List.sum_cons]
    by_cases hb : b = a
    · subst hb
      have := sum_congr (l := l) (f := g) (g := f) fun c hc =>
        same c fun h => notMem (h ▸ hc)
      omega
    · have mem : a ∈ l := (List.mem_cons.mp mem).resolve_left (Ne.symm hb)
      have := sum_change nodup mem same
      have := same b hb
      omega

private theorem BackedBy.including (h : BackedBy st l) (a : Address) :
    ∃ l', BackedBy st l' ∧ a ∈ l' ∧ ∀ b ∈ l, b ∈ l' := by
  by_cases mem : a ∈ l
  · exact ⟨l, h, mem, fun _ => id⟩
  · refine ⟨a :: l, ⟨List.nodup_cons.mpr ⟨mem, h.nodup⟩, ?_, ?_⟩, List.mem_cons_self,
      fun _ => List.mem_cons_of_mem _⟩
    · exact fun b hb => h.rest b fun h => hb (List.mem_cons_of_mem _ h)
    · simp only [List.map_cons, List.sum_cons, h.rest a mem, h.sum, Nat.zero_add]

/-- `init` succeeds only once, and gives the sender the whole supply. -/
theorem init_spec (h : (init supply : Model Unit) sender st = some ((), st')) :
    st .supply = none ∧ value st' .supply = supply.toNat ∧
    ∀ a, balance st' a = balance st a + if a = sender then supply.toNat else 0 := by
  by_cases fresh : st .supply = none
  · simp [init, bind, Host.sender, Host.claim, Host.credit, fresh] at h
    subst h
    refine ⟨fresh, by simp [value, write], fun a => ?_⟩
    by_cases ha : a = sender <;> simp [balance, value, write, ha]
  · simp [init, bind, Host.sender, Host.claim, fresh] at h

/-- `transfer` needs the sender to hold `amount`, moves exactly that, and leaves
the supply and everyone else's balance alone. -/
theorem transfer_spec (h : (transfer to amount : Model Unit) sender st = some ((), st')) :
    amount.toNat ≤ balance st sender ∧ value st' .supply = value st .supply ∧
    ∀ a, balance st' a = (balance st a - if a = sender then amount.toNat else 0) +
      if a = to then amount.toNat else 0 := by
  by_cases fits : value st (.balance sender) < UInt64.size
  · by_cases short : UInt64.ofNat (value st (.balance sender)) < amount
    · simp [transfer, bind, Host.sender, Host.read, Host.revert, fits, short] at h
    · by_cases enough : amount.toNat ≤ value st (.balance sender)
      · simp [transfer, bind, pure, Host.sender, Host.read, Host.debit, Host.credit, fits,
          short, enough] at h
        subst h
        refine ⟨enough, by simp [value, write], fun a => ?_⟩
        by_cases hs : a = sender <;> by_cases ht : a = to <;>
          simp_all [balance, value, write]
      · simp [transfer, bind, pure, Host.sender, Host.read, Host.debit, fits, short,
          enough] at h
  · simp [transfer, bind, Host.sender, Host.read, fits] at h

private theorem init_backed (backed : Backed st)
    (h : (init supply : Model Unit) sender st = some ((), st')) : Backed st' := by
  obtain ⟨fresh, supply', balances⟩ := init_spec h
  obtain ⟨_, backed⟩ := backed
  obtain ⟨l, backed, mem, _⟩ := backed.including sender
  have change := sum_change (f := balance st) (g := balance st') backed.nodup mem
    fun b hb => by simp [balances, hb]
  have := balances sender
  have := backed.sum
  refine ⟨l, backed.nodup, fun a ha => ?_, ?_⟩
  · have : a ≠ sender := fun h => ha (h ▸ mem)
    simp [balances, this, backed.rest a ha]
  · simp [value, fresh] at *
    omega

private theorem transfer_backed (backed : Backed st)
    (h : (transfer to amount : Model Unit) sender st = some ((), st')) : Backed st' := by
  obtain ⟨enough, supply', balances⟩ := transfer_spec h
  obtain ⟨_, backed⟩ := backed
  obtain ⟨_, backed, memSender, _⟩ := backed.including sender
  obtain ⟨l, backed, memTo, keep⟩ := backed.including to
  have memSender := keep _ memSender
  let debited a := balance st a - if a = sender then amount.toNat else 0
  have debit := sum_change (f := balance st) (g := debited) backed.nodup memSender
    fun b hb => by simp [debited, hb]
  have credit := sum_change (f := debited) (g := balance st') backed.nodup memTo
    fun b hb => by simp [debited, balances, hb]
  have := backed.sum
  refine ⟨l, backed.nodup, fun a ha => ?_, ?_⟩
  · have : a ≠ to := fun h => ha (h ▸ memTo)
    simp [balances, this, backed.rest a ha]
  · simp [debited, balances] at debit credit
    omega

theorem Reachable.backed : Reachable st → Backed st
  | .empty => ⟨[], .nil, fun _ _ => rfl, rfl⟩
  | .init before h => init_backed before.backed h
  | .transfer before h => transfer_backed before.backed h

/-- info: 'Token.Reachable.backed' depends on axioms: [propext, Classical.choice, Quot.sound] -/
#guard_msgs in #print axioms Reachable.backed

end Token
