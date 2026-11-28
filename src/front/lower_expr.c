/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright (C) 2026 Maurizio Cammalleri */
/*
 * lower_expr.c - the expressions of Luxia 0 in the IR (see lower.h), with
 * the checks the language promises at run time.
 */
#include "lower.h"

#include "common/xalloc.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

static const limba_typeinfo *ti(const lxl *L, limba_ltype t)
{
    return &L->S->ts.t[t];
}

static limba_ltype ntype(const lxl *L, uint32_t node)
{
    return L->S->type[node];
}

static limba_lx_node *nd(const lxl *L, uint32_t node)
{
    return &L->S->t->node[node];
}

static uint32_t list_at(const lxl *L, uint32_t list, uint32_t i)
{
    return limba_lx_list_at(L->S->t, list, i);
}

bool lxl_signed(const lxl *L, limba_ltype t)
{
    const limba_typeinfo *x = ti(L, t);
    return (x->kind == LIMBA_LTK_INT && (x->flags & LIMBA_TF_SIGNED) &&
            !(x->flags & LIMBA_TF_MODULAR)) ||
           x->kind == LIMBA_LTK_FLOAT;
}

static bool is_modular(const lxl *L, limba_ltype t)
{
    return ti(L, t)->kind == LIMBA_LTK_INT &&
           (ti(L, t)->flags & LIMBA_TF_MODULAR);
}

static bool is_float(const lxl *L, limba_ltype t)
{
    return ti(L, t)->kind == LIMBA_LTK_FLOAT;
}

static bool is_big(const lxl *L, limba_ltype t)
{
    return ti(L, t)->kind == LIMBA_LTK_BIGINT;
}

static limba_id bin(lxl *L, unsigned op, limba_id type, limba_id a, limba_id b)
{
    uint32_t o[2] = {a, b};
    return lxl_emit(L, op, type, 0, 0, 0, o, 2);
}

static limba_id un(lxl *L, unsigned op, limba_id type, limba_id a)
{
    return lxl_emit(L, op, type, 0, 0, 0, &a, 1);
}

static limba_id cmp(lxl *L, bool fl, unsigned cc, limba_id a, limba_id b)
{
    uint32_t o[2] = {a, b};
    return lxl_emit(L, fl ? LIMBA_OP_FCMP : LIMBA_OP_ICMP, LIMBA_T_I1, cc, 0, 0,
                    o, 2);
}

/* the bits of the float of type (for f32 those of the float: d holds a
   Float32 exactly) */
static limba_id fconst(lxl *L, limba_id type, double d)
{
    int64_t bits;
    if (type == LIMBA_T_F32) {
        float f = (float)d;
        uint32_t u;
        memcpy(&u, &f, sizeof(u));
        bits = u;
    } else {
        memcpy(&bits, &d, sizeof(bits));
    }
    return lxl_emit(L, LIMBA_OP_FCONST, type, 0, bits, 0, NULL, 0);
}

/* a load and a store, through a pointer after its dangling check */
static limba_id load(lxl *L, limba_ltype t, limba_id addr)
{
    lxl_live(L, addr);
    return un(L, LIMBA_OP_LOAD, lxl_type(L, t), addr);
}

static void store(lxl *L, limba_id value, limba_id addr)
{
    lxl_live(L, addr);
    uint32_t o[2] = {value, addr};
    lxl_emit(L, LIMBA_OP_STORE, LIMBA_T_VOID, 0, 0, 0, o, 2);
}

/* base + index * scale + disp */
static limba_id addr(lxl *L, limba_id base, limba_id index, int64_t scale,
                     int64_t disp)
{
    uint32_t o[2] = {base, index};
    limba_id a = lxl_emit(L, LIMBA_OP_ADDR, LIMBA_T_PTR, 0, scale, disp, o, 2);
    if (lxl_via(L, base) != LIMBA_NONE)
        lxl_via_set(L, a, lxl_via(L, base));
    return a;
}

/* an integer value widened to i64, by the sign of its type */
limba_id lxl_to_i64(lxl *L, limba_id v, limba_ltype t)
{
    limba_id it = lxl_type(L, t);
    if (it == LIMBA_T_I64)
        return v;
    return un(L, lxl_signed(L, t) ? LIMBA_OP_SEXT : LIMBA_OP_ZEXT, LIMBA_T_I64,
              v);
}

/* ---- constants ---- */

static limba_id constant(lxl *L, uint32_t node)
{
    limba_lxs *S = L->S;
    limba_ltype t = ntype(L, node);
    const limba_lxs_value *v = &S->v[S->val[node]];
    limba_id it = lxl_type(L, t);
    if (v->kind == LXV_STR) {
        size_t n;
        const char *s = limba_strtab_get(S->lx->strings, v->str, &n);
        return lxl_emit(L, LIMBA_OP_SCONST, LIMBA_T_STR, 0,
                        limba_str_intern(L->m, s, n), 0, NULL, 0);
    }
    if (v->kind == LXV_NIL)
        return lxl_emit(L, LIMBA_OP_NULLV, LIMBA_T_PTR, 0, 0, 0, NULL, 0);
    if (v->kind == LXV_FUNC) /* a routine, a value (§ 3.15) */
        return lxl_emit(L, LIMBA_OP_FADDR, LIMBA_T_PTR, 0, L->func_of[v->str],
                        0, NULL, 0);
    if (is_big(L, t)) {
        /* a BigInt: from an i64 when it fits, else from its digits */
        int64_t k;
        if (limba_big_to_i64(&v->num.num, &k)) {
            limba_id c = lxl_iconst(L, LIMBA_T_I64, k);
            return lxl_rt(L, LIMBA_RT_BIG_FROM_I64, LIMBA_T_REF, &c, 1);
        }
        size_t size = limba_big_bits(&v->num.num) / 3 + 5;
        char *buf = limba_xmalloc(size);
        limba_big_str(&v->num.num, buf, size);
        limba_id s =
            lxl_emit(L, LIMBA_OP_SCONST, LIMBA_T_STR, 0,
                     limba_str_intern(L->m, buf, strlen(buf)), 0, NULL, 0);
        free(buf);
        return lxl_rt(L, LIMBA_RT_BIG_LIT, LIMBA_T_REF, &s, 1);
    }
    if (is_float(L, t)) {
        double d;
        float f;
        if (ti(L, t)->bits == 32) {
            limba_rat_to_f32(&v->num, &f);
            d = f;
        } else {
            limba_rat_to_f64(&v->num, &d);
        }
        return fconst(L, it, d);
    }
    __int128 i = 0;
    lxs_value_to_int(S, S->val[node], &i);
    return lxl_iconst(L, it, (int64_t)(uint64_t)(unsigned __int128)i);
}

/* ---- checks ---- */

/* lo <= v <= hi for a value of type t (signed or not by t) */
static void check_range(lxl *L, limba_id v, limba_ltype t, __int128 lo,
                        __int128 hi, int64_t code)
{
    limba_id it = lxl_type(L, t);
    bool sg = lxl_signed(L, t);
    const limba_typeinfo *x = ti(L, lxs_base(L->S, t));
    limba_id ok = LIMBA_NONE;
    if (lo > x->lo) {
        ok = cmp(L, false, sg ? LIMBA_CC_SGE : LIMBA_CC_UGE, v,
                 lxl_iconst(L, it, (int64_t)lo));
    }
    if (hi < x->hi) {
        limba_id c = cmp(L, false, sg ? LIMBA_CC_SLE : LIMBA_CC_ULE, v,
                         lxl_iconst(L, it, (int64_t)(uint64_t)hi));
        ok = ok == LIMBA_NONE ? c : bin(L, LIMBA_OP_AND, LIMBA_T_I1, ok, c);
    }
    if (ok != LIMBA_NONE)
        lxl_check(L, ok, code);
}

limba_id lxl_coerce(lxl *L, limba_id v, limba_ltype from, limba_ltype to)
{
    if (!from || !to || from == to || !lxl_scalar(L, to))
        return v;
    const limba_typeinfo *x = ti(L, to);
    if ((x->flags & LIMBA_TF_RANGE) && limba_types_is_discrete(&L->S->ts, to)) {
        const limba_typeinfo *y = ti(L, from);
        if (!(y->lo >= x->lo && y->hi <= x->hi))
            check_range(L, v, to, x->lo, x->hi, LXR_RANGE);
    }
    return v;
}

/* ---- conversions T(x) ---- */

/* T(b) of a BigInt b (luxia_0.md § 6.6): a real rounded once, straight
   to its type; a Bits type without a range takes the low bits; any other
   integer type must hold the value, through Int64 or UInt64 */
static limba_id big_to(lxl *L, limba_id v, limba_ltype to, uint32_t node)
{
    limba_lxs *S = L->S;
    limba_id toi = lxl_type(L, to);
    const limba_typeinfo *tx = ti(L, to);
    if (is_big(L, to))
        return v;
    if (is_float(L, to))
        return lxl_rt(
            L, toi == LIMBA_T_F32 ? LIMBA_RT_BIG_TO_F32 : LIMBA_RT_BIG_TO_F64,
            toi, &v, 1);
    if (is_modular(L, to) && !(tx->flags & LIMBA_TF_RANGE)) {
        limba_id w = lxl_rt(L, LIMBA_RT_BIG_TO_BITS, LIMBA_T_I64, &v, 1);
        return lxl_conv(L, w, S->ty_bits[3], to);
    }
    limba_ltype via = tx->lo < 0 ? S->ty_int[3] : S->ty_uint[3];
    limba_id slot = lxl_temp(L, via, node);
    uint32_t args[2] = {v, slot};
    limba_id ok =
        lxl_rt(L, tx->lo < 0 ? LIMBA_RT_BIG_TO_I64 : LIMBA_RT_BIG_TO_U64,
               LIMBA_T_I1, args, 2);
    lxl_check(L, ok, LXR_CONVERSION);
    limba_id w = un(L, LIMBA_OP_LOAD, LIMBA_T_I64, slot);
    return lxl_conv(L, w, via, to);
}

/* BigInt(x) of an integer or a real */
static limba_id to_big(lxl *L, limba_id v, limba_ltype from)
{
    limba_id fi = lxl_type(L, from);
    if (is_big(L, from))
        return v;
    if (is_float(L, from)) {
        /* as Int32(x): half away from zero; a NaN or an infinity is a
           conversion error, any other integral value is exact */
        v = un(L, LIMBA_OP_FROUNDA, fi, v);
        double inf = INFINITY;
        limba_id a = cmp(L, true, LIMBA_CC_OGT, v, fconst(L, fi, -inf));
        limba_id b = cmp(L, true, LIMBA_CC_OLT, v, fconst(L, fi, inf));
        lxl_check(L, bin(L, LIMBA_OP_AND, LIMBA_T_I1, a, b), LXR_CONVERSION);
        if (fi == LIMBA_T_F32)
            v = un(L, LIMBA_OP_FPEXT, LIMBA_T_F64, v);
        return lxl_rt(L, LIMBA_RT_BIG_FROM_F64, LIMBA_T_REF, &v, 1);
    }
    limba_id w = lxl_to_i64(L, v, from);
    return lxl_rt(
        L, lxl_signed(L, from) ? LIMBA_RT_BIG_FROM_I64 : LIMBA_RT_BIG_FROM_U64,
        LIMBA_T_REF, &w, 1);
}

limba_id lxl_conv_at(lxl *L, limba_id v, limba_ltype from, limba_ltype to,
                     uint32_t node)
{
    if (is_big(L, from))
        return big_to(L, v, to, node);
    if (is_big(L, to))
        return to_big(L, v, from);
    return lxl_conv(L, v, from, to);
}

