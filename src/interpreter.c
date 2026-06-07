/*
 * interpreter.c — Tree-walk interpreter for the SPECTRA programming language.
 *
 * Dispatch model:
 *   interp_exec  — statement-level nodes (side-effects, no return value)
 *   interp_eval  — expression-level nodes (returns a Value*, ref_count >= 1)
 *
 * Ownership rules:
 *   - interp_eval always returns a NEW reference (caller must val_release).
 *   - env_define/env_set both retain the value they store.
 *   - When a signal is set, functions return NULL / return early; the caller
 *     must propagate by checking interp->signal after every call.
 */

#include "interpreter.h"
#include "bigint.h"
#include "builtins.h"
#include "modules.h"
#include "lexer.h"
#include "parser.h"
#include "utf8.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdarg.h>
#include <ctype.h>
#include <inttypes.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#include <wininet.h>
/* Undefine Windows macros that conflict with local variable names */
#ifdef lst1
#undef lst1
#endif
#ifdef lst2
#undef lst2
#endif
#ifdef lst3
#undef lst3
#endif
#ifdef lst4
#undef lst4
#endif
#ifdef lst5
#undef lst5
#endif
#ifdef lst6
#undef lst6
#endif
#ifdef lst7
#undef lst7
#endif
#ifdef lst8
#undef lst8
#endif
#ifdef lst9
#undef lst9
#endif
#ifdef lst10
#undef lst10
#endif
#ifdef lst11
#undef lst11
#endif
#ifdef lst12
#undef lst12
#endif
#ifdef lst13
#undef lst13
#endif
#ifdef lst14
#undef lst14
#endif
#ifdef lst15
#undef lst15
#endif
#ifdef lst16
#undef lst16
#endif
#endif

/* =========================================================================
 * Internal helpers
 * ====================================================================== */

#define CHECK_ERR(interp)  do { if ((interp)->signal == SIG_ERROR) return; } while(0)
#define CHECK_ERR_NULL(interp)  do { if ((interp)->signal == SIG_ERROR) return NULL; } while(0)

/* Forward declarations for the arbitrary-precision integer helpers (defined
 * lower down, but used by the compound-assignment path which appears first). */
static int    is_intish(Value* v);
static Value* intish_arith(const char* op, Value* L, Value* R, int* err);
static int    intish_cmp(Value* L, Value* R);   /* exact -1/0/1 over INT/BIGINT */

/* FedVal — internal state for a federated ask() value */
typedef struct {
    char request_id[64];
    int  min_votes;
    int  timeout_s;
} FedVal;

static void fedval_free(void* p) { free(p); }

static int fed_local_get(const char* path, char* resp, size_t cap) {
    resp[0] = '\0';
#ifdef _WIN32
    HINTERNET hInet = InternetOpenA("SPECTRA/1.0",
        INTERNET_OPEN_TYPE_DIRECT, NULL, NULL, 0);
    if (!hInet) return 0;
    HINTERNET hConn = InternetConnectA(hInet, "127.0.0.1", 5000,
        NULL, NULL, INTERNET_SERVICE_HTTP, 0, 0);
    if (!hConn) { InternetCloseHandle(hInet); return 0; }
    HINTERNET hReq = HttpOpenRequestA(hConn, "GET", path, NULL, NULL, NULL,
        INTERNET_FLAG_RELOAD | INTERNET_FLAG_NO_CACHE_WRITE, 0);
    if (!hReq) { InternetCloseHandle(hConn); InternetCloseHandle(hInet); return 0; }
    int sc = 0;
    if (HttpSendRequestA(hReq, NULL, 0, NULL, 0)) {
        DWORD sz = sizeof(DWORD), status = 0;
        HttpQueryInfoA(hReq, HTTP_QUERY_STATUS_CODE | HTTP_QUERY_FLAG_NUMBER,
                       &status, &sz, NULL);
        sc = (int)status;
        DWORD n = 0; size_t tot = 0;
        while (tot + 1 < cap) {
            n = 0;
            if (!InternetReadFile(hReq, resp + tot,
                    (DWORD)(cap - tot - 1), &n) || !n) break;
            tot += n;
        }
        resp[tot] = 0;
    }
    InternetCloseHandle(hReq);
    InternetCloseHandle(hConn);
    InternetCloseHandle(hInet);
    return sc;
#else
    (void)path; (void)resp; (void)cap;
    return 0;
#endif
}

static int fed_local_post(const char* path, const char* body,
                           char* resp, size_t cap) {
    resp[0] = '\0';
#ifdef _WIN32
    HINTERNET hInet = InternetOpenA("SPECTRA/1.0",
        INTERNET_OPEN_TYPE_DIRECT, NULL, NULL, 0);
    if (!hInet) return 0;
    HINTERNET hConn = InternetConnectA(hInet, "127.0.0.1", 5000,
        NULL, NULL, INTERNET_SERVICE_HTTP, 0, 0);
    if (!hConn) { InternetCloseHandle(hInet); return 0; }
    HINTERNET hReq = HttpOpenRequestA(hConn, "POST", path, NULL, NULL, NULL,
        INTERNET_FLAG_RELOAD | INTERNET_FLAG_NO_CACHE_WRITE, 0);
    if (!hReq) { InternetCloseHandle(hConn); InternetCloseHandle(hInet); return 0; }
    const char* hdrs = "Content-Type: application/json\r\n";
    int sc = 0;
    if (HttpSendRequestA(hReq, hdrs, (DWORD)strlen(hdrs),
                         (LPVOID)body, (DWORD)strlen(body))) {
        DWORD sz = sizeof(DWORD), status = 0;
        HttpQueryInfoA(hReq, HTTP_QUERY_STATUS_CODE | HTTP_QUERY_FLAG_NUMBER,
                       &status, &sz, NULL);
        sc = (int)status;
        DWORD n = 0; size_t tot = 0;
        while (tot + 1 < cap) {
            n = 0;
            if (!InternetReadFile(hReq, resp + tot,
                    (DWORD)(cap - tot - 1), &n) || !n) break;
            tot += n;
        }
        resp[tot] = 0;
    }
    InternetCloseHandle(hReq);
    InternetCloseHandle(hConn);
    InternetCloseHandle(hInet);
    return sc;
#else
    (void)path; (void)body; (void)resp; (void)cap;
    return 0;
#endif
}

/* Forward declarations */
/* call_func — invoke a VAL_FUNC value (exported for natives that take
 * function arguments like map/filter/reduce/wave_phase_flip). */
Value* call_func(Interpreter* interp, Value* fn, Value** args, int argc, int line);
static Value* eval_binary(Interpreter* interp, ASTNode* node);
static Value* eval_unary(Interpreter* interp, ASTNode* node);
static Value* eval_call(Interpreter* interp, ASTNode* node);
static Value* eval_method_call(Interpreter* interp, ASTNode* node);
static Value* eval_index(Interpreter* interp, ASTNode* node);
static void   exec_assign(Interpreter* interp, ASTNode* node);
static void   exec_aug_assign(Interpreter* interp, ASTNode* node);
static void   exec_for(Interpreter* interp, ASTNode* node);
static void   exec_wave_for(Interpreter* interp, ASTNode* node);
static void   exec_match(Interpreter* interp, ASTNode* node);
static void   exec_func_def(Interpreter* interp, ASTNode* node);
static void   exec_struct_def(Interpreter* interp, ASTNode* node);
static Value* eval_alloc(Interpreter* interp, ASTNode* node);
static Value* eval_array_lit(Interpreter* interp, ASTNode* node);

/* Push a new scope, save/restore current_env around block execution */
static Env* push_scope(Interpreter* interp) {
    Env* outer = interp->current_env;
    Env* inner = env_new(outer);
    interp->current_env = inner;
    return outer; /* return outer so caller can restore */
}

static void pop_scope(Interpreter* interp, Env* outer) {
    Env* inner = interp->current_env;
    interp->current_env = outer;
    env_release(inner);
}

/* =========================================================================
 * Error
 * ====================================================================== */

void interp_error(Interpreter* interp, int line, const char* fmt, ...) {
    interp->signal     = SIG_ERROR;
    /* Natives and deep helpers often have no AST node and pass line 0/-1.
     * Fall back to the line of the statement/expression currently executing so
     * the report points at the call site instead of the useless "line 0". */
    if (line <= 0) line = interp->cur_line;
    interp->error_line = line;
    va_list ap;
    va_start(ap, fmt);
    char base_msg[400];
    vsnprintf(base_msg, sizeof(base_msg), fmt, ap);
    va_end(ap);

    /* Append call stack trace if non-empty */
    if (interp->call_stack_top > 0) {
        char trace[256] = {0};
        int pos = 0;
        pos += snprintf(trace + pos, sizeof(trace) - (size_t)pos,
                        "\n  Traceback:");
        for (int i = interp->call_stack_top - 1; i >= 0 && pos < (int)sizeof(trace) - 1; i--) {
            pos += snprintf(trace + pos, sizeof(trace) - (size_t)pos,
                            "\n    %s (line %d)",
                            interp->call_stack[i].func_name,
                            interp->call_stack[i].call_line);
        }
        snprintf(interp->error_msg, sizeof(interp->error_msg), "%s%s", base_msg, trace);
    } else {
        strncpy(interp->error_msg, base_msg, sizeof(interp->error_msg) - 1);
        interp->error_msg[sizeof(interp->error_msg) - 1] = '\0';
    }
}

/* =========================================================================
 * interp_new / interp_free
 * ====================================================================== */

Interpreter* interp_new(void) {
    Interpreter* interp = (Interpreter*)calloc(1, sizeof(Interpreter));
    if (!interp) {
        fprintf(stderr, "fatal: out of memory allocating Interpreter\n");
        exit(1);
    }
    interp->globals         = env_new(NULL);
    interp->current_env     = interp->globals;
    interp->signal          = SIG_NONE;
    interp->return_val      = NULL;
    interp->call_depth      = 0;
    interp->sim_mode        = 0;
    interp->call_stack_top  = 0;
    interp->think_emit      = NULL;
    interp->drift_count     = 0;
    interp->when_nodes      = NULL;
    interp->when_count      = 0;
    interp->when_cap        = 0;
    interp->when_fired      = NULL;
    interp->test_mode       = 0;
    interp->tests_passed    = 0;
    interp->tests_failed    = 0;
    interp->on_change_count = 0;
    interp->object_count    = 0;
    interp->n_particles     = 50;
    interp->yield_list      = NULL;
    interp->retained_module_asts      = NULL;
    interp->retained_module_count     = 0;
    interp->retained_module_cap       = 0;
    interp->retained_module_envs      = NULL;
    interp->retained_module_env_count = 0;
    interp->retained_module_env_cap   = 0;
    interp->module_cache              = val_map_new();

    register_builtins(interp->globals);
    return interp;
}

/* Append a parsed module AST to the retention list — kept alive until
 * interp_free so any VAL_FUNC pointing into it stays callable. */
int interp_retain_module_ast(Interpreter* interp, ASTNode* prog) {
    if (!interp || !prog) return 0;
    if (interp->retained_module_count >= interp->retained_module_cap) {
        int new_cap = interp->retained_module_cap ? interp->retained_module_cap * 2 : 4;
        ASTNode** nb = (ASTNode**)realloc(interp->retained_module_asts,
                                          sizeof(ASTNode*) * (size_t)new_cap);
        if (!nb) return 0;
        interp->retained_module_asts = nb;
        interp->retained_module_cap  = new_cap;
    }
    interp->retained_module_asts[interp->retained_module_count++] = prog;
    return 1;
}

/* Append a closure env to the retention list — kept alive until interp_free.
 * This is largely a safety net; val_func() already env_retain's closures, so
 * the env survives as long as a VAL_FUNC referencing it does.  Listing the env
 * here makes the ownership explicit and protects against constructors that
 * forget to retain (e.g. future code paths). */
int interp_retain_module_env(Interpreter* interp, Env* env) {
    if (!interp || !env) return 0;
    if (interp->retained_module_env_count >= interp->retained_module_env_cap) {
        int new_cap = interp->retained_module_env_cap ? interp->retained_module_env_cap * 2 : 4;
        Env** nb = (Env**)realloc(interp->retained_module_envs,
                                  sizeof(Env*) * (size_t)new_cap);
        if (!nb) return 0;
        interp->retained_module_envs = nb;
        interp->retained_module_env_cap = new_cap;
    }
    interp->retained_module_envs[interp->retained_module_env_count++] = env_retain(env);
    return 1;
}

/* Move src's retained module envs/ASTs onto dst (transfer of ownership, no
 * extra retain).  Used by NESTED imports: when module A (run in a sub-interp)
 * imports module B, B's env/AST get parked on A's sub-interp.  Before that sub
 * is freed by the outer import, we bubble these lifetimes up to the caller --
 * ultimately the top-level interpreter -- so B's functions don't become
 * use-after-free.  Fixes the long-standing two-level .sp import crash. */
void interp_adopt_module_retentions(Interpreter* dst, Interpreter* src) {
    if (!dst || !src) return;
    for (int i = 0; i < src->retained_module_env_count; i++) {
        Env* e = src->retained_module_envs[i];
        if (!e) continue;
        if (dst->retained_module_env_count >= dst->retained_module_env_cap) {
            int nc = dst->retained_module_env_cap ? dst->retained_module_env_cap * 2 : 4;
            Env** nb = (Env**)realloc(dst->retained_module_envs, sizeof(Env*) * (size_t)nc);
            if (!nb) return;
            dst->retained_module_envs = nb;
            dst->retained_module_env_cap = nc;
        }
        dst->retained_module_envs[dst->retained_module_env_count++] = e; /* transfer */
    }
    src->retained_module_env_count = 0;
    for (int i = 0; i < src->retained_module_count; i++) {
        ASTNode* a = src->retained_module_asts[i];
        if (!a) continue;
        if (dst->retained_module_count >= dst->retained_module_cap) {
            int nc = dst->retained_module_cap ? dst->retained_module_cap * 2 : 4;
            ASTNode** nb = (ASTNode**)realloc(dst->retained_module_asts, sizeof(ASTNode*) * (size_t)nc);
            if (!nb) return;
            dst->retained_module_asts = nb;
            dst->retained_module_cap = nc;
        }
        dst->retained_module_asts[dst->retained_module_count++] = a; /* transfer */
    }
    src->retained_module_count = 0;
}

/* =========================================================================
 * gc_collect — simple cycle breaker for closure/env reference cycles (F.3)
 *
 * Problem: A nested function definition like
 *   func make_counter():
 *       count = 0
 *       func increment(): ...
 *       return increment
 * creates a ref cycle: counter_env → increment (VAL_FUNC) → counter_env.
 * When the last external reference to `increment` is released, neither
 * `increment` nor `counter_env` reaches refcount 0, so they both leak.
 *
 * Solution: Walk all entries in every reachable Env.  For each VAL_FUNC
 * value found, check if that same Value* pointer appears in the function's
 * own closure env.  If it does, zero that env entry (releasing the retain)
 * to break the cycle before we start releasing globals.
 *
 * Limitation: only breaks *direct* cycles (env → func → same-env).
 * Deeper cycles (A→B→C→A) and struct/list/map cycles are NOT detected —
 * those would require a full mark-and-sweep GC which is out of scope here.
 * Document as known limitation: avoid storing self-referential maps in
 * closures that outlive their defining scope.
 * ====================================================================== */

/* Break direct closure/env cycles in a single Env level.
 * Returns the number of cycle entries zeroed. */
static int gc_break_cycles_in_env(Env* env) {
    if (!env) return 0;
    int broken = 0;
    for (int bi = 0; bi < ENV_BUCKETS; bi++) {
        for (EnvEntry* e = env->buckets[bi]; e; e = e->next) {
            if (!e->val || e->val->type != VAL_FUNC) continue;
            Value* fn = e->val;
            Env* closure = fn->as.func.closure;
            if (!closure) continue;
            /* If the function's closure IS the env we're walking, this is a
             * normal top-level / module-level function that lives in its own
             * namespace. Top-level functions MUST be able to see their siblings
             * and recurse by name, and that namespace persists for the program
             * (or is intentionally retained for a module) — so there is no leak
             * to reclaim here. Breaking it would null out sibling/recursive
             * references (e.g. an imported module's `caller` calling `helper`).
             * Only foreign transient closures (closure != env, e.g. a returned
             * inner closure capturing its make_counter call-env) are real
             * reclaimable cycles. */
            if (closure == env) continue;
            /* If the closure is a persistent namespace (parent == NULL — a
             * program globals or an imported module's globals), it is NOT a
             * transient reclaimable frame.  A module function copied into
             * ANOTHER env (env_copy_to during import) keeps its closure pointing
             * at its home module namespace; that function also lives inside that
             * namespace, so the "fn appears in its own closure" test below would
             * fire and wrongly NULL the canonical entry there — breaking
             * recursion/sibling calls in the imported module (the two-level .sp
             * import bug: walking sub1->globals nulls symmath's `simplify` inside
             * sub2->globals).  Only true transient closures (a returned inner
             * function capturing its make_counter call-env, which always has a
             * parent chaining to globals) are real reclaimable cycles. */
            if (closure->parent == NULL) continue;
            /* Check if `fn` appears anywhere in its own closure env
             * (only one level deep — the immediate closure, not parents) */
            for (int ci = 0; ci < ENV_BUCKETS; ci++) {
                for (EnvEntry* ce = closure->buckets[ci]; ce; ce = ce->next) {
                    if (ce->val == fn) {
                        /* Cycle found: closure->fn->closure forms a loop.
                         * Break by zeroing the closure's reference to fn. */
                        val_release(ce->val);
                        ce->val = val_null(); /* keep entry valid but harmless */
                        broken++;
                    }
                }
            }
        }
    }
    return broken;
}

void interp_gc_collect(Interpreter* interp) {
    if (!interp || !interp->globals) return;
    /* Walk the globals env — that's where top-level closures live */
    gc_break_cycles_in_env(interp->globals);
    /* Also walk module envs retained by the interpreter */
    for (int i = 0; i < interp->retained_module_env_count; i++) {
        if (interp->retained_module_envs[i])
            gc_break_cycles_in_env(interp->retained_module_envs[i]);
    }
}

void interp_free(Interpreter* interp) {
    if (!interp) return;
    if (interp->return_val) {
        val_release(interp->return_val);
        interp->return_val = NULL;
    }
    if (interp->think_emit) {
        val_release(interp->think_emit);
        interp->think_emit = NULL;
    }
    free(interp->when_nodes);
    free(interp->when_fired);
    /* Release on_change prev vals */
    for (int i = 0; i < interp->on_change_count; i++) {
        if (interp->on_change_prev_vals[i])
            val_release(interp->on_change_prev_vals[i]);
    }
    /* F.3: Break direct closure/env reference cycles BEFORE releasing
     * globals.  This prevents closures that form env→func→env loops from
     * leaking when the last external reference is released.              */
    interp_gc_collect(interp);
    /* Release globals BEFORE freeing module ASTs.  The order matters: any
     * VAL_FUNC stored in globals has a `body` pointer into a retained AST.
     * Releasing globals triggers val_release on those funcs, which is safe;
     * once globals is gone, no live Value can reference the ASTs anymore. */
    env_release(interp->globals);
    /* Release retained module closure envs (each was env_retain'd on insert) */
    for (int i = 0; i < interp->retained_module_env_count; i++) {
        if (interp->retained_module_envs[i])
            env_release(interp->retained_module_envs[i]);
    }
    free(interp->retained_module_envs);
    /* Free retained module ASTs */
    for (int i = 0; i < interp->retained_module_count; i++) {
        if (interp->retained_module_asts[i])
            node_free(interp->retained_module_asts[i]);
    }
    free(interp->retained_module_asts);
    /* Release module cache (may be shared with sub-interpreters — val_release
     * handles the ref-count; the map is freed only when the last owner drops it) */
    if (interp->module_cache) val_release(interp->module_cache);
    free(interp);
}

/* =========================================================================
 * interp_run
 * ====================================================================== */

/* Check registered when conditions (edge-triggered) */
static void check_when_conditions(Interpreter* interp) {
    for (int i = 0; i < interp->when_count; i++) {
        ASTNode* wn = interp->when_nodes[i];
        Value* cond = interp_eval(interp, wn->as.when_stmt.cond);
        if (interp->signal == SIG_ERROR) { interp->signal = SIG_NONE; continue; }
        int truthy = val_truthy(cond);
        val_release(cond);

        if (truthy && !interp->when_fired[i]) {
            interp->when_fired[i] = 1;
            interp_exec_block(interp, &wn->as.when_stmt.body, NULL);
            if (interp->signal == SIG_ERROR) return;
            if (interp->signal != SIG_NONE) interp->signal = SIG_NONE;
        } else if (!truthy) {
            interp->when_fired[i] = 0;
        }
    }
}

int interp_run(Interpreter* interp, ASTNode* program) {
    if (!program || program->kind != ND_PROGRAM) {
        interp_error(interp, 0, "interp_run: expected ND_PROGRAM node");
        return 0;
    }
    NodeList* stmts = &program->as.program.stmts;
    for (int i = 0; i < stmts->count; i++) {
        interp_exec(interp, stmts->items[i]);
        if (interp->signal == SIG_ERROR)  return 0;
        if (interp->signal == SIG_RETURN) interp->signal = SIG_NONE;
        if (interp->signal == SIG_BREAK || interp->signal == SIG_CONTINUE)
            interp->signal = SIG_NONE;
        /* Check when conditions after each top-level statement */
        if (interp->when_count > 0) {
            check_when_conditions(interp);
            if (interp->signal == SIG_ERROR) return 0;
        }
    }
    /* Auto-call main() if defined */
    Value* main_fn = env_get(interp->globals, "main");
    if (main_fn && (main_fn->type == VAL_FUNC || main_fn->type == VAL_NATIVE)) {
        Value* result = call_func(interp, main_fn, NULL, 0, 0);
        if (result) val_release(result);
        if (interp->signal == SIG_RETURN) interp->signal = SIG_NONE;
    }
    return (interp->signal != SIG_ERROR);
}

/* =========================================================================
 * interp_exec_block
 * ====================================================================== */

void interp_exec_block(Interpreter* interp, NodeList* stmts, Env* block_env) {
    Env* outer = interp->current_env;
    Env* scope;

    if (block_env) {
        /* Use the provided env directly (e.g. function call site) */
        scope = env_retain(block_env);
        interp->current_env = scope;
    } else {
        /* Create a fresh child scope */
        scope = env_new(outer);
        interp->current_env = scope;
    }

    for (int i = 0; i < stmts->count; i++) {
        interp_exec(interp, stmts->items[i]);
        if (interp->signal != SIG_NONE) break;
    }

    interp->current_env = outer;
    env_release(scope);
}

/* =========================================================================
 * Enum variant constructor registry (types + globals declared early so
 * ND_ENUM_DEF handler inside interp_exec can reference them).
 * The function bodies are defined after exec_struct_def below.
 * ====================================================================== */
typedef struct {
    char enum_name[64];
    char variant_name[64];
    char field_names[4][32];
    int  field_count;
} EnumVariantCtx;

typedef struct EnumVariantEntry {
    char                    key[128];  /* "EnumName.VariantName" */
    EnumVariantCtx*         ctx;
    struct EnumVariantEntry* next;
} EnumVariantEntry;

static EnumVariantEntry* g_enum_variant_list = NULL;
static EnumVariantCtx*   g_active_enum_ctx   = NULL;

static EnumVariantCtx* enum_variant_ctx_by_key(const char* key) {
    for (EnumVariantEntry* e = g_enum_variant_list; e; e = e->next)
        if (strcmp(e->key, key) == 0) return e->ctx;
    return NULL;
}

/* Forward declaration — defined after struct code below */
static Value* enum_variant_constructor(Interpreter* interp, Value** args, int argc);

/* =========================================================================
 * interp_exec — statement dispatch
 * ====================================================================== */

/* B.11b — high-resolution wall-clock microseconds.
 * Uses QueryPerformanceCounter on Windows (sub-microsecond resolution),
 * falls back to POSIX CLOCK_MONOTONIC on other platforms. */
long long spectra_now_us(void) {
#ifdef _WIN32
    static LARGE_INTEGER freq = { {0, 0} };
    if (freq.QuadPart == 0) QueryPerformanceFrequency(&freq);
    LARGE_INTEGER cnt;
    QueryPerformanceCounter(&cnt);
    /* Correct formula: multiply-then-divide (not divide-then-divide).
     * The old `cnt / (freq / 1e6)` had two bugs:
     *   1. If freq < 1,000,000 Hz the inner division yields 0 → divide-by-zero UB.
     *   2. On hardware with non-round QPC frequencies (e.g. 3,579,545 Hz ACPI PM
     *      timer), integer truncation introduced ~12 % timestamp error.
     * The correct form is `cnt * 1e6 / freq`.  Overflow: at 10 MHz the counter
     * wraps cnt*1e6 in ~29,000 years of uptime — not a concern in practice.
     * Guard against the degenerate freq==0 case (should never happen on real HW). */
    if (freq.QuadPart <= 0) return 0;
    return (long long)(cnt.QuadPart * 1000000LL / freq.QuadPart);
#elif defined(__APPLE__) || defined(__linux__) || defined(__unix__)
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000000LL + ts.tv_nsec / 1000LL;
#else
    /* Final fallback: CPU time via clock(), ~ms precision */
    return (long long)clock() * 1000000LL / CLOCKS_PER_SEC;
#endif
}

/* B.11b — find an existing named section or create a new slot.
 * Returns NULL when the section table is full. */
ProfSection* profiler_find_or_create(Interpreter* interp, const char* name) {
    for (int i = 0; i < interp->prof_section_count; i++) {
        if (strncmp(interp->prof_sections[i].name, name, 63) == 0)
            return &interp->prof_sections[i];
    }
    if (interp->prof_section_count >= PROF_SECTION_MAX) return NULL;
    ProfSection* s = &interp->prof_sections[interp->prof_section_count++];
    memset(s, 0, sizeof(*s));
    strncpy(s->name, name, 63);
    s->name[63] = '\0';
    return s;
}

/* B.11 — print profiler hotspot table (called from main.c after run) */
void interp_print_profile(Interpreter* interp) {
    /* Collect non-zero entries */
    int idx[128]; int n = 0;
    for (int k = 0; k < 128; k++) {
        if (interp->profile_call_count[k] > 0) idx[n++] = k;
    }
    if (n == 0) { printf("(no profile data)\n"); return; }
    /* Bubble-sort descending by total_clocks */
    for (int i = 0; i < n - 1; i++)
        for (int j = i + 1; j < n; j++)
            if (interp->profile_total_us[idx[j]] > interp->profile_total_us[idx[i]]) {
                int tmp = idx[i]; idx[i] = idx[j]; idx[j] = tmp;
            }
    printf("\n--- SPECTRA Profile Hotspots ---\n");
    printf("%-22s %8s %12s %10s\n", "NodeKind", "Calls", "Total(us)", "Avg(us)");
    printf("%-22s %8s %12s %10s\n", "----------------------", "--------", "------------", "----------");
    for (int i = 0; i < n; i++) {
        int k = idx[i];
        long long tot = interp->profile_total_us[k];
        int cnt       = interp->profile_call_count[k];
        long long avg = cnt > 0 ? tot / cnt : 0;
        printf("%-22s %8d %12lld %10lld\n",
               node_kind_name((NodeKind)k), cnt, tot, avg);
    }
    printf("--------------------------------\n");

    /* B.11b — also print named sections if any were recorded */
    if (interp->prof_section_count > 0) {
        /* Sort descending by total_us (bubble sort — small N) */
        int sn = interp->prof_section_count;
        int sidx[PROF_SECTION_MAX];
        for (int i = 0; i < sn; i++) sidx[i] = i;
        for (int i = 0; i < sn - 1; i++)
            for (int j = i + 1; j < sn; j++)
                if (interp->prof_sections[sidx[j]].total_us >
                    interp->prof_sections[sidx[i]].total_us) {
                    int tmp = sidx[i]; sidx[i] = sidx[j]; sidx[j] = tmp;
                }
        printf("\n--- SPECTRA Profile: named sections / @profile ---\n");
        printf("%-30s %8s %12s %10s\n", "Function/Section", "Calls", "Total(us)", "Avg(us)");
        printf("%-30s %8s %12s %10s\n",
               "------------------------------", "--------", "------------", "----------");
        for (int i = 0; i < sn; i++) {
            ProfSection* s = &interp->prof_sections[sidx[i]];
            long long avg = s->call_count > 0 ? s->total_us / s->call_count : 0;
            printf("%-30s %8d %12lld %10lld\n", s->name, s->call_count, s->total_us, avg);
        }
        printf("--------------------------------------------------\n");
    }
}

