/*
Copyright (c) 2026 Marius Weidner. All rights reserved.
Released under Apache 2.0 license as described in the file LICENSE.

Author: Marius Weidner
*/
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <memory>
#include <cstdlib>
#include <cstdio>
#include <sstream>
#include <algorithm>
#include "runtime/interrupt.h"
#include "runtime/exception.h"
#include "kernel/type_checker.h"
#include "kernel/kernel_eval.h"
#include "kernel/instantiate.h"
#include "kernel/inductive.h"
#include "kernel/quot.h"
#include "kernel/kernel_exception.h"

namespace lean {
unsigned kernel_eval_mode() {
    static unsigned const m = [] {
        char const * s = getenv("LEAN_KERNEL_EVAL");
        return s ? static_cast<unsigned>(atoi(s)) : 0u;
    }();
    return m;
}

/* `LEAN_KERNEL_EVAL_RULES=0`: the evaluator fires no rule (the lazy checker still does). */
static bool kernel_eval_rules() {
    static bool const on = [] {
        char const * s = getenv("LEAN_KERNEL_EVAL_RULES");
        return s == nullptr || s[0] != '0';
    }();
    return on;
}

/* `LEAN_KERNEL_EVAL_STATS=1`: one line per declaration on stderr with the evaluator's counts. */
/* `LEAN_KERNEL_EVAL_MEMO=0`: no memo of applications to data. */
static bool kernel_eval_memo() {
    static bool const on = [] {
        char const * s = getenv("LEAN_KERNEL_EVAL_MEMO");
        return s == nullptr || s[0] != '0';
    }();
    return on;
}

/* `LEAN_KERNEL_EVAL_CSE=0`: no sharing of equal argument terms. */
static bool kernel_eval_cse() {
    static bool const on = [] {
        char const * s = getenv("LEAN_KERNEL_EVAL_CSE");
        return s == nullptr || s[0] != '0';
    }();
    return on;
}

/* `LEAN_KERNEL_EVAL_MEMO_COST=n`: a head whose misses cost n machine steps or more on average keeps its memo
   even when it rarely hits. Unset, every rarely hitting head loses it. */
static unsigned long kernel_eval_memo_cost() {
    static unsigned long const n = [] {
        char const * s = getenv("LEAN_KERNEL_EVAL_MEMO_COST");
        return s ? static_cast<unsigned long>(atol(s)) : ~0ul;
    }();
    return n;
}

static unsigned kernel_eval_stats() {
    static unsigned const m = [] {
        char const * s = getenv("LEAN_KERNEL_EVAL_STATS");
        return s ? static_cast<unsigned>(atoi(s)) : 0u;
    }();
    return m;
}

namespace {
struct eval_abort { char const * m_why; };

enum class vtag : uint8_t { Thunk, Env, Ctor, Nat, Str, Clos, Pap, Delayed };

/* Machine objects come from per-thread free lists by size, in 8-byte classes up to 128 bytes. */
static thread_local void * g_free_lists[17] = {};
static thread_local char * g_chunk_cur = nullptr;
static thread_local char * g_chunk_end = nullptr;
static void * pool_alloc(size_t sz) {
    size_t c = (sz + 7) >> 3;
    if (c > 16) return ::operator new(sz);
    if (void * p = g_free_lists[c]) {
        g_free_lists[c] = *static_cast<void **>(p);
        return p;
    }
    size_t b = c << 3;
    if (g_chunk_cur == nullptr || g_chunk_cur + b > g_chunk_end) {
        size_t const chunk = 1u << 20;
        g_chunk_cur = static_cast<char *>(::operator new(chunk));
        g_chunk_end = g_chunk_cur + chunk;
    }
    void * r = g_chunk_cur;
    g_chunk_cur += b;
    return r;
}
static void pool_free(void * p, size_t sz) {
    size_t c = (sz + 7) >> 3;
    if (c > 16) { ::operator delete(p); return; }
    *static_cast<void **>(p) = g_free_lists[c];
    g_free_lists[c] = p;
}

struct obj {
    uint32_t m_rc = 0;
    vtag     m_tag;
    explicit obj(vtag t):m_tag(t) {}
    static void * operator new(size_t sz) { return pool_alloc(sz); }
    static void operator delete(void * p, size_t sz) { pool_free(p, sz); }
};

void release(obj * o);

class vref {
    obj * m_p = nullptr;
public:
    vref() {}
    explicit vref(obj * p):m_p(p) { if (p) p->m_rc++; }
    vref(vref const & o):m_p(o.m_p) { if (m_p) m_p->m_rc++; }
    vref(vref && o) noexcept:m_p(o.m_p) { o.m_p = nullptr; }
    ~vref() { if (m_p && --m_p->m_rc == 0) release(m_p); }
    vref & operator=(vref const & o) { vref t(o); std::swap(m_p, t.m_p); return *this; }
    vref & operator=(vref && o) noexcept { std::swap(m_p, o.m_p); return *this; }
    obj * get() const { return m_p; }
    explicit operator bool() const { return m_p != nullptr; }
    vtag tag() const { return m_p->m_tag; }
    /* Give up the reference without decrementing. */
    obj * steal() { obj * p = m_p; m_p = nullptr; return p; }
};

struct centry;

struct env_node : obj {
    vref m_val, m_next;
    env_node(vref v, vref n):obj(vtag::Env), m_val(std::move(v)), m_next(std::move(n)) {}
};
struct thunk_v : obj {
    expr    m_e;
    vref    m_env, m_val;
    uint8_t m_state = 0; /* 0 not forced, 1 being forced, 2 forced */
    thunk_v(expr const & e, vref env):obj(vtag::Thunk), m_e(e), m_env(std::move(env)) {}
};
struct ctor_v : obj {
    centry *          m_c;
    std::vector<vref> m_args;
    explicit ctor_v(centry * c):obj(vtag::Ctor), m_c(c) {}
};
struct nat_v : obj {
    nat m_n;
    explicit nat_v(nat const & n):obj(vtag::Nat), m_n(n) {}
};
struct str_v : obj {
    expr m_lit;
    explicit str_v(expr const & l):obj(vtag::Str), m_lit(l) {}
};
struct clos_v : obj {
    expr m_lam;
    vref m_env;
    clos_v(expr const & l, vref env):obj(vtag::Clos), m_lam(l), m_env(std::move(env)) {}
};
struct pap_v : obj {
    centry *          m_c;
    std::vector<vref> m_args;
    explicit pap_v(centry * c):obj(vtag::Pap), m_c(c) {}
};
/* A term the evaluator does not evaluate (a sort or a Pi type) in its environment. */
struct delayed_v : obj {
    expr m_e;
    vref m_env;
    delayed_v(expr const & e, vref env):obj(vtag::Delayed), m_e(e), m_env(std::move(env)) {}
};

/* Freeing is iterative, so a long list does not overflow the stack. */
static thread_local std::vector<obj *> * g_pending = nullptr;
static thread_local bool g_draining = false;

static void push_child(vref & r, std::vector<obj *> & out) {
    obj * c = r.steal();
    if (c && --c->m_rc == 0) out.push_back(c);
}

void release(obj * o) {
    if (!g_pending) g_pending = new std::vector<obj *>();
    g_pending->push_back(o);
    if (g_draining) return;
    g_draining = true;
    std::vector<obj *> & st = *g_pending;
    while (!st.empty()) {
        obj * x = st.back();
        st.pop_back();
        switch (x->m_tag) {
        case vtag::Env: { auto * n = static_cast<env_node *>(x); push_child(n->m_val, st); push_child(n->m_next, st); delete n; break; }
        case vtag::Thunk: { auto * n = static_cast<thunk_v *>(x); push_child(n->m_env, st); push_child(n->m_val, st); delete n; break; }
        case vtag::Ctor: { auto * n = static_cast<ctor_v *>(x); for (vref & a : n->m_args) push_child(a, st); delete n; break; }
        case vtag::Pap: { auto * n = static_cast<pap_v *>(x); for (vref & a : n->m_args) push_child(a, st); delete n; break; }
        case vtag::Clos: { auto * n = static_cast<clos_v *>(x); push_child(n->m_env, st); delete n; break; }
        case vtag::Delayed: { auto * n = static_cast<delayed_v *>(x); push_child(n->m_env, st); delete n; break; }
        case vtag::Nat: delete static_cast<nat_v *>(x); break;
        case vtag::Str: delete static_cast<str_v *>(x); break;
        }
    }
    g_draining = false;
}

enum class ckind : uint8_t { Ctor, Rec, QuotMk, QuotLift, QuotInd, Def, NatOp, Thm, Neutral, RuleHead };

/* What the evaluator knows about one constant applied to its universe levels. */
struct centry {
    expr                       m_const;
    ckind                      m_kind = ckind::Neutral;
    optional<constant_info>    m_info;
    unsigned                   m_arity = 0;
    /* `Def`, `NatOp`, `Thm`, unfolding `RuleHead`: the instantiated value, forced once and shared.
       `Ctor`: the constructor without arguments. */
    vref                       m_value;
    bool                       m_unfolds = false;
    std::vector<rewrite_rule const *> m_rules;
    /* `Rec`: the instantiated right-hand side of each rule, in the order of the recursor's rules. */
    std::vector<vref>          m_rec_rhs;
    unsigned                   m_nparams = 0, m_nfields = 0;
    unsigned long              m_count = 0;
    /* `Def` whose leading binders all have a closed inductive type without parameters (`Nat`,
       `Bool`, a structure of data): applications to `m_memo` arguments are memoized by the
       arguments' values, as the lazy checker's whnf cache memoizes closed terms. 0: not memoized. */
    int                        m_memo = -1;
    /* per memoized binder: 0 the argument as given (a type, or a value of a type variable),
       1 the argument forced (data, a function, a structure) */
    std::vector<uint8_t>       m_memo_cls;
    /* the constant alone, shared by its occurrences as arguments */
    vref                       m_atom;
    /* memo and sharing statistics; either is switched off for this head when it rarely hits */
    unsigned long              m_memo_hits = 0, m_memo_misses = 0, m_cse_hits = 0, m_cse_misses = 0;
    /* machine steps spent computing the memo's misses */
    unsigned long              m_memo_cost = 0;
    bool                       m_cse_off = false;
    /* `Rec` of a K-like family: for each index, the parameter its constructor's type puts there */
    uint8_t                    m_kmap_state = 0;
    std::vector<unsigned>      m_kmap;
};
static inline size_t mix_hash(size_t h, size_t v) {
    h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    return h;
}

/* A memo key: the entry and the forced arguments, compared by value for literals and nullary
   constructors and by identity otherwise (the key keeps them alive). */
struct memo_key {
    centry *          m_c;
    std::vector<vref> m_vals;
    size_t            m_hash;
};
static size_t val_hash(obj * o);
static bool val_eq(obj * a, obj * b);
/* A term with the environment entries its loose bound variables refer to, by value for literals
   and nullary constructors, by identity otherwise. */
struct cse_key {
    expr              m_e;
    std::vector<vref> m_env;
    size_t            m_hash;
};
struct cse_hash { size_t operator()(cse_key const & k) const { return k.m_hash; } };
struct cse_eq {
    bool operator()(cse_key const & a, cse_key const & b) const {
        if (a.m_env.size() != b.m_env.size()) return false;
        for (size_t i = 0; i < a.m_env.size(); i++)
            if (!val_eq(a.m_env[i].get(), b.m_env[i].get())) return false;
        return a.m_e == b.m_e;
    }
};
static size_t val_hash(obj * o);
static bool val_eq(obj * a, obj * b);
struct memo_hash { size_t operator()(memo_key const & k) const { return k.m_hash; } };
struct memo_eq {
    bool operator()(memo_key const & a, memo_key const & b) const {
        if (a.m_c != b.m_c || a.m_vals.size() != b.m_vals.size()) return false;
        for (size_t i = 0; i < a.m_vals.size(); i++)
            if (!val_eq(a.m_vals[i].get(), b.m_vals[i].get())) return false;
        return true;
    }
};
static obj * resolve(obj * o) {
    if (o->m_tag == vtag::Thunk && static_cast<thunk_v *>(o)->m_state == 2)
        return static_cast<thunk_v *>(o)->m_val.get();
    return o;
}
static size_t val_hash(obj * o) {
    o = resolve(o);
    if (o->m_tag == vtag::Nat) {
        nat const & n = static_cast<nat_v *>(o)->m_n;
        return n.is_small() ? n.get_small_value() * 31 + 7 : reinterpret_cast<size_t>(n.raw());
    }
    if (o->m_tag == vtag::Ctor && static_cast<ctor_v *>(o)->m_args.empty())
        return reinterpret_cast<size_t>(static_cast<ctor_v *>(o)->m_c);
    return reinterpret_cast<size_t>(o);
}
static bool val_eq(obj * a, obj * b) {
    a = resolve(a); b = resolve(b);
    if (a == b) return true;
    if (a->m_tag != b->m_tag) return false;
    if (a->m_tag == vtag::Nat) {
        nat const & x = static_cast<nat_v *>(a)->m_n;
        nat const & y = static_cast<nat_v *>(b)->m_n;
        if (x.is_small() && y.is_small()) return x.get_small_value() == y.get_small_value();
        return x.raw() == y.raw();
    }
    if (a->m_tag == vtag::Ctor && static_cast<ctor_v *>(a)->m_args.empty() && static_cast<ctor_v *>(b)->m_args.empty())
        return static_cast<ctor_v *>(a)->m_c == static_cast<ctor_v *>(b)->m_c;
    return false;
}
}

class kernel_evaluator {
    type_checker &                               m_tc;
    std::unordered_map<expr, centry *, expr_hash> m_consts;
    std::unordered_set<expr, expr_hash>          m_failed;
    std::unordered_map<lean_object *, centry *>  m_consts_ptr;
    std::vector<expr>                            m_keep;
    std::unordered_map<lean_object *, vref>      m_closed_lams;
    static constexpr size_t                      m_dcache_size = 1u << 14;
    std::vector<lean_object *>                   m_dcache_key = std::vector<lean_object *>(m_dcache_size, nullptr);
    std::vector<centry *>                        m_dcache_val = std::vector<centry *>(m_dcache_size, nullptr);
    std::unordered_map<memo_key, vref, memo_hash, memo_eq> m_memo;
    unsigned long                                m_memo_hit = 0, m_memo_miss = 0, m_steps = 0;
    vref                                         m_true_v, m_false_v;
    size_t                                       m_rb_budget = 0;
    std::unordered_map<cse_key, vref, cse_hash, cse_eq> m_cse;
    unsigned long                                m_cse_hit = 0;
    expr                                         m_nat_zero, m_nat_succ, m_bool_true, m_bool_false;
    unsigned long                                m_ok = 0, m_fail = 0, m_mismatch = 0, m_fired = 0, m_kred = 0;
    std::unordered_map<std::string, unsigned>    m_why;
public:
    explicit kernel_evaluator(type_checker & tc):m_tc(tc) {
        m_nat_zero  = mk_constant(name{"Nat", "zero"});
        m_nat_succ  = mk_constant(name{"Nat", "succ"});
        m_bool_true = mk_constant(name{"Bool", "true"});
        m_bool_false = mk_constant(name{"Bool", "false"});
    }
    ~kernel_evaluator() {
        if (kernel_eval_stats() && (m_ok || m_fail)) {
            std::string why;
            for (auto const & p : m_why) why += " " + p.first + "=" + std::to_string(p.second);
            if (kernel_eval_stats() >= 2) {
                std::vector<std::pair<unsigned long, centry *>> v;
                for (auto & p : m_consts) v.push_back(mk_pair(p.second->m_count, p.second));
                std::sort(v.begin(), v.end(), [](auto const & a, auto const & b) { return a.first > b.first; });
                for (size_t i = 0; i < v.size() && i < 25; i++) {
                    std::ostringstream o; o << const_name(v[i].second->m_const);
                    fprintf(stderr, "  %10lu %d %s\n", v[i].first, static_cast<int>(v[i].second->m_kind), o.str().c_str());
                }
            }
            fprintf(stderr, "keval %s ok=%lu fail=%lu mismatch=%lu fired=%lu kred=%lu memo=%lu/%lu cse=%lu/%zu%s\n",
                    decl_str().c_str(), m_ok, m_fail, m_mismatch, m_fired, m_kred, m_memo_hit, m_memo_miss, m_cse_hit, m_cse.size(), why.c_str());
        }
        m_memo.clear();
        m_cse.clear();
        m_closed_lams.clear();
        m_true_v = vref(); m_false_v = vref();
        m_consts_clear();
    }
    static std::string decl_str() {
        std::ostringstream out;
        out << current_declaration_name();
        return out.str();
    }
    void m_consts_clear() {
        m_consts_ptr.clear();
        m_keep.clear();
        for (auto & p : m_consts) delete p.second;
        m_consts.clear();
    }
    void note_mismatch() { m_mismatch++; }