limba_id lxl_conv(lxl *L, limba_id v, limba_ltype from, limba_ltype to)
{
    limba_id fi = lxl_type(L, from), toi = lxl_type(L, to);
    const limba_typeinfo *tx = ti(L, to);
    bool ff = is_float(L, from), tf = is_float(L, to);
    if (ff && tf) {
        if (fi == toi)
            return v;
        return un(L, toi == LIMBA_T_F64 ? LIMBA_OP_FPEXT : LIMBA_OP_FPTRUNC,
                  toi, v);
    }
    if (!ff && tf)
        return un(L, lxl_signed(L, from) ? LIMBA_OP_SITOFP : LIMBA_OP_UITOFP,
                  toi, v);
    if (ff && !tf) {
        /* round half away from zero (Ada), then it must fit */
        v = un(L, LIMBA_OP_FROUNDA, fi, v);
        /* the value is an integer now: it fits when it lies between the
           least double not below lo and the greatest not above hi */
        double lo = (double)tx->lo, hi = (double)tx->hi;
        if ((__int128)lo < tx->lo)
            lo = nextafter(lo, INFINITY);
        if ((__int128)hi > tx->hi)
            hi = nextafter(hi, -INFINITY);
        if (fi == LIMBA_T_F32) {
            float flo = (float)lo, fhi = (float)hi;
            if ((double)flo < lo)
                flo = nextafterf(flo, INFINITY);
            if ((double)fhi > hi)
                fhi = nextafterf(fhi, -INFINITY);
            lo = flo;
            hi = fhi;
        }
        limba_id a = cmp(L, true, LIMBA_CC_OGE, v, fconst(L, fi, lo));
        limba_id b = cmp(L, true, LIMBA_CC_OLE, v, fconst(L, fi, hi));
        lxl_check(L, bin(L, LIMBA_OP_AND, LIMBA_T_I1, a, b), LXR_CONVERSION);
        return un(L,
                  lxl_signed(L, to) || tx->lo < 0 ? LIMBA_OP_FPTOSI
                                                  : LIMBA_OP_FPTOUI,
                  toi, v);
    }
    bool position =
        tx->kind == LIMBA_LTK_ENUM && ti(L, from)->kind == LIMBA_LTK_INT;
    if (!position &&
        (tx->kind != LIMBA_LTK_INT || ti(L, from)->kind != LIMBA_LTK_INT)) {
        /* same kind, compatible: a range may narrow */
        return lxl_coerce(L, v, from, to);
    }
    /* integer to integer, or to an enumeration by position (§ 6.6): a
       Bits type takes the low bits; any other must hold the value */
    if (!(is_modular(L, to) && !(tx->flags & LIMBA_TF_RANGE))) {
        limba_id w = lxl_to_i64(L, v, from);
        bool fsg = lxl_signed(L, from);
        __int128 lo = tx->lo, hi = tx->hi;
        limba_id ok = LIMBA_NONE;
        if (fsg && lo > INT64_MAX) {
            /* no value with a sign reaches a range above INT64_MAX */
            ok = cmp(L, false, LIMBA_CC_NE, w, w);
        } else if (fsg) {
            if (lo > INT64_MIN)
                ok = cmp(L, false, LIMBA_CC_SGE, w,
                         lxl_iconst(L, LIMBA_T_I64, (int64_t)lo));
            if (hi < INT64_MAX) {
                limba_id c = cmp(L, false, LIMBA_CC_SLE, w,
                                 lxl_iconst(L, LIMBA_T_I64, (int64_t)hi));
                ok = ok == LIMBA_NONE ? c
                                      : bin(L, LIMBA_OP_AND, LIMBA_T_I1, ok, c);
            }
        } else if (hi < 0) {
            /* no value without a sign is in a range below zero */
            ok = cmp(L, false, LIMBA_CC_NE, w, w);
        } else {
            if (lo > 0)
                ok = cmp(L, false, LIMBA_CC_UGE, w,
                         lxl_iconst(L, LIMBA_T_I64, (int64_t)lo));
            if (hi < (__int128)UINT64_MAX) {
                limba_id c =
                    cmp(L, false, LIMBA_CC_ULE, w,
                        lxl_iconst(L, LIMBA_T_I64, (int64_t)(uint64_t)hi));
                ok = ok == LIMBA_NONE ? c
                                      : bin(L, LIMBA_OP_AND, LIMBA_T_I1, ok, c);
            }
        }
        if (ok != LIMBA_NONE)
            lxl_check(L, ok, LXR_CONVERSION);
    }
    unsigned fb = limba_type_bits(fi), tb = limba_type_bits(toi);
    if (fb == tb)
        return v;
    if (fb > tb)
        return un(L, LIMBA_OP_TRUNC, toi, v);
    return un(L, lxl_signed(L, from) ? LIMBA_OP_SEXT : LIMBA_OP_ZEXT, toi, v);
}

/* ---- arithmetic ---- */

static limba_id arith(lxl *L, uint32_t node, unsigned op, limba_ltype t,
                      limba_id a, limba_id b)
{
    limba_id it = lxl_type(L, t);
    (void)node;
    if (is_big(L, t)) {
        uint32_t args[2] = {a, b};
        if (op == LX_KW_DIV || op == LX_KW_MOD || op == LX_KW_REM) {
            limba_id sg = lxl_rt(L, LIMBA_RT_BIG_SIGN, LIMBA_T_I32, &b, 1);
            lxl_check(
                L,
                cmp(L, false, LIMBA_CC_NE, sg, lxl_iconst(L, LIMBA_T_I32, 0)),
                LXR_DIVZERO);
        }
        unsigned rt = op == LX_PLUS     ? LIMBA_RT_BIG_ADD
                      : op == LX_MINUS  ? LIMBA_RT_BIG_SUB
                      : op == LX_STAR   ? LIMBA_RT_BIG_MUL
                      : op == LX_KW_DIV ? LIMBA_RT_BIG_DIV
                      : op == LX_KW_MOD ? LIMBA_RT_BIG_MOD
                                        : LIMBA_RT_BIG_REM;
        return lxl_rt(L, rt, LIMBA_T_REF, args, 2);
    }
    if (is_float(L, t)) {
        unsigned fop = op == LX_PLUS    ? LIMBA_OP_FADD
                       : op == LX_MINUS ? LIMBA_OP_FSUB
                       : op == LX_STAR  ? LIMBA_OP_FMUL
                                        : LIMBA_OP_FDIV;
        return bin(L, fop, it, a, b);
    }
    bool sg = lxl_signed(L, t), mod = is_modular(L, t);
    unsigned bits = limba_type_bits(it);
    switch (op) {
    case LX_PLUS:
    case LX_MINUS:
    case LX_STAR:
        if (mod)
            return bin(L,
                       op == LX_PLUS    ? LIMBA_OP_ADD
                       : op == LX_MINUS ? LIMBA_OP_SUB
                                        : LIMBA_OP_MUL,
                       it, a, b);
        if (!lxl_overflow_checked(L))
            return bin(L,
                       op == LX_PLUS    ? LIMBA_OP_ADD
                       : op == LX_MINUS ? LIMBA_OP_SUB
                                        : LIMBA_OP_MUL,
                       it, a, b);
        /* checked: the .ov of the IR, with or without a sign (trap 6) */
        if (sg)
            return bin(L,
                       op == LX_PLUS    ? LIMBA_OP_ADDOV
                       : op == LX_MINUS ? LIMBA_OP_SUBOV
                                        : LIMBA_OP_MULOV,
                       it, a, b);
        return bin(L,
                   op == LX_PLUS    ? LIMBA_OP_UADDOV
                   : op == LX_MINUS ? LIMBA_OP_USUBOV
                                    : LIMBA_OP_UMULOV,
                   it, a, b);
    case LX_KW_DIV:
    case LX_KW_MOD:
    case LX_KW_REM: {
        limba_id zero = lxl_iconst(L, it, 0);
        lxl_check(L, cmp(L, false, LIMBA_CC_NE, b, zero), LXR_DIVZERO);
        if (!sg)
            return bin(L, op == LX_KW_DIV ? LIMBA_OP_UDIV : LIMBA_OP_UREM, it,
                       a, b);
        int64_t min = bits == 64 ? INT64_MIN : -(int64_t)(1ull << (bits - 1));
        limba_id amin = cmp(L, false, LIMBA_CC_EQ, a, lxl_iconst(L, it, min));
        limba_id bm1 = cmp(L, false, LIMBA_CC_EQ, b, lxl_iconst(L, it, -1));
        limba_id bad = bin(L, LIMBA_OP_AND, LIMBA_T_I1, amin, bm1);
        if (op == LX_KW_DIV) {
            lxl_check(L, un(L, LIMBA_OP_NOT, LIMBA_T_I1, bad), LXR_OVERFLOW);
            return bin(L, LIMBA_OP_SDIV, it, a, b);
        }
        /* MIN rem -1 is 0: divide by 1 instead, the IR would trap */
        uint32_t so[3] = {bad, lxl_iconst(L, it, 1), b};
        limba_id d = lxl_emit(L, LIMBA_OP_SELECT, it, 0, 0, 0, so, 3);
        limba_id r = bin(L, LIMBA_OP_SREM, it, a, d);
        if (op == LX_KW_REM)
            return r;
        /* mod takes the sign of the divisor */
        limba_id nz = cmp(L, false, LIMBA_CC_NE, r, zero);
        limba_id diff =
            cmp(L, false, LIMBA_CC_SLT, bin(L, LIMBA_OP_XOR, it, r, b), zero);
        limba_id fix = bin(L, LIMBA_OP_AND, LIMBA_T_I1, nz, diff);
        uint32_t so2[3] = {fix, bin(L, LIMBA_OP_ADD, it, r, b), r};
        return lxl_emit(L, LIMBA_OP_SELECT, it, 0, 0, 0, so2, 3);
    }
    }
    return a;
}

/* x ** n of a real x, n an integer (§ 6.3, D165): while n is exact in
   the type of x (|n| <= 2^24 for f32, 2^53 for f64) the pow of the type of
   x and n converted, the exact power rounded once; past that an f32 is
   the pow of f64 rounded to f32, n past 2^32 replaced by +-(2^32 + (n and
   1)), which keeps its sign and parity, and an f64 the pow of |x| with
   the sign of the exact power. A constant n within the bound, or one of
   16 bits or fewer for an f32, 32 for an f64, needs no test */
static limba_id real_int_power(lxl *L, limba_id it, limba_id a, limba_id e,
                               limba_ltype et)
{
    bool f32 = it == LIMBA_T_F32, sg = lxl_signed(L, et);
    unsigned conv = sg ? LIMBA_OP_SITOFP : LIMBA_OP_UITOFP;
    unsigned bits = limba_type_bits(lxl_type(L, et));
    int64_t bound = f32 ? INT64_C(1) << 24 : INT64_C(1) << 53;
    const limba_func *f = limba_ssa_func(L->ssa);
    bool known = f->insts[e].op == LIMBA_OP_ICONST;
    int64_t k = known ? f->insts[e].imm : 0;
    /* the value of a constant in its type, read by the sign of the type */
    if (known && bits < 64)
        k = sg ? (int64_t)((uint64_t)k << (64 - bits)) >> (64 - bits)
               : (int64_t)((uint64_t)k & ((UINT64_C(1) << bits) - 1));
    bool within = known && (sg || k >= 0) && k >= -bound && k <= bound;
    bool unknown_big = known && !within; /* a constant past the bound */
    uint32_t args[2] = {a, un(L, conv, it, e)};
    unsigned exact = f32 ? LIMBA_RT_MATH_POW_F32 : LIMBA_RT_MATH_POW;
    if (within || bits <= (f32 ? 16u : 32u))
        return lxl_rt(L, exact, it, args, 2);
    limba_id n = lxl_to_i64(L, e, et);
    uint32_t var = limba_ssa_var(L->ssa, it);
    limba_id slow = lxl_block(L), join = lxl_block(L);
    if (unknown_big) {
        limba_ssa_br(L->ssa, L->cur, slow);
    } else {
        limba_id fast = lxl_block(L);
        /* |n| <= bound: n + bound <= 2 bound without a sign, or n <= bound */
        limba_id small = sg ? cmp(L, false, LIMBA_CC_ULE,
                                  bin(L, LIMBA_OP_ADD, LIMBA_T_I64, n,
                                      lxl_iconst(L, LIMBA_T_I64, bound)),
                                  lxl_iconst(L, LIMBA_T_I64, 2 * bound))
                            : cmp(L, false, LIMBA_CC_ULE, n,
                                  lxl_iconst(L, LIMBA_T_I64, bound));
        limba_ssa_cbr(L->ssa, L->cur, small, fast, slow);
        limba_ssa_seal(L->ssa, fast);
        L->cur = fast;
        limba_ssa_def(L->ssa, var, L->cur, lxl_rt(L, exact, it, args, 2));
        limba_ssa_br(L->ssa, L->cur, join);
    }
    limba_ssa_seal(L->ssa, slow);
    L->cur = slow;
    limba_id r;
    if (f32) {
        /* past 2^32 only the sign and the parity of n count */
        limba_id two32 = lxl_iconst(L, LIMBA_T_I64, INT64_C(1) << 32);
        limba_id big = sg ? cmp(L, false, LIMBA_CC_UGT,
                                bin(L, LIMBA_OP_ADD, LIMBA_T_I64, n, two32),
                                lxl_iconst(L, LIMBA_T_I64, INT64_C(1) << 33))
                          : cmp(L, false, LIMBA_CC_UGT, n, two32);
        limba_id odd =
            bin(L, LIMBA_OP_AND, LIMBA_T_I64, n, lxl_iconst(L, LIMBA_T_I64, 1));
        limba_id rep = bin(L, LIMBA_OP_ADD, LIMBA_T_I64, two32, odd);
        if (sg) {
            limba_id neg =
                cmp(L, false, LIMBA_CC_SLT, n, lxl_iconst(L, LIMBA_T_I64, 0));
            uint32_t sel[3] = {neg,
                               bin(L, LIMBA_OP_SUB, LIMBA_T_I64,
                                   lxl_iconst(L, LIMBA_T_I64, 0), rep),
                               rep};
            rep = lxl_emit(L, LIMBA_OP_SELECT, LIMBA_T_I64, 0, 0, 0, sel, 3);
        }
        uint32_t pick[3] = {big, rep, n};
        limba_id m =
            lxl_emit(L, LIMBA_OP_SELECT, LIMBA_T_I64, 0, 0, 0, pick, 3);
        uint32_t wide[2] = {un(L, LIMBA_OP_FPEXT, LIMBA_T_F64, a),
                            un(L, conv, LIMBA_T_F64, m)};
        r = un(L, LIMBA_OP_FPTRUNC, LIMBA_T_F32,
               lxl_rt(L, LIMBA_RT_MATH_POW, LIMBA_T_F64, wide, 2));
    } else {
        /* the pow of |x|, with the sign of the exact power: negative when
           x has its sign bit and n is odd */
        limba_id sign =
            cmp(L, false, LIMBA_CC_SLT, un(L, LIMBA_OP_BITCAST, LIMBA_T_I64, a),
                lxl_iconst(L, LIMBA_T_I64, 0));
        uint32_t absx[3] = {sign, un(L, LIMBA_OP_FNEG, LIMBA_T_F64, a), a};
        uint32_t p[2] = {
            lxl_emit(L, LIMBA_OP_SELECT, LIMBA_T_F64, 0, 0, 0, absx, 3),
            un(L, conv, LIMBA_T_F64, n)};
        limba_id q = lxl_rt(L, LIMBA_RT_MATH_POW, LIMBA_T_F64, p, 2);
        limba_id odd = cmp(
            L, false, LIMBA_CC_NE,
            bin(L, LIMBA_OP_AND, LIMBA_T_I64, n, lxl_iconst(L, LIMBA_T_I64, 1)),
            lxl_iconst(L, LIMBA_T_I64, 0));
        uint32_t neg[3] = {bin(L, LIMBA_OP_AND, LIMBA_T_I1, sign, odd),
                           un(L, LIMBA_OP_FNEG, LIMBA_T_F64, q), q};
        r = lxl_emit(L, LIMBA_OP_SELECT, LIMBA_T_F64, 0, 0, 0, neg, 3);
    }
    limba_ssa_def(L->ssa, var, L->cur, r);
    limba_ssa_br(L->ssa, L->cur, join);
    limba_ssa_seal(L->ssa, join);
    L->cur = join;
    return limba_ssa_use(L->ssa, var, join, UINT32_MAX);
}

