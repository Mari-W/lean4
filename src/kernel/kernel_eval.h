/*
Copyright (c) 2026 Marius Weidner. All rights reserved.
Released under Apache 2.0 license as described in the file LICENSE.

Author: Marius Weidner
*/
#pragma once
#include "kernel/expr.h"

namespace lean {
class type_checker;
/* `LEAN_KERNEL_EVAL`: 0 (default) off, 1 the evaluator below decides closed conversions against a
   `Bool` constructor or a `Nat` literal before the lazy checker tries them, 2 the same machine
   with every argument forced when a λ binds it (call by value). */
unsigned kernel_eval_mode();
/* Evaluate the closed term `e` with an environment machine (call by need, closures instead of
   substitution) and return its value if that is a constructor without arguments or a `Nat` literal.
   Every step is a reduction the type checker performs as well (beta, delta, iota, zeta, projections,
   quotients, `Nat` literal arithmetic, rule firings), so the value is a reduct of `e`. Returns none
   when the evaluator meets a term it does not evaluate (free variable, axiom or opaque constant in
   head position, a stuck recursor), and the caller then falls back to the lazy checker. */
optional<expr> kernel_eval_value(type_checker & tc, expr const & e);
/* Count a value that differs from the other side of the conversion (statistics only). */
void kernel_eval_note_mismatch(type_checker & tc);
/* Drop the evaluator state of `tc` (its constant table and the values it shares). */
void kernel_eval_release(type_checker const * tc);
}
