/* wave_natives.c — vectorised complex-amplitude array (CWave) for
 * Grover-style quantum-flavoured algorithms.
 *
 * Stored layout: two parallel double* arrays (re[i], im[i]) plus a domain
 * list (SpectList* of arbitrary items — usually pairs from cross(p, p)).
 * Each algorithmic op is O(N) over the array with no Python-level loop;
 * a 1.1 M-element wave under 600 Grover iterations runs in a few seconds
 * on a laptop instead of minutes.
 *
 * All natives in this file are PURE compute — no IO, no net, no exec.
 * None are tagged with a capability so they run under `--untrusted`.
 * This is the canary the security layer is designed around: if any of
 * these somehow needed a cap, the security model has a leak.
 */

#include "value.h"
#include "env.h"
#include "interpreter.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

/* =========================================================================
 * CWave struct + lifecycle
 * ======================================================================= */

typedef struct {
    double*  re;          /* length n */
    double*  im;          /* length n */
    size_t   n;
    Value*   domain;      /* VAL_LIST of subject items; retained */
} CWave;

static void cwave_free_(void* ptr) {
    CWave* w = (CWave*)ptr;
    if (!w) return;
    free(w->re);
    free(w->im);
    if (w->domain) val_release(w->domain);
    free(w);
}

static CWave* cwave_get(Value* v) {
    if (!v || v->type != VAL_USERDATA) return NULL;
    if (strcmp(v->as.userdata.tag, "CWave") != 0) return NULL;
    return (CWave*)v->as.userdata.ptr;
}

static Value* cwave_new(size_t n, Value* domain) {
    CWave* w = (CWave*)calloc(1, sizeof(CWave));
    if (!w) return NULL;
    w->n  = n;
    w->re = (double*)calloc(n, sizeof(double));
    w->im = (double*)calloc(n, sizeof(double));
    if (!w->re || !w->im) { cwave_free_(w); return NULL; }
    if (domain) w->domain = val_retain(domain);
    return val_userdata(w, "CWave", cwave_free_);
}

/* =========================================================================
 * NATIVE() shim — same macro the rest of the project uses.
 * ======================================================================= */

#define NATIVE(name) Value* builtin_##name(Interpreter* interp, Value** args, int argc)

/* tiny error helper that always returns NULL — matches the pattern other
 * natives use so VAL_ERROR propagates through call_func */
static Value* err_(Interpreter* interp, const char* msg) {
    interp_error(interp, 0, "%s", msg);
    return NULL;
}

/* =========================================================================
 * wave_uniform(domain: list) → CWave
 * ======================================================================= */

NATIVE(wave_uniform) {
    if (argc < 1 || args[0]->type != VAL_LIST)
        return err_(interp, "wave_uniform(domain): domain must be a list");
    SpectList* lst = args[0]->as.list;
    size_t n = (size_t)lst->length;
    if (n == 0) return err_(interp, "wave_uniform(): domain is empty");
    Value* wv = cwave_new(n, args[0]);
    if (!wv) return err_(interp, "wave_uniform(): out of memory");
    CWave* w = (CWave*)wv->as.userdata.ptr;
    double amp = 1.0 / sqrt((double)n);
    for (size_t i = 0; i < n; i++) { w->re[i] = amp; w->im[i] = 0.0; }
    return wv;
}

/* =========================================================================
 * wave_length(wave) → int
 * ======================================================================= */

NATIVE(wave_length) {
    if (argc < 1) return err_(interp, "wave_length(wave): missing arg");
    CWave* w = cwave_get(args[0]);
    if (!w) return err_(interp, "wave_length(): arg is not a CWave");
    return val_int((int64_t)w->n);
}

/* =========================================================================
 * wave_probability(wave, i) → float (|amplitude|^2)
 * ======================================================================= */

