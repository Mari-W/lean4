/*
Copyright (c) 2013-14 Microsoft Corporation. All rights reserved.
Released under Apache 2.0 license as described in the file LICENSE.

Author: Leonardo de Moura
*/
#pragma once
#include <unordered_set>
#include <memory>
#include <utility>
#include <algorithm>
#include <vector>
#include <cstdint>
#include "runtime/flet.h"
#include "util/lbool.h"
#include "util/name_set.h"
#include "util/name_generator.h"
#include "kernel/environment.h"
#include "kernel/local_ctx.h"
#include "kernel/expr_maps.h"
#include "kernel/rewrite_rules.h"

namespace lean {
/** \brief Lean Type Checker. It can also be used to infer types, check whether a
    type \c A is convertible to a type \c B, etc. */
class type_checker {
public:
    class state {
        typedef expr_map<expr> infer_cache;
        typedef lean::unordered_set<expr_pair, expr_pair_hash, expr_pair_eq> expr_pair_set;
        environment               m_env;
        name_generator            m_ngen;
        infer_cache               m_infer_type[2];
        expr_map<expr>            m_whnf_core;
        expr_map<expr>            m_whnf;
        /* Positive and negative caches for `is_def_eq`. Since kernel expressions contain no
           metavariables and free variables are globally unique with fixed types, the result of
           `is_def_eq` is a function of its two arguments, so both results can be cached and shared
           across calls. We intentionally use plain pair sets (not an equivalence-closure/union-find
           structure): `is_def_eq` is a sound but incomplete semi-decision procedure and is therefore
           not transitive, so taking a transitive closure of successful pairs would make its result
           depend on evaluation order. */
        expr_pair_set             m_success;
        expr_pair_set             m_failure;
        expr_map<expr>            m_unfold;
        friend type_checker;
    public:
        state(environment const & env);
        environment & env() { return m_env; }
        environment const & env() const { return m_env; }
        name_generator & ngen() { return m_ngen; }
    };
private:
    bool                      m_st_owner;
    state *                   m_st;
    diagnostics *             m_diag;
    local_ctx                 m_lctx;
    definition_safety         m_definition_safety;
    /*
    `m_eager_reduce` is set to true whenever we are type checking an application argument that has been
    wrapped with `eagerReduce`.
    */
    bool                      m_eager_reduce = false;
    /* When `m_lparams != nullptr, the `check` method makes sure all level parameters
       are in `m_lparams`. */
    names const *             m_lparams;
    /* The rules this checker fires, from the rule set `R(D)` it checks under. */
    rewrite_rule_table        m_rules;
    /* The abstract definitions this declaration may not unfold, computed on first use. */
    mutable optional<name_set> m_abstract_blocked;
    bool is_abstract_blocked(name const & n) const;
    /* Rule firings in this checker's declaration, against `LEAN_REWRITE_DECL_BUDGET`. */
    unsigned                  m_rewrite_total = 0;
    /* Set while rules marked `@[rewrite ↓]` match: no argument is reduced. */
    bool                      m_rewrite_syntactic = false;
    /* Right-hand sides with their universe levels instantiated, keyed by the rule theorem applied to
       the levels. */
    std::unordered_map<expr, expr, expr_hash> m_rewrite_rhs;
    expr instantiate_rewrite_rhs(rewrite_rule const & rule, levels const & us, unsigned n, expr const * subst);
    /* Whether this checker reads and publishes the cache across declarations (`enable_shared_cache`). */
    bool                      m_shared = false;
    /* Budget for the argument comparison of the lazy delta step (`LEAN_KERNEL_ARGS_BUDGET`, in heartbeats).
       The deadline is thread-local in type_checker.cpp, so the class layout stays the same. */
    bool is_def_eq_args_budgeted(expr const & t, expr const & s, std::vector<expr_pair> * deferred, bool & aborted);
    bool retry_deferred(std::vector<expr_pair> const & deferred);
    bool is_def_eq_args_shallow_first(expr const & t, expr const & s);

