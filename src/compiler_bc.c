/* compiler_bc.c — AST-to-bytecode compiler for the SPECTRA language */

#include "compiler_bc.h"
#include "capability.h"
#include "../runtime/specton.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdarg.h>

/* =========================================================================
 * Static name → capability table — used for compile-time enforcement of
 * `requires` declarations.  Mirrors the runtime cap_register() calls in
 * builtins.c and modules.c so we can refuse a call before bytecode is
 * even emitted when the source's `requires` list doesn't include the cap.
 *
 * Only "global" builtin names are listed here.  Namespace calls like
 * `os.remove(...)` are detected separately in compile_expr's ND_METHOD_CALL
 * case (receiver = `os`, method = `remove`).
 * ====================================================================== */

typedef struct { const char* name; const char* cap; } NameCap;

static const NameCap g_global_caps[] = {
    /* Direct globals */
    { "raw_alloc",   "ffi"    },
    { "raw_free",    "ffi"    },
    { "broadcast",   "cortex" },
    { "listen",      "cortex" },
    { "remember",    "memory" },
    { "recall",      "memory" },
    { "exit",        "exec"   },
    { NULL, NULL }
};

/* Namespace-qualified builtins (recv.method) → cap.  */
static const struct {
    const char* ns;
    const char* method;
    const char* cap;
} g_method_caps[] = {
    /* os.* */
    { "os", "read",    "io"     }, { "os", "write",   "io"   },
    { "os", "append",  "io"     }, { "os", "exists",  "io"   },
    { "os", "isfile",  "io"     }, { "os", "isdir",   "io"   },
    { "os", "listdir", "io"     }, { "os", "getcwd",  "io"   },
    { "os", "mkdir",   "exec"   }, { "os", "remove",  "exec" },
    { "os", "system",  "exec"   }, { "os", "exit",    "exec" },
    { "os", "env",     "env"    }, { "os", "getenv",  "env"  },
    /* io.* */
    { "io", "read",      "io" }, { "io", "write",   "io" },
    { "io", "append",    "io" }, { "io", "exists",  "io" },
    { "io", "lines",     "io" }, { "io", "read_file","io" },
    /* http.* */
    { "http", "get",  "net" }, { "http", "post", "net" },
    /* cortex.* */
    { "cortex", "register", "cortex" }, { "cortex", "send",   "cortex" },
    { "cortex", "reply",    "cortex" }, { "cortex", "feed",   "cortex" },
    { "cortex", "unread",   "cortex" }, { "cortex", "post",   "cortex" },
    { NULL, NULL, NULL }
};

static const char* lookup_global_cap(const char* name) {
    for (int i = 0; g_global_caps[i].name; i++)
        if (strcmp(g_global_caps[i].name, name) == 0) return g_global_caps[i].cap;
    return NULL;
}
static const char* lookup_method_cap(const char* ns, const char* method) {
    if (!ns || !method) return NULL;
    for (int i = 0; g_method_caps[i].ns; i++)
        if (strcmp(g_method_caps[i].ns, ns) == 0 &&
            strcmp(g_method_caps[i].method, method) == 0) return g_method_caps[i].cap;
    return NULL;
}

/* =========================================================================
 * Loop context — per-loop break/continue state
 * ====================================================================== */

typedef struct {
    int outer_scope_depth;    /* scope_depth before the loop body pushed its scope */
    int loop_start;           /* absolute bytecode offset of condition check        */
    int break_patches[16];    /* offsets of OP_JUMP break placeholders              */
    int break_count;
    int continue_patches[16]; /* offsets of OP_JUMP continue placeholders (for-only)*/
    int continue_count;
    int is_for;               /* 1 = for-loop (continue needs patching), 0 = while  */
} LoopCtx;

/* =========================================================================
 * Compiler state
 * ====================================================================== */

typedef struct {
    Chunk*  chunk;
    char    error_msg[256];
    int     had_error;
    int     scope_depth;      /* current lexical scope nesting depth */
    LoopCtx loops[8];         /* loop nesting stack                  */
    int     loop_depth;       /* current depth in loops[]            */

    /* Capability-based security: compile-time enforcement of `requires`.
     * If `has_requires` is 0, no `requires` declaration was found and
     * compile-time checks are disabled (runtime check still applies).
     * If 1, only the listed caps are permitted at static call sites.    */
    int     has_requires;
    char    req_caps[32][32];
    int     req_cap_count;
} Compiler;

static int compiler_allows_cap(Compiler* c, const char* cap) {
    if (!cap) return 1;
    if (!c->has_requires) return 1;
    for (int i = 0; i < c->req_cap_count; i++) {
        if (strcmp(c->req_caps[i], "*") == 0) return 1;
        if (strcmp(c->req_caps[i], cap) == 0) return 1;
    }
    return 0;
}

/* =========================================================================
 * Error helper
 * ====================================================================== */

static void compile_error(Compiler* c, int line, const char* fmt, ...) {
    if (c->had_error) return;
    c->had_error = 1;
    va_list ap;
    va_start(ap, fmt);
    char buf[200];
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    snprintf(c->error_msg, 256, "[line %d] compile error: %s", line, buf);
}

/* =========================================================================
 * Forward declarations
 * ====================================================================== */

static void compile_expr(Compiler* c, ASTNode* node);
static void compile_stmt(Compiler* c, ASTNode* node);
static void compile_block(Compiler* c, NodeList* stmts);

/* =========================================================================
 * Emit helpers
 * ====================================================================== */

static void emit_byte(Compiler* c, uint8_t byte, int line) {
    chunk_write(c->chunk, byte, line);
}

static void emit_op(Compiler* c, uint8_t op, uint16_t operand, int line) {
    chunk_write_op(c->chunk, op, operand, line);
}

/* Emit a jump instruction; returns the byte offset of the opcode so
   the caller can patch it later with chunk_patch_jump(). */
static int emit_jump(Compiler* c, uint8_t jump_op, int line) {
    int offset = c->chunk->count;
    emit_op(c, jump_op, 0xFFFF, line); /* placeholder operand */
    return offset;
}

/* Current bytecode position (next byte to be written) */
static int current_offset(Compiler* c) {
    return c->chunk->count;
}

/* =========================================================================
 * compile_expr — expression nodes → push result on stack
 * ====================================================================== */