NATIVE(wave_probability) {
    if (argc < 2) return err_(interp, "wave_probability(wave, i): need 2 args");
    CWave* w = cwave_get(args[0]);
    if (!w) return err_(interp, "wave_probability(): arg 1 is not a CWave");
    if (args[1]->type != VAL_INT)
        return err_(interp, "wave_probability(): arg 2 must be an int");
    int64_t i = args[1]->as.integer;
    if (i < 0 || (size_t)i >= w->n) return val_float(0.0);
    double r = w->re[i], im = w->im[i];
    return val_float(r * r + im * im);
}

/* =========================================================================
 * wave_phase_flip(wave, predicate)
 * Walks the domain list, calls predicate(item) for each, flips the
 * amplitude sign at positions where predicate returns truthy.
 *
 * Accepts predicate as VAL_FUNC or VAL_NATIVE.
 *
 * Returns the SAME wave (mutates) — saves an O(N) copy each iteration.
 * ======================================================================= */

static int truthy(Value* v) {
    if (!v) return 0;
    if (v->type == VAL_BOOL)  return v->as.boolean;
    if (v->type == VAL_INT)   return v->as.integer != 0;
    if (v->type == VAL_FLOAT) return v->as.number != 0.0;
    if (v->type == VAL_NULL)  return 0;
    return 1;
}

NATIVE(wave_phase_flip) {
    /* Fast-path overloads:
     *   wave_phase_flip(wave, predicate)       — runs predicate per item
     *   wave_phase_flip(wave, bool_mask_list)  — mask precomputed once;
     *                                            the inner loop is O(N)
     *                                            pure C with no callback.
     *
     * For Grover this matters: 589 iterations × 1.1M predicate calls
     * = 660M call_func invocations.  Precomputing the mask once cuts
     * that to 1.1M calls TOTAL (in bool_mask_from) plus 589 O(N)
     * negate passes — about 200× faster end-to-end.                    */
    if (argc < 2) return err_(interp, "wave_phase_flip(wave, pred|mask): need 2 args");
    CWave* w = cwave_get(args[0]);
    if (!w) return err_(interp, "wave_phase_flip(): arg 1 is not a CWave");
    Value* second = args[1];

    /* ── Fast path: precomputed bool-mask list ── */
    if (second->type == VAL_LIST) {
        SpectList* m = second->as.list;
        size_t lim = ((size_t)m->length < w->n) ? (size_t)m->length : w->n;
        for (size_t i = 0; i < lim; i++) {
            if (truthy(m->items[i])) {
                w->re[i] = -w->re[i];
                w->im[i] = -w->im[i];
            }
        }
        return val_retain(args[0]);
    }

    /* ── Slow path: predicate per element ── */
    if (second->type != VAL_FUNC && second->type != VAL_NATIVE)
        return err_(interp, "wave_phase_flip(): arg 2 must be a function or bool list");
    SpectList* dom = w->domain ? w->domain->as.list : NULL;
    if (!dom || (size_t)dom->length != w->n)
        return err_(interp, "wave_phase_flip(): domain/wave length mismatch");
    for (size_t i = 0; i < w->n; i++) {
        Value* item = dom->items[i];
        Value* result;
        if (second->type == VAL_NATIVE) {
            result = second->as.native(interp, &item, 1);
        } else {
            result = call_func(interp, second, &item, 1, 0);
        }
        if (interp->signal == SIG_ERROR) {
            if (result) val_release(result);
            return NULL;
        }
        int hit = truthy(result);
        if (result) val_release(result);
        if (hit) {
            w->re[i] = -w->re[i];
            w->im[i] = -w->im[i];
        }
    }
    return val_retain(args[0]);
}

/* =========================================================================
 * bool_mask_from(domain: list, predicate) → list of bool
 * One-shot compute of the marked mask.  Pair with wave_phase_flip's
 * list-arg fast path for Grover-style inner loops.
 * ======================================================================= */