    expr ensure_sort_core(expr e, expr const & s);
    expr ensure_pi_core(expr e, expr const & s);
    void check_level(level const & l);
    expr infer_fvar(expr const & e);
    expr infer_lit(expr const & e);
    expr infer_constant(expr const & e, bool infer_only);
    expr infer_lambda(expr const & e, bool infer_only);
    expr infer_pi(expr const & e, bool infer_only);
    expr infer_app(expr const & e, bool infer_only);
    expr infer_proj(expr const & e, bool infer_only);
    expr infer_let(expr const & e, bool infer_only);
    expr infer_type_core(expr const & e, bool infer_only);
    expr infer_type(expr const & e);

    enum class reduction_status { Continue, DefUnknown, DefEqual, DefDiff };
    optional<expr> reduce_recursor(expr const & e, bool cheap_rec, bool cheap_proj);
    bool match_rewrite_levels(rewrite_rule const & rule, levels const & ps, levels const & ls,
                              buffer<optional<level>> & lsubst, buffer<std::pair<level, level>> & lchecks);
    bool match_rewrite_app(rewrite_rule const & rule, expr const & p, expr const & t, buffer<expr> & subst,
                           buffer<optional<level>> & lsubst, buffer<std::pair<level, level>> & lchecks);
    bool match_rewrite_pattern(rewrite_rule const & rule, expr const & p, expr const & t, buffer<expr> & subst,
                               buffer<optional<level>> & lsubst, buffer<std::pair<level, level>> & lchecks);
    optional<expr> reduce_rewrite_step(expr const & e, bool stuck = false);
    optional<expr> fire_first_rule(std::vector<rewrite_rule> const & rules, expr const & f, buffer<expr> const & args);
    optional<expr> reduce_before_delta(expr const & e, unsigned site = 0);
    void unfold_lazy(expr & e, optional<expr> * origin, bool rules);
    void check_rewrite_args(rewrite_rule const & rule, levels const & us, buffer<expr> const & subst);
    optional<expr> reduce_rewrite(expr const & e, bool stuck = false);
    bool is_stuck_result(expr const & e);
    void note_rewrite_origin(expr const & e, optional<expr> & origin);
    bool rule_head_unfolds(optional<constant_info> const & info, expr const & f) const;
    optional<expr> reduce_proj_core(expr c, name const & sname, unsigned idx);
    optional<expr> reduce_proj(expr const & e, bool cheap_rec, bool cheap_proj);
    expr whnf_fvar(expr const & e, bool cheap_rec, bool cheap_proj);
    optional<constant_info> is_delta(expr const & e) const;
    optional<expr> unfold_definition_core(expr const & e);

    bool is_def_eq_binding(expr t, expr s);
    bool is_def_eq(level const & l1, level const & l2);
    bool is_def_eq(levels const & ls1, levels const & ls2);
    lbool quick_is_def_eq(expr const & t, expr const & s);
    lbool is_def_eq_offset(expr const & t, expr const & s);
    bool is_def_eq_args(expr t, expr s);
    bool try_eta_expansion_core(expr const & t, expr const & s);
    bool try_eta_expansion(expr const & t, expr const & s) {
        return try_eta_expansion_core(t, s) || try_eta_expansion_core(s, t);
    }
    bool try_eta_struct_core(expr const & t, expr const & s);
    bool try_eta_struct(expr const & t, expr const & s) {
        return try_eta_struct_core(t, s) || try_eta_struct_core(s, t);
    }
    lbool try_string_lit_expansion_core(expr const & t, expr const & s);
    lbool try_string_lit_expansion(expr const & t, expr const & s);
    bool is_def_eq_app(expr const & t, expr const & s);
    lbool is_def_eq_proof_irrel(expr const & t, expr const & s);
    bool is_def_eq_unit_like(expr const & t, expr const & s);
    bool failed_before(expr const & t, expr const & s) const;
    bool failed_before_core(expr const & t, expr const & s) const;
    void cache_failure(expr const & t, expr const & s);
    bool succeeded_before(expr const & t, expr const & s) const;
    void cache_success(expr const & t, expr const & s);
    reduction_status lazy_delta_reduction_step(expr & t_n, expr & s_n, optional<expr> * t_origin = nullptr,
                                               optional<expr> * s_origin = nullptr,
                                               std::vector<expr_pair> * deferred = nullptr);
    lbool lazy_delta_reduction(expr & t_n, expr & s_n, optional<expr> & t_origin, optional<expr> & s_origin);
    bool lazy_delta_proj_reduction(expr & t_n, expr & s_n, name const & sname, nat const & idx);
    bool is_def_eq_core(expr const & t, expr const & s);
    /** \brief Like \c check, but ignores undefined universes */
    expr check_ignore_undefined_universes(expr const & e);
    optional<expr> try_unfold_proj_app(expr const & e);