    environment const & env() const { return m_tc.env(); }

    /* ---- constants ---- */
    centry * get_centry(expr const & c) {
        /* a direct-mapped cache in front of the pointer map */
        size_t slot = (reinterpret_cast<size_t>(c.raw()) >> 4) & (m_dcache_size - 1);
        if (m_dcache_key[slot] == c.raw()) return m_dcache_val[slot];
        centry * r = get_centry_slow(c);
        m_dcache_key[slot] = c.raw();
        m_dcache_val[slot] = r;
        return r;
    }
    centry * get_centry_slow(expr const & c) {
        auto pit = m_consts_ptr.find(c.raw());
        if (pit != m_consts_ptr.end()) return pit->second;
        centry * r = get_centry_core(c);
        /* `m_keep` keeps the key's object alive, so its address is not reused */
        m_keep.push_back(c);
        m_consts_ptr.insert(mk_pair(c.raw(), r));
        return r;
    }
    centry * get_centry_core(expr const & c) {
        auto it = m_consts.find(c);
        if (it != m_consts.end()) return it->second;
        centry * ce = new centry();
        ce->m_const = c;
        m_consts.insert(mk_pair(c, ce));
        optional<constant_info> info = env().find(const_name(c));
        if (!info) { ce->m_kind = ckind::Neutral; return ce; }
        ce->m_info = info;
        name const & n = const_name(c);
        bool lv_ok = length(const_levels(c)) == info->get_num_lparams();
        if (info->is_constructor()) {
            constructor_val cv = info->to_constructor_val();
            ce->m_kind = ckind::Ctor;
            ce->m_nparams = cv.get_nparams();
            ce->m_nfields = cv.get_nfields();
            if (c == m_nat_zero) ce->m_value = vref(new nat_v(nat(0u)));
            else ce->m_value = vref(new ctor_v(ce));
            return ce;
        }
        if (info->is_recursor()) {
            if (!lv_ok) return ce;
            recursor_val const & rv = info->to_recursor_val();
            ce->m_kind = ckind::Rec;
            ce->m_arity = rv.get_major_idx() + 1;
            for (recursor_rule const & r : rv.get_rules())
                ce->m_rec_rhs.push_back(vref(new thunk_v(instantiate_lparams(r.get_rhs(), info->get_lparams(), const_levels(c)), vref())));
            return ce;
        }
        if (info->is_quot()) {
            if (n == name{"Quot", "mk"}) { ce->m_kind = ckind::QuotMk; }
            else if (n == name{"Quot", "lift"}) { ce->m_kind = ckind::QuotLift; ce->m_arity = 6; }
            else if (n == name{"Quot", "ind"}) { ce->m_kind = ckind::QuotInd; ce->m_arity = 5; }
            return ce;
        }
        rewrite_head const * h = nullptr;
        if (kernel_eval_rules() && !m_tc.m_rules.empty())
            h = m_tc.m_rules.find(n);
        bool unfolds = lv_ok && info->has_value() && !m_tc.is_abstract_blocked(n);
        if (unfolds)
            ce->m_value = vref(new thunk_v(instantiate_value_lparams(*info, const_levels(c)), vref()));
        if (info->is_theorem() && unfolds) { ce->m_kind = ckind::Thm; return ce; }
        if (unfolds && is_nat_op(n)) {
            ce->m_kind = ckind::NatOp; ce->m_arity = 2; ce->m_unfolds = true;
            ce->m_nparams = nat_op_id(n);
            return ce;
        }
        if (h) {
            unsigned arity = UINT_MAX;
            for (rewrite_rule const & r : h->m_rules) {
                if (unfolds && !r.m_before_delta) continue;
                ce->m_rules.push_back(&r);
                arity = std::min(arity, r.m_nargs);
            }
            if (!ce->m_rules.empty()) {
                ce->m_kind = ckind::RuleHead;
                ce->m_arity = arity;
                ce->m_unfolds = unfolds;
                return ce;
            }
        }
        ce->m_kind = unfolds ? ckind::Def : ckind::Neutral;
        return ce;
    }