NATIVE(bool_mask_from) {
    if (argc < 2) return err_(interp, "bool_mask_from(domain, pred): need 2 args");
    if (args[0]->type != VAL_LIST)
        return err_(interp, "bool_mask_from(): arg 1 must be a list");
    Value* pred = args[1];
    if (pred->type != VAL_FUNC && pred->type != VAL_NATIVE)
        return err_(interp, "bool_mask_from(): arg 2 must be a function");
    SpectList* dom = args[0]->as.list;
    Value* out = val_list_new();
    for (int i = 0; i < dom->length; i++) {
        Value* item = dom->items[i];
        Value* r;
        if (pred->type == VAL_NATIVE) r = pred->as.native(interp, &item, 1);
        else                          r = call_func(interp, pred, &item, 1, 0);
        if (interp->signal == SIG_ERROR) {
            if (r) val_release(r);
            val_release(out);
            return NULL;
        }
        Value* b = val_bool(truthy(r));
        if (r) val_release(r);
        val_list_append(out, b);
        val_release(b);
    }
    return out;
}

/* =========================================================================
 * wave_invert_mean(wave)
 * Grover diffuser: amp[i] = 2*mean - amp[i].
 * Two O(N) passes: sum, then update.  Mutates in place.
 * ======================================================================= */

NATIVE(wave_invert_mean) {
    if (argc < 1) return err_(interp, "wave_invert_mean(wave): missing arg");
    CWave* w = cwave_get(args[0]);
    if (!w) return err_(interp, "wave_invert_mean(): arg is not a CWave");
    if (w->n == 0) return val_retain(args[0]);
    double sum_re = 0.0, sum_im = 0.0;
    for (size_t i = 0; i < w->n; i++) { sum_re += w->re[i]; sum_im += w->im[i]; }
    double mean_re = sum_re / (double)w->n;
    double mean_im = sum_im / (double)w->n;
    double two_mr = 2.0 * mean_re;
    double two_mi = 2.0 * mean_im;
    for (size_t i = 0; i < w->n; i++) {
        w->re[i] = two_mr - w->re[i];
        w->im[i] = two_mi - w->im[i];
    }
    return val_retain(args[0]);
}

/* =========================================================================
 * wave_topk(wave, k) → list of [item, probability] pairs
 * Partial selection: O(N*k).  k is small (≤ 16 in practice) so this is
 * fast enough; no need for a heap.
 * ======================================================================= */

NATIVE(wave_topk) {
    if (argc < 2) return err_(interp, "wave_topk(wave, k): need 2 args");
    CWave* w = cwave_get(args[0]);
    if (!w) return err_(interp, "wave_topk(): arg 1 is not a CWave");
    if (args[1]->type != VAL_INT)
        return err_(interp, "wave_topk(): arg 2 must be an int");
    int64_t k = args[1]->as.integer;
    if (k <= 0) return val_list_new();
    if ((size_t)k > w->n) k = (int64_t)w->n;

    /* probabilities array + parallel index array for partial-select. */
    double* probs = (double*)malloc(w->n * sizeof(double));
    int*    idx   = (int*)   malloc(w->n * sizeof(int));
    if (!probs || !idx) { free(probs); free(idx);
                          return err_(interp, "wave_topk(): out of memory"); }
    for (size_t i = 0; i < w->n; i++) {
        probs[i] = w->re[i] * w->re[i] + w->im[i] * w->im[i];
        idx[i]   = (int)i;
    }
    /* partial selection sort */
    for (int64_t kk = 0; kk < k; kk++) {
        int best = (int)kk;
        for (size_t j = (size_t)kk + 1; j < w->n; j++)
            if (probs[j] > probs[best]) best = (int)j;
        if (best != (int)kk) {
            double pt = probs[kk]; probs[kk] = probs[best]; probs[best] = pt;
            int    it = idx[kk];   idx[kk]   = idx[best];   idx[best]   = it;
        }
    }
    Value* out = val_list_new();
    SpectList* dom = w->domain ? w->domain->as.list : NULL;
    for (int64_t kk = 0; kk < k; kk++) {
        Value* pair = val_list_new();
        Value* item = (dom && idx[kk] < dom->length)
                      ? val_retain(dom->items[idx[kk]])
                      : val_int((int64_t)idx[kk]);
        Value* p = val_float(probs[kk]);
        val_list_append(pair, item); val_release(item);
        val_list_append(pair, p);    val_release(p);
        val_list_append(out, pair);
        val_release(pair);
    }
    free(probs); free(idx);
    return out;
}