static limba_id power(lxl *L, uint32_t node, limba_ltype t, limba_id a,
                      limba_id e, limba_ltype et)
{
    limba_id it = lxl_type(L, t);
    if (is_float(L, t) && is_float(L, et)) {
        /* a real exponent has the type of the base (§ 6.3): the pow of
           the type, rounded once (D155) */
        uint32_t args[2] = {a, e};
        return lxl_rt(
            L, it == LIMBA_T_F32 ? LIMBA_RT_MATH_POW_F32 : LIMBA_RT_MATH_POW,
            it, args, 2);
    }
    if (is_float(L, t))
        return real_int_power(L, it, a, e, et);
    if (is_big(L, t)) {
        /* the exponent a Natural too, then read without a sign */
        uint32_t args[2] = {a, lxl_to_i64(L, e, et)};
        if (lxl_signed(L, et))
            lxl_check(L,
                      cmp(L, false, LIMBA_CC_SGE, args[1],
                          lxl_iconst(L, LIMBA_T_I64, 0)),
                      LXR_RANGE);
        return lxl_rt(L, LIMBA_RT_BIG_POW, LIMBA_T_REF, args, 2);
    }
    /* in 64 bits, then the width of t: past it is an overflow, except
       for a Bits type, which wraps */
    (void)node;
    bool sg = lxl_signed(L, t), mod = is_modular(L, t);
    uint32_t args[2] = {lxl_to_i64(L, a, t), lxl_to_i64(L, e, et)};
    if (lxl_signed(L, et)) /* a Natural, as in Ada (§ 4.3) */
        lxl_check(
            L,
            cmp(L, false, LIMBA_CC_SGE, args[1], lxl_iconst(L, LIMBA_T_I64, 0)),
            LXR_RANGE);
    limba_id r = lxl_rt(L,
                        sg    ? LIMBA_RT_INT_POW
                        : mod ? LIMBA_RT_BITS_POW
                              : LIMBA_RT_UINT_POW,
                        LIMBA_T_I64, args, 2);
    unsigned bits = limba_type_bits(it);
    if (bits == 64)
        return r;
    if (!mod) {
        const limba_typeinfo *x = ti(L, lxs_base(L->S, t));
        limba_id ok = cmp(L, false, sg ? LIMBA_CC_SLE : LIMBA_CC_ULE, r,
                          lxl_iconst(L, LIMBA_T_I64, (int64_t)x->hi));
        if (sg)
            ok = bin(L, LIMBA_OP_AND, LIMBA_T_I1, ok,
                     cmp(L, false, LIMBA_CC_SGE, r,
                         lxl_iconst(L, LIMBA_T_I64, (int64_t)x->lo)));
        lxl_check(L, ok, LXR_OVERFLOW);
    }
    return un(L, LIMBA_OP_TRUNC, it, r);
}

static limba_id shift(lxl *L, unsigned op, limba_ltype t, limba_id a,
                      limba_id n, limba_ltype nt)
{
    limba_id it = lxl_type(L, t);
    unsigned bits = limba_type_bits(it);
    limba_id w = lxl_to_i64(L, n, nt);
    lxl_check(L,
              cmp(L, false, LIMBA_CC_ULT, w,
                  lxl_iconst(L, LIMBA_T_I64, (int64_t)bits)),
              LXR_SHIFT);
    limba_id c = bits == 64 ? w : un(L, LIMBA_OP_TRUNC, it, w);
    return bin(L, op == LX_KW_SHL ? LIMBA_OP_SHL : LIMBA_OP_LSHR, it, a, c);
}

static unsigned int_cc(unsigned op, bool sg)
{
    switch (op) {
    case LX_EQ:
        return LIMBA_CC_EQ;
    case LX_NE:
        return LIMBA_CC_NE;
    case LX_LT:
        return sg ? LIMBA_CC_SLT : LIMBA_CC_ULT;
    case LX_LE:
        return sg ? LIMBA_CC_SLE : LIMBA_CC_ULE;
    case LX_GT:
        return sg ? LIMBA_CC_SGT : LIMBA_CC_UGT;
    default:
        return sg ? LIMBA_CC_SGE : LIMBA_CC_UGE;
    }
}

static unsigned float_cc(unsigned op)
{
    switch (op) {
    case LX_EQ:
        return LIMBA_CC_OEQ;
    case LX_NE:
        return LIMBA_CC_UNE;
    case LX_LT:
        return LIMBA_CC_OLT;
    case LX_LE:
        return LIMBA_CC_OLE;
    case LX_GT:
        return LIMBA_CC_OGT;
    default:
        return LIMBA_CC_OGE;
    }
}

static limba_id compare(lxl *L, unsigned op, limba_ltype t, limba_id a,
                        limba_id b)
{
    const limba_typeinfo *x = ti(L, t);
    if (x->kind == LIMBA_LTK_FLOAT)
        return cmp(L, true, float_cc(op), a, b);
    if (x->kind == LIMBA_LTK_STRING || x->kind == LIMBA_LTK_BIGINT) {
        /* by value, never by the handle */
        uint32_t args[2] = {a, b};
        limba_id c = lxl_rt(L,
                            x->kind == LIMBA_LTK_STRING ? LIMBA_RT_STR_CMP
                                                        : LIMBA_RT_BIG_CMP,
                            LIMBA_T_I32, args, 2);
        return cmp(L, false, int_cc(op, true), c,
                   lxl_iconst(L, LIMBA_T_I32, 0));
    }
    return cmp(L, false, int_cc(op, lxl_signed(L, t)), a, b);
}

/* a string from a String or a Char */
static limba_id as_string(lxl *L, limba_id v, limba_ltype t)
{
    if (ti(L, t)->kind == LIMBA_LTK_STRING)
        return v;
    return lxl_rt(L, LIMBA_RT_STR_FROM_CHAR, LIMBA_T_STR, &v, 1);
}

/* a Boolean made of jumps, as a value */
static limba_id bool_value(lxl *L, uint32_t node)
{
    uint32_t var = limba_ssa_var(L->ssa, LIMBA_T_I1);
    limba_id t = lxl_block(L), f = lxl_block(L), join = lxl_block(L);
    lxl_branch(L, node, t, f);
    limba_ssa_seal(L->ssa, t);
    limba_ssa_seal(L->ssa, f);
    L->cur = t;
    limba_ssa_def(L->ssa, var, t, lxl_iconst(L, LIMBA_T_I1, 1));
    limba_ssa_br(L->ssa, t, join);
    L->cur = f;
    limba_ssa_def(L->ssa, var, f, lxl_iconst(L, LIMBA_T_I1, 0));
    limba_ssa_br(L->ssa, f, join);
    limba_ssa_seal(L->ssa, join);
    L->cur = join;
    return limba_ssa_use(L->ssa, var, join, UINT32_MAX);
}

static bool is_logic(const lxl *L, uint32_t node)
{
    const limba_lx_node *x = nd(L, node);
    if (x->kind == LXN_BINARY && (x->op == LX_KW_AND || x->op == LX_KW_OR))
        return ti(L, ntype(L, node))->kind == LIMBA_LTK_BOOL;
    if (x->kind == LXN_UNARY && x->op == LX_KW_NOT)
        return ti(L, ntype(L, node))->kind == LIMBA_LTK_BOOL;
    return false;
}

void lxl_branch(lxl *L, uint32_t node, limba_id t, limba_id f)
{
    limba_lx_node *x = nd(L, node);
    if (x->kind == LXN_BINARY && is_logic(L, node)) {
        limba_id mid = lxl_block(L);
        if (x->op == LX_KW_AND)
            lxl_branch(L, x->a, mid, f);
        else
            lxl_branch(L, x->a, t, mid);
        limba_ssa_seal(L->ssa, mid);
        L->cur = mid;
        lxl_branch(L, nd(L, node)->b, t, f);
        return;
    }
    if (x->kind == LXN_UNARY && is_logic(L, node)) {
        lxl_branch(L, x->a, f, t);
        return;
    }
    limba_id c = lxl_value(L, node);
    limba_ssa_cbr(L->ssa, L->cur, c, t, f);
}

/* ---- designators ---- */

limba_id lxl_var_addr(lxl *L, limba_sym s)
{
    const lxl_store *st = &L->store[s];
    if (st->kind == LXL_GLOBAL)
        return lxl_emit(L, LIMBA_OP_GADDR, LIMBA_T_PTR, 0, st->global, 0, NULL,
                        0);
    return st->addr;
}

static limba_id nil_checked(lxl *L, limba_id p)
{
    limba_id null = lxl_emit(L, LIMBA_OP_NULLV, LIMBA_T_PTR, 0, 0, 0, NULL, 0);
    lxl_check(L, cmp(L, false, LIMBA_CC_NE, p, null), LXR_NIL);
    lxl_via_set(L, p, p);
    return p;
}

/* the address of what a pointer or an aggregate designator names; a nil
   pointer is reported at node at (the . or the [ that goes through it) */
static limba_id base_addr(lxl *L, uint32_t base, uint32_t at)
{
    limba_ltype bt = ntype(L, base);
    if (ti(L, bt)->kind == LIMBA_LTK_POINTER) {
        limba_id p = lxl_value(L, base);
        lxl_at(L, at);
        return nil_checked(L, p);
    }
    return lxl_addr(L, base);
}

/* the storage of an array: its address, and for an open or computed one
   the length or the bounds */
void lxl_array_parts(lxl *L, uint32_t base, uint32_t at, limba_id *p,
                     limba_id *len, limba_id *lo, limba_id *hi)
{
    *len = *lo = *hi = LIMBA_NONE;
    limba_lx_node *x = nd(L, base);
    limba_ltype bt = ntype(L, base);
    L->heap_disp = 0;
    limba_ltype pt = x->kind == LXN_DEREF ? ntype(L, x->a) : bt;
    if (ti(L, pt)->kind == LIMBA_LTK_POINTER &&
        ti(L, ti(L, pt)->elem)->kind == LIMBA_LTK_OPEN) {
        /* an array made by new, in the canonical form (progetto_ir.md
           § 4): nil, dangling, its bounds at the head of the block (i64
           values), its elements from + 16 */
        limba_id pv = lxl_value(L, x->kind == LXN_DEREF ? x->a : base);
        lxl_at(L, at);
        nil_checked(L, pv);
        lxl_live(L, pv);
        *lo = un(L, LIMBA_OP_LOADINV, LIMBA_T_I64, pv);
        *hi = un(L, LIMBA_OP_LOADINV, LIMBA_T_I64,
                 addr(L, pv, lxl_iconst(L, LIMBA_T_I64, 0), 0, 8));
        *p = pv;
        /* of more indices: the bounds of each, then the cells */
        L->heap_disp = 16 * lxl_dims(L, ti(L, pt)->elem);
        return;
    }
    if (x->kind == LXN_REF && L->S->sym[base]) {
        const lxl_store *st = &L->store[L->S->sym[base]];
        if (st->kind == LXL_OPEN) {
            *p = st->addr;
            *lo = st->lo; /* i64 values */
            *hi = st->hi;
            return;
        }
        if (st->kind == LXL_DYN) {
            *p = st->addr;
            *lo = st->lo;
            *hi = st->hi;
            return;
        }
    }
    *p = ti(L, bt)->kind == LIMBA_LTK_POINTER ? base_addr(L, base, at)
                                              : lxl_addr(L, base);
}

uint32_t lxl_multi_parts(lxl *L, uint32_t a, uint32_t at, limba_id *base,
                         limba_id *lo, limba_id *hi)
{
    limba_ltype t = ntype(L, a);
    if (ti(L, t)->kind == LIMBA_LTK_POINTER)
        t = ti(L, t)->elem;
    uint32_t n = lxl_dims(L, t);
    limba_id p, len, l, h;
    lxl_array_parts(L, a, at, &p, &len, &l, &h);
    int64_t disp = L->heap_disp;
    const limba_typeinfo *x = ti(L, t);
    const lxl_store *st = nd(L, a)->kind == LXN_REF && L->S->sym[a]
                              ? &L->store[L->S->sym[a]]
                              : NULL;
    limba_id zero = lxl_iconst(L, LIMBA_T_I64, 0);
    *base = p;
    if (disp) {
        /* made by new: the bounds at the head of the block */
        lo[0] = l;
        hi[0] = h;
        for (uint32_t d = 1; d < n; d++) {
            lo[d] = un(L, LIMBA_OP_LOADINV, LIMBA_T_I64,
                       addr(L, p, zero, 0, (int64_t)(16 * d)));
            hi[d] = un(L, LIMBA_OP_LOADINV, LIMBA_T_I64,
                       addr(L, p, zero, 0, (int64_t)(16 * d + 8)));
        }
        *base = addr(L, p, zero, 0, disp);
    } else if (x->kind == LIMBA_LTK_OPEN || (x->flags & LIMBA_TF_DYNAMIC)) {
        lo[0] = x->kind == LIMBA_LTK_OPEN ? l : lxl_to_i64(L, l, x->index);
        hi[0] = x->kind == LIMBA_LTK_OPEN ? h : lxl_to_i64(L, h, x->index);
        for (uint32_t d = 1; d < n; d++) {
            lo[d] = st->dims[2 * (d - 1)];
            hi[d] = st->dims[2 * (d - 1) + 1];
        }
    } else {
        limba_ltype lt = t;
        for (uint32_t d = 0; d < n; d++, lt = ti(L, lt)->elem) {
            const limba_typeinfo *ix = ti(L, ti(L, lt)->index);
            lo[d] = lxl_iconst(L, LIMBA_T_I64, (int64_t)ix->lo);
            hi[d] = lxl_iconst(L, LIMBA_T_I64, (int64_t)(uint64_t)ix->hi);
        }
    }
    return n;
}