    /* Whether `ty` is a closed inductive type without parameters or indices. */
    bool is_data_type(expr const & ty) {
        if (!is_constant(ty)) return false;
        optional<constant_info> i = env().find(const_name(ty));
        if (!i || !i->is_inductive()) return false;
        inductive_val const & iv = i->to_inductive_val();
        return iv.get_nparams() == 0 && iv.get_nindices() == 0;
    }
    bool is_prop_inductive(name const & n) {
        optional<constant_info> i = env().find(n);
        if (!i || !i->is_inductive()) return false;
        expr t = i->get_type();
        while (is_pi(t)) t = binding_body(t);
        return is_sort(t) && is_zero(sort_level(t));
    }
    /* The memo class of a binder domain, or -1 where memoizing stops (a proof, a type the
       evaluator cannot classify syntactically). */
    int memo_class(expr const & d) {
        if (is_sort(d) || is_bvar(d)) return 0;
        if (is_pi(d)) return 1;
        expr const & f = get_app_fn(d);
        if (!is_constant(f)) return -1;
        optional<constant_info> i = env().find(const_name(f));
        if (!i || !i->is_inductive() || is_prop_inductive(const_name(f))) return -1;
        return 1;
    }
    unsigned memo_arity(centry * ce) {
        if (ce->m_memo >= 0) return static_cast<unsigned>(ce->m_memo);
        ce->m_memo = 0;
        if (!kernel_eval_memo()) return 0;
        expr ty = ce->m_info->get_type();
        expr v = ce->m_info->get_value();
        unsigned n = 0;
        std::vector<uint8_t> cls;
        while (is_pi(ty) && is_lambda(v) && n < 12) {
            int c = memo_class(binding_domain(ty));
            if (c < 0) break;
            cls.push_back(static_cast<uint8_t>(c));
            ty = binding_body(ty); v = binding_body(v); n++;
        }
        /* every leading binder of the value is covered, and something is forced */
        bool forced = false;
        for (uint8_t c : cls) forced = forced || c == 1;
        if (n > 0 && !is_lambda(v) && forced) {
            ce->m_memo = static_cast<int>(n);
            ce->m_memo_cls = cls;
        }
        return static_cast<unsigned>(ce->m_memo);
    }
    vref memo_apply(centry * ce, unsigned n, std::vector<vref> & st) {
        memo_key k;
        k.m_c = ce;
        k.m_hash = reinterpret_cast<size_t>(ce);
        for (unsigned i = 0; i < n; i++) {
            vref const & x = st[st.size() - 1 - i];
            vref a = ce->m_memo_cls[i] ? whnf_force(x) : x;
            k.m_hash = mix_hash(k.m_hash, val_hash(a.get()));
            k.m_vals.push_back(a);
        }
        auto it = m_memo.find(k);
        if (it != m_memo.end()) {
            m_memo_hit++;
            ce->m_memo_hits++;
            st.resize(st.size() - n);
            return it->second;
        }
        m_memo_miss++;
        std::vector<vref> sub(k.m_vals.rbegin(), k.m_vals.rend());
        st.resize(st.size() - n);
        unsigned long s0 = m_steps;
        vref v = apply_value(force(ce->m_value), sub);
        ce->m_memo_cost += m_steps - s0;
        /* a head that rarely hits and is cheap to recompute is not memoized any more */
        if (++ce->m_memo_misses > 256 && ce->m_memo_hits * 4 < ce->m_memo_misses &&
            ce->m_memo_cost < kernel_eval_memo_cost() * ce->m_memo_misses)
            ce->m_memo = 0;
        if (m_memo.size() < 4000000) m_memo.emplace(std::move(k), v);
        return v;
    }