    template<typename F> optional<expr> reduce_bin_nat_op(F const & f, expr const & e, bool check_size = false);
    template<typename F> optional<expr> reduce_bin_nat_pred(F const & f, expr const & e);
    optional<expr> reduce_pow(expr const & e);
    optional<expr> reduce_shiftLeft(expr const & e);
    optional<expr> reduce_nat(expr const & e);
public:
    type_checker(environment const & env, local_ctx const & lctx, diagnostics * diag = nullptr, definition_safety ds = definition_safety::safe,
                 rewrite_rule_table const & rules = rewrite_rule_table());
    type_checker(environment const & env, diagnostics * diag = nullptr, definition_safety ds = definition_safety::safe,
                 rewrite_rule_table const & rules = rewrite_rule_table()):type_checker(env, local_ctx(), diag, ds, rules) {}
    type_checker(type_checker const &) = delete;
    ~type_checker();

    environment const & env() const { return m_st->m_env; }

    /** \brief Return the type of \c t.
        It does not check whether the input expression is type correct or not.
        The contract is: IF the input expression is type correct, then the inferred
        type is correct.
        Throw an exception if a type error is found. */
    expr infer(expr const & t) { return infer_type(t); }

    /** \brief Type check the given expression, and return the type of \c t.
        Throw an exception if a type error is found.  */
    expr check(expr const & t, names const & ps);
    /** \brief Like \c check, but ignores undefined universes */
    expr check(expr const & t) { return check_ignore_undefined_universes(t); }

    /** \brief Return true iff t is definitionally equal to s. */
    bool is_def_eq(expr const & t, expr const & s);
    /** \brief Return true iff t is a proposition. */
    bool is_prop(expr const & t);
    /** \brief Return the weak head normal form of \c t. */
    expr whnf(expr const & t);
    /** \brief Return a Sort if \c t is convertible to Sort. Throw an exception otherwise.
        The argument \c s is used when reporting errors. */
    expr ensure_sort(expr const & t, expr const & s);
    /** \brief Return a Sort if \c t is convertible to Sort. Throw an exception otherwise. */
    expr ensure_sort(expr const & t) { return ensure_sort(t, t); }
    /** \brief Mare sure type of \c e is a sort, and return it. Throw an exception otherwise. */
    expr ensure_type(expr const & e) { return ensure_sort(infer(e), e); }

    /**
       \brief Helper function for computing the weak head normal form.
       It applies all reductions but delta-reduction (unfolding definitions).
       If `cheap_rec = true`, then it uses `whnf_core` at the major premise of recursors instead of `whnf`.
       If `cheap_proj = true`, then it uses `whnf_core` at `s` when trying to reduce projections `s.i` instead of `whnf`.
    */
    expr whnf_core(expr const & e, bool cheap_rec = false, bool cheap_proj = false);
    expr whnf_core_cheap(expr const & e) {
        return whnf_core(e, true, true);
    }
    optional<expr> unfold_definition(expr const & e);

    /** \brief Read the cache across declarations, if `LEAN_KERNEL_XDECL_CACHE` enables it and this
        checker fires no rules and blocks no abstract definition. Only for checkers on the environment
        a declaration is added to. */
    void enable_shared_cache();
    /** \brief Copy the closed entries of this checker's caches into the cache across declarations.
        Call once the declaration has been checked successfully. */
    void publish_shared_cache();
    /** \brief Whether this checker reads and publishes the cache across declarations now: it was
        enabled and the checker's own caches are still small. */
    bool shared_cache_on() const;
};

/** \brief Keep the cache across declarations when `new_env` extends `old_env` by one `add`. */
environment shared_cache_advance(environment const & old_env, environment const & new_env);

void initialize_type_checker();
void finalize_type_checker();
}