/* a[i1, ..., in] of an array of more indices: the address of the cell,
   by rows (the last index the fastest); the array first, then each index
   from the left, checked against the bounds of its own */
static limba_id multi_addr(lxl *L, uint32_t node)
{
    uint32_t *idx = NULL, n = 0, cap = 0, cur = node, root;
    for (;;) {
        LIMBA_GROW(idx, n, cap);
        idx[n++] = nd(L, cur)->b;
        uint32_t b = nd(L, cur)->a;
        if (nd(L, b)->kind == LXN_INDEX && nd(L, b)->op == LX_COMMA) {
            cur = b;
        } else {
            root = b;
            break;
        }
    }
    for (uint32_t i = 0; i < n / 2; i++) {
        uint32_t t = idx[i];
        idx[i] = idx[n - 1 - i];
        idx[n - 1 - i] = t;
    }
    limba_id *lo = limba_xmalloc(2 * n * sizeof(*lo)), *hi = lo + n, p;
    lxl_multi_parts(L, root, node, &p, lo, hi);
    limba_ltype lt = ntype(L, root);
    if (ti(L, lt)->kind == LIMBA_LTK_POINTER)
        lt = ti(L, lt)->elem;
    limba_id off = LIMBA_NONE;
    for (uint32_t k = 0; k < n; k++, lt = ti(L, lt)->elem) {
        limba_id i = lxl_value(L, idx[k]);
        limba_ltype it = ntype(L, idx[k]);
        lxl_at(L, node);
        limba_id i64 = lxl_to_i64(L, i, it);
        bool sg = lxl_signed(L, ti(L, lt)->index);
        limba_id a =
            cmp(L, false, sg ? LIMBA_CC_SGE : LIMBA_CC_UGE, i64, lo[k]);
        limba_id b =
            cmp(L, false, sg ? LIMBA_CC_SLE : LIMBA_CC_ULE, i64, hi[k]);
        lxl_check(L, bin(L, LIMBA_OP_AND, LIMBA_T_I1, a, b), LXR_INDEX);
        limba_id pos = bin(L, LIMBA_OP_SUB, LIMBA_T_I64, i64, lo[k]);
        if (k == 0) {
            off = pos;
        } else {
            limba_id dlen = bin(L, LIMBA_OP_ADD, LIMBA_T_I64,
                                bin(L, LIMBA_OP_SUB, LIMBA_T_I64, hi[k], lo[k]),
                                lxl_iconst(L, LIMBA_T_I64, 1));
            off = bin(L, LIMBA_OP_ADD, LIMBA_T_I64,
                      bin(L, LIMBA_OP_MUL, LIMBA_T_I64, off, dlen), pos);
        }
    }
    free(lo);
    free(idx);
    return addr(L, p, off, (int64_t)ti(L, lt)->size, 0);
}

static limba_id index_addr(lxl *L, uint32_t node)
{
    limba_lx_node *x = nd(L, node);
    uint32_t base = x->a, idx = x->b;
    if (nd(L, base)->kind == LXN_INDEX && nd(L, base)->op == LX_COMMA)
        return multi_addr(L, node);
    limba_ltype bt = ntype(L, base);
    if (ti(L, bt)->kind == LIMBA_LTK_POINTER)
        bt = ti(L, bt)->elem;
    const limba_typeinfo *at = ti(L, bt);
    limba_id p, len, lo, hi;
    lxl_array_parts(L, base, node, &p, &len, &lo, &hi);
    int64_t disp = L->heap_disp;
    limba_id i = lxl_value(L, idx);
    limba_ltype it = ntype(L, idx);
    lxl_at(L, node);
    limba_id i64 = lxl_to_i64(L, i, it);
    uint64_t esize = ti(L, at->elem)->size;
    bool known = lxl_in_bounds(L, base, idx);
    if (at->kind == LIMBA_LTK_OPEN) {
        /* the bounds of the argument, i64 values */
        bool osg = lxl_signed(L, at->index);
        limba_id a = cmp(L, false, osg ? LIMBA_CC_SGE : LIMBA_CC_UGE, i64, lo);
        limba_id b = cmp(L, false, osg ? LIMBA_CC_SLE : LIMBA_CC_ULE, i64, hi);
        if (!known)
            lxl_check(L, bin(L, LIMBA_OP_AND, LIMBA_T_I1, a, b), LXR_INDEX);
        return addr(L, p, bin(L, LIMBA_OP_SUB, LIMBA_T_I64, i64, lo),
                    (int64_t)esize, disp);
    }
    const limba_typeinfo *ix = ti(L, at->index);
    bool sg = lxl_signed(L, at->index);
    limba_id off;
    if (at->flags & LIMBA_TF_DYNAMIC) {
        limba_id lo64 = lxl_to_i64(L, lo, at->index),
                 hi64 = lxl_to_i64(L, hi, at->index);
        limba_id a = cmp(L, false, sg ? LIMBA_CC_SGE : LIMBA_CC_UGE, i64, lo64);
        limba_id b = cmp(L, false, sg ? LIMBA_CC_SLE : LIMBA_CC_ULE, i64, hi64);
        if (!known)
            lxl_check(L, bin(L, LIMBA_OP_AND, LIMBA_T_I1, a, b), LXR_INDEX);
        off = bin(L, LIMBA_OP_SUB, LIMBA_T_I64, i64, lo64);
    } else {
        if (!known)
            check_range(L, i, it, ix->lo, ix->hi, LXR_INDEX);
        off = bin(L, LIMBA_OP_SUB, LIMBA_T_I64, i64,
                  lxl_iconst(L, LIMBA_T_I64, (int64_t)ix->lo));
    }
    return addr(L, p, off, (int64_t)esize, 0);
}

/* ---- aggregates (§ 6.8) ---- */

/* a value of an aggregate, computed once: a scalar, or the address of a
   record or an array */
typedef struct {
    limba_id v, src;
    limba_ltype t;
} agg_val;

static agg_val agg_eval(lxl *L, uint32_t vn, limba_ltype t)
{
    agg_val r = {LIMBA_NONE, LIMBA_NONE, t};
    if (nd(L, vn)->kind == LXN_AGG) {
        r.src = lxl_temp(L, t, vn);
        lxl_agg_fill(L, vn, r.src, t);
    } else if (!lxl_scalar(L, t)) {
        r.src = lxl_addr(L, vn);
    } else {
        r.v = lxl_value(L, vn);
        lxl_at(L, vn); /* a range is checked at the component */
        r.v = lxl_coerce(L, r.v, ntype(L, vn), t);
    }
    return r;
}

static void agg_store(lxl *L, agg_val e, limba_id a)
{
    if (e.src != LIMBA_NONE)
        lxl_copy(L, a, e.src, e.t);
    else
        store(L, e.v, a);
}

/* component value vn into the memory at a: an aggregate straight in */
static void agg_put(lxl *L, uint32_t vn, limba_id a, limba_ltype t)
{
    if (nd(L, vn)->kind == LXN_AGG)
        lxl_agg_fill(L, vn, a, t);
    else
        agg_store(L, agg_eval(L, vn, t), a);
}

/* the element positions from pos (an i64 value), count of them, all
   given e; with spans, those whose index (position + base, an i64
   value) falls in one of them are left alone */
typedef struct {
    __int128 lo, hi; /* values of the index, exact */
} agg_skip;

static void agg_run(lxl *L, limba_id p, limba_ltype et, limba_id pos,
                    limba_id count, agg_val e, const agg_skip *skip,
                    uint32_t nskip, limba_id base, bool sg)
{
    int64_t esize = (int64_t)ti(L, et)->size;
    limba_id head = lxl_block(L), body = lxl_block(L), out = lxl_block(L);
    uint32_t k = limba_ssa_var(L->ssa, LIMBA_T_I64);
    limba_ssa_def(L->ssa, k, L->cur, lxl_iconst(L, LIMBA_T_I64, 0));
    limba_ssa_br(L->ssa, L->cur, head);
    L->cur = head;
    limba_id kv = limba_ssa_use(L->ssa, k, head, UINT32_MAX);
    limba_id more = cmp(L, false, LIMBA_CC_SLT, kv, count);
    limba_ssa_cbr(L->ssa, head, more, body, out);
    limba_ssa_seal(L->ssa, body);
    L->cur = body;
    limba_id at = bin(L, LIMBA_OP_ADD, LIMBA_T_I64, pos, kv);
    limba_id next = LIMBA_NONE;
    if (nskip) {
        /* an index named elsewhere keeps its value */
        limba_id i = bin(L, LIMBA_OP_ADD, LIMBA_T_I64, at, base), named = 0;
        for (uint32_t j = 0; j < nskip; j++) {
            limba_id a = cmp(L, false, sg ? LIMBA_CC_SGE : LIMBA_CC_UGE, i,
                             lxl_iconst(L, LIMBA_T_I64, (int64_t)skip[j].lo));
            limba_id b = cmp(L, false, sg ? LIMBA_CC_SLE : LIMBA_CC_ULE, i,
                             lxl_iconst(L, LIMBA_T_I64, (int64_t)skip[j].hi));
            limba_id in = bin(L, LIMBA_OP_AND, LIMBA_T_I1, a, b);
            named = j ? bin(L, LIMBA_OP_OR, LIMBA_T_I1, named, in) : in;
        }
        limba_id put = lxl_block(L);
        next = lxl_block(L);
        limba_ssa_cbr(L->ssa, L->cur, named, next, put);
        limba_ssa_seal(L->ssa, put);
        L->cur = put;
    }
    agg_store(L, e, addr(L, p, at, esize, 0));
    if (next != LIMBA_NONE) {
        limba_ssa_br(L->ssa, L->cur, next);
        limba_ssa_seal(L->ssa, next);
        L->cur = next;
    }
    limba_ssa_def(
        L->ssa, k, L->cur,
        bin(L, LIMBA_OP_ADD, LIMBA_T_I64, kv, lxl_iconst(L, LIMBA_T_I64, 1)));
    limba_ssa_br(L->ssa, L->cur, head);
    limba_ssa_seal(L->ssa, head);
    limba_ssa_seal(L->ssa, out);
    L->cur = out;
}

/* constant positions from..to (inclusive) given e: a few written out, more
   in a loop */
static void agg_span_put(lxl *L, limba_id p, limba_ltype et, __int128 from,
                         __int128 to, agg_val e)
{
    int64_t esize = (int64_t)ti(L, et)->size;
    if (to - from < 8) {
        for (__int128 j = from; j <= to; j++)
            agg_store(L, e,
                      addr(L, p, lxl_iconst(L, LIMBA_T_I64, 0), 0,
                           (int64_t)j * esize));
        return;
    }
    agg_run(L, p, et, lxl_iconst(L, LIMBA_T_I64, (int64_t)from),
            lxl_iconst(L, LIMBA_T_I64, (int64_t)(to - from + 1)), e, NULL, 0,
            LIMBA_NONE, false);
}

static __int128 agg_int(lxl *L, uint32_t node)
{
    __int128 v = 0;
    lxs_value_to_int(L->S, L->S->val[node], &v);
    return v;
}

/* the elements of array aggregate node into p: fixed bounds (lo, len), or
   computed ones (dlo, dhi: i64 values, dlo != LIMBA_NONE) */