    static unsigned nat_op_id(name const & n) {
        static char const * const ops[] = {"add", "sub", "mul", "pow", "gcd", "mod", "div", "beq", "ble", "land", "lor", "xor", "shiftLeft", "shiftRight"};
        for (unsigned i = 0; i < 14; i++) if (n == name{"Nat", ops[i]}) return i;
        return 99;
    }
    vref bool_value(bool b) {
        vref & r = b ? m_true_v : m_false_v;
        if (!r) r = const_value(b ? m_bool_true : m_bool_false);
        return r;
    }
    /* The binary `Nat` operation `op` on literals, as `reduce_nat` computes it; none where the result
       size needs `reduce_nat`'s checks (large powers and shifts), which then decides. */
    optional<vref> nat_op(centry * ce, nat const & a, nat const & b) {
        object * x = a.raw(); object * y = b.raw();
        switch (ce->m_nparams) {
        case 0: return optional<vref>(vref(new nat_v(nat(nat_add(x, y)))));
        case 1: return optional<vref>(vref(new nat_v(nat(nat_sub(x, y)))));
        case 2: return optional<vref>(vref(new nat_v(nat(nat_mul(x, y)))));
        case 4: return optional<vref>(vref(new nat_v(nat(nat_gcd(x, y)))));
        case 5: return optional<vref>(vref(new nat_v(nat(nat_mod(x, y)))));
        case 6: return optional<vref>(vref(new nat_v(nat(nat_div(x, y)))));
        case 7: return optional<vref>(bool_value(nat_eq(x, y)));
        case 8: return optional<vref>(bool_value(nat_le(x, y)));
        case 9: return optional<vref>(vref(new nat_v(nat(nat_land(x, y)))));
        case 10: return optional<vref>(vref(new nat_v(nat(nat_lor(x, y)))));
        case 11: return optional<vref>(vref(new nat_v(nat(nat_lxor(x, y)))));
        case 13: return optional<vref>(vref(new nat_v(nat(lean_nat_shiftr(x, y)))));
        case 3:
            if (b.is_small() && b.get_small_value() <= 64 && a.is_small()) break;
            return optional<vref>();
        case 12:
            if (b.is_small() && b.get_small_value() <= 4096) return optional<vref>(vref(new nat_v(nat(lean_nat_shiftl(x, y)))));
            return optional<vref>();
        default: return optional<vref>();
        }
        return optional<vref>(vref(new nat_v(nat(nat_pow(x, y)))));
    }

    static bool is_nat_op(name const & n) {
        static name_set const * ops = [] {
            name_set * s = new name_set();
            for (char const * o : {"add", "sub", "mul", "pow", "gcd", "mod", "div", "beq", "ble", "land", "lor", "xor", "shiftLeft", "shiftRight"})
                s->insert(name{"Nat", o});
            return s;
        }();
        return ops->contains(n);
    }

    vref const_value(expr const & c) {
        centry * ce = get_centry(c);
        ce->m_count++;
        switch (ce->m_kind) {
        case ckind::Ctor: return ce->m_value;
        case ckind::Def: return force(ce->m_value);
        case ckind::RuleHead:
            if (ce->m_arity == 0) {
                std::vector<vref> st;
                return apply_pap(vref(new pap_v(ce)), st);
            }
            return vref(new pap_v(ce));
        default: return vref(new pap_v(ce));
        }
    }

    /* ---- forcing ---- */
    vref force(vref const & x) {
        if (x.tag() != vtag::Thunk) return x;
        thunk_v * t = static_cast<thunk_v *>(x.get());
        if (t->m_state == 2) return t->m_val;
        if (t->m_state == 1) throw eval_abort{"cycle"};
        t->m_state = 1;
        vref keep(x);
        try {
            vref v = eval(t->m_e, t->m_env);
            t->m_val = v;
            t->m_state = 2;
            t->m_env = vref();
            return v;
        } catch (...) {
            t->m_state = 0;
            throw;
        }
    }

