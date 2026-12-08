import Lean
/-!
String literals meet rule patterns. A rule marked `@[rewrite ↓]` whose key is `String.ofList`
matches a string literal as `String.ofList` of its characters, also where the key argument reduces
to a literal, and a literal at any other position of a pattern meets a `String.ofList` (or `Nat.zero`,
`Nat.succ`) pattern in that form. Each case is shown by the weak head normal form that the
elaborator (`whnf`) and the kernel (`Kernel.whnf`) compute with and without the rule.
-/
namespace RewriteRulesStringLitTest
open Lean Meta

def withRules (rules : Array Name) (x : MetaM α) : MetaM α :=
  withReader (fun ctx => { ctx with rewriteSet? := some rules }) x

/-- The whnf of `e` without and with the rules, by the elaborator and by the kernel. -/
def both (rules : Array Name) (e : Expr) : MetaM Unit := do
  let env ← getEnv
  let k (rs : Array Name) : MetaM Expr := match Kernel.whnf env {} e rs with
    | .ok r => pure r
    | .error ex => throwError "kernel: {← ex.toMessageData {} |>.toString}"
  logInfo m!"elab: {← withRules #[] (whnf e)} / {← withRules rules (whnf e)}\n\
    kernel: {← k #[]} / {← k rules}"

/-! ## The key `String.ofList` meets a literal -/

def toList' (s : String) : List Char := s.toList ++ []
@[rewrite ↓] theorem toList'_ofList (l : List Char) : toList' (String.ofList l) = l := by
  simp [toList']

/--
info: elab: "ab".toList ++ [] / ['a', 'b']
kernel: "ab".toList ++ [] / ['a', 'b']
-/
#guard_msgs in
run_meta both #[``toList'_ofList] (mkApp (mkConst ``toList') (mkStrLit "ab"))

-- the key argument reduces to a literal first
def s : String := "ab"

/--
info: elab: s.toList ++ [] / ['a', 'b']
kernel: s.toList ++ [] / ['a', 'b']
-/
#guard_msgs in
run_meta both #[``toList'_ofList] (mkApp (mkConst ``toList') (mkConst ``s))

-- an argument that reduces to the constructor `String.ofByteArray` meets no rule
/--
info: elab: ("a" ++ "b").toList ++ [] / ("a" ++ "b").toList ++ []
kernel: ("a" ++ "b").toList ++ [] / ("a" ++ "b").toList ++ []
-/
#guard_msgs in
run_meta both #[``toList'_ofList] (← mkAppM ``toList' #[← mkAppM ``HAppend.hAppend #[mkStrLit "a", mkStrLit "b"]])

/-! ## A pattern below the key meets a literal -/

def firstTwo (s : String) : List Char := s.toList.take 2
@[rewrite ↓] theorem firstTwo_cons (a b : Char) (l : List Char) :
    firstTwo (String.ofList (a :: b :: l)) = [a, b] := by
  simp [firstTwo]

/--
info: elab: List.take 2 "abc".toList / ['a', 'b']
kernel: List.take 2 "abc".toList / ['a', 'b']
-/
#guard_msgs in
run_meta both #[``firstTwo_cons] (mkApp (mkConst ``firstTwo) (mkStrLit "abc"))

-- the empty literal is `String.ofList []` and meets no `List.cons` pattern
/--
info: elab: List.take 2 "".toList / List.take 2 "".toList
kernel: List.take 2 "".toList / List.take 2 "".toList
-/
#guard_msgs in
run_meta both #[``firstTwo_cons] (mkApp (mkConst ``firstTwo) (mkStrLit ""))

-- a literal at a position other than the key
def cat (a b : String) : List Char := (a ++ b).toList
@[rewrite ↓] theorem cat_ofList (a b : List Char) : cat (String.ofList a) (String.ofList b) = a ++ b := by
  simp [cat]

/--
info: elab: ("a" ++ "b").toList / ['a'] ++ ['b']
kernel: ("a" ++ "b").toList / ['a'] ++ ['b']
-/
#guard_msgs in
run_meta both #[``cat_ofList] (mkApp2 (mkConst ``cat) (mkStrLit "a") (mkStrLit "b"))

-- a `Nat` literal below the key meets `Nat.succ`
def drop2 (n : Nat) : List Nat := [n - 2]
@[rewrite ↓] theorem drop2_succ (n : Nat) : drop2 n.succ.succ = [n] := by simp [drop2]

/--
info: elab: [5 - 2] / [3]
kernel: [5 - 2] / [3]
-/
#guard_msgs in
run_meta both #[``drop2_succ] (mkApp (mkConst ``drop2) (mkRawNatLit 5))

/-! ## The kernel checks through a kernel-only rule -/

theorem toList_ofList (l : List Char) : (String.ofList l).toList = l := String.toList_ofList
attribute [rewrite ↓ kernel] toList_ofList

def long : String := "E1F1E1T1F1T2F2T1E2;E1F1E1T1F1T2F2T1E2;E1F1E1T1F1T2F2T1E2;E1F1E1T1F1T2F2T1E2;E1F1E1T1F1T2F2T1E2"

rewrite_rules toList_ofList in
example : long.toList.length = 94 := by decide +kernel

end RewriteRulesStringLitTest