static void agg_elems(lxl *L, uint32_t node, limba_id p, limba_ltype t,
                      limba_id dlo, limba_id dhi)
{
    const limba_typeinfo *x = ti(L, t);
    limba_ltype et = x->elem, it = x->index;
    bool sg = lxl_signed(L, lxs_base(L->S, it));
    int64_t esize = (int64_t)ti(L, et)->size;
    bool dyn = dlo != LIMBA_NONE;
    __int128 lo = dyn ? 0 : ti(L, it)->lo,
             len = dyn ? 0 : ti(L, it)->hi - lo + 1;
    uint32_t list = nd(L, node)->a, n = nd(L, list)->b, npos = 0, other = 0;
    bool named = false;
    __int128 nlo = 0, nhi = 0;
    for (uint32_t i = 0; i < n; i++) {
        const limba_lx_node *c = nd(L, list_at(L, list, i));
        if (c->op == LX_KW_ELSE) {
            other = list_at(L, list, i);
        } else if (c->a) {
            __int128 a = agg_int(L, c->a), b = c->b ? agg_int(L, c->b) : a;
            if (!named || a < nlo)
                nlo = a;
            if (!named || b > nhi)
                nhi = b;
            named = true;
        } else {
            npos++;
        }
    }
    limba_id dlen = LIMBA_NONE;
    if (dyn) {
        /* the length, and what the aggregate needs of the bounds, checked
           before any component (§ 6.8) */
        limba_id empty =
            cmp(L, false, sg ? LIMBA_CC_SLT : LIMBA_CC_ULT, dhi, dlo);
        dlen = lxl_count(L, empty, dlo, dhi);
        lxl_at(L, node);
        if (!named) {
            limba_id np = lxl_iconst(L, LIMBA_T_I64, npos);
            /* another length: as an array of another length (§ 7.1) */
            lxl_check(
                L, cmp(L, false, other ? LIMBA_CC_SLE : LIMBA_CC_EQ, np, dlen),
                LXR_LENGTH);
        } else if (!other) {
            limba_id a = cmp(L, false, LIMBA_CC_EQ, dlo,
                             lxl_iconst(L, LIMBA_T_I64, (int64_t)nlo));
            limba_id b = cmp(L, false, LIMBA_CC_EQ, dhi,
                             lxl_iconst(L, LIMBA_T_I64, (int64_t)nhi));
            lxl_check(L, bin(L, LIMBA_OP_AND, LIMBA_T_I1, a, b), LXR_RANGE);
        }
    }
    agg_skip *skip = NULL;
    uint32_t nskip = 0, cap = 0, k = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t comp = list_at(L, list, i);
        const limba_lx_node *c = nd(L, comp);
        if (c->op == LX_KW_ELSE)
            continue;
        if (!c->a) {
            /* positional: the k-th element */
            agg_put(L, c->c,
                    addr(L, p, lxl_iconst(L, LIMBA_T_I64, 0), 0,
                         (int64_t)k * esize),
                    et);
            k++;
            continue;
        }
        __int128 a = agg_int(L, c->a), b = c->b ? agg_int(L, c->b) : a;
        LIMBA_GROW(skip, nskip, cap);
        skip[nskip++] = (agg_skip){a, b};
        if (!dyn) {
            if (a == b)
                agg_put(L, c->c,
                        addr(L, p, lxl_iconst(L, LIMBA_T_I64, 0), 0,
                             (int64_t)(a - lo) * esize),
                        et);
            else
                agg_span_put(L, p, et, a - lo, b - lo, agg_eval(L, c->c, et));
            continue;
        }
        /* computed bounds: each end within them, at the index */
        limba_id ai = lxl_iconst(L, LIMBA_T_I64, (int64_t)a);
        limba_id bi = lxl_iconst(L, LIMBA_T_I64, (int64_t)b);
        lxl_at(L, c->a);
        limba_id in1 =
            bin(L, LIMBA_OP_AND, LIMBA_T_I1,
                cmp(L, false, sg ? LIMBA_CC_SGE : LIMBA_CC_UGE, ai, dlo),
                cmp(L, false, sg ? LIMBA_CC_SLE : LIMBA_CC_ULE, bi, dhi));
        lxl_check(L, in1, LXR_INDEX);
        limba_id pos = bin(L, LIMBA_OP_SUB, LIMBA_T_I64, ai, dlo);
        if (a == b)
            agg_put(L, c->c, addr(L, p, pos, esize, 0), et);
        else
            agg_run(L, p, et, pos,
                    lxl_iconst(L, LIMBA_T_I64, (int64_t)(b - a + 1)),
                    agg_eval(L, c->c, et), NULL, 0, LIMBA_NONE, sg);
    }
    if (other) {
        agg_val e = agg_eval(L, nd(L, other)->c, et);
        if (dyn && !named) {
            limba_id np = lxl_iconst(L, LIMBA_T_I64, npos);
            agg_run(L, p, et, np, bin(L, LIMBA_OP_SUB, LIMBA_T_I64, dlen, np),
                    e, NULL, 0, LIMBA_NONE, sg);
        } else if (dyn) {
            agg_run(L, p, et, lxl_iconst(L, LIMBA_T_I64, 0), dlen, e, skip,
                    nskip, dlo, sg);
        } else if (!named) {
            agg_span_put(L, p, et, npos, len - 1, e);
        } else {
            /* the runs between the indices named */
            for (uint32_t i = 1; i < nskip; i++)
                for (uint32_t j = i; j > 0 && skip[j].lo < skip[j - 1].lo;
                     j--) {
                    agg_skip s2 = skip[j];
                    skip[j] = skip[j - 1];
                    skip[j - 1] = s2;
                }
            __int128 from = lo;
            for (uint32_t i = 0; i <= nskip; i++) {
                __int128 to = i < nskip ? skip[i].lo - 1 : lo + len - 1;
                if (to >= from)
                    agg_span_put(L, p, et, from - lo, to - lo, e);
                if (i < nskip)
                    from = skip[i].hi + 1;
            }
        }
    }
    free(skip);
}

void lxl_agg_fill(lxl *L, uint32_t node, limba_id dst, limba_ltype t)
{
    const limba_typeinfo *x = ti(L, t);
    if (x->kind == LIMBA_LTK_RECORD) {
        uint32_t list = nd(L, node)->a;
        for (uint32_t i = 0; i < nd(L, list)->b; i++) {
            const limba_lx_node *c = nd(L, list_at(L, list, i));
            const limba_field *f = &L->S->ts.field[x->first + c->d - 1];
            agg_put(L, c->c,
                    addr(L, dst, lxl_iconst(L, LIMBA_T_I64, 0), 0,
                         (int64_t)f->offset),
                    f->type);
        }
        return;
    }
    agg_elems(L, node, dst, t, LIMBA_NONE, LIMBA_NONE);
}

void lxl_agg_fill_dyn(lxl *L, uint32_t node, limba_id p, limba_ltype t,
                      limba_id lo, limba_id hi)
{
    agg_elems(L, node, p, t, lo, hi);
}

void lxl_put_at(lxl *L, limba_id p, uint64_t off, uint32_t vn, limba_ltype t)
{
    agg_put(L, vn, addr(L, p, lxl_iconst(L, LIMBA_T_I64, 0), 0, (int64_t)off),
            t);
}

void lxl_put_run(lxl *L, limba_id p, uint64_t off, uint64_t count, uint32_t vn,
                 limba_ltype et)
{
    limba_id b = addr(L, p, lxl_iconst(L, LIMBA_T_I64, 0), 0, (int64_t)off);
    agg_run(L, b, et, lxl_iconst(L, LIMBA_T_I64, 0),
            lxl_iconst(L, LIMBA_T_I64, (int64_t)count), agg_eval(L, vn, et),
            NULL, 0, LIMBA_NONE, false);
}

limba_id lxl_addr(lxl *L, uint32_t node)
{
    limba_lx_node *x = nd(L, node);
    switch (x->kind) {
    case LXN_REF: {
        limba_sym s = L->S->sym[node];
        return lxl_var_addr(L, s);
    }
    case LXN_SEL: {
        uint32_t base = x->a, fname = x->b;
        limba_ltype bt = ntype(L, base);
        if (ti(L, bt)->kind == LIMBA_LTK_POINTER)
            bt = ti(L, bt)->elem;
        const limba_typeinfo *r = ti(L, bt);
        uint64_t off = 0;
        for (uint32_t i = 0; i < r->count; i++)
            if (L->S->ts.field[r->first + i].name == fname)
                off = L->S->ts.field[r->first + i].offset;
        limba_id b = base_addr(L, base, node);
        lxl_at(L, node);
        return addr(L, b, lxl_iconst(L, LIMBA_T_I64, 0), 0, (int64_t)off);
    }
    case LXN_INDEX:
        return index_addr(L, node);
    case LXN_DEREF: {
        limba_id p = lxl_value(L, x->a);
        lxl_at(L, node);
        return nil_checked(L, p);
    }
    case LXN_CALL: {
        /* a record or an array result: the slot the call filled */
        limba_id r;
        lxl_call(L, node, &r);
        return r;
    }
    case LXN_BINARY:
    case LXN_UNARY:
        /* an operator the program defined, its result a record or an
           array: the slot the call filled */
        if (L->S->sym[node])
            return lxl_value(L, node);
        break;
    case LXN_AGG: {
        /* a value: computed whole in a slot of its own, then copied
           (§ 6.8) */
        limba_ltype t = ntype(L, node);
        limba_id tmp = lxl_temp(L, t, node);
        lxl_agg_fill(L, node, tmp, t);
        return tmp;
    }
    }
    return lxl_emit(L, LIMBA_OP_NULLV, LIMBA_T_PTR, 0, 0, 0, NULL, 0);
}

/* ---- values ---- */

/* new(A range lo..hi): the bounds from the left, checked (those of a
   non-empty array in a subtype index), a length and a size in bytes
   within INT64_MAX, else out of memory (§ 3.7), then the block:
   lo and hi as i64 values, the elements from + 16, as § 3.11 wants them
   (§ 9.7, progetto_ir.md § 4) */
/* the number of elements of a computed array lo..hi (i64 values),
   empty if empty: hi - lo + 1, a length past INT64_MAX out of memory, no
   check (§ 3.7) */
limba_id lxl_count(lxl *L, limba_id empty, limba_id lo, limba_id hi)
{
    limba_id d = bin(L, LIMBA_OP_SUB, LIMBA_T_I64, hi, lo);
    limba_id fits =
        cmp(L, false, LIMBA_CC_ULT, d, lxl_iconst(L, LIMBA_T_I64, INT64_MAX));
    limba_id ok = bin(L, LIMBA_OP_OR, LIMBA_T_I1, empty, fits);
    lxl_emit(L, LIMBA_OP_CHECK, LIMBA_T_VOID, 0, LIMBA_TRAP_NOMEM, 0, &ok, 1);
    uint32_t sel[3] = {
        empty, lxl_iconst(L, LIMBA_T_I64, 0),
        bin(L, LIMBA_OP_ADD, LIMBA_T_I64, d, lxl_iconst(L, LIMBA_T_I64, 1))};
    return lxl_emit(L, LIMBA_OP_SELECT, LIMBA_T_I64, 0, 0, 0, sel, 3);
}

/* the bounds lo..hi of an index of type ix given to new, i64 values:
   checked against a range index; the cells of that index */
static limba_id new_bounds(lxl *L, uint32_t node, limba_ltype ix, limba_id lo,
                           limba_id hi)
{
    limba_ltype ib = lxs_base(L->S, ix);
    bool sg = lxl_signed(L, ib);
    limba_id empty = cmp(L, false, sg ? LIMBA_CC_SLT : LIMBA_CC_ULT, hi, lo);
    const limba_typeinfo *ii = ti(L, ix);
    if (ii->flags & LIMBA_TF_RANGE) {
        limba_id a = cmp(L, false, sg ? LIMBA_CC_SGE : LIMBA_CC_UGE, lo,
                         lxl_iconst(L, LIMBA_T_I64, (int64_t)ii->lo));
        limba_id b = cmp(L, false, sg ? LIMBA_CC_SLE : LIMBA_CC_ULE, hi,
                         lxl_iconst(L, LIMBA_T_I64, (int64_t)(uint64_t)ii->hi));
        lxl_at(L, node);
        lxl_check(L,
                  bin(L, LIMBA_OP_OR, LIMBA_T_I1, empty,
                      bin(L, LIMBA_OP_AND, LIMBA_T_I1, a, b)),
                  LXR_RANGE);
    }
    return lxl_count(L, empty, lo, hi);
}

static limba_id new_array(lxl *L, uint32_t node)
{
    const limba_lx_node *tn = nd(L, nd(L, node)->a);
    limba_ltype at = ti(L, ntype(L, node))->elem;
    const limba_typeinfo *x = ti(L, at);
    limba_ltype ix = x->index, ib = lxs_base(L->S, ix);
    limba_ltype el = lxl_cell_type(L, at);
    uint32_t dims = lxl_dims(L, at), more = nd(L, node)->b;
    /* the bounds of each index from the left, all before the block */
    limba_id *bl = limba_xmalloc(2 * dims * sizeof(*bl)), *bh = bl + dims;
    bl[0] = lxl_to_i64(L, lxl_value(L, tn->b), ib);
    bh[0] = lxl_to_i64(L, lxl_value(L, tn->c), ib);
    limba_ltype lev = at;
    for (uint32_t d = 1; d < dims; d++) {
        lev = ti(L, lev)->elem;
        limba_ltype lb = lxs_base(L->S, ti(L, lev)->index);
        const limba_lx_node *rg = nd(L, list_at(L, more, d - 1));
        bl[d] = lxl_to_i64(L, lxl_value(L, rg->a), lb);
        bh[d] = lxl_to_i64(L, lxl_value(L, rg->b), lb);
    }
    lxl_at(L, node);
    limba_id n = new_bounds(L, node, ix, bl[0], bh[0]);
    lev = at;
    for (uint32_t d = 1; d < dims; d++) {
        lev = ti(L, lev)->elem;
        limba_id k = new_bounds(L, node, ti(L, lev)->index, bl[d], bh[d]);
        /* n * k past INT64_MAX: out of memory, not a block too small */
        limba_id zero = lxl_iconst(L, LIMBA_T_I64, 0);
        uint32_t sel[3] = {cmp(L, false, LIMBA_CC_EQ, k, zero),
                           lxl_iconst(L, LIMBA_T_I64, 1), k};
        limba_id kk =
            lxl_emit(L, LIMBA_OP_SELECT, LIMBA_T_I64, 0, 0, 0, sel, 3);
        limba_id room = cmp(L, false, LIMBA_CC_ULE, n,
                            bin(L, LIMBA_OP_UDIV, LIMBA_T_I64,
                                lxl_iconst(L, LIMBA_T_I64, INT64_MAX), kk));
        lxl_emit(L, LIMBA_OP_CHECK, LIMBA_T_VOID, 0, LIMBA_TRAP_NOMEM, 0, &room,
                 1);
        n = bin(L, LIMBA_OP_MUL, LIMBA_T_I64, n, k);
    }
    limba_id lo = bl[0], hi = bh[0];
    int64_t head = 16 * (int64_t)dims;
    /* 16 + n * size never past INT64_MAX: out of memory, not a block too
       small (this is no check: it cannot be suppressed) */
    uint64_t esize = ti(L, el)->size ? ti(L, el)->size : 1;
    limba_id room =
        cmp(L, false, LIMBA_CC_ULE, n,
            lxl_iconst(L, LIMBA_T_I64, (int64_t)((INT64_MAX - head) / esize)));
    lxl_emit(L, LIMBA_OP_CHECK, LIMBA_T_VOID, 0, LIMBA_TRAP_NOMEM, 0, &room, 1);
    limba_id data = bin(L, LIMBA_OP_MUL, LIMBA_T_I64, n,
                        lxl_iconst(L, LIMBA_T_I64, (int64_t)esize));
    limba_id bytes = bin(L, LIMBA_OP_ADD, LIMBA_T_I64, data,
                         lxl_iconst(L, LIMBA_T_I64, head));
    limba_id p = lxl_rt(L, LIMBA_RT_MEM_ALLOC, LIMBA_T_PTR, &bytes, 1);
    uint32_t z[3] = {p, lxl_iconst(L, LIMBA_T_I8, 0), bytes};
    lxl_emit(L, LIMBA_OP_MEMSET, LIMBA_T_VOID, 0, 0, 0, z, 3);
    uint32_t s1[2] = {lo, p};
    lxl_emit(L, LIMBA_OP_STORE, LIMBA_T_VOID, 0, 0, 0, s1, 2);
    uint32_t a8[2] = {p, lxl_iconst(L, LIMBA_T_I64, 0)};
    uint32_t s2[2] = {hi,
                      lxl_emit(L, LIMBA_OP_ADDR, LIMBA_T_PTR, 0, 0, 8, a8, 2)};
    lxl_emit(L, LIMBA_OP_STORE, LIMBA_T_VOID, 0, 0, 0, s2, 2);
    for (uint32_t d = 1; d < dims; d++) {
        /* the bounds of the next indices after the first's */
        for (int j = 0; j < 2; j++) {
            uint32_t ad[2] = {p, lxl_iconst(L, LIMBA_T_I64, 0)};
            uint32_t sd[2] = {j ? bh[d] : bl[d],
                              lxl_emit(L, LIMBA_OP_ADDR, LIMBA_T_PTR, 0, 0,
                                       (int64_t)(16 * d + 8 * j), ad, 2)};
            lxl_emit(L, LIMBA_OP_STORE, LIMBA_T_VOID, 0, 0, 0, sd, 2);
        }
    }
    free(bl);
    if (lxl_has_narrow(L, el)) {
        uint32_t a16[2] = {p, lxl_iconst(L, LIMBA_T_I64, 0)};
        lxl_fill_dyn(
            L, lxl_emit(L, LIMBA_OP_ADDR, LIMBA_T_PTR, 0, 0, head, a16, 2),
            data, el);
    }
    return p;
}