    /* Force `x` and unfold theorems at its head. */
    vref whnf_force(vref const & x) {
        vref v = force(x);
        while (v.tag() == vtag::Pap) {
            pap_v * p = static_cast<pap_v *>(v.get());
            if (p->m_c->m_kind != ckind::Thm) break;
            std::vector<vref> st(p->m_args.rbegin(), p->m_args.rend());
            vref f = force(p->m_c->m_value);
            v = apply_value(f, st);
        }
        return v;
    }

    static vref lookup(vref const & env, nat const & idx) {
        if (!idx.is_small()) throw eval_abort{"bvar"};
        unsigned i = idx.get_small_value();
        obj * n = env.get();
        while (i > 0) {
            if (!n) throw eval_abort{"bvar"};
            n = static_cast<env_node *>(n)->m_next.get();
            i--;
        }
        if (!n) throw eval_abort{"bvar"};
        return static_cast<env_node *>(n)->m_val;
    }

    vref mk_thunk(expr const & a, vref const & env) {
        switch (a.kind()) {
        case expr_kind::BVar: return lookup(env, bvar_idx(a));
        case expr_kind::Lit:  return lit_value_of(a);
        case expr_kind::Lambda: {
            if (has_loose_bvars(a)) return vref(new clos_v(a, env));
            /* a closed λ is one closure, so the memo meets the same function again */
            auto it = m_closed_lams.find(a.raw());
            if (it != m_closed_lams.end()) return it->second;
            vref c(new clos_v(a, vref()));
            m_keep.push_back(a);
            m_closed_lams.insert(mk_pair(a.raw(), c));
            return c;
        }
        case expr_kind::Sort: case expr_kind::Pi: return vref(new delayed_v(a, env));
        case expr_kind::Const: {
            centry * ce = get_centry(a);
            if (ce->m_kind == ckind::Def) {
                thunk_v * t = static_cast<thunk_v *>(ce->m_value.get());
                if (t->m_state == 2) return t->m_val;
                return ce->m_value;
            }
            if (ce->m_kind == ckind::Ctor) return ce->m_value;
            if (ce->m_kind == ckind::RuleHead && ce->m_arity == 0) break;
            if (!ce->m_atom) ce->m_atom = vref(new pap_v(ce));
            return ce->m_atom;
        }
        default: break;
        }
        if (!kernel_eval_cse() || !is_app(a)) {
            if (!has_loose_bvars(a)) return vref(new thunk_v(a, vref()));
            return vref(new thunk_v(a, env));
        }
        /* Equal terms in the same environment entries share one thunk, as equal closed terms share
           one entry of the lazy checker's whnf cache. */
        expr const & hf = get_app_fn(a);
        centry * hce = is_constant(hf) ? get_centry(hf) : nullptr;
        if (!hce || hce->m_cse_off) {
            if (!has_loose_bvars(a)) return vref(new thunk_v(a, vref()));
            return vref(new thunk_v(a, env));
        }
        cse_key k;
        k.m_e = a;
        unsigned r = get_loose_bvar_range(a);
        size_t h = hash(a);
        obj * n = env.get();
        for (unsigned i = 0; i < r && n; i++) {
            env_node * en = static_cast<env_node *>(n);
            k.m_env.push_back(en->m_val);
            h = mix_hash(h, val_hash(en->m_val.get()));
            n = en->m_next.get();
        }
        k.m_hash = h;
        auto it = m_cse.find(k);
        if (it != m_cse.end()) { m_cse_hit++; hce->m_cse_hits++; return it->second; }
        if (++hce->m_cse_misses > 256 && hce->m_cse_hits * 4 < hce->m_cse_misses) hce->m_cse_off = true;
        vref t(new thunk_v(a, r ? env : vref()));
        if (m_cse.size() < 8000000) m_cse.emplace(std::move(k), t);
        return t;
    }

    static vref lit_value_of(expr const & e) {
        if (is_nat_lit(e)) return vref(new nat_v(lit_value(e).get_nat()));
        return vref(new str_v(e));
    }

    /* ---- the machine ---- */
    vref eval(expr const & e0, vref const & env0) {
        std::vector<vref> st;
        return run(e0, env0, st);
    }

    /* Evaluate `e` in `env` and apply the result to the arguments on `st` (the last element is the
       first argument). */
    vref run(expr e, vref env, std::vector<vref> & st) {
        check_system("kernel evaluator", true);
        while (true) {
            m_steps++;
            switch (e.kind()) {
            case expr_kind::App: {
                expr const * it = &e;
                unsigned n = 0;
                while (is_app(*it)) { it = &app_fn(*it); n++; }
                /* push the arguments last to first */
                expr cur = e;
                size_t base = st.size();
                st.resize(base + n);
                for (unsigned i = 0; i < n; i++) {
                    st[base + i] = mk_thunk(app_arg(cur), env);
                    cur = app_fn(cur);
                }
                e = cur;
                continue;
            }
            case expr_kind::Lambda:
                if (st.empty()) return vref(new clos_v(e, env));
                /* `LEAN_KERNEL_EVAL=2`: call by value, every argument is forced when it is bound */
                if (kernel_eval_mode() == 2) st.back() = force(st.back());
                env = vref(new env_node(std::move(st.back()), env));
                st.pop_back();
                e = binding_body(e);
                continue;
            case expr_kind::Let:
                env = vref(new env_node(kernel_eval_mode() == 2 ? force(mk_thunk(let_value(e), env)) : mk_thunk(let_value(e), env), env));
                e = let_body(e);
                continue;
            case expr_kind::MData:
                e = mdata_expr(e);
                continue;
            case expr_kind::BVar: {
                vref v = force(lookup(env, bvar_idx(e)));
                if (st.empty()) return v;
                if (v.tag() == vtag::Clos) {
                    clos_v * c = static_cast<clos_v *>(v.get());
                    e = c->m_lam; env = c->m_env;
                    continue;
                }
                return apply_value(v, st);
            }
            case expr_kind::Const: {
                if (!st.empty()) {
                    centry * ce = get_centry(e);
                    if (ce->m_kind == ckind::Def) {
                        unsigned n = memo_arity(ce);
                        if (n > 0 && st.size() >= n) {
                            ce->m_count++;
                            vref v = memo_apply(ce, n, st);
                            if (st.empty()) return v;
                            return apply_value(v, st);
                        }
                    }
                }
                vref v = const_value(e);
                if (st.empty()) return v;
                if (v.tag() == vtag::Clos) {
                    clos_v * c = static_cast<clos_v *>(v.get());
                    e = c->m_lam; env = c->m_env;
                    continue;
                }
                return apply_value(v, st);
            }
            case expr_kind::Lit:
                if (!st.empty()) throw eval_abort{"applied literal"};
                return lit_value_of(e);
            case expr_kind::Sort: case expr_kind::Pi:
                if (!st.empty()) throw eval_abort{"applied type"};
                return vref(new delayed_v(e, env));
            case expr_kind::Proj: {
                vref s = whnf_force(eval(proj_expr(e), env));
                vref v = force(project(s, proj_sname(e), proj_idx(e)));
                if (st.empty()) return v;
                return apply_value(v, st);
            }
            case expr_kind::FVar: throw eval_abort{"fvar"};
            case expr_kind::MVar: throw eval_abort{"mvar"};
            }
        }
    }