/* =========================================================================
 * Domain helpers — implemented as natives for speed (sieve over 10k
 * primes is fine in SPECTRA too, but the C version is ~50× faster).
 * ======================================================================= */

NATIVE(sieve_primes) {
    if (argc < 2 || args[0]->type != VAL_INT || args[1]->type != VAL_INT)
        return err_(interp, "sieve_primes(lo, hi): two ints");
    int64_t lo = args[0]->as.integer;
    int64_t hi = args[1]->as.integer;
    if (hi < 2) hi = 2;
    if (lo < 2) lo = 2;
    if (hi < lo) return val_list_new();
    char* sieve = (char*)calloc((size_t)hi + 1, 1);
    if (!sieve) return err_(interp, "sieve_primes(): out of memory");
    for (int64_t i = 2; i * i <= hi; i++) {
        if (sieve[i]) continue;
        for (int64_t j = i * i; j <= hi; j += i) sieve[j] = 1;
    }
    Value* out = val_list_new();
    for (int64_t i = lo; i <= hi; i++) {
        if (!sieve[i]) {
            Value* v = val_int(i);
            val_list_append(out, v);
            val_release(v);
        }
    }
    free(sieve);
    return out;
}

NATIVE(is_prime) {
    if (argc < 1 || args[0]->type != VAL_INT)
        return err_(interp, "is_prime(n): int");
    int64_t n = args[0]->as.integer;
    if (n < 2) return val_bool(0);
    if (n < 4) return val_bool(1);
    if ((n & 1) == 0) return val_bool(0);
    for (int64_t i = 3; i * i <= n; i += 2)
        if (n % i == 0) return val_bool(0);
    return val_bool(1);
}

NATIVE(cross) {
    if (argc < 2 || args[0]->type != VAL_LIST || args[1]->type != VAL_LIST)
        return err_(interp, "cross(a, b): two lists");
    SpectList* a = args[0]->as.list;
    SpectList* b = args[1]->as.list;
    Value* out = val_list_new();
    for (int i = 0; i < a->length; i++) {
        for (int j = 0; j < b->length; j++) {
            Value* pair = val_list_new();
            val_list_append(pair, a->items[i]);
            val_list_append(pair, b->items[j]);
            val_list_append(out, pair);
            val_release(pair);
        }
    }
    return out;
}

/* =========================================================================
 * Registration helper — called from register_builtins.
 * ======================================================================= */

void wave_natives_register(Env* env) {
    env_define(env, "wave_uniform",     val_native(builtin_wave_uniform));
    env_define(env, "wave_length",      val_native(builtin_wave_length));
    env_define(env, "wave_probability", val_native(builtin_wave_probability));
    env_define(env, "wave_phase_flip",  val_native(builtin_wave_phase_flip));
    env_define(env, "wave_invert_mean", val_native(builtin_wave_invert_mean));
    env_define(env, "bool_mask_from",   val_native(builtin_bool_mask_from));
    env_define(env, "wave_topk",        val_native(builtin_wave_topk));
    env_define(env, "sieve_primes",     val_native(builtin_sieve_primes));
    env_define(env, "is_prime",         val_native(builtin_is_prime));
    env_define(env, "cross",            val_native(builtin_cross));
    /* No cap_register() calls here — these are pure compute.  This is
     * what makes the Grover canary work under `--untrusted`.            */
}