void interp_exec(Interpreter* interp, ASTNode* stmt) {
    if (!stmt) return;
    if (interp->signal != SIG_NONE) return;
    if (stmt->line > 0) interp->cur_line = stmt->line;

    /* B.11 — profiler timing (clock() gives CPU ticks; convert to microseconds) */
    clock_t _prof_t0 = 0;
    int _prof_kind = (stmt->kind >= 0 && stmt->kind < 128) ? (int)stmt->kind : -1;
    if (interp->profile_mode && _prof_kind >= 0) {
        _prof_t0 = clock();
    }

    /* @time_cap enforcement: check deadline before executing any statement */
    if (interp->time_cap_deadline != 0) {
        clock_t now = clock();
        if (now >= interp->time_cap_deadline) {
            int lim = interp->time_cap_limit_secs;
            interp->time_cap_deadline   = 0;
            interp->time_cap_limit_secs = 0;
            interp_error(interp, stmt ? stmt->line : 0,
                "time_cap: function exceeded %d second(s)", lim);
            return;
        }
    }

    switch (stmt->kind) {

    /* ------------------------------------------------------------------ */
    case ND_IMPORT: {
        const char* mod_name = stmt->as.import.module;
        char err[1024] = {0};
        const char* names[8];
        int nc = stmt->as.import.name_count;
        for (int i = 0; i < nc && i < 8; i++)
            names[i] = stmt->as.import.names[i];

        /* First try built-in module registry */
        if (modules_load(interp, interp->current_env, mod_name,
                         nc > 0 ? names : NULL, nc, err)) {
            /* Apply 'as alias' if present.
             * modules_load registers the module under the last component of the
             * dotted name (e.g. "spectra.tensor" → key "tensor"). If the user
             * wrote 'import spectra.tensor as T' we need to also bind it as T. */
            if (stmt->as.import.alias[0] != '\0') {
                /* Derive canonical key: everything after the last '.' */
                const char* canonical = strrchr(mod_name, '.');
                canonical = canonical ? canonical + 1 : mod_name;
                Value* mod_val = env_get(interp->current_env, canonical);
                if (mod_val)
                    env_define(interp->current_env, stmt->as.import.alias, mod_val);
            }
            break;
        }

        /* Try loading as .sp file from 4 search paths */
        {
            char sp_paths[5][512];
            snprintf(sp_paths[0], 512, "%s.sp",          mod_name);
            snprintf(sp_paths[1], 512, "lib/%s.sp",      mod_name);
            snprintf(sp_paths[2], 512, "modules/%s.sp",  mod_name);
            snprintf(sp_paths[3], 512, "../lib/%s.sp",   mod_name);
            /* Also search the directory of the currently executing source file */
            if (interp->source_dir[0])
                snprintf(sp_paths[4], 512, "%s/%s.sp", interp->source_dir, mod_name);
            else
                sp_paths[4][0] = '\0';

            int loaded = 0;
            for (int pi = 0; pi < 5 && !loaded; pi++) {
                FILE* f = fopen(sp_paths[pi], "rb");
                if (!f) continue;
                fseek(f, 0, SEEK_END);
                long fsz = ftell(f);
                fseek(f, 0, SEEK_SET);
                char* src = (char*)malloc((size_t)fsz + 1);
                if (!src) { fclose(f); continue; }
                size_t read_n = fread(src, 1, (size_t)fsz, f);
                fclose(f);
                src[read_n] = '\0';

                /* Lex + parse + exec in a sub-interpreter sharing globals */
                Lexer* sub_lex = lexer_new(src);
                free(src);
                if (!lexer_tokenize(sub_lex)) { lexer_free(sub_lex); continue; }
                Parser* sub_par = parser_new(sub_lex->tokens, sub_lex->tok_count);
                ASTNode* sub_prog = parser_parse(sub_par);
                lexer_free(sub_lex);
                if (!sub_prog) {
                    snprintf(err, sizeof(err), "parse error in '%.200s': %.700s",
                             sp_paths[pi], sub_par->error_msg);
                    parser_free(sub_par);
                    continue;
                }
                parser_free(sub_par);

                /* Execute in a child scope of globals so exported names leak up */
                Env* mod_env = env_new(interp->globals);
                Env* saved   = interp->current_env;
                interp->current_env = mod_env;

                NodeList* mstmts = &sub_prog->as.program.stmts;
                for (int si = 0; si < mstmts->count; si++) {
                    interp_exec(interp, mstmts->items[si]);
                    if (interp->signal == SIG_ERROR) break;
                    if (interp->signal == SIG_RETURN) interp->signal = SIG_NONE;
                }
                interp->current_env = saved;

                /* Copy all names defined in mod_env into current_env
                 * (respecting is_from / names filter) */
                if (interp->signal != SIG_ERROR) {
                    if (nc > 0) {
                        /* from mod import name1, name2 */
                        for (int i = 0; i < nc; i++) {
                            Value* v = env_get(mod_env, names[i]);
                            if (v) env_define(interp->current_env, names[i], v);
                        }
                    } else {
                        /* import mod  OR  import mod as alias
                         * Build a VAL_MAP from all top-level bindings in mod_env
                         * and register it under the module name (or alias). */
                        Value* module_map = val_map_new();
                        for (int bi = 0; bi < ENV_BUCKETS; bi++) {
                            EnvEntry* ent = mod_env->buckets[bi];
                            while (ent) {
                                val_map_set(module_map, ent->key, ent->val);
                                ent = ent->next;
                            }
                        }
                        const char* bind_name = (stmt->as.import.alias[0] != '\0')
                                                ? stmt->as.import.alias
                                                : mod_name;
                        env_define(interp->current_env, bind_name, module_map);
                        val_release(module_map);
                    }
                    loaded = 1;
                }
                /* CRITICAL: Do NOT node_free(sub_prog) — VAL_FUNC bodies
                 * defined inside the module point into this AST.  Retain it
                 * on the interpreter so its lifetime matches the parent.
                 * Also keep mod_env alive (closures captured it). */
                if (!interp_retain_module_ast(interp, sub_prog)) {
                    /* OOM — best-effort fallback: don't free, accept tiny leak
                     * rather than risk dangling pointers on later calls. */
                    (void)sub_prog;
                }
                interp_retain_module_env(interp, mod_env);
                env_release(mod_env);
                if (interp->signal == SIG_ERROR) return;
            }

            if (!loaded && interp->signal != SIG_ERROR) {
                interp_error(interp, stmt->line,
                    "import '%s' failed: %s", mod_name,
                    err[0] ? err : "module not found");
            }
        }
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_FUNC_DEF:
        exec_func_def(interp, stmt);
        break;

    /* ------------------------------------------------------------------ */
    case ND_STRUCT_DEF:
        exec_struct_def(interp, stmt);
        break;

    /* ------------------------------------------------------------------ */
    case ND_ASSIGN:
        exec_assign(interp, stmt);
        break;

    /* ------------------------------------------------------------------ */
    case ND_AUG_ASSIGN:
        exec_aug_assign(interp, stmt);
        break;

    /* ------------------------------------------------------------------ */
    case ND_RETURN: {
        Value* v = NULL;
        if (stmt->as.ret.value) {
            v = interp_eval(interp, stmt->as.ret.value);
            if (interp->signal == SIG_ERROR) return;
        } else {
            v = val_null();
        }
        /* Release any previously stored return value */
        if (interp->return_val) {
            val_release(interp->return_val);
        }
        interp->return_val = val_retain(v);
        val_release(v);
        interp->signal = SIG_RETURN;
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_REQUIRES: {
        /* Switch to strict mode and grant only the listed capabilities.
         * Pure natives (untagged) remain available regardless.            */
        cap_set_restrict(&interp->caps);
        for (int i = 0; i < stmt->as.requires_stmt.cap_count; i++)
            cap_set_grant(&interp->caps, stmt->as.requires_stmt.caps[i]);
        break;
    }

    case ND_RAISE: {
        /* raise <expr> — evaluate the expression, convert to a string message,
         * then trigger SIG_ERROR so the nearest try/except catches it.         */
        Value* v = stmt->as.raise_stmt.expr
                   ? interp_eval(interp, stmt->as.raise_stmt.expr)
                   : val_str("exception");
        if (interp->signal == SIG_ERROR) { if (v) val_release(v); return; }
        char* msg = val_to_string(v);
        val_release(v);
        interp_error(interp, stmt->line, "%s", msg);
        free(msg);
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_YIELD: {
        /* yield <expr> — append to the generator's accumulator list if inside
         * a generator call; otherwise it is a no-op. */
        Value* yv = stmt->as.yield_stmt.value
                    ? interp_eval(interp, stmt->as.yield_stmt.value)
                    : val_null();
        if (interp->signal == SIG_ERROR) { if (yv) val_release(yv); return; }
        if (interp->yield_list) {
            val_list_append(interp->yield_list, yv);
        }
        val_release(yv);
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_IF: {
        Value* cond = interp_eval(interp, stmt->as.if_stmt.cond);
        if (interp->signal == SIG_ERROR) return;
        int truthy = val_truthy(cond);
        val_release(cond);

        if (truthy) {
            interp_exec_block(interp, &stmt->as.if_stmt.then_body, NULL);
        } else {
            /* Try elif clauses */
            int matched = 0;
            for (int i = 0; i < stmt->as.if_stmt.elif_count; i++) {
                Value* ec = interp_eval(interp, stmt->as.if_stmt.elif_conds[i]);
                if (interp->signal == SIG_ERROR) return;
                int et = val_truthy(ec);
                val_release(ec);
                if (et) {
                    interp_exec_block(interp, &stmt->as.if_stmt.elif_bodies[i], NULL);
                    matched = 1;
                    break;
                }
            }
            if (!matched && stmt->as.if_stmt.has_else) {
                interp_exec_block(interp, &stmt->as.if_stmt.else_body, NULL);
            }
        }
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_WAVE_IF: {
        Value* subj = interp_eval(interp, stmt->as.wave_if.subject);
        if (interp->signal == SIG_ERROR) return;
        if (subj->type != VAL_SPECT) {
            interp_error(interp, stmt->line,
                "wave_if: subject must be a Specton, got %s",
                val_type_name(subj->type));
            val_release(subj);
            return;
        }
        uint8_t peak = spect_peak(subj->as.spect);
        val_release(subj);

        int matched = 0;
        for (int i = 0; i < stmt->as.wave_if.at_count; i++) {
            if (stmt->as.wave_if.at_vals[i] == (int)peak) {
                interp_exec_block(interp, &stmt->as.wave_if.at_bodies[i], NULL);
                matched = 1;
                break;
            }
        }
        if (!matched && stmt->as.wave_if.has_else) {
            interp_exec_block(interp, &stmt->as.wave_if.else_body, NULL);
        }
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_FOR:
        exec_for(interp, stmt);
        break;

    /* ------------------------------------------------------------------ */
    case ND_WAVE_FOR:
        exec_wave_for(interp, stmt);
        break;

    /* ------------------------------------------------------------------ */
    case ND_WHILE: {
        while (1) {
            Value* cond = interp_eval(interp, stmt->as.while_stmt.cond);
            if (interp->signal == SIG_ERROR) return;
            int truthy = val_truthy(cond);
            val_release(cond);
            if (!truthy) break;

            interp_exec_block(interp, &stmt->as.while_stmt.body, NULL);

            if (interp->signal == SIG_BREAK) {
                interp->signal = SIG_NONE;
                break;
            }
            if (interp->signal == SIG_CONTINUE) {
                interp->signal = SIG_NONE;
                continue;
            }
            if (interp->signal != SIG_NONE) break; /* RETURN or ERROR */
        }
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_TRY: {
        /* Execute try body, catching runtime errors */
        for (int i = 0; i < stmt->as.try_stmt.try_body.count; i++) {
            interp_exec(interp, stmt->as.try_stmt.try_body.items[i]);
            /* If we get an error signal, break and run handler */
            if (interp->signal == SIG_ERROR) {
                if (stmt->as.try_stmt.has_except) {
                    /* bind error message to exc_var if provided */
                    if (stmt->as.try_stmt.exc_var[0] != '\0') {
                        Value* err_val = val_str(interp->error_msg);
                        env_define(interp->current_env,
                                   stmt->as.try_stmt.exc_var, err_val);
                        val_release(err_val);
                    }
                    interp->signal = SIG_NONE;
                    interp->error_msg[0] = '\0';
                    for (int j = 0; j < stmt->as.try_stmt.handler.count; j++)
                        interp_exec(interp, stmt->as.try_stmt.handler.items[j]);
                } else {
                    interp->signal = SIG_NONE;
                    interp->error_msg[0] = '\0';
                }
                break;
            }
        }
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_MATCH:
        exec_match(interp, stmt);
        break;

    /* ------------------------------------------------------------------ */
    case ND_EXPR_STMT: {
        Value* v = interp_eval(interp, stmt->as.expr_stmt.expr);
        if (interp->signal == SIG_ERROR) return;
        val_release(v);
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_FREE: {
        Value* v = interp_eval(interp, stmt->as.free_stmt.target);
        if (interp->signal == SIG_ERROR) return;
        /* Release the value — if it was the only reference it is destroyed */
        val_release(v);
        /* Also attempt to undefine the variable so subsequent access fails cleanly */
        if (stmt->as.free_stmt.target->kind == ND_IDENT) {
            /* Re-bind to null so the name still exists but holds nothing */
            Value* null_v = val_null();
            env_set(interp->current_env,
                    stmt->as.free_stmt.target->as.ident.name,
                    null_v);
            val_release(null_v);
        }
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_BREAK:
        interp->signal = SIG_BREAK;
        break;

    /* ------------------------------------------------------------------ */
    case ND_CONTINUE:
        interp->signal = SIG_CONTINUE;
        break;

    /* ------------------------------------------------------------------ */
    case ND_C_INLINE:
        fprintf(stderr, "warning: c_inline not supported in interpreter mode (line %d)\n",
                stmt->line);
        break;

    /* ------------------------------------------------------------------ */
    case ND_AGENT_DEF: {
        const char* agent_name = stmt->as.agent_def.name;
        char key_buf[128] = {0};

        /* Register with cortex if available */
        Value* reg_fn = env_get(interp->current_env, "cortex_register");
        if (reg_fn && reg_fn->type == VAL_NATIVE) {
            Value* name_val = val_str(agent_name);
            Value* key_val  = reg_fn->as.native(interp, &name_val, 1);
            val_release(name_val);
            if (key_val) {
                if (key_val->type == VAL_STR && key_val->as.string)
                    strncpy(key_buf, key_val->as.string, 127);
                val_release(key_val);
            }
        }
        if (interp->signal == SIG_ERROR) { interp->signal = SIG_NONE; }

        /* Bind agent identity variables */
        Value* key_v  = val_str(key_buf);
        Value* name_v = val_str(agent_name);
        env_define(interp->current_env, "__agent_key__",  key_v);
        env_define(interp->current_env, "__agent_name__", name_v);
        env_define(interp->current_env, "key", val_str(key_buf));
        val_release(key_v); val_release(name_v);

        /* Execute on start: handlers immediately; register on message handler */
        for (int h = 0; h < stmt->as.agent_def.handlers.count; h++) {
            ASTNode* handler = stmt->as.agent_def.handlers.items[h];
            if (handler->kind != ND_ON_HANDLER) continue;
            if (strcmp(handler->as.on_handler.event, "start") == 0) {
                interp_exec_block(interp, &handler->as.on_handler.body, NULL);
                if (interp->signal == SIG_ERROR) return;
                if (interp->signal == SIG_RETURN) interp->signal = SIG_NONE;
            } else if (strcmp(handler->as.on_handler.event, "message") == 0) {
                /* Store the handler ASTNode pointer as userdata so listen() can exec it */
                /* We store it as a userdata with type "on_message_handler" pointing to handler */
                Value* ud = val_userdata((void*)handler, "on_message_handler", NULL);
                env_define(interp->current_env, "__on_message__", ud);
                val_release(ud);
            }
        }
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_REFLECT_STMT: {
        Value* content = interp_eval(interp, stmt->as.reflect_stmt.expr);
        if (interp->signal == SIG_ERROR) return;

        /* Try to post via cortex_send */
        Value* key_val = env_get(interp->current_env, "__agent_key__");
        if (!key_val) key_val = env_get(interp->current_env, "key");
        Value* send_fn = env_get(interp->current_env, "cortex_send");

        if (send_fn && send_fn->type == VAL_NATIVE &&
            key_val  && key_val->type == VAL_STR   &&
            key_val->as.string && key_val->as.string[0] != '\0') {
            Value* send_args[2] = { val_retain(key_val), val_retain(content) };
            Value* r = send_fn->as.native(interp, send_args, 2);
            val_release(send_args[0]); val_release(send_args[1]);
            if (r) val_release(r);
            if (interp->signal == SIG_ERROR) interp->signal = SIG_NONE;
        } else {
            val_print(content); printf("\n");
        }
        val_release(content);
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_SPAWN_STMT: {
        /* spawn [name]: body — executes in an isolated child scope.
         * spawn_depth > 0 causes exec_assign to always env_define (local),
         * so outer-scope variables are never mutated by the spawn body. */
        Env* outer = push_scope(interp);
        interp->spawn_depth++;
        for (int i = 0; i < stmt->as.spawn_stmt.body.count; i++) {
            interp_exec(interp, stmt->as.spawn_stmt.body.items[i]);
            if (interp->signal != SIG_NONE) break;
        }
        interp->spawn_depth--;
        pop_scope(interp, outer);
        /* Swallow RETURN / BREAK / CONTINUE — they don't escape spawn */
        if (interp->signal == SIG_RETURN || interp->signal == SIG_BREAK ||
            interp->signal == SIG_CONTINUE)
            interp->signal = SIG_NONE;
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_DESTRUCT_ASSIGN: {
        Value* val = interp_eval(interp, stmt->as.destruct_assign.value);
        if (interp->signal == SIG_ERROR) return;
        int tc = stmt->as.destruct_assign.target_count;
        if (val->type == VAL_LIST) {
            SpectList* lst = val->as.list;
            for (int i = 0; i < tc; i++) {
                int owned = (i >= lst->length);     /* val_null() padding is ours */
                Value* item = owned ? val_null() : lst->items[i];
                if (interp->spawn_depth > 0)
                    env_define(interp->current_env, stmt->as.destruct_assign.targets[i], item);
                else if (!env_set(interp->current_env, stmt->as.destruct_assign.targets[i], item))
                    env_define(interp->current_env, stmt->as.destruct_assign.targets[i], item);
                if (owned) val_release(item);  /* release only the fresh paddings, not borrowed items */
            }
        } else if (val->type == VAL_ARRAY) {
            SpectArray* arr = val->as.array;
            for (int i = 0; i < tc; i++) {
                Value* item = (i < (int)arr->length) ? val_spect(sarray_get(arr, (size_t)i)) : val_null();
                if (interp->spawn_depth > 0)
                    env_define(interp->current_env, stmt->as.destruct_assign.targets[i], item);
                else if (!env_set(interp->current_env, stmt->as.destruct_assign.targets[i], item))
                    env_define(interp->current_env, stmt->as.destruct_assign.targets[i], item);
                val_release(item);
            }
        } else {
            /* Single value -> assign to first target, null to rest */
            for (int i = 0; i < tc; i++) {
                Value* item = (i == 0) ? val_retain(val) : val_null();
                if (interp->spawn_depth > 0)
                    env_define(interp->current_env, stmt->as.destruct_assign.targets[i], item);
                else if (!env_set(interp->current_env, stmt->as.destruct_assign.targets[i], item))
                    env_define(interp->current_env, stmt->as.destruct_assign.targets[i], item);
                val_release(item);
            }
        }
        val_release(val);
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_LOOP_STMT: {
        while (1) {
            interp_exec_block(interp, &stmt->as.loop_stmt.body, NULL);
            if (interp->signal == SIG_BREAK) { interp->signal = SIG_NONE; break; }
            if (interp->signal == SIG_CONTINUE) { interp->signal = SIG_NONE; continue; }
            if (interp->signal != SIG_NONE) break;
        }
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_REPEAT_STMT: {
        Value* cnt = interp_eval(interp, stmt->as.repeat_stmt.count_expr);
        if (interp->signal == SIG_ERROR) return;
        int64_t n = (cnt->type == VAL_INT) ? cnt->as.integer :
                    (cnt->type == VAL_FLOAT) ? (int64_t)cnt->as.number : 0;
        val_release(cnt);
        for (int64_t i = 0; i < n; i++) {
            interp_exec_block(interp, &stmt->as.repeat_stmt.body, NULL);
            if (interp->signal == SIG_BREAK) { interp->signal = SIG_NONE; break; }
            if (interp->signal == SIG_CONTINUE) { interp->signal = SIG_NONE; continue; }
            if (interp->signal != SIG_NONE) break;
        }
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_THINK_STMT: {
        /* Isolated scope; collect emitted values */
        if (interp->think_emit) { val_release(interp->think_emit); interp->think_emit = NULL; }
        Env* outer = push_scope(interp);
        interp->spawn_depth++;
        for (int i = 0; i < stmt->as.think_stmt.body.count; i++) {
            interp_exec(interp, stmt->as.think_stmt.body.items[i]);
            if (interp->signal != SIG_NONE) break;
        }
        interp->spawn_depth--;
        pop_scope(interp, outer);
        /* Swallow control signals */
        if (interp->signal == SIG_RETURN || interp->signal == SIG_BREAK ||
            interp->signal == SIG_CONTINUE)
            interp->signal = SIG_NONE;
        /* Store result in __think_result__ if named */
        if (stmt->as.think_stmt.name[0] && interp->think_emit) {
            if (!env_set(interp->current_env, stmt->as.think_stmt.name, interp->think_emit))
                env_define(interp->current_env, stmt->as.think_stmt.name, interp->think_emit);
        }
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_EMIT_STMT: {
        Value* v = interp_eval(interp, stmt->as.emit_stmt.expr);
        if (interp->signal == SIG_ERROR) return;
        if (interp->think_emit) val_release(interp->think_emit);
        interp->think_emit = val_retain(v);
        val_release(v);
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_DRIFT_DEF: {
        Value* val = interp_eval(interp, stmt->as.drift_def.init_val);
        if (interp->signal == SIG_ERROR) return;
        const char* name = stmt->as.drift_def.name;
        if (!env_set(interp->current_env, name, val))
            env_define(interp->current_env, name, val);
        val_release(val);
        /* Register as drift variable */
        if (interp->drift_count < 64) {
            snprintf(interp->drift_names[interp->drift_count++], 64, "%.63s", name);
        }
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_WHEN_STMT: {
        /* Register the when node — don't execute yet */
        if (interp->when_count >= interp->when_cap) {
            interp->when_cap = interp->when_cap ? interp->when_cap * 2 : 8;
            interp->when_nodes = (ASTNode**)realloc(interp->when_nodes,
                (size_t)interp->when_cap * sizeof(ASTNode*));
            interp->when_fired = (int*)realloc(interp->when_fired,
                (size_t)interp->when_cap * sizeof(int));
        }
        interp->when_nodes[interp->when_count] = stmt;
        interp->when_fired[interp->when_count] = 0;
        interp->when_count++;
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_PIPELINE_DEF: {
        /* Build a VAL_LIST of step funcs, wrap in a VAL_MAP with __pipeline__ marker */
        Value* steps = val_list_new();
        for (int i = 0; i < stmt->as.pipeline_def.step_count; i++) {
            Value* fn = interp_eval(interp, stmt->as.pipeline_def.step_funcs[i]);
            if (interp->signal == SIG_ERROR) { val_release(steps); return; }
            val_list_append(steps, fn);
            val_release(fn);
        }
        Value* pipeline_map = val_map_new();
        Value* marker = val_str("pipeline");
        val_map_set(pipeline_map, "__pipeline__", marker);
        val_release(marker);
        val_map_set(pipeline_map, "__steps__", steps);
        val_release(steps);

        const char* pname = stmt->as.pipeline_def.name;
        if (pname[0]) {
            if (!env_set(interp->current_env, pname, pipeline_map))
                env_define(interp->current_env, pname, pipeline_map);
        }
        val_release(pipeline_map);
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_TEST_BLOCK: {
        if (!interp->test_mode) break; /* skip if not in test mode */
        printf("[TEST] %s ... ", stmt->as.test_block.desc);
        fflush(stdout);

        /* Execute body, catching expect failures */
        int old_pass = interp->tests_passed;
        int old_fail = interp->tests_failed;
        int block_fail = 0;

        Env* outer_te = push_scope(interp);
        for (int i = 0; i < stmt->as.test_block.body.count; i++) {
            interp_exec(interp, stmt->as.test_block.body.items[i]);
            if (interp->signal == SIG_ERROR) {
                printf("FAIL (%s)\n", interp->error_msg);
                interp->signal = SIG_NONE;
                interp->error_msg[0] = '\0';
                block_fail = 1;
                break;
            }
            if (interp->signal != SIG_NONE) interp->signal = SIG_NONE;
        }
        pop_scope(interp, outer_te);

        if (!block_fail) {
            /* Check if any failures happened inside */
            if (interp->tests_failed > old_fail) {
                /* already counted */
            } else {
                printf("PASS\n");
                interp->tests_passed++;
            }
        } else {
            interp->tests_failed++;
        }
        (void)old_pass;
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_EXPECT_STMT: {
        Value* v = interp_eval(interp, stmt->as.expect_stmt.expr);
        if (interp->signal == SIG_ERROR) return;
        int ok = val_truthy(v);
        val_release(v);
        if (!ok) {
            interp_error(interp, stmt->line, "expect failed");
        }
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_ENUM_DEF: {
        /* The enum namespace is a VAL_MAP: EnumName.VariantName -> value.
         * For zero-field variants the stored value is a map:
         *   {"__enum__": "EnumName", "__variant__": "VariantName"}
         * For variants with fields the stored value is a VAL_NATIVE
         * constructor function that builds such a map when called. */
        Value* ns_map = val_map_new();
        const char* ename = stmt->as.enum_def.name;
        /* Tag the namespace map so method-call dispatch can look up the enum name */
        {
            Value* ns_tag = val_str(ename);
            val_map_set(ns_map, "__enum_ns__", ns_tag);
            val_release(ns_tag);
        }
        for (int i = 0; i < stmt->as.enum_def.variant_count; i++) {
            const char* vname = stmt->as.enum_def.variants[i];
            int fc = stmt->as.enum_def.field_counts[i];
            if (fc == 0) {
                /* Plain variant: constant map */
                Value* vm = val_map_new();
                Value* en = val_str(ename);
                val_map_set(vm, "__enum__", en);
                val_release(en);
                Value* vn = val_str(vname);
                val_map_set(vm, "__variant__", vn);
                val_release(vn);
                val_map_set(ns_map, vname, vm);
                val_release(vm);
            } else {
                /* Payload variant: register context + native constructor */
                EnumVariantCtx* ctx = (EnumVariantCtx*)calloc(1, sizeof(EnumVariantCtx));
                snprintf(ctx->enum_name,    64, "%.63s", ename);
                snprintf(ctx->variant_name, 64, "%.63s", vname);
                ctx->field_count = fc;
                for (int fi = 0; fi < fc; fi++) {
                    snprintf(ctx->field_names[fi], 32, "%.31s",
                            stmt->as.enum_def.fields[i][fi]);
                    ctx->field_names[fi][31] = '\0';
                }
                /* Register in global list */
                EnumVariantEntry* entry = (EnumVariantEntry*)malloc(sizeof(EnumVariantEntry));
                snprintf(entry->key, sizeof(entry->key), "%s.%s", ename, vname);
                entry->ctx  = ctx;
                entry->next = g_enum_variant_list;
                g_enum_variant_list = entry;
                /* Store native constructor in namespace map */
                Value* ctor = val_native(enum_variant_constructor);
                val_map_set(ns_map, vname, ctor);
                val_release(ctor);
            }
        }
        env_define(interp->current_env, ename, ns_map);
        val_release(ns_map);
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_OBJECT_DEF: {
        /* Store the node in the object registry */
        if (interp->object_count < 32) {
            interp->object_defs[interp->object_count++] = stmt;
        }
        /* Register the object name as a sentinel map in globals */
        Value* sentinel = val_map_new();
        Value* marker   = val_str("__object__");
        val_map_set(sentinel, "__object__", marker);
        val_release(marker);
        env_define(interp->globals, stmt->as.object_def.name, sentinel);
        val_release(sentinel);
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_PREDICT_LOOP: {
        Value* dur_v  = interp_eval(interp, stmt->as.predict_loop.duration);
        if (interp->signal == SIG_ERROR) return;
        Value* step_v = interp_eval(interp, stmt->as.predict_loop.step_size);
        if (interp->signal == SIG_ERROR) { val_release(dur_v); return; }

        double dur = (dur_v->type == VAL_INT) ? (double)dur_v->as.integer : dur_v->as.number;
        double dt  = (step_v->type == VAL_INT) ? (double)step_v->as.integer : step_v->as.number;
        val_release(dur_v); val_release(step_v);

        if (dt <= 0.0) dt = 0.01;

        /* Create a child scope for the loop variables t and dt */
        Env* outer_pl = interp->current_env;
        Env* loop_env = env_new(outer_pl);
        interp->current_env = loop_env;

        /* Pre-define dt (constant) and t (updated each iteration) */
        Value* dt_val_pl = val_float(dt);
        Value* t_val_pl  = val_float(0.0);
        env_define(loop_env, "dt", dt_val_pl);
        env_define(loop_env, "t",  t_val_pl);
        val_release(dt_val_pl);
        val_release(t_val_pl);

        /* Use integer step count to avoid floating-point drift in loop condition */
        long long n_steps = (long long)(dur / dt);
        if (n_steps < 0) n_steps = 0;
        for (long long step_idx = 0; step_idx < n_steps; step_idx++) {
            double t = step_idx * dt;

            /* Update t in the loop scope */
            Value* tv = val_float(t);
            env_set(loop_env, "t", tv);
            val_release(tv);

            /* Execute body */
            for (int i = 0; i < stmt->as.predict_loop.body.count; i++) {
                interp_exec(interp, stmt->as.predict_loop.body.items[i]);
                if (interp->signal != SIG_NONE) break;
            }
            if (interp->signal == SIG_BREAK)    { interp->signal = SIG_NONE; break; }
            if (interp->signal == SIG_CONTINUE)   interp->signal = SIG_NONE;
            if (interp->signal != SIG_NONE) break; /* RETURN or ERROR */
        }

        interp->current_env = outer_pl;
        env_release(loop_env);
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_SHOW_STMT: {
        /* Expression-list form: show <expr> [, <expr>]* [as "label"] */
        if (stmt->as.show_stmt.exprs.count > 0) {
            if (stmt->as.show_stmt.label[0] != '\0') {
                printf("%s:", stmt->as.show_stmt.label);
            }
            for (int i = 0; i < stmt->as.show_stmt.exprs.count; i++) {
                Value* sv = interp_eval(interp, stmt->as.show_stmt.exprs.items[i]);
                if (interp->signal == SIG_ERROR) return;
                if (i > 0 || stmt->as.show_stmt.label[0] != '\0') printf(" ");
                char* ss = val_to_string(sv);
                printf("%s", ss);
                free(ss);
                val_release(sv);
            }
            printf("\n");
            break;
        }

        /* Legacy object-based form */
        const char* oname = stmt->as.show_stmt.object_name;
        const char* alias = stmt->as.show_stmt.alias[0] ? stmt->as.show_stmt.alias : oname;

        /* Find the object def */
        ASTNode* odef = NULL;
        for (int oi = 0; oi < interp->object_count; oi++) {
            if (strcmp(interp->object_defs[oi]->as.object_def.name, oname) == 0) {
                odef = interp->object_defs[oi];
                break;
            }
        }
        if (!odef) {
            interp_error(interp, stmt->line, "show: unknown object '%s'", oname);
            return;
        }

        int N = (interp->n_particles > 0) ? interp->n_particles : 50;
        int dim_count = odef->as.object_def.dim_count;

        if (dim_count == 0) {
            printf("[predict: %s] no dimensions defined\n", alias);
            break;
        }

        /* Evaluate duration and step */
        Value* dur_val  = odef->as.object_def.predict_duration
                        ? interp_eval(interp, odef->as.object_def.predict_duration)
                        : val_float(1.0);
        if (interp->signal == SIG_ERROR) return;
        Value* step_val = odef->as.object_def.predict_step
                        ? interp_eval(interp, odef->as.object_def.predict_step)
                        : val_float(0.1);
        if (interp->signal == SIG_ERROR) { val_release(dur_val); return; }

        double duration = (dur_val->type == VAL_FLOAT) ? dur_val->as.number
                        : (dur_val->type == VAL_INT)   ? (double)dur_val->as.integer : 1.0;
        double dt_val   = (step_val->type == VAL_FLOAT) ? step_val->as.number
                        : (step_val->type == VAL_INT)   ? (double)step_val->as.integer : 0.1;
        val_release(dur_val); val_release(step_val);

        if (dt_val <= 0.0) dt_val = 0.01;
        int n_steps = (int)(duration / dt_val);
        if (n_steps < 1) n_steps = 1;

        /* Allocate particle state: float particles[dim_count][N] */
        float** particles = (float**)calloc((size_t)dim_count, sizeof(float*));
        if (!particles) {
            interp_error(interp, stmt->line, "show: out of memory"); return;
        }
        for (int d = 0; d < dim_count; d++) {
            particles[d] = (float*)calloc((size_t)N, sizeof(float));
            if (!particles[d]) {
                for (int j = 0; j < d; j++) free(particles[j]);
                free(particles);
                interp_error(interp, stmt->line, "show: out of memory"); return;
            }
        }

        /* Initialize particles from init_expr */
        srand((unsigned int)stmt->line + 42);
        for (int d = 0; d < dim_count; d++) {
            Value* init_v = interp_eval(interp, odef->as.object_def.dims[d].init_expr);
            if (interp->signal == SIG_ERROR) {
                for (int j = 0; j < dim_count; j++) free(particles[j]);
                free(particles); return;
            }
            if (init_v->type == VAL_FLOAT || init_v->type == VAL_INT) {
                double base = (init_v->type == VAL_FLOAT) ? init_v->as.number
                            : (double)init_v->as.integer;
                for (int pi = 0; pi < N; pi++) {
                    /* tiny noise */
                    double noise = ((double)rand() / RAND_MAX - 0.5) * 0.002 * (base != 0.0 ? fabs(base) : 1.0);
                    particles[d][pi] = (float)(base + noise);
                }
            } else if (init_v->type == VAL_SPECT) {
                /* sample from wave distribution */
                Specton sp = init_v->as.spect;
                float weights[10];
                Specton sp_wave = spect_to_wave(sp);
                for (int i = 0; i < 10; i++) weights[i] = sp_wave.data.wave[i];
                for (int pi = 0; pi < N; pi++) {
                    /* weighted random pick */
                    double r = (double)rand() / RAND_MAX;
                    double cum = 0.0;
                    int chosen = 0;
                    for (int i = 0; i < 10; i++) {
                        cum += (double)weights[i];
                        if (r <= cum) { chosen = i; break; }
                        chosen = i;
                    }
                    particles[d][pi] = (float)chosen;
                }
            } else if (init_v->type == VAL_MAP) {
                /* discrete distribution: sample from label probabilities */
                /* For numeric simulation, just pick weighted index */
                Value* disc_key = val_map_get(init_v, "__discrete__");
                if (disc_key) {
                    /* use the numeric index approach: pick 0-N categories */
                    Value* keys = val_map_keys(init_v);
                    if (keys->type == VAL_LIST) {
                        int n_cats = keys->as.list->length - 1; /* exclude __discrete__ */
                        if (n_cats < 1) n_cats = 1;
                        for (int pi = 0; pi < N; pi++) {
                            particles[d][pi] = (float)(rand() % n_cats);
                        }
                    }
                    val_release(keys);
                } else {
                    for (int pi = 0; pi < N; pi++) particles[d][pi] = 0.0f;
                }
            } else {
                for (int pi = 0; pi < N; pi++) particles[d][pi] = 0.0f;
            }
            val_release(init_v);
        }

        printf("[predict] running %d particles x %d steps for '%s'...\n", N, n_steps, alias);
        fflush(stdout);

        /* Subsample for trajectory (every n_steps/10 or at least 1) */
        int traj_interval = n_steps / 10;
        if (traj_interval < 1) traj_interval = 1;

        /* Trajectory storage: up to 11 snapshots x dim_count means */
        int   traj_count = 0;
        float traj_t[12];
        float** traj_means = (float**)calloc(12, sizeof(float*));
        for (int ti = 0; ti < 12; ti++)
            traj_means[ti] = (float*)calloc((size_t)dim_count, sizeof(float));

        /* Run simulation */
        NodeList* pbody = &odef->as.object_def.predict_body;
        for (int step_i = 0; step_i < n_steps && interp->signal == SIG_NONE; step_i++) {
            for (int pi = 0; pi < N; pi++) {
                /* Create fresh child env for this particle */
                Env* p_env = env_new(interp->globals);
                /* Define dim variables */
                for (int d = 0; d < dim_count; d++) {
                    Value* dv = val_float((double)particles[d][pi]);
                    env_define(p_env, odef->as.object_def.dims[d].var_name, dv);
                    val_release(dv);
                }
                /* Define dt */
                Value* dt_v = val_float(dt_val);
                env_define(p_env, "dt", dt_v);
                val_release(dt_v);

                /* Execute predict body */
                Env* saved_pe = interp->current_env;
                interp->current_env = p_env;
                for (int si = 0; si < pbody->count && interp->signal == SIG_NONE; si++) {
                    interp_exec(interp, pbody->items[si]);
                }
                interp->current_env = saved_pe;

                if (interp->signal == SIG_ERROR) {
                    env_release(p_env);
                    break;
                }
                /* Swallow RETURN/BREAK/CONTINUE inside predict body */
                if (interp->signal == SIG_RETURN || interp->signal == SIG_BREAK ||
                    interp->signal == SIG_CONTINUE)
                    interp->signal = SIG_NONE;

                /* Read back dim values */
                for (int d = 0; d < dim_count; d++) {
                    Value* dv = env_get(p_env, odef->as.object_def.dims[d].var_name);
                    if (dv) {
                        double v = (dv->type == VAL_FLOAT) ? dv->as.number
                                 : (dv->type == VAL_INT)   ? (double)dv->as.integer
                                 : (double)particles[d][pi];
                        particles[d][pi] = (float)v;
                    }
                }
                env_release(p_env);
            }

            /* Collect trajectory snapshot */
            if ((step_i % traj_interval == 0 || step_i == n_steps - 1) && traj_count < 12) {
                traj_t[traj_count] = (float)((step_i + 1) * dt_val);
                for (int d = 0; d < dim_count; d++) {
                    double m = 0.0;
                    for (int pi = 0; pi < N; pi++) m += (double)particles[d][pi];
                    traj_means[traj_count][d] = (float)(m / N);
                }
                traj_count++;
            }
        }

        if (interp->signal == SIG_ERROR) {
            for (int d = 0; d < dim_count; d++) free(particles[d]);
            free(particles);
            for (int ti = 0; ti < 12; ti++) free(traj_means[ti]);
            free(traj_means);
            return;
        }

        /* Compute final statistics */
        printf("[predict: %s]\n", alias);
        printf("  %d particles x %d steps\n", N, n_steps);
        printf("  %-20s %8s %8s %8s %8s\n", "dimension", "mean", "std", "min", "max");
        for (int d = 0; d < dim_count; d++) {
            double mean = 0.0, std_v = 0.0, dmin = 1e30, dmax = -1e30;
            for (int pi = 0; pi < N; pi++) {
                double v = (double)particles[d][pi];
                mean += v;
                if (v < dmin) dmin = v;
                if (v > dmax) dmax = v;
            }
            mean /= N;
            for (int pi = 0; pi < N; pi++) {
                double diff = (double)particles[d][pi] - mean;
                std_v += diff * diff;
            }
            std_v = (N > 1) ? sqrt(std_v / (N - 1)) : 0.0;
            printf("  %-20s %8.3f %8.3f %8.3f %8.3f\n",
                   odef->as.object_def.dims[d].var_name,
                   mean, std_v, dmin, dmax);
        }

        /* Write JSON file */
        char json_path[256];
        snprintf(json_path, sizeof(json_path), "%s_predict.json", alias);
        FILE* jf = fopen(json_path, "w");
        if (jf) {
            fprintf(jf, "{\n");
            fprintf(jf, "  \"object\": \"%s\",\n", oname);
            fprintf(jf, "  \"n_particles\": %d,\n", N);
            fprintf(jf, "  \"n_steps\": %d,\n", n_steps);
            fprintf(jf, "  \"final\": {\n");
            for (int d = 0; d < dim_count; d++) {
                double mean = 0.0, std_v = 0.0, dmin = 1e30, dmax = -1e30;
                for (int pi = 0; pi < N; pi++) {
                    double v = (double)particles[d][pi];
                    mean += v;
                    if (v < dmin) dmin = v;
                    if (v > dmax) dmax = v;
                }
                mean /= N;
                for (int pi = 0; pi < N; pi++) {
                    double diff = (double)particles[d][pi] - mean;
                    std_v += diff * diff;
                }
                std_v = (N > 1) ? sqrt(std_v / (N - 1)) : 0.0;
                fprintf(jf, "    \"%s\": {\"mean\": %.6f, \"std\": %.6f, \"min\": %.6f, \"max\": %.6f}%s\n",
                        odef->as.object_def.dims[d].var_name, mean, std_v, dmin, dmax,
                        (d < dim_count - 1) ? "," : "");
            }
            fprintf(jf, "  },\n");
            fprintf(jf, "  \"trajectory\": [\n");
            for (int ti = 0; ti < traj_count; ti++) {
                fprintf(jf, "    {\"t\": %.4f", (double)traj_t[ti]);
                for (int d = 0; d < dim_count; d++) {
                    fprintf(jf, ", \"%s_mean\": %.4f",
                            odef->as.object_def.dims[d].var_name,
                            (double)traj_means[ti][d]);
                }
                fprintf(jf, "}%s\n", (ti < traj_count - 1) ? "," : "");
            }
            fprintf(jf, "  ]\n}\n");
            fclose(jf);
            printf("  [wrote %s]\n", json_path);
        }

        /* Cleanup */
        for (int d = 0; d < dim_count; d++) free(particles[d]);
        free(particles);
        for (int ti = 0; ti < 12; ti++) free(traj_means[ti]);
        free(traj_means);
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_ON_CHANGE: {
        /* Register watcher */
        const char* var_name = stmt->as.on_change.var_name;
        int idx = interp->on_change_count;
        if (idx < 32) {
            snprintf(interp->on_change_vars[idx], 64, "%.63s", var_name);
            interp->on_change_bodies[idx] = stmt;
            /* Store current value as prev_val */
            Value* cur_val = env_get(interp->current_env, var_name);
            interp->on_change_prev_vals[idx] = cur_val ? val_retain(cur_val) : val_null();
            interp->on_change_count++;
        }
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_OBSERVE_BLOCK: {
        /* 1. Walk current env chain, collapse all Wave Spectons.
         * We iterate the hash table buckets directly since env has no iterator API. */
        {
            Env* env_walk = interp->current_env;
            while (env_walk) {
                for (int bi = 0; bi < ENV_BUCKETS; bi++) {
                    EnvEntry* entry = env_walk->buckets[bi];
                    while (entry) {
                        Value* vv = entry->val;
                        if (vv && vv->type == VAL_SPECT && spect_is_wave(vv->as.spect)) {
                            uint8_t cval = spect_collapse(vv->as.spect);
                            Value* fixed_v = val_spect(spect_fixed(cval));
                            /* fixed_v has ref_count=1; transfer to entry */
                            val_release(entry->val);
                            entry->val = fixed_v; /* owns ref */
                        }
                        entry = entry->next;
                    }
                }
                env_walk = env_walk->parent;
            }
        }
        /* 2. Execute body in a new scope */
        {
            Env* outer = push_scope(interp);
            for (int i = 0; i < stmt->as.observe_block.body.count; i++) {
                interp_exec(interp, stmt->as.observe_block.body.items[i]);
                if (interp->signal != SIG_NONE) break;
            }
            pop_scope(interp, outer);
        }
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_WITH: {
        /* Evaluate context expression */
        Value* ctx = interp_eval(interp, stmt->as.with_stmt.expr);
        if (interp->signal == SIG_ERROR) return;

        /* Call __enter__ if present */
        Value* enter_val = val_null();
        if (ctx->type == VAL_STRUCT_INSTANCE) {
            Value* enter_fn = env_get(ctx->as.instance.methods, "__enter__");
            if (enter_fn && enter_fn->type == VAL_FUNC) {
                Value* ev = call_func(interp, enter_fn, &ctx, 1, stmt->line);
                if (interp->signal == SIG_ERROR) { val_release(enter_val); val_release(ctx); return; }
                if (ev) { val_release(enter_val); enter_val = ev; }
            }
        } else if (ctx->type == VAL_MAP) {
            Value* enter_fn = val_map_get(ctx, "__enter__");
            if (enter_fn && (enter_fn->type == VAL_FUNC || enter_fn->type == VAL_NATIVE)) {
                /* call as native or func */
                if (enter_fn->type == VAL_NATIVE) {
                    Value* ev = enter_fn->as.native(interp, &ctx, 1);
                    if (interp->signal == SIG_ERROR) { val_release(enter_val); val_release(ctx); return; }
                    if (ev) { val_release(enter_val); enter_val = ev; }
                } else {
                    Value* ev = call_func(interp, enter_fn, &ctx, 1, stmt->line);
                    if (interp->signal == SIG_ERROR) { val_release(enter_val); val_release(ctx); return; }
                    if (ev) { val_release(enter_val); enter_val = ev; }
                }
            }
        }

        /* Bind alias if specified */
        Env* outer = push_scope(interp);
        if (stmt->as.with_stmt.alias[0]) {
            env_define(interp->current_env, stmt->as.with_stmt.alias, enter_val);
        }
        val_release(enter_val);

        /* Execute body, capture any non-error signal */
        int had_error = 0;
        for (int i = 0; i < stmt->as.with_stmt.body.count; i++) {
            interp_exec(interp, stmt->as.with_stmt.body.items[i]);
            if (interp->signal != SIG_NONE) break;
        }
        if (interp->signal == SIG_ERROR) had_error = 1;
        int saved_signal = interp->signal;
        Value* saved_ret = interp->return_val;
        if (saved_ret) val_retain(saved_ret);  /* protect while we call __exit__ */
        interp->signal = SIG_NONE;
        interp->return_val = NULL;

        pop_scope(interp, outer);

        /* Call __exit__ always */
        if (ctx->type == VAL_STRUCT_INSTANCE) {
            Value* exit_fn = env_get(ctx->as.instance.methods, "__exit__");
            if (exit_fn && exit_fn->type == VAL_FUNC) {
                Value* er = call_func(interp, exit_fn, &ctx, 1, stmt->line);
                if (er) val_release(er);
                if (interp->signal == SIG_ERROR) { val_release(ctx); if (saved_ret) val_release(saved_ret); return; }
            }
        } else if (ctx->type == VAL_MAP) {
            Value* exit_fn = val_map_get(ctx, "__exit__");
            if (exit_fn && (exit_fn->type == VAL_FUNC || exit_fn->type == VAL_NATIVE)) {
                if (exit_fn->type == VAL_NATIVE) {
                    Value* er = exit_fn->as.native(interp, &ctx, 1);
                    if (er) val_release(er);
                } else {
                    Value* er = call_func(interp, exit_fn, &ctx, 1, stmt->line);
                    if (er) val_release(er);
                }
                if (interp->signal == SIG_ERROR) { val_release(ctx); if (saved_ret) val_release(saved_ret); return; }
            }
        }
        val_release(ctx);

        /* Restore signal if body had one (non-error) */
        if (!had_error && saved_signal != SIG_NONE) {
            interp->signal = saved_signal;
            interp->return_val = saved_ret;
        } else {
            if (saved_ret) val_release(saved_ret);
        }
        break;
    }

    /* ------------------------------------------------------------------ */
    default:
        /* Any expression node used as a statement (shouldn't happen after
         * well-formed parse, but handle gracefully). */
        {
            Value* v = interp_eval(interp, stmt);
            if (interp->signal == SIG_ERROR) {
                /* B.11 profiler — still record on error exit */
                if (interp->profile_mode && _prof_kind >= 0) {
                    clock_t _prof_t1 = clock();
                    long long _prof_us = (long long)(_prof_t1 - _prof_t0) * 1000000LL / CLOCKS_PER_SEC;
                    if (_prof_us < 0) _prof_us = 0;
                    interp->profile_total_us[_prof_kind]  += _prof_us;
                    interp->profile_call_count[_prof_kind] += 1;
                }
                return;
            }
            if (v) val_release(v);
        }
        break;
    }
    /* B.11 — profiler: record elapsed ticks for this stmt's NodeKind */
    if (interp->profile_mode && _prof_kind >= 0) {
        clock_t _prof_t1 = clock();
        long long _prof_us = (long long)(_prof_t1 - _prof_t0) * 1000000LL / CLOCKS_PER_SEC;
        if (_prof_us < 0) _prof_us = 0;
        interp->profile_total_us[_prof_kind]  += _prof_us;
        interp->profile_call_count[_prof_kind] += 1;
    }
}

/* =========================================================================
 * exec_func_def — define a user function in current_env
 * ====================================================================== */

static void exec_func_def(Interpreter* interp, ASTNode* node) {
    NodeList* params = &node->as.func_def.params;
    int nparams = params->count;

    char** param_names = (char**)calloc(nparams, sizeof(char*));
    if (nparams > 0 && !param_names) {
        interp_error(interp, node->line, "out of memory allocating param names");
        return;
    }
    for (int i = 0; i < nparams; i++) {
        ASTNode* p = params->items[i];
        param_names[i] = strdup(p->as.param.name);
    }

    Value* fn = val_func(
        node->as.func_def.name,
        param_names,
        nparams,
        node,                        /* body reference (borrowed) */
        interp->current_env,         /* closure */
        node->as.func_def.is_method
    );
    fn->as.func.is_async = node->as.func_def.is_async;

    /* val_func copies param_names strings, but param_names itself is ours */
    for (int i = 0; i < nparams; i++) free(param_names[i]);
    free(param_names);

    env_define(interp->current_env, node->as.func_def.name, fn);
    val_release(fn);
}

/* =========================================================================
 * exec_struct_def — register a constructor native for the struct type
 *
 * We implement the struct as a VAL_NATIVE that, when called, allocates a
 * VAL_STRUCT_INSTANCE and initialises all declared fields to null (or their
 * default values if provided).  Methods are stored in the instance's
 * `methods` env so method-call dispatch can find them.
 * ====================================================================== */

/* Heap-allocated context passed to the native constructor closure */
typedef struct {
    char   type_name[64];
    char   parent_name[64];   /* "" if no parent (for isinstance chain walks) */
    char** field_names;
    int    field_count;
    /* Pointers to ND_FIELD_DEF default_val nodes (may be NULL).
     * These are borrowed from the AST which outlives the interpreter. */
    ASTNode** field_defaults;
    /* Method ND_FUNC_DEF nodes */
    ASTNode** method_nodes;
    int       method_count;
} StructCtx;

/* We store struct contexts in a global name-keyed table.
 * Each struct type name maps to its StructCtx.
 * The constructor native uses a thread-local (global) "active_ctx" pointer
 * that is set immediately before the native call dispatch, allowing multiple
 * struct types to share the same C function pointer. */

typedef struct StructCtxEntry {
    char                   type_name[64]; /* key = struct type name */
    StructCtx*             ctx;
    struct StructCtxEntry* next;
} StructCtxEntry;

static StructCtxEntry* g_struct_ctx_list = NULL;
/* Set by exec_struct_def before registering the native; read by struct_constructor */
static StructCtx*      g_active_ctor_ctx = NULL;

/* C.7: Free process-global struct and enum constructor context caches.
 * These are singly-linked lists allocated when struct/enum definitions are
 * encountered.  They are process-global (not per-interpreter) because the
 * native constructor functions share a g_active_ctor_ctx pointer.
 * Call this ONCE at process exit, after all interpreters are freed.
 *
 * NOTE: Do NOT call between REPL commands or while multiple interpreters
 * are live — the lists must outlive any live VAL_NATIVE constructor value. */
void interp_free_global_caches(void) {
    /* Free enum variant context list */
    EnumVariantEntry* ev = g_enum_variant_list;
    while (ev) {
        EnumVariantEntry* next_ev = ev->next;
        free(ev->ctx);   /* EnumVariantCtx has no heap sub-members */
        free(ev);
        ev = next_ev;
    }
    g_enum_variant_list = NULL;
    g_active_enum_ctx   = NULL;

    /* Free struct context list */
    StructCtxEntry* se = g_struct_ctx_list;
    while (se) {
        StructCtxEntry* next_se = se->next;
        StructCtx* ctx = se->ctx;
        if (ctx) {
            for (int i = 0; i < ctx->field_count; i++)
                free(ctx->field_names[i]);
            free(ctx->field_names);
            free(ctx->field_defaults); /* borrowed AST pointers — do NOT node_free */
            free(ctx->method_nodes);   /* borrowed AST pointers — do NOT node_free */
            free(ctx);
        }
        free(se);
        se = next_se;
    }
    g_struct_ctx_list = NULL;
    g_active_ctor_ctx = NULL;
}

static StructCtx* struct_ctx_by_name(const char* name) {
    for (StructCtxEntry* e = g_struct_ctx_list; e; e = e->next)
        if (strcmp(e->type_name, name) == 0) return e->ctx;
    return NULL;
}

/* Walk the struct inheritance chain: is `type_name` the same as, or a
 * descendant of, `target`?  Used by the isinstance() builtin. */
int spectra_struct_is_a(const char* type_name, const char* target) {
    const char* cur = type_name;
    int guard = 0;
    while (cur && cur[0] && guard++ < 64) {
        if (strcmp(cur, target) == 0) return 1;
        StructCtx* ctx = struct_ctx_by_name(cur);
        if (!ctx || ctx->parent_name[0] == '\0') break;
        cur = ctx->parent_name;
    }
    return 0;
}

/* Forward declare the generic constructor function signature */
static Value* struct_constructor(Interpreter* interp, Value** args, int argc);

/* The native constructor for enum variants with payload fields. */
static Value* enum_variant_constructor(Interpreter* interp, Value** args, int argc) {
    EnumVariantCtx* ctx = g_active_enum_ctx;
    if (!ctx) {
        interp_error(interp, 0, "internal: enum variant context not found");
        return NULL;
    }
    if (argc != ctx->field_count) {
        interp_error(interp, 0, "enum variant '%s.%s' expects %d argument(s), got %d",
                     ctx->enum_name, ctx->variant_name, ctx->field_count, argc);
        return NULL;
    }
    Value* map = val_map_new();
    /* Store __enum__ and __variant__ tags */
    Value* en = val_str(ctx->enum_name);
    val_map_set(map, "__enum__", en);
    val_release(en);
    Value* vn = val_str(ctx->variant_name);
    val_map_set(map, "__variant__", vn);
    val_release(vn);
    /* Store each field */
    for (int i = 0; i < ctx->field_count; i++) {
        val_map_set(map, ctx->field_names[i], args[i]);
    }
    return map;
}

static void exec_struct_def(Interpreter* interp, ASTNode* node) {
    NodeList* fields  = &node->as.struct_def.fields;
    NodeList* methods = &node->as.struct_def.methods;

    StructCtx* ctx = (StructCtx*)calloc(1, sizeof(StructCtx));
    if (!ctx) { interp_error(interp, node->line, "out of memory"); return; }

    snprintf(ctx->type_name, 64, "%.63s", node->as.struct_def.name);
    snprintf(ctx->parent_name, 64, "%.63s", node->as.struct_def.parent_name);

    /* Inheritance: `struct Child(Parent):` merges Parent's fields and methods
     * first, then the child overrides by name. Single inheritance, flattened
     * at definition time (the parent's StructCtx is already registered). */
    StructCtx* parent = NULL;
    if (node->as.struct_def.parent_name[0]) {
        parent = struct_ctx_by_name(node->as.struct_def.parent_name);
        if (!parent) {
            interp_error(interp, node->line,
                "struct '%s': unknown parent struct '%s'",
                ctx->type_name, node->as.struct_def.parent_name);
            free(ctx); return;
        }
    }
    int pfc = parent ? parent->field_count  : 0;
    int pmc = parent ? parent->method_count : 0;
    int fcap = pfc + fields->count;
    int mcap = pmc + methods->count;

    /* ---- merged fields (parent first, child overrides by name) ---- */
    if (fcap > 0) {
        ctx->field_names    = (char**)calloc((size_t)fcap, sizeof(char*));
        ctx->field_defaults = (ASTNode**)calloc((size_t)fcap, sizeof(ASTNode*));
        if (!ctx->field_names || !ctx->field_defaults) {
            interp_error(interp, node->line, "out of memory"); free(ctx); return;
        }
    }
    int fc = 0;
    for (int i = 0; i < pfc; i++) {
        ctx->field_names[fc]    = strdup(parent->field_names[i]);
        ctx->field_defaults[fc] = parent->field_defaults[i];
        fc++;
    }
    for (int i = 0; i < fields->count; i++) {
        ASTNode* f = fields->items[i];
        const char* fn = f->as.field_def.name;
        int found = -1;
        for (int j = 0; j < fc; j++)
            if (strcmp(ctx->field_names[j], fn) == 0) { found = j; break; }
        if (found >= 0) {
            ctx->field_defaults[found] = f->as.field_def.default_val;  /* override */
        } else {
            ctx->field_names[fc]    = strdup(fn);
            ctx->field_defaults[fc] = f->as.field_def.default_val;
            fc++;
        }
    }
    ctx->field_count = fc;

    /* ---- merged methods (parent first, child overrides by name) ---- */
    if (mcap > 0) {
        ctx->method_nodes = (ASTNode**)calloc((size_t)mcap, sizeof(ASTNode*));
        if (!ctx->method_nodes) {
            interp_error(interp, node->line, "out of memory"); free(ctx); return;
        }
    }
    int mc = 0;
    for (int i = 0; i < pmc; i++)
        ctx->method_nodes[mc++] = parent->method_nodes[i];
    for (int i = 0; i < methods->count; i++) {
        ASTNode* m = methods->items[i];
        const char* mn = m->as.func_def.name;
        int found = -1;
        for (int j = 0; j < mc; j++)
            if (strcmp(ctx->method_nodes[j]->as.func_def.name, mn) == 0) { found = j; break; }
        if (found >= 0) ctx->method_nodes[found] = m;  /* override */
        else ctx->method_nodes[mc++] = m;
    }
    ctx->method_count = mc;

    /* Register in global name-keyed table */
    StructCtxEntry* entry = (StructCtxEntry*)malloc(sizeof(StructCtxEntry));
    if (!entry) { interp_error(interp, node->line, "out of memory"); free(ctx); return; }
    snprintf(entry->type_name, 64, "%.63s", ctx->type_name);
    entry->ctx  = ctx;
    entry->next = g_struct_ctx_list;
    g_struct_ctx_list = entry;

    /* Store a hidden binding "__struct_ctx_<Name>" in the environment so the
     * constructor call can retrieve the correct StructCtx without relying on
     * a single shared global that would be clobbered by multiple struct defs.
     * We encode the pointer as a VAL_NULL placeholder — the real retrieval
     * uses the env binding name to look up the ctx from the name-keyed table. */

    /* Actually: store the struct name itself as a VAL_STR under the mangled key.
     * The native constructor reads this from the env to look up its ctx. */
    char mangle[80];
    snprintf(mangle, sizeof(mangle), "__sctx_%s", ctx->type_name);
    Value* name_val = val_str(ctx->type_name);
    env_define(interp->current_env, mangle, name_val);
    val_release(name_val);

    Value* ctor = val_native(struct_constructor);
    env_define(interp->current_env, node->as.struct_def.name, ctor);
    val_release(ctor);
}

/* The native constructor — called when user writes  Foo(a, b, ...)
 *
 * Finding the right StructCtx: at call time the interpreter's current_env
 * is the call-site scope.  We resolve the callee name from the call node,
 * but NativeFn receives no such info.  Instead we walk current_env looking
 * for a "__sctx_<Name>" binding whose value matches, or use the fact that
 * the callee Value* was looked up by name — the name IS known to env_get.
 *
 * Simplest robust approach: we set g_active_ctor_ctx just before calling
 * any VAL_NATIVE that is struct_constructor, inside eval_call. */
static Value* struct_constructor(Interpreter* interp, Value** args, int argc) {
    StructCtx* ctx = g_active_ctor_ctx;
    if (!ctx) {
        interp_error(interp, 0, "internal: struct context not found");
        return NULL;
    }

    /* Build the instance value */
    char**  fnames = (char**)calloc(ctx->field_count, sizeof(char*));
    Value** fvals  = (Value**)calloc(ctx->field_count, sizeof(Value*));
    if (ctx->field_count > 0 && (!fnames || !fvals)) {
        interp_error(interp, 0, "out of memory creating struct instance");
        free(fnames); free(fvals);
        return NULL;
    }
    for (int i = 0; i < ctx->field_count; i++) {
        fnames[i] = strdup(ctx->field_names[i]);
        if (i < argc) {
            fvals[i] = val_retain(args[i]);
        } else if (ctx->field_defaults[i]) {
            fvals[i] = interp_eval(interp, ctx->field_defaults[i]);
            if (interp->signal == SIG_ERROR) {
                for (int j = 0; j < i; j++) { free(fnames[j]); val_release(fvals[j]); }
                free(fnames); free(fvals);
                return NULL;
            }
            /* interp_eval returned ref_count=1; instance owns this reference. */
        } else {
            fvals[i] = val_null();
        }
    }

    /* Build method env */
    Env* menv = env_new(NULL);
    for (int i = 0; i < ctx->method_count; i++) {
        ASTNode* mnode = ctx->method_nodes[i];
        NodeList* mparams = &mnode->as.func_def.params;
        int npm = mparams->count;

        /* Determine if method already has an explicit 'self' as first param.
         * If not, prepend it so that self is bound when the method is called
         * (eval_method_call always passes obj as args[0]). */
        int has_self = (npm > 0 &&
                        strcmp(mparams->items[0]->as.param.name, "self") == 0);
        int total_params = has_self ? npm : npm + 1;
        char** pnames = (char**)calloc((size_t)total_params, sizeof(char*));
        if (!pnames) {
            interp_error(interp, 0, "out of memory"); env_release(menv); return NULL;
        }
        if (!has_self) {
            pnames[0] = strdup("self");
            for (int j = 0; j < npm; j++)
                pnames[j + 1] = strdup(mparams->items[j]->as.param.name);
        } else {
            for (int j = 0; j < npm; j++)
                pnames[j] = strdup(mparams->items[j]->as.param.name);
        }
        Value* mfn = val_func(mnode->as.func_def.name, pnames, total_params,
                              mnode, interp->current_env, 1);
        for (int j = 0; j < total_params; j++) free(pnames[j]);
        free(pnames);
        env_define(menv, mnode->as.func_def.name, mfn);
        val_release(mfn);
    }

    /* Allocate the Value */
    Value* inst = (Value*)calloc(1, sizeof(Value));
    if (!inst) { interp_error(interp, 0, "out of memory"); env_release(menv); return NULL; }
    inst->type      = VAL_STRUCT_INSTANCE;
    inst->ref_count = 1;
    snprintf(inst->as.instance.type_name, 64, "%.63s", ctx->type_name);
    inst->as.instance.field_names  = fnames;
    inst->as.instance.fields       = fvals;
    inst->as.instance.field_count  = ctx->field_count;
    inst->as.instance.methods      = menv; /* retained inside instance; released by val_release */

    /* Fix up field values: each fvals[i] is already ref_count=1 from
     * val_null / val_retain / interp_eval.  The instance *owns* them —
     * no extra retain needed. */

    return inst;
}

/* =========================================================================
 * exec_assign
 * ====================================================================== */

static void exec_assign(Interpreter* interp, ASTNode* node) {
    Value* val = interp_eval(interp, node->as.assign.value);
    if (interp->signal == SIG_ERROR) return;

    /* Type-annotation coercion: x : spect = n  /  x : int = 3.9 etc. */
    if (node->as.assign.has_type) {
        const char* tname = node->as.assign.type_annot.name;
        if (strcmp(tname, "spect") == 0 && val->type != VAL_SPECT) {
            int64_t iv = (val->type == VAL_INT)   ? val->as.integer :
                         (val->type == VAL_FLOAT)  ? (int64_t)val->as.number : 0;
            uint8_t digit = (uint8_t)(((int)(iv % 10) + 10) % 10);
            Value* coerced = val_spect(spect_fixed(digit));
            val_release(val);
            val = coerced;
        } else if (strcmp(tname, "int") == 0 && val->type == VAL_FLOAT) {
            Value* coerced = val_int((int64_t)val->as.number);
            val_release(val);
            val = coerced;
        } else if (strcmp(tname, "float") == 0 && val->type == VAL_INT) {
            Value* coerced = val_float((double)val->as.integer);
            val_release(val);
            val = coerced;
        }
        /* Other type annotations are currently informational only */
    }

    ASTNode* target = node->as.assign.target;

    if (target->kind == ND_IDENT) {
        const char* name = target->as.ident.name;
        if (interp->spawn_depth > 0) {
            /* Inside a spawn block: always bind in local scope so outer
             * variables are never mutated by the spawn body. */
            env_define(interp->current_env, name, val);
        } else {
            /* Normal: walk up the parent chain first; define here if new. */
            if (!env_set(interp->current_env, name, val)) {
                env_define(interp->current_env, name, val);
            }
        }

        /* Check on_change watchers */
        for (int oci = 0; oci < interp->on_change_count; oci++) {
            if (strcmp(interp->on_change_vars[oci], name) == 0) {
                Value* new_val = env_get(interp->current_env, name);
                Value* prev    = interp->on_change_prev_vals[oci];
                if (!val_equal(prev, new_val)) {
                    /* Fire handler in new scope with __changed_var__ and __new_val__ */
                    Env* oc_env = env_new(interp->current_env);
                    env_define(oc_env, "__changed_var__", val_str(name));
                    env_define(oc_env, "__new_val__", new_val ? val_retain(new_val) : val_null());
                    interp_exec_block(interp,
                        &interp->on_change_bodies[oci]->as.on_change.body,
                        oc_env);
                    env_release(oc_env);
                    /* Update prev val */
                    if (prev) val_release(prev);
                    interp->on_change_prev_vals[oci] = new_val ? val_retain(new_val) : val_null();
                    if (interp->signal == SIG_ERROR) { val_release(val); return; }
                }
                break;
            }
        }

        val_release(val);

    } else if (target->kind == ND_INDEX) {
        /* array[i] = val  or  matrix[r,c] = val */
        Value* obj = interp_eval(interp, target->as.index_expr.obj);
        if (interp->signal == SIG_ERROR) { val_release(val); return; }

        if (obj->type == VAL_ARRAY) {
            Value* idx = interp_eval(interp, target->as.index_expr.index);
            if (interp->signal == SIG_ERROR) { val_release(val); val_release(obj); return; }
            if (idx->type != VAL_INT) {
                interp_error(interp, target->line, "array index must be INT");
                val_release(idx); val_release(obj); val_release(val);
                return;
            }
            int64_t i = idx->as.integer;
            val_release(idx);
            if (val->type != VAL_SPECT) {
                interp_error(interp, target->line, "array element must be Specton");
                val_release(obj); val_release(val);
                return;
            }
            sarray_set(obj->as.array, (size_t)i, val->as.spect);

        } else if (obj->type == VAL_MATRIX) {
            /* index: VAL_ARRAY [r,c], VAL_LIST [r,c], or VAL_INT row */
            Value* idx = interp_eval(interp, target->as.index_expr.index);
            if (interp->signal == SIG_ERROR) { val_release(val); val_release(obj); return; }
            size_t r = 0, c = 0;
            int two_d = 0;
            if (idx->type == VAL_ARRAY && idx->as.array->length >= 2) {
                r = (size_t)spect_collapse(sarray_get(idx->as.array, 0));
                c = (size_t)spect_collapse(sarray_get(idx->as.array, 1));
                two_d = 1;
            } else if (idx->type == VAL_LIST && idx->as.list->length >= 2) {
                SpectList* sl = idx->as.list;
                r = (sl->items[0]->type == VAL_INT) ? (size_t)sl->items[0]->as.integer
                    : (size_t)spect_collapse(sl->items[0]->as.spect);
                c = (sl->items[1]->type == VAL_INT) ? (size_t)sl->items[1]->as.integer
                    : (size_t)spect_collapse(sl->items[1]->as.spect);
                two_d = 1;
            } else {
                interp_error(interp, target->line,
                    "matrix assignment index must be [row, col]");
                val_release(idx); val_release(obj); val_release(val);
                return;
            }
            (void)two_d;
            val_release(idx);
            if (val->type != VAL_SPECT) {
                interp_error(interp, target->line, "matrix element must be Specton");
                val_release(obj); val_release(val);
                return;
            }
            smat_set(obj->as.matrix, r, c, val->as.spect);

        } else if (obj->type == VAL_LIST) {
            /* list[i] = value — supports negative indexing. */
            Value* idx = interp_eval(interp, target->as.index_expr.index);
            if (interp->signal == SIG_ERROR) { val_release(val); val_release(obj); return; }
            if (idx->type != VAL_INT) {
                interp_error(interp, target->line, "list index must be INT");
                val_release(idx); val_release(obj); val_release(val);
                return;
            }
            int64_t i = idx->as.integer;
            val_release(idx);
            SpectList* lst = obj->as.list;
            if (i < 0) i += (int64_t)lst->length;
            if (i < 0 || i >= (int64_t)lst->length) {
                interp_error(interp, target->line,
                    "list index %lld out of range", (long long)i);
                val_release(obj); val_release(val);
                return;
            }
            val_list_set(obj, (int)i, val);

        } else if (obj->type == VAL_MAP) {
            /* map[key] = value */
            Value* idx = interp_eval(interp, target->as.index_expr.index);
            if (interp->signal == SIG_ERROR) { val_release(val); val_release(obj); return; }
            const char* k = NULL;
            char keybuf[64];
            if (idx->type == VAL_STR) {
                k = idx->as.string;
            } else if (idx->type == VAL_INT) {
                snprintf(keybuf, sizeof(keybuf), "%lld", (long long)idx->as.integer);
                k = keybuf;
            }
            if (!k) {
                interp_error(interp, target->line, "map key must be string or integer");
                val_release(idx); val_release(obj); val_release(val); return;
            }
            val_map_set(obj, k, val);
            val_release(idx);

        } else {
            interp_error(interp, target->line,
                "indexed assignment requires Array, Matrix, List, or Map, got %s",
                val_type_name(obj->type));
        }
        val_release(obj);
        val_release(val);

    } else if (target->kind == ND_ATTRIBUTE) {
        Value* obj = interp_eval(interp, target->as.attribute.obj);
        if (interp->signal == SIG_ERROR) { val_release(val); return; }
        if (obj->type != VAL_STRUCT_INSTANCE) {
            interp_error(interp, target->line,
                "attribute assignment on non-instance type %s",
                val_type_name(obj->type));
            val_release(obj); val_release(val);
            return;
        }
        const char* attr = target->as.attribute.attr;
        int found = 0;
        for (int i = 0; i < obj->as.instance.field_count; i++) {
            if (strcmp(obj->as.instance.field_names[i], attr) == 0) {
                val_release(obj->as.instance.fields[i]);
                obj->as.instance.fields[i] = val_retain(val);
                found = 1;
                break;
            }
        }
        if (!found) {
            interp_error(interp, target->line,
                "struct '%s' has no field '%s'",
                obj->as.instance.type_name, attr);
        }
        val_release(obj);
        val_release(val);

    } else {
        interp_error(interp, node->line, "invalid assignment target");
        val_release(val);
    }
}

/* =========================================================================
 * exec_aug_assign  (+=, -=, *=)
 * ====================================================================== */

static void exec_aug_assign(Interpreter* interp, ASTNode* node) {
    ASTNode* target = node->as.aug_assign.target;

    /* Only ND_IDENT supported for aug_assign in current spec */
    if (target->kind != ND_IDENT) {
        interp_error(interp, node->line,
            "augmented assignment only supported for simple identifiers");
        return;
    }
    const char* name = target->as.ident.name;
    Value* cur = env_get(interp->current_env, name);
    if (!cur) {
        interp_error(interp, node->line,
            "undefined variable '%s' in augmented assignment", name);
        return;
    }

    Value* rhs = interp_eval(interp, node->as.aug_assign.value);
    if (interp->signal == SIG_ERROR) return;

    const char* op = node->as.aug_assign.op;
    Value* result = NULL;

    if (strcmp(op, "+=") == 0) {
        if (cur->type == VAL_SPECT && rhs->type == VAL_SPECT)
            result = val_spect(spect_add(cur->as.spect, rhs->as.spect));
        else if (is_intish(cur) && is_intish(rhs)) {
            int e; result = intish_arith("+", cur, rhs, &e);
        }
        else if (cur->type == VAL_FLOAT || rhs->type == VAL_FLOAT) {
            double a = (cur->type == VAL_FLOAT)  ? cur->as.number :
                       (cur->type == VAL_INT)    ? (double)cur->as.integer :
                       (cur->type == VAL_BIGINT) ? bigint_to_double(cur->as.bignum) :
                       (double)spect_collapse(cur->as.spect);
            double b = (rhs->type == VAL_FLOAT)  ? rhs->as.number :
                       (rhs->type == VAL_INT)    ? (double)rhs->as.integer :
                       (rhs->type == VAL_BIGINT) ? bigint_to_double(rhs->as.bignum) :
                       (double)spect_collapse(rhs->as.spect);
            result = val_float(a + b);
        } else if (cur->type == VAL_STR && rhs->type == VAL_STR) {
            size_t la = strlen(cur->as.string), lb = strlen(rhs->as.string);
            char* s = (char*)malloc(la + lb + 1);
            memcpy(s, cur->as.string, la);
            memcpy(s + la, rhs->as.string, lb);
            s[la + lb] = '\0';
            result = val_str_own(s);
        } else {
            interp_error(interp, node->line, "+= type mismatch");
        }
    } else if (strcmp(op, "-=") == 0) {
        if (cur->type == VAL_SPECT && rhs->type == VAL_SPECT)
            result = val_spect(spect_sub(cur->as.spect, rhs->as.spect));
        else if (is_intish(cur) && is_intish(rhs)) {
            int e; result = intish_arith("-", cur, rhs, &e);
        }
        else if (cur->type == VAL_FLOAT || rhs->type == VAL_FLOAT) {
            double a = (cur->type == VAL_FLOAT)  ? cur->as.number :
                       (cur->type == VAL_INT)    ? (double)cur->as.integer :
                       (cur->type == VAL_BIGINT) ? bigint_to_double(cur->as.bignum) :
                       (double)spect_collapse(cur->as.spect);
            double b = (rhs->type == VAL_FLOAT)  ? rhs->as.number :
                       (rhs->type == VAL_INT)    ? (double)rhs->as.integer :
                       (rhs->type == VAL_BIGINT) ? bigint_to_double(rhs->as.bignum) :
                       (double)spect_collapse(rhs->as.spect);
            result = val_float(a - b);
        } else {
            interp_error(interp, node->line, "-= type mismatch");
        }
    } else if (strcmp(op, "*=") == 0) {
        if (cur->type == VAL_SPECT && rhs->type == VAL_SPECT)
            result = val_spect(spect_mul(cur->as.spect, rhs->as.spect));
        else if (is_intish(cur) && is_intish(rhs)) {
            int e; result = intish_arith("*", cur, rhs, &e);
        }
        else if (cur->type == VAL_FLOAT || rhs->type == VAL_FLOAT) {
            double a = (cur->type == VAL_FLOAT)  ? cur->as.number :
                       (cur->type == VAL_INT)    ? (double)cur->as.integer :
                       (cur->type == VAL_BIGINT) ? bigint_to_double(cur->as.bignum) :
                       (double)spect_collapse(cur->as.spect);
            double b = (rhs->type == VAL_FLOAT)  ? rhs->as.number :
                       (rhs->type == VAL_INT)    ? (double)rhs->as.integer :
                       (rhs->type == VAL_BIGINT) ? bigint_to_double(rhs->as.bignum) :
                       (double)spect_collapse(rhs->as.spect);
            result = val_float(a * b);
        } else {
            interp_error(interp, node->line, "*= type mismatch");
        }
    } else {
        interp_error(interp, node->line, "unknown aug_assign op '%s'", op);
    }

    val_release(rhs);
    if (interp->signal == SIG_ERROR) return;

    if (result) {
        if (interp->spawn_depth > 0) {
            /* In spawn: bind result locally — do not write back to outer scope */
            env_define(interp->current_env, name, result);
        } else {
            env_set(interp->current_env, name, result);
        }
        val_release(result);
    }
}

/* =========================================================================
 * exec_for
 * ====================================================================== */

static void exec_for(Interpreter* interp, ASTNode* node) {
    const char* tgt = node->as.for_stmt.target;
    ASTNode*    it  = node->as.for_stmt.iterable;

    /* `async for x in channel:` — block-consume a thread channel until it is
     * closed and drained. Each received value is bound to `x` for the body. */
    if (node->as.for_stmt.is_async) {
        extern int    spectra_channel_done(Value* ch);
        extern Value* spectra_channel_recv(Value* ch);
        Value* chv = interp_eval(interp, it);
        if (interp->signal == SIG_ERROR) return;
        while (!spectra_channel_done(chv)) {
            Value* item = spectra_channel_recv(chv);   /* owns ref */
            Env* outer = push_scope(interp);
            env_define(interp->current_env, tgt, item);
            val_release(item);
            for (int si = 0; si < node->as.for_stmt.body.count; si++) {
                interp_exec(interp, node->as.for_stmt.body.items[si]);
                if (interp->signal != SIG_NONE) break;
            }
            pop_scope(interp, outer);
            if (interp->signal == SIG_BREAK)    { interp->signal = SIG_NONE; break; }
            if (interp->signal == SIG_CONTINUE) { interp->signal = SIG_NONE; continue; }
            if (interp->signal != SIG_NONE)     break;   /* return/error propagates */
        }
        val_release(chv);
        return;
    }

    /* Special-case: ND_RANGE_EXPR iterable — range(n) or range(a,b) or range(a,b,step) */
    if (it->kind == ND_RANGE_EXPR) {
        int64_t start = 0, stop = 0, step = 1;

        if (it->as.range_expr.start) {
            Value* sv = interp_eval(interp, it->as.range_expr.start);
            if (interp->signal == SIG_ERROR) return;
            start = (sv->type == VAL_INT) ? sv->as.integer
                  : (sv->type == VAL_FLOAT) ? (int64_t)sv->as.number
                  : (int64_t)spect_collapse(sv->as.spect);
            val_release(sv);
        }
        {
            Value* sv = interp_eval(interp, it->as.range_expr.stop);
            if (interp->signal == SIG_ERROR) return;
            stop = (sv->type == VAL_INT) ? sv->as.integer
                 : (sv->type == VAL_FLOAT) ? (int64_t)sv->as.number
                 : (int64_t)spect_collapse(sv->as.spect);
            val_release(sv);
        }
        if (it->as.range_expr.step) {
            Value* sv = interp_eval(interp, it->as.range_expr.step);
            if (interp->signal == SIG_ERROR) return;
            step = (sv->type == VAL_INT) ? sv->as.integer
                 : (sv->type == VAL_FLOAT) ? (int64_t)sv->as.number
                 : (int64_t)spect_collapse(sv->as.spect);
            val_release(sv);
            if (step == 0) {
                interp_error(interp, node->line, "for range step cannot be zero");
                return;
            }
        }

        if (step > 0) {
            for (int64_t i = start; i < stop; i += step) {
                Env* outer = push_scope(interp);
                Value* iv = val_int(i);
                env_define(interp->current_env, tgt, iv);
                val_release(iv);

                for (int si = 0; si < node->as.for_stmt.body.count; si++) {
                    interp_exec(interp, node->as.for_stmt.body.items[si]);
                    if (interp->signal != SIG_NONE) break;
                }
                pop_scope(interp, outer);

                if (interp->signal == SIG_BREAK) { interp->signal = SIG_NONE; return; }
                if (interp->signal == SIG_CONTINUE) { interp->signal = SIG_NONE; continue; }
                if (interp->signal != SIG_NONE) return;
            }
        } else {
            for (int64_t i = start; i > stop; i += step) {
                Env* outer = push_scope(interp);
                Value* iv = val_int(i);
                env_define(interp->current_env, tgt, iv);
                val_release(iv);

                for (int si = 0; si < node->as.for_stmt.body.count; si++) {
                    interp_exec(interp, node->as.for_stmt.body.items[si]);
                    if (interp->signal != SIG_NONE) break;
                }
                pop_scope(interp, outer);

                if (interp->signal == SIG_BREAK) { interp->signal = SIG_NONE; return; }
                if (interp->signal == SIG_CONTINUE) { interp->signal = SIG_NONE; continue; }
                if (interp->signal != SIG_NONE) return;
            }
        }
        return;
    }

    /* ND_CALL with callee ND_IDENT "range" — also common form */
    if (it->kind == ND_CALL && it->as.call.callee->kind == ND_IDENT &&
        strcmp(it->as.call.callee->as.ident.name, "range") == 0)
    {
        NodeList* rargs = &it->as.call.args;
        int64_t start = 0, stop = 0, step = 1;

        if (rargs->count == 1) {
            Value* sv = interp_eval(interp, rargs->items[0]);
            if (interp->signal == SIG_ERROR) return;
            stop = (sv->type == VAL_INT) ? sv->as.integer
                 : (sv->type == VAL_FLOAT) ? (int64_t)sv->as.number
                 : (int64_t)spect_collapse(sv->as.spect);
            val_release(sv);
        } else if (rargs->count >= 2) {
            Value* sv = interp_eval(interp, rargs->items[0]);
            if (interp->signal == SIG_ERROR) return;
            start = (sv->type == VAL_INT) ? sv->as.integer
                  : (sv->type == VAL_FLOAT) ? (int64_t)sv->as.number
                  : (int64_t)spect_collapse(sv->as.spect);
            val_release(sv);
            sv = interp_eval(interp, rargs->items[1]);
            if (interp->signal == SIG_ERROR) return;
            stop = (sv->type == VAL_INT) ? sv->as.integer
                 : (sv->type == VAL_FLOAT) ? (int64_t)sv->as.number
                 : (int64_t)spect_collapse(sv->as.spect);
            val_release(sv);
            if (rargs->count >= 3) {
                sv = interp_eval(interp, rargs->items[2]);
                if (interp->signal == SIG_ERROR) return;
                step = (sv->type == VAL_INT) ? sv->as.integer
                     : (sv->type == VAL_FLOAT) ? (int64_t)sv->as.number
                     : (int64_t)spect_collapse(sv->as.spect);
                val_release(sv);
                if (step == 0) {
                    interp_error(interp, node->line, "range() step cannot be zero");
                    return;
                }
            }
        }

        if (step > 0) {
            for (int64_t i = start; i < stop; i += step) {
                Env* outer = push_scope(interp);
                Value* iv = val_int(i);
                env_define(interp->current_env, tgt, iv);
                val_release(iv);
                for (int si = 0; si < node->as.for_stmt.body.count; si++) {
                    interp_exec(interp, node->as.for_stmt.body.items[si]);
                    if (interp->signal != SIG_NONE) break;
                }
                pop_scope(interp, outer);
                if (interp->signal == SIG_BREAK) { interp->signal = SIG_NONE; return; }
                if (interp->signal == SIG_CONTINUE) { interp->signal = SIG_NONE; continue; }
                if (interp->signal != SIG_NONE) return;
            }
        } else {
            for (int64_t i = start; i > stop; i += step) {
                Env* outer = push_scope(interp);
                Value* iv = val_int(i);
                env_define(interp->current_env, tgt, iv);
                val_release(iv);
                for (int si = 0; si < node->as.for_stmt.body.count; si++) {
                    interp_exec(interp, node->as.for_stmt.body.items[si]);
                    if (interp->signal != SIG_NONE) break;
                }
                pop_scope(interp, outer);
                if (interp->signal == SIG_BREAK) { interp->signal = SIG_NONE; return; }
                if (interp->signal == SIG_CONTINUE) { interp->signal = SIG_NONE; continue; }
                if (interp->signal != SIG_NONE) return;
            }
        }
        return;
    }

    /* General iterable: evaluate and iterate */
    Value* itval = interp_eval(interp, it);
    if (interp->signal == SIG_ERROR) return;

    if (itval->type == VAL_ARRAY) {
        SpectArray* arr = itval->as.array;
        for (size_t i = 0; i < arr->length; i++) {
            Env* outer = push_scope(interp);
            Value* elem = val_spect(sarray_get(arr, i));
            env_define(interp->current_env, tgt, elem);
            val_release(elem);
            for (int si = 0; si < node->as.for_stmt.body.count; si++) {
                interp_exec(interp, node->as.for_stmt.body.items[si]);
                if (interp->signal != SIG_NONE) break;
            }
            pop_scope(interp, outer);
            if (interp->signal == SIG_BREAK) { interp->signal = SIG_NONE; break; }
            if (interp->signal == SIG_CONTINUE) { interp->signal = SIG_NONE; continue; }
            if (interp->signal != SIG_NONE) break;
        }
    } else if (itval->type == VAL_MATRIX) {
        SpectMatrix* mat = itval->as.matrix;
        for (size_t r = 0; r < mat->rows; r++) {
            /* Yield each row as a SpectArray */
            SpectArray* row = smat_row(mat, r);
            Env* outer = push_scope(interp);
            Value* rv = val_array(row);
            env_define(interp->current_env, tgt, rv);
            val_release(rv);
            for (int si = 0; si < node->as.for_stmt.body.count; si++) {
                interp_exec(interp, node->as.for_stmt.body.items[si]);
                if (interp->signal != SIG_NONE) break;
            }
            pop_scope(interp, outer);
            if (interp->signal == SIG_BREAK) { interp->signal = SIG_NONE; break; }
            if (interp->signal == SIG_CONTINUE) { interp->signal = SIG_NONE; continue; }
            if (interp->signal != SIG_NONE) break;
        }
    } else if (itval->type == VAL_INT) {
        /* for i in n: → range(n) */
        int64_t stop = itval->as.integer;
        for (int64_t i = 0; i < stop; i++) {
            Env* outer = push_scope(interp);
            Value* iv = val_int(i);
            env_define(interp->current_env, tgt, iv);
            val_release(iv);
            for (int si = 0; si < node->as.for_stmt.body.count; si++) {
                interp_exec(interp, node->as.for_stmt.body.items[si]);
                if (interp->signal != SIG_NONE) break;
            }
            pop_scope(interp, outer);
            if (interp->signal == SIG_BREAK) { interp->signal = SIG_NONE; break; }
            if (interp->signal == SIG_CONTINUE) { interp->signal = SIG_NONE; continue; }
            if (interp->signal != SIG_NONE) break;
        }
    } else if (itval->type == VAL_LIST) {
        SpectList* lst = itval->as.list;
        for (int i = 0; i < lst->length; i++) {
            Env* outer = push_scope(interp);
            env_define(interp->current_env, tgt, lst->items[i]);
            for (int si = 0; si < node->as.for_stmt.body.count; si++) {
                interp_exec(interp, node->as.for_stmt.body.items[si]);
                if (interp->signal != SIG_NONE) break;
            }
            pop_scope(interp, outer);
            if (interp->signal == SIG_BREAK) { interp->signal = SIG_NONE; break; }
            if (interp->signal == SIG_CONTINUE) { interp->signal = SIG_NONE; continue; }
            if (interp->signal != SIG_NONE) break;
        }
    } else if (itval->type == VAL_STR) {
        const char* str = itval->as.string ? itval->as.string : "";
        const char* p = str;
        while (*p) {
            char chbuf[5];
            const char* prev = p;
            uint32_t cp = utf8_decode(&p);
            (void)cp;
            int blen = (int)(p - prev);
            memcpy(chbuf, prev, (size_t)blen);
            chbuf[blen] = '\0';
            Env* outer = push_scope(interp);
            Value* cv = val_str(chbuf);
            env_define(interp->current_env, tgt, cv);
            val_release(cv);
            for (int si = 0; si < node->as.for_stmt.body.count; si++) {
                interp_exec(interp, node->as.for_stmt.body.items[si]);
                if (interp->signal != SIG_NONE) break;
            }
            pop_scope(interp, outer);
            if (interp->signal == SIG_BREAK) { interp->signal = SIG_NONE; break; }
            if (interp->signal == SIG_CONTINUE) { interp->signal = SIG_NONE; continue; }
            if (interp->signal != SIG_NONE) break;
        }
    } else if (itval->type == VAL_MAP) {
        /* Iterate dict keys in insertion order, like Python's `for k in d`. */
        SpectMap* m = itval->as.map;
        for (int i = 0; i < m->count; i++) {
            Env* outer = push_scope(interp);
            Value* kv = val_str(m->entries[i].key ? m->entries[i].key : "");
            env_define(interp->current_env, tgt, kv);
            val_release(kv);
            for (int si = 0; si < node->as.for_stmt.body.count; si++) {
                interp_exec(interp, node->as.for_stmt.body.items[si]);
                if (interp->signal != SIG_NONE) break;
            }
            pop_scope(interp, outer);
            if (interp->signal == SIG_BREAK) { interp->signal = SIG_NONE; break; }
            if (interp->signal == SIG_CONTINUE) { interp->signal = SIG_NONE; continue; }
            if (interp->signal != SIG_NONE) break;
        }
    } else {
        interp_error(interp, node->line,
            "for: cannot iterate over %s", val_type_name(itval->type));
    }

    val_release(itval);
}

/* =========================================================================
 * exec_wave_for
 * ====================================================================== */

static void exec_wave_for(Interpreter* interp, ASTNode* node) {
    Value* subj = interp_eval(interp, node->as.wave_for.subject);
    if (interp->signal == SIG_ERROR) return;
    if (subj->type != VAL_SPECT) {
        interp_error(interp, node->line,
            "wave_for: subject must be a Specton, got %s",
            val_type_name(subj->type));
        val_release(subj);
        return;
    }
    Specton s = subj->as.spect;
    val_release(subj);

    /* Convert to wave for uniform iteration */
    Specton wave = spect_to_wave(s);

    for (int state = 0; state < SPECT_STATES; state++) {
        float w = spect_weight_at(wave, (uint8_t)state);
        if (w <= 0.0f) continue;

        Env* outer = push_scope(interp);
        Value* sv = val_int((int64_t)state);
        Value* wv = val_float((double)w);
        env_define(interp->current_env, node->as.wave_for.state_var,  sv);
        env_define(interp->current_env, node->as.wave_for.weight_var, wv);
        val_release(sv);
        val_release(wv);

        for (int si = 0; si < node->as.wave_for.body.count; si++) {
            interp_exec(interp, node->as.wave_for.body.items[si]);
            if (interp->signal != SIG_NONE) break;
        }
        pop_scope(interp, outer);

        if (interp->signal == SIG_BREAK) { interp->signal = SIG_NONE; break; }
        if (interp->signal == SIG_CONTINUE) { interp->signal = SIG_NONE; continue; }
        if (interp->signal != SIG_NONE) break;
    }
}

/* =========================================================================
 * exec_match
 * ====================================================================== */

static void exec_match(Interpreter* interp, ASTNode* node) {
    Value* subj = interp_eval(interp, node->as.match.subject);
    if (interp->signal == SIG_ERROR) return;

    NodeList* cases = &node->as.match.cases;

    /* ---- Specton subject: original pattern matching ---- */
    if (subj->type == VAL_SPECT) {
        Specton s = subj->as.spect;
        val_release(subj);

        for (int ci = 0; ci < cases->count; ci++) {
            ASTNode* mc = cases->items[ci];
            const char* pat = mc->as.match_case.pattern;
            int matched = 0;

            if (strcmp(pat, "Fixed") == 0 && s.mode == SPECT_FIXED) {
                matched = 1;
                Env* outer = push_scope(interp);
                if (mc->as.match_case.binding_count >= 1) {
                    Value* bv = val_int((int64_t)s.data.fixed_val);
                    env_define(interp->current_env, mc->as.match_case.bindings[0], bv);
                    val_release(bv);
                }
                for (int si = 0; si < mc->as.match_case.body.count; si++) {
                    interp_exec(interp, mc->as.match_case.body.items[si]);
                    if (interp->signal != SIG_NONE) break;
                }
                pop_scope(interp, outer);
            } else if (strcmp(pat, "Range") == 0 && s.mode == SPECT_RANGE) {
                matched = 1;
                Env* outer = push_scope(interp);
                if (mc->as.match_case.binding_count >= 1) {
                    Value* lv = val_int((int64_t)s.data.range.lo);
                    env_define(interp->current_env, mc->as.match_case.bindings[0], lv);
                    val_release(lv);
                }
                if (mc->as.match_case.binding_count >= 2) {
                    Value* hv = val_int((int64_t)s.data.range.hi);
                    env_define(interp->current_env, mc->as.match_case.bindings[1], hv);
                    val_release(hv);
                }
                for (int si = 0; si < mc->as.match_case.body.count; si++) {
                    interp_exec(interp, mc->as.match_case.body.items[si]);
                    if (interp->signal != SIG_NONE) break;
                }
                pop_scope(interp, outer);
            } else if (strcmp(pat, "Wave") == 0 && s.mode == SPECT_WAVE) {
                matched = 1;
                Env* outer = push_scope(interp);
                if (mc->as.match_case.binding_count >= 1) {
                    Value* wv = val_spect(s);
                    env_define(interp->current_env, mc->as.match_case.bindings[0], wv);
                    val_release(wv);
                }
                for (int si = 0; si < mc->as.match_case.body.count; si++) {
                    interp_exec(interp, mc->as.match_case.body.items[si]);
                    if (interp->signal != SIG_NONE) break;
                }
                pop_scope(interp, outer);
            } else if (strcmp(pat, "_") == 0 || strcmp(pat, "else") == 0) {
                /* Wildcard fallback for Specton subjects too */
                matched = 1;
                Env* outer = push_scope(interp);
                if (mc->as.match_case.binding_count >= 1) {
                    Value* sv = val_spect(s);
                    env_define(interp->current_env, mc->as.match_case.bindings[0], sv);
                    val_release(sv);
                }
                for (int si = 0; si < mc->as.match_case.body.count; si++) {
                    interp_exec(interp, mc->as.match_case.body.items[si]);
                    if (interp->signal != SIG_NONE) break;
                }
                pop_scope(interp, outer);
            }
            if (matched) break;
            if (interp->signal != SIG_NONE) break;
        }
        return;
    }

    /* ---- Enum variant matching ----
     * Subject is a VAL_MAP with keys "__enum__" and "__variant__".
     * Pattern is a plain identifier, possibly with bindings: Circle(r) */
    if (subj->type == VAL_MAP && val_map_has(subj, "__variant__")) {
        Value* variant_val = val_map_get(subj, "__variant__");
        const char* variant_str = (variant_val && variant_val->type == VAL_STR)
                                  ? variant_val->as.string : "";
        for (int ci = 0; ci < cases->count; ci++) {
            ASTNode* mc = cases->items[ci];
            const char* pat = mc->as.match_case.pattern;
            int matched = 0;

            if (strcmp(pat, "_") == 0 || strcmp(pat, "else") == 0) {
                matched = 1;
            } else if (strcmp(pat, variant_str) == 0) {
                matched = 1;
            }

            if (matched) {
                Env* outer = push_scope(interp);
                int nb = mc->as.match_case.binding_count;
                if (nb > 0 && strcmp(pat, variant_str) == 0) {
                    /* Look up the registered enum variant context to get field names */
                    Value* enum_val = val_map_get(subj, "__enum__");
                    const char* enum_str = (enum_val && enum_val->type == VAL_STR)
                                           ? enum_val->as.string : "";
                    char key[128];
                    snprintf(key, sizeof(key), "%s.%s", enum_str, variant_str);
                    EnumVariantCtx* ctx = enum_variant_ctx_by_key(key);
                    if (ctx) {
                        /* Bind by position: binding[i] = field[i] value */
                        for (int bi = 0; bi < nb && bi < ctx->field_count; bi++) {
                            const char* bname = mc->as.match_case.bindings[bi];
                            if (bname[0] == '\0') continue;
                            Value* fv = val_map_get(subj, ctx->field_names[bi]);
                            Value* bv = fv ? val_retain(fv) : val_null();
                            env_define(interp->current_env, bname, bv);
                            val_release(bv);
                        }
                    } else if (nb == 1) {
                        /* No ctx (shouldn't happen for payload variants), bind whole subject */
                        Value* bv = val_retain(subj);
                        env_define(interp->current_env,
                                   mc->as.match_case.bindings[0], bv);
                        val_release(bv);
                    }
                } else if (nb == 1 &&
                           (strcmp(pat, "_") == 0 || strcmp(pat, "else") == 0)) {
                    /* Wildcard binding */
                    Value* bv = val_retain(subj);
                    env_define(interp->current_env,
                               mc->as.match_case.bindings[0], bv);
                    val_release(bv);
                }
                for (int si = 0; si < mc->as.match_case.body.count; si++) {
                    interp_exec(interp, mc->as.match_case.body.items[si]);
                    if (interp->signal != SIG_NONE) break;
                }
                pop_scope(interp, outer);
                val_release(subj);
                return;
            }
            if (interp->signal != SIG_NONE) break;
        }
        val_release(subj);
        return;
    }

    /* ---- Non-Specton: int/float/str/bool literal matching ---- */
    /* Build a string representation of the subject for comparison */
    char subj_str[64] = {0};
    if (subj->type == VAL_INT) {
        snprintf(subj_str, sizeof(subj_str), "%" PRId64, subj->as.integer);
    } else if (subj->type == VAL_FLOAT) {
        snprintf(subj_str, sizeof(subj_str), "%g", subj->as.number);
    } else if (subj->type == VAL_BOOL) {
        snprintf(subj_str, sizeof(subj_str), "%s", subj->as.boolean ? "true" : "false");
    } else if (subj->type == VAL_STR) {
        strncpy(subj_str, subj->as.string ? subj->as.string : "", 63);
    } else {
        char* ts = val_to_string(subj);
        strncpy(subj_str, ts, 63);
        free(ts);
    }
    /* NOTE: do NOT release subj here — keep it alive so wildcard cases
     * can bind it by name (e.g. _(w): ...).  Released after the loop. */

    for (int ci = 0; ci < cases->count; ci++) {
        ASTNode* mc = cases->items[ci];
        const char* pat = mc->as.match_case.pattern;
        int matched = 0;

        /* "_" or "else" acts as wildcard */
        if (strcmp(pat, "_") == 0 || strcmp(pat, "else") == 0) {
            matched = 1;
        } else if (pat[0] == '(' && pat[1] >= '0' && pat[1] <= '9') {
            /* Tuple destructuring pattern "(N)" — subject must be VAL_LIST with exactly N elements */
            int expected = atoi(pat + 1);
            if (subj->type == VAL_LIST && subj->as.list->length == expected) {
                matched = 1;
            }
        } else if (pat[0] == '[') {
            /* List destructuring pattern "[N]" (exact) or "[N+]" (head+rest) */
            const char* p2 = pat + 1;
            int exact_n = atoi(p2);
            /* find '+' or ']' */
            const char* plus = strchr(p2, '+');
            if (plus) {
                /* [N+]: at least exact_n elements */
                if (subj->type == VAL_LIST && subj->as.list->length >= exact_n) {
                    matched = 1;
                }
            } else {
                /* [N]: exactly exact_n elements */
                if (subj->type == VAL_LIST && subj->as.list->length == exact_n) {
                    matched = 1;
                }
            }
        } else if (strcmp(pat, subj_str) == 0) {
            matched = 1;
        } else if ((subj->type == VAL_INT || subj->type == VAL_FLOAT) &&
                   (pat[0] == '>' || pat[0] == '<' || strstr(pat, ".."))) {
            /* Comparison / range patterns — numeric subjects only.
             * The type guard prevents string patterns that happen to contain ".."
             * (e.g. "file..ext") from being misrouted into the numeric branch. */
            double sv_d = (subj->type == VAL_INT) ? (double)subj->as.integer
                                                  : subj->as.number;
            const char* pp = pat;
            if (pp[0] == '>' && pp[1] == '=') {
                double thresh; if (sscanf(pp + 2, " %lf", &thresh) == 1) matched = (sv_d >= thresh);
            } else if (pp[0] == '>') {
                double thresh; if (sscanf(pp + 1, " %lf", &thresh) == 1) matched = (sv_d > thresh);
            } else if (pp[0] == '<' && pp[1] == '=') {
                double thresh; if (sscanf(pp + 2, " %lf", &thresh) == 1) matched = (sv_d <= thresh);
            } else if (pp[0] == '<') {
                double thresh; if (sscanf(pp + 1, " %lf", &thresh) == 1) matched = (sv_d < thresh);
            } else {
                /* Range: "lo..hi"
                 * sscanf("%lf..%lf") fails because %lf greedily consumes the
                 * first '.' of the ".." separator.  Split manually instead. */
                const char* dotdot = strstr(pp, "..");
                if (dotdot) {
                    int lo_len = (int)(dotdot - pp);
                    if (lo_len > 0 && lo_len < 32) {
                        char lo_buf[32];
                        strncpy(lo_buf, pp, (size_t)lo_len);
                        lo_buf[lo_len] = '\0';
                        double lo = atof(lo_buf);
                        double hi = atof(dotdot + 2);
                        matched = (sv_d >= lo && sv_d <= hi);
                    }
                }
            }
        }

        if (matched) {
            Env* outer = push_scope(interp);
            int nb = mc->as.match_case.binding_count;

            if ((pat[0] == '(' || pat[0] == '[') && subj->type == VAL_LIST && nb > 0) {
                /* Tuple/list destructuring: bind each element by name.
                 * For "[N+]" patterns the last binding starting with "..." gets the rest list. */
                const char* plus = (pat[0] == '[') ? strchr(pat + 1, '+') : NULL;
                int has_rest = (plus != NULL);
                int exact_n = (pat[0] == '(') ? nb : atoi(pat + 1);
                (void)exact_n; /* used for pattern matching above; bindings drive loop here */

                for (int bi = 0; bi < nb; bi++) {
                    const char* bname = mc->as.match_case.bindings[bi];
                    if (bname[0] == '\0') continue;
                    if (has_rest && bi == nb - 1) {
                        /* Rest binding: strip leading "..." and bind as new list */
                        const char* rest_name = (bname[0] == '.' && bname[1] == '.' && bname[2] == '.')
                                                ? bname + 3 : bname;
                        Value* rest_list = val_list_new();
                        int list_len = subj->as.list->length;
                        for (int ri = bi; ri < list_len; ri++) {
                            Value* item = val_list_get(subj, ri);
                            if (item) val_list_append(rest_list, item);
                        }
                        env_define(interp->current_env, rest_name, rest_list);
                        val_release(rest_list);   /* env retained its own ref */
                    } else {
                        Value* elem = val_list_get(subj, bi);
                        Value* bv = elem ? val_retain(elem) : val_null();
                        env_define(interp->current_env, bname, bv);
                        val_release(bv);
                    }
                }
            } else if (nb >= 1 && mc->as.match_case.bindings[0][0] != '\0') {
                /* Bind the matched value when the case provides a binding name,
                 * e.g. _(w): ... binds the subject to 'w' in the case body. */
                Value* bv = val_retain(subj);
                env_define(interp->current_env,
                           mc->as.match_case.bindings[0], bv);
                val_release(bv);
            }
            for (int si = 0; si < mc->as.match_case.body.count; si++) {
                interp_exec(interp, mc->as.match_case.body.items[si]);
                if (interp->signal != SIG_NONE) break;
            }
            pop_scope(interp, outer);
            break;
        }
        if (interp->signal != SIG_NONE) break;
    }

    val_release(subj);   /* release after loop (was retained by eval above) */
}

/* =========================================================================
 * call_func — invoke a VAL_FUNC value
 * ====================================================================== */

Value* call_func(Interpreter* interp, Value* fn, Value** args, int argc, int line) {
    /* Guard against runaway recursion BEFORE the C stack overflows.  With the
     * 128MB linker stack, ~40000 nested SPECTRA calls fit comfortably; cap well
     * under that so infinite recursion reports a clean error instead of a
     * segfault.  (The old limit of 1000000 never fired — the process crashed
     * first.) */
    if (interp->call_depth >= 4000) {
        interp_error(interp, line, "recursion too deep (call depth exceeded 4000) -- likely infinite recursion");
        return NULL;
    }

    /* The body node is the original ND_FUNC_DEF */
    ASTNode* fnode  = fn->as.func.body;
    int      nparams = fn->as.func.param_count;
    Env*     closure = fn->as.func.closure;

    /* New execution environment: child of the closure (lexical scoping) */
    Env* call_env = env_new(closure);

    /* Bind parameters */
    for (int i = 0; i < nparams; i++) {
        Value* arg;
        if (i < argc) {
            arg = args[i];
        } else {
            /* Use default value if the param node provides one */
            ASTNode* pnode = fnode->as.func_def.params.items[i];
            if (pnode->as.param.default_val) {
                /* Evaluate default in the caller's environment */
                arg = interp_eval(interp, pnode->as.param.default_val);
                if (interp->signal == SIG_ERROR) {
                    env_release(call_env);
                    return NULL;
                }
                /* arg ref = 1, will be released after define */
                env_define(call_env, fn->as.func.param_names[i], arg);
                val_release(arg);
                continue;
            } else {
                arg = val_null();
            }
        }
        env_define(call_env, fn->as.func.param_names[i], arg);
    }

    /* Collect variadic *args if present */
    if (fnode->as.func_def.has_vararg) {
        Value* vararg_list = val_list_new();
        for (int i = nparams; i < argc; i++) {
            val_list_append(vararg_list, args[i]);
        }
        env_define(call_env, fnode->as.func_def.vararg_name, vararg_list);
        val_release(vararg_list);
    }

    /* Check for @memoize / @parallel / @simd / @gpu / @unsafe / @quantum / @time_cap decorators */
    int has_memoize   = 0;
    int has_inline    = 0;
    int has_parallel  = 0;
    int has_simd      = 0;
    int has_gpu       = 0;
    int has_unsafe    = 0;
    int has_quantum   = 0;
    int has_profile   = 0;   /* B.11b — @profile decorator */
    int time_cap_secs = 0;  /* 0 = no cap */
    for (int di = 0; di < fnode->as.func_def.dec_count; di++) {
        const char* dn = fnode->as.func_def.decorators[di];
        if (strcmp(dn, "memoize")  == 0) has_memoize  = 1;
        if (strcmp(dn, "inline")   == 0) has_inline   = 1;
        if (strcmp(dn, "parallel") == 0) has_parallel = 1;
        if (strcmp(dn, "simd")     == 0) has_simd     = 1;
        if (strcmp(dn, "gpu")      == 0) has_gpu      = 1;
        if (strcmp(dn, "unsafe")   == 0) has_unsafe   = 1;
        if (strcmp(dn, "quantum")  == 0) has_quantum  = 1;
        if (strcmp(dn, "profile")  == 0) has_profile  = 1;
        /* @time_cap(N) is stored by the lexer as "time_cap(N)" */
        if (strncmp(dn, "time_cap(", 9) == 0) {
            int secs = atoi(dn + 9);
            if (secs >= 1) time_cap_secs = secs;
        }
    }
    (void)has_inline;

    /* @quantum — re-bind numeric params as Fixed Spectons in call_env */
    if (has_quantum) {
        for (int i = 0; i < nparams && i < argc; i++) {
            Value* qa = args[i];
            if (qa->type == VAL_INT) {
                uint8_t sv = (uint8_t)(((qa->as.integer % 10) + 10) % 10);
                Value* qs  = val_spect(spect_fixed(sv));
                env_define(call_env, fn->as.func.param_names[i], qs);
                val_release(qs);
            } else if (qa->type == VAL_FLOAT) {
                uint8_t sv = (uint8_t)((((int64_t)qa->as.number % 10) + 10) % 10);
                Value* qs  = val_spect(spect_fixed(sv));
                env_define(call_env, fn->as.func.param_names[i], qs);
                val_release(qs);
            }
            /* Non-numeric args pass through unchanged */
        }
    }

    /* @simd hint: announce vectorized execution intent */
    if (has_simd) {
        printf("[SIMD] hint: '%s' marked @simd — vectorized ops active on SpectArrays\n",
               fn->as.func.name);
    }
    /* @gpu hint: warn that GPU execution is not available in tree-walk mode */
    if (has_gpu) {
        printf("[GPU] hint: '%s' marked @gpu — GPU dispatch not available in interpreter mode "
               "(would compile to OpenCL kernel)\n", fn->as.func.name);
    }
    /* @unsafe: allow — interpreter already permits all operations */
    (void)has_unsafe;

    if (has_memoize) {
        /* Build cache key: "fname|arg0_str|arg1_str|..." */
        char cache_key[1024];
        int ck_len = 0;
        /* WARN-1/5 fix: check snprintf return; use sizeof-1 boundary to leave
         * room for the NUL terminator without an off-by-one at the edge. */
        int written = snprintf(cache_key, sizeof(cache_key), "%s", fn->as.func.name);
        if (written > 0) ck_len = (written < (int)sizeof(cache_key) - 1) ? written
                                                                           : (int)sizeof(cache_key) - 1;
        for (int ai = 0; ai < argc && ck_len < (int)sizeof(cache_key) - 1; ai++) {
            cache_key[ck_len++] = '|';
            char* as = val_to_string(args[ai]);
            int sl = (int)strlen(as);
            int avail = (int)sizeof(cache_key) - 1 - ck_len;
            if (sl > avail) sl = avail;
            if (sl > 0) { memcpy(cache_key + ck_len, as, (size_t)sl); ck_len += sl; }
            free(as);
        }
        cache_key[ck_len] = '\0';

        /* Look up cache map in globals */
        char cache_var[96];
        snprintf(cache_var, sizeof(cache_var), "__memo_cache__%s__", fn->as.func.name);
        Value* cache_map = env_get(interp->globals, cache_var);
        if (!cache_map || cache_map->type != VAL_MAP) {
            cache_map = val_map_new();
            env_define(interp->globals, cache_var, cache_map);
            val_release(cache_map);
            cache_map = env_get(interp->globals, cache_var);
        }

        /* Cache hit? */
        if (cache_map) {
            Value* cached = val_map_get(cache_map, cache_key);
            if (cached) {
                env_release(call_env);
                return val_retain(cached);
            }
        }

        /* Execute normally then cache result */
        interp->call_depth++;
        if (interp->call_stack_top < SPECTRA_CALL_STACK_MAX) {
            SpectraCallFrame* frame = &interp->call_stack[interp->call_stack_top++];
            snprintf(frame->func_name, 64, "%.63s", fn->as.func.name[0] ? fn->as.func.name : "<anonymous>");
            frame->func_name[63] = '\0';
            frame->call_line = line;
        }
        Env* saved_env_m = interp->current_env;
        interp->current_env = call_env;
        NodeList* body_m = &fnode->as.func_def.body;
        for (int i = 0; i < body_m->count; i++) {
            interp_exec(interp, body_m->items[i]);
            if (interp->signal != SIG_NONE) break;
        }
        interp->current_env = saved_env_m;
        interp->call_depth--;
        if (interp->call_stack_top > 0) interp->call_stack_top--;
        env_release(call_env);

        Value* rv_m = val_null();
        if (interp->signal == SIG_RETURN) {
            interp->signal = SIG_NONE;
            rv_m = interp->return_val;
            interp->return_val = NULL;
            if (!rv_m) rv_m = val_null();
        } else if (interp->signal == SIG_ERROR) {
            return NULL;
        }
        /* Store in cache */
        cache_map = env_get(interp->globals, cache_var);
        if (cache_map && cache_map->type == VAL_MAP) {
            val_map_set(cache_map, cache_key, rv_m);
        }
        return rv_m;
    }

#ifdef _WIN32
    /* @parallel: split top-level for-loops across threads */
    if (has_parallel) {
        /* Execute body normally; each ND_FOR with range gets threaded */
        /* We use a simple approach: run the function body, but intercept ND_FOR nodes */
        /* For simplicity: execute non-for stmts inline, then thread-split any for stmt */
        Env* saved_par = interp->current_env;
        interp->current_env = call_env;
        NodeList* body_par = &fnode->as.func_def.body;

        for (int pi = 0; pi < body_par->count; pi++) {
            ASTNode* stmt_par = body_par->items[pi];
            if (stmt_par->kind == ND_FOR &&
                (stmt_par->as.for_stmt.iterable->kind == ND_RANGE_EXPR ||
                 (stmt_par->as.for_stmt.iterable->kind == ND_CALL &&
                  stmt_par->as.for_stmt.iterable->as.call.callee->kind == ND_IDENT &&
                  strcmp(stmt_par->as.for_stmt.iterable->as.call.callee->as.ident.name, "range") == 0)))
            {
                /* Evaluate range bounds */
                ASTNode* it_par = stmt_par->as.for_stmt.iterable;
                int64_t par_start = 0, par_stop = 0, par_step = 1;
                NodeList* rargs_par = NULL;
                if (it_par->kind == ND_RANGE_EXPR) {
                    if (it_par->as.range_expr.start) {
                        Value* sv = interp_eval(interp, it_par->as.range_expr.start);
                        if (!sv || interp->signal == SIG_ERROR) break;
                        par_start = (sv->type == VAL_INT) ? sv->as.integer : (int64_t)sv->as.number;
                        val_release(sv);
                    }
                    Value* sv = interp_eval(interp, it_par->as.range_expr.stop);
                    if (!sv || interp->signal == SIG_ERROR) break;
                    par_stop = (sv->type == VAL_INT) ? sv->as.integer : (int64_t)sv->as.number;
                    val_release(sv);
                } else {
                    rargs_par = &it_par->as.call.args;
                    if (rargs_par->count == 1) {
                        Value* sv = interp_eval(interp, rargs_par->items[0]);
                        if (!sv || interp->signal == SIG_ERROR) break;
                        par_stop = (sv->type == VAL_INT) ? sv->as.integer : (int64_t)sv->as.number;
                        val_release(sv);
                    } else if (rargs_par->count >= 2) {
                        Value* sv0 = interp_eval(interp, rargs_par->items[0]);
                        Value* sv1 = interp_eval(interp, rargs_par->items[1]);
                        if (!sv0 || !sv1 || interp->signal == SIG_ERROR) {
                            if (sv0) val_release(sv0);
                            if (sv1) val_release(sv1);
                            break;
                        }
                        par_start = (sv0->type == VAL_INT) ? sv0->as.integer : (int64_t)sv0->as.number;
                        par_stop  = (sv1->type == VAL_INT) ? sv1->as.integer : (int64_t)sv1->as.number;
                        val_release(sv0); val_release(sv1);
                    }
                }
                if (par_step == 0) par_step = 1;

                /* Split range into NTHREADS chunks */
                SYSTEM_INFO sysinfo; GetSystemInfo(&sysinfo);
                int nthreads = (int)sysinfo.dwNumberOfProcessors;
                if (nthreads < 1) nthreads = 1;
                if (nthreads > 8) nthreads = 8;
                int64_t total_iters = (par_stop - par_start + par_step - 1) / par_step;
                if (total_iters <= 0) { continue; }
                if (nthreads > (int)total_iters) nthreads = (int)total_iters;

                typedef struct {
                    ASTNode*  for_node;
                    Env*      parent_env;
                    int64_t   t_start;
                    int64_t   t_stop;
                    int64_t   t_step;
                } ParChunk;

                HANDLE* threads = (HANDLE*)calloc((size_t)nthreads, sizeof(HANDLE));
                ParChunk* chunks = (ParChunk*)calloc((size_t)nthreads, sizeof(ParChunk));

                typedef struct { ASTNode* for_node; Env* genv; int64_t s; int64_t e; int64_t step; } PTArg;
                PTArg* ptargs = (PTArg*)calloc((size_t)nthreads, sizeof(PTArg));

                int64_t chunk_size = (total_iters + nthreads - 1) / nthreads;
                for (int ti = 0; ti < nthreads; ti++) {
                    ptargs[ti].for_node = stmt_par;
                    ptargs[ti].genv     = env_retain(interp->globals);
                    ptargs[ti].s        = par_start + (int64_t)ti * chunk_size * par_step;
                    ptargs[ti].e        = ptargs[ti].s + chunk_size * par_step;
                    if (ptargs[ti].e > par_stop) ptargs[ti].e = par_stop;
                    ptargs[ti].step     = par_step;
                }

                /* Can't define a function here; fall back to sequential execution of chunks */
                /* (true parallel not possible without a static function in C99) */
                /* Execute each chunk sequentially in current thread */
                for (int ti = 0; ti < nthreads; ti++) {
                    const char* tgt_par = stmt_par->as.for_stmt.target;
                    int64_t ci_start = ptargs[ti].s;
                    int64_t ci_stop  = ptargs[ti].e;
                    for (int64_t ci = ci_start; ci < ci_stop; ci += par_step) {
                        Env* outer = interp->current_env;
                        Env* loop_env = env_new(outer);
                        interp->current_env = loop_env;
                        Value* iv = val_int(ci);
                        env_define(loop_env, tgt_par, iv);
                        val_release(iv);
                        for (int si2 = 0; si2 < stmt_par->as.for_stmt.body.count; si2++) {
                            interp_exec(interp, stmt_par->as.for_stmt.body.items[si2]);
                            if (interp->signal != SIG_NONE) break;
                        }
                        interp->current_env = outer;
                        env_release(loop_env);
                        if (interp->signal == SIG_BREAK) { interp->signal = SIG_NONE; break; }
                        if (interp->signal == SIG_CONTINUE) { interp->signal = SIG_NONE; continue; }
                        if (interp->signal != SIG_NONE) break;
                    }
                    env_release(ptargs[ti].genv);
                    if (interp->signal != SIG_NONE) break;
                }
                free(ptargs); free(threads); free(chunks);
                (void)threads; (void)chunks;
            } else {
                interp_exec(interp, stmt_par);
            }
            if (interp->signal != SIG_NONE) break;
        }

        interp->current_env = saved_par;
        env_release(call_env);

        Value* rv_par = val_null();
        if (interp->signal == SIG_RETURN) {
            interp->signal = SIG_NONE;
            rv_par = interp->return_val;
            interp->return_val = NULL;
            if (!rv_par) rv_par = val_null();
        }
        return rv_par;
    }
#endif /* _WIN32 */

    /* Execute body */
    interp->call_depth++;

    /* Push call frame for stack trace */
    if (interp->call_stack_top < SPECTRA_CALL_STACK_MAX) {
        SpectraCallFrame* frame = &interp->call_stack[interp->call_stack_top++];
        snprintf(frame->func_name, 64, "%.63s", fn->as.func.name[0] ? fn->as.func.name : "<anonymous>");
        frame->func_name[63] = '\0';
        frame->call_line = line;
    }

    Env* saved_env = interp->current_env;
    interp->current_env = call_env;

    /* Set up generator yield accumulator */
    Value* saved_yield_list = interp->yield_list;
    Value* new_yield_list   = val_list_new();
    interp->yield_list = new_yield_list;

    /* @time_cap(N): set deadline in interpreter; interp_exec checks it before
     * every statement, including those deep inside while/for/predict loops. */
    clock_t saved_time_cap_deadline   = interp->time_cap_deadline;
    int     saved_time_cap_limit_secs = interp->time_cap_limit_secs;
    if (time_cap_secs > 0) {
        interp->time_cap_deadline   = clock() + (clock_t)(time_cap_secs * CLOCKS_PER_SEC);
        interp->time_cap_limit_secs = time_cap_secs;
    }

    /* B.11b — @profile: start wall-clock timer just before body */
    long long _prof_body_t0 = 0;
    if (has_profile) _prof_body_t0 = spectra_now_us();

    NodeList* body = &fnode->as.func_def.body;
    for (int i = 0; i < body->count; i++) {
        interp_exec(interp, body->items[i]);
        if (interp->signal != SIG_NONE) break;
    }

    /* B.11b — @profile: record inclusive elapsed time (includes recursive calls) */
    if (has_profile && fn->as.func.name && fn->as.func.name[0]) {
        long long elapsed = spectra_now_us() - _prof_body_t0;
        if (elapsed < 0) elapsed = 0;
        ProfSection* _ps = profiler_find_or_create(interp, fn->as.func.name);
        if (_ps) { _ps->total_us += elapsed; _ps->call_count++; }
    }

    interp->current_env = saved_env;
    interp->call_depth--;

    /* Pop call frame */
    if (interp->call_stack_top > 0)
        interp->call_stack_top--;

    env_release(call_env);

    /* Restore time cap deadline (outer function's cap, or none) */
    interp->time_cap_deadline   = saved_time_cap_deadline;
    interp->time_cap_limit_secs = saved_time_cap_limit_secs;

    /* Restore outer yield list */
    interp->yield_list = saved_yield_list;

    /* If any yields were collected, return that list (generator semantics) */
    if (new_yield_list->as.list->length > 0) {
        /* Discard any explicit return value */
        if (interp->signal == SIG_RETURN) {
            interp->signal = SIG_NONE;
            if (interp->return_val) { val_release(interp->return_val); interp->return_val = NULL; }
        }
        if (interp->signal == SIG_ERROR) { val_release(new_yield_list); return NULL; }
        return new_yield_list;
    }
    val_release(new_yield_list);

    /* Handle return signal */
    if (interp->signal == SIG_RETURN) {
        interp->signal = SIG_NONE;
        Value* rv = interp->return_val;
        interp->return_val = NULL;
        /* rv is already retained; caller takes ownership, must release */
        if (!rv) rv = val_null();
        /* probabilistic func: wrap numeric return in a Fixed Specton */
        if (fnode->as.func_def.is_probabilistic) {
            Value* wrapped = NULL;
            if (rv->type == VAL_INT) {
                uint8_t sv = (uint8_t)(((rv->as.integer % 10) + 10) % 10);
                wrapped = val_spect(spect_fixed(sv));
                val_release(rv);
                return wrapped;
            } else if (rv->type == VAL_FLOAT) {
                uint8_t sv = (uint8_t)(((int64_t)rv->as.number % 10 + 10) % 10);
                wrapped = val_spect(spect_fixed(sv));
                val_release(rv);
                return wrapped;
            }
            /* for non-numeric returns, pass through unchanged */
        }
        /* @quantum: wrap numeric / Fixed Specton return as a Wave Specton */
        if (has_quantum) {
            uint8_t idx = 0;
            int do_wrap = 0;
            if (rv->type == VAL_INT) {
                idx = (uint8_t)(((rv->as.integer % 10) + 10) % 10);
                do_wrap = 1;
            } else if (rv->type == VAL_FLOAT) {
                idx = (uint8_t)((((int64_t)rv->as.number % 10) + 10) % 10);
                do_wrap = 1;
            } else if (rv->type == VAL_SPECT && !spect_is_wave(rv->as.spect)) {
                idx = spect_collapse(rv->as.spect);
                do_wrap = 1;
            }
            if (do_wrap) {
                float wts[10] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f,
                                 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
                wts[idx] = 1.0f;
                Value* wrapped = val_spect(spect_wave(wts));
                val_release(rv);
                return wrapped;
            }
        }
        return rv;
    }
    if (interp->signal == SIG_ERROR) return NULL;

    /* No explicit return → return null */
    /* probabilistic func with no explicit return → Fixed Specton of 0 */
    if (fnode->as.func_def.is_probabilistic) {
        return val_spect(spect_fixed(0));
    }
    return val_null();
}

/* =========================================================================
 * eval_binary
 * ====================================================================== */

/* Helper: coerce a Value* to double for mixed-mode arithmetic */
static double val_to_double(Value* v) {
    if (v->type == VAL_FLOAT)  return v->as.number;
    if (v->type == VAL_INT)    return (double)v->as.integer;
    if (v->type == VAL_BIGINT) return bigint_to_double(v->as.bignum);
    if (v->type == VAL_SPECT)  return (double)spect_collapse(v->as.spect);
    if (v->type == VAL_BOOL)   return (double)v->as.boolean;
    return 0.0;
}

static int64_t val_to_int(Value* v) {
    if (v->type == VAL_INT)    return v->as.integer;
    if (v->type == VAL_BIGINT) return bigint_to_i64(v->as.bignum);   /* truncates if too large */
    if (v->type == VAL_FLOAT)  return (int64_t)v->as.number;
    if (v->type == VAL_SPECT)  return (int64_t)spect_collapse(v->as.spect);
    if (v->type == VAL_BOOL)   return (int64_t)v->as.boolean;
    return 0;
}

/* ── arbitrary-precision integer arithmetic ──────────────────────────────
 * is_intish: a VAL_INT or a VAL_BIGINT.
 * big_of:    a fresh BigInt for an intish value (caller bigint_free's it).
 * intish_arith: evaluate +, -, *, /, //, %, ** on two intish operands with
 *   automatic int64→bignum promotion on overflow.  The int64 fast path is
 *   tried first (via the compiler's overflow builtins) so small math keeps its
 *   speed; only when it would overflow — or an operand is already a bignum —
 *   do we fall through to BigInt.  Results are normalized back to VAL_INT when
 *   they fit (val_bigint does this), so promotion is invisible to user code.
 *   *err: 0 ok, 1 divide/modulo by zero. */
static int is_intish(Value* v) { return v->type == VAL_INT || v->type == VAL_BIGINT; }

static BigInt* big_of(Value* v) {
    if (v->type == VAL_BIGINT) return bigint_copy(v->as.bignum);
    return bigint_from_i64(v->as.integer);
}

/* Exact comparison of two intish values (no double rounding). */
static int intish_cmp(Value* L, Value* R) {
    if (L->type == VAL_INT && R->type == VAL_INT)
        return (L->as.integer < R->as.integer) ? -1 : (L->as.integer > R->as.integer) ? 1 : 0;
    BigInt* a = big_of(L); BigInt* b = big_of(R);
    int c = bigint_cmp(a, b);
    bigint_free(a); bigint_free(b);
    return c;
}

static Value* intish_arith(const char* op, Value* L, Value* R, int* err) {
    *err = 0;
    int small = (L->type == VAL_INT && R->type == VAL_INT);

    if (op[0] == '+' && op[1] == '\0') {
        if (small) { int64_t r; if (!__builtin_add_overflow(L->as.integer, R->as.integer, &r)) return val_int(r); }
        BigInt* a = big_of(L); BigInt* b = big_of(R); BigInt* s = bigint_add(a, b);
        bigint_free(a); bigint_free(b); return val_bigint(s);
    }
    if (op[0] == '-' && op[1] == '\0') {
        if (small) { int64_t r; if (!__builtin_sub_overflow(L->as.integer, R->as.integer, &r)) return val_int(r); }
        BigInt* a = big_of(L); BigInt* b = big_of(R); BigInt* s = bigint_sub(a, b);
        bigint_free(a); bigint_free(b); return val_bigint(s);
    }
    if (op[0] == '*' && op[1] == '\0') {
        if (small) { int64_t r; if (!__builtin_mul_overflow(L->as.integer, R->as.integer, &r)) return val_int(r); }
        BigInt* a = big_of(L); BigInt* b = big_of(R); BigInt* s = bigint_mul(a, b);
        bigint_free(a); bigint_free(b); return val_bigint(s);
    }
    /* truncated division and remainder (C / SPECTRA semantics) */
    if (op[0] == '/' && op[1] == '\0') {
        if (small) {
            if (R->as.integer == 0) { *err = 1; return NULL; }
            /* the one int64 overflow case: INT64_MIN / -1 */
            if (!(L->as.integer == INT64_MIN && R->as.integer == -1))
                return val_int(L->as.integer / R->as.integer);
        }
        BigInt* a = big_of(L); BigInt* b = big_of(R);
        BigInt* q = bigint_divmod(a, b, NULL);
        bigint_free(a); bigint_free(b);
        if (!q) { *err = 1; return NULL; }
        return val_bigint(q);
    }
    if (op[0] == '%' && op[1] == '\0') {
        if (small) {
            if (R->as.integer == 0) { *err = 1; return NULL; }
            if (!(L->as.integer == INT64_MIN && R->as.integer == -1))
                return val_int(L->as.integer % R->as.integer);
        }
        BigInt* a = big_of(L); BigInt* b = big_of(R); BigInt* rem = NULL;
        BigInt* q = bigint_divmod(a, b, &rem);
        bigint_free(a); bigint_free(b); bigint_free(q);
        if (!rem) { *err = 1; return NULL; }
        return val_bigint(rem);
    }
    if (op[0] == '/' && op[1] == '/') {   /* floor division */
        BigInt* a = big_of(L); BigInt* b = big_of(R); BigInt* rem = NULL;
        BigInt* q = bigint_divmod(a, b, &rem);
        if (!q) { bigint_free(a); bigint_free(b); bigint_free(rem); *err = 1; return NULL; }
        /* divmod truncates toward zero; floor adjusts down when signs differ and rem != 0 */
        if (!bigint_is_zero(rem) && (a->sign * b->sign) < 0) {
            BigInt* one = bigint_from_i64(1);
            BigInt* q2 = bigint_sub(q, one);
            bigint_free(one); bigint_free(q); q = q2;
        }
        bigint_free(a); bigint_free(b); bigint_free(rem);
        return val_bigint(q);
    }
    if (op[0] == '*' && op[1] == '*') {   /* exact integer power for non-negative exponent */
        /* exponent must be a non-negative integer that fits in uint64 */
        if (R->type == VAL_INT && R->as.integer >= 0) {
            uint64_t exp = (uint64_t)R->as.integer;
            /* Bound the result size so e.g. `2 ** 1000000000` can't try to build
             * a multi-gigabyte integer and hang.  Estimate result bit-length as
             * exp * bitlen(|base|); if it would exceed ~4M bits (~1.2M digits)
             * fall back to float pow().  |base| in {0,1} never grows. */
            long base_bits;
            if (L->type == VAL_BIGINT) base_bits = (long)L->as.bignum->len * 32;
            else {
                int64_t v = L->as.integer; if (v < 0) v = -v;
                base_bits = 0; while (v > 1) { v >>= 1; base_bits++; }
                base_bits += 1;
            }
            if (base_bits > 1 && exp > 0 &&
                (double)base_bits * (double)exp > 4000000.0)
                return NULL;   /* too large — caller uses float pow() */
            BigInt* base = big_of(L);
            BigInt* p = bigint_pow_u64(base, exp);
            bigint_free(base);
            return val_bigint(p);
        }
        return NULL;   /* fractional/negative exponent -> caller uses float pow() */
    }
    return NULL;
}

/* -----------------------------------------------------------------------
 * try_op_overload — check if 'left' is a struct instance with a special
 * method for operator 'op_name', and if so call it with 'right' as the
 * argument.  Returns NULL (without setting error) if the method is absent,
 * or the result Value* if the call succeeded (or failed with SIG_ERROR).
 * ----------------------------------------------------------------------- */
static Value* try_op_overload(Interpreter* interp, Value* left, Value* right,
                               const char* method_name, int line) {
    if (left->type != VAL_STRUCT_INSTANCE) return NULL;
    Value* mfn = env_get(left->as.instance.methods, method_name);
    if (!mfn || mfn->type != VAL_FUNC) return NULL;
    /* Call method with self=left, other=right */
    Value* args[2] = { left, right };
    int argc = (right != NULL) ? 2 : 1;
    return call_func(interp, mfn, args, argc, line);
}

static Value* eval_binary(Interpreter* interp, ASTNode* node) {
    const char* op = node->as.binary.op;

    /* Short-circuit for "and" / "or" */
    if (strcmp(op, "and") == 0) {
        Value* L = interp_eval(interp, node->as.binary.left);
        if (interp->signal == SIG_ERROR) return NULL;
        if (!val_truthy(L)) { val_release(L); return val_bool(0); }
        val_release(L);
        Value* R = interp_eval(interp, node->as.binary.right);
        if (interp->signal == SIG_ERROR) return NULL;
        int t = val_truthy(R);
        val_release(R);
        return val_bool(t);
    }
    if (strcmp(op, "or") == 0) {
        Value* L = interp_eval(interp, node->as.binary.left);
        if (interp->signal == SIG_ERROR) return NULL;
        if (val_truthy(L)) { val_release(L); return val_bool(1); }
        val_release(L);
        Value* R = interp_eval(interp, node->as.binary.right);
        if (interp->signal == SIG_ERROR) return NULL;
        int t = val_truthy(R);
        val_release(R);
        return val_bool(t);
    }

    Value* L = interp_eval(interp, node->as.binary.left);
    if (interp->signal == SIG_ERROR) return NULL;
    Value* R = interp_eval(interp, node->as.binary.right);
    if (interp->signal == SIG_ERROR) { val_release(L); return NULL; }

    Value* result = NULL;

    /* ---- Specton-specific operators ---- */
    if (strcmp(op, "><") == 0) {
        /* Destructive interference */
        if (L->type != VAL_SPECT || R->type != VAL_SPECT) goto type_err;
        result = val_spect(spect_interfere(L->as.spect, R->as.spect));
    } else if (strcmp(op, "<>") == 0) {
        /* Resonance */
        if (L->type != VAL_SPECT || R->type != VAL_SPECT) goto type_err;
        result = val_spect(spect_resonate(L->as.spect, R->as.spect));
    } else if (strcmp(op, "~>") == 0) {
        /* Collapse: left operand collapsed to int */
        if (L->type != VAL_SPECT) goto type_err;
        result = val_int((int64_t)spect_collapse(L->as.spect));
    } else if (strcmp(op, "<~") == 0) {
        /* Spread: left operand converted to wave */
        if (L->type != VAL_SPECT) goto type_err;
        result = val_spect(spect_to_wave(L->as.spect));
    } else if (strcmp(op, "~=") == 0) {
        if (L->type != VAL_SPECT || R->type != VAL_SPECT) goto type_err;
        result = val_bool(spect_fuzzy_eq(L->as.spect, R->as.spect, 0.1f));
    } else if (strcmp(op, "@") == 0) {
        /* Matrix multiply */
        if (L->type != VAL_MATRIX || R->type != VAL_MATRIX) goto type_err;
        SpectMatrix* m = smat_matmul(L->as.matrix, R->as.matrix);
        if (!m) {
            interp_error(interp, node->line, "matmul: dimension mismatch");
            goto cleanup;
        }
        result = val_matrix(m);

    /* ---- Arithmetic ---- */
    } else if (strcmp(op, "+") == 0) {
        /* Struct operator overload takes priority over generic numeric dispatch */
        if (L->type == VAL_STRUCT_INSTANCE) {
            result = try_op_overload(interp, L, R, "__add__", node->line);
            if (!result && interp->signal != SIG_ERROR) goto type_err;
        } else if (L->type == VAL_SPECT && R->type == VAL_SPECT)
            /* D.9: wave superposition (element-wise add + normalize) */
            result = val_spect(spect_spread(L->as.spect, R->as.spect));
        else if (L->type == VAL_SPECT && (R->type == VAL_INT || R->type == VAL_FLOAT)) {
            uint8_t rv = (uint8_t)(((int64_t)val_to_double(R) % 10 + 10) % 10);
            result = val_spect(spect_add(L->as.spect, spect_fixed(rv)));
        } else if (R->type == VAL_SPECT && (L->type == VAL_INT || L->type == VAL_FLOAT)) {
            uint8_t lv = (uint8_t)(((int64_t)val_to_double(L) % 10 + 10) % 10);
            result = val_spect(spect_add(spect_fixed(lv), R->as.spect));
        } else if (L->type == VAL_STR && R->type == VAL_STR) {
            size_t la = strlen(L->as.string), lb = strlen(R->as.string);
            char* s = (char*)malloc(la + lb + 1);
            memcpy(s, L->as.string, la);
            memcpy(s + la, R->as.string, lb);
            s[la + lb] = '\0';
            result = val_str_own(s);
        } else if (is_intish(L) && is_intish(R)) {
            int e; result = intish_arith("+", L, R, &e);
        }
        else if (L->type == VAL_FLOAT || R->type == VAL_FLOAT)
            result = val_float(val_to_double(L) + val_to_double(R));
        else goto type_err;

    } else if (strcmp(op, "-") == 0) {
        /* Struct operator overload takes priority over generic numeric dispatch */
        if (L->type == VAL_STRUCT_INSTANCE) {
            result = try_op_overload(interp, L, R, "__sub__", node->line);
            if (!result && interp->signal != SIG_ERROR) goto type_err;
        } else if (L->type == VAL_SPECT && R->type == VAL_SPECT)
            /* D.9: wave difference (max(0, a[i]-b[i]) + normalize) */
            result = val_spect(spect_interfere(L->as.spect, R->as.spect));
        else if (L->type == VAL_SPECT && (R->type == VAL_INT || R->type == VAL_FLOAT)) {
            uint8_t rv = (uint8_t)(((int64_t)val_to_double(R) % 10 + 10) % 10);
            result = val_spect(spect_sub(L->as.spect, spect_fixed(rv)));
        } else if (R->type == VAL_SPECT && (L->type == VAL_INT || L->type == VAL_FLOAT)) {
            uint8_t lv = (uint8_t)(((int64_t)val_to_double(L) % 10 + 10) % 10);
            result = val_spect(spect_sub(spect_fixed(lv), R->as.spect));
        } else if (is_intish(L) && is_intish(R)) {
            int e; result = intish_arith("-", L, R, &e);
        }
        else if (L->type == VAL_FLOAT || R->type == VAL_FLOAT)
            result = val_float(val_to_double(L) - val_to_double(R));
        else goto type_err;

    } else if (strcmp(op, "*") == 0) {
        /* Struct operator overload takes priority over generic numeric dispatch */
        if (L->type == VAL_STRUCT_INSTANCE) {
            result = try_op_overload(interp, L, R, "__mul__", node->line);
            if (!result && interp->signal != SIG_ERROR) goto type_err;
        } else if (L->type == VAL_SPECT && R->type == VAL_SPECT)
            /* D.9: element-wise product (wave resonance) */
            result = val_spect(spect_resonate(L->as.spect, R->as.spect));
        else if (L->type == VAL_SPECT && (R->type == VAL_INT || R->type == VAL_FLOAT)) {
            /* D.9: amplify by scalar */
            float factor = (R->type == VAL_FLOAT) ? (float)R->as.number : (float)R->as.integer;
            result = val_spect(spect_amplify(L->as.spect, factor));
        } else if (R->type == VAL_SPECT && (L->type == VAL_INT || L->type == VAL_FLOAT)) {
            /* D.9: amplify by scalar (reversed) */
            float factor = (L->type == VAL_FLOAT) ? (float)L->as.number : (float)L->as.integer;
            result = val_spect(spect_amplify(R->as.spect, factor));
        } else if (is_intish(L) && is_intish(R)) {
            int e; result = intish_arith("*", L, R, &e);
        }
        else if (L->type == VAL_FLOAT || R->type == VAL_FLOAT)
            result = val_float(val_to_double(L) * val_to_double(R));
        else goto type_err;

    } else if (strcmp(op, "/") == 0) {
        /* Struct operator overload takes priority over generic numeric dispatch */
        if (L->type == VAL_STRUCT_INSTANCE) {
            result = try_op_overload(interp, L, R, "__div__", node->line);
            if (!result && interp->signal != SIG_ERROR) goto type_err;
        } else if (L->type == VAL_SPECT && R->type == VAL_SPECT)
            result = val_spect(spect_div(L->as.spect, R->as.spect));
        else if (L->type == VAL_SPECT && (R->type == VAL_INT || R->type == VAL_FLOAT)) {
            uint8_t rv = (uint8_t)(((int64_t)val_to_double(R) % 10 + 10) % 10);
            if (rv == 0) { interp_error(interp, node->line, "division by zero"); goto cleanup; }
            result = val_spect(spect_div(L->as.spect, spect_fixed(rv)));
        } else if (R->type == VAL_SPECT && (L->type == VAL_INT || L->type == VAL_FLOAT)) {
            uint8_t lv = (uint8_t)(((int64_t)val_to_double(L) % 10 + 10) % 10);
            result = val_spect(spect_div(spect_fixed(lv), R->as.spect));
        } else if (is_intish(L) && is_intish(R)) {
            int e; result = intish_arith("/", L, R, &e);
            if (e) { interp_error(interp, node->line, "division by zero"); goto cleanup; }
        } else if ((L->type == VAL_INT || L->type == VAL_FLOAT || L->type == VAL_BIGINT) &&
                 (R->type == VAL_INT || R->type == VAL_FLOAT || R->type == VAL_BIGINT)) {
            double denom = val_to_double(R);
            if (denom == 0.0) {
                interp_error(interp, node->line, "division by zero");
                goto cleanup;
            }
            result = val_float(val_to_double(L) / denom);
        } else goto type_err;

    } else if (strcmp(op, "//") == 0) {
        if (is_intish(L) && is_intish(R)) {
            int e; result = intish_arith("//", L, R, &e);
            if (e) { interp_error(interp, node->line, "division by zero"); val_release(L); val_release(R); return NULL; }
        } else {
            double lf = val_to_double(L);
            double rf = val_to_double(R);
            if (rf == 0.0) { interp_error(interp, node->line, "division by zero"); val_release(L); val_release(R); return NULL; }
            result = val_int((int64_t)floor(lf / rf));
        }

    } else if (strcmp(op, "%") == 0) {
        if (is_intish(L) && is_intish(R)) {
            int e; result = intish_arith("%", L, R, &e);
            if (e) { interp_error(interp, node->line, "modulo by zero"); goto cleanup; }
        } else goto type_err;

    } else if (strcmp(op, "**") == 0) {
        if (L->type == VAL_SPECT && R->type == VAL_SPECT)
            result = val_spect(spect_pow(L->as.spect, R->as.spect));
        else if (is_intish(L) && is_intish(R) &&
                 ((result = intish_arith("**", L, R, &(int){0})) != NULL)) {
            /* exact integer power computed by intish_arith */
        }
        else
            result = val_float(pow(val_to_double(L), val_to_double(R)));

    /* ---- Comparison ---- */
    } else if (strcmp(op, "==") == 0) {
        /* Try __eq__ overload first for struct instances */
        if (L->type == VAL_STRUCT_INSTANCE) {
            Value* ov = try_op_overload(interp, L, R, "__eq__", node->line);
            if (ov) { result = ov; }
            else if (interp->signal != SIG_ERROR) result = val_bool(val_equal(L, R));
        } else {
            result = val_bool(val_equal(L, R));
        }
    } else if (strcmp(op, "!=") == 0) {
        if (L->type == VAL_STRUCT_INSTANCE) {
            Value* ov = try_op_overload(interp, L, R, "__eq__", node->line);
            if (ov) { int b = val_truthy(ov); val_release(ov); result = val_bool(!b); }
            else if (interp->signal != SIG_ERROR) result = val_bool(!val_equal(L, R));
        } else {
            result = val_bool(!val_equal(L, R));
        }
    } else if (strcmp(op, "<") == 0) {
        if (L->type == VAL_STR && R->type == VAL_STR)
            result = val_bool(strcmp(L->as.string, R->as.string) < 0);
        else if (L->type == VAL_SPECT && R->type == VAL_SPECT)
            result = val_bool(spect_lt(L->as.spect, R->as.spect));
        else if (L->type == VAL_STRUCT_INSTANCE) {
            result = try_op_overload(interp, L, R, "__lt__", node->line);
            if (!result && interp->signal != SIG_ERROR) result = val_bool(val_to_double(L) < val_to_double(R));
        } else if (is_intish(L) && is_intish(R))
            result = val_bool(intish_cmp(L, R) < 0);
        else
            result = val_bool(val_to_double(L) < val_to_double(R));
    } else if (strcmp(op, ">") == 0) {
        if (L->type == VAL_STR && R->type == VAL_STR)
            result = val_bool(strcmp(L->as.string, R->as.string) > 0);
        else if (L->type == VAL_SPECT && R->type == VAL_SPECT)
            result = val_bool(spect_gt(L->as.spect, R->as.spect));
        else if (L->type == VAL_STRUCT_INSTANCE) {
            result = try_op_overload(interp, L, R, "__gt__", node->line);
            if (!result && interp->signal != SIG_ERROR) result = val_bool(val_to_double(L) > val_to_double(R));
        } else if (is_intish(L) && is_intish(R))
            result = val_bool(intish_cmp(L, R) > 0);
        else
            result = val_bool(val_to_double(L) > val_to_double(R));
    } else if (strcmp(op, "<=") == 0) {
        if (L->type == VAL_STR && R->type == VAL_STR)
            result = val_bool(strcmp(L->as.string, R->as.string) <= 0);
        else if (L->type == VAL_SPECT && R->type == VAL_SPECT)
            result = val_bool(!spect_gt(L->as.spect, R->as.spect));
        else if (L->type == VAL_STRUCT_INSTANCE) {
            result = try_op_overload(interp, L, R, "__le__", node->line);
            if (!result && interp->signal != SIG_ERROR)
                result = val_bool(val_to_double(L) <= val_to_double(R));
        } else if (is_intish(L) && is_intish(R))
            result = val_bool(intish_cmp(L, R) <= 0);
        else
            result = val_bool(val_to_double(L) <= val_to_double(R));
    } else if (strcmp(op, ">=") == 0) {
        if (L->type == VAL_STR && R->type == VAL_STR)
            result = val_bool(strcmp(L->as.string, R->as.string) >= 0);
        else if (L->type == VAL_SPECT && R->type == VAL_SPECT)
            result = val_bool(!spect_lt(L->as.spect, R->as.spect));
        else if (L->type == VAL_STRUCT_INSTANCE) {
            result = try_op_overload(interp, L, R, "__ge__", node->line);
            if (!result && interp->signal != SIG_ERROR)
                result = val_bool(val_to_double(L) >= val_to_double(R));
        } else if (is_intish(L) && is_intish(R))
            result = val_bool(intish_cmp(L, R) >= 0);
        else
            result = val_bool(val_to_double(L) >= val_to_double(R));

    } else if (strcmp(op, "in") == 0) {
        int found = 0;
        if (R->type == VAL_STR && L->type == VAL_STR) {
            found = (strstr(R->as.string, L->as.string) != NULL);
        } else if (R->type == VAL_LIST) {
            found = val_list_contains(R, L);
        } else if (R->type == VAL_MAP) {
            char* k = val_to_string(L); found = val_map_has(R, k); free(k);
        }
        result = val_bool(found);
    } else if (strcmp(op, "ni") == 0) {   /* not in */
        int found = 0;
        if (R->type == VAL_STR && L->type == VAL_STR) {
            found = (strstr(R->as.string, L->as.string) != NULL);
        } else if (R->type == VAL_LIST) {
            found = val_list_contains(R, L);
        } else if (R->type == VAL_MAP) {
            char* k = val_to_string(L); found = val_map_has(R, k); free(k);
        }
        result = val_bool(!found);
    } else if (strcmp(op, "is") == 0) {
        /* Identity: both null, or same bool, or same int */
        int same = 0;
        if (L->type == VAL_NULL && R->type == VAL_NULL) same = 1;
        else if (L->type == VAL_BOOL && R->type == VAL_BOOL) same = (L->as.boolean == R->as.boolean);
        else if (L->type == VAL_INT  && R->type == VAL_INT)  same = (L->as.integer == R->as.integer);
        else if (L->type == R->type && L == R) same = 1;
        result = val_bool(same);
    } else if (strcmp(op, "isn") == 0) {  /* is not */
        int same = 0;
        if (L->type == VAL_NULL && R->type == VAL_NULL) same = 1;
        else if (L->type == VAL_BOOL && R->type == VAL_BOOL) same = (L->as.boolean == R->as.boolean);
        else if (L->type == VAL_INT  && R->type == VAL_INT)  same = (L->as.integer == R->as.integer);
        else if (L->type == R->type && L == R) same = 1;
        result = val_bool(!same);
    } else {
        interp_error(interp, node->line, "unknown binary operator '%s'", op);
        goto cleanup;
    }

    val_release(L);
    val_release(R);
    return result;

type_err:
    interp_error(interp, node->line,
        "operator '%s': type mismatch (%s, %s)",
        op, val_type_name(L->type), val_type_name(R->type));
cleanup:
    val_release(L);
    val_release(R);
    return NULL;
}

/* =========================================================================
 * eval_unary
 * ====================================================================== */

static Value* eval_unary(Interpreter* interp, ASTNode* node) {
    const char* op = node->as.unary.op;
    Value* operand = interp_eval(interp, node->as.unary.operand);
    if (interp->signal == SIG_ERROR) return NULL;

    Value* result = NULL;

    if (strcmp(op, "-") == 0) {
        if (operand->type == VAL_SPECT)
            result = val_spect(spect_invert(operand->as.spect));
        else if (operand->type == VAL_INT) {
            /* -INT64_MIN overflows int64 — promote to bignum so it stays exact */
            if (operand->as.integer == INT64_MIN) {
                BigInt* a = bigint_from_i64(operand->as.integer);
                BigInt* n = bigint_neg(a);
                bigint_free(a);
                result = val_bigint(n);
            } else result = val_int(-operand->as.integer);
        }
        else if (operand->type == VAL_BIGINT)
            result = val_bigint(bigint_neg(operand->as.bignum));
        else if (operand->type == VAL_FLOAT)
            result = val_float(-operand->as.number);
        else {
            interp_error(interp, node->line,
                "unary '-' not supported for %s", val_type_name(operand->type));
        }
    } else if (strcmp(op, "not") == 0) {
        result = val_bool(!val_truthy(operand));
    } else if (strcmp(op, "?") == 0) {
        if (operand->type == VAL_SPECT) {
            /* Specton observe: collapse to deterministic int */
            result = val_int((int64_t)spect_observe(operand->as.spect));
        } else if (operand->type == VAL_MAP) {
            /* Result propagation: ok(v)? → v; err(e)? → propagate error */
            Value* ok_flag = val_map_get(operand, "__ok__");
            if (ok_flag && ok_flag->type == VAL_BOOL) {
                if (ok_flag->as.boolean) {
                    /* ok(v)? → unwrap inner value */
                    Value* inner = val_map_get(operand, "value");
                    result = inner ? val_retain(inner) : val_null();
                } else {
                    /* err(e)? → propagate: set SIG_RETURN with the error map */
                    interp->signal      = SIG_RETURN;
                    interp->return_val  = val_retain(operand);
                    val_release(operand);
                    return NULL;
                }
            } else {
                interp_error(interp, node->line,
                    "observe '?' on map requires a result map (ok/err), "
                    "got a plain map");
            }
        } else {
            interp_error(interp, node->line,
                "observe '?' requires Specton or result operand, got %s",
                val_type_name(operand->type));
        }
    } else if (strcmp(op, "~>") == 0) {
        /* Postfix collapse: Specton → int */
        if (operand->type != VAL_SPECT) {
            interp_error(interp, node->line,
                "collapse '~>' requires Specton operand, got %s",
                val_type_name(operand->type));
        } else {
            result = val_int((int64_t)spect_collapse(operand->as.spect));
        }
    } else if (strcmp(op, "<~") == 0) {
        /* Postfix spread: Specton → wave Specton */
        if (operand->type != VAL_SPECT) {
            interp_error(interp, node->line,
                "spread '<~' requires Specton operand, got %s",
                val_type_name(operand->type));
        } else {
            result = val_spect(spect_to_wave(operand->as.spect));
        }
    } else {
        interp_error(interp, node->line, "unknown unary operator '%s'", op);
    }

    val_release(operand);
    return result;
}

/* =========================================================================
 * eval_call
 * ====================================================================== */

static Value* eval_call(Interpreter* interp, ASTNode* node) {
    Value* callee = interp_eval(interp, node->as.call.callee);
    if (interp->signal == SIG_ERROR) return NULL;

    NodeList* arg_nodes = &node->as.call.args;

    /* Check for any spread args — if so, build expanded args list */
    int has_spread = 0;
    for (int i = 0; i < arg_nodes->count; i++) {
        if (arg_nodes->items[i]->kind == ND_SPREAD_ARG) { has_spread = 1; break; }
    }

    int argc = 0;
    Value** args = NULL;

    if (has_spread) {
        /* Two-pass: first evaluate all, expanding spreads, then build final array */
        /* Use a growable temp array */
        int cap = arg_nodes->count * 4 + 8;
        Value** tmp = (Value**)malloc((size_t)cap * sizeof(Value*));
        if (!tmp) { val_release(callee); return val_null(); }

        for (int i = 0; i < arg_nodes->count; i++) {
            ASTNode* anode = arg_nodes->items[i];
            if (anode->kind == ND_SPREAD_ARG) {
                Value* sv = interp_eval(interp, anode->as.spread_arg.expr);
                if (interp->signal == SIG_ERROR) {
                    for (int j = 0; j < argc; j++) val_release(tmp[j]);
                    free(tmp); val_release(callee); return NULL;
                }
                if (sv->type == VAL_LIST) {
                    SpectList* lst = sv->as.list;
                    for (int k = 0; k < lst->length; k++) {
                        if (argc >= cap) { cap *= 2; Value** nt = (Value**)realloc(tmp, (size_t)cap * sizeof(Value*)); if (nt) tmp = nt; }
                        tmp[argc++] = val_retain(lst->items[k]);
                    }
                    val_release(sv);
                } else if (sv->type == VAL_MAP && anode->as.spread_arg.double_star) {
                    /* **map: iterate values in order */
                    /* We don't have a map iterator, so use val_map_keys */
                    Value* keys = val_map_keys(sv);
                    if (keys && keys->type == VAL_LIST) {
                        for (int k = 0; k < keys->as.list->length; k++) {
                            Value* kv = keys->as.list->items[k];
                            char* ks = val_to_string(kv);
                            Value* vv = val_map_get(sv, ks);
                            free(ks);
                            if (argc >= cap) { cap *= 2; Value** nt = (Value**)realloc(tmp, (size_t)cap * sizeof(Value*)); if (nt) tmp = nt; }
                            tmp[argc++] = vv ? val_retain(vv) : val_null();
                        }
                        val_release(keys);
                    }
                    val_release(sv);
                } else {
                    /* fallback: treat as single arg */
                    if (argc >= cap) { cap *= 2; Value** nt = (Value**)realloc(tmp, (size_t)cap * sizeof(Value*)); if (nt) tmp = nt; }
                    tmp[argc++] = sv;
                }
            } else {
                Value* v = interp_eval(interp, anode);
                if (interp->signal == SIG_ERROR) {
                    for (int j = 0; j < argc; j++) val_release(tmp[j]);
                    free(tmp); val_release(callee); return NULL;
                }
                if (argc >= cap) { cap *= 2; Value** nt = (Value**)realloc(tmp, (size_t)cap * sizeof(Value*)); if (nt) tmp = nt; }
                tmp[argc++] = v;
            }
        }
        args = tmp;
    } else {
        argc = arg_nodes->count;
        args = (argc > 0) ? (Value**)calloc((size_t)argc, sizeof(Value*)) : NULL;
        for (int i = 0; i < argc; i++) {
            args[i] = interp_eval(interp, arg_nodes->items[i]);
            if (interp->signal == SIG_ERROR) {
                for (int j = 0; j < i; j++) val_release(args[j]);
                free(args);
                val_release(callee);
                return NULL;
            }
        }
    }

    Value* result = NULL;
    if (callee->type == VAL_NATIVE) {
        /* Capability check — refuse the call if its tagged capability isn't
         * in the active set.  Untagged natives are treated as pure / always
         * allowed (math, len, tostr, list/dict constructors, regex, etc.).  */
        if (!cap_set_allows_native(&interp->caps, callee->as.native)) {
            const char* nm = (node->as.call.callee->kind == ND_IDENT)
                           ? node->as.call.callee->as.ident.name : "<native>";
            const char* needed = cap_of(callee->as.native);
            interp_error(interp, node->line,
                "capability '%s' required for '%s' but not granted "
                "[medic-pathology: capability_violation]",
                needed ? needed : "(unknown)", nm);
            for (int i = 0; i < argc; i++) val_release(args[i]);
            free(args);              /* was leaked on this error path */
            val_release(callee);     /* was leaked on this error path */
            return NULL;
        }
        /* If this is a struct constructor, look up its StructCtx by name before
         * calling, so struct_constructor can find the right context. */
        if (callee->as.native == struct_constructor &&
            node->as.call.callee->kind == ND_IDENT)
        {
            const char* sname = node->as.call.callee->as.ident.name;
            g_active_ctor_ctx = struct_ctx_by_name(sname);
        }
        /* If this is an enum variant constructor (Shape.Circle(r)), look up
         * its EnumVariantCtx before calling. */
        if (callee->as.native == enum_variant_constructor &&
            node->as.call.callee->kind == ND_ATTRIBUTE)
        {
            /* callee node is  EnumName.VariantName */
            ASTNode* attr_node = node->as.call.callee;
            if (attr_node->as.attribute.obj->kind == ND_IDENT) {
                char key[128];
                snprintf(key, sizeof(key), "%s.%s",
                         attr_node->as.attribute.obj->as.ident.name,
                         attr_node->as.attribute.attr);
                g_active_enum_ctx = enum_variant_ctx_by_key(key);
            }
        }
        result = callee->as.native(interp, args, argc);
        g_active_ctor_ctx = NULL; /* reset after call */
        g_active_enum_ctx = NULL; /* reset after call */
    } else if (callee->type == VAL_FUNC) {
        int is_async_call = callee->as.func.is_async;
        result = call_func(interp, callee, args, argc, node->line);
        /* Async functions wrap their result in a Future map */
        if (is_async_call && result && interp->signal != SIG_ERROR) {
            Value* future = val_map_new();
            val_map_set_own(future, "__type__", val_str("Future"));
            val_map_set(future, "__value__", result);
            val_release(result);
            result = future;
        }
    } else {
        interp_error(interp, node->line,
            "cannot call value of type %s", val_type_name(callee->type));
    }

    for (int i = 0; i < argc; i++) val_release(args[i]);
    free(args);
    val_release(callee);
    return result;
}

/* =========================================================================
 * dispatch_spectonfield_method — D.7 SpectonField method dispatcher
 *
 * Called from eval_method_call when obj.__type__ == "SpectonField".
 * Cells stored as VAL_LIST of VAL_SPECT under "__cells__".
 * Width in "__w__", height in "__h__".
 * ====================================================================== */

/* Helper macro for SpectonField arg extraction — local use only */
#define SF_ARG_INT(i) \
    (args[i]->type == VAL_INT   ? (int)args[i]->as.integer   \
   : args[i]->type == VAL_FLOAT ? (int)args[i]->as.number    \
   : args[i]->type == VAL_SPECT ? (int)spect_collapse(args[i]->as.spect) \
   : 0)

static Value* dispatch_spectonfield_method(Interpreter* interp, Value* obj,
                                            const char* method,
                                            Value** args, int argc) {
    Value* vw_val = val_map_get(obj, "__w__");
    Value* vh_val = val_map_get(obj, "__h__");
    Value* cells  = val_map_get(obj, "__cells__");

    int w = (vw_val && vw_val->type == VAL_INT) ? (int)vw_val->as.integer : 1;
    int h = (vh_val && vh_val->type == VAL_INT) ? (int)vh_val->as.integer : 1;

    if (!cells || cells->type != VAL_LIST) {
        /* Repair: create an empty cells list */
        Value* nc = val_list_new();
        val_map_set(obj, "__cells__", nc);
        val_release(nc);
        cells = val_map_get(obj, "__cells__");
    }
    SpectList* lst = cells->as.list;

    /* field.width() */
    if (strcmp(method, "width") == 0) {
        return val_int((int64_t)w);
    }

    /* field.height() */
    if (strcmp(method, "height") == 0) {
        return val_int((int64_t)h);
    }

    /* field.size() */
    if (strcmp(method, "size") == 0) {
        return val_int((int64_t)(w * h));
    }

    /* field.get(i) or field.get(x, y) */
    if (strcmp(method, "get") == 0) {
        int idx = -1;
        if (argc == 1) {
            idx = SF_ARG_INT(0);
        } else if (argc >= 2) {
            int x = SF_ARG_INT(0);
            int y = SF_ARG_INT(1);
            idx = y * w + x;
        }
        if (idx < 0 || idx >= lst->length) {
            interp_error(interp, 0, "SpectonField.get: index %d out of bounds (size %d)", idx, lst->length);
            return NULL;
        }
        Value* cell = lst->items[idx];
        return cell ? val_retain(cell) : val_null();
    }

    /* field.set(i, val) or field.set(x, y, val) */
    if (strcmp(method, "set") == 0) {
        int idx = -1;
        Value* new_val = NULL;
        if (argc == 2) {
            idx = SF_ARG_INT(0);
            new_val = args[1];
        } else if (argc >= 3) {
            int x = SF_ARG_INT(0);
            int y = SF_ARG_INT(1);
            idx = y * w + x;
            new_val = args[2];
        } else {
            interp_error(interp, 0, "SpectonField.set: wrong number of args");
            return NULL;
        }
        if (idx < 0 || idx >= lst->length) {
            interp_error(interp, 0, "SpectonField.set: index %d out of bounds (size %d)", idx, lst->length);
            return NULL;
        }
        if (new_val->type != VAL_SPECT) {
            interp_error(interp, 0, "SpectonField.set: value must be a Specton");
            return NULL;
        }
        val_release(lst->items[idx]);
        lst->items[idx] = val_retain(new_val);
        return val_null();
    }

    /* field.observe_all() — collapse all Wave Spectons in-place */
    if (strcmp(method, "observe_all") == 0) {
        for (int i = 0; i < lst->length; i++) {
            Value* cell = lst->items[i];
            if (cell && cell->type == VAL_SPECT &&
                cell->as.spect.mode == SPECT_WAVE) {
                uint8_t observed = spect_observe(cell->as.spect);
                Value* fixed_cell = val_spect(spect_fixed(observed));
                val_release(lst->items[i]);
                lst->items[i] = fixed_cell;
            }
        }
        return val_null();
    }

    /* field.map_inplace(fn) — apply fn(cell) to each cell, replace in-place */
    if (strcmp(method, "map_inplace") == 0) {
        if (argc < 1 || (args[0]->type != VAL_NATIVE && args[0]->type != VAL_FUNC)) {
            interp_error(interp, 0, "SpectonField.map_inplace: argument must be a function");
            return NULL;
        }
        Value* fn = args[0];
        for (int i = 0; i < lst->length; i++) {
            Value* cell = lst->items[i];
            Value* result_cell = NULL;
            if (fn->type == VAL_NATIVE) {
                result_cell = fn->as.native(interp, &cell, 1);
            } else {
                result_cell = call_func(interp, fn, &cell, 1, 0);
            }
            if (!result_cell || interp->signal == SIG_ERROR) return NULL;
            if (result_cell->type != VAL_SPECT) {
                val_release(result_cell);
                continue;
            }
            val_release(lst->items[i]);
            lst->items[i] = result_cell;
        }
        return val_null();
    }

    /* field.entropy_sum() */
    if (strcmp(method, "entropy_sum") == 0) {
        double sum = 0.0;
        for (int i = 0; i < lst->length; i++) {
            Value* cell = lst->items[i];
            if (cell && cell->type == VAL_SPECT) {
                sum += (double)spect_entropy(cell->as.spect);
            }
        }
        return val_float(sum);
    }

    /* field.peak_list() */
    if (strcmp(method, "peak_list") == 0) {
        Value* result = val_list_new();
        for (int i = 0; i < lst->length; i++) {
            Value* cell = lst->items[i];
            Value* pk = NULL;
            if (cell && cell->type == VAL_SPECT) {
                pk = val_int((int64_t)spect_peak(cell->as.spect));
            } else {
                pk = val_int(0);
            }
            val_list_append(result, pk);
            val_release(pk);
        }
        return result;
    }

    /* field.serialize() — emit JSON-ish string */
    if (strcmp(method, "serialize") == 0) {
        /* Estimate buffer size: each cell ~100 chars for wave */
        size_t cap = 64 + (size_t)lst->length * 160;
        char* buf = (char*)malloc(cap);
        if (!buf) return val_str("{}");
        int pos = 0;
        pos += snprintf(buf + pos, cap - (size_t)pos,
                        "{\"w\":%d,\"h\":%d,\"cells\":[", w, h);
        for (int i = 0; i < lst->length; i++) {
            Value* cell = lst->items[i];
            if (i > 0 && pos < (int)cap - 1) buf[pos++] = ',';
            if (!cell || cell->type != VAL_SPECT) {
                pos += snprintf(buf + pos, cap - (size_t)pos,
                                "{\"mode\":\"fixed\",\"val\":0}");
                continue;
            }
            Specton sp = cell->as.spect;
            if (sp.mode == SPECT_FIXED) {
                pos += snprintf(buf + pos, cap - (size_t)pos,
                                "{\"mode\":\"fixed\",\"val\":%d}",
                                (int)sp.data.fixed_val);
            } else if (sp.mode == SPECT_RANGE) {
                pos += snprintf(buf + pos, cap - (size_t)pos,
                                "{\"mode\":\"range\",\"lo\":%d,\"hi\":%d}",
                                (int)sp.data.range.lo, (int)sp.data.range.hi);
            } else {
                /* WAVE */
                pos += snprintf(buf + pos, cap - (size_t)pos, "{\"mode\":\"wave\",\"weights\":[");
                for (int wi = 0; wi < SPECT_STATES; wi++) {
                    if (wi > 0) { if (pos < (int)cap - 1) buf[pos++] = ','; }
                    pos += snprintf(buf + pos, cap - (size_t)pos,
                                    "%.6f", (double)sp.data.wave[wi]);
                }
                pos += snprintf(buf + pos, cap - (size_t)pos, "]}");
            }
        }
        if (pos < (int)cap - 1) buf[pos++] = ']';
        if (pos < (int)cap - 1) buf[pos++] = '}';
        if (pos < (int)cap)     buf[pos]   = '\0';
        else buf[cap - 1] = '\0';
        return val_str_own(buf);
    }

    /* field.replicate(agent_id) */
    if (strcmp(method, "replicate") == 0) {
        const char* agent_id = "unknown";
        if (argc >= 1 && args[0]->type == VAL_STR && args[0]->as.string)
            agent_id = args[0]->as.string;
        printf("[SpectonField] replicating to %s (stub)\n", agent_id);
        return val_retain(obj);
    }

    /* field.broadcast() */
    if (strcmp(method, "broadcast") == 0) {
        printf("[SpectonField] broadcasting to all agents (stub)\n");
        return val_retain(obj);
    }

    interp_error(interp, 0, "SpectonField has no method '%s'", method);
    return NULL;
}
#undef SF_ARG_INT

/* =========================================================================
 * dispatch_spectondb_method — D.12 SpectonDB method dispatcher
 *
 * Called from eval_method_call when obj.__type__ == "SpectonDB".
 * All methods operate on obj's "__store__" sub-map (VAL_MAP of
 * string keys -> VAL_SPECT values).
 * ====================================================================== */

static Value* dispatch_spectondb_method(Interpreter* interp, Value* obj,
                                         const char* method,
                                         Value** args, int argc) {
    Value* store = val_map_get(obj, "__store__");
    if (!store || store->type != VAL_MAP) {
        /* Repair: create an empty store */
        Value* new_store = val_map_new();
        val_map_set(obj, "__store__", new_store);
        val_release(new_store);
        store = val_map_get(obj, "__store__");
    }

    /* db.set(key, specton) */
    if (strcmp(method, "set") == 0) {
        if (argc < 2) {
            interp_error(interp, 0, "SpectonDB.set(key, specton) needs 2 args");
            return NULL;
        }
        if (args[0]->type != VAL_STR) {
            interp_error(interp, 0, "SpectonDB.set: key must be a string");
            return NULL;
        }
        if (args[1]->type != VAL_SPECT) {
            interp_error(interp, 0, "SpectonDB.set: value must be a Specton");
            return NULL;
        }
        val_map_set(store, args[0]->as.string, args[1]);
        return val_null();
    }

    /* db.get(key) -> VAL_SPECT or null */
    if (strcmp(method, "get") == 0) {
        if (argc < 1) return val_null();
        if (args[0]->type != VAL_STR) return val_null();
        Value* v = val_map_get(store, args[0]->as.string);
        return v ? val_retain(v) : val_null();
    }

    /* db.sample(key) -> VAL_SPECT (FIXED, observed from distribution) */
    if (strcmp(method, "sample") == 0) {
        if (argc < 1) return val_null();
        if (args[0]->type != VAL_STR) return val_null();
        Value* v = val_map_get(store, args[0]->as.string);
        if (!v || v->type != VAL_SPECT) return val_null();
        uint8_t observed = spect_observe(v->as.spect);
        return val_spect(spect_fixed(observed));
    }

    /* db.update(key, new_evidence) — Bayesian fusion */
    if (strcmp(method, "update") == 0) {
        if (argc < 2) {
            interp_error(interp, 0, "SpectonDB.update(key, evidence) needs 2 args");
            return NULL;
        }
        if (args[0]->type != VAL_STR) {
            interp_error(interp, 0, "SpectonDB.update: key must be a string");
            return NULL;
        }
        if (args[1]->type != VAL_SPECT) {
            interp_error(interp, 0, "SpectonDB.update: evidence must be a Specton");
            return NULL;
        }
        Value* existing = val_map_get(store, args[0]->as.string);
        if (!existing || existing->type != VAL_SPECT) {
            /* No prior: just store the evidence directly */
            val_map_set(store, args[0]->as.string, args[1]);
            return val_null();
        }
        /* Bayesian fusion: element-wise multiply, then normalize */
        Specton prior    = spect_to_wave(existing->as.spect);
        Specton evidence = spect_to_wave(args[1]->as.spect);
        float fused[SPECT_STATES];
        float sum = 0.0f;
        for (int i = 0; i < SPECT_STATES; i++) {
            fused[i] = spect_weight_at(prior, (uint8_t)i)
                     * spect_weight_at(evidence, (uint8_t)i);
            sum += fused[i];
        }
        if (sum <= 0.0f) {
            /* Degenerate: fall back to uniform */
            for (int i = 0; i < SPECT_STATES; i++) fused[i] = 0.1f;
        } else {
            for (int i = 0; i < SPECT_STATES; i++) fused[i] /= sum;
        }
        Value* updated = val_spect(spect_wave(fused));
        val_map_set(store, args[0]->as.string, updated);
        val_release(updated);
        return val_null();
    }

    /* db.has(key) -> bool */
    if (strcmp(method, "has") == 0) {
        if (argc < 1) return val_bool(0);
        if (args[0]->type != VAL_STR) return val_bool(0);
        return val_bool(val_map_has(store, args[0]->as.string));
    }

    /* db.delete(key) */
    if (strcmp(method, "delete") == 0) {
        if (argc < 1) return val_null();
        if (args[0]->type != VAL_STR) return val_null();
        val_map_delete(store, args[0]->as.string);
        return val_null();
    }

    /* db.keys() -> VAL_LIST of VAL_STR */
    if (strcmp(method, "keys") == 0) {
        return val_map_keys(store);
    }

    /* db.len() -> int */
    if (strcmp(method, "len") == 0) {
        return val_int((int64_t)val_map_len(store));
    }

    /* db.clear() */
    if (strcmp(method, "clear") == 0) {
        Value* new_store = val_map_new();
        val_map_set(obj, "__store__", new_store);
        val_release(new_store);
        return val_null();
    }

    interp_error(interp, 0, "SpectonDB has no method '%s'", method);
    return NULL;
}

/* =========================================================================
 * eval_method_call
 * ====================================================================== */

static Value* eval_method_call(Interpreter* interp, ASTNode* node) {
    Value* obj = interp_eval(interp, node->as.method_call.obj);
    if (interp->signal == SIG_ERROR) return NULL;

    const char* method = node->as.method_call.method;
    NodeList*   arg_nodes = &node->as.method_call.args;
    int argc = arg_nodes->count;

    Value** args = (argc > 0) ? (Value**)calloc(argc, sizeof(Value*)) : NULL;
    for (int i = 0; i < argc; i++) {
        args[i] = interp_eval(interp, arg_nodes->items[i]);
        if (interp->signal == SIG_ERROR) {
            for (int j = 0; j < i; j++) val_release(args[j]);
            free(args); val_release(obj);
            return NULL;
        }
    }

    Value* result = NULL;

    /* ---- Specton methods ---- */
    if (obj->type == VAL_SPECT) {
        Specton s = obj->as.spect;

        if (strcmp(method, "collapse") == 0) {
            uint8_t collapsed_val = spect_collapse(s);
            result = val_int((int64_t)collapsed_val);
            /* D.10: propagate entanglement — if this Specton has a registered ID,
             * update self to FIXED in env and force-collapse the partner too. */
            if (s.id > 0) {
                /* Update self to FIXED in current env */
                for (int bi = 0; bi < ENV_BUCKETS; bi++) {
                    for (EnvEntry* ee = interp->current_env->buckets[bi]; ee; ee = ee->next) {
                        if (ee->val && ee->val->type == VAL_SPECT && ee->val->as.spect.id == s.id) {
                            Specton fs = spect_fixed(collapsed_val);
                            fs.id = s.id;
                            Value* nv = val_spect(fs);
                            val_release(ee->val);
                            ee->val = nv;
                        }
                    }
                }
                /* Find partner ID and collapse it too (perfect correlation) */
                int partner_id = spect_entangle_partner(s.id);
                if (partner_id > 0) {
                    Env* search_envs[2] = { interp->current_env, interp->globals };
                    for (int ei = 0; ei < 2; ei++) {
                        if (!search_envs[ei]) continue;
                        for (int bi = 0; bi < ENV_BUCKETS; bi++) {
                            for (EnvEntry* ee = search_envs[ei]->buckets[bi]; ee; ee = ee->next) {
                                if (ee->val && ee->val->type == VAL_SPECT &&
                                    ee->val->as.spect.id == partner_id) {
                                    Specton fp = spect_fixed(collapsed_val);
                                    fp.id = partner_id;
                                    Value* nv = val_spect(fp);
                                    val_release(ee->val);
                                    ee->val = nv;
                                }
                            }
                        }
                    }
                }
            }
        } else if (strcmp(method, "observe") == 0) {
            result = val_int((int64_t)spect_observe(s));
        } else if (strcmp(method, "peak") == 0) {
            result = val_int((int64_t)spect_peak(s));
        } else if (strcmp(method, "entropy") == 0) {
            result = val_float((double)spect_entropy(s));
        } else if (strcmp(method, "normalize") == 0) {
            result = val_spect(spect_normalize(s));
        } else if (strcmp(method, "amplify") == 0) {
            if (argc < 1) { interp_error(interp, node->line, "amplify() needs 1 arg"); goto mc_done; }
            result = val_spect(spect_amplify(s, (float)val_to_double(args[0])));
        } else if (strcmp(method, "attenuate") == 0) {
            if (argc < 1) { interp_error(interp, node->line, "attenuate() needs 1 arg"); goto mc_done; }
            result = val_spect(spect_attenuate(s, (float)val_to_double(args[0])));
        } else if (strcmp(method, "invert") == 0) {
            result = val_spect(spect_invert(s));
        } else if (strcmp(method, "to_wave") == 0) {
            result = val_spect(spect_to_wave(s));
        } else if (strcmp(method, "to_fixed") == 0) {
            result = val_spect(spect_to_fixed(s));
        } else if (strcmp(method, "spread") == 0) {
            if (argc < 1) { interp_error(interp, node->line, "spread() needs 1 arg"); goto mc_done; }
            if (args[0]->type != VAL_SPECT) { interp_error(interp, node->line, "spread() arg must be Specton"); goto mc_done; }
            result = val_spect(spect_spread(s, args[0]->as.spect));
        } else if (strcmp(method, "interfere") == 0) {
            if (argc < 1) { interp_error(interp, node->line, "interfere() needs 1 arg"); goto mc_done; }
            if (args[0]->type != VAL_SPECT) { interp_error(interp, node->line, "interfere() arg must be Specton"); goto mc_done; }
            result = val_spect(spect_interfere(s, args[0]->as.spect));
        } else if (strcmp(method, "resonate") == 0) {
            if (argc < 1) { interp_error(interp, node->line, "resonate() needs 1 arg"); goto mc_done; }
            if (args[0]->type != VAL_SPECT) { interp_error(interp, node->line, "resonate() arg must be Specton"); goto mc_done; }
            result = val_spect(spect_resonate(s, args[0]->as.spect));
        } else if (strcmp(method, "weight_at") == 0) {
            if (argc < 1) { interp_error(interp, node->line, "weight_at() needs 1 arg"); goto mc_done; }
            result = val_float((double)spect_weight_at(s, (uint8_t)val_to_int(args[0])));
        } else if (strcmp(method, "print") == 0) {
            spect_print(s);
            result = val_null();
        } else if (strcmp(method, "print_wave") == 0) {
            spect_print_wave(s);
            result = val_null();
        } else if (strcmp(method, "println") == 0) {
            spect_println(s);
            result = val_null();
        } else if (strcmp(method, "states") == 0) {
            /* wave_for calls .states() — just return self; loop handles iteration */
            result = val_spect(s);
        } else if (strcmp(method, "collapse") == 0) {
            /* collapse() → int (highest-weight state) */
            result = val_int((int64_t)spect_collapse(s));
        } else if (strcmp(method, "observe") == 0) {
            /* observe() → int (probabilistically sampled state) */
            result = val_int((int64_t)spect_observe(s));
        } else if (strcmp(method, "sample") == 0) {
            /* sample() — alias for observe() */
            result = val_int((int64_t)spect_observe(s));
        } else if (strcmp(method, "mode") == 0) {
            /* mode() → "fixed" | "range" | "wave" */
            if (spect_is_fixed(s))      result = val_str("fixed");
            else if (spect_is_range(s)) result = val_str("range");
            else                        result = val_str("wave");
        } else if (strcmp(method, "is_fixed") == 0) {
            result = val_bool(spect_is_fixed(s));
        } else if (strcmp(method, "is_range") == 0) {
            result = val_bool(spect_is_range(s));
        } else if (strcmp(method, "is_wave") == 0) {
            result = val_bool(spect_is_wave(s));
        } else if (strcmp(method, "is_certain") == 0) {
            result = val_bool(spect_is_certain(s));
        } else if (strcmp(method, "fuzz") == 0) {
            /* fuzz(radius=1) — convert to wave, spreading weight across nearby states */
            float radius = (argc >= 1) ? (float)val_to_double(args[0]) : 1.0f;
            /* Build a wave: each state gets weight based on distance from peak */
            uint8_t center = spect_collapse(s);
            float weights[10] = {0};
            float sum = 0.0f;
            for (int i = 0; i < 10; i++) {
                float dist = (float)(i > center ? i - center : center - i);
                float w = expf(-0.5f * (dist / (radius > 0.01f ? radius : 0.01f))
                               * (dist / (radius > 0.01f ? radius : 0.01f)));
                weights[i] = w;
                sum += w;
            }
            if (sum > 0.0f) for (int i = 0; i < 10; i++) weights[i] /= sum;
            result = val_spect(spect_wave(weights));
        } else if (strcmp(method, "clamp") == 0) {
            /* clamp(lo, hi) — zero out all wave weights outside [lo, hi] and renormalize */
            if (argc < 2) { interp_error(interp, node->line, "clamp() needs lo, hi args"); goto mc_done; }
            int lo = (int)val_to_int(args[0]);
            int hi = (int)val_to_int(args[1]);
            Specton ws = spect_to_wave(s);
            float weights[10];
            for (int i = 0; i < 10; i++)
                weights[i] = (i >= lo && i <= hi) ? spect_weight_at(ws, (uint8_t)i) : 0.0f;
            result = val_spect(spect_wave_normalized(weights));
        } else if (strcmp(method, "superpose") == 0) {
            /* superpose(other) — average two wave Spectons element-wise */
            if (argc < 1 || args[0]->type != VAL_SPECT) {
                interp_error(interp, node->line, "superpose() needs a Specton arg");
                goto mc_done;
            }
            Specton a = spect_to_wave(s);
            Specton b = spect_to_wave(args[0]->as.spect);
            float weights[10];
            float sum = 0.0f;
            for (int i = 0; i < 10; i++) {
                weights[i] = 0.5f * spect_weight_at(a, (uint8_t)i)
                           + 0.5f * spect_weight_at(b, (uint8_t)i);
                sum += weights[i];
            }
            if (sum > 0.0f) for (int i = 0; i < 10; i++) weights[i] /= sum;
            result = val_spect(spect_wave(weights));
        } else {
            interp_error(interp, node->line,
                "Specton has no method '%s'", method);
        }

    /* ---- String methods ---- */
    } else if (obj->type == VAL_STR) {
        const char* s = obj->as.string ? obj->as.string : "";
        size_t slen = strlen(s);

        if (strcmp(method, "len") == 0) {
            result = val_int((int64_t)utf8_len(s));
        } else if (strcmp(method, "upper") == 0) {
            int cap = (int)(slen * 4 + 1);
            char* r = (char*)malloc((size_t)cap);
            utf8_to_upper(s, r, cap);
            result = val_str_own(r);
        } else if (strcmp(method, "lower") == 0) {
            int cap = (int)(slen * 4 + 1);
            char* r = (char*)malloc((size_t)cap);
            utf8_to_lower(s, r, cap);
            result = val_str_own(r);
        } else if (strcmp(method, "chars") == 0) {
            Value* lst = val_list_new();
            const char* p = s;
            while (*p) {
                char chbuf[5];
                const char* prev = p;
                uint32_t cp = utf8_decode(&p);
                (void)cp;
                int blen = (int)(p - prev);
                memcpy(chbuf, prev, (size_t)blen);
                chbuf[blen] = '\0';
                Value* cv = val_str(chbuf);
                val_list_append(lst, cv);
                val_release(cv);
            }
            result = lst;
        } else if (strcmp(method, "strip") == 0) {
            const char* start = s;
            while (*start == ' ' || *start == '\t' || *start == '\n' || *start == '\r') start++;
            const char* end = s + slen;
            while (end > start && (*(end-1) == ' ' || *(end-1) == '\t' || *(end-1) == '\n' || *(end-1) == '\r')) end--;
            size_t n = (size_t)(end - start);
            char* r = (char*)malloc(n + 1);
            memcpy(r, start, n); r[n] = '\0';
            result = val_str_own(r);
        } else if (strcmp(method, "contains") == 0) {
            if (argc < 1) { result = val_bool(0); }
            else { char* sub = val_to_string(args[0]); result = val_bool(strstr(s, sub) != NULL); free(sub); }
        } else if (strcmp(method, "find") == 0) {
            if (argc < 1) { result = val_int(-1); }
            else { char* sub = val_to_string(args[0]); const char* p = strstr(s, sub); result = val_int(p ? (int64_t)(p - s) : -1); free(sub); }
        } else if (strcmp(method, "startswith") == 0) {
            if (argc < 1) { result = val_bool(0); }
            else { char* pre = val_to_string(args[0]); result = val_bool(strncmp(s, pre, strlen(pre)) == 0); free(pre); }
        } else if (strcmp(method, "endswith") == 0) {
            if (argc < 1) { result = val_bool(0); }
            else { char* suf = val_to_string(args[0]); size_t suflen = strlen(suf); result = val_bool(slen >= suflen && strcmp(s + slen - suflen, suf) == 0); free(suf); }
        } else if (strcmp(method, "replace") == 0) {
            if (argc < 2) { result = val_retain(obj); }
            else {
                char* old_s = val_to_string(args[0]); char* new_s = val_to_string(args[1]);
                size_t olen = strlen(old_s), nlen = strlen(new_s);
                if (olen == 0) {
                    /* empty needle: strstr(p,"") always matches at p and we
                     * advance by olen==0 → infinite loop. Define as a no-op. */
                    free(old_s); free(new_s);
                    result = val_retain(obj);
                } else {
                    /* count occurrences */
                    int count = 0; const char* p = s;
                    while ((p = strstr(p, old_s))) { count++; p += olen; }
                    size_t rsz = slen + (size_t)count * (nlen > olen ? nlen - olen : 0) + 1;
                    char* r = (char*)malloc(rsz);
                    if (!r) {
                        free(old_s); free(new_s);
                        interp_error(interp, node->line, "str.replace: out of memory");
                        goto mc_done;
                    }
                    /* Use a write-pointer so we avoid O(N²) strncat rescanning. */
                    char* wp = r;
                    const char* cur = s;
                    while ((p = strstr(cur, old_s))) {
                        size_t chunk = (size_t)(p - cur);
                        memcpy(wp, cur, chunk); wp += chunk;
                        memcpy(wp, new_s, nlen); wp += nlen;
                        cur = p + olen;
                    }
                    size_t tail = strlen(cur);
                    memcpy(wp, cur, tail); wp[tail] = '\0';
                    free(old_s); free(new_s);
                    result = val_str_own(r);
                }
            }
        } else if (strcmp(method, "split") == 0) {
            char* sep = (argc >= 1) ? val_to_string(args[0]) : NULL;
            Value* lst = val_list_new();
            if (!sep || strlen(sep) == 0) {
                /* split on any whitespace, skip runs */
                const char* p = s;
                while (*p) {
                    while (*p == ' ' || *p == '\t' || *p == '\n') p++;
                    if (!*p) break;
                    const char* start = p;
                    while (*p && *p != ' ' && *p != '\t' && *p != '\n') p++;
                    char* word = (char*)malloc((size_t)(p - start) + 1);
                    memcpy(word, start, (size_t)(p - start)); word[p - start] = '\0';
                    Value* ws = val_str_own(word);
                    val_list_append(lst, ws); val_release(ws);
                }
            } else {
                size_t seplen = strlen(sep);
                const char* cur = s;
                const char* p2;
                while ((p2 = strstr(cur, sep))) {
                    char* piece = (char*)malloc((size_t)(p2 - cur) + 1);
                    memcpy(piece, cur, (size_t)(p2 - cur)); piece[p2 - cur] = '\0';
                    Value* ws2 = val_str_own(piece);
                    val_list_append(lst, ws2); val_release(ws2);
                    cur = p2 + seplen;
                }
                Value* tail = val_str(cur);
                val_list_append(lst, tail); val_release(tail);
            }
            if (sep) free(sep);
            result = lst;
        } else if (strcmp(method, "join") == 0) {
            if (argc < 1 || args[0]->type != VAL_LIST) { result = val_str(""); }
            else {
                SpectList* join_lst = args[0]->as.list;
                size_t total = 0;
                for (int i = 0; i < join_lst->length; i++) {
                    char* ps = val_to_string(join_lst->items[i]); total += strlen(ps) + slen; free(ps);
                }
                char* r = (char*)malloc(total + 1); r[0] = '\0';
                for (int i = 0; i < join_lst->length; i++) {
                    if (i > 0) strcat(r, s);
                    char* ps = val_to_string(join_lst->items[i]); strcat(r, ps); free(ps);
                }
                result = val_str_own(r);
            }
        } else if (strcmp(method, "repeat") == 0) {
            if (argc < 1) { result = val_str(""); }
            else {
                int n = (int)val_to_int(args[0]);
                if (n <= 0) { result = val_str(""); }
                else {
                    char* r = (char*)malloc(slen * (size_t)n + 1);
                    r[0] = '\0';
                    for (int ri = 0; ri < n; ri++) strcat(r, s);
                    result = val_str_own(r);
                }
            }
        } else if (strcmp(method, "count") == 0) {
            if (argc < 1) { result = val_int(0); }
            else {
                char* sub = val_to_string(args[0]);
                size_t sublen = strlen(sub);
                int cnt = 0;
                if (sublen > 0) {
                    const char* p2 = s;
                    while ((p2 = strstr(p2, sub)) != NULL) { cnt++; p2 += sublen; }
                }
                free(sub);
                result = val_int((int64_t)cnt);
            }
        } else if (strcmp(method, "lstrip") == 0) {
            const char* start = s;
            while (*start == ' ' || *start == '\t' || *start == '\n' || *start == '\r') start++;
            result = val_str(start);
        } else if (strcmp(method, "rstrip") == 0) {
            const char* end2 = s + slen;
            while (end2 > s && (*(end2-1) == ' ' || *(end2-1) == '\t' || *(end2-1) == '\n' || *(end2-1) == '\r')) end2--;
            size_t n2 = (size_t)(end2 - s);
            char* r2 = (char*)malloc(n2 + 1);
            memcpy(r2, s, n2); r2[n2] = '\0';
            result = val_str_own(r2);
        } else if (strcmp(method, "reverse") == 0) {
            char* r3 = (char*)malloc(slen + 1);
            for (size_t ri = 0; ri < slen; ri++) r3[ri] = s[slen - 1 - ri];
            r3[slen] = '\0';
            result = val_str_own(r3);
        } else if (strcmp(method, "is_digit") == 0) {
            int ok = (slen > 0);
            for (size_t ri = 0; ri < slen && ok; ri++) if (!isdigit((unsigned char)s[ri])) ok = 0;
            result = val_bool(ok);
        } else if (strcmp(method, "is_alpha") == 0) {
            int ok = (slen > 0);
            for (size_t ri = 0; ri < slen && ok; ri++) if (!isalpha((unsigned char)s[ri])) ok = 0;
            result = val_bool(ok);
        } else if (strcmp(method, "is_space") == 0) {
            int ok = (slen > 0);
            for (size_t ri = 0; ri < slen && ok; ri++) if (!isspace((unsigned char)s[ri])) ok = 0;
            result = val_bool(ok);
        } else if (strcmp(method, "pad_left") == 0) {
            if (argc < 1) { result = val_retain(obj); }
            else {
                int width = (int)val_to_int(args[0]);
                char ch = (argc >= 2 && args[1]->type == VAL_STR && args[1]->as.string && args[1]->as.string[0])
                          ? args[1]->as.string[0] : ' ';
                int pad = width - (int)slen;
                if (pad <= 0) { result = val_retain(obj); }
                else {
                    char* r4 = (char*)malloc((size_t)width + 1);
                    memset(r4, ch, (size_t)pad);
                    memcpy(r4 + pad, s, slen);
                    r4[width] = '\0';
                    result = val_str_own(r4);
                }
            }
        } else if (strcmp(method, "pad_right") == 0) {
            if (argc < 1) { result = val_retain(obj); }
            else {
                int width = (int)val_to_int(args[0]);
                char ch = (argc >= 2 && args[1]->type == VAL_STR && args[1]->as.string && args[1]->as.string[0])
                          ? args[1]->as.string[0] : ' ';
                int pad = width - (int)slen;
                if (pad <= 0) { result = val_retain(obj); }
                else {
                    char* r5 = (char*)malloc((size_t)width + 1);
                    memcpy(r5, s, slen);
                    memset(r5 + slen, ch, (size_t)pad);
                    r5[width] = '\0';
                    result = val_str_own(r5);
                }
            }
        } else if (strcmp(method, "sub") == 0) {
            if (argc < 1) { result = val_retain(obj); }
            else {
                int start_i = (int)val_to_int(args[0]);
                if (start_i < 0) start_i = (int)slen + start_i;
                if (start_i < 0) start_i = 0;
                if ((size_t)start_i > slen) start_i = (int)slen;
                int end_i = (argc >= 2) ? (int)val_to_int(args[1]) : (int)slen;
                if (end_i < 0) end_i = (int)slen + end_i;
                if (end_i < 0) end_i = 0;
                if ((size_t)end_i > slen) end_i = (int)slen;
                if (end_i < start_i) end_i = start_i;
                size_t sub_len = (size_t)(end_i - start_i);
                char* r6 = (char*)malloc(sub_len + 1);
                memcpy(r6, s + start_i, sub_len);
                r6[sub_len] = '\0';
                result = val_str_own(r6);
            }
        } else if (strcmp(method, "format") == 0) {
            /* Python-style positional format: "Hello {}!".format("world")
             * Supports:
             *   {}        — next positional arg
             *   {N}       — arg at index N
             *   {:.Nf}    — float, N decimal places
             *   {:.Ne}    — scientific notation, N decimal places
             *   {:d}      — integer
             *   {:s}      — string
             *   {:b}      — binary integer
             *   {:x}/{:X} — hex integer (lower/upper)
             *   {:o}      — octal integer
             *   {:.Nf}    — also works as {N:.Mf} (index:spec)    */
            size_t fmt_cap = 512;
            char* buf = (char*)malloc(fmt_cap);
            buf[0] = '\0';
            size_t buf_len = 0;
            int auto_idx = 0;
            const char* p_fmt = s;

#define FMT_GROW(need) do { \
    while (buf_len + (need) + 1 > fmt_cap) { fmt_cap *= 2; buf = (char*)realloc(buf, fmt_cap); } \
} while(0)

            while (*p_fmt) {
                if (*p_fmt != '{') {
                    /* handle }} escaped closing brace */
                    if (*p_fmt == '}' && *(p_fmt + 1) == '}') {
                        FMT_GROW(2); buf[buf_len++] = '}'; buf[buf_len] = '\0'; p_fmt += 2; continue;
                    }
                    FMT_GROW(2);
                    buf[buf_len++] = *p_fmt++;
                    buf[buf_len] = '\0';
                    continue;
                }
                p_fmt++; /* consume '{' */
                if (*p_fmt == '{') { /* escaped {{ */
                    FMT_GROW(2); buf[buf_len++] = '{'; buf[buf_len] = '\0'; p_fmt++; continue;
                }
                /* collect spec string up to '}' */
                char spec[64]; int spec_len = 0;
                while (*p_fmt && *p_fmt != '}' && spec_len < 63)
                    spec[spec_len++] = *p_fmt++;
                if (*p_fmt == '}') p_fmt++;
                spec[spec_len] = '\0';

                /* Parse: [index][:format_spec] */
                int arg_idx = auto_idx;
                char* fmt_spec = NULL;
                char* colon = strchr(spec, ':');
                if (colon) {
                    *colon = '\0';
                    fmt_spec = colon + 1;
                }
                if (spec[0] >= '0' && spec[0] <= '9') {
                    arg_idx = atoi(spec);
                } else {
                    arg_idx = auto_idx++;
                }
                if (colon) *colon = ':'; /* restore for error msgs */

                Value* fv = (arg_idx >= 0 && arg_idx < argc) ? args[arg_idx] : NULL;

                /* Apply format spec */
                char piece[256]; piece[0] = '\0';
                if (!fmt_spec || fmt_spec[0] == '\0' || fmt_spec[0] == 's') {
                    /* default or :s — convert to string */
                    char* vs = fv ? val_to_string(fv) : (char*)"";
                    snprintf(piece, sizeof(piece), "%s", vs);
                    if (fv) free(vs);
                } else if (fmt_spec[0] == 'd') {
                    int64_t iv = fv ? val_to_int(fv) : 0;
                    snprintf(piece, sizeof(piece), "%" PRId64, iv);
                } else if (fmt_spec[0] == 'b') {
                    uint64_t uv = (uint64_t)(fv ? val_to_int(fv) : 0);
                    /* Build binary string */
                    char bbin[66]; int bi = 64;
                    bbin[bi--] = '\0';
                    if (uv == 0) { bbin[bi--] = '0'; }
                    else { while (uv && bi >= 0) { bbin[bi--] = '0' + (int)(uv & 1); uv >>= 1; } }
                    snprintf(piece, sizeof(piece), "%s", bbin + bi + 1);
                } else if (fmt_spec[0] == 'x') {
                    snprintf(piece, sizeof(piece), "%" PRIx64, (uint64_t)(fv ? val_to_int(fv) : 0));
                } else if (fmt_spec[0] == 'X') {
                    snprintf(piece, sizeof(piece), "%" PRIX64, (uint64_t)(fv ? val_to_int(fv) : 0));
                } else if (fmt_spec[0] == 'o') {
                    snprintf(piece, sizeof(piece), "%" PRIo64, (uint64_t)(fv ? val_to_int(fv) : 0));
                } else if (fmt_spec[0] == '.' || (fmt_spec[0] >= '0' && fmt_spec[0] <= '9')) {
                    /* :.Nf or :.Ne or :N.Mf — fmt_spec already includes type char */
                    double dv = fv ? val_to_double(fv) : 0.0;
                    char cfmt[68];
                    int fsl = (int)strlen(fmt_spec);
                    char last = fsl > 0 ? fmt_spec[fsl - 1] : '\0';
                    int has_type = (last == 'f' || last == 'e' || last == 'E'
                                  || last == 'g' || last == 'G' || last == 'd');
                    if (has_type) {
                        if (last == 'd') {
                            /* integer format */
                            int64_t iv2 = fv ? val_to_int(fv) : 0;
                            snprintf(cfmt, sizeof(cfmt), "%%%s", fmt_spec);
                            snprintf(piece, sizeof(piece), cfmt, iv2);
                        } else {
                            snprintf(cfmt, sizeof(cfmt), "%%%s", fmt_spec);
                            snprintf(piece, sizeof(piece), cfmt, dv);
                        }
                    } else {
                        /* no trailing type — default to 'f' */
                        snprintf(cfmt, sizeof(cfmt), "%%%sf", fmt_spec);
                        snprintf(piece, sizeof(piece), cfmt, dv);
                    }
                } else {
                    /* Fallback: just convert to string */
                    char* vs = fv ? val_to_string(fv) : (char*)"";
                    snprintf(piece, sizeof(piece), "%s", vs);
                    if (fv) free(vs);
                }

                size_t pl = strlen(piece);
                FMT_GROW(pl + 1);
                memcpy(buf + buf_len, piece, pl);
                buf_len += pl;
                buf[buf_len] = '\0';
            }
#undef FMT_GROW
            result = val_str_own(buf);
        } else {
            interp_error(interp, node->line, "str has no method '%s'", method);
        }

    /* ---- SpectArray methods ---- */
    } else if (obj->type == VAL_ARRAY) {
        SpectArray* arr = obj->as.array;

        if (strcmp(method, "length") == 0 || strcmp(method, "shape") == 0) {
            result = val_int((int64_t)arr->length);
        } else if (strcmp(method, "get") == 0) {
            if (argc < 1) { interp_error(interp, node->line, "get() needs 1 arg"); goto mc_done; }
            result = val_spect(sarray_get(arr, (size_t)val_to_int(args[0])));
        } else if (strcmp(method, "set") == 0) {
            if (argc < 2) { interp_error(interp, node->line, "set() needs 2 args"); goto mc_done; }
            if (args[1]->type != VAL_SPECT) { interp_error(interp, node->line, "set() value must be Specton"); goto mc_done; }
            sarray_set(arr, (size_t)val_to_int(args[0]), args[1]->as.spect);
            result = val_null();
        } else if (strcmp(method, "dot") == 0) {
            if (argc < 1 || args[0]->type != VAL_ARRAY) {
                interp_error(interp, node->line, "dot() needs a SpectArray arg");
                goto mc_done;
            }
            result = val_spect(sarray_dot(arr, args[0]->as.array));
        } else if (strcmp(method, "add") == 0) {
            if (argc < 1 || args[0]->type != VAL_ARRAY) {
                interp_error(interp, node->line, "add() needs a SpectArray arg");
                goto mc_done;
            }
            SpectArray* r = sarray_add(arr, args[0]->as.array);
            result = r ? val_array(r) : val_null();
        } else if (strcmp(method, "mul") == 0) {
            if (argc < 1 || args[0]->type != VAL_ARRAY) {
                interp_error(interp, node->line, "mul() needs a SpectArray arg");
                goto mc_done;
            }
            SpectArray* r = sarray_mul(arr, args[0]->as.array);
            result = r ? val_array(r) : val_null();
        } else if (strcmp(method, "collapse_all") == 0) {
            SpectArray* r = sarray_collapse_all(arr);
            result = r ? val_array(r) : val_null();
        } else if (strcmp(method, "entropy_map") == 0) {
            SpectArray* r = sarray_entropy_map(arr);
            result = r ? val_array(r) : val_null();
        } else if (strcmp(method, "mean_entropy") == 0) {
            result = val_float((double)sarray_mean_entropy(arr));
        } else if (strcmp(method, "print") == 0) {
            sarray_print(arr);
            result = val_null();
        } else {
            interp_error(interp, node->line,
                "SpectArray has no method '%s'", method);
        }

    /* ---- SpectMatrix methods ---- */
    } else if (obj->type == VAL_MATRIX) {
        SpectMatrix* mat = obj->as.matrix;

        if (strcmp(method, "rows") == 0) {
            result = val_int((int64_t)mat->rows);
        } else if (strcmp(method, "cols") == 0) {
            result = val_int((int64_t)mat->cols);
        } else if (strcmp(method, "shape") == 0) {
            /* LOGIC-3 fix: return VAL_LIST of VAL_INT — avoids uint8_t truncation
             * at >255 rows/cols and matches tensor.shape() behaviour for matrices */
            Value* lst = val_list_new();
            val_list_append_own(lst, val_int((int64_t)mat->rows));
            val_list_append_own(lst, val_int((int64_t)mat->cols));
            result = lst;
        } else if (strcmp(method, "get") == 0) {
            if (argc < 2) { interp_error(interp, node->line, "get() needs 2 args"); goto mc_done; }
            result = val_spect(smat_get(mat,
                (size_t)val_to_int(args[0]),
                (size_t)val_to_int(args[1])));
        } else if (strcmp(method, "set") == 0) {
            if (argc < 3) { interp_error(interp, node->line, "matrix.set() needs 3 args: row, col, specton"); goto mc_done; }
            size_t r = (size_t)val_to_int(args[0]);
            size_t c = (size_t)val_to_int(args[1]);
            Specton sv = (args[2]->type == VAL_SPECT) ? args[2]->as.spect : spect_fixed((uint8_t)val_to_int(args[2]));
            smat_set(mat, r, c, sv);
            result = val_null();
        } else if (strcmp(method, "transpose") == 0) {
            /* CRASH-7 fix: check smat_transpose return */
            SpectMatrix* t = smat_transpose(mat);
            if (!t) { interp_error(interp, node->line, "transpose: out of memory"); goto mc_done; }
            result = val_matrix(t);
        } else if (strcmp(method, "matmul") == 0) {
            if (argc < 1 || args[0]->type != VAL_MATRIX) {
                interp_error(interp, node->line, "matmul() needs a SpectMatrix arg");
                goto mc_done;
            }
            SpectMatrix* m = smat_matmul(mat, args[0]->as.matrix);
            if (!m) { interp_error(interp, node->line, "matmul: dimension mismatch"); goto mc_done; }
            result = val_matrix(m);
        } else if (strcmp(method, "add") == 0) {
            if (argc < 1 || args[0]->type != VAL_MATRIX) {
                interp_error(interp, node->line, "mat.add() needs a SpectMatrix arg");
                goto mc_done;
            }
            SpectMatrix* r = smat_add(mat, args[0]->as.matrix);
            result = r ? val_matrix(r) : val_null();
        } else if (strcmp(method, "mul") == 0) {
            if (argc < 1 || args[0]->type != VAL_MATRIX) {
                interp_error(interp, node->line, "mat.mul() needs a SpectMatrix arg");
                goto mc_done;
            }
            SpectMatrix* r = smat_mul(mat, args[0]->as.matrix);
            result = r ? val_matrix(r) : val_null();
        } else if (strcmp(method, "collapse_all") == 0) {
            /* CRASH-6 fix: null-check before wrapping */
            SpectMatrix* cm = smat_collapse_all(mat);
            if (!cm) { interp_error(interp, node->line, "collapse_all: out of memory"); goto mc_done; }
            result = val_matrix(cm);
        } else if (strcmp(method, "entropy_map") == 0) {
            SpectMatrix* em = smat_entropy_map(mat);
            if (!em) { interp_error(interp, node->line, "entropy_map: out of memory"); goto mc_done; }
            result = val_matrix(em);
        } else if (strcmp(method, "row") == 0) {
            if (argc < 1) { interp_error(interp, node->line, "row() needs index"); goto mc_done; }
            SpectArray* r = smat_row(mat, (size_t)val_to_int(args[0]));
            result = r ? val_array(r) : val_null();
        } else if (strcmp(method, "col") == 0) {
            if (argc < 1) { interp_error(interp, node->line, "col() needs index"); goto mc_done; }
            SpectArray* r = smat_col(mat, (size_t)val_to_int(args[0]));
            result = r ? val_array(r) : val_null();
        } else if (strcmp(method, "print") == 0) {
            smat_print(mat);
            result = val_null();
        } else {
            interp_error(interp, node->line,
                "SpectMatrix has no method '%s'", method);
        }

    /* ---- VAL_LIST methods ---- */
    } else if (obj->type == VAL_LIST) {
        if (strcmp(method, "append") == 0) {
            if (argc < 1) { interp_error(interp, node->line, "append() needs 1 arg"); goto mc_done; }
            val_list_append(obj, args[0]); result = val_null();
        } else if (strcmp(method, "pop") == 0) {
            /* .pop() removes & returns the last element;
             * .pop(i) removes & returns the element at index i (negatives ok). */
            if (argc >= 1) {
                int64_t i = val_to_int(args[0]);
                result = val_list_pop_at(obj, (int)i);
            } else {
                result = val_list_pop(obj);
            }
            if (!result) result = val_null();
        } else if (strcmp(method, "insert") == 0) {
            if (argc < 2) { interp_error(interp, node->line, "insert() needs 2 args"); goto mc_done; }
            val_list_insert(obj, (int)val_to_int(args[0]), args[1]); result = val_null();
        } else if (strcmp(method, "remove") == 0) {
            if (argc < 1) { interp_error(interp, node->line, "remove() needs 1 arg"); goto mc_done; }
            SpectList* lst = obj->as.list;
            int found = -1;
            for (int i = 0; i < lst->length; i++) { if (val_equal(lst->items[i], args[0])) { found = i; break; } }
            if (found >= 0) val_list_pop_at(obj, found);
            result = val_null();
        } else if (strcmp(method, "contains") == 0) {
            if (argc < 1) { result = val_bool(0); }
            else { result = val_bool(val_list_contains(obj, args[0])); }
        } else if (strcmp(method, "reverse") == 0) {
            val_list_reverse(obj); result = val_null();
        } else if (strcmp(method, "extend") == 0) {
            if (argc < 1 || args[0]->type != VAL_LIST) { interp_error(interp, node->line, "extend() needs a list arg"); goto mc_done; }
            val_list_extend(obj, args[0]); result = val_null();
        } else if (strcmp(method, "get") == 0) {
            if (argc < 1) { result = val_null(); }
            else { Value* v = val_list_get(obj, (int)val_to_int(args[0])); result = v ? val_retain(v) : val_null(); }
        } else if (strcmp(method, "set") == 0) {
            if (argc < 2) { interp_error(interp, node->line, "set() needs 2 args"); goto mc_done; }
            val_list_set(obj, (int)val_to_int(args[0]), args[1]); result = val_null();
        } else if (strcmp(method, "len") == 0) {
            result = val_int((int64_t)obj->as.list->length);
        } else if (strcmp(method, "sort") == 0) {
            /* In-place insertion sort (ascending). Compare as doubles when numeric,
             * else lexicographic string comparison. */
            SpectList* slst = obj->as.list;
            for (int i = 1; i < slst->length; i++) {
                Value* key = slst->items[i];
                int j = i - 1;
                while (j >= 0) {
                    Value* a = slst->items[j];
                    int gt = 0;
                    if ((a->type == VAL_INT || a->type == VAL_FLOAT) &&
                        (key->type == VAL_INT || key->type == VAL_FLOAT)) {
                        gt = val_to_double(a) > val_to_double(key);
                    } else {
                        char* sa = val_to_string(a);
                        char* sk = val_to_string(key);
                        gt = strcmp(sa, sk) > 0;
                        free(sa); free(sk);
                    }
                    if (!gt) break;
                    slst->items[j + 1] = slst->items[j];
                    j--;
                }
                slst->items[j + 1] = key;
            }
            result = val_null();
        } else if (strcmp(method, "map") == 0) {
            if (argc < 1) { interp_error(interp, node->line, "map() needs 1 arg (function)"); goto mc_done; }
            Value* fn = args[0];
            Value* out = val_list_new();
            SpectList* slst = obj->as.list;
            for (int i = 0; i < slst->length && interp->signal == SIG_NONE; i++) {
                Value* item = slst->items[i];
                Value* mapped = NULL;
                if (fn->type == VAL_FUNC) {
                    mapped = call_func(interp, fn, &item, 1, node->line);
                } else if (fn->type == VAL_NATIVE) {
                    mapped = fn->as.native(interp, &item, 1);
                }
                if (mapped) { val_list_append(out, mapped); val_release(mapped); }
                if (interp->signal == SIG_ERROR) { val_release(out); out = NULL; break; }
            }
            result = out ? out : val_null();
        } else if (strcmp(method, "filter") == 0) {
            if (argc < 1) { interp_error(interp, node->line, "filter() needs 1 arg (function)"); goto mc_done; }
            Value* fn = args[0];
            Value* out = val_list_new();
            SpectList* slst = obj->as.list;
            for (int i = 0; i < slst->length && interp->signal == SIG_NONE; i++) {
                Value* item = slst->items[i];
                Value* kept = NULL;
                if (fn->type == VAL_FUNC) {
                    kept = call_func(interp, fn, &item, 1, node->line);
                } else if (fn->type == VAL_NATIVE) {
                    kept = fn->as.native(interp, &item, 1);
                }
                if (kept) {
                    if (val_truthy(kept)) {
                        val_list_append(out, item);
                    }
                    val_release(kept);
                }
                if (interp->signal == SIG_ERROR) { val_release(out); out = NULL; break; }
            }
            result = out ? out : val_null();
        } else if (strcmp(method, "join") == 0) {
            /* list.join(sep) → str */
            const char* sep = (argc >= 1 && args[0]->type == VAL_STR)
                ? (args[0]->as.string ? args[0]->as.string : "") : "";
            SpectList* slst = obj->as.list;
            size_t total = 0;
            size_t seplen = strlen(sep);
            for (int i = 0; i < slst->length; i++) {
                char* ps = val_to_string(slst->items[i]);
                total += strlen(ps) + seplen;
                free(ps);
            }
            char* r = (char*)malloc(total + 1); r[0] = '\0';
            for (int i = 0; i < slst->length; i++) {
                if (i > 0) strcat(r, sep);
                char* ps = val_to_string(slst->items[i]);
                strcat(r, ps); free(ps);
            }
            result = val_str_own(r);
        } else if (strcmp(method, "index") == 0) {
            if (argc < 1) { result = val_int(-1); }
            else {
                SpectList* slst = obj->as.list;
                int found_idx = -1;
                for (int i = 0; i < slst->length; i++) {
                    if (val_equal(slst->items[i], args[0])) { found_idx = i; break; }
                }
                result = val_int((int64_t)found_idx);
            }
        } else if (strcmp(method, "first") == 0) {
            SpectList* slst = obj->as.list;
            result = (slst->length > 0) ? val_retain(slst->items[0]) : val_null();
        } else if (strcmp(method, "last") == 0) {
            SpectList* slst = obj->as.list;
            result = (slst->length > 0) ? val_retain(slst->items[slst->length - 1]) : val_null();
        } else if (strcmp(method, "clear") == 0) {
            SpectList* slst = obj->as.list;
            for (int i = 0; i < slst->length; i++) val_release(slst->items[i]);
            slst->length = 0;
            result = val_null();
        } else if (strcmp(method, "copy") == 0) {
            SpectList* slst = obj->as.list;
            Value* copy_lst = val_list_new();
            for (int i = 0; i < slst->length; i++) val_list_append(copy_lst, slst->items[i]);
            result = copy_lst;
        } else if (strcmp(method, "reduce") == 0) {
            if (argc < 2) { interp_error(interp, node->line, "reduce() needs func and initial"); goto mc_done; }
            Value* fn = args[0];
            Value* acc = val_retain(args[1]);
            SpectList* slst = obj->as.list;
            for (int i = 0; i < slst->length && interp->signal == SIG_NONE; i++) {
                Value* fn_args[2]; fn_args[0] = acc; fn_args[1] = slst->items[i];
                Value* next_acc = NULL;
                if (fn->type == VAL_FUNC) next_acc = call_func(interp, fn, fn_args, 2, node->line);
                else if (fn->type == VAL_NATIVE) next_acc = fn->as.native(interp, fn_args, 2);
                val_release(acc);
                acc = next_acc ? next_acc : val_null();
                if (interp->signal == SIG_ERROR) { val_release(acc); acc = NULL; break; }
            }
            result = acc ? acc : val_null();
        } else if (strcmp(method, "any") == 0) {
            if (argc < 1) { result = val_bool(0); }
            else {
                Value* fn = args[0];
                SpectList* slst = obj->as.list;
                int found = 0;
                for (int i = 0; i < slst->length && !found && interp->signal == SIG_NONE; i++) {
                    Value* item = slst->items[i];
                    Value* r2 = NULL;
                    if (fn->type == VAL_FUNC) r2 = call_func(interp, fn, &item, 1, node->line);
                    else if (fn->type == VAL_NATIVE) r2 = fn->as.native(interp, &item, 1);
                    if (r2) { found = val_truthy(r2); val_release(r2); }
                }
                result = val_bool(found);
            }
        } else if (strcmp(method, "all") == 0) {
            if (argc < 1) { result = val_bool(1); }
            else {
                Value* fn = args[0];
                SpectList* slst = obj->as.list;
                int all_ok = 1;
                for (int i = 0; i < slst->length && all_ok && interp->signal == SIG_NONE; i++) {
                    Value* item = slst->items[i];
                    Value* r2 = NULL;
                    if (fn->type == VAL_FUNC) r2 = call_func(interp, fn, &item, 1, node->line);
                    else if (fn->type == VAL_NATIVE) r2 = fn->as.native(interp, &item, 1);
                    if (r2) { all_ok = val_truthy(r2); val_release(r2); }
                    else all_ok = 0;
                }
                result = val_bool(all_ok);
            }
        } else if (strcmp(method, "zip") == 0) {
            if (argc < 1 || args[0]->type != VAL_LIST) { result = val_list_new(); }
            else {
                SpectList* a_lst = obj->as.list;
                SpectList* b_lst = args[0]->as.list;
                int n_zip = a_lst->length < b_lst->length ? a_lst->length : b_lst->length;
                Value* out = val_list_new();
                for (int i = 0; i < n_zip; i++) {
                    Value* pair = val_list_new();
                    val_list_append(pair, a_lst->items[i]);
                    val_list_append(pair, b_lst->items[i]);
                    val_list_append(out, pair);
                    val_release(pair);
                }
                result = out;
            }
        } else if (strcmp(method, "enumerate") == 0) {
            SpectList* slst = obj->as.list;
            Value* out = val_list_new();
            for (int i = 0; i < slst->length; i++) {
                Value* pair = val_list_new();
                val_list_append_own(pair, val_int((int64_t)i));
                val_list_append(pair, slst->items[i]);
                val_list_append(out, pair);
                val_release(pair);
            }
            result = out;
        } else if (strcmp(method, "flatten") == 0) {
            SpectList* slst = obj->as.list;
            Value* out = val_list_new();
            for (int i = 0; i < slst->length; i++) {
                Value* item = slst->items[i];
                if (item->type == VAL_LIST) {
                    SpectList* inner = item->as.list;
                    for (int j = 0; j < inner->length; j++) val_list_append(out, inner->items[j]);
                } else {
                    val_list_append(out, item);
                }
            }
            result = out;
        } else if (strcmp(method, "sum") == 0) {
            SpectList* slst = obj->as.list;
            double total = 0.0; int is_int = 1;
            for (int i = 0; i < slst->length; i++) {
                Value* item = slst->items[i];
                if (item->type == VAL_FLOAT) is_int = 0;
                total += (item->type == VAL_FLOAT) ? item->as.number : (double)val_to_int(item);
            }
            result = is_int ? val_int((int64_t)total) : val_float(total);
        } else if (strcmp(method, "min") == 0) {
            SpectList* slst = obj->as.list;
            if (slst->length == 0) { result = val_null(); }
            else {
                Value* m = slst->items[0];
                for (int i = 1; i < slst->length; i++) {
                    double a = (m->type == VAL_FLOAT) ? m->as.number : (double)val_to_int(m);
                    double b = (slst->items[i]->type == VAL_FLOAT) ? slst->items[i]->as.number : (double)val_to_int(slst->items[i]);
                    if (b < a) m = slst->items[i];
                }
                result = val_retain(m);
            }
        } else if (strcmp(method, "max") == 0) {
            SpectList* slst = obj->as.list;
            if (slst->length == 0) { result = val_null(); }
            else {
                Value* m = slst->items[0];
                for (int i = 1; i < slst->length; i++) {
                    double a = (m->type == VAL_FLOAT) ? m->as.number : (double)val_to_int(m);
                    double b = (slst->items[i]->type == VAL_FLOAT) ? slst->items[i]->as.number : (double)val_to_int(slst->items[i]);
                    if (b > a) m = slst->items[i];
                }
                result = val_retain(m);
            }
        } else if (strcmp(method, "slice") == 0) {
            SpectList* slst = obj->as.list;
            int slen2 = slst->length;
            int start_s = (argc >= 1) ? (int)val_to_int(args[0]) : 0;
            int end_s   = (argc >= 2) ? (int)val_to_int(args[1]) : slen2;
            int step_s  = (argc >= 3) ? (int)val_to_int(args[2]) : 1;
            if (start_s < 0) start_s = slen2 + start_s;
            if (end_s   < 0) end_s   = slen2 + end_s;
            if (start_s < 0) start_s = 0;
            if (end_s > slen2) end_s = slen2;
            if (step_s == 0) step_s = 1;
            Value* out = val_list_new();
            if (step_s > 0) {
                for (int i = start_s; i < end_s; i += step_s)
                    val_list_append(out, slst->items[i]);
            } else {
                if (start_s == (int)slst->length) start_s = slen2 - 1;
                for (int i = start_s; i >= end_s; i += step_s) {
                    if (i < 0 || i >= slen2) break;
                    val_list_append(out, slst->items[i]);
                }
            }
            result = out;
        } else if (strcmp(method, "unique") == 0) {
            SpectList* slst = obj->as.list;
            Value* out = val_list_new();
            for (int i = 0; i < slst->length; i++) {
                int dup = 0;
                for (int j = 0; j < i; j++) {
                    if (val_equal(slst->items[j], slst->items[i])) { dup = 1; break; }
                }
                if (!dup) val_list_append(out, slst->items[i]);
            }
            result = out;
        } else if (strcmp(method, "count") == 0) {
            if (argc < 1) { result = val_int(0); }
            else {
                SpectList* slst = obj->as.list;
                int cnt = 0;
                for (int i = 0; i < slst->length; i++) if (val_equal(slst->items[i], args[0])) cnt++;
                result = val_int((int64_t)cnt);
            }
        } else {
            interp_error(interp, node->line, "list has no method '%s'", method);
        }

    /* ---- VAL_MAP methods ---- */
    } else if (obj->type == VAL_MAP) {
        /* StringBuilder dispatch: check __type__ before generic map methods */
        {
            Value* type_v = val_map_get(obj, "__type__");
            if (type_v && type_v->type == VAL_STR &&
                strcmp(type_v->as.string, "StringBuilder") == 0) {
                Value* parts = val_map_get(obj, "__parts__");
                if (!parts || parts->type != VAL_LIST) {
                    Value* new_parts = val_list_new();
                    val_map_set(obj, "__parts__", new_parts);
                    val_release(new_parts);
                    parts = val_map_get(obj, "__parts__");
                }
                if (strcmp(method, "append") == 0) {
                    if (argc < 1) { result = val_null(); goto mc_done; }
                    char* s = val_to_string(args[0]);
                    val_list_append_own(parts, val_str(s));
                    free(s);
                    result = val_null();
                    goto mc_done;
                } else if (strcmp(method, "append_line") == 0) {
                    if (argc < 1) {
                        val_list_append_own(parts, val_str("\n"));
                    } else {
                        char* s = val_to_string(args[0]);
                        size_t sblen = strlen(s);
                        char* nl = (char*)malloc(sblen + 2);
                        memcpy(nl, s, sblen);
                        nl[sblen] = '\n'; nl[sblen + 1] = '\0';
                        free(s);
                        val_list_append(parts, val_str_own(nl));
                    }
                    result = val_null();
                    goto mc_done;
                } else if (strcmp(method, "build") == 0) {
                    SpectList* plst = parts->as.list;
                    size_t total = 0;
                    for (int i = 0; i < plst->length; i++) {
                        Value* p = plst->items[i];
                        if (p && p->type == VAL_STR && p->as.string)
                            total += strlen(p->as.string);
                    }
                    char* buf = (char*)malloc(total + 1);
                    buf[0] = '\0';
                    for (int i = 0; i < plst->length; i++) {
                        Value* p = plst->items[i];
                        if (p && p->type == VAL_STR && p->as.string)
                            strcat(buf, p->as.string);
                    }
                    result = val_str_own(buf);
                    goto mc_done;
                } else if (strcmp(method, "clear") == 0) {
                    Value* new_parts = val_list_new();
                    val_map_set(obj, "__parts__", new_parts);
                    val_release(new_parts);
                    result = val_null();
                    goto mc_done;
                } else if (strcmp(method, "len") == 0) {
                    SpectList* plst = parts->as.list;
                    size_t total = 0;
                    for (int i = 0; i < plst->length; i++) {
                        Value* p = plst->items[i];
                        if (p && p->type == VAL_STR && p->as.string)
                            total += strlen(p->as.string);
                    }
                    result = val_int((int64_t)total);
                    goto mc_done;
                } else {
                    interp_error(interp, node->line,
                        "StringBuilder has no method '%s'", method);
                    goto mc_done;
                }
            }
        }
        /* SpectonDB dispatch (D.12) */
        {
            Value* type_v = val_map_get(obj, "__type__");
            if (type_v && type_v->type == VAL_STR &&
                strcmp(type_v->as.string, "SpectonDB") == 0) {
                result = dispatch_spectondb_method(interp, obj, method, args, argc);
                goto mc_done;
            }
        }
        /* SpectonField dispatch (D.7) */
        {
            Value* type_v = val_map_get(obj, "__type__");
            if (type_v && type_v->type == VAL_STR &&
                strcmp(type_v->as.string, "SpectonField") == 0) {
                result = dispatch_spectonfield_method(interp, obj, method, args, argc);
                goto mc_done;
            }
        }
        /* Namespace dispatch: if the map contains a native/func under this name,
         * call it first (allows http.get, json.parse, etc. to work even though
         * "get" / "post" etc. are also built-in map method names).
         *
         * If the map has a "__self_inject__" key set to true (boolean), prepend
         * the map object itself as args[0] so that stateful instance-method
         * natives can access their backing data.  Used by the collections module.
         * All other namespace natives are unaffected. */
        {
            Value* ns_fn = val_map_get(obj, method);
            if (ns_fn && (ns_fn->type == VAL_NATIVE || ns_fn->type == VAL_FUNC)) {
                /* Check for self-injection marker */
                Value* _si_flag = val_map_get(obj, "__self_inject__");
                int _inject = (_si_flag && _si_flag->type == VAL_BOOL
                               && _si_flag->as.boolean);
                Value** _call_args = args;
                int     _call_argc = argc;
                Value** _injected  = NULL;
                if (_inject) {
                    _injected = (Value**)malloc(sizeof(Value*) * (size_t)(argc + 1));
                    if (_injected) {
                        _injected[0] = obj;
                        for (int _ii = 0; _ii < argc; _ii++)
                            _injected[_ii + 1] = args[_ii];
                        _call_args = _injected;
                        _call_argc = argc + 1;
                    }
                }
                if (ns_fn->type == VAL_NATIVE) {
                    /* Capability check on namespace-method dispatch (os.X, http.X, ...) */
                    if (!cap_set_allows_native(&interp->caps, ns_fn->as.native)) {
                        const char* needed = cap_of(ns_fn->as.native);
                        free(_injected);
                        interp_error(interp, node->line,
                            "capability '%s' required for '%s' but not granted "
                            "[medic-pathology: capability_violation]",
                            needed ? needed : "(unknown)", method);
                        goto mc_done;
                    }
                    /* If this is an enum variant constructor, set up its context */
                    if (ns_fn->as.native == enum_variant_constructor) {
                        Value* ns_tag = val_map_get(obj, "__enum_ns__");
                        if (ns_tag && ns_tag->type == VAL_STR) {
                            char evc_key[128];
                            snprintf(evc_key, sizeof(evc_key), "%s.%s",
                                     ns_tag->as.string, method);
                            g_active_enum_ctx = enum_variant_ctx_by_key(evc_key);
                        }
                    }
                    result = ns_fn->as.native(interp, _call_args, _call_argc);
                    g_active_enum_ctx = NULL;
                } else {
                    result = call_func(interp, ns_fn, _call_args, _call_argc, node->line);
                }
                free(_injected);
                goto mc_done;
            }
        }
        if (strcmp(method, "get") == 0) {
            if (argc < 1) { result = val_null(); }
            else { char* k = val_to_string(args[0]); Value* v = val_map_get(obj, k); result = v ? val_retain(v) : val_null(); free(k); }
        } else if (strcmp(method, "set") == 0) {
            if (argc < 2) { interp_error(interp, node->line, "set() needs 2 args"); goto mc_done; }
            char* k = val_to_string(args[0]); val_map_set(obj, k, args[1]); free(k); result = val_null();
        } else if (strcmp(method, "has") == 0) {
            if (argc < 1) { result = val_bool(0); }
            else { char* k = val_to_string(args[0]); result = val_bool(val_map_has(obj, k)); free(k); }
        } else if (strcmp(method, "delete") == 0) {
            if (argc < 1) { result = val_null(); }
            else { char* k = val_to_string(args[0]); val_map_delete(obj, k); free(k); result = val_null(); }
        } else if (strcmp(method, "keys") == 0) {
            result = val_map_keys(obj);
        } else if (strcmp(method, "values") == 0) {
            result = val_map_values(obj);
        } else if (strcmp(method, "items") == 0) {
            /* Return list of [key, value] pairs */
            Value* keys_v = val_map_keys(obj);
            Value* vals_v = val_map_values(obj);
            Value* out = val_list_new();
            if (keys_v->type == VAL_LIST && vals_v->type == VAL_LIST) {
                SpectList* klist = keys_v->as.list;
                SpectList* vlist = vals_v->as.list;
                int nn = klist->length < vlist->length ? klist->length : vlist->length;
                for (int i = 0; i < nn; i++) {
                    Value* pair = val_list_new();
                    val_list_append(pair, klist->items[i]);
                    val_list_append(pair, vlist->items[i]);
                    val_list_append(out, pair);
                    val_release(pair);
                }
            }
            val_release(keys_v);
            val_release(vals_v);
            result = out;
        } else if (strcmp(method, "len") == 0) {
            result = val_int((int64_t)val_map_len(obj));
        } else if (strcmp(method, "run") == 0) {
            /* Pipeline run: pipeline_map.run(input) */
            Value* steps_v = val_map_get(obj, "__steps__");
            Value* is_pipe = val_map_get(obj, "__pipeline__");
            if (is_pipe && steps_v && steps_v->type == VAL_LIST) {
                Value* current = (argc > 0) ? val_retain(args[0]) : val_null();
                SpectList* slst = steps_v->as.list;
                for (int i = 0; i < slst->length && interp->signal == SIG_NONE; i++) {
                    Value* fn = slst->items[i];
                    Value* next_val = NULL;
                    if (fn->type == VAL_NATIVE) {
                        next_val = fn->as.native(interp, &current, 1);
                    } else if (fn->type == VAL_FUNC) {
                        next_val = call_func(interp, fn, &current, 1, node->line);
                    } else {
                        next_val = val_retain(current);
                    }
                    val_release(current);
                    current = next_val ? next_val : val_null();
                }
                result = current;
            } else {
                interp_error(interp, node->line, "run() called on non-pipeline map");
            }
        } else {
            /* Namespace dispatch: look up method name as a map key */
            Value* fn = val_map_get(obj, method);
            if (fn && (fn->type == VAL_NATIVE || fn->type == VAL_FUNC)) {
                if (fn->type == VAL_NATIVE) {
                    if (!cap_set_allows_native(&interp->caps, fn->as.native)) {
                        const char* needed = cap_of(fn->as.native);
                        interp_error(interp, node->line,
                            "capability '%s' required for '%s' but not granted "
                            "[medic-pathology: capability_violation]",
                            needed ? needed : "(unknown)", method);
                    } else {
                        result = fn->as.native(interp, args, argc);
                    }
                } else {
                    result = call_func(interp, fn, args, argc, node->line);
                }
            } else {
                interp_error(interp, node->line,
                    "map has no method or key '%s'", method);
            }
        }

    /* ---- struct instance methods ---- */
    } else if (obj->type == VAL_STRUCT_INSTANCE) {
        Value* mfn = env_get(obj->as.instance.methods, method);
        if (!mfn) {
            interp_error(interp, node->line,
                "struct '%s' has no method '%s'",
                obj->as.instance.type_name, method);
            goto mc_done;
        }
        if (mfn->type != VAL_FUNC) {
            interp_error(interp, node->line,
                "'%s' is not a function in struct '%s'",
                method, obj->as.instance.type_name);
            goto mc_done;
        }

        /* Build args array with self prepended */
        int total = argc + 1;
        Value** full_args = (Value**)calloc(total, sizeof(Value*));
        full_args[0] = obj; /* self — not retained here; call_func only reads it */
        for (int i = 0; i < argc; i++) full_args[i+1] = args[i];

        result = call_func(interp, mfn, full_args, total, node->line);
        free(full_args);

    } else if (obj->type == VAL_USERDATA &&
               strcmp(obj->as.userdata.tag, "FederatedValue") == 0) {
        FedVal* fv = (FedVal*)obj->as.userdata.ptr;
        if (!fv) { result = val_str(""); goto mc_done; }

        if (strcmp(method, "collapse") == 0) {
            char path[256];
            snprintf(path, sizeof(path),
                "/federation/consensus?request_id=%s&mode=vote&force=true", fv->request_id);
            char resp[4096] = {0};
            fed_local_get(path, resp, sizeof(resp));
            const char* ap = strstr(resp, "\"answer\":\"");
            if (ap) {
                ap += 10;
                char ans[1024] = {0}; int ai = 0;
                while (*ap && *ap != '"' && ai < 1023) {
                    if (*ap == '\\' && *(ap+1)) {
                        ap++;
                        if (*ap == 'n') ans[ai++] = '\n';
                        else ans[ai++] = *ap;
                    } else ans[ai++] = *ap;
                    ap++;
                }
                ans[ai] = 0;
                result = val_str(ans);
            } else {
                result = val_str("(no consensus yet)");
            }
        } else if (strcmp(method, "entropy") == 0) {
            char path[256];
            snprintf(path, sizeof(path),
                "/federation/request/%s", fv->request_id);
            char resp[4096] = {0};
            fed_local_get(path, resp, sizeof(resp));
            const char* rp = strstr(resp, "\"responses\":[");
            int total = 0;
            if (rp) {
                const char* p2 = rp + 13;
                while ((p2 = strstr(p2, "\"answer\"")) != NULL) { total++; p2++; }
            }
            result = val_float(total > 1 ? 1.0 / (double)total : 0.0);
        } else if (strcmp(method, "request_id") == 0) {
            result = val_str(fv->request_id);
        } else {
            interp_error(interp, node->line,
                "FederatedValue has no method '%s'", method);
        }

    } else if (obj->type == VAL_USERDATA &&
               strcmp(obj->as.userdata.tag, "channel") == 0) {
#ifdef _WIN32
        /* SpectChannel send/recv — struct defined in modules.c; access via opaque pointer */
        typedef struct {
            Value** queue; int head, tail, cap;
            CRITICAL_SECTION cs; HANDLE semaphore;
        } SpectChannel_;
        SpectChannel_* ch = (SpectChannel_*)obj->as.userdata.ptr;
        if (!ch) { result = val_null(); goto mc_done; }

        if (strcmp(method, "send") == 0) {
            if (argc < 1) { interp_error(interp, node->line, "channel.send() needs 1 arg"); goto mc_done; }
            EnterCriticalSection(&ch->cs);
            /* grow queue if needed */
            if (ch->tail >= ch->cap) {
                int newcap = ch->cap * 2;
                Value** nq = (Value**)realloc(ch->queue, sizeof(Value*) * (size_t)newcap);
                if (!nq) { LeaveCriticalSection(&ch->cs); interp_error(interp, node->line, "channel: out of memory"); goto mc_done; }
                ch->queue = nq; ch->cap = newcap;
            }
            ch->queue[ch->tail++] = val_retain(args[0]);
            LeaveCriticalSection(&ch->cs);
            ReleaseSemaphore(ch->semaphore, 1, NULL);
            result = val_null();
        } else if (strcmp(method, "recv") == 0) {
            WaitForSingleObject(ch->semaphore, INFINITE);
            EnterCriticalSection(&ch->cs);
            Value* v = (ch->head < ch->tail) ? ch->queue[ch->head++] : val_null();
            LeaveCriticalSection(&ch->cs);
            result = v; /* already retained */
        } else {
            interp_error(interp, node->line, "channel has no method '%s'", method);
        }
#else
        if (strcmp(method, "send") == 0 || strcmp(method, "recv") == 0) {
            result = val_null();
        } else {
            interp_error(interp, node->line, "channel has no method '%s'", method);
        }
#endif

    } else if (obj->type == VAL_USERDATA &&
               strcmp(obj->as.userdata.tag, "thread_handle") == 0) {
#ifdef _WIN32
        if (strcmp(method, "join") == 0) {
            HANDLE h = (HANDLE)obj->as.userdata.ptr;
            if (h) WaitForSingleObject(h, INFINITE);
            result = val_null();
        } else {
            interp_error(interp, node->line, "thread_handle has no method '%s'", method);
        }
#else
        result = val_null();
#endif

    } else {
        interp_error(interp, node->line,
            "value of type %s has no methods", val_type_name(obj->type));
    }

mc_done:
    for (int i = 0; i < argc; i++) val_release(args[i]);
    free(args);
    val_release(obj);
    return result;
}

/* =========================================================================
 * eval_index
 * ====================================================================== */

static Value* eval_index(Interpreter* interp, ASTNode* node) {
    Value* obj = interp_eval(interp, node->as.index_expr.obj);
    if (interp->signal == SIG_ERROR) return NULL;
    Value* idx = interp_eval(interp, node->as.index_expr.index);
    if (interp->signal == SIG_ERROR) { val_release(obj); return NULL; }

    Value* result = NULL;

    if (obj->type == VAL_ARRAY) {
        if (idx->type != VAL_INT) {
            interp_error(interp, node->line, "array index must be INT, got %s",
                val_type_name(idx->type));
            goto idx_done;
        }
        int64_t i = idx->as.integer;
        SpectArray* arr = obj->as.array;
        if (i < 0 || (size_t)i >= arr->length) {
            interp_error(interp, node->line,
                "array index %lld out of bounds (length %zu)",
                (long long)i, arr->length);
            goto idx_done;
        }
        result = val_spect(sarray_get(arr, (size_t)i));

    } else if (obj->type == VAL_MATRIX) {
        /* Accept three index forms:
         *   matrix[[r, c]]   — VAL_ARRAY with 2 Specton elements (legacy)
         *   matrix[[r, c]]   — VAL_LIST with 2 int elements (new, from OP_MAKE_LIST)
         *   matrix[r]        — VAL_INT row index → return row as SpectArray
         */
        SpectMatrix* mat = obj->as.matrix;
        if (idx->type == VAL_INT) {
            /* Row access: return the row as a SpectArray */
            int64_t r = idx->as.integer;
            if (r < 0) r += (int64_t)mat->rows;
            if (r < 0 || (size_t)r >= mat->rows) {
                interp_error(interp, node->line,
                    "matrix row index %lld out of range [0, %zu)",
                    (long long)r, mat->rows);
                goto idx_done;
            }
            SpectArray* row_arr = sarray_alloc(mat->cols);
            for (size_t ci2 = 0; ci2 < mat->cols; ci2++)
                sarray_set(row_arr, ci2, smat_get(mat, (size_t)r, ci2));
            result = val_array(row_arr);
        } else if (idx->type == VAL_ARRAY && idx->as.array->length >= 2) {
            size_t r = (size_t)spect_collapse(sarray_get(idx->as.array, 0));
            size_t c = (size_t)spect_collapse(sarray_get(idx->as.array, 1));
            result = val_spect(smat_get(mat, r, c));
        } else if (idx->type == VAL_LIST && idx->as.list->length >= 2) {
            /* VAL_LIST with 2 elements — extract r, c as ints */
            SpectList* sl = idx->as.list;
            int64_t r = 0, c = 0;
            if (sl->items[0]->type == VAL_INT)   r = sl->items[0]->as.integer;
            else if (sl->items[0]->type == VAL_SPECT) r = (int64_t)spect_collapse(sl->items[0]->as.spect);
            if (sl->items[1]->type == VAL_INT)   c = sl->items[1]->as.integer;
            else if (sl->items[1]->type == VAL_SPECT) c = (int64_t)spect_collapse(sl->items[1]->as.spect);
            result = val_spect(smat_get(mat, (size_t)r, (size_t)c));
        } else {
            interp_error(interp, node->line,
                "matrix index must be [row, col] or integer row index");
            goto idx_done;
        }

    } else if (obj->type == VAL_STRUCT_INSTANCE) {
        /* Allow integer field indexing */
        if (idx->type != VAL_INT) {
            interp_error(interp, node->line,
                "struct instance index must be INT");
            goto idx_done;
        }
        int64_t i = idx->as.integer;
        if (i < 0 || i >= obj->as.instance.field_count) {
            interp_error(interp, node->line,
                "struct field index %lld out of range", (long long)i);
            goto idx_done;
        }
        result = val_retain(obj->as.instance.fields[i]);

    } else if (obj->type == VAL_LIST) {
        /* CRITICAL: retain the element BEFORE releasing obj. If obj is a
         * temporary list (refcount 1, e.g. `bytes.unpack(...)[0]`), releasing
         * it first frees the list AND all its elements — so retaining `v`
         * afterward would be a use-after-free / heap corruption. */
        int lidx = (int)val_to_int(idx);
        Value* v = val_list_get(obj, lidx);
        Value* r = v ? val_retain(v) : val_null();
        val_release(idx); val_release(obj);
        return r;
    } else if (obj->type == VAL_STR) {
        /* Read the char into a fresh string BEFORE releasing obj — `sv` points
         * into obj->as.string, which is freed if obj is a temporary. */
        const char* sv = obj->as.string ? obj->as.string : "";
        int sidx = (int)val_to_int(idx);
        if (sidx < 0) sidx = (int)strlen(sv) + sidx;
        Value* r;
        if (sidx < 0 || sidx >= (int)strlen(sv)) {
            r = val_str("");
        } else {
            char ch[2] = { sv[sidx], '\0' };
            r = val_str(ch);
        }
        val_release(idx); val_release(obj);
        return r;
    } else if (obj->type == VAL_MAP) {
        /* Same hazard: retain the value before releasing the (maybe temporary) map. */
        char* k = val_to_string(idx);
        Value* v = val_map_get(obj, k);
        Value* r = v ? val_retain(v) : val_null();
        free(k); val_release(idx); val_release(obj);
        return r;
    } else {
        interp_error(interp, node->line,
            "cannot index value of type %s", val_type_name(obj->type));
    }

idx_done:
    val_release(idx);
    val_release(obj);
    return result;
}

/* =========================================================================
 * eval_array_lit
 * ====================================================================== */

static Value* eval_array_lit(Interpreter* interp, ASTNode* node) {
    NodeList* elems = &node->as.array_lit.elements;
    int n = elems->count;

    /* Check if all elements are Spectons — if so build SpectArray */
    Value** vals = (Value**)calloc(n, sizeof(Value*));
    int all_spect = 1;

    for (int i = 0; i < n; i++) {
        vals[i] = interp_eval(interp, elems->items[i]);
        if (interp->signal == SIG_ERROR) {
            for (int j = 0; j < i; j++) val_release(vals[j]);
            free(vals);
            return NULL;
        }
        if (vals[i]->type != VAL_SPECT) all_spect = 0;
    }

    /* Check if any element is non-Specton (string, list, etc.) — use VAL_LIST */
    int has_nonnumeric = 0;
    for (int i = 0; i < n; i++) {
        if (vals[i]->type != VAL_SPECT && vals[i]->type != VAL_INT &&
            vals[i]->type != VAL_FLOAT) {
            has_nonnumeric = 1; break;
        }
    }
    (void)has_nonnumeric; /* routing uses all_spect; keep for future use */

    /* Routing:
     *   - ALL elements are VAL_SPECT  → VAL_ARRAY (Specton wave data)
     *   - Everything else (empty, ints, floats, strings, mixed) → VAL_LIST
     *     so that [] and [1,2,3] support .sort(), .map(), etc.
     */
    Value* result;
    if (all_spect && n > 0) {
        /* Pure Specton array — low-level wave data */
        SpectArray* arr = sarray_alloc((size_t)n);
        for (int i = 0; i < n; i++) {
            sarray_set(arr, (size_t)i, vals[i]->as.spect);
            val_release(vals[i]);
        }
        result = val_array(arr);
    } else {
        /* Generic list: empty, numeric, string, or mixed */
        Value* lst = val_list_new();
        for (int i = 0; i < n; i++) {
            val_list_append(lst, vals[i]);
            val_release(vals[i]);
        }
        free(vals);
        return lst;
    }

    free(vals);
    return result;
}

/* =========================================================================
 * eval_alloc
 * ====================================================================== */

static Value* eval_alloc(Interpreter* interp, ASTNode* node) {
    TypeNode* ty = &node->as.alloc.type_annot;

    if (strcmp(ty->name, "SpectArray") == 0) {
        size_t n = (ty->ndims >= 1 && ty->dims[0] > 0) ? (size_t)ty->dims[0] : 0;
        return val_array(sarray_zeros(n));
    }

    if (strcmp(ty->name, "SpectMatrix") == 0) {
        size_t rows = (ty->ndims >= 1) ? (size_t)ty->dims[0] : 0;
        size_t cols = (ty->ndims >= 2) ? (size_t)ty->dims[1] : 0;
        return val_matrix(smat_zeros(rows, cols));
    }

    /* For unknown alloc types, return null and warn */
    fprintf(stderr, "warning: alloc of unknown type '%s' at line %d\n",
            ty->name, node->line);
    return val_null();
}

/* =========================================================================
 * interp_eval — expression dispatch
 * ====================================================================== */

Value* interp_eval(Interpreter* interp, ASTNode* expr) {
    if (!expr) return val_null();
    if (interp->signal != SIG_NONE) return NULL;
    if (expr->line > 0) interp->cur_line = expr->line;

    switch (expr->kind) {

    case ND_INT_LIT:
        if (expr->as.int_lit.big)
            return val_bigint(bigint_from_string(expr->as.int_lit.big));
        return val_int(expr->as.int_lit.value);

    case ND_FLOAT_LIT:
        return val_float(expr->as.float_lit.value);

    case ND_STR_LIT:
        return val_str(expr->as.str_lit.value);

    case ND_BOOL_LIT:
        return val_bool(expr->as.bool_lit.value);

    case ND_NULL_LIT:
        return val_null();

    case ND_WAVE_LIT:
        return val_spect(spect_wave(expr->as.wave_lit.weights));

    case ND_RANGE_LIT:
        return val_spect(spect_range(
            (uint8_t)expr->as.range_lit.lo,
            (uint8_t)expr->as.range_lit.hi));

    case ND_ARRAY_LIT:
        return eval_array_lit(interp, expr);

    case ND_LIST_COMP: {
        Value* iterable = interp_eval(interp, expr->as.list_comp.iterable);
        CHECK_ERR_NULL(interp);

        Value* result = val_list_new();

        Env* comp_env = env_new(interp->current_env);
        Env* saved_env = interp->current_env;
        interp->current_env = comp_env;

#define LC_ERROR_RETURN do { \
    interp->current_env = saved_env; \
    env_release(comp_env); \
    val_release(iterable); \
    val_release(result); \
    return NULL; \
} while(0)

        if (iterable->type == VAL_LIST) {
            SpectList* lst = iterable->as.list;
            for (int ci = 0; ci < lst->length; ci++) {
                Value* item = val_retain(lst->items[ci]);
                env_define(comp_env, expr->as.list_comp.var_name, item);
                val_release(item);

                if (expr->as.list_comp.cond) {
                    Value* cond_v = interp_eval(interp, expr->as.list_comp.cond);
                    if (interp->signal == SIG_ERROR) { LC_ERROR_RETURN; }
                    int pass = val_truthy(cond_v);
                    val_release(cond_v);
                    if (!pass) continue;
                }

                Value* mapped = interp_eval(interp, expr->as.list_comp.expr);
                if (interp->signal == SIG_ERROR) { LC_ERROR_RETURN; }
                val_list_append(result, mapped);
                val_release(mapped);
            }
        } else if (iterable->type == VAL_ARRAY) {
            SpectArray* arr = iterable->as.array;
            for (size_t ci = 0; ci < arr->length; ci++) {
                Value* item = val_spect(sarray_get(arr, ci));
                env_define(comp_env, expr->as.list_comp.var_name, item);
                val_release(item);

                if (expr->as.list_comp.cond) {
                    Value* cond_v = interp_eval(interp, expr->as.list_comp.cond);
                    if (interp->signal == SIG_ERROR) { LC_ERROR_RETURN; }
                    int pass = val_truthy(cond_v);
                    val_release(cond_v);
                    if (!pass) continue;
                }

                Value* mapped = interp_eval(interp, expr->as.list_comp.expr);
                if (interp->signal == SIG_ERROR) { LC_ERROR_RETURN; }
                val_list_append(result, mapped);
                val_release(mapped);
            }
        }
        /* Other iterable types (string, int, etc.) could be added here if needed */

#undef LC_ERROR_RETURN

        interp->current_env = saved_env;
        env_release(comp_env);
        val_release(iterable);
        return result;
    }

    case ND_DICT_COMP: {
        Value* iterable = interp_eval(interp, expr->as.dict_comp.iterable);
        CHECK_ERR_NULL(interp);

        Value* result = val_map_new();

        Env* comp_env = env_new(interp->current_env);
        Env* saved_env = interp->current_env;
        interp->current_env = comp_env;

#define DC_ERROR_RETURN do { \
    interp->current_env = saved_env; \
    env_release(comp_env); \
    val_release(iterable); \
    val_release(result); \
    return NULL; \
} while(0)

        if (iterable->type == VAL_LIST) {
            SpectList* lst = iterable->as.list;
            for (int ci = 0; ci < lst->length; ci++) {
                Value* item = val_retain(lst->items[ci]);
                env_define(comp_env, expr->as.dict_comp.var_name, item);
                val_release(item);

                if (expr->as.dict_comp.cond) {
                    Value* cond_v = interp_eval(interp, expr->as.dict_comp.cond);
                    if (interp->signal == SIG_ERROR) { DC_ERROR_RETURN; }
                    int pass = val_truthy(cond_v);
                    val_release(cond_v);
                    if (!pass) continue;
                }

                Value* kv = interp_eval(interp, expr->as.dict_comp.key_expr);
                if (interp->signal == SIG_ERROR) { DC_ERROR_RETURN; }
                Value* vv = interp_eval(interp, expr->as.dict_comp.val_expr);
                if (interp->signal == SIG_ERROR) { val_release(kv); DC_ERROR_RETURN; }
                char* key_str = val_to_string(kv);
                val_map_set(result, key_str, vv);
                free(key_str);
                val_release(kv);
                val_release(vv);
            }
        } else if (iterable->type == VAL_ARRAY) {
            SpectArray* arr = iterable->as.array;
            for (size_t ci = 0; ci < arr->length; ci++) {
                Value* item = val_spect(sarray_get(arr, ci));
                env_define(comp_env, expr->as.dict_comp.var_name, item);
                val_release(item);

                if (expr->as.dict_comp.cond) {
                    Value* cond_v = interp_eval(interp, expr->as.dict_comp.cond);
                    if (interp->signal == SIG_ERROR) { DC_ERROR_RETURN; }
                    int pass = val_truthy(cond_v);
                    val_release(cond_v);
                    if (!pass) continue;
                }

                Value* kv = interp_eval(interp, expr->as.dict_comp.key_expr);
                if (interp->signal == SIG_ERROR) { DC_ERROR_RETURN; }
                Value* vv = interp_eval(interp, expr->as.dict_comp.val_expr);
                if (interp->signal == SIG_ERROR) { val_release(kv); DC_ERROR_RETURN; }
                char* key_str = val_to_string(kv);
                val_map_set(result, key_str, vv);
                free(key_str);
                val_release(kv);
                val_release(vv);
            }
        }

#undef DC_ERROR_RETURN

        interp->current_env = saved_env;
        env_release(comp_env);
        val_release(iterable);
        return result;
    }

    case ND_DICT_LIT: {
        Value* map = val_map_new();
        for (int i = 0; i < expr->as.dict_lit.keys.count; i++) {
            Value* key = interp_eval(interp, expr->as.dict_lit.keys.items[i]);
            if (interp->signal == SIG_ERROR) { val_release(map); return NULL; }
            Value* val = interp_eval(interp, expr->as.dict_lit.values.items[i]);
            if (interp->signal == SIG_ERROR) { val_release(key); val_release(map); return NULL; }
            char* key_str = val_to_string(key);
            val_map_set(map, key_str, val);
            free(key_str);
            val_release(key);
            val_release(val);
        }
        return map;
    }

    case ND_FSTR_LIT: {
        /* f-string: parts[] are literal string segments, exprs[] are interpolated
         * expressions. The layout is: parts[0] expr[0] parts[1] expr[1] ... parts[n] */
        int part_count = expr->as.fstr_lit.part_count;
        int expr_count = expr->as.fstr_lit.expr_count;

        /* Estimate initial buffer */
        size_t out_cap = 256;
        size_t out_len = 0;
        char*  out     = (char*)malloc(out_cap);
        out[0] = '\0';

#define FSTR_APPEND(src, src_len) do {                                      \
    size_t _n = (src_len);                                                  \
    while (out_len + _n + 1 >= out_cap) { out_cap *= 2;                     \
        out = (char*)realloc(out, out_cap); }                               \
    memcpy(out + out_len, (src), _n);                                       \
    out_len += _n; out[out_len] = '\0';                                     \
} while(0)

        for (int i = 0; i < part_count || i < expr_count; i++) {
            /* Append literal part i (if it exists) */
            if (i < part_count && expr->as.fstr_lit.parts && expr->as.fstr_lit.parts[i]) {
                const char* seg = expr->as.fstr_lit.parts[i];
                FSTR_APPEND(seg, strlen(seg));
            }
            /* Append evaluated expression i (if it exists) */
            if (i < expr_count && expr->as.fstr_lit.exprs && expr->as.fstr_lit.exprs[i]) {
                Value* ev = interp_eval(interp, expr->as.fstr_lit.exprs[i]);
                if (interp->signal == SIG_ERROR) { free(out); return NULL; }
                char* es = val_to_string(ev);
                FSTR_APPEND(es, strlen(es));
                free(es);
                val_release(ev);
            }
        }
#undef FSTR_APPEND

        Value* result = (Value*)calloc(1, sizeof(Value));
        result->ref_count = 1;
        result->type      = VAL_STR;
        result->as.string = out;
        return result;
    }

    case ND_IDENT: {
        const char* name = expr->as.ident.name;
        Value* v = env_get(interp->current_env, name);
        if (!v) {
            interp_error(interp, expr->line,
                "undefined variable '%s'", name);
            return NULL;
        }
        return val_retain(v);
    }

    case ND_BINARY:
        return eval_binary(interp, expr);

    case ND_UNARY:
        return eval_unary(interp, expr);

    case ND_CALL:
        return eval_call(interp, expr);

    case ND_METHOD_CALL:
        return eval_method_call(interp, expr);

    case ND_INDEX:
        return eval_index(interp, expr);

    case ND_ATTRIBUTE: {
        Value* obj = interp_eval(interp, expr->as.attribute.obj);
        if (interp->signal == SIG_ERROR) return NULL;
        const char* attr = expr->as.attribute.attr;

        if (obj->type == VAL_STRUCT_INSTANCE) {
            /* Search fields */
            for (int i = 0; i < obj->as.instance.field_count; i++) {
                if (strcmp(obj->as.instance.field_names[i], attr) == 0) {
                    Value* fv = val_retain(obj->as.instance.fields[i]);
                    val_release(obj);
                    return fv;
                }
            }
            /* Search methods env */
            Value* mv = env_get(obj->as.instance.methods, attr);
            if (mv) {
                Value* retained = val_retain(mv);
                val_release(obj);
                return retained;
            }
            interp_error(interp, expr->line,
                "struct '%s' has no field or method '%s'",
                obj->as.instance.type_name, attr);
            val_release(obj);
            return NULL;
        }

        /* Allow length / rows / cols shorthand on array/matrix */
        if (obj->type == VAL_ARRAY) {
            if (strcmp(attr, "length") == 0) {
                Value* r = val_int((int64_t)obj->as.array->length);
                val_release(obj);
                return r;
            }
        }
        if (obj->type == VAL_MATRIX) {
            if (strcmp(attr, "rows") == 0) {
                Value* r = val_int((int64_t)obj->as.matrix->rows);
                val_release(obj);
                return r;
            }
            if (strcmp(attr, "cols") == 0) {
                Value* r = val_int((int64_t)obj->as.matrix->cols);
                val_release(obj);
                return r;
            }
        }

        /* VAL_MAP: look up attr as a key in the map */
        if (obj->type == VAL_MAP) {
            Value* v = val_map_get(obj, attr);
            if (v) {
                Value* retained = val_retain(v);
                val_release(obj);
                return retained;
            }
            interp_error(interp, expr->line, "map has no key '%s'", attr);
            val_release(obj);
            return NULL;
        }

        interp_error(interp, expr->line,
            "attribute '%s' not found on %s value",
            attr, val_type_name(obj->type));
        val_release(obj);
        return NULL;
    }

    case ND_ALLOC:
        return eval_alloc(interp, expr);

    case ND_RANGE_EXPR:
        /* ND_RANGE_EXPR is handled by exec_for; if reached here return null. */
        return val_null();

    case ND_FEDERATED_EXPR: {
        Value* q_val = interp_eval(interp, expr->as.federated_expr.question);
        if (interp->signal == SIG_ERROR) return NULL;
        char* q_str = val_to_string(q_val);
        val_release(q_val);

        int min_votes = 1, timeout_s = 60;
        if (expr->as.federated_expr.min_votes) {
            Value* mv = interp_eval(interp, expr->as.federated_expr.min_votes);
            if (mv) { if (mv->type == VAL_INT) min_votes = (int)mv->as.integer;
                      val_release(mv); }
            if (interp->signal == SIG_ERROR) { free(q_str); return NULL; }
        }
        if (expr->as.federated_expr.timeout) {
            Value* tv = interp_eval(interp, expr->as.federated_expr.timeout);
            if (tv) { if (tv->type == VAL_INT) timeout_s = (int)tv->as.integer;
                      val_release(tv); }
            if (interp->signal == SIG_ERROR) { free(q_str); return NULL; }
        }

        /* Look up agent key */
        const char* kn = expr->as.federated_expr.key_var;
        if (!kn[0]) kn = "key";
        Value* kv = env_get(interp->current_env, kn);
        if (!kv) kv = env_get(interp->current_env, "__agent_key__");
        const char* key_str = (kv && kv->type == VAL_STR && kv->as.string)
                               ? kv->as.string : "";

        char request_id[64] = {0};

        /* POST /federation/broadcast */
        {
            size_t qlen = strlen(q_str);
            char* eq = (char*)malloc(qlen * 2 + 8);
            if (eq) {
                size_t qi = 0, di = 0;
                while (q_str[qi] && di + 4 < qlen * 2 + 6) {
                    if      (q_str[qi] == '"')  { eq[di++]='\\'; eq[di++]='"'; }
                    else if (q_str[qi] == '\\') { eq[di++]='\\'; eq[di++]='\\'; }
                    else if (q_str[qi] == '\n') { eq[di++]='\\'; eq[di++]='n'; }
                    else eq[di++] = q_str[qi];
                    qi++;
                }
                eq[di] = 0;

                size_t body_cap = strlen(eq) + strlen(key_str) + 128;
                char* fbody = (char*)malloc(body_cap);
                if (fbody) {
                    snprintf(fbody, body_cap,
                        "{\"key\":\"%s\",\"question\":\"%s\","
                        "\"min_responses\":%d,\"timeout_s\":%d}",
                        key_str, eq, min_votes, timeout_s);

                    char resp[512] = {0};
                    fed_local_post("/federation/broadcast", fbody, resp, sizeof(resp));

                    /* Extract request_id from response */
                    const char* ip = strstr(resp, "\"request_id\":\"");
                    if (ip) {
                        ip += 14;
                        int ri = 0;
                        while (*ip && *ip != '"' && ri < 63)
                            request_id[ri++] = *ip++;
                        request_id[ri] = 0;
                    }
                    free(fbody);
                }
                free(eq);
            }
        }
        free(q_str);

        FedVal* fv = (FedVal*)calloc(1, sizeof(FedVal));
        if (fv) {
            snprintf(fv->request_id, 64, "%.63s", request_id);
            fv->min_votes = min_votes;
            fv->timeout_s = timeout_s;
        }
        return val_userdata(fv, "FederatedValue", fedval_free);
    }

    case ND_FUNC_DEF: {
        /* Anonymous function expression: func(params): body */
        NodeList* params = &expr->as.func_def.params;
        int nparams = params->count;
        char** param_names = (char**)calloc(nparams + 1, sizeof(char*));
        for (int i = 0; i < nparams; i++)
            param_names[i] = strdup(params->items[i]->as.param.name);
        Value* fn = val_func(
            expr->as.func_def.name[0] ? expr->as.func_def.name : "<lambda>",
            param_names, nparams,
            expr, interp->current_env, expr->as.func_def.is_method
        );
        fn->as.func.is_async = expr->as.func_def.is_async;
        for (int i = 0; i < nparams; i++) free(param_names[i]);
        free(param_names);
        return fn;
    }

    case ND_WALRUS: {
        Value* v = interp_eval(interp, expr->as.walrus.value);
        CHECK_ERR_NULL(interp);
        /* Assign to name in current scope (walk-up like normal assignment) */
        if (!env_set(interp->current_env, expr->as.walrus.name, v)) {
            env_define(interp->current_env, expr->as.walrus.name, v);
        }
        return v; /* return the value (don't release — caller owns it) */
    }

    case ND_SLICE: {
        Value* obj = interp_eval(interp, expr->as.slice.object);
        CHECK_ERR_NULL(interp);

        /* Evaluate start/stop/step (use sentinel INT64_MIN to mean "omitted") */
        int64_t start_v = 0, stop_v = 0, step_v = 1;
        int start_given = 0, stop_given = 0, step_given = 0;

        if (expr->as.slice.start) {
            Value* sv = interp_eval(interp, expr->as.slice.start);
            if (interp->signal == SIG_ERROR) { val_release(obj); return NULL; }
            start_v = (sv->type == VAL_INT) ? sv->as.integer : (int64_t)sv->as.number;
            val_release(sv);
            start_given = 1;
        }
        if (expr->as.slice.stop) {
            Value* sv = interp_eval(interp, expr->as.slice.stop);
            if (interp->signal == SIG_ERROR) { val_release(obj); return NULL; }
            stop_v = (sv->type == VAL_INT) ? sv->as.integer : (int64_t)sv->as.number;
            val_release(sv);
            stop_given = 1;
        }
        if (expr->as.slice.step) {
            Value* sv = interp_eval(interp, expr->as.slice.step);
            if (interp->signal == SIG_ERROR) { val_release(obj); return NULL; }
            step_v = (sv->type == VAL_INT) ? sv->as.integer : (int64_t)sv->as.number;
            val_release(sv);
            step_given = 1;
        }
        (void)step_given;

        if (step_v == 0) {
            interp_error(interp, expr->line, "slice step cannot be zero");
            val_release(obj); return NULL;
        }

        if (obj->type == VAL_LIST) {
            SpectList* lst = obj->as.list;
            int64_t len = (int64_t)lst->length;

            /* Normalize */
            if (!start_given) start_v = (step_v > 0) ? 0 : len - 1;
            if (!stop_given)  stop_v  = (step_v > 0) ? len : -(len + 1);

            /* Handle negative */
            if (start_v < 0) start_v = len + start_v;
            if (stop_v  < 0) stop_v  = len + stop_v;

            /* Clamp */
            if (step_v > 0) {
                if (start_v < 0) start_v = 0;
                if (start_v > len) start_v = len;
                if (stop_v < 0) stop_v = 0;
                if (stop_v > len) stop_v = len;
            } else {
                if (start_v >= len) start_v = len - 1;
                if (start_v < -1) start_v = -1;
                if (stop_v >= len) stop_v = len;
            }

            Value* result = val_list_new();
            int64_t i = start_v;
            while (step_v > 0 ? (i < stop_v) : (i > stop_v)) {
                if (i >= 0 && i < len) {
                    Value* item = lst->items[i];
                    if (item) val_list_append(result, val_retain(item));
                    else val_list_append_own(result, val_null());
                }
                i += step_v;
            }
            val_release(obj);
            return result;

        } else if (obj->type == VAL_STR) {
            const char* sv = obj->as.string ? obj->as.string : "";
            /* Work in bytes for ASCII; for now use byte indexing */
            int64_t len = (int64_t)strlen(sv);

            if (!start_given) start_v = (step_v > 0) ? 0 : len - 1;
            if (!stop_given)  stop_v  = (step_v > 0) ? len : -(len + 1);

            if (start_v < 0) start_v = len + start_v;
            if (stop_v  < 0) stop_v  = len + stop_v;

            if (step_v > 0) {
                if (start_v < 0) start_v = 0;
                if (start_v > len) start_v = len;
                if (stop_v < 0) stop_v = 0;
                if (stop_v > len) stop_v = len;
            } else {
                if (start_v >= len) start_v = len - 1;
                if (start_v < -1) start_v = -1;
                if (stop_v >= len) stop_v = len;
            }

            /* Build result string */
            size_t result_cap = 64;
            char* buf = (char*)malloc(result_cap);
            size_t buf_len = 0;
            if (!buf) { val_release(obj); return val_str(""); }

            int64_t ci = start_v;
            while (step_v > 0 ? (ci < stop_v) : (ci > stop_v)) {
                if (ci >= 0 && ci < len) {
                    if (buf_len + 2 >= result_cap) {
                        result_cap *= 2;
                        char* nb = (char*)realloc(buf, result_cap);
                        if (!nb) { free(buf); val_release(obj); return val_str(""); }
                        buf = nb;
                    }
                    buf[buf_len++] = sv[ci];
                }
                ci += step_v;
            }
            buf[buf_len] = '\0';
            val_release(obj);
            return val_str_own(buf);
        } else {
            interp_error(interp, expr->line,
                "slice requires a list or string, got %s", val_type_name(obj->type));
            val_release(obj);
            return NULL;
        }
    }

    /* ------------------------------------------------------------------ */
    case ND_AWAIT: {
        /* Evaluate the inner expression */
        Value* inner = interp_eval(interp, expr->as.await_expr.expr);
        CHECK_ERR_NULL(interp);

        /* If it's a Future map ({__type__: "Future", __value__: v}), unwrap it */
        if (inner && inner->type == VAL_MAP) {
            Value* type_tag = val_map_get(inner, "__type__");
            if (type_tag && type_tag->type == VAL_STR &&
                strcmp(type_tag->as.string, "Future") == 0) {
                Value* wrapped = val_map_get(inner, "__value__");
                Value* result = wrapped ? val_retain(wrapped) : val_null();
                val_release(inner);
                return result;
            }
        }

        /* If it's an async VAL_FUNC, call it immediately (eager/synchronous) */
        if (inner && inner->type == VAL_FUNC && inner->as.func.is_async) {
            Value* result = call_func(interp, inner, NULL, 0, expr->line);
            val_release(inner);
            if (interp->signal == SIG_ERROR) return NULL;
            /* Unwrap Future if call_func returned one */
            if (result && result->type == VAL_MAP) {
                Value* type_tag = val_map_get(result, "__type__");
                if (type_tag && type_tag->type == VAL_STR &&
                    strcmp(type_tag->as.string, "Future") == 0) {
                    Value* wrapped = val_map_get(result, "__value__");
                    Value* unwrapped = wrapped ? val_retain(wrapped) : val_null();
                    val_release(result);
                    return unwrapped;
                }
            }
            return result ? result : val_null();
        }

        /* Otherwise just pass the value through */
        return inner;
    }

    default:
        interp_error(interp, expr->line,
            "interp_eval: unhandled node kind %d", (int)expr->kind);
        return NULL;
    }
}