    vref project(vref s, name const & sname, nat const & idx) {
        if (s.tag() == vtag::Str) s = whnf_force(eval(string_lit_to_constructor(static_cast<str_v *>(s.get())->m_lit), vref()));
        if (s.tag() != vtag::Ctor || !idx.is_small()) throw eval_abort{"proj"};
        ctor_v * c = static_cast<ctor_v *>(s.get());
        if (c->m_c->m_info->to_constructor_val().get_induct() != sname) throw eval_abort{"proj"};
        unsigned i = c->m_c->m_nparams + idx.get_small_value();
        if (i >= c->m_args.size()) throw eval_abort{"proj"};
        return c->m_args[i];
    }

    /* Apply the value `v` to the arguments on `st`. */
    vref apply_value(vref v, std::vector<vref> & st) {
        while (!st.empty()) {
            switch (v.tag()) {
            case vtag::Clos: {
                clos_v * c = static_cast<clos_v *>(v.get());
                expr lam = c->m_lam;
                vref env = c->m_env;
                return run(lam, env, st);
            }
            case vtag::Ctor: {
                /* a value no one else holds is extended in place */
                ctor_v * c = static_cast<ctor_v *>(v.get());
                ctor_v * r = c;
                if (c->m_rc != 1) {
                    r = new ctor_v(c->m_c);
                    v = vref(r);
                    r->m_args.reserve(c->m_args.size() + st.size());
                    r->m_args.insert(r->m_args.end(), c->m_args.begin(), c->m_args.end());
                }
                while (!st.empty()) { r->m_args.push_back(std::move(st.back())); st.pop_back(); }
                return v;
            }
            case vtag::Pap: {
                pap_v * p = static_cast<pap_v *>(v.get());
                if (p->m_rc != 1) {
                    pap_v * r = new pap_v(p->m_c);
                    vref rr(r);
                    r->m_args.reserve(p->m_args.size() + st.size());
                    r->m_args.insert(r->m_args.end(), p->m_args.begin(), p->m_args.end());
                    v = std::move(rr);
                }
                vref cur = std::move(v);
                v = apply_pap(cur, st);
                break;
            }
            default:
                throw eval_abort{"applied non-function"};
            }
        }
        return v;
    }

    static void take_args(pap_v * p, std::vector<vref> & st, unsigned arity) {
        while (p->m_args.size() < arity && !st.empty()) {
            p->m_args.push_back(std::move(st.back()));
            st.pop_back();
        }
    }
    static void push_back_args(std::vector<vref> & st, std::vector<vref> const & args, size_t from, size_t to) {
        for (size_t i = to; i > from; i--) st.push_back(args[i - 1]);
    }

    /* `p` is a fresh partial application owned by `pv`. Take arguments from `st` and reduce once
       the head has enough of them. */
    vref apply_pap(vref const & pv, std::vector<vref> & st) {
        pap_v * p = static_cast<pap_v *>(pv.get());
        centry * ce = p->m_c;
        switch (ce->m_kind) {
        case ckind::Thm: case ckind::Neutral: case ckind::QuotMk: case ckind::Ctor:
            while (!st.empty()) { p->m_args.push_back(std::move(st.back())); st.pop_back(); }
            return pv;
        default: break;
        }
        take_args(p, st, ce->m_arity);
        if (p->m_args.size() < ce->m_arity) return pv;
        std::vector<vref> args = std::move(p->m_args);
        switch (ce->m_kind) {
        case ckind::Rec: return reduce_rec(ce, args, st);
        case ckind::QuotLift: case ckind::QuotInd: {
            unsigned mk_pos = ce->m_kind == ckind::QuotLift ? 5 : 4;
            vref mk = whnf_force(args[mk_pos]);
            if (mk.tag() != vtag::Pap || static_cast<pap_v *>(mk.get())->m_c->m_kind != ckind::QuotMk ||
                static_cast<pap_v *>(mk.get())->m_args.size() != 3)
                throw eval_abort{"quot"};
            st.push_back(static_cast<pap_v *>(mk.get())->m_args[2]);
            return apply_value(force(args[3]), st);
        }
        case ckind::NatOp: {
            optional<nat> a = to_nat(args[0]);
            optional<nat> b = a ? to_nat(args[1]) : optional<nat>();
            if (a && b) {
                if (optional<vref> fast = nat_op(ce, *a, *b))
                    return apply_value(*fast, st);
                expr r = mk_app(ce->m_const, mk_lit(literal(*a)), mk_lit(literal(*b)));
                optional<expr> v = m_tc.reduce_nat(r);
                if (!v) throw eval_abort{"natop"};
                vref rv = is_nat_lit(*v) ? vref(new nat_v(lit_value(*v).get_nat())) : const_value(*v);
                return apply_value(rv, st);
            }
            push_back_args(st, args, 0, args.size());
            return apply_value(force(ce->m_value), st);
        }
        case ckind::RuleHead: {
            /* every argument available, in order */
            std::vector<vref> all = args;
            for (size_t i = st.size(); i > 0; i--) all.push_back(st[i - 1]);
            for (rewrite_rule const * r : ce->m_rules) {
                if (all.size() < r->m_nargs) continue;
                optional<vref> res = try_rule(*r, all, const_levels(ce->m_const));
                if (res) {
                    m_fired++;
                    /* drop the consumed arguments that came from `st` */
                    size_t from_st = r->m_nargs > args.size() ? r->m_nargs - args.size() : 0;
                    for (size_t i = 0; i < from_st; i++) st.pop_back();
                    if (r->m_nargs < args.size()) push_back_args(st, args, r->m_nargs, args.size());
                    return apply_value(*res, st);
                }
            }
            if (ce->m_unfolds) {
                push_back_args(st, args, 0, args.size());
                return apply_value(force(ce->m_value), st);
            }
            pap_v * r = new pap_v(ce);
            vref rv(r);
            r->m_args = args;
            r->m_c = neutral_of(ce);
            while (!st.empty()) { r->m_args.push_back(std::move(st.back())); st.pop_back(); }
            return rv;
        }
        default:
            throw eval_abort{"pap"};
        }
    }

    /* A neutral entry for a rule head whose rules did not fire. */
    centry * neutral_of(centry * ce) {
        expr key = mk_app(mk_constant(name("_keval_neutral")), ce->m_const);
        auto it = m_consts.find(key);
        if (it != m_consts.end()) return it->second;
        centry * n = new centry();
        n->m_const = ce->m_const;
        n->m_kind = ckind::Neutral;
        n->m_info = ce->m_info;
        m_consts.insert(mk_pair(key, n));
        return n;
    }

    optional<nat> to_nat(vref const & x) {
        vref v = whnf_force(x);
        unsigned k = 0;
        while (v.tag() == vtag::Ctor) {
            ctor_v * c = static_cast<ctor_v *>(v.get());
            if (c->m_c->m_const != m_nat_succ || c->m_args.size() != 1) return optional<nat>();
            k++;
            v = whnf_force(c->m_args[0]);
        }
        if (v.tag() != vtag::Nat) return optional<nat>();
        nat n = static_cast<nat_v *>(v.get())->m_n;
        if (k) n = n + nat(k);
        return optional<nat>(n);
    }

