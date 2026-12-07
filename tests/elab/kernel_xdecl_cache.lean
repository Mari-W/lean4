import Lean

/-!
Tests the kernel cache across declarations, which the companion `.init.sh` enables with
`LEAN_KERNEL_XDECL_CACHE`. A theorem `c = 1 := rfl` fills the cache with facts about the closed term
`c`. Each test then makes `c` stand for `2` and checks that the cache no longer answers for it: once
after `c` was replaced without checking, and once on an environment that branches off before `c`
was added. A check on the environment the cache belongs to still sees its entries.
-/

open Lean

def natTy : Expr := mkConst ``Nat
def defC (n : Nat) : Declaration :=
  .defnDecl { name := `c, levelParams := [], type := natTy, value := mkNatLit n,
              hints := .regular 0, safety := .safe }
/-- `name : c = 1 := @rfl Nat 1` -/
def thmC1 (name : Name) : Declaration :=
  .thmDecl { name, levelParams := [],
             type := mkApp3 (mkConst ``Eq [1]) natTy (mkConst `c) (mkNatLit 1),
             value := mkApp2 (mkConst ``rfl [1]) natTy (mkNatLit 1) }

def add (env : Kernel.Environment) (d : Declaration) (check := true) : Except Kernel.Exception Kernel.Environment :=
  if check then env.addDeclCore 0 0 d none else env.addDeclWithoutChecking d

def report (what : String) : Except Kernel.Exception Kernel.Environment → IO Unit
  | .ok _ => IO.println s!"{what}: accepted"
  | .error _ => IO.println s!"{what}: rejected"

def run : CoreM Unit := do
  let env0 := (← getEnv).toKernelEnv
  let .ok env1 := add env0 (defC 1) | throwError "c := 1"
  let .ok env2 := add env1 (thmC1 `t1) | throwError "t1"
  report "same environment, c := 1" (add env2 (thmC1 `t2))
  -- `c` replaced by `c := 2` without checking, after a checked `add` that the cache follows
  let .ok env3 := add env2 (thmC1 `t3) | throwError "t3"
  let .ok env4 := add env3 (defC 2) (check := false) | throwError "replace c"
  report "replaced without checking, c := 2" (add env4 (thmC1 `t4))
  -- a branch of `env0` in which `c := 2`
  let .ok env1' := add env0 (defC 2) | throwError "c := 2"
  report "branch, c := 2" (add env1' (thmC1 `t5))

/--
info: same environment, c := 1: accepted
replaced without checking, c := 2: rejected
branch, c := 2: rejected
-/
#guard_msgs in
#eval run