/* ---- comparisons of records and arrays (§ 6.2) ---- */

static bool narrow(lxl *L, limba_ltype t);

/* what a comparison function gives back, an i32 */
enum { EQ_SAME, EQ_DIFF, EQ_BAD };

static bool is_array(lxl *L, limba_ltype t)
{
    unsigned k = ti(L, t)->kind;
    return k == LIMBA_LTK_ARRAY || k == LIMBA_LTK_OPEN;
}

static bool is_whole(lxl *L, limba_ltype t)
{
    return is_array(L, t) || ti(L, t)->kind == LIMBA_LTK_RECORD;
}

/* (ptr, ptr) -> i32 for a record, (ptr, i64, ptr, i64) -> i32 for an
   array: the elements and their number */
static limba_id eq_ftype(lxl *L, limba_ltype t)
{
    limba_id rec[2] = {LIMBA_T_PTR, LIMBA_T_PTR},
             arr[4] = {LIMBA_T_PTR, LIMBA_T_I64, LIMBA_T_PTR, LIMBA_T_I64};
    return is_array(L, t) ? limba_type_func(L->m, LIMBA_T_I32, arr, 4, false)
                          : limba_type_func(L->m, LIMBA_T_I32, rec, 2, false);
}

/* the number of elements of an array with static bounds */
static int64_t static_length(lxl *L, limba_ltype t)
{
    const limba_typeinfo *ix = ti(L, ti(L, t)->index);
    return ix->hi < ix->lo ? 0 : (int64_t)(ix->hi - ix->lo + 1);
}

/* in a comparison function: return code if cond holds */
static void eq_ret_if(lxl *L, limba_id cond, int code)
{
    limba_id ret = lxl_block(L), go = lxl_block(L);
    limba_ssa_cbr(L->ssa, L->cur, cond, ret, go);
    limba_ssa_seal(L->ssa, ret);
    limba_ssa_seal(L->ssa, go);
    L->cur = ret;
    limba_ssa_ret(L->ssa, ret, lxl_iconst(L, LIMBA_T_I32, code));
    L->cur = go;
}

/* a call of the comparison function of t: its result, an i32 */
static limba_id eq_call(lxl *L, limba_ltype t, limba_id a, limba_id na,
                        limba_id b, limba_id nb)
{
    uint32_t o[4] = {a, na, b, nb}, r[2] = {a, b};
    bool arr = is_array(L, t);
    return lxl_emit(L, LIMBA_OP_CALL, LIMBA_T_I32, 0, L->eq_of[t] - 1, 0,
                    arr ? o : r, arr ? 4 : 2);
}

/* v, of a scalar type narrower than its base, is valid: an i1 */
static limba_id valid(lxl *L, limba_id v, limba_ltype t)
{
    const limba_typeinfo *x = ti(L, t), *b = ti(L, lxs_base(L->S, t));
    limba_id it = lxl_type(L, t);
    bool sg = lxl_signed(L, t);
    limba_id ok = lxl_iconst(L, LIMBA_T_I1, 1);
    if (x->lo > b->lo)
        ok = cmp(L, false, sg ? LIMBA_CC_SGE : LIMBA_CC_UGE, v,
                 lxl_iconst(L, it, (int64_t)x->lo));
    if (x->hi < b->hi)
        ok = bin(L, LIMBA_OP_AND, LIMBA_T_I1, ok,
                 cmp(L, false, sg ? LIMBA_CC_SLE : LIMBA_CC_ULE, v,
                     lxl_iconst(L, it, (int64_t)(uint64_t)x->hi)));
    return ok;
}

/* in a comparison function: the components of type t at a and b; a
   difference or an invalid value is returned (§ 3.11: the left one, then
   the right one, then the difference) */
static void eq_component(lxl *L, limba_ltype t, limba_id a, limba_id b)
{
    limba_sym user = lxs_op_eq(L->S, t);
    if (user) {
        /* the = the program defined for t composes (§ 6.9, S29) */
        limba_id va = a, vb = b;
        if (lxl_scalar(L, t)) {
            va = load(L, t, a);
            if (narrow(L, t))
                eq_ret_if(L,
                          cmp(L, false, LIMBA_CC_EQ, valid(L, va, t),
                              lxl_iconst(L, LIMBA_T_I1, 0)),
                          EQ_BAD);
            vb = load(L, t, b);
            if (narrow(L, t))
                eq_ret_if(L,
                          cmp(L, false, LIMBA_CC_EQ, valid(L, vb, t),
                              lxl_iconst(L, LIMBA_T_I1, 0)),
                          EQ_BAD);
        }
        uint32_t o[2] = {va, vb};
        limba_id same = lxl_emit(L, LIMBA_OP_CALL, LIMBA_T_I1, 0,
                                 L->func_of[user], 0, o, 2);
        eq_ret_if(
            L, cmp(L, false, LIMBA_CC_EQ, same, lxl_iconst(L, LIMBA_T_I1, 0)),
            EQ_DIFF);
        return;
    }
    if (is_whole(L, t)) {
        limba_id n = is_array(L, t)
                         ? lxl_iconst(L, LIMBA_T_I64, static_length(L, t))
                         : LIMBA_NONE;
        limba_id st = eq_call(L, t, a, n, b, n);
        limba_id ret = lxl_block(L), go = lxl_block(L);
        limba_ssa_cbr(
            L->ssa, L->cur,
            cmp(L, false, LIMBA_CC_NE, st, lxl_iconst(L, LIMBA_T_I32, EQ_SAME)),
            ret, go);
        limba_ssa_seal(L->ssa, ret);
        limba_ssa_seal(L->ssa, go);
        L->cur = ret;
        limba_ssa_ret(L->ssa, ret, st);
        L->cur = go;
        return;
    }
    limba_id va = load(L, t, a);
    if (narrow(L, t))
        eq_ret_if(L,
                  cmp(L, false, LIMBA_CC_EQ, valid(L, va, t),
                      lxl_iconst(L, LIMBA_T_I1, 0)),
                  EQ_BAD);
    limba_id vb = load(L, t, b);
    if (narrow(L, t))
        eq_ret_if(L,
                  cmp(L, false, LIMBA_CC_EQ, valid(L, vb, t),
                      lxl_iconst(L, LIMBA_T_I1, 0)),
                  EQ_BAD);
    eq_ret_if(L, compare(L, LX_NE, t, va, vb), EQ_DIFF);
}

/* the body of the comparison function fid of type t */
static void eq_body(lxl *L, limba_ltype t, limba_id fid)
{
    lxl_begin_function(L, fid);
    L->result = 0;
    const limba_func *f = limba_ssa_func(L->ssa);
    limba_id p[4];
    for (unsigned i = 0; i < (is_array(L, t) ? 4u : 2u); i++)
        p[i] = f->blocks[0].insts[i];
    const limba_typeinfo *x = ti(L, t);
    limba_id zero = lxl_iconst(L, LIMBA_T_I64, 0);
    if (x->kind == LIMBA_LTK_RECORD) {
        for (uint32_t i = 0; i < x->count; i++) {
            const limba_field *fd = &L->S->ts.field[x->first + i];
            eq_component(L, fd->type,
                         addr(L, p[0], zero, 0, (int64_t)fd->offset),
                         addr(L, p[1], zero, 0, (int64_t)fd->offset));
        }
    } else {
        /* the same number of elements, then each, from the first */
        eq_ret_if(L, cmp(L, false, LIMBA_CC_NE, p[1], p[3]), EQ_DIFF);
        int64_t esize = (int64_t)ti(L, x->elem)->size;
        limba_id head = lxl_block(L), body = lxl_block(L), out = lxl_block(L);
        uint32_t k = limba_ssa_var(L->ssa, LIMBA_T_I64);
        limba_ssa_def(L->ssa, k, L->cur, zero);
        limba_ssa_br(L->ssa, L->cur, head);
        L->cur = head;
        limba_id kv = limba_ssa_use(L->ssa, k, head, UINT32_MAX);
        limba_ssa_cbr(L->ssa, head, cmp(L, false, LIMBA_CC_SLT, kv, p[1]), body,
                      out);
        limba_ssa_seal(L->ssa, body);
        L->cur = body;
        eq_component(L, x->elem, addr(L, p[0], kv, esize, 0),
                     addr(L, p[2], kv, esize, 0));
        limba_ssa_def(L->ssa, k, L->cur,
                      bin(L, LIMBA_OP_ADD, LIMBA_T_I64, kv,
                          lxl_iconst(L, LIMBA_T_I64, 1)));
        limba_ssa_br(L->ssa, L->cur, head);
        limba_ssa_seal(L->ssa, head);
        limba_ssa_seal(L->ssa, out);
        L->cur = out;
    }
    limba_ssa_ret(L->ssa, L->cur, lxl_iconst(L, LIMBA_T_I32, EQ_SAME));
    lxl_end_function(L, 0, false);
}

/* the comparison function of t declared, after those of its components;
   t then listed, for its body. Every function is declared before the
   first body is given (limba_luxia.h): a consumer such as luxia knows
   only those declared then */
static void eq_declare_all(lxl *L, limba_ltype t, limba_ltype **list,
                           uint32_t *n, uint32_t *cap)
{
    if (L->eq_of[t])
        return;
    const limba_typeinfo *x = ti(L, t);
    if (x->kind == LIMBA_LTK_RECORD) {
        for (uint32_t i = 0; i < x->count; i++) {
            limba_ltype ft = L->S->ts.field[x->first + i].type;
            if (is_whole(L, ft) && !lxs_op_eq(L->S, ft))
                eq_declare_all(L, ft, list, n, cap);
        }
    } else if (is_whole(L, x->elem) && !lxs_op_eq(L->S, x->elem)) {
        eq_declare_all(L, x->elem, list, n, cap);
    }
    limba_id fid = lxl_eq_declare(L, t, eq_ftype(L, t));
    L->eq_of[t] = fid + 1;
    LIMBA_GROW(*list, *n, *cap);
    (*list)[(*n)++] = t;
}

void lxl_eq_functions(lxl *L)
{
    limba_lxs *S = L->S;
    limba_ltype *list = NULL;
    uint32_t n = 0, cap = 0;
    for (uint32_t i = 0; i + 1 < S->neqs; i += 2) {
        uint32_t who = S->eqs[i + 1];
        if (!(who & LXS_INIT) && S->reached && !S->reached[who])
            continue;
        uint32_t e = S->eqs[i];
        eq_declare_all(L, S->argmap[e] ? S->argmap[e] : ntype(L, nd(L, e)->a),
                       &list, &n, &cap);
    }
    /* the bodies, each after those of its components */
    for (uint32_t i = 0; i < n && !L->stopped; i++)
        eq_body(L, list[i], L->eq_of[list[i]] - 1);
    free(list);
}

/* may evaluating node run code of the program (a call)? */
static bool runs_code(lxl *L, uint32_t node)
{
    if (!node)
        return false;
    const limba_lx_node *x = nd(L, node);
    switch (x->kind) {
    case LXN_CALL:
        return true;
    case LXN_BINARY:
        if (L->S->sym[node])
            return true; /* an operator of the program */
        return runs_code(L, x->a) || runs_code(L, x->b);
    case LXN_INDEX:
        return runs_code(L, x->a) || runs_code(L, x->b);
    case LXN_IN:
        return runs_code(L, x->a) || runs_code(L, x->b) || runs_code(L, x->c);
    case LXN_UNARY:
        if (L->S->sym[node])
            return true;
        return runs_code(L, x->a);
    case LXN_SEL:
    case LXN_DEREF:
        return runs_code(L, x->a);
    case LXN_AGG:
        for (uint32_t i = 0; i < nd(L, x->a)->b; i++) {
            const limba_lx_node *c = nd(L, limba_lx_list_at(L->S->t, x->a, i));
            if (runs_code(L, c->a) || runs_code(L, c->b) || runs_code(L, c->c))
                return true;
        }
        return false;
    }
    return false;
}

/* an operand of a whole comparison: the address of its elements, and for
   an array their number (an i64) */
static void whole_operand(lxl *L, uint32_t node, uint32_t at, limba_id *p,
                          limba_id *n)
{
    limba_ltype t = ntype(L, node);
    *n = LIMBA_NONE;
    if (!is_array(L, t) || (ti(L, t)->kind == LIMBA_LTK_ARRAY &&
                            !(ti(L, t)->flags & LIMBA_TF_DYNAMIC))) {
        *p = lxl_addr(L, node);
        if (is_array(L, t))
            *n = lxl_iconst(L, LIMBA_T_I64, static_length(L, t));
        return;
    }
    limba_id lo, hi;
    lxl_span(L, node, at, p, &lo, &hi);
    bool sg = lxl_signed(L, ti(L, t)->index);
    limba_id empty = cmp(L, false, sg ? LIMBA_CC_SLT : LIMBA_CC_ULT, hi, lo);
    *n = lxl_count(L, empty, lo, hi);
}