    /* ---- recursors ---- */
    vref reduce_rec(centry * ce, std::vector<vref> const & args, std::vector<vref> & st) {
        recursor_val const & rv = ce->m_info->to_recursor_val();
        unsigned major_idx = rv.get_major_idx();
        unsigned nprefix = rv.get_nparams() + rv.get_nmotives() + rv.get_nminors();
        unsigned rule_idx = 0;
        std::vector<vref> fields;
        bool found = false;
        if (rv.is_k() && k_reduces_cheap(ce, rv, args)) {
            m_kred++;
            found = true;
        }
        if (!found) {
            vref major = whnf_force(args[major_idx]);
            if (major.tag() == vtag::Str)
                major = whnf_force(eval(string_lit_to_constructor(static_cast<str_v *>(major.get())->m_lit), vref()));
            name cname;
            if (major.tag() == vtag::Nat) {
                nat const & n = static_cast<nat_v *>(major.get())->m_n;
                if (n.is_zero()) {
                    cname = const_name(m_nat_zero);
                } else {
                    cname = const_name(m_nat_succ);
                    fields.push_back(vref(new nat_v(n - nat(1))));
                }
            } else if (major.tag() == vtag::Ctor) {
                ctor_v * c = static_cast<ctor_v *>(major.get());
                cname = const_name(c->m_c->m_const);
                unsigned nf = c->m_c->m_nfields;
                if (c->m_args.size() < nf) throw eval_abort{"rec partial ctor"};
                fields.assign(c->m_args.end() - nf, c->m_args.end());
            } else if (rv.is_k()) {
                /* a proof the evaluator cannot take apart: K by read-back terms, at bounded size */
                if (!k_reduces(ce, rv, args)) {
                    if (kernel_eval_stats() >= 2) {
                        std::ostringstream o;
                        o << "K stuck " << const_name(ce->m_const) << " on ";
                        if (major.tag() == vtag::Pap) o << const_name(static_cast<pap_v *>(major.get())->m_c->m_const);
                        else o << "tag" << static_cast<int>(major.tag());
                        o << " idx " << readback(args[rv.get_major_idx() - 1]) << " par " << readback(args[1]);
                        std::string w = o.str(); if (w.size() > 300) w.resize(300);
                        m_why[w]++;
                    }
                    throw eval_abort{"rec stuck"};
                }
                m_kred++;
                found = true;
            } else {
                if (kernel_eval_stats() >= 2) {
                    std::ostringstream o;
                    o << "rec stuck " << const_name(ce->m_const) << " on ";
                    if (major.tag() == vtag::Pap) o << const_name(static_cast<pap_v *>(major.get())->m_c->m_const);
                    else o << "tag" << static_cast<int>(major.tag());
                    m_why[o.str()]++;
                }
                throw eval_abort{"rec stuck"};
            }
            if (!found) {
                unsigned i = 0;
                for (recursor_rule const & r : rv.get_rules()) {
                    if (r.get_cnstr() == cname) { rule_idx = i; found = true; break; }
                    i++;
                }
                if (!found) throw eval_abort{"rec rule"};
                unsigned nf = 0, j = 0;
                for (recursor_rule const & r : rv.get_rules()) { if (j == rule_idx) nf = r.get_nfields(); j++; }
                if (nf != fields.size()) throw eval_abort{"rec fields"};
            }
        }
        /* extra arguments after the major premise stay on `st`; they are already there or in `args` */
        push_back_args(st, args, major_idx + 1, args.size());
        for (size_t i = fields.size(); i > 0; i--) st.push_back(fields[i - 1]);
        push_back_args(st, args, 0, nprefix);
        return apply_value(force(ce->m_rec_rhs[rule_idx]), st);
    }

    /* K without read-back: every index of the constructor's type is one of its parameters, and the
       recursor's index argument is the same object as that parameter argument or an equal literal. */
    bool k_reduces_cheap(centry * ce, recursor_val const & rv, std::vector<vref> const & args) {
        if (ce->m_kmap_state == 0) {
            ce->m_kmap_state = 2;
            name const & cn = head(rv.get_rules()).get_cnstr();
            constant_info ci = env().get(cn);
            expr ty = ci.get_type();
            unsigned np = rv.get_nparams();
            for (unsigned i = 0; i < np && is_pi(ty); i++) ty = binding_body(ty);
            buffer<expr> targs;
            get_app_args(ty, targs);
            unsigned ni = rv.get_nindices();
            if (!is_pi(ty) && targs.size() >= ni) {
                bool ok = true;
                for (unsigned j = 0; j < ni && ok; j++) {
                    expr const & a = targs[targs.size() - ni + j];
                    if (is_bvar(a) && bvar_idx(a).is_small() && bvar_idx(a).get_small_value() < np)
                        ce->m_kmap.push_back(np - 1 - bvar_idx(a).get_small_value());
                    else ok = false;
                }
                if (ok) ce->m_kmap_state = 1;
            }
        }
        if (ce->m_kmap_state != 1) return false;
        unsigned first = rv.get_major_idx() - rv.get_nindices();
        for (unsigned j = 0; j < ce->m_kmap.size(); j++)
            if (!val_eq(args[first + j].get(), args[ce->m_kmap[j]].get())) return false;
        return true;
    }

    /* K-like reduction as in `to_cnstr_when_K`: the major premise's indices, taken from the
       recursor's own index arguments, are those of its only constructor at the parameters. */
    bool k_reduces(centry * ce, recursor_val const & rv, std::vector<vref> const & args) {
        m_rb_budget = 100000;
        name const & cn = head(rv.get_rules()).get_cnstr();
        constant_info ci = env().get(cn);
        levels ls = const_levels(ce->m_const);
        unsigned nl = ci.get_num_lparams();
        unsigned total = length(ls);
        if (total < nl) return false;
        for (unsigned i = 0; i < total - nl; i++) ls = tail(ls);
        expr ty = instantiate_type_lparams(ci, ls);
        unsigned np = rv.get_nparams();
        for (unsigned i = 0; i < np; i++) {
            if (!is_pi(ty)) ty = m_tc.whnf(ty);
            if (!is_pi(ty)) return false;
            ty = instantiate(binding_body(ty), readback(args[i]));
        }
        ty = m_tc.whnf(ty);
        buffer<expr> targs;
        get_app_args(ty, targs);
        unsigned ni = rv.get_nindices();
        if (targs.size() < ni) return false;
        unsigned first = rv.get_major_idx() - ni;
        for (unsigned j = 0; j < ni; j++) {
            expr a = readback(args[first + j]);
            if (!m_tc.is_def_eq(a, targs[targs.size() - ni + j])) return false;
        }
        return true;
    }