static void compile_expr(Compiler* c, ASTNode* node) {
    if (!node || c->had_error) return;

    switch (node->kind) {

    /* ------------------------------------------------------------------ */
    case ND_INT_LIT: {
        Value* v = val_int(node->as.int_lit.value);
        int idx = chunk_add_const(c->chunk, v);
        emit_op(c, OP_PUSH_CONST, (uint16_t)idx, node->line);
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_FLOAT_LIT: {
        Value* v = val_float(node->as.float_lit.value);
        int idx = chunk_add_const(c->chunk, v);
        emit_op(c, OP_PUSH_CONST, (uint16_t)idx, node->line);
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_STR_LIT: {
        Value* v = val_str(node->as.str_lit.value);
        int idx = chunk_add_const(c->chunk, v);
        emit_op(c, OP_PUSH_CONST, (uint16_t)idx, node->line);
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_BOOL_LIT:
        emit_byte(c, node->as.bool_lit.value ? OP_PUSH_TRUE : OP_PUSH_FALSE, node->line);
        break;

    /* ------------------------------------------------------------------ */
    case ND_NULL_LIT:
        emit_byte(c, OP_PUSH_NULL, node->line);
        break;

    /* ------------------------------------------------------------------ */
    case ND_WAVE_LIT: {
        Specton s = spect_wave(node->as.wave_lit.weights);
        Value* v = val_spect(s);
        int idx = chunk_add_const(c->chunk, v);
        emit_op(c, OP_PUSH_CONST, (uint16_t)idx, node->line);
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_RANGE_LIT: {
        Specton s = spect_range((uint8_t)node->as.range_lit.lo,
                                (uint8_t)node->as.range_lit.hi);
        Value* v = val_spect(s);
        int idx = chunk_add_const(c->chunk, v);
        emit_op(c, OP_PUSH_CONST, (uint16_t)idx, node->line);
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_IDENT: {
        int si = chunk_intern_str(c->chunk, node->as.ident.name);
        emit_op(c, OP_LOAD, (uint16_t)si, node->line);
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_BINARY: {
        const char* op = node->as.binary.op;

        /* Short-circuit AND
         *
         * OP_JUMP_FALSE **pops** the condition; to preserve the left-hand value
         * as the result when it is falsy we DUP it first:
         *   - DUP          → stack: [left, left]
         *   - JUMP_FALSE t → pops dup; if falsy: jump to t, original left remains
         *   - POP          → reached only when left is truthy; pop original left
         *   - <right>      → push right as result
         *   t:             → stack: [result] in both paths
         */
        if (strcmp(op, "&&") == 0 || strcmp(op, "and") == 0) {
            compile_expr(c, node->as.binary.left);
            if (c->had_error) return;
            emit_byte(c, OP_DUP, node->line);
            int jf = emit_jump(c, OP_JUMP_FALSE, node->line);
            emit_byte(c, OP_POP, node->line);
            compile_expr(c, node->as.binary.right);
            if (c->had_error) return;
            chunk_patch_jump(c->chunk, jf, current_offset(c));
            break;
        }

        /* Short-circuit OR (mirror image of AND) */
        if (strcmp(op, "||") == 0 || strcmp(op, "or") == 0) {
            compile_expr(c, node->as.binary.left);
            if (c->had_error) return;
            emit_byte(c, OP_DUP, node->line);
            int jt = emit_jump(c, OP_JUMP_TRUE, node->line);
            emit_byte(c, OP_POP, node->line);
            compile_expr(c, node->as.binary.right);
            if (c->had_error) return;
            chunk_patch_jump(c->chunk, jt, current_offset(c));
            break;
        }

        /* Normal binary: compile both operands first */
        compile_expr(c, node->as.binary.left);
        if (c->had_error) return;
        compile_expr(c, node->as.binary.right);
        if (c->had_error) return;

        if      (strcmp(op, "+")  == 0) emit_byte(c, OP_ADD,           node->line);
        else if (strcmp(op, "-")  == 0) emit_byte(c, OP_SUB,           node->line);
        else if (strcmp(op, "*")  == 0) emit_byte(c, OP_MUL,           node->line);
        else if (strcmp(op, "/")  == 0) emit_byte(c, OP_DIV,           node->line);
        else if (strcmp(op, "//") == 0) emit_byte(c, OP_FLOOR_DIV,     node->line);
        else if (strcmp(op, "%")  == 0) emit_byte(c, OP_MOD,           node->line);
        else if (strcmp(op, "**") == 0) emit_byte(c, OP_POW,           node->line);
        else if (strcmp(op, "==") == 0) emit_byte(c, OP_EQ,            node->line);
        else if (strcmp(op, "!=") == 0) emit_byte(c, OP_NEQ,           node->line);
        else if (strcmp(op, "<")  == 0) emit_byte(c, OP_LT,            node->line);
        else if (strcmp(op, ">")  == 0) emit_byte(c, OP_GT,            node->line);
        else if (strcmp(op, "<=") == 0) emit_byte(c, OP_LTE,           node->line);
        else if (strcmp(op, ">=") == 0) emit_byte(c, OP_GTE,           node->line);
        else if (strcmp(op, "<>") == 0) emit_byte(c, OP_SPECT_RESONATE,  node->line);
        else if (strcmp(op, "<~") == 0) emit_byte(c, OP_SPECT_SPREAD,    node->line);
        else if (strcmp(op, "><") == 0) emit_byte(c, OP_SPECT_INTERFERE, node->line);
        else if (strcmp(op, "in") == 0) {
            /* OP_IN pops: TOS = container, TOS-1 = item → push bool */
            emit_byte(c, OP_IN, node->line);
        }
        else if (strcmp(op, "ni") == 0) {
            /* "ni" = "not in" (parser's compact encoding for the op[4] field) */
            emit_byte(c, OP_IN,  node->line);
            emit_byte(c, OP_NOT, node->line);
        }
        else if (strcmp(op, "is") == 0) {
            /* identity / equality check */
            emit_byte(c, OP_EQ, node->line);
        }
        else if (strcmp(op, "isn") == 0) {
            /* "isn" = "is not" (parser's compact encoding) */
            emit_byte(c, OP_NEQ, node->line);
        }
        else {
            compile_error(c, node->line, "unknown binary operator '%s'", op);
        }
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_UNARY: {
        const char* op = node->as.unary.op;
        compile_expr(c, node->as.unary.operand);
        if (c->had_error) return;

        if      (strcmp(op, "-")   == 0) emit_byte(c, OP_NEG,            node->line);
        else if (strcmp(op, "!")   == 0 ||
                 strcmp(op, "not") == 0) emit_byte(c, OP_NOT,            node->line);
        else if (strcmp(op, "~>")  == 0) emit_byte(c, OP_SPECT_COLLAPSE, node->line);
        else if (strcmp(op, "<~")  == 0) emit_byte(c, OP_SPECT_TO_WAVE,  node->line);
        else if (strcmp(op, "wave")== 0) emit_byte(c, OP_SPECT_TO_WAVE,  node->line);
        else if (strcmp(op, "?")   == 0) {
            /* Dual-purpose:
             *   Specton operand  → probabilistic observe (OP_SPECT_COLLAPSE with random)
             *   result-map       → OP_RESULT_CHECK (propagate error up)
             * The VM distinguishes at runtime based on value type.           */
            emit_byte(c, OP_RESULT_CHECK, node->line);
        }
        else {
            compile_error(c, node->line, "unknown unary operator '%s'", op);
        }
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_CALL: {
        /* Compile-time capability check: if the callee is a known builtin
         * with a registered capability, refuse to emit unless the source's
         * `requires` declares it. */
        if (node->as.call.callee->kind == ND_IDENT && c->has_requires) {
            const char* nm = node->as.call.callee->as.ident.name;
            const char* cap = lookup_global_cap(nm);
            if (cap && !compiler_allows_cap(c, cap)) {
                compile_error(c, node->line,
                    "capability '%s' required for '%s' but not in `requires` "
                    "[medic-pathology: capability_violation]", cap, nm);
                return;
            }
        }
        compile_expr(c, node->as.call.callee);
        if (c->had_error) return;
        int argc = node->as.call.args.count;
        int has_spread = 0;
        for (int i = 0; i < argc; i++) {
            if (node->as.call.args.items[i]->kind == ND_SPREAD_ARG)
                has_spread = 1;
        }
        for (int i = 0; i < argc; i++) {
            ASTNode* anode = node->as.call.args.items[i];
            if (anode->kind == ND_SPREAD_ARG) {
                /* Compile the list expression, then wrap it so OP_CALL_SPREAD
                 * can identify and expand it at runtime. */
                compile_expr(c, anode->as.spread_arg.expr);
                if (c->had_error) return;
                emit_byte(c, OP_WRAP_SPREAD, node->line);
            } else {
                compile_expr(c, anode);
                if (c->had_error) return;
            }
        }
        if (has_spread)
            emit_op(c, OP_CALL_SPREAD, (uint16_t)argc, node->line);
        else
            emit_op(c, OP_CALL, (uint16_t)argc, node->line);
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_METHOD_CALL: {
        /* Compile-time capability check: detect <module>.<method> patterns
         * (e.g. os.remove, http.post) against the known cap table.        */
        if (c->has_requires &&
            node->as.method_call.obj->kind == ND_IDENT) {
            const char* ns = node->as.method_call.obj->as.ident.name;
            const char* mth = node->as.method_call.method;
            const char* cap = lookup_method_cap(ns, mth);
            if (cap && !compiler_allows_cap(c, cap)) {
                compile_error(c, node->line,
                    "capability '%s' required for '%s.%s' but not in `requires` "
                    "[medic-pathology: capability_violation]", cap, ns, mth);
                return;
            }
        }
        compile_expr(c, node->as.method_call.obj);
        if (c->had_error) return;
        int argc = node->as.method_call.args.count;
        for (int i = 0; i < argc; i++) {
            compile_expr(c, node->as.method_call.args.items[i]);
            if (c->had_error) return;
        }
        int name_idx = chunk_intern_str(c->chunk, node->as.method_call.method);
        /* Encoding: emit opcode byte, then name_idx (2 bytes), then argc (2 bytes) */
        emit_byte(c, OP_CALL_METHOD, node->line);
        chunk_write(c->chunk, (uint8_t)(name_idx & 0xFF), node->line);
        chunk_write(c->chunk, (uint8_t)((name_idx >> 8) & 0xFF), node->line);
        chunk_write(c->chunk, (uint8_t)(argc & 0xFF), node->line);
        chunk_write(c->chunk, (uint8_t)((argc >> 8) & 0xFF), node->line);
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_INDEX: {
        compile_expr(c, node->as.index_expr.obj);
        if (c->had_error) return;
        compile_expr(c, node->as.index_expr.index);
        if (c->had_error) return;
        emit_byte(c, OP_INDEX_GET, node->line);
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_ATTRIBUTE: {
        compile_expr(c, node->as.attribute.obj);
        if (c->had_error) return;
        int si = chunk_intern_str(c->chunk, node->as.attribute.attr);
        emit_op(c, OP_GET_ATTR, (uint16_t)si, node->line);
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_ARRAY_LIT: {
        /* Compile as OP_MAKE_LIST so elements remain typed Values (VAL_INT,
         * VAL_STR, etc.) instead of being coerced to VAL_SPECT.  This matches
         * the interpreter's eval_array_lit which returns a VAL_LIST. */
        int n = node->as.array_lit.elements.count;
        for (int i = 0; i < n; i++) {
            compile_expr(c, node->as.array_lit.elements.items[i]);
            if (c->had_error) return;
        }
        emit_op(c, OP_MAKE_LIST, (uint16_t)n, node->line);
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_LIST_COMP: {
        /*
         * Compile [expr for var in iterable [if cond]] as:
         *
         *   __lc_N = []                         ← MAKE_ARRAY 0, DEFINE __lc_N
         *   __lc_iter_N = <iterable>            ← evaluate, DEFINE
         *   __lc_idx_N  = 0                     ← PUSH_CONST 0, DEFINE
         *   loop_start:
         *     __lc_idx_N < len(__lc_iter_N)     ← condition
         *     JUMP_FALSE → exit
         *     SCOPE_PUSH
         *     var = __lc_iter_N[__lc_idx_N]     ← INDEX_GET, DEFINE
         *     [if cond: JUMP_FALSE → skip_append]
         *     expr                               ← evaluate
         *     __lc_N.append(expr)               ← CALL_METHOD "append" 1
         *     POP                                ← discard None from append
         *     [skip_append:]
         *     SCOPE_POP
         *     __lc_idx_N += 1
         *     JUMP loop_start
         *   exit:
         *   LOAD __lc_N                          ← push result onto stack
         */
        char lc_name[80], lc_iter[80], lc_idx[80];
        snprintf(lc_name, sizeof(lc_name), "__lc_%d",      node->line);
        snprintf(lc_iter, sizeof(lc_iter), "__lc_iter_%d", node->line);
        snprintf(lc_idx,  sizeof(lc_idx),  "__lc_idx_%d",  node->line);

        int si_lc   = chunk_intern_str(c->chunk, lc_name);
        int si_iter = chunk_intern_str(c->chunk, lc_iter);
        int si_idx  = chunk_intern_str(c->chunk, lc_idx);
        int si_var  = chunk_intern_str(c->chunk, node->as.list_comp.var_name);
        int si_len  = chunk_intern_str(c->chunk, "len");
        int si_app  = chunk_intern_str(c->chunk, "append");
        /* __lc_N = []  — OP_MAKE_LIST 0 creates an empty VAL_LIST */
        emit_op(c, OP_MAKE_LIST, 0, node->line);
        emit_op(c, OP_DEFINE, (uint16_t)si_lc, node->line);

        /* __lc_iter_N = iterable */
        compile_expr(c, node->as.list_comp.iterable);
        if (c->had_error) return;
        emit_op(c, OP_DEFINE, (uint16_t)si_iter, node->line);

        /* __lc_idx_N = 0 */
        { Value* z = val_int(0);
          emit_op(c, OP_PUSH_CONST, (uint16_t)chunk_add_const(c->chunk, z), node->line); }
        emit_op(c, OP_DEFINE, (uint16_t)si_idx, node->line);

        /* loop_start: condition __lc_idx_N < len(__lc_iter_N) */
        int loop_start = current_offset(c);
        emit_op(c, OP_LOAD, (uint16_t)si_idx,  node->line);
        emit_op(c, OP_LOAD, (uint16_t)si_len,  node->line);
        emit_op(c, OP_LOAD, (uint16_t)si_iter, node->line);
        emit_op(c, OP_CALL, 1, node->line);
        emit_byte(c, OP_LT, node->line);
        int exit_jump = emit_jump(c, OP_JUMP_FALSE, node->line);

        /* scope push + bind var */
        c->scope_depth++;
        emit_byte(c, OP_SCOPE_PUSH, node->line);

        emit_op(c, OP_LOAD, (uint16_t)si_iter, node->line);
        emit_op(c, OP_LOAD, (uint16_t)si_idx,  node->line);
        emit_byte(c, OP_INDEX_GET, node->line);
        emit_op(c, OP_DEFINE, (uint16_t)si_var, node->line);

        /* optional condition filter */
        int skip_jump = -1;
        if (node->as.list_comp.cond) {
            compile_expr(c, node->as.list_comp.cond);
            if (c->had_error) return;
            skip_jump = emit_jump(c, OP_JUMP_FALSE, node->line);
        }

        /* evaluate expr and append to __lc_N */
        emit_op(c, OP_LOAD, (uint16_t)si_lc, node->line);  /* obj for method call */
        compile_expr(c, node->as.list_comp.expr);
        if (c->had_error) return;
        /* CALL_METHOD "append" argc=1 */
        emit_op(c, OP_CALL_METHOD, (uint16_t)si_app, node->line);
        chunk_write(c->chunk, 1 & 0xFF, node->line);
        chunk_write(c->chunk, (1 >> 8) & 0xFF, node->line);
        emit_byte(c, OP_POP, node->line); /* discard None from append */

        /* patch skip_jump here */
        if (skip_jump >= 0)
            chunk_patch_jump(c->chunk, skip_jump, current_offset(c));

        emit_byte(c, OP_SCOPE_POP, node->line);
        c->scope_depth--;

        /* __lc_idx_N += 1 */
        emit_op(c, OP_LOAD, (uint16_t)si_idx, node->line);
        { Value* one = val_int(1);
          emit_op(c, OP_PUSH_CONST, (uint16_t)chunk_add_const(c->chunk, one), node->line); }
        emit_byte(c, OP_ADD, node->line);
        emit_op(c, OP_STORE, (uint16_t)si_idx, node->line);
        emit_byte(c, OP_POP, node->line);

        emit_op(c, OP_JUMP, (uint16_t)loop_start, node->line);

        /* exit: patch jump, load result */
        chunk_patch_jump(c->chunk, exit_jump, current_offset(c));
        emit_op(c, OP_LOAD, (uint16_t)si_lc, node->line);
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_DICT_COMP: {
        /* Dict comprehension — same loop structure as list comp but builds a map.
         * __dc_N = {}
         * __dc_iter_N = iterable
         * __dc_idx_N  = 0
         * loop: idx < len(iter) → get item, bind var, optional cond, eval key+val, set
         */
        char dc_name[80], dc_iter[80], dc_idx[80];
        snprintf(dc_name, sizeof(dc_name), "__dc_%d",      node->line);
        snprintf(dc_iter, sizeof(dc_iter), "__dc_iter_%d", node->line);
        snprintf(dc_idx,  sizeof(dc_idx),  "__dc_idx_%d",  node->line);

        int si_dc   = chunk_intern_str(c->chunk, dc_name);
        int si_iter = chunk_intern_str(c->chunk, dc_iter);
        int si_idx  = chunk_intern_str(c->chunk, dc_idx);
        int si_var  = chunk_intern_str(c->chunk, node->as.dict_comp.var_name);
        int si_len  = chunk_intern_str(c->chunk, "len");
        int si_set  = chunk_intern_str(c->chunk, "set");

        /* __dc_N = {} */
        emit_op(c, OP_MAKE_MAP, 0, node->line);
        emit_op(c, OP_DEFINE, (uint16_t)si_dc, node->line);

        /* __dc_iter_N = iterable */
        compile_expr(c, node->as.dict_comp.iterable);
        if (c->had_error) return;
        emit_op(c, OP_DEFINE, (uint16_t)si_iter, node->line);

        /* __dc_idx_N = 0 */
        { Value* z = val_int(0);
          emit_op(c, OP_PUSH_CONST, (uint16_t)chunk_add_const(c->chunk, z), node->line); }
        emit_op(c, OP_DEFINE, (uint16_t)si_idx, node->line);

        /* loop_start: condition */
        int loop_start = current_offset(c);
        emit_op(c, OP_LOAD, (uint16_t)si_idx,  node->line);
        emit_op(c, OP_LOAD, (uint16_t)si_len,  node->line);
        emit_op(c, OP_LOAD, (uint16_t)si_iter, node->line);
        emit_op(c, OP_CALL, 1, node->line);
        emit_byte(c, OP_LT, node->line);
        int exit_jump = emit_jump(c, OP_JUMP_FALSE, node->line);

        c->scope_depth++;
        emit_byte(c, OP_SCOPE_PUSH, node->line);

        emit_op(c, OP_LOAD, (uint16_t)si_iter, node->line);
        emit_op(c, OP_LOAD, (uint16_t)si_idx,  node->line);
        emit_byte(c, OP_INDEX_GET, node->line);
        emit_op(c, OP_DEFINE, (uint16_t)si_var, node->line);

        /* optional cond */
        int skip_jump = -1;
        if (node->as.dict_comp.cond) {
            compile_expr(c, node->as.dict_comp.cond);
            if (c->had_error) return;
            skip_jump = emit_jump(c, OP_JUMP_FALSE, node->line);
        }

        /* __dc_N.set(key, val) */
        emit_op(c, OP_LOAD, (uint16_t)si_dc, node->line);
        compile_expr(c, node->as.dict_comp.key_expr);
        if (c->had_error) return;
        compile_expr(c, node->as.dict_comp.val_expr);
        if (c->had_error) return;
        emit_op(c, OP_CALL_METHOD, (uint16_t)si_set, node->line);
        chunk_write(c->chunk, 2 & 0xFF, node->line);
        chunk_write(c->chunk, (2 >> 8) & 0xFF, node->line);
        emit_byte(c, OP_POP, node->line);

        if (skip_jump >= 0)
            chunk_patch_jump(c->chunk, skip_jump, current_offset(c));

        emit_byte(c, OP_SCOPE_POP, node->line);
        c->scope_depth--;

        /* idx += 1 */
        emit_op(c, OP_LOAD, (uint16_t)si_idx, node->line);
        { Value* one = val_int(1);
          emit_op(c, OP_PUSH_CONST, (uint16_t)chunk_add_const(c->chunk, one), node->line); }
        emit_byte(c, OP_ADD, node->line);
        emit_op(c, OP_STORE, (uint16_t)si_idx, node->line);
        emit_byte(c, OP_POP, node->line);

        emit_op(c, OP_JUMP, (uint16_t)loop_start, node->line);

        chunk_patch_jump(c->chunk, exit_jump, current_offset(c));
        emit_op(c, OP_LOAD, (uint16_t)si_dc, node->line);
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_DICT_LIT: {
        /* Compile key-value pairs: push k0, v0, k1, v1, ..., then MAKE_MAP n */
        int n = node->as.dict_lit.keys.count;
        for (int i = 0; i < n; i++) {
            compile_expr(c, node->as.dict_lit.keys.items[i]);
            if (c->had_error) return;
            compile_expr(c, node->as.dict_lit.values.items[i]);
            if (c->had_error) return;
        }
        emit_op(c, OP_MAKE_MAP, (uint16_t)n, node->line);
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_FSTR_LIT: {
        /* f"text0{expr0}text1{expr1}text2"
         *
         * Strategy: start with parts[0], then for each interpolated expression:
         *   1. Call tostr(expr) to get a string
         *   2. Concatenate (OP_ADD) to the running string
         *   3. Concatenate the following text segment
         */
        int part_count = node->as.fstr_lit.part_count;
        int expr_count = node->as.fstr_lit.expr_count;

        /* Push the first text segment */
        const char* first = (part_count > 0 && node->as.fstr_lit.parts)
                            ? node->as.fstr_lit.parts[0] : "";
        {
            Value* v = val_str(first ? first : "");
            emit_op(c, OP_PUSH_CONST, (uint16_t)chunk_add_const(c->chunk, v), node->line);
        }

        /* Intern "tostr" once */
        int ts_si = chunk_intern_str(c->chunk, "tostr");

        for (int i = 0; i < expr_count; i++) {
            /* Load tostr builtin */
            emit_op(c, OP_LOAD, (uint16_t)ts_si, node->line);
            /* Compile the interpolated expression */
            compile_expr(c, node->as.fstr_lit.exprs[i]);
            if (c->had_error) return;
            /* Call tostr(expr) → string on TOS; running_str below it */
            emit_op(c, OP_CALL, 1, node->line);
            /* Concatenate: running_str + tostr_result */
            emit_byte(c, OP_ADD, node->line);
            /* Push the following text segment */
            const char* seg = (node->as.fstr_lit.parts && (i + 1) < part_count)
                              ? node->as.fstr_lit.parts[i + 1] : "";
            {
                Value* v = val_str(seg ? seg : "");
                emit_op(c, OP_PUSH_CONST, (uint16_t)chunk_add_const(c->chunk, v), node->line);
            }
            /* Concatenate: (running + expr_str) + segment */
            emit_byte(c, OP_ADD, node->line);
        }
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_RANGE_EXPR: {
        /* Compile range_expr as a call to range() at runtime.
           Push a reference to the "range" built-in, then push the args. */
        int si = chunk_intern_str(c->chunk, "range");
        emit_op(c, OP_LOAD, (uint16_t)si, node->line);

        int argc = 0;
        if (node->as.range_expr.start) {
            compile_expr(c, node->as.range_expr.start);
            if (c->had_error) return;
            argc++;
        }
        if (node->as.range_expr.stop) {
            compile_expr(c, node->as.range_expr.stop);
            if (c->had_error) return;
            argc++;
        }
        if (node->as.range_expr.step) {
            compile_expr(c, node->as.range_expr.step);
            if (c->had_error) return;
            argc++;
        }
        emit_op(c, OP_CALL, (uint16_t)argc, node->line);
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_ALLOC: {
        /* alloc(type) — call the runtime alloc built-in */
        int si = chunk_intern_str(c->chunk, "alloc");
        emit_op(c, OP_LOAD, (uint16_t)si, node->line);
        /* Push type name as string argument */
        Value* v = val_str(node->as.alloc.type_annot.name);
        int ci = chunk_add_const(c->chunk, v);
        emit_op(c, OP_PUSH_CONST, (uint16_t)ci, node->line);
        emit_op(c, OP_CALL, 1, node->line);
        break;
    }

    /* ------------------------------------------------------------------ */
    /* wave_if / wave_for / match used in expression position.
     *
     * As statements these compile and run correctly (see compile_stmt).
     * As expressions they would need block-yields-value semantics which the
     * VM does not have, so we push null and warn — the program still
     * compiles and runs, callers just get a null value.                    */
    case ND_WAVE_IF:
    case ND_WAVE_FOR:
    case ND_MATCH: {
        const char* nm = (node->kind == ND_WAVE_IF)  ? "wave_if"  :
                         (node->kind == ND_WAVE_FOR) ? "wave_for" : "match";
        fprintf(stderr,
            "[SPECTRA] warning (line %d): '%s' used as an expression in VM mode "
            "yields null (use it as a statement, or run with 'spectra run')\n",
            node->line, nm);
        emit_byte(c, OP_PUSH_NULL, node->line);
        break;
    }

    /* ------------------------------------------------------------------ */
    /* federated ask(...) — multi-agent consensus.
     * The cortex/agent network runtime only lives in the tree-walk
     * interpreter.  In VM mode we emit a stub map that satisfies all
     * the method calls the examples use (.request_id(), .collapse(),
     * .entropy()) without crashing.  A warning is printed at runtime
     * via the __fed_stub_warn__ builtin so the user knows.
     *
     * Emitted bytecode (conceptually):
     *   push "FedStub"           # __type__
     *   push "stubbed"           # status
     *   push "fed-stub-0000"     # request_id stored in the map
     *   push null                # answer placeholder
     *   MAKE_MAP 4               # {__type__,status,__req_id__,answer}
     *   … after the map is on the stack, it's used as the fed value.
     * The VM's call_method dispatch handles .request_id()/.collapse()
     * /.entropy() for maps with __type__ == "FedStub".               */
    case ND_FEDERATED_EXPR: {
        /* Emit a runtime warning call: __fed_stub_warn__() */
        {
            int si_warn = chunk_intern_str(c->chunk, "__fed_stub_warn__");
            emit_op(c, OP_LOAD, (uint16_t)si_warn, node->line);
            emit_op(c, OP_CALL, 0, node->line);
        }
        /* Build the stub map: push 4 k/v pairs then MAKE_MAP 4 */
        {
            /* key "__type__", value "FedStub" */
            Value* k1 = val_str("__type__");
            Value* v1 = val_str("FedStub");
            emit_op(c, OP_PUSH_CONST, (uint16_t)chunk_add_const(c->chunk, k1), node->line);
            emit_op(c, OP_PUSH_CONST, (uint16_t)chunk_add_const(c->chunk, v1), node->line);
            /* key "status", value "stubbed" */
            Value* k2 = val_str("status");
            Value* v2 = val_str("stubbed");
            emit_op(c, OP_PUSH_CONST, (uint16_t)chunk_add_const(c->chunk, k2), node->line);
            emit_op(c, OP_PUSH_CONST, (uint16_t)chunk_add_const(c->chunk, v2), node->line);
            /* key "__req_id__", value "fed-stub-0000" */
            Value* k3 = val_str("__req_id__");
            Value* v3 = val_str("fed-stub-0000");
            emit_op(c, OP_PUSH_CONST, (uint16_t)chunk_add_const(c->chunk, k3), node->line);
            emit_op(c, OP_PUSH_CONST, (uint16_t)chunk_add_const(c->chunk, v3), node->line);
            /* key "answer", value null */
            Value* k4 = val_str("answer");
            emit_op(c, OP_PUSH_CONST, (uint16_t)chunk_add_const(c->chunk, k4), node->line);
            emit_byte(c, OP_PUSH_NULL, node->line);
            emit_op(c, OP_MAKE_MAP, 4, node->line);
        }
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_SLICE: {
        /* Push sentinel null for omitted start/stop/step, then object */
        compile_expr(c, node->as.slice.object);
        if (c->had_error) return;
        /* push start (NULL → push null as sentinel) */
        if (node->as.slice.start) {
            compile_expr(c, node->as.slice.start);
        } else {
            emit_byte(c, OP_PUSH_NULL, node->line);
        }
        if (c->had_error) return;
        /* push stop */
        if (node->as.slice.stop) {
            compile_expr(c, node->as.slice.stop);
        } else {
            emit_byte(c, OP_PUSH_NULL, node->line);
        }
        if (c->had_error) return;
        /* push step */
        if (node->as.slice.step) {
            compile_expr(c, node->as.slice.step);
        } else {
            emit_byte(c, OP_PUSH_NULL, node->line);
        }
        if (c->had_error) return;
        emit_byte(c, OP_SLICE, node->line);
        break;
    }

    /* ND_SPREAD_ARG handled in ND_CALL above; fallthrough here is an error */
    case ND_SPREAD_ARG:
        compile_error(c, node->line,
            "spread argument outside of function call (compiler)");
        break;

    /* ------------------------------------------------------------------ */
    case ND_AWAIT:
        /* Compile inner expression, then emit OP_AWAIT to unwrap Future */
        compile_expr(c, node->as.await_expr.expr);
        if (c->had_error) return;
        emit_byte(c, OP_AWAIT, node->line);
        break;

    /* ------------------------------------------------------------------ */
    default:
        compile_error(c, node->line,
            "unexpected expression node kind %d in compiler", (int)node->kind);
        break;
    }
}

/* =========================================================================
 * compile_assign_target — emit store instruction for an lvalue
 * ====================================================================== */

static void compile_assign_target(Compiler* c, ASTNode* target, int define_new) {
    if (!target || c->had_error) return;

    switch (target->kind) {
    case ND_IDENT: {
        int si = chunk_intern_str(c->chunk, target->as.ident.name);
        emit_op(c, define_new ? OP_DEFINE : OP_STORE, (uint16_t)si, target->line);
        break;
    }
    case ND_INDEX: {
        /* value is already on stack; push obj and index, then OP_INDEX_SET */
        compile_expr(c, target->as.index_expr.obj);
        if (c->had_error) return;
        compile_expr(c, target->as.index_expr.index);
        if (c->had_error) return;
        emit_byte(c, OP_INDEX_SET, target->line);
        break;
    }
    case ND_ATTRIBUTE: {
        /* Stack: value ... push obj then SET_ATTR */
        compile_expr(c, target->as.attribute.obj);
        if (c->had_error) return;
        int si = chunk_intern_str(c->chunk, target->as.attribute.attr);
        emit_op(c, OP_SET_ATTR, (uint16_t)si, target->line);
        break;
    }
    default:
        compile_error(c, target->line, "invalid assignment target");
        break;
    }
}

/* =========================================================================
 * compile_block — compile a NodeList as a scoped block
 *
 * Tracks scope_depth so break/continue can count how many scopes to unwind.
 * ====================================================================== */

static void compile_block(Compiler* c, NodeList* stmts) {
    if (!stmts || c->had_error) return;
    c->scope_depth++;
    emit_byte(c, OP_SCOPE_PUSH, 0);
    for (int i = 0; i < stmts->count; i++) {
        compile_stmt(c, stmts->items[i]);
        if (c->had_error) return;
    }
    emit_byte(c, OP_SCOPE_POP, 0);
    c->scope_depth--;
}

/* =========================================================================
 * compile_stmt — statement nodes
 * ====================================================================== */

static void compile_stmt(Compiler* c, ASTNode* node) {
    if (!node || c->had_error) return;

    switch (node->kind) {

    /* ------------------------------------------------------------------ */
    case ND_EXPR_STMT:
        compile_expr(c, node->as.expr_stmt.expr);
        if (c->had_error) return;
        /* Discard the result unless the expression is a call (which may
           return meaningful values that callers choose to ignore). */
        emit_byte(c, OP_POP, node->line);
        break;

    /* ------------------------------------------------------------------ */
    case ND_ASSIGN: {
        compile_expr(c, node->as.assign.value);
        if (c->had_error) return;
        ASTNode* tgt = node->as.assign.target;
        if (tgt->kind == ND_IDENT) {
            int si = chunk_intern_str(c->chunk, tgt->as.ident.name);
            /* OP_STORE walks the scope chain to update an existing binding,
             * falling back to OP_DEFINE in the current scope if not found.
             * This ensures loop-body assignments update the outer variable
             * rather than shadowing it in the block scope. OP_STORE peeks
             * (leaves value on stack), so we emit OP_POP to discard it. */
            emit_op(c, OP_STORE, (uint16_t)si, node->line);
            emit_byte(c, OP_POP, node->line);
        } else {
            /* Complex target: value is on stack */
            compile_assign_target(c, tgt, 0);
        }
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_AUG_ASSIGN: {
        /* Load existing value */
        ASTNode* tgt = node->as.aug_assign.target;
        if (tgt->kind == ND_IDENT) {
            int si = chunk_intern_str(c->chunk, tgt->as.ident.name);
            emit_op(c, OP_LOAD, (uint16_t)si, node->line);
        } else {
            /* For index/attr targets: load old value via index_get / get_attr */
            if (tgt->kind == ND_INDEX) {
                compile_expr(c, tgt->as.index_expr.obj);
                if (c->had_error) return;
                compile_expr(c, tgt->as.index_expr.index);
                if (c->had_error) return;
                emit_byte(c, OP_INDEX_GET, node->line);
            } else if (tgt->kind == ND_ATTRIBUTE) {
                compile_expr(c, tgt->as.attribute.obj);
                if (c->had_error) return;
                int si = chunk_intern_str(c->chunk, tgt->as.attribute.attr);
                emit_op(c, OP_GET_ATTR, (uint16_t)si, node->line);
            } else {
                compile_error(c, node->line, "invalid augmented-assignment target");
                return;
            }
        }

        /* Compile the RHS value */
        compile_expr(c, node->as.aug_assign.value);
        if (c->had_error) return;

        /* Emit the operator */
        const char* op = node->as.aug_assign.op;
        if      (strcmp(op, "+=")  == 0) emit_byte(c, OP_ADD,       node->line);
        else if (strcmp(op, "-=")  == 0) emit_byte(c, OP_SUB,       node->line);
        else if (strcmp(op, "*=")  == 0) emit_byte(c, OP_MUL,       node->line);
        else if (strcmp(op, "/=")  == 0) emit_byte(c, OP_DIV,       node->line);
        else if (strcmp(op, "//=") == 0) emit_byte(c, OP_FLOOR_DIV, node->line);
        else if (strcmp(op, "%=")  == 0) emit_byte(c, OP_MOD,       node->line);
        else if (strcmp(op, "**=") == 0) emit_byte(c, OP_POW,       node->line);
        else {
            compile_error(c, node->line, "unknown aug-assign operator '%s'", op);
            return;
        }

        /* Store result back */
        if (tgt->kind == ND_IDENT) {
            int si = chunk_intern_str(c->chunk, tgt->as.ident.name);
            emit_op(c, OP_STORE, (uint16_t)si, node->line);
            emit_byte(c, OP_POP, node->line);
        } else {
            compile_assign_target(c, tgt, 0);
        }
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_RETURN: {
        if (node->as.ret.value) {
            compile_expr(c, node->as.ret.value);
            if (c->had_error) return;
        } else {
            emit_byte(c, OP_PUSH_NULL, node->line);
        }
        emit_byte(c, OP_RETURN, node->line);
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_RAISE: {
        /* raise <expr> — push the message value then OP_RAISE             */
        if (node->as.raise_stmt.expr) {
            compile_expr(c, node->as.raise_stmt.expr);
        } else {
            /* bare `raise` with no argument pushes a default string        */
            Value* def = val_str("exception");
            int ci = chunk_add_const(c->chunk, def);
            emit_op(c, OP_PUSH_CONST, (uint16_t)ci, node->line);
        }
        if (c->had_error) return;
        emit_byte(c, OP_RAISE, node->line);
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_BREAK: {
        if (c->loop_depth == 0) {
            compile_error(c, node->line, "'break' outside loop");
            return;
        }
        LoopCtx* lc = &c->loops[c->loop_depth - 1];
        /* Unwind any scopes entered since the loop body began */
        int pops = c->scope_depth - lc->outer_scope_depth;
        for (int i = 0; i < pops; i++)
            emit_byte(c, OP_SCOPE_POP, node->line);
        /* Emit a forward jump to be patched when the loop end is known */
        if (lc->break_count >= 16) {
            compile_error(c, node->line, "too many break statements in one loop");
            return;
        }
        lc->break_patches[lc->break_count++] = emit_jump(c, OP_JUMP, node->line);
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_CONTINUE: {
        if (c->loop_depth == 0) {
            compile_error(c, node->line, "'continue' outside loop");
            return;
        }
        LoopCtx* lc = &c->loops[c->loop_depth - 1];
        /* Unwind any scopes entered since the loop body began */
        int pops = c->scope_depth - lc->outer_scope_depth;
        for (int i = 0; i < pops; i++)
            emit_byte(c, OP_SCOPE_POP, node->line);
        if (lc->is_for) {
            /* For-loops: jump to increment section (patched later) */
            if (lc->continue_count >= 16) {
                compile_error(c, node->line, "too many continue statements in one loop");
                return;
            }
            lc->continue_patches[lc->continue_count++] = emit_jump(c, OP_JUMP, node->line);
        } else {
            /* While-loops: jump directly back to the condition */
            emit_op(c, OP_JUMP, (uint16_t)lc->loop_start, node->line);
        }
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_IF: {
        /* Compile condition */
        compile_expr(c, node->as.if_stmt.cond);
        if (c->had_error) return;

        int jf_then = emit_jump(c, OP_JUMP_FALSE, node->line);

        /* Then body */
        compile_block(c, &node->as.if_stmt.then_body);
        if (c->had_error) return;

        /* Jump over elif / else at the end of each taken branch */
        int end_jumps[10];
        int end_jump_count = 0;

        int next_patch = jf_then;

        /* Elif chains */
        for (int i = 0; i < node->as.if_stmt.elif_count; i++) {
            /* Jump to end after this branch executes */
            end_jumps[end_jump_count++] = emit_jump(c, OP_JUMP, node->line);
            /* Patch the previous false-jump to land here */
            chunk_patch_jump(c->chunk, next_patch, current_offset(c));

            compile_expr(c, node->as.if_stmt.elif_conds[i]);
            if (c->had_error) return;
            next_patch = emit_jump(c, OP_JUMP_FALSE, node->line);

            compile_block(c, &node->as.if_stmt.elif_bodies[i]);
            if (c->had_error) return;
        }

        /* Jump from last taken branch to end */
        end_jumps[end_jump_count++] = emit_jump(c, OP_JUMP, node->line);
        /* Patch the last false-jump to land here (else or end) */
        chunk_patch_jump(c->chunk, next_patch, current_offset(c));

        /* Else body */
        if (node->as.if_stmt.has_else) {
            compile_block(c, &node->as.if_stmt.else_body);
            if (c->had_error) return;
        }

        /* Patch all end-jumps */
        int end_pos = current_offset(c);
        for (int i = 0; i < end_jump_count; i++) {
            chunk_patch_jump(c->chunk, end_jumps[i], end_pos);
        }
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_PREDICT_LOOP: {
        /*  predict <dur> [seconds] step <step>: body
         *  Compiles to a counted integer loop equivalent to:
         *      __pn  = int(dur / step)       -- total step count
         *      __pdt = step                  -- timestep (float)
         *      __pi  = 0                     -- loop counter
         *      dt    = __pdt
         *      while __pi < __pn:
         *          t = __pi * __pdt
         *          body
         *          __pi += 1
         */
        char pn_name[80], pdt_name[80], pi_name[80];
        snprintf(pn_name,  sizeof(pn_name),  "__pn_%d",  node->line);
        snprintf(pdt_name, sizeof(pdt_name), "__pdt_%d", node->line);
        snprintf(pi_name,  sizeof(pi_name),  "__pi_%d",  node->line);

        int si_pn  = chunk_intern_str(c->chunk, pn_name);
        int si_pdt = chunk_intern_str(c->chunk, pdt_name);
        int si_pi  = chunk_intern_str(c->chunk, pi_name);
        int si_dt  = chunk_intern_str(c->chunk, "dt");
        int si_t   = chunk_intern_str(c->chunk, "t");

        /* __pdt = step */
        compile_expr(c, node->as.predict_loop.step_size);
        if (c->had_error) return;
        emit_op(c, OP_DEFINE, (uint16_t)si_pdt, node->line);

        /* __pn = int(dur / __pdt) */
        compile_expr(c, node->as.predict_loop.duration);
        if (c->had_error) return;
        emit_op(c, OP_LOAD, (uint16_t)si_pdt, node->line);
        emit_byte(c, OP_DIV, node->line);
        {   /* cast to int via floor */
            Value* cv0 = val_int(0);  /* dummy — we use OP_INT_CAST if available */
            /* Actually just store as float and use INT comparison */
            (void)cv0;
        }
        emit_op(c, OP_DEFINE, (uint16_t)si_pn, node->line);

        /* __pi = 0 */
        {
            Value* zero = val_int(0);
            emit_op(c, OP_PUSH_CONST, (uint16_t)chunk_add_const(c->chunk, zero), node->line);
        }
        emit_op(c, OP_DEFINE, (uint16_t)si_pi, node->line);

        /* dt = __pdt */
        emit_op(c, OP_LOAD, (uint16_t)si_pdt, node->line);
        emit_op(c, OP_DEFINE, (uint16_t)si_dt, node->line);

        /* Push loop context */
        if (c->loop_depth >= 8) {
            compile_error(c, node->line, "loop nesting too deep");
            return;
        }
        LoopCtx* plc = &c->loops[c->loop_depth++];
        plc->outer_scope_depth = c->scope_depth;
        plc->break_count       = 0;
        plc->continue_count    = 0;
        plc->is_for            = 0;

        /* loop_start: while __pi < __pn */
        int pl_start = current_offset(c);
        plc->loop_start = pl_start;

        emit_op(c, OP_LOAD, (uint16_t)si_pi, node->line);
        emit_op(c, OP_LOAD, (uint16_t)si_pn, node->line);
        emit_byte(c, OP_LT, node->line);
        int pl_exit = emit_jump(c, OP_JUMP_FALSE, node->line);

        /* body scope */
        c->scope_depth++;
        emit_byte(c, OP_SCOPE_PUSH, node->line);

        /* t = __pi * __pdt */
        emit_op(c, OP_LOAD, (uint16_t)si_pi,  node->line);
        emit_op(c, OP_LOAD, (uint16_t)si_pdt, node->line);
        emit_byte(c, OP_MUL, node->line);
        emit_op(c, OP_DEFINE, (uint16_t)si_t, node->line);

        /* body */
        for (int bi = 0; bi < node->as.predict_loop.body.count; bi++) {
            compile_stmt(c, node->as.predict_loop.body.items[bi]);
            if (c->had_error) return;
        }

        emit_byte(c, OP_SCOPE_POP, node->line);
        c->scope_depth--;

        /* Patch continue jumps → increment section */
        int pl_cont = current_offset(c);
        for (int j = 0; j < plc->continue_count; j++)
            chunk_patch_jump(c->chunk, plc->continue_patches[j], pl_cont);

        /* __pi += 1 */
        emit_op(c, OP_LOAD, (uint16_t)si_pi, node->line);
        {
            Value* one = val_int(1);
            emit_op(c, OP_PUSH_CONST, (uint16_t)chunk_add_const(c->chunk, one), node->line);
        }
        emit_byte(c, OP_ADD, node->line);
        emit_op(c, OP_STORE, (uint16_t)si_pi, node->line);
        emit_byte(c, OP_POP, node->line);

        emit_op(c, OP_JUMP, (uint16_t)pl_start, node->line);

        /* Patch exit and break jumps */
        int pl_exit_pos = current_offset(c);
        chunk_patch_jump(c->chunk, pl_exit, pl_exit_pos);
        c->loop_depth--;
        for (int j = 0; j < plc->break_count; j++)
            chunk_patch_jump(c->chunk, plc->break_patches[j], pl_exit_pos);
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_WHILE: {
        int loop_start = current_offset(c);

        compile_expr(c, node->as.while_stmt.cond);
        if (c->had_error) return;

        int exit_jump = emit_jump(c, OP_JUMP_FALSE, node->line);

        /* Push loop context */
        if (c->loop_depth >= 8) {
            compile_error(c, node->line, "loop nesting too deep");
            return;
        }
        LoopCtx* lc = &c->loops[c->loop_depth++];
        lc->outer_scope_depth = c->scope_depth;
        lc->loop_start        = loop_start;
        lc->break_count       = 0;
        lc->continue_count    = 0;
        lc->is_for            = 0;

        compile_block(c, &node->as.while_stmt.body);
        if (c->had_error) return;

        /* Loop back */
        emit_op(c, OP_JUMP, (uint16_t)loop_start, node->line);

        /* Patch exit jump and all break jumps */
        int exit_pos = current_offset(c);
        chunk_patch_jump(c->chunk, exit_jump, exit_pos);
        c->loop_depth--;
        for (int i = 0; i < lc->break_count; i++)
            chunk_patch_jump(c->chunk, lc->break_patches[i], exit_pos);
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_FOR: {
        const char* tgt_name = node->as.for_stmt.target;
        ASTNode* iter_node = node->as.for_stmt.iterable;

        /* Detect  for x in range(...)  and compile as a pure integer loop
         * to avoid the __range__ string hack in builtin_range. */
        int is_range = (iter_node->kind == ND_CALL &&
                        iter_node->as.call.callee->kind == ND_IDENT &&
                        strcmp(iter_node->as.call.callee->as.ident.name, "range") == 0);

        if (is_range) {
            /* Unique hidden var names per line to allow nesting */
            char var_i[80], var_stop[80], var_step[80];
            snprintf(var_i,    sizeof(var_i),    "__ri_%d",    node->line);
            snprintf(var_stop, sizeof(var_stop), "__rs_%d",    node->line);
            snprintf(var_step, sizeof(var_step), "__rstep_%d", node->line);

            NodeList* rargs = &iter_node->as.call.args;
            int argc_r = rargs->count;

            /* Emit: __ri = start (0 if 1 arg, args[0] if 2+ args) */
            if (argc_r >= 2) {
                compile_expr(c, rargs->items[0]);
            } else {
                Value* z = val_int(0);
                emit_op(c, OP_PUSH_CONST, (uint16_t)chunk_add_const(c->chunk, z), node->line);
            }
            if (c->had_error) return;
            int si_i = chunk_intern_str(c->chunk, var_i);
            emit_op(c, OP_DEFINE, (uint16_t)si_i, node->line);

            /* Emit: __rs = stop (args[0] if 1 arg, args[1] if 2+ args) */
            if (argc_r >= 2) {
                compile_expr(c, rargs->items[1]);
            } else if (argc_r == 1) {
                compile_expr(c, rargs->items[0]);
            } else {
                Value* z = val_int(0);
                emit_op(c, OP_PUSH_CONST, (uint16_t)chunk_add_const(c->chunk, z), node->line);
            }
            if (c->had_error) return;
            int si_stop = chunk_intern_str(c->chunk, var_stop);
            emit_op(c, OP_DEFINE, (uint16_t)si_stop, node->line);

            /* Emit: __rstep = step (args[2] if 3 args, else 1) */
            if (argc_r >= 3) {
                compile_expr(c, rargs->items[2]);
            } else {
                Value* one = val_int(1);
                emit_op(c, OP_PUSH_CONST, (uint16_t)chunk_add_const(c->chunk, one), node->line);
            }
            if (c->had_error) return;
            int si_step = chunk_intern_str(c->chunk, var_step);
            emit_op(c, OP_DEFINE, (uint16_t)si_step, node->line);

            /* Push loop context BEFORE loop_start so that outer_scope_depth
             * is set before the body scope is pushed. */
            if (c->loop_depth >= 8) {
                compile_error(c, node->line, "loop nesting too deep");
                return;
            }
            LoopCtx* lc = &c->loops[c->loop_depth++];
            lc->outer_scope_depth = c->scope_depth; /* before SCOPE_PUSH below */
            lc->break_count       = 0;
            lc->continue_count    = 0;
            lc->is_for            = 1;

            /* loop_start: condition check __ri < __rs */
            int loop_start = current_offset(c);
            lc->loop_start = loop_start;

            emit_op(c, OP_LOAD, (uint16_t)si_i,    node->line);
            emit_op(c, OP_LOAD, (uint16_t)si_stop,  node->line);
            emit_byte(c, OP_LT, node->line);
            int exit_jump = emit_jump(c, OP_JUMP_FALSE, node->line);

            /* body scope */
            c->scope_depth++;
            emit_byte(c, OP_SCOPE_PUSH, node->line);

            /* target = __ri */
            emit_op(c, OP_LOAD, (uint16_t)si_i, node->line);
            int si_tgt = chunk_intern_str(c->chunk, tgt_name);
            emit_op(c, OP_DEFINE, (uint16_t)si_tgt, node->line);

            for (int i = 0; i < node->as.for_stmt.body.count; i++) {
                compile_stmt(c, node->as.for_stmt.body.items[i]);
                if (c->had_error) return;
            }
            emit_byte(c, OP_SCOPE_POP, node->line);
            c->scope_depth--;

            /* Patch continue jumps → increment section */
            int continue_pos = current_offset(c);
            for (int j = 0; j < lc->continue_count; j++)
                chunk_patch_jump(c->chunk, lc->continue_patches[j], continue_pos);

            /* Increment: __ri += __rstep */
            emit_op(c, OP_LOAD, (uint16_t)si_i,    node->line);
            emit_op(c, OP_LOAD, (uint16_t)si_step,  node->line);
            emit_byte(c, OP_ADD, node->line);
            emit_op(c, OP_STORE, (uint16_t)si_i, node->line);
            emit_byte(c, OP_POP, node->line);

            emit_op(c, OP_JUMP, (uint16_t)loop_start, node->line);

            /* Patch exit and break jumps */
            int exit_pos = current_offset(c);
            chunk_patch_jump(c->chunk, exit_jump, exit_pos);
            c->loop_depth--;
            for (int j = 0; j < lc->break_count; j++)
                chunk_patch_jump(c->chunk, lc->break_patches[j], exit_pos);
            break;
        }

        /* ---- General iterable: for target in expr — use index-based loop ---- */
        char iter_name[80], idx_name[80];
        snprintf(iter_name, sizeof(iter_name), "__iter_%d", node->line);
        snprintf(idx_name,  sizeof(idx_name),  "__idx_%d",  node->line);

        /* __iter = iterable */
        compile_expr(c, node->as.for_stmt.iterable);
        if (c->had_error) return;
        int si_iter = chunk_intern_str(c->chunk, iter_name);
        emit_op(c, OP_DEFINE, (uint16_t)si_iter, node->line);

        /* __idx = 0 */
        {
            Value* zero = val_int(0);
            emit_op(c, OP_PUSH_CONST, (uint16_t)chunk_add_const(c->chunk, zero), node->line);
        }
        int si_idx = chunk_intern_str(c->chunk, idx_name);
        emit_op(c, OP_DEFINE, (uint16_t)si_idx, node->line);

        /* Push loop context */
        if (c->loop_depth >= 8) {
            compile_error(c, node->line, "loop nesting too deep");
            return;
        }
        LoopCtx* lc_gen = &c->loops[c->loop_depth++];
        lc_gen->outer_scope_depth = c->scope_depth; /* before SCOPE_PUSH below */
        lc_gen->break_count       = 0;
        lc_gen->continue_count    = 0;
        lc_gen->is_for            = 1;

        /* loop condition: __idx < len(__iter) */
        int loop_start_gen = current_offset(c);
        lc_gen->loop_start = loop_start_gen;

        int si_len = chunk_intern_str(c->chunk, "len");
        emit_op(c, OP_LOAD, (uint16_t)si_idx, node->line);
        emit_op(c, OP_LOAD, (uint16_t)si_len, node->line);
        emit_op(c, OP_LOAD, (uint16_t)si_iter, node->line);
        emit_op(c, OP_CALL, 1, node->line);
        emit_byte(c, OP_LT, node->line);
        int exit_jump_gen = emit_jump(c, OP_JUMP_FALSE, node->line);

        /* body scope */
        c->scope_depth++;
        emit_byte(c, OP_SCOPE_PUSH, node->line);

        /* target = __iter[__idx] */
        emit_op(c, OP_LOAD, (uint16_t)si_iter, node->line);
        emit_op(c, OP_LOAD, (uint16_t)si_idx,  node->line);
        emit_byte(c, OP_INDEX_GET, node->line);
        {
            int si_tgt = chunk_intern_str(c->chunk, tgt_name);
            emit_op(c, OP_DEFINE, (uint16_t)si_tgt, node->line);
        }

        for (int i = 0; i < node->as.for_stmt.body.count; i++) {
            compile_stmt(c, node->as.for_stmt.body.items[i]);
            if (c->had_error) return;
        }
        emit_byte(c, OP_SCOPE_POP, node->line);
        c->scope_depth--;

        /* Patch continue jumps → increment section */
        int continue_pos_gen = current_offset(c);
        for (int j = 0; j < lc_gen->continue_count; j++)
            chunk_patch_jump(c->chunk, lc_gen->continue_patches[j], continue_pos_gen);

        /* __idx += 1 */
        emit_op(c, OP_LOAD, (uint16_t)si_idx, node->line);
        {
            Value* one = val_int(1);
            emit_op(c, OP_PUSH_CONST, (uint16_t)chunk_add_const(c->chunk, one), node->line);
        }
        emit_byte(c, OP_ADD, node->line);
        emit_op(c, OP_STORE, (uint16_t)si_idx, node->line);
        emit_byte(c, OP_POP, node->line);

        emit_op(c, OP_JUMP, (uint16_t)loop_start_gen, node->line);

        /* Patch exit and break jumps */
        int exit_pos_gen = current_offset(c);
        chunk_patch_jump(c->chunk, exit_jump_gen, exit_pos_gen);
        c->loop_depth--;
        for (int j = 0; j < lc_gen->break_count; j++)
            chunk_patch_jump(c->chunk, lc_gen->break_patches[j], exit_pos_gen);
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_FUNC_DEF: {
        /* Build a VAL_FUNC constant that carries the param names and
           ASTNode* body so the VM can call it.  We store the entire
           func_def ASTNode pointer; the VM compiles the body on demand. */
        ASTNode* fdef = node;
        int nparams = fdef->as.func_def.params.count;

        char** param_names = NULL;
        if (nparams > 0) {
            param_names = (char**)malloc((size_t)nparams * sizeof(char*));
            if (!param_names) {
                compile_error(c, node->line, "out of memory compiling func_def");
                return;
            }
            for (int i = 0; i < nparams; i++) {
                ASTNode* p = fdef->as.func_def.params.items[i];
                param_names[i] = strdup(p->as.param.name);
            }
        }

        /* val_func takes ownership of param_names array via strdup copies;
           body pointer is borrowed (the AST outlives the chunk). */
        Value* fn = val_func(fdef->as.func_def.name,
                             param_names, nparams,
                             fdef,       /* body = the ND_FUNC_DEF node */
                             NULL,       /* closure set at runtime */
                             fdef->as.func_def.is_method);
        fn->as.func.is_async = fdef->as.func_def.is_async;
        /* Free our local copy of param_names (val_func copies them) */
        if (param_names) {
            for (int i = 0; i < nparams; i++) free(param_names[i]);
            free(param_names);
        }

        int ci = chunk_add_const(c->chunk, fn);
        emit_op(c, OP_MAKE_FUNC, (uint16_t)ci, node->line);

        /* Define the function in the current scope */
        int si = chunk_intern_str(c->chunk, fdef->as.func_def.name);
        emit_op(c, OP_DEFINE, (uint16_t)si, node->line);
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_STRUCT_DEF: {
        /* For structs, emit a constructor function named after the struct.
           The VM stores it; when called the VM instantiates a struct. */
        ASTNode* sdef = node;
        int nfields = sdef->as.struct_def.fields.count;

        char** field_names = NULL;
        if (nfields > 0) {
            field_names = (char**)malloc((size_t)nfields * sizeof(char*));
            if (!field_names) {
                compile_error(c, node->line, "out of memory compiling struct_def");
                return;
            }
            for (int i = 0; i < nfields; i++) {
                ASTNode* f = sdef->as.struct_def.fields.items[i];
                field_names[i] = strdup(f->as.field_def.name);
            }
        }

        /* Build a VAL_FUNC that acts as the constructor; body = struct_def node */
        Value* fn = val_func(sdef->as.struct_def.name,
                             field_names, nfields,
                             sdef,   /* body = ND_STRUCT_DEF; VM detects this */
                             NULL,
                             0);
        if (field_names) {
            for (int i = 0; i < nfields; i++) free(field_names[i]);
            free(field_names);
        }

        int ci = chunk_add_const(c->chunk, fn);
        emit_op(c, OP_MAKE_FUNC, (uint16_t)ci, node->line);

        int si = chunk_intern_str(c->chunk, sdef->as.struct_def.name);
        emit_op(c, OP_DEFINE, (uint16_t)si, node->line);
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_FREE: {
        /* free(expr) — evaluate expression, pop result (GC handles dealloc) */
        if (node->as.free_stmt.target) {
            compile_expr(c, node->as.free_stmt.target);
            if (c->had_error) return;
            emit_byte(c, OP_POP, node->line);
        }
        break;
    }

    /* ------------------------------------------------------------------ */
    /* @c_inline { raw C code } — there is no way to run raw C inside the
     * bytecode VM (the C compiler isn't part of the runtime).  Warn and
     * skip the block: the surrounding program still runs, and the user can
     * 'spectra compile' to a .c file if they want the C body inlined.       */
    case ND_C_INLINE: {
        fprintf(stderr,
            "[SPECTRA] warning (line %d): '@c_inline' block skipped in VM mode "
            "(use 'spectra compile' to transpile, or 'spectra run' for the "
            "interpreter)\n", node->line);
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_IMPORT: {
        /* OP_IMPORT_MOD encoding:
         *   opcode (1)
         *   mod_si  lo, hi  (2 bytes LE)
         *   alias_si lo, hi (2 bytes LE)
         *   name_count      (1 byte)   — 0 = import all
         *   name_si[i] lo, hi          — 2 bytes LE per name
         */
        const char* mod = node->as.import.module;
        if (strncmp(mod, "spectra.", 8) == 0) mod += 8;  /* strip prefix */

        int si_mod = chunk_intern_str(c->chunk, mod);
        const char* alias = node->as.import.alias;
        int si_alias = (alias[0] != '\0') ? chunk_intern_str(c->chunk, alias)
                                          : si_mod;

        /* Collect selective name indices (for `from X import a, b`) */
        int nc = node->as.import.name_count;
        if (nc > 8) nc = 8;  /* cap to AST field limit */
        int name_sis[8];
        for (int i = 0; i < nc; i++)
            name_sis[i] = chunk_intern_str(c->chunk, node->as.import.names[i]);

        emit_byte(c, OP_IMPORT_MOD, node->line);
        emit_byte(c, (uint8_t)( si_mod        & 0xFF), node->line);
        emit_byte(c, (uint8_t)((si_mod   >> 8) & 0xFF), node->line);
        emit_byte(c, (uint8_t)( si_alias       & 0xFF), node->line);
        emit_byte(c, (uint8_t)((si_alias >> 8) & 0xFF), node->line);
        emit_byte(c, (uint8_t)nc,                        node->line);
        for (int i = 0; i < nc; i++) {
            emit_byte(c, (uint8_t)( name_sis[i]        & 0xFF), node->line);
            emit_byte(c, (uint8_t)((name_sis[i] >> 8)  & 0xFF), node->line);
        }
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_TRY: {
        if (!node->as.try_stmt.has_except) {
            /* try without except — just run the body */
            compile_block(c, &node->as.try_stmt.try_body);
            break;
        }

        /* Intern the exception-variable name (0xFFFF = no binding) */
        uint16_t exc_var_si_u = 0xFFFF;
        if (node->as.try_stmt.exc_var[0] != '\0') {
            int si = chunk_intern_str(c->chunk, node->as.try_stmt.exc_var);
            exc_var_si_u = (uint16_t)si;
        }

        /* Emit OP_TRY_BEGIN + 4 raw bytes:
         *   [handler_offset_lo, handler_offset_hi, exc_var_si_lo, exc_var_si_hi]
         * handler_offset is patched below once we know where the handler starts. */
        emit_byte(c, OP_TRY_BEGIN, node->line);
        int handler_patch = current_offset(c);          /* first of 4 bytes */
        emit_byte(c, 0xFF, node->line);                 /* handler_offset lo */
        emit_byte(c, 0xFF, node->line);                 /* handler_offset hi */
        emit_byte(c, (uint8_t)(exc_var_si_u & 0xFF), node->line);
        emit_byte(c, (uint8_t)((exc_var_si_u >> 8) & 0xFF), node->line);

        /* Try body */
        compile_block(c, &node->as.try_stmt.try_body);
        if (c->had_error) return;

        /* Success path: pop the try frame, then jump over the handler */
        emit_byte(c, OP_TRY_END, node->line);
        int jump_past = emit_jump(c, OP_JUMP, node->line);

        /* Patch the handler_offset to point to the current position */
        int handler_pos = current_offset(c);
        c->chunk->code[handler_patch]     = (uint8_t)(handler_pos & 0xFF);
        c->chunk->code[handler_patch + 1] = (uint8_t)((handler_pos >> 8) & 0xFF);

        /* Handler body (the except: block) */
        compile_block(c, &node->as.try_stmt.handler);
        if (c->had_error) return;

        /* Patch the success-path jump to land after the handler */
        chunk_patch_jump(c->chunk, jump_past, current_offset(c));
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_DESTRUCT_ASSIGN: {
        /* a, b = expr — compile as: eval expr, then assign each target */
        compile_expr(c, node->as.destruct_assign.value);
        if (c->had_error) return;
        int n = node->as.destruct_assign.target_count;
        for (int i = 0; i < n; i++) {
            /* Duplicate for all but the last assignment */
            if (i < n - 1) emit_byte(c, OP_DUP, node->line);
            /* Push index i and get item */
            Value* vi = val_int((int64_t)i);
            emit_op(c, OP_PUSH_CONST, (uint16_t)chunk_add_const(c->chunk, vi), node->line);
            emit_byte(c, OP_INDEX_GET, node->line);
            /* Store into target name */
            int si = chunk_intern_str(c->chunk, node->as.destruct_assign.targets[i]);
            emit_op(c, OP_STORE, (uint16_t)si, node->line);
            emit_byte(c, OP_POP, node->line);
        }
        break;
    }

    /* ------------------------------------------------------------------ */
    /* wave_if subject:
     *   at N:  body
     *   ...
     *   else:  body
     *
     * Compiled as an if/elif/else chain keyed on spect_peak(subject).     */
    case ND_WAVE_IF: {
        /* Evaluate subject and call its .peak() method → int on stack     */
        compile_expr(c, node->as.wave_if.subject);
        if (c->had_error) return;

        {
            int si_pk = chunk_intern_str(c->chunk, "peak");
            emit_byte(c, OP_CALL_METHOD, node->line);
            emit_byte(c, (uint8_t)(si_pk & 0xFF),        node->line);
            emit_byte(c, (uint8_t)((si_pk >> 8) & 0xFF), node->line);
            emit_byte(c, 0, node->line);  /* argc lo */
            emit_byte(c, 0, node->line);  /* argc hi */
        }
        /* stack: [peak_int] */

        int end_patches[16];
        int end_count = 0;

        for (int i = 0; i < node->as.wave_if.at_count; i++) {
            /* DUP the peak_int for this comparison */
            emit_byte(c, OP_DUP, node->line);
            /* Push the at_val constant */
            Value* vi = val_int((int64_t)node->as.wave_if.at_vals[i]);
            emit_op(c, OP_PUSH_CONST,
                    (uint16_t)chunk_add_const(c->chunk, vi), node->line);
            emit_byte(c, OP_EQ, node->line);
            /* JUMP_FALSE → next branch (pops bool, leaves peak_int) */
            int next_patch = emit_jump(c, OP_JUMP_FALSE, node->line);

            /* Matched: pop the peak_int, run body, jump to end */
            emit_byte(c, OP_POP, node->line);
            compile_block(c, &node->as.wave_if.at_bodies[i]);
            if (c->had_error) return;
            end_patches[end_count++] = emit_jump(c, OP_JUMP, node->line);

            /* Patch the JUMP_FALSE to land here */
            chunk_patch_jump(c->chunk, next_patch, current_offset(c));
        }

        /* No match: pop the peak_int */
        emit_byte(c, OP_POP, node->line);
        if (node->as.wave_if.has_else) {
            compile_block(c, &node->as.wave_if.else_body);
            if (c->had_error) return;
        }

        /* Patch all match-branch end-jumps */
        int end_pos = current_offset(c);
        for (int i = 0; i < end_count; i++)
            chunk_patch_jump(c->chunk, end_patches[i], end_pos);
        break;
    }

    /* ------------------------------------------------------------------ */
    /* wave_for state_var, weight_var in subject:
     *   body
     *
     * Iterates over the 10 Specton digit states (0–9), running body only
     * when the weight at that state is > 0.                               */
    case ND_WAVE_FOR: {
        /* Evaluate subject, convert to wave form */
        compile_expr(c, node->as.wave_for.subject);
        if (c->had_error) return;

        {
            int si_tw = chunk_intern_str(c->chunk, "to_wave");
            emit_byte(c, OP_CALL_METHOD, node->line);
            emit_byte(c, (uint8_t)(si_tw & 0xFF),        node->line);
            emit_byte(c, (uint8_t)((si_tw >> 8) & 0xFF), node->line);
            emit_byte(c, 0, node->line);
            emit_byte(c, 0, node->line);
        }

        /* Store wave Specton and loop counter in temp vars */
        char var_s[80], var_i[80], var_w[80];
        snprintf(var_s, sizeof(var_s), "__wfs_%d", node->line);
        snprintf(var_i, sizeof(var_i), "__wfi_%d", node->line);
        snprintf(var_w, sizeof(var_w), "__wfw_%d", node->line);
        int si_s = chunk_intern_str(c->chunk, var_s);
        int si_i = chunk_intern_str(c->chunk, var_i);
        int si_w = chunk_intern_str(c->chunk, var_w);

        emit_op(c, OP_DEFINE, (uint16_t)si_s, node->line);  /* wave specton */

        {
            Value* z = val_int(0);
            emit_op(c, OP_PUSH_CONST,
                    (uint16_t)chunk_add_const(c->chunk, z), node->line);
        }
        emit_op(c, OP_DEFINE, (uint16_t)si_i, node->line);  /* i = 0 */

        /* Push loop context */
        if (c->loop_depth >= 8) {
            compile_error(c, node->line, "loop nesting too deep"); return;
        }
        LoopCtx* lc = &c->loops[c->loop_depth++];
        lc->outer_scope_depth = c->scope_depth;
        lc->break_count = lc->continue_count = 0;
        lc->is_for = 1;  /* continue → jump to increment */

        int loop_start = current_offset(c);
        lc->loop_start = loop_start;

        /* Condition: i < 10 */
        emit_op(c, OP_LOAD, (uint16_t)si_i, node->line);
        {
            Value* ten = val_int(10);
            emit_op(c, OP_PUSH_CONST,
                    (uint16_t)chunk_add_const(c->chunk, ten), node->line);
        }
        emit_byte(c, OP_LT, node->line);
        int exit_jump = emit_jump(c, OP_JUMP_FALSE, node->line);

        /* weight = __wfs.weight_at(i) */
        emit_op(c, OP_LOAD, (uint16_t)si_s, node->line);
        emit_op(c, OP_LOAD, (uint16_t)si_i, node->line);
        {
            int si_wa = chunk_intern_str(c->chunk, "weight_at");
            emit_byte(c, OP_CALL_METHOD, node->line);
            emit_byte(c, (uint8_t)(si_wa & 0xFF),        node->line);
            emit_byte(c, (uint8_t)((si_wa >> 8) & 0xFF), node->line);
            emit_byte(c, 1, node->line);  /* argc = 1 */
            emit_byte(c, 0, node->line);
        }
        emit_op(c, OP_DEFINE, (uint16_t)si_w, node->line);  /* weight */

        /* Skip body if weight <= 0 */
        emit_op(c, OP_LOAD, (uint16_t)si_w, node->line);
        {
            Value* fz = val_float(0.0);
            emit_op(c, OP_PUSH_CONST,
                    (uint16_t)chunk_add_const(c->chunk, fz), node->line);
        }
        emit_byte(c, OP_GT, node->line);
        int skip_jump = emit_jump(c, OP_JUMP_FALSE, node->line);

        /* Body scope: bind state_var and weight_var, then compile stmts */
        c->scope_depth++;
        emit_byte(c, OP_SCOPE_PUSH, node->line);

        emit_op(c, OP_LOAD, (uint16_t)si_i, node->line);
        {
            int si_sv = chunk_intern_str(c->chunk,
                                         node->as.wave_for.state_var);
            emit_op(c, OP_DEFINE, (uint16_t)si_sv, node->line);
        }
        emit_op(c, OP_LOAD, (uint16_t)si_w, node->line);
        {
            int si_wv = chunk_intern_str(c->chunk,
                                         node->as.wave_for.weight_var);
            emit_op(c, OP_DEFINE, (uint16_t)si_wv, node->line);
        }

        NodeList* wf_body = &node->as.wave_for.body;
        for (int bi = 0; bi < wf_body->count && !c->had_error; bi++)
            compile_stmt(c, wf_body->items[bi]);
        if (c->had_error) return;

        emit_byte(c, OP_SCOPE_POP, node->line);
        c->scope_depth--;

        /* Patch skip_jump and continue patches → increment */
        chunk_patch_jump(c->chunk, skip_jump, current_offset(c));
        int continue_pos = current_offset(c);
        for (int j = 0; j < lc->continue_count; j++)
            chunk_patch_jump(c->chunk, lc->continue_patches[j], continue_pos);

        /* Increment: i += 1 */
        emit_op(c, OP_LOAD, (uint16_t)si_i, node->line);
        {
            Value* one = val_int(1);
            emit_op(c, OP_PUSH_CONST,
                    (uint16_t)chunk_add_const(c->chunk, one), node->line);
        }
        emit_byte(c, OP_ADD, node->line);
        emit_op(c, OP_STORE, (uint16_t)si_i, node->line);
        emit_byte(c, OP_POP, node->line);

        emit_op(c, OP_JUMP, (uint16_t)loop_start, node->line);

        /* Exit / break */
        int exit_pos = current_offset(c);
        chunk_patch_jump(c->chunk, exit_jump, exit_pos);
        c->loop_depth--;
        for (int j = 0; j < lc->break_count; j++)
            chunk_patch_jump(c->chunk, lc->break_patches[j], exit_pos);
        break;
    }

    /* ------------------------------------------------------------------ */
    /* match subject:
     *   Fixed(v):     body   ← Specton pattern: fixed mode
     *   Range(lo,hi): body   ← Specton pattern: range mode
     *   Wave(w):      body   ← Specton pattern: wave mode
     *   42:           body   ← literal equality match
     *   _: / else:    body   ← wildcard                                  */
    case ND_MATCH: {
        /* Store subject in a temp variable so we can read it multiple times */
        char var_ms[80];
        snprintf(var_ms, sizeof(var_ms), "__ms_%d", node->line);
        int si_ms = chunk_intern_str(c->chunk, var_ms);

        compile_expr(c, node->as.match.subject);
        if (c->had_error) return;
        emit_op(c, OP_DEFINE, (uint16_t)si_ms, node->line);

        NodeList* cases = &node->as.match.cases;
        int end_patches[16];
        int end_count = 0;

        for (int ci = 0; ci < cases->count && !c->had_error; ci++) {
            ASTNode* mc  = cases->items[ci];
            const char* pat = mc->as.match_case.pattern;

            int is_wild  = (strcmp(pat, "_")    == 0 ||
                            strcmp(pat, "else")  == 0);
            int is_fixed = (strcmp(pat, "Fixed") == 0);
            int is_wave  = (strcmp(pat, "Wave")  == 0);
            int is_range = (strcmp(pat, "Range") == 0);
            int is_spect = is_fixed || is_wave || is_range;

            /* Tuple/list destructuring patterns: "(N)" or "[N]" / "[N+]" */
            int is_tuple_dest = (!is_wild && !is_spect &&
                                 pat[0] == '(' && pat[1] >= '0' && pat[1] <= '9');
            int is_list_dest  = (!is_wild && !is_spect && pat[0] == '[');

            /* Numeric comparison/range detection (mirrors interpreter logic) */
            int is_cmp      = (!is_spect && !is_wild && !is_tuple_dest && !is_list_dest &&
                               (pat[0] == '>' || pat[0] == '<'));
            const char* dotdot = (!is_spect && !is_wild && !is_cmp && !is_tuple_dest && !is_list_dest)
                                 ? strstr(pat, "..") : NULL;
            int is_numrange = (dotdot != NULL);

            int next_patch  = -1;
            int extra_patch = -1; /* second jump patch for range lo-check */

            if (!is_wild) {
                if (is_spect) {
                    /* Call the appropriate is_fixed/is_wave/is_range method */
                    const char* chk = is_fixed ? "is_fixed"
                                    : is_wave  ? "is_wave"
                                    :            "is_range";
                    emit_op(c, OP_LOAD, (uint16_t)si_ms, node->line);
                    int si_chk = chunk_intern_str(c->chunk, chk);
                    emit_byte(c, OP_CALL_METHOD, node->line);
                    emit_byte(c, (uint8_t)(si_chk & 0xFF),        node->line);
                    emit_byte(c, (uint8_t)((si_chk >> 8) & 0xFF), node->line);
                    emit_byte(c, 0, node->line);
                    emit_byte(c, 0, node->line);
                } else if (is_cmp) {
                    /* Comparison pattern: >=N  >N  <=N  <N
                     * Emit: subject <op> threshold  (leaves bool on stack) */
                    const char* pp = pat;
                    uint8_t cmp_op;
                    const char* num_start;
                    if (pp[0] == '>' && pp[1] == '=') { cmp_op = OP_GTE; num_start = pp + 2; }
                    else if (pp[0] == '>')             { cmp_op = OP_GT;  num_start = pp + 1; }
                    else if (pp[0] == '<' && pp[1] == '=') { cmp_op = OP_LTE; num_start = pp + 2; }
                    else                               { cmp_op = OP_LT;  num_start = pp + 1; }
                    double thresh = atof(num_start);
                    emit_op(c, OP_LOAD, (uint16_t)si_ms, node->line);
                    Value* tv = val_float(thresh);
                    emit_op(c, OP_PUSH_CONST,
                            (uint16_t)chunk_add_const(c->chunk, tv), node->line);
                    emit_byte(c, cmp_op, node->line);
                } else if (is_numrange) {
                    /* Range pattern: lo..hi
                     * Emit two checks: (subj >= lo) && (subj <= hi)
                     * Use an early JUMP_FALSE for the lo check (extra_patch),
                     * then leave the hi check result on the stack for next_patch. */
                    int lo_len = (int)(dotdot - pat);
                    char lo_buf[48];
                    strncpy(lo_buf, pat, (size_t)lo_len);
                    lo_buf[lo_len] = '\0';
                    double lo_d = atof(lo_buf);
                    double hi_d = atof(dotdot + 2);

                    /* Emit: subj >= lo */
                    emit_op(c, OP_LOAD, (uint16_t)si_ms, node->line);
                    Value* lv = val_float(lo_d);
                    emit_op(c, OP_PUSH_CONST,
                            (uint16_t)chunk_add_const(c->chunk, lv), node->line);
                    emit_byte(c, OP_GTE, node->line);
                    /* If subj < lo, skip to next case immediately */
                    extra_patch = emit_jump(c, OP_JUMP_FALSE, node->line);

                    /* Emit: subj <= hi  (result stays on stack for outer next_patch) */
                    emit_op(c, OP_LOAD, (uint16_t)si_ms, node->line);
                    Value* hv = val_float(hi_d);
                    emit_op(c, OP_PUSH_CONST,
                            (uint16_t)chunk_add_const(c->chunk, hv), node->line);
                    emit_byte(c, OP_LTE, node->line);
                } else if (is_tuple_dest || is_list_dest) {
                    /* Tuple/list destructuring: check list length.
                     * "(N)"  → exact N elements
                     * "[N]"  → exact N elements
                     * "[N+]" → at least N elements
                     * Emit: subject.len() <cmp> expected   */
                    const char* p2 = pat + 1; /* skip '(' or '[' */
                    int expected_n = atoi(p2);
                    const char* plus2 = (pat[0] == '[') ? strchr(p2, '+') : NULL;
                    int has_rest2 = (plus2 != NULL);

                    /* Call subject.len() */
                    emit_op(c, OP_LOAD, (uint16_t)si_ms, node->line);
                    int si_len = chunk_intern_str(c->chunk, "len");
                    emit_byte(c, OP_CALL_METHOD, node->line);
                    emit_byte(c, (uint8_t)(si_len & 0xFF), node->line);
                    emit_byte(c, (uint8_t)((si_len >> 8) & 0xFF), node->line);
                    emit_byte(c, 0, node->line);
                    emit_byte(c, 0, node->line);

                    /* Push expected count */
                    Value* expv = val_int((int64_t)expected_n);
                    emit_op(c, OP_PUSH_CONST,
                            (uint16_t)chunk_add_const(c->chunk, expv), node->line);

                    /* Compare: exact → EQ, rest → GTE */
                    emit_byte(c, has_rest2 ? OP_GTE : OP_EQ, node->line);
                } else {
                    /* Literal match: compare tostr(subject) == pattern */
                    int si_ts = chunk_intern_str(c->chunk, "tostr");
                    emit_op(c, OP_LOAD,  (uint16_t)si_ts,  node->line);
                    emit_op(c, OP_LOAD,  (uint16_t)si_ms,  node->line);
                    emit_op(c, OP_CALL,  1,                 node->line);
                    Value* pv = val_str(pat);
                    emit_op(c, OP_PUSH_CONST,
                            (uint16_t)chunk_add_const(c->chunk, pv), node->line);
                    emit_byte(c, OP_EQ, node->line);
                }
                next_patch = emit_jump(c, OP_JUMP_FALSE, node->line);
            }

            /* Matched: open scope, bind pattern variables, run body */
            c->scope_depth++;
            emit_byte(c, OP_SCOPE_PUSH, node->line);

            int nb = mc->as.match_case.binding_count;

            if (is_fixed && nb >= 1) {
                /* bind v = subject.collapse() */
                emit_op(c, OP_LOAD, (uint16_t)si_ms, node->line);
                int si_cl = chunk_intern_str(c->chunk, "collapse");
                emit_byte(c, OP_CALL_METHOD, node->line);
                emit_byte(c, (uint8_t)(si_cl & 0xFF),        node->line);
                emit_byte(c, (uint8_t)((si_cl >> 8) & 0xFF), node->line);
                emit_byte(c, 0, node->line);
                emit_byte(c, 0, node->line);
                int si_b = chunk_intern_str(c->chunk,
                                            mc->as.match_case.bindings[0]);
                emit_op(c, OP_DEFINE, (uint16_t)si_b, node->line);
            } else if (is_range) {
                if (nb >= 1) {
                    emit_op(c, OP_LOAD, (uint16_t)si_ms, node->line);
                    int si_lo = chunk_intern_str(c->chunk, "range_lo");
                    emit_byte(c, OP_CALL_METHOD, node->line);
                    emit_byte(c, (uint8_t)(si_lo & 0xFF),        node->line);
                    emit_byte(c, (uint8_t)((si_lo >> 8) & 0xFF), node->line);
                    emit_byte(c, 0, node->line);
                    emit_byte(c, 0, node->line);
                    int si_b0 = chunk_intern_str(c->chunk,
                                                 mc->as.match_case.bindings[0]);
                    emit_op(c, OP_DEFINE, (uint16_t)si_b0, node->line);
                }
                if (nb >= 2) {
                    emit_op(c, OP_LOAD, (uint16_t)si_ms, node->line);
                    int si_hi = chunk_intern_str(c->chunk, "range_hi");
                    emit_byte(c, OP_CALL_METHOD, node->line);
                    emit_byte(c, (uint8_t)(si_hi & 0xFF),        node->line);
                    emit_byte(c, (uint8_t)((si_hi >> 8) & 0xFF), node->line);
                    emit_byte(c, 0, node->line);
                    emit_byte(c, 0, node->line);
                    int si_b1 = chunk_intern_str(c->chunk,
                                                 mc->as.match_case.bindings[1]);
                    emit_op(c, OP_DEFINE, (uint16_t)si_b1, node->line);
                }
            } else if ((is_wave || is_wild) && nb >= 1) {
                /* bind first variable = subject itself */
                emit_op(c, OP_LOAD, (uint16_t)si_ms, node->line);
                int si_b = chunk_intern_str(c->chunk,
                                            mc->as.match_case.bindings[0]);
                emit_op(c, OP_DEFINE, (uint16_t)si_b, node->line);
            } else if ((pat[0] == '(' || pat[0] == '[') && nb > 0) {
                /* Tuple / list destructuring: bind each element by index.
                 * For "[N+]" the last binding (prefixed "...") gets the rest list
                 * via the "slice" method on the list.                            */
                const char* plus_ptr = (pat[0] == '[') ? strchr(pat + 1, '+') : NULL;
                int has_rest = (plus_ptr != NULL);
                for (int bi = 0; bi < nb; bi++) {
                    const char* bname = mc->as.match_case.bindings[bi];
                    if (bname[0] == '\0') continue;
                    if (has_rest && bi == nb - 1) {
                        /* Rest binding: call subject.slice(bi) */
                        const char* rest_name = (bname[0] == '.' && bname[1] == '.'
                                                 && bname[2] == '.')
                                                ? bname + 3 : bname;
                        emit_op(c, OP_LOAD, (uint16_t)si_ms, node->line);
                        Value* start_v = val_int((int64_t)bi);
                        int si_start = chunk_add_const(c->chunk, start_v);
                        int si_slice = chunk_intern_str(c->chunk, "slice");
                        emit_op(c, OP_PUSH_CONST, (uint16_t)si_start, node->line);
                        emit_byte(c, OP_CALL_METHOD, node->line);
                        emit_byte(c, (uint8_t)(si_slice & 0xFF), node->line);
                        emit_byte(c, (uint8_t)((si_slice >> 8) & 0xFF), node->line);
                        emit_byte(c, 1, node->line); /* argc = 1 */
                        emit_byte(c, 0, node->line);
                        int si_rn = chunk_intern_str(c->chunk, rest_name);
                        emit_op(c, OP_DEFINE, (uint16_t)si_rn, node->line);
                    } else {
                        /* Regular element binding: subject[bi] */
                        emit_op(c, OP_LOAD, (uint16_t)si_ms, node->line);
                        Value* idx_v = val_int((int64_t)bi);
                        int si_idx = chunk_add_const(c->chunk, idx_v);
                        emit_op(c, OP_PUSH_CONST, (uint16_t)si_idx, node->line);
                        emit_byte(c, OP_INDEX_GET, node->line);
                        int si_bn = chunk_intern_str(c->chunk, bname);
                        emit_op(c, OP_DEFINE, (uint16_t)si_bn, node->line);
                    }
                }
            }

            /* Compile body statements */
            for (int bi = 0; bi < mc->as.match_case.body.count && !c->had_error; bi++)
                compile_stmt(c, mc->as.match_case.body.items[bi]);
            if (c->had_error) return;

            emit_byte(c, OP_SCOPE_POP, node->line);
            c->scope_depth--;

            end_patches[end_count++] = emit_jump(c, OP_JUMP, node->line);

            if (next_patch  >= 0)
                chunk_patch_jump(c->chunk, next_patch,  current_offset(c));
            if (extra_patch >= 0)
                chunk_patch_jump(c->chunk, extra_patch, current_offset(c));

            if (is_wild) break;  /* wildcard always matches — no more cases */
        }

        /* Patch all end-of-arm jumps */
        int end_pos = current_offset(c);
        for (int i = 0; i < end_count; i++)
            chunk_patch_jump(c->chunk, end_patches[i], end_pos);
        break;
    }

    /* ------------------------------------------------------------------ */
    /* loop: body  — infinite loop; break exits                           */
    case ND_LOOP_STMT: {
        if (c->loop_depth >= 8) {
            compile_error(c, node->line, "loop nesting too deep");
            return;
        }
        int loop_start = current_offset(c);

        LoopCtx* lc = &c->loops[c->loop_depth++];
        lc->outer_scope_depth = c->scope_depth;
        lc->loop_start        = loop_start;
        lc->break_count       = 0;
        lc->continue_count    = 0;
        lc->is_for            = 0;  /* continue → jump back to loop_start */

        compile_block(c, &node->as.loop_stmt.body);
        if (c->had_error) return;

        /* Unconditional back-edge */
        emit_op(c, OP_JUMP, (uint16_t)loop_start, node->line);

        /* Patch break jumps */
        int exit_pos = current_offset(c);
        c->loop_depth--;
        for (int i = 0; i < lc->break_count; i++)
            chunk_patch_jump(c->chunk, lc->break_patches[i], exit_pos);
        break;
    }

    /* ------------------------------------------------------------------ */
    /* repeat n: body  — run body n times                                  */
    case ND_REPEAT_STMT: {
        char var_i[80], var_stop[80];
        snprintf(var_i,    sizeof(var_i),    "__rep_i_%d", node->line);
        snprintf(var_stop, sizeof(var_stop), "__rep_s_%d", node->line);

        /* __rep_i = 0 */
        {
            Value* z = val_int(0);
            emit_op(c, OP_PUSH_CONST, (uint16_t)chunk_add_const(c->chunk, z), node->line);
        }
        int si_i = chunk_intern_str(c->chunk, var_i);
        emit_op(c, OP_DEFINE, (uint16_t)si_i, node->line);

        /* __rep_s = count_expr */
        compile_expr(c, node->as.repeat_stmt.count_expr);
        if (c->had_error) return;
        int si_stop = chunk_intern_str(c->chunk, var_stop);
        emit_op(c, OP_DEFINE, (uint16_t)si_stop, node->line);

        if (c->loop_depth >= 8) {
            compile_error(c, node->line, "loop nesting too deep");
            return;
        }
        LoopCtx* lc = &c->loops[c->loop_depth++];
        lc->outer_scope_depth = c->scope_depth;
        lc->break_count       = 0;
        lc->continue_count    = 0;
        lc->is_for            = 1;  /* continue → jump to increment */

        int loop_start = current_offset(c);
        lc->loop_start = loop_start;

        /* condition: __rep_i < __rep_s */
        emit_op(c, OP_LOAD, (uint16_t)si_i,    node->line);
        emit_op(c, OP_LOAD, (uint16_t)si_stop,  node->line);
        emit_byte(c, OP_LT, node->line);
        int exit_jump = emit_jump(c, OP_JUMP_FALSE, node->line);

        compile_block(c, &node->as.repeat_stmt.body);
        if (c->had_error) return;

        /* Patch continue jumps → increment */
        int continue_pos = current_offset(c);
        for (int j = 0; j < lc->continue_count; j++)
            chunk_patch_jump(c->chunk, lc->continue_patches[j], continue_pos);

        /* __rep_i += 1 */
        emit_op(c, OP_LOAD, (uint16_t)si_i, node->line);
        {
            Value* one = val_int(1);
            emit_op(c, OP_PUSH_CONST, (uint16_t)chunk_add_const(c->chunk, one), node->line);
        }
        emit_byte(c, OP_ADD, node->line);
        emit_op(c, OP_STORE, (uint16_t)si_i, node->line);
        emit_byte(c, OP_POP, node->line);

        emit_op(c, OP_JUMP, (uint16_t)loop_start, node->line);

        int exit_pos = current_offset(c);
        chunk_patch_jump(c->chunk, exit_jump, exit_pos);
        c->loop_depth--;
        for (int j = 0; j < lc->break_count; j++)
            chunk_patch_jump(c->chunk, lc->break_patches[j], exit_pos);
        break;
    }

    /* ------------------------------------------------------------------ */
    /* when cond: body  — conditional loop (synonym for while)            */
    case ND_WHEN_STMT: {
        int loop_start = current_offset(c);

        compile_expr(c, node->as.when_stmt.cond);
        if (c->had_error) return;

        int exit_jump = emit_jump(c, OP_JUMP_FALSE, node->line);

        if (c->loop_depth >= 8) {
            compile_error(c, node->line, "loop nesting too deep");
            return;
        }
        LoopCtx* lc = &c->loops[c->loop_depth++];
        lc->outer_scope_depth = c->scope_depth;
        lc->loop_start        = loop_start;
        lc->break_count       = 0;
        lc->continue_count    = 0;
        lc->is_for            = 0;

        compile_block(c, &node->as.when_stmt.body);
        if (c->had_error) return;

        emit_op(c, OP_JUMP, (uint16_t)loop_start, node->line);

        int exit_pos = current_offset(c);
        chunk_patch_jump(c->chunk, exit_jump, exit_pos);
        c->loop_depth--;
        for (int i = 0; i < lc->break_count; i++)
            chunk_patch_jump(c->chunk, lc->break_patches[i], exit_pos);
        break;
    }

    /* ------------------------------------------------------------------ */
    /* reflect expr  — print the expression value                          */
    case ND_REFLECT_STMT: {
        int si = chunk_intern_str(c->chunk, "print");
        emit_op(c, OP_LOAD, (uint16_t)si, node->line);
        compile_expr(c, node->as.reflect_stmt.expr);
        if (c->had_error) return;
        emit_op(c, OP_CALL, 1, node->line);
        emit_byte(c, OP_POP, node->line);
        break;
    }

    /* ------------------------------------------------------------------ */
    /* emit expr  — set vm->think_emit so an enclosing `think` block can
     * capture the value.  Outside a think block this is a harmless write
     * that the next OP_THINK_BEGIN will clear.                            */
    case ND_EMIT_STMT: {
        compile_expr(c, node->as.emit_stmt.expr);
        if (c->had_error) return;
        emit_byte(c, OP_EMIT, node->line);
        break;
    }

    /* ------------------------------------------------------------------ */
    /* test "desc": body — only executes when vm->test_mode is set.
     *
     * Encoding:  OP_TEST_BEGIN desc_si skip_offset  ... body ...  OP_TEST_END
     *
     * If test_mode is off at runtime, OP_TEST_BEGIN jumps directly to
     * skip_offset (past OP_TEST_END), so the body never runs.            */
    case ND_TEST_BLOCK: {
        int desc_si = chunk_intern_str(c->chunk, node->as.test_block.desc);

        /* Emit OP_TEST_BEGIN + desc_si + placeholder skip_offset (5 bytes) */
        emit_byte(c, OP_TEST_BEGIN, node->line);
        emit_byte(c, (uint8_t)(desc_si & 0xFF), node->line);
        emit_byte(c, (uint8_t)((desc_si >> 8) & 0xFF), node->line);
        int skip_patch = c->chunk->count;
        emit_byte(c, 0xFF, node->line);  /* skip offset low  — patched below */
        emit_byte(c, 0xFF, node->line);  /* skip offset high — patched below */

        compile_block(c, &node->as.test_block.body);
        emit_byte(c, OP_TEST_END, node->line);

        /* Patch skip_offset to point just past OP_TEST_END */
        int after_end = c->chunk->count;
        c->chunk->code[skip_patch    ] = (uint8_t)(after_end & 0xFF);
        c->chunk->code[skip_patch + 1] = (uint8_t)((after_end >> 8) & 0xFF);
        break;
    }

    /* ------------------------------------------------------------------ */
    /* expect expr  — assert expression is truthy; print on failure        */
    case ND_EXPECT_STMT: {
        compile_expr(c, node->as.expect_stmt.expr);
        if (c->had_error) return;
        /* DUP; if truthy, skip the failure print; then POP the value */
        emit_byte(c, OP_DUP, node->line);
        int jt = emit_jump(c, OP_JUMP_TRUE, node->line);
        /* Falsy path: print "EXPECT FAILED" and bump tests_failed so the
         * enclosing OP_TEST_END sees the failure delta.                   */
        {
            int si_print = chunk_intern_str(c->chunk, "print");
            emit_op(c, OP_LOAD, (uint16_t)si_print, node->line);
            Value* v = val_str("EXPECT FAILED");
            emit_op(c, OP_PUSH_CONST, (uint16_t)chunk_add_const(c->chunk, v), node->line);
            emit_op(c, OP_CALL, 1, node->line);
            emit_byte(c, OP_POP, node->line);
            emit_byte(c, OP_EXPECT_FAIL, node->line);
        }
        chunk_patch_jump(c->chunk, jt, current_offset(c));
        emit_byte(c, OP_POP, node->line);  /* discard the original expr value */
        break;
    }

    /* ------------------------------------------------------------------ */
    /* think [name]: body  — isolated reasoning block.  If `name` is given,
     * the value of the last `emit` inside the body is bound to it.        */
    case ND_THINK_STMT: {
        emit_byte(c, OP_THINK_BEGIN, node->line);
        compile_block(c, &node->as.think_stmt.body);
        uint16_t name_si = 0xFFFF;
        if (node->as.think_stmt.name[0]) {
            name_si = (uint16_t)chunk_intern_str(c->chunk,
                                                 node->as.think_stmt.name);
        }
        emit_op(c, OP_THINK_END, name_si, node->line);
        break;
    }

    /* ------------------------------------------------------------------ */
    /* drift name = expr  — reactive variable (plain define in VM mode)    */
    case ND_DRIFT_DEF: {
        if (node->as.drift_def.init_val) {
            compile_expr(c, node->as.drift_def.init_val);
            if (c->had_error) return;
        } else {
            emit_byte(c, OP_PUSH_NULL, node->line);
        }
        int si = chunk_intern_str(c->chunk, node->as.drift_def.name);
        emit_op(c, OP_DEFINE, (uint16_t)si, node->line);
        break;
    }

    /* ------------------------------------------------------------------ */
    /* requires <cap>, <cap>, ... — compile-time security declaration.
     * The pre-pass already collected these into c->req_caps; we emit
     * nothing here, but it's a real statement node so the program is
     * well-formed.                                                       */
    case ND_REQUIRES:
        break;

    /* ------------------------------------------------------------------ */
    /* spawn [name]: body  — isolated sequential task.
     *
     * Reuses OP_THINK_BEGIN/OP_THINK_END(0xFFFF): both bump spawn_depth
     * (so OP_STORE becomes local-only) and push/pop an isolated scope.
     * The think_emit reset is a harmless no-op outside a think context.
     * The 0xFFFF name_si means "don't bind think_emit anywhere".          */
    case ND_SPAWN_STMT: {
        emit_byte(c, OP_THINK_BEGIN, node->line);
        compile_block(c, &node->as.spawn_stmt.body);
        emit_op(c, OP_THINK_END, 0xFFFF, node->line);
        break;
    }

    /* ------------------------------------------------------------------ */
    /* agent / on_handler / pipeline / object / show / on_change
     *
     * These require the cortex / reactive / particle-sim runtime that only
     * lives in the tree-walk interpreter.  In VM mode they compile to nothing
     * (the surrounding program still runs), but we emit a one-line warning
     * so the user knows their construct was discarded instead of silently
     * producing wrong output.                                              */
    case ND_AGENT_DEF:
        fprintf(stderr,
            "[SPECTRA] warning (line %d): 'agent' definitions need 'spectra run' "
            "(VM mode skipped this agent — handlers will not fire)\n", node->line);
        break;
    case ND_ON_HANDLER:
        fprintf(stderr,
            "[SPECTRA] warning (line %d): 'on' handler needs 'spectra run' "
            "(VM mode skipped this handler)\n", node->line);
        break;
    case ND_PIPELINE_DEF:
        fprintf(stderr,
            "[SPECTRA] warning (line %d): 'pipeline' definitions need 'spectra run' "
            "(VM mode skipped this pipeline)\n", node->line);
        break;
    case ND_OBJECT_DEF:
        fprintf(stderr,
            "[SPECTRA] warning (line %d): 'object' definitions need 'spectra run' "
            "(VM mode skipped this object — 'show' will have nothing to render)\n",
            node->line);
        break;
    case ND_SHOW_STMT: {
        /* Compile: show expr [, expr]* [as "label"]
         * Emit as:  print("label:", expr1, expr2, ...)  */
        if (node->as.show_stmt.exprs.count == 0) {
            /* Legacy object-show form — skip in VM */
            fprintf(stderr,
                "[SPECTRA] warning (line %d): object-based 'show' needs 'spectra run' "
                "(VM mode skipped)\n", node->line);
            break;
        }
        /* push builtin "print" */
        int si_print = chunk_intern_str(c->chunk, "print");
        emit_op(c, OP_LOAD, (uint16_t)si_print, node->line);

        int argc_show = 0;
        /* optional label as first string arg */
        if (node->as.show_stmt.label[0] != '\0') {
            char label_colon[128];
            snprintf(label_colon, sizeof(label_colon), "%s:", node->as.show_stmt.label);
            Value* lv = val_str(label_colon);
            emit_op(c, OP_PUSH_CONST, (uint16_t)chunk_add_const(c->chunk, lv), node->line);
            argc_show++;
        }
        for (int si = 0; si < node->as.show_stmt.exprs.count; si++) {
            compile_expr(c, node->as.show_stmt.exprs.items[si]);
            if (c->had_error) return;
            argc_show++;
        }
        emit_op(c, OP_CALL, (uint16_t)argc_show, node->line);
        emit_byte(c, OP_POP, node->line);
        break;
    }
    case ND_ON_CHANGE:
        fprintf(stderr,
            "[SPECTRA] warning (line %d): 'on change' reactive watchers need 'spectra run' "
            "(VM mode skipped this watcher — it will not fire)\n", node->line);
        break;

    /* ------------------------------------------------------------------ */
    case ND_OBSERVE_BLOCK: {
        /* Emit OP_OBSERVE_SCOPE to collapse wave Spectons, then compile body */
        emit_byte(c, OP_OBSERVE_SCOPE, node->line);
        emit_byte(c, OP_SCOPE_PUSH, node->line);
        c->scope_depth++;
        compile_block(c, &node->as.observe_block.body);
        emit_byte(c, OP_SCOPE_POP, node->line);
        c->scope_depth--;
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_WITH: {
        /* Evaluate context expression — leaves ctx on stack */
        compile_expr(c, node->as.with_stmt.expr);
        if (c->had_error) return;

        /* Dup ctx so we can call __enter__ and keep original for __exit__ */
        emit_byte(c, OP_DUP, node->line);

        /* Call __enter__(ctx) — 0 extra args; obj is ctx (already on stack) */
        {
            int ei = chunk_intern_str(c->chunk, "__enter__");
            emit_byte(c, OP_CALL_METHOD, node->line);
            chunk_write(c->chunk, (uint8_t)(ei & 0xFF), node->line);
            chunk_write(c->chunk, (uint8_t)((ei >> 8) & 0xFF), node->line);
            chunk_write(c->chunk, 0, node->line);  /* argc = 0 */
            chunk_write(c->chunk, 0, node->line);
        }

        /* Bind alias to __enter__ result */
        if (node->as.with_stmt.alias[0]) {
            int ai = chunk_intern_str(c->chunk, node->as.with_stmt.alias);
            emit_byte(c, OP_SCOPE_PUSH, node->line); c->scope_depth++;
            emit_op(c, OP_DEFINE, (uint16_t)ai, node->line);
        } else {
            emit_byte(c, OP_POP, node->line); /* discard __enter__ result */
            emit_byte(c, OP_SCOPE_PUSH, node->line); c->scope_depth++;
        }

        /* Compile body */
        compile_block(c, &node->as.with_stmt.body);

        /* Pop scope */
        emit_byte(c, OP_SCOPE_POP, node->line); c->scope_depth--;

        /* ctx is still on stack; call __exit__() */
        {
            int xi = chunk_intern_str(c->chunk, "__exit__");
            emit_byte(c, OP_CALL_METHOD, node->line);
            chunk_write(c->chunk, (uint8_t)(xi & 0xFF), node->line);
            chunk_write(c->chunk, (uint8_t)((xi >> 8) & 0xFF), node->line);
            chunk_write(c->chunk, 0, node->line);  /* argc = 0 */
            chunk_write(c->chunk, 0, node->line);
        }
        emit_byte(c, OP_POP, node->line); /* discard __exit__ result */
        emit_byte(c, OP_POP, node->line); /* discard ctx */
        break;
    }

    /* ------------------------------------------------------------------ */
    default:
        /* Might be an expression used as a statement */
        compile_expr(c, node);
        if (!c->had_error) {
            emit_byte(c, OP_POP, node->line);
        }
        break;
    }
}

/* =========================================================================
 * bc_compile — public entry point
 * ====================================================================== */

int bc_compile(ASTNode* program, Chunk* chunk, char error_msg[256]) {
    if (!program || program->kind != ND_PROGRAM) {
        snprintf(error_msg, 256, "bc_compile: expected ND_PROGRAM node");
        return 0;
    }

    Compiler c;
    c.chunk       = chunk;
    c.had_error   = 0;
    c.scope_depth = 0;
    c.loop_depth  = 0;
    c.error_msg[0] = '\0';
    c.has_requires = 0;
    c.req_cap_count = 0;

    NodeList* stmts = &program->as.program.stmts;
    /* Pre-pass: scan top-level statements for `requires` declarations so
     * subsequent calls can be checked against the active set.            */
    for (int i = 0; i < stmts->count; i++) {
        ASTNode* s = stmts->items[i];
        if (s && s->kind == ND_REQUIRES) {
            c.has_requires = 1;
            for (int k = 0; k < s->as.requires_stmt.cap_count && c.req_cap_count < 32; k++) {
                strncpy(c.req_caps[c.req_cap_count], s->as.requires_stmt.caps[k], 31);
                c.req_caps[c.req_cap_count][31] = '\0';
                c.req_cap_count++;
            }
        }
    }

    for (int i = 0; i < stmts->count; i++) {
        compile_stmt(&c, stmts->items[i]);
        if (c.had_error) {
            strncpy(error_msg, c.error_msg, 255);
            error_msg[255] = '\0';
            return 0;
        }
    }

    emit_byte(&c, OP_HALT, 0);

    /* Propagate `requires` set onto the chunk so the VM applies it at run. */
    chunk->has_requires = c.has_requires;
    chunk->req_cap_count = c.req_cap_count;
    for (int i = 0; i < c.req_cap_count; i++) {
        strncpy(chunk->req_caps[i], c.req_caps[i], 31);
        chunk->req_caps[i][31] = '\0';
    }

    if (c.had_error) {
        strncpy(error_msg, c.error_msg, 255);
        error_msg[255] = '\0';
        return 0;
    }
    return 1;
}