/* l = r or l <> r between records or arrays (§ 6.2): the operands from
   left to right, the left one copied first if the right one may change
   it, then the comparison function; an invalid value it meets is a range
   error at the operator */
/* an operand of a comparison of arrays of more indices: the address of
   its cells, their number (an i64), the length of each index into len */
static void multi_operand(lxl *L, uint32_t node, uint32_t at, limba_id *p,
                          limba_id *n, limba_id *len, uint32_t dims)
{
    limba_id *b = limba_xmalloc(2 * dims * sizeof(*b));
    lxl_multi_parts(L, node, at, p, b, b + dims);
    for (uint32_t d = 0; d < dims; d++) {
        limba_id k = bin(L, LIMBA_OP_ADD, LIMBA_T_I64,
                         bin(L, LIMBA_OP_SUB, LIMBA_T_I64, b[dims + d], b[d]),
                         lxl_iconst(L, LIMBA_T_I64, 1));
        limba_id zero = lxl_iconst(L, LIMBA_T_I64, 0);
        uint32_t sel[3] = {cmp(L, false, LIMBA_CC_SLT, k, zero), zero, k};
        len[d] = lxl_emit(L, LIMBA_OP_SELECT, LIMBA_T_I64, 0, 0, 0, sel, 3);
        *n = d ? bin(L, LIMBA_OP_MUL, LIMBA_T_I64, *n, len[d]) : len[d];
    }
    free(b);
}

/* l = r or l <> r between arrays of more indices with open or computed
   bounds (§ 6.2): the same length index by index, then the cells in order
   by the comparison of ft, an open array of the cells; different lengths
   are a difference found before any cell */
static limba_id compare_multi(lxl *L, uint32_t node, limba_ltype ft)
{
    limba_lx_node *x = nd(L, node);
    unsigned op = x->op;
    uint32_t l = x->a, r = x->b;
    limba_ltype lt = ntype(L, l);
    if (ti(L, lt)->kind == LIMBA_LTK_POINTER)
        lt = ti(L, lt)->elem;
    uint32_t dims = lxl_dims(L, lt);
    limba_ltype et = ti(L, ft)->elem;
    limba_id *len = limba_xmalloc(2 * dims * sizeof(*len));
    limba_id a, na, b, nb, heap = LIMBA_NONE;
    uint32_t guard = 0;
    multi_operand(L, l, node, &a, &na, len, dims);
    if (runs_code(L, r)) {
        /* the cells of l now: what r runs comes after it (§ 6.7) */
        limba_id bytes =
            bin(L, LIMBA_OP_MUL, LIMBA_T_I64, na,
                lxl_iconst(L, LIMBA_T_I64, (int64_t)ti(L, et)->size));
        limba_id n1 = bin(L, LIMBA_OP_ADD, LIMBA_T_I64, bytes,
                          lxl_iconst(L, LIMBA_T_I64, 1));
        heap = lxl_rt(L, LIMBA_RT_MEM_ALLOC, LIMBA_T_PTR, &n1, 1);
        lxl_live(L, a);
        lxl_rc(L, LIMBA_OP_RETAIN, a, et, na);
        uint32_t o[3] = {heap, a, bytes};
        lxl_emit(L, LIMBA_OP_MEMCPY, LIMBA_T_VOID, 0, 0, 0, o, 3);
        a = heap;
        /* what r runs may raise: then the copy goes (D157) */
        guard = lxl_guard_begin(L, heap, lxl_holds_str(L, et) ? et : 0, na);
    }
    multi_operand(L, r, node, &b, &nb, len + dims, dims);
    lxl_at(L, node);
    limba_id same = lxl_iconst(L, LIMBA_T_I1, 1);
    for (uint32_t d = 0; d < dims; d++)
        same = bin(L, LIMBA_OP_AND, LIMBA_T_I1, same,
                   cmp(L, false, LIMBA_CC_EQ, len[d], len[dims + d]));
    free(len);
    /* other lengths: a count of cells that differs, so that the function
       says different before reading any */
    uint32_t sel[3] = {
        same, nb,
        bin(L, LIMBA_OP_ADD, LIMBA_T_I64, na, lxl_iconst(L, LIMBA_T_I64, 1))};
    nb = lxl_emit(L, LIMBA_OP_SELECT, LIMBA_T_I64, 0, 0, 0, sel, 3);
    lxl_live(L, a);
    lxl_live(L, b);
    limba_id st = L->dry ? lxl_iconst(L, LIMBA_T_I32, EQ_SAME)
                         : eq_call(L, ft, a, na, b, nb);
    if (heap != LIMBA_NONE) {
        lxl_guard_end(L, guard);
        lxl_rc(L, LIMBA_OP_RELEASE, heap, et, na);
        lxl_rt(L, LIMBA_RT_MEM_FREE, LIMBA_T_VOID, &heap, 1);
    }
    lxl_check(
        L, cmp(L, false, LIMBA_CC_NE, st, lxl_iconst(L, LIMBA_T_I32, EQ_BAD)),
        LXR_RANGE);
    return cmp(L, false, op == LX_EQ ? LIMBA_CC_EQ : LIMBA_CC_NE, st,
               lxl_iconst(L, LIMBA_T_I32, EQ_SAME));
}

static limba_id compare_whole(lxl *L, uint32_t node)
{
    if (L->S->argmap[node])
        return compare_multi(L, node, L->S->argmap[node]);
    limba_lx_node *x = nd(L, node);
    unsigned op = x->op;
    uint32_t l = x->a, r = x->b;
    limba_ltype lt = ntype(L, l);
    limba_id a, na, b, nb, heap = LIMBA_NONE;
    uint32_t guard = 0;
    whole_operand(L, l, node, &a, &na);
    unsigned lk = nd(L, l)->kind;
    if (lk != LXN_CALL && lk != LXN_AGG && runs_code(L, r)) {
        /* the value of l now: what r runs comes after it (§ 6.7) */
        const limba_typeinfo *xt = ti(L, lt);
        limba_ltype et = is_array(L, lt) ? xt->elem : lt;
        uint64_t esize = ti(L, et)->size;
        limba_id bytes = is_array(L, lt)
                             ? bin(L, LIMBA_OP_MUL, LIMBA_T_I64, na,
                                   lxl_iconst(L, LIMBA_T_I64, (int64_t)esize))
                             : lxl_iconst(L, LIMBA_T_I64, (int64_t)esize);
        if (is_array(L, lt) &&
            (xt->kind == LIMBA_LTK_OPEN || (xt->flags & LIMBA_TF_DYNAMIC))) {
            /* a block of its own, freed after the comparison */
            limba_id n1 = bin(L, LIMBA_OP_ADD, LIMBA_T_I64, bytes,
                              lxl_iconst(L, LIMBA_T_I64, 1));
            heap = lxl_rt(L, LIMBA_RT_MEM_ALLOC, LIMBA_T_PTR, &n1, 1);
            lxl_live(L, a);
            lxl_rc(L, LIMBA_OP_RETAIN, a, et, na);
            uint32_t o[3] = {heap, a, bytes};
            lxl_emit(L, LIMBA_OP_MEMCPY, LIMBA_T_VOID, 0, 0, 0, o, 3);
            a = heap;
            guard = lxl_guard_begin(L, heap, lxl_holds_str(L, et) ? et : 0, na);
        } else {
            limba_id copy = lxl_temp(L, lt, node);
            lxl_copy(L, copy, a, lt);
            a = copy;
        }
    }
    whole_operand(L, r, node, &b, &nb);
    lxl_at(L, node);
    lxl_live(L, a);
    lxl_live(L, b);
    limba_id st = L->dry ? lxl_iconst(L, LIMBA_T_I32, EQ_SAME)
                         : eq_call(L, lt, a, na, b, nb);
    if (heap != LIMBA_NONE) {
        lxl_guard_end(L, guard);
        lxl_rc(L, LIMBA_OP_RELEASE, heap, ti(L, lt)->elem, na);
        lxl_rt(L, LIMBA_RT_MEM_FREE, LIMBA_T_VOID, &heap, 1);
    }
    lxl_check(
        L, cmp(L, false, LIMBA_CC_NE, st, lxl_iconst(L, LIMBA_T_I32, EQ_BAD)),
        LXR_RANGE);
    return cmp(L, false, op == LX_EQ ? LIMBA_CC_EQ : LIMBA_CC_NE, st,
               lxl_iconst(L, LIMBA_T_I32, EQ_SAME));
}

static limba_id binary(lxl *L, uint32_t node)
{
    if (L->S->sym[node]) {
        /* an operator the program defined (§ 6.9) */
        uint32_t args[2] = {nd(L, node)->a, nd(L, node)->b};
        return lxl_op_call(L, node, L->S->sym[node], args, 2,
                           nd(L, node)->op == LX_NE);
    }
    limba_lx_node *x = nd(L, node);
    unsigned op = x->op;
    uint32_t l = x->a, r = x->b;
    limba_ltype t = ntype(L, node), lt = ntype(L, l), rt = ntype(L, r);
    if (is_logic(L, node))
        return bool_value(L, node);
    if ((op == LX_EQ || op == LX_NE) && is_whole(L, lt))
        return compare_whole(L, node);
    limba_id a = lxl_value(L, l), b = lxl_value(L, nd(L, node)->b);
    lxl_at(L, node);
    switch (op) {
    case LX_EQ:
    case LX_NE:
    case LX_LT:
    case LX_LE:
    case LX_GT:
    case LX_GE:
        return compare(L, op, lt, a, b);
    case LX_AMP: {
        uint32_t args[2] = {as_string(L, a, lt), as_string(L, b, rt)};
        return lxl_rt(L, LIMBA_RT_STR_CONCAT, LIMBA_T_STR, args, 2);
    }
    case LX_POWER:
        return power(L, node, t, a, b, rt);
    case LX_KW_SHL:
    case LX_KW_SHR:
        return shift(L, op, t, a, b, rt);
    case LX_KW_AND:
    case LX_KW_OR:
    case LX_KW_XOR:
        return bin(L,
                   op == LX_KW_AND  ? LIMBA_OP_AND
                   : op == LX_KW_OR ? LIMBA_OP_OR
                                    : LIMBA_OP_XOR,
                   lxl_type(L, t), a, b);
    }
    return arith(L, node, op, t, a, b);
}

static limba_id unary(lxl *L, uint32_t node)
{
    if (L->S->sym[node]) {
        uint32_t arg = nd(L, node)->a;
        return lxl_op_call(L, node, L->S->sym[node], &arg, 1, false);
    }
    limba_lx_node *x = nd(L, node);
    unsigned op = x->op;
    limba_ltype t = ntype(L, node);
    if (is_logic(L, node))
        return bool_value(L, node);
    limba_id v = lxl_value(L, x->a), it = lxl_type(L, t);
    lxl_at(L, node);
    if (is_big(L, t) && op != LX_PLUS)
        return lxl_rt(L, op == LX_MINUS ? LIMBA_RT_BIG_NEG : LIMBA_RT_BIG_ABS,
                      LIMBA_T_REF, &v, 1);
    switch (op) {
    case LX_PLUS:
        return v;
    case LX_MINUS:
        if (is_float(L, t))
            return un(L, LIMBA_OP_FNEG, it, v);
        if (is_modular(L, t))
            return un(L, LIMBA_OP_NEG, it, v);
        return bin(L, lxl_overflow_checked(L) ? LIMBA_OP_SUBOV : LIMBA_OP_SUB,
                   it, lxl_iconst(L, it, 0), v);
    case LX_KW_NOT:
        return un(L, LIMBA_OP_NOT, it, v);
    case LX_KW_ABS: {
        limba_id neg, lt0;
        if (!is_float(L, t) && !lxl_signed(L, t))
            return v; /* a number without a sign is its own abs */
        if (is_float(L, t)) {
            /* IEEE 754 abs: the sign bit cleared, for -0.0 and NaN too */
            bool f64 = it == LIMBA_T_F64;
            limba_id bt = f64 ? LIMBA_T_I64 : LIMBA_T_I32;
            limba_id b = un(L, LIMBA_OP_BITCAST, bt, v);
            b = bin(L, LIMBA_OP_AND, bt, b,
                    lxl_iconst(L, bt, f64 ? INT64_MAX : INT32_MAX));
            return un(L, LIMBA_OP_BITCAST, it, b);
        } else {
            neg =
                bin(L, lxl_overflow_checked(L) ? LIMBA_OP_SUBOV : LIMBA_OP_SUB,
                    it, lxl_iconst(L, it, 0), v);
            lt0 = cmp(L, false, LIMBA_CC_SLT, v, lxl_iconst(L, it, 0));
        }
        uint32_t so[3] = {lt0, neg, v};
        return lxl_emit(L, LIMBA_OP_SELECT, it, 0, 0, 0, so, 3);
    }
    }
    return v;
}

static limba_id membership(lxl *L, uint32_t node)
{
    limba_lx_node *x = nd(L, node);
    uint32_t vn = x->a, lon = x->b, hin = x->c;
    limba_ltype t = ntype(L, vn);
    limba_id v = lxl_value(L, vn), a, b;
    bool sg = lxl_signed(L, t);
    if (!hin) {
        /* x in T */
        limba_ltype rt = L->S->st.sym[L->S->sym[lon]].type;
        const limba_typeinfo *r = ti(L, rt);
        limba_id it = lxl_type(L, t);
        a = cmp(L, false, sg ? LIMBA_CC_SGE : LIMBA_CC_UGE, v,
                lxl_iconst(L, it, (int64_t)r->lo));
        b = cmp(L, false, sg ? LIMBA_CC_SLE : LIMBA_CC_ULE, v,
                lxl_iconst(L, it, (int64_t)(uint64_t)r->hi));
    } else {
        a = compare(L, LX_GE, t, v, lxl_value(L, lon));
        b = compare(L, LX_LE, t, v, lxl_value(L, hin));
    }
    return bin(L, LIMBA_OP_AND, LIMBA_T_I1, a, b);
}