    /* ---- rules ---- */
    optional<vref> try_rule(rewrite_rule const & rule, std::vector<vref> const & all, levels const & head_levels) {
        std::vector<vref> subst(rule.m_nvars);
        buffer<optional<level>> lsubst;
        lsubst.resize(length(rule.m_lparams), optional<level>());
        buffer<std::pair<level, level>> lchecks;
        buffer<expr> pargs;
        expr const & pf = get_app_args(rule.m_lhs, pargs);
        if (!m_tc.match_rewrite_levels(rule, const_levels(pf), head_levels, lsubst, lchecks))
            return optional<vref>();
        for (unsigned i = 0; i < rule.m_nargs; i++)
            if (!match(rule, pargs[i], all[i], subst, lsubst, lchecks))
                return optional<vref>();
        buffer<level> lv;
        buffer<name> bound;
        unsigned i = 0;
        for (name const & q : rule.m_lparams) {
            lv.push_back(lsubst[i] ? *lsubst[i] : mk_level_zero());
            if (lsubst[i]) bound.push_back(q);
            i++;
        }
        levels us(lv);
        names bound_ps(bound);
        for (auto const & c : lchecks)
            if (get_undef_param(c.first, bound_ps) || !is_equivalent(instantiate(c.first, rule.m_lparams, us), c.second))
                return optional<vref>();
        if (m_tc.m_diag) m_tc.m_diag->record_unfold(rule.m_thm);
        if (++m_tc.m_rewrite_total > LEAN_REWRITE_DECL_BUDGET)
            throw eval_abort{"rule budget"};
        expr rhs = m_tc.instantiate_rewrite_rhs(rule, us, 0, nullptr);
        vref env;
        for (unsigned k = 0; k < rule.m_nvars; k++) env = vref(new env_node(subst[k], env));
        return optional<vref>(eval(rhs, env));
    }

    bool match(rewrite_rule const & rule, expr const & p, vref const & x, std::vector<vref> & subst,
               buffer<optional<level>> & lsubst, buffer<std::pair<level, level>> & lchecks) {
        if (is_bvar(p)) {
            vref & s = subst[rule.m_nvars - 1 - bvar_idx(p).get_small_value()];
            if (s) return false; /* non-linear: the evaluator leaves it to the lazy checker */
            s = x;
            return true;
        }
        expr const & pf = get_app_fn(p);
        if (!is_constant(pf)) return false;
        buffer<expr> pargs;
        get_app_args(p, pargs);
        vref v = whnf_force(x);
        if (v.tag() == vtag::Nat) {
            nat const & n = static_cast<nat_v *>(v.get())->m_n;
            if (const_name(pf) == const_name(m_nat_zero)) return n.is_zero() && pargs.empty();
            if (const_name(pf) == const_name(m_nat_succ))
                return !n.is_zero() && pargs.size() == 1 && match(rule, pargs[0], vref(new nat_v(n - nat(1))), subst, lsubst, lchecks);
            return false;
        }
        std::vector<vref> const * vargs;
        expr const * vc;
        if (v.tag() == vtag::Ctor) { vargs = &static_cast<ctor_v *>(v.get())->m_args; vc = &static_cast<ctor_v *>(v.get())->m_c->m_const; }
        else if (v.tag() == vtag::Pap) { vargs = &static_cast<pap_v *>(v.get())->m_args; vc = &static_cast<pap_v *>(v.get())->m_c->m_const; }
        else return false;
        if (const_name(*vc) != const_name(pf) || vargs->size() != pargs.size()) return false;
        if (!m_tc.match_rewrite_levels(rule, const_levels(pf), const_levels(*vc), lsubst, lchecks)) return false;
        for (unsigned i = 0; i < pargs.size(); i++)
            if (!match(rule, pargs[i], (*vargs)[i], subst, lsubst, lchecks)) return false;
        return true;
    }

    /* ---- read back ---- */
    expr readback_env(expr const & e, vref const & env) {
        unsigned r = get_loose_bvar_range(e);
        if (r == 0) return e;
        buffer<expr> s;
        obj * n = env.get();
        for (unsigned i = 0; i < r; i++) {
            if (!n) throw eval_abort{"readback"};
            env_node * en = static_cast<env_node *>(n);
            s.push_back(readback(en->m_val));
            n = en->m_next.get();
        }
        return instantiate(e, r, s.data());
    }

    expr readback(vref const & x) {
        if (m_rb_budget == 0) throw eval_abort{"readback size"};
        m_rb_budget--;
        switch (x.tag()) {
        case vtag::Thunk: {
            thunk_v * t = static_cast<thunk_v *>(x.get());
            if (t->m_state == 2) return readback(t->m_val);
            return readback_env(t->m_e, t->m_env);
        }
        case vtag::Ctor: {
            ctor_v * c = static_cast<ctor_v *>(x.get());
            expr r = c->m_c->m_const;
            for (vref const & a : c->m_args) r = mk_app(r, readback(a));
            return r;
        }
        case vtag::Pap: {
            pap_v * c = static_cast<pap_v *>(x.get());
            expr r = c->m_c->m_const;
            for (vref const & a : c->m_args) r = mk_app(r, readback(a));
            return r;
        }
        case vtag::Nat: return mk_lit(literal(static_cast<nat_v *>(x.get())->m_n));
        case vtag::Str: return static_cast<str_v *>(x.get())->m_lit;
        case vtag::Clos: return readback_env(static_cast<clos_v *>(x.get())->m_lam, static_cast<clos_v *>(x.get())->m_env);
        case vtag::Delayed: return readback_env(static_cast<delayed_v *>(x.get())->m_e, static_cast<delayed_v *>(x.get())->m_env);
        case vtag::Env: break;
        }
        throw eval_abort{"readback"};
    }

    /* ---- entry ---- */
    optional<expr> top(expr const & e) {
        if (m_failed.count(e)) return none_expr();
        try {
            vref v = whnf_force(eval(e, vref()));
            if (v.tag() == vtag::Nat) { m_ok++; return some_expr(mk_lit(literal(static_cast<nat_v *>(v.get())->m_n))); }
            if (v.tag() == vtag::Ctor && static_cast<ctor_v *>(v.get())->m_args.empty()) {
                m_ok++;
                return some_expr(static_cast<ctor_v *>(v.get())->m_c->m_const);
            }
            if (optional<nat> n = to_nat(v)) { m_ok++; return some_expr(mk_lit(literal(*n))); }
            note_fail("not a value");
        } catch (eval_abort & a) {
            note_fail(a.m_why);
        } catch (kernel_exception &) {
            note_fail("kernel exception");
        } catch (stack_space_exception &) {
            note_fail("stack");
        }
        m_failed.insert(e);
        return none_expr();
    }
    void note_fail(char const * why) { m_fail++; m_why[why]++; }
};

static thread_local std::unordered_map<type_checker const *, std::unique_ptr<kernel_evaluator>> * g_evaluators = nullptr;

optional<expr> kernel_eval_value(type_checker & tc, expr const & e) {
    if (!g_evaluators) g_evaluators = new std::unordered_map<type_checker const *, std::unique_ptr<kernel_evaluator>>();
    auto it = g_evaluators->find(&tc);
    kernel_evaluator * ev;
    if (it == g_evaluators->end()) {
        ev = new kernel_evaluator(tc);
        g_evaluators->emplace(&tc, std::unique_ptr<kernel_evaluator>(ev));
    } else {
        ev = it->second.get();
    }
    return ev->top(e);
}

void kernel_eval_note_mismatch(type_checker & tc) {
    if (!g_evaluators) return;
    auto it = g_evaluators->find(&tc);
    if (it != g_evaluators->end()) it->second->note_mismatch();
}

void kernel_eval_release(type_checker const * tc) {
    if (!g_evaluators) return;
    g_evaluators->erase(tc);
}
}