/* ---- an object without an initial value: a variable of a record or an
   array, or what new gives (luxia_0.md § 4.5, the bounded error of Ada)
   ---- */

/* a scalar type whose range is narrower than its base: it has values
   that are not valid, and its reads through a pointer are checked */
static bool narrow(lxl *L, limba_ltype t)
{
    const limba_typeinfo *x = ti(L, t);
    if (!limba_types_is_discrete(&L->S->ts, t) || !(x->flags & LIMBA_TF_RANGE))
        return false;
    const limba_typeinfo *b = ti(L, lxs_base(L->S, t));
    return x->lo > b->lo || x->hi < b->hi;
}

/* does an object of type t hold a narrow scalar somewhere */
bool lxl_has_narrow(lxl *L, limba_ltype t)
{
    const limba_typeinfo *x = ti(L, t);
    if (x->kind == LIMBA_LTK_RECORD) {
        for (uint32_t i = 0; i < x->count; i++)
            if (lxl_has_narrow(L, L->S->ts.field[x->first + i].type))
                return true;
        return false;
    }
    if (x->kind == LIMBA_LTK_ARRAY)
        return !(x->flags & LIMBA_TF_DYNAMIC) && lxl_has_narrow(L, x->elem);
    return narrow(L, t);
}

void lxl_invalidate(lxl *L, limba_id p, uint64_t off, limba_ltype t)
{
    const limba_typeinfo *x = ti(L, t);
    if (!lxl_has_narrow(L, t))
        return;
    if (x->kind == LIMBA_LTK_RECORD) {
        for (uint32_t i = 0; i < x->count; i++) {
            const limba_field *f = &L->S->ts.field[x->first + i];
            lxl_invalidate(L, p, off + f->offset, f->type);
        }
        return;
    }
    if (x->kind == LIMBA_LTK_ARRAY) {
        /* the first element, then copies that double what is done */
        const limba_typeinfo *ix = ti(L, x->index);
        uint64_t esize = ti(L, x->elem)->size;
        uint64_t n = ix->hi < ix->lo ? 0 : (uint64_t)(ix->hi - ix->lo + 1);
        if (!n)
            return;
        lxl_invalidate(L, p, off, x->elem);
        uint64_t done = esize, total = n * esize;
        while (done < total) {
            uint64_t chunk = done < total - done ? done : total - done;
            uint32_t o[3] = {
                addr(L, p, lxl_iconst(L, LIMBA_T_I64, 0), 0,
                     (int64_t)(off + done)),
                addr(L, p, lxl_iconst(L, LIMBA_T_I64, 0), 0, (int64_t)off),
                lxl_iconst(L, LIMBA_T_I64, (int64_t)chunk)};
            lxl_emit(L, LIMBA_OP_MEMCPY, LIMBA_T_VOID, 0, 0, 0, o, 3);
            done += chunk;
        }
        return;
    }
    const limba_typeinfo *b = ti(L, lxs_base(L->S, t));
    __int128 bad = x->lo > b->lo ? x->lo - 1 : x->hi + 1;
    store(L, lxl_iconst(L, lxl_type(L, t), (int64_t)(uint64_t)bad),
          addr(L, p, lxl_iconst(L, LIMBA_T_I64, 0), 0, (int64_t)off));
}

limba_id lxl_value(lxl *L, uint32_t node)
{
    limba_lxs *S = L->S;
    limba_ltype t = ntype(L, node);
    if (S->val[node] && t && lxl_scalar(L, t))
        return constant(L, node);
    limba_lx_node *x = nd(L, node);
    switch (x->kind) {
    case LXN_REF: {
        limba_sym s = S->sym[node];
        const lxl_store *st = &L->store[s];
        if (st->kind == LXL_SSA)
            return limba_ssa_use(L->ssa, st->var, L->cur, node);
        lxl_shadow_use(L, s, node); /* captured by a nested routine */
        limba_id v = load(L, t, lxl_var_addr(L, s));
        const limba_symbol *y = &S->st.sym[s];
        if (y->kind == LIMBA_LSYM_PARAM && y->mode == LXS_VAR && narrow(L, t) &&
            !L->dry) {
            /* a var parameter may be bound to a component no one
               assigned: checked at each read, as the component (§ 3.11,
               D145); not in a routine made only for its errors, whose
               positions would stay in the module */
            const limba_typeinfo *r = ti(L, t);
            lxl_at(L, node);
            check_range(L, v, t, r->lo, r->hi, LXR_RANGE);
        }
        return v;
    }
    case LXN_SEL:
    case LXN_INDEX:
    case LXN_DEREF: {
        limba_ltype bt = ntype(L, x->a);
        if (x->kind == LXN_SEL && bt == S->ts.occurrence)
            return lxl_occ_component(L, node); /* e.message (§ 3.16) */
        if (x->kind == LXN_INDEX && ti(L, bt)->kind == LIMBA_LTK_STRING) {
            /* s[i]: a byte, from 1 to length(s) */
            limba_id s = lxl_value(L, x->a);
            limba_id i = lxl_to_i64(L, lxl_value(L, nd(L, node)->b),
                                    ntype(L, nd(L, node)->b));
            lxl_at(L, node); /* checked at the [ */
            if (!lxl_in_bounds(L, x->a, nd(L, node)->b)) {
                limba_id len = lxl_rt(L, LIMBA_RT_STR_LEN, LIMBA_T_I64, &s, 1);
                limba_id a = cmp(L, false, LIMBA_CC_SGE, i,
                                 lxl_iconst(L, LIMBA_T_I64, 1));
                limba_id b = cmp(L, false, LIMBA_CC_SLE, i, len);
                lxl_check(L, bin(L, LIMBA_OP_AND, LIMBA_T_I1, a, b), LXR_INDEX);
            }
            limba_id p = lxl_rt(L, LIMBA_RT_STR_PTR, LIMBA_T_PTR, &s, 1);
            return load(L, t, addr(L, p, i, 1, -1));
        }
        limba_id v = load(L, t, lxl_addr(L, node));
        if (narrow(L, t)) {
            /* a value no one assigned, in a variable or from new, is
               caught here */
            const limba_typeinfo *r = ti(L, t);
            lxl_at(L, node);
            check_range(L, v, t, r->lo, r->hi, LXR_RANGE);
        }
        return v;
    }
    case LXN_BINARY:
        return binary(L, node);
    case LXN_UNARY:
        return unary(L, node);
    case LXN_IN:
        return membership(L, node);
    case LXN_CALL: {
        limba_id r = LIMBA_NONE;
        lxl_call(L, node, &r);
        return r;
    }
    case LXN_NEW: {
        if (nd(L, node)->flags & LXN_F_HEAP)
            return new_array(L, node);
        limba_ltype target = ti(L, t)->elem;
        uint64_t size = ti(L, target)->size;
        limba_id n = lxl_iconst(L, LIMBA_T_I64, (int64_t)(size ? size : 1));
        limba_id p = lxl_rt(L, LIMBA_RT_MEM_ALLOC, LIMBA_T_PTR, &n, 1);
        uint32_t o[3] = {p, lxl_iconst(L, LIMBA_T_I8, 0), n};
        lxl_emit(L, LIMBA_OP_MEMSET, LIMBA_T_VOID, 0, 0, 0, o, 3);
        lxl_invalidate(L, p, 0, target);
        return p;
    }
    }
    return lxl_iconst(L, lxl_type(L, t), 0);
}

/* the number of elements of an index lo..hi (i64 values), 0 if empty */
static limba_id index_length(lxl *L, limba_id lo, limba_id hi)
{
    limba_id k = bin(L, LIMBA_OP_ADD, LIMBA_T_I64,
                     bin(L, LIMBA_OP_SUB, LIMBA_T_I64, hi, lo),
                     lxl_iconst(L, LIMBA_T_I64, 1));
    limba_id zero = lxl_iconst(L, LIMBA_T_I64, 0);
    uint32_t sel[3] = {cmp(L, false, LIMBA_CC_SLT, k, zero), zero, k};
    return lxl_emit(L, LIMBA_OP_SELECT, LIMBA_T_I64, 0, 0, 0, sel, 3);
}

/* target := value, the target an array whose length is known at run
   time (§ 7.1): an open parameter, an array with computed bounds, p^ of
   an array made by new. The target first, then the value; the lengths
   equal index by index (LengthError), the cells copied in order, the
   value read whole first (memcpy is memmove: a := a is a copy). An
   aggregate is computed whole in a block of its own, with the bounds of
   the target (§ 6.8), then moved into it */
static void assign_whole(lxl *L, uint32_t node, uint32_t target, uint32_t value)
{
    limba_ltype t = ntype(L, target), cell = lxl_cell_type(L, t);
    uint32_t dims = lxl_dims(L, t);
    limba_id *b = limba_xmalloc(4 * dims * sizeof(*b));
    limba_id *dlo = b, *dhi = b + dims, *slo = b + 2 * dims,
             *shi = b + 3 * dims, dp, sp;
    lxl_multi_parts(L, target, node, &dp, dlo, dhi);
    limba_id n = LIMBA_NONE;
    for (uint32_t d = 0; d < dims; d++) {
        limba_id k = index_length(L, dlo[d], dhi[d]);
        n = d ? bin(L, LIMBA_OP_MUL, LIMBA_T_I64, n, k) : k;
    }
    limba_id bytes =
        bin(L, LIMBA_OP_MUL, LIMBA_T_I64, n,
            lxl_iconst(L, LIMBA_T_I64, (int64_t)ti(L, cell)->size));
    if (nd(L, value)->kind == LXN_AGG) {
        /* of one index (sema): its elements in a block, then moved into
           the target, its old Strings released */
        limba_id tmp = lxl_rt(L, LIMBA_RT_MEM_ALLOC, LIMBA_T_PTR, &bytes, 1);
        uint32_t z[3] = {tmp, lxl_iconst(L, LIMBA_T_I8, 0), bytes};
        lxl_emit(L, LIMBA_OP_MEMSET, LIMBA_T_VOID, 0, 0, 0, z, 3);
        /* what the aggregate runs may raise: then the block goes (D157) */
        uint32_t guard =
            lxl_guard_begin(L, tmp, lxl_holds_str(L, cell) ? cell : 0, n);
        lxl_agg_fill_dyn(L, value, tmp, ntype(L, value), dlo[0], dhi[0]);
        lxl_guard_end(L, guard);
        lxl_at(L, node);
        lxl_live(L, dp);
        lxl_rc(L, LIMBA_OP_RELEASE, dp, cell, n);
        uint32_t m[3] = {dp, tmp, bytes};
        lxl_emit(L, LIMBA_OP_MEMCPY, LIMBA_T_VOID, 0, 0, 0, m, 3);
        lxl_rt(L, LIMBA_RT_MEM_FREE, LIMBA_T_VOID, &tmp, 1);
        free(b);
        return;
    }
    lxl_multi_parts(L, value, node, &sp, slo, shi);
    lxl_at(L, node); /* a length, a dangling pointer at the assignment */
    limba_id same = LIMBA_NONE;
    for (uint32_t d = 0; d < dims; d++) {
        limba_id e = cmp(L, false, LIMBA_CC_EQ, index_length(L, dlo[d], dhi[d]),
                         index_length(L, slo[d], shi[d]));
        same = d ? bin(L, LIMBA_OP_AND, LIMBA_T_I1, same, e) : e;
    }
    free(b);
    lxl_check(L, same, LXR_LENGTH);
    lxl_live(L, sp);
    lxl_live(L, dp);
    /* retain the value, release the target, then the bytes: the
       order of a copy, right when both are one array (lxl_copy) */
    lxl_rc(L, LIMBA_OP_RETAIN, sp, cell, n);
    lxl_rc(L, LIMBA_OP_RELEASE, dp, cell, n);
    uint32_t m[3] = {dp, sp, bytes};
    lxl_emit(L, LIMBA_OP_MEMCPY, LIMBA_T_VOID, 0, 0, 0, m, 3);
}

void lxl_assign(lxl *L, uint32_t node, uint32_t target, uint32_t value)
{
    limba_lxs *S = L->S;
    limba_ltype t = ntype(L, target);
    /* the target first, its index checked, then the value (luxia_0.md
       § 6: from left to right) */
    if (!lxl_scalar(L, t) && (ti(L, t)->kind == LIMBA_LTK_OPEN ||
                              (ti(L, t)->flags & LIMBA_TF_DYNAMIC))) {
        assign_whole(L, node, target, value);
        return;
    }
    if (!lxl_scalar(L, t)) {
        limba_id dst = lxl_addr(L, target);
        limba_id src = lxl_addr(L, value);
        lxl_at(L, node); /* a dangling pointer is caught at the assignment */
        lxl_copy(L, dst, src, t);
        return;
    }
    limba_lx_node *x = nd(L, target);
    if (x->kind == LXN_REF) {
        limba_sym s = S->sym[target];
        const lxl_store *st = &L->store[s];
        if (st->kind == LXL_SSA) {
            limba_id v = lxl_value(L, value);
            lxl_at(L, node); /* a range is checked at the assignment */
            v = lxl_coerce(L, v, ntype(L, value), t);
            limba_ssa_def(L->ssa, st->var, L->cur, v);
            return;
        }
    }
    limba_id dst = lxl_addr(L, target);
    limba_id v = lxl_value(L, value);
    lxl_at(L, node);
    v = lxl_coerce(L, v, ntype(L, value), t);
    store(L, v, dst);
    if (x->kind == LXN_REF)
        lxl_shadow_def(L, S->sym[target]); /* captured (§ 5.5) */
}
