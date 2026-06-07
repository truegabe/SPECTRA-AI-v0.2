/* typechecker.c — Level-1 static type checker for SPECTRA
 *
 * Design principles:
 *   • Annotated → checked.  Unannotated → silently skipped.
 *   • Two passes: (1) collect all function signatures, (2) check bodies.
 *   • Scope stack tracks variable types introduced by annotated assignments.
 *   • Type inference is shallow: literals, identifiers, known calls.
 *     Unknown expressions produce the empty type "" which is compatible with
 *     anything (avoids false positives on complex expressions).
 */

#include "typechecker.h"
#include "ast.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

/* =========================================================================
 * Lexical scope — tracks name→type bindings
 * ======================================================================= */

#define TC_SCOPE_CAP 256

typedef struct TcScope TcScope;
struct TcScope {
    char     names[TC_SCOPE_CAP][64];
    char     types[TC_SCOPE_CAP][64]; /* "" = type unknown */
    int      count;
    TcScope* parent;
};

static TcScope* scope_push(TcScope* parent) {
    TcScope* s = (TcScope*)calloc(1, sizeof(TcScope));
    s->parent = parent;
    return s;
}

static void scope_pop(TcScope* s) { free(s); }

static void scope_define(TcScope* s, const char* name, const char* type) {
    /* Update existing binding if present in this scope */
    for (int i = 0; i < s->count; i++) {
        if (strcmp(s->names[i], name) == 0) {
            if (type && type[0])
                snprintf(s->types[i], 64, "%.63s", type);
            return;
        }
    }
    if (s->count >= TC_SCOPE_CAP) return;
    snprintf(s->names[s->count], 64, "%.63s", name);
    snprintf(s->types[s->count], 64, "%.63s", type ? type : "");
    s->count++;
}

/* Lookup returns the type string, or "" if not found. */
static const char* scope_lookup(TcScope* s, const char* name) {
    for (TcScope* c = s; c; c = c->parent)
        for (int i = 0; i < c->count; i++)
            if (strcmp(c->names[i], name) == 0)
                return c->types[i];
    return "";
}

/* =========================================================================
 * Diagnostics
 * ======================================================================= */

static void tc_error(TypeChecker* tc, int line, const char* fmt, ...) {
    tc->error_count++;
    fprintf(stderr, "[type] line %d: error: ", line);
    va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap);
    fprintf(stderr, "\n");
}

static void tc_warn(TypeChecker* tc, int line, const char* fmt, ...) {
    tc->warn_count++;
    fprintf(stderr, "[type] line %d: warning: ", line);
    va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap);
    fprintf(stderr, "\n");
}

/* =========================================================================
 * Type compatibility
 *
 * We use a permissive model: "" (unknown) is always compatible, so we only
 * flag definite mismatches.
 * ======================================================================= */

static int tc_compat(const char* expected, const char* actual) {
    /* Unknown on either side: skip check */
    if (!expected || expected[0] == '\0') return 1;
    if (!actual   || actual[0]   == '\0') return 1;

    if (strcmp(expected, actual) == 0) return 1;

    /* Numeric widening: int is compatible with float */
    if (strcmp(expected, "float") == 0 && strcmp(actual, "int") == 0) return 1;

    /* Specton accepts numeric values */
    if (strcmp(expected, "spect") == 0 &&
        (strcmp(actual, "int") == 0 || strcmp(actual, "float") == 0)) return 1;

    /* Null is compatible with any non-primitive */
    if (strcmp(actual, "null") == 0 &&
        strcmp(expected, "int")   != 0 &&
        strcmp(expected, "float") != 0 &&
        strcmp(expected, "bool")  != 0) return 1;

    return 0;
}

/* =========================================================================
 * Forward declarations
 * ======================================================================= */

static const char* tc_infer(TypeChecker* tc, TcScope* scope, ASTNode* node);
static void        tc_check_stmt(TypeChecker* tc, TcScope* scope, ASTNode* node);
static void        tc_check_block(TypeChecker* tc, TcScope* scope, NodeList* stmts);

/* =========================================================================
 * Type inference — returns a static type-name string.
 * Never returns NULL; returns "" for unknown.
 * ======================================================================= */

static const char* tc_infer(TypeChecker* tc, TcScope* scope, ASTNode* node) {
    if (!node) return "";

    switch (node->kind) {

    case ND_INT_LIT:   return "int";
    case ND_FLOAT_LIT: return "float";
    case ND_STR_LIT:   return "str";
    case ND_BOOL_LIT:  return "bool";
    case ND_NULL_LIT:  return "null";
    case ND_WAVE_LIT:
    case ND_RANGE_LIT: return "spect";
    case ND_ARRAY_LIT:
    case ND_LIST_COMP: return "list";
    case ND_DICT_LIT:
    case ND_DICT_COMP: return "map";

    case ND_IDENT:
        return scope_lookup(scope, node->as.ident.name);

    case ND_BINARY: {
        const char* op = node->as.binary.op;
        const char* L  = tc_infer(tc, scope, node->as.binary.left);
        const char* R  = tc_infer(tc, scope, node->as.binary.right);

        /* Comparison / logical → bool */
        if (strcmp(op, "==") == 0 || strcmp(op, "!=") == 0 ||
            strcmp(op, "<")  == 0 || strcmp(op, ">")  == 0 ||
            strcmp(op, "<=") == 0 || strcmp(op, ">=") == 0 ||
            strcmp(op, "and") == 0 || strcmp(op, "or") == 0 ||
            strcmp(op, "&&")  == 0 || strcmp(op, "||") == 0)
            return "bool";

        /* String concat */
        if (strcmp(op, "+") == 0 &&
            (strcmp(L, "str") == 0 || strcmp(R, "str") == 0))
            return "str";

        /* Specton operators */
        if (strcmp(op, "~>") == 0) return "int";   /* collapse → digit */
        if (strcmp(op, "><") == 0 ||
            strcmp(op, "<>") == 0 ||
            strcmp(op, "<~") == 0) return "spect";

        /* Arithmetic widening */
        if (strcmp(L, "float") == 0 || strcmp(R, "float") == 0) return "float";
        if (strcmp(L, "int")   == 0 && strcmp(R, "int")   == 0) return "int";
        if (strcmp(L, "spect") == 0 || strcmp(R, "spect") == 0) return "spect";

        return "";
    }

    case ND_UNARY: {
        const char* op = node->as.unary.op;
        if (strcmp(op, "not") == 0) return "bool";
        if (strcmp(op, "?")   == 0) return "int";    /* observe → digit */
        if (strcmp(op, "~>")  == 0) return "int";
        /* Propagate operand type for -, ~ etc. */
        return tc_infer(tc, scope, node->as.unary.operand);
    }

    case ND_CALL: {
        if (node->as.call.callee->kind == ND_IDENT) {
            const char* fn = node->as.call.callee->as.ident.name;
            /* Look up user-defined function return type */
            for (int i = 0; i < tc->func_count; i++)
                if (strcmp(tc->funcs[i].name, fn) == 0)
                    return tc->funcs[i].return_type[0]
                           ? tc->funcs[i].return_type : "";
            /* Built-ins */
            if (strcmp(fn, "tostr")      == 0) return "str";
            if (strcmp(fn, "str")        == 0) return "str";
            if (strcmp(fn, "int")        == 0) return "int";
            if (strcmp(fn, "float")      == 0) return "float";
            if (strcmp(fn, "bool")       == 0) return "bool";
            if (strcmp(fn, "len")        == 0) return "int";
            if (strcmp(fn, "typeof")     == 0) return "str";
            if (strcmp(fn, "range")      == 0) return "list";
            if (strcmp(fn, "ok")         == 0) return "map";
            if (strcmp(fn, "err")        == 0) return "map";
            if (strcmp(fn, "is_ok")      == 0) return "bool";
            if (strcmp(fn, "is_err")     == 0) return "bool";
            if (strcmp(fn, "unwrap")     == 0) return "";
            if (strcmp(fn, "randint")    == 0) return "int";
            if (strcmp(fn, "rand")       == 0) return "float";
            if (strcmp(fn, "sin")  == 0 || strcmp(fn, "cos")  == 0 ||
                strcmp(fn, "sqrt") == 0 || strcmp(fn, "log")  == 0 ||
                strcmp(fn, "exp")  == 0 || strcmp(fn, "fabs") == 0 ||
                strcmp(fn, "floor")== 0 || strcmp(fn, "ceil") == 0)
                return "float";
        }
        return "";
    }

    case ND_ATTRIBUTE:
        /* e.g. math.pi — no type info without a module table */
        return "";

    case ND_METHOD_CALL: {
        const char* method = node->as.method_call.method;
        if (strcmp(method, "collapse") == 0 ||
            strcmp(method, "observe")  == 0 ||
            strcmp(method, "peak")     == 0) return "int";
        if (strcmp(method, "entropy")  == 0 ||
            strcmp(method, "weight_at")== 0) return "float";
        if (strcmp(method, "normalize")== 0 ||
            strcmp(method, "amplify")  == 0 ||
            strcmp(method, "attenuate")== 0 ||
            strcmp(method, "invert")   == 0) return "spect";
        if (strcmp(method, "upper")    == 0 ||
            strcmp(method, "lower")    == 0 ||
            strcmp(method, "strip")    == 0) return "str";
        if (strcmp(method, "len")      == 0 ||
            strcmp(method, "find")     == 0) return "int";
        if (strcmp(method, "startswith") == 0 ||
            strcmp(method, "endswith")   == 0 ||
            strcmp(method, "contains")   == 0) return "bool";
        return "";
    }

    case ND_INDEX:
        return ""; /* can't know element type without generics */

    case ND_FSTR_LIT:
        return "str";

    default:
        return "";
    }
}

/* =========================================================================
 * Argument-checking helper: verify a single call against a known signature
 * ======================================================================= */

static void tc_check_call_args(TypeChecker* tc, TcScope* scope,
                                ASTNode* call_node, TcFunc* sig) {
    int nargs = call_node->as.call.args.count;

    /* Arity check */
    if (nargs != sig->param_count) {
        tc_error(tc, call_node->line,
                 "function '%s' expects %d arg(s), got %d",
                 sig->name, sig->param_count, nargs);
        return;
    }

    /* Per-argument type check */
    for (int i = 0; i < nargs; i++) {
        const char* expected = sig->param_types[i];
        if (!expected || expected[0] == '\0') continue; /* unannotated: skip */

        ASTNode* arg = call_node->as.call.args.items[i];
        const char* actual = tc_infer(tc, scope, arg);

        if (!tc_compat(expected, actual)) {
            tc_error(tc, arg->line,
                     "argument %d to '%s': expected '%s', got '%s'",
                     i + 1, sig->name, expected, actual);
        }
    }
}

/* =========================================================================
 * Expression checker — visits all sub-expressions for call checking
 * ======================================================================= */

static void tc_check_expr(TypeChecker* tc, TcScope* scope, ASTNode* node) {
    if (!node) return;

    switch (node->kind) {
    case ND_CALL: {
        /* Check args against signature if we know the function */
        if (node->as.call.callee->kind == ND_IDENT) {
            const char* fn = node->as.call.callee->as.ident.name;
            for (int i = 0; i < tc->func_count; i++) {
                if (strcmp(tc->funcs[i].name, fn) == 0) {
                    tc_check_call_args(tc, scope, node, &tc->funcs[i]);
                    break;
                }
            }
        }
        /* Recurse into args */
        for (int i = 0; i < node->as.call.args.count; i++)
            tc_check_expr(tc, scope, node->as.call.args.items[i]);
        break;
    }
    case ND_BINARY:
        tc_check_expr(tc, scope, node->as.binary.left);
        tc_check_expr(tc, scope, node->as.binary.right);
        break;
    case ND_UNARY:
        tc_check_expr(tc, scope, node->as.unary.operand);
        break;
    case ND_METHOD_CALL:
        tc_check_expr(tc, scope, node->as.method_call.obj);
        for (int i = 0; i < node->as.method_call.args.count; i++)
            tc_check_expr(tc, scope, node->as.method_call.args.items[i]);
        break;
    case ND_INDEX:
        tc_check_expr(tc, scope, node->as.index_expr.obj);
        tc_check_expr(tc, scope, node->as.index_expr.index);
        break;
    case ND_ATTRIBUTE:
        tc_check_expr(tc, scope, node->as.attribute.obj);
        break;
    case ND_ARRAY_LIT:
        for (int i = 0; i < node->as.array_lit.elements.count; i++)
            tc_check_expr(tc, scope, node->as.array_lit.elements.items[i]);
        break;
    case ND_LIST_COMP:
        tc_check_expr(tc, scope, node->as.list_comp.iterable);
        tc_check_expr(tc, scope, node->as.list_comp.expr);
        if (node->as.list_comp.cond) tc_check_expr(tc, scope, node->as.list_comp.cond);
        break;
    case ND_DICT_COMP:
        tc_check_expr(tc, scope, node->as.dict_comp.iterable);
        tc_check_expr(tc, scope, node->as.dict_comp.key_expr);
        tc_check_expr(tc, scope, node->as.dict_comp.val_expr);
        if (node->as.dict_comp.cond) tc_check_expr(tc, scope, node->as.dict_comp.cond);
        break;
    case ND_DICT_LIT:
        for (int i = 0; i < node->as.dict_lit.keys.count; i++) {
            tc_check_expr(tc, scope, node->as.dict_lit.keys.items[i]);
            tc_check_expr(tc, scope, node->as.dict_lit.values.items[i]);
        }
        break;
    default:
        break;
    }
}

/* =========================================================================
 * Statement checker
 * ======================================================================= */

static void tc_check_block(TypeChecker* tc, TcScope* scope, NodeList* stmts) {
    for (int i = 0; i < stmts->count; i++)
        tc_check_stmt(tc, scope, stmts->items[i]);
}

static void tc_check_stmt(TypeChecker* tc, TcScope* scope, ASTNode* node) {
    if (!node) return;

    switch (node->kind) {

    /* ------------------------------------------------------------------ */
    case ND_ASSIGN: {
        /* Recurse into value expr (catches nested calls) */
        tc_check_expr(tc, scope, node->as.assign.value);

        const char* actual = tc_infer(tc, scope, node->as.assign.value);

        if (node->as.assign.has_type) {
            /* Annotated declaration: x: T = expr */
            const char* ann = node->as.assign.type_annot.name;
            if (ann[0] && !tc_compat(ann, actual)) {
                tc_error(tc, node->line,
                         "type mismatch in assignment: declared '%s', got '%s'",
                         ann, actual);
            }
            /* Record type in scope */
            if (node->as.assign.target->kind == ND_IDENT)
                scope_define(scope,
                             node->as.assign.target->as.ident.name, ann);
        } else {
            /* Unannotated: record inferred type so later uses benefit */
            if (node->as.assign.target->kind == ND_IDENT && actual[0])
                scope_define(scope,
                             node->as.assign.target->as.ident.name, actual);
        }
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_AUG_ASSIGN: {
        tc_check_expr(tc, scope, node->as.aug_assign.value);
        if (node->as.aug_assign.target->kind == ND_IDENT) {
            const char* var_type = scope_lookup(scope,
                                    node->as.aug_assign.target->as.ident.name);
            const char* val_type = tc_infer(tc, scope, node->as.aug_assign.value);
            if (var_type[0] && val_type[0] && !tc_compat(var_type, val_type)) {
                tc_warn(tc, node->line,
                        "augmented assignment: '%s' is '%s', value is '%s'",
                        node->as.aug_assign.target->as.ident.name,
                        var_type, val_type);
            }
        }
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_RETURN: {
        if (!tc->in_func) break;
        if (!tc->cur_ret_type[0]) break; /* unannotated return: skip */

        if (node->as.ret.value) {
            tc_check_expr(tc, scope, node->as.ret.value);
            const char* ret_actual = tc_infer(tc, scope, node->as.ret.value);
            if (!tc_compat(tc->cur_ret_type, ret_actual)) {
                tc_error(tc, node->line,
                         "function '%s' declared to return '%s', but returns '%s'",
                         tc->cur_func_name, tc->cur_ret_type, ret_actual);
            }
        } else {
            /* bare return in a typed function */
            if (strcmp(tc->cur_ret_type, "void") != 0) {
                tc_warn(tc, node->line,
                        "function '%s' declared to return '%s' but has bare return",
                        tc->cur_func_name, tc->cur_ret_type);
            }
        }
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_FUNC_DEF: {
        /* Nested function: save outer context */
        char saved_name[64], saved_ret[64];
        int  saved_in = tc->in_func;
        snprintf(saved_name, 64, "%.63s", tc->cur_func_name);
        snprintf(saved_ret, 64, "%.63s", tc->cur_ret_type);

        snprintf(tc->cur_func_name, 64, "%.63s", node->as.func_def.name);
        snprintf(tc->cur_ret_type, 64, "%.63s", node->as.func_def.ret_type.name[0]
                    ? node->as.func_def.ret_type.name : "");
        tc->in_func = 1;

        TcScope* fn_scope = scope_push(scope);
        /* Pre-populate params */
        for (int i = 0; i < node->as.func_def.params.count; i++) {
            ASTNode* p = node->as.func_def.params.items[i];
            scope_define(fn_scope, p->as.param.name,
                         p->as.param.has_type ? p->as.param.type_annot.name : "");
        }
        tc_check_block(tc, fn_scope, &node->as.func_def.body);
        scope_pop(fn_scope);

        tc->in_func = saved_in;
        snprintf(tc->cur_func_name, 64, "%.63s", saved_name);
        snprintf(tc->cur_ret_type, 64, "%.63s", saved_ret);
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_IF: {
        tc_check_expr(tc, scope, node->as.if_stmt.cond);
        TcScope* s = scope_push(scope);
        tc_check_block(tc, s, &node->as.if_stmt.then_body);
        scope_pop(s);
        for (int e = 0; e < node->as.if_stmt.elif_count; e++) {
            tc_check_expr(tc, scope, node->as.if_stmt.elif_conds[e]);
            TcScope* es = scope_push(scope);
            tc_check_block(tc, es, &node->as.if_stmt.elif_bodies[e]);
            scope_pop(es);
        }
        if (node->as.if_stmt.has_else) {
            TcScope* els = scope_push(scope);
            tc_check_block(tc, els, &node->as.if_stmt.else_body);
            scope_pop(els);
        }
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_WHILE: {
        tc_check_expr(tc, scope, node->as.while_stmt.cond);
        TcScope* s = scope_push(scope);
        tc_check_block(tc, s, &node->as.while_stmt.body);
        scope_pop(s);
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_FOR: {
        tc_check_expr(tc, scope, node->as.for_stmt.iterable);
        TcScope* s = scope_push(scope);
        /* Loop variable: infer element type */
        const char* iter_type = tc_infer(tc, scope, node->as.for_stmt.iterable);
        const char* elem_type = "";
        if (strcmp(iter_type, "list") == 0) elem_type = "";
        /* range() → int elements */
        if (node->as.for_stmt.iterable->kind == ND_CALL &&
            node->as.for_stmt.iterable->as.call.callee->kind == ND_IDENT &&
            strcmp(node->as.for_stmt.iterable->as.call.callee->as.ident.name,
                   "range") == 0)
            elem_type = "int";
        scope_define(s, node->as.for_stmt.target, elem_type);
        tc_check_block(tc, s, &node->as.for_stmt.body);
        scope_pop(s);
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_TRY: {
        TcScope* ts = scope_push(scope);
        tc_check_block(tc, ts, &node->as.try_stmt.try_body);
        scope_pop(ts);
        if (node->as.try_stmt.has_except) {
            TcScope* es = scope_push(scope);
            if (node->as.try_stmt.exc_var[0])
                scope_define(es, node->as.try_stmt.exc_var, "str");
            tc_check_block(tc, es, &node->as.try_stmt.handler);
            scope_pop(es);
        }
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_RAISE:
        tc_check_expr(tc, scope, node->as.raise_stmt.expr);
        break;

    /* ------------------------------------------------------------------ */
    case ND_EXPR_STMT:
        tc_check_expr(tc, scope, node->as.expr_stmt.expr);
        break;

    /* ------------------------------------------------------------------ */
    case ND_MATCH: {
        tc_check_expr(tc, scope, node->as.match.subject);
        for (int ci = 0; ci < node->as.match.cases.count; ci++) {
            ASTNode* mc = node->as.match.cases.items[ci];
            TcScope* cs = scope_push(scope);
            /* Bindings in match cases: type unknown */
            for (int b = 0; b < mc->as.match_case.binding_count; b++)
                scope_define(cs, mc->as.match_case.bindings[b], "");
            tc_check_block(tc, cs, &mc->as.match_case.body);
            scope_pop(cs);
        }
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_STRUCT_DEF:
        /* Check method bodies */
        for (int i = 0; i < node->as.struct_def.methods.count; i++)
            tc_check_stmt(tc, scope, node->as.struct_def.methods.items[i]);
        break;

    /* ------------------------------------------------------------------ */
    case ND_WAVE_IF: {
        tc_check_expr(tc, scope, node->as.wave_if.subject);
        for (int a = 0; a < node->as.wave_if.at_count; a++) {
            TcScope* s = scope_push(scope);
            tc_check_block(tc, s, &node->as.wave_if.at_bodies[a]);
            scope_pop(s);
        }
        if (node->as.wave_if.has_else) {
            TcScope* s = scope_push(scope);
            tc_check_block(tc, s, &node->as.wave_if.else_body);
            scope_pop(s);
        }
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_WAVE_FOR: {
        tc_check_expr(tc, scope, node->as.wave_for.subject);
        TcScope* s = scope_push(scope);
        scope_define(s, node->as.wave_for.state_var,  "int");
        scope_define(s, node->as.wave_for.weight_var, "float");
        tc_check_block(tc, s, &node->as.wave_for.body);
        scope_pop(s);
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_IMPORT:
    case ND_BREAK:
    case ND_CONTINUE:
    case ND_FREE:
    case ND_C_INLINE:
        break; /* nothing to check */

    default:
        break;
    }
}

/* =========================================================================
 * Pass 1 — collect all top-level function signatures
 * ======================================================================= */

static void tc_collect_funcs(TypeChecker* tc, ASTNode* program) {
    for (int i = 0; i < program->as.program.stmts.count; i++) {
        ASTNode* s = program->as.program.stmts.items[i];
        if (s->kind != ND_FUNC_DEF) continue;
        if (tc->func_count >= 256) break;

        TcFunc* f = &tc->funcs[tc->func_count++];
        snprintf(f->name, 64, "%.63s", s->as.func_def.name);
        snprintf(f->return_type, 64, "%.63s", s->as.func_def.ret_type.name[0]
                    ? s->as.func_def.ret_type.name : "");

        int np = s->as.func_def.params.count;
        f->param_count = np > 16 ? 16 : np;
        for (int pi = 0; pi < f->param_count; pi++) {
            ASTNode* p = s->as.func_def.params.items[pi];
            snprintf(f->param_names[pi], 64, "%.63s", p->as.param.name);
            snprintf(f->param_types[pi], 64, "%.63s", p->as.param.has_type ? p->as.param.type_annot.name : "");
        }
    }
}

/* =========================================================================
 * Pass 2 — walk the program, check each statement
 * ======================================================================= */

static void tc_check_pass(TypeChecker* tc, ASTNode* program) {
    TcScope* global = scope_push(NULL);

    /* Pre-populate global scope with known builtins */
    scope_define(global, "true",  "bool");
    scope_define(global, "false", "bool");
    scope_define(global, "null",  "null");

    /* Pre-populate function names so recursive calls resolve */
    for (int i = 0; i < tc->func_count; i++)
        scope_define(global, tc->funcs[i].name, "func");

    for (int i = 0; i < program->as.program.stmts.count; i++) {
        ASTNode* s = program->as.program.stmts.items[i];

        if (s->kind == ND_FUNC_DEF) {
            /* Top-level function: set up return type context */
            char saved_name[64], saved_ret[64];
            int  saved_in = tc->in_func;
            snprintf(saved_name, 64, "%.63s", tc->cur_func_name);
            snprintf(saved_ret, 64, "%.63s", tc->cur_ret_type);

            snprintf(tc->cur_func_name, 64, "%.63s", s->as.func_def.name);
            snprintf(tc->cur_ret_type, 64, "%.63s", s->as.func_def.ret_type.name[0]
                        ? s->as.func_def.ret_type.name : "");
            tc->in_func = 1;

            TcScope* fn_scope = scope_push(global);
            for (int pi = 0; pi < s->as.func_def.params.count; pi++) {
                ASTNode* p = s->as.func_def.params.items[pi];
                scope_define(fn_scope, p->as.param.name,
                             p->as.param.has_type
                                 ? p->as.param.type_annot.name : "");
            }
            tc_check_block(tc, fn_scope, &s->as.func_def.body);
            scope_pop(fn_scope);

            tc->in_func = saved_in;
            snprintf(tc->cur_func_name, 64, "%.63s", saved_name);
            snprintf(tc->cur_ret_type, 64, "%.63s", saved_ret);

        } else {
            tc_check_stmt(tc, global, s);
        }
    }

    scope_pop(global);
}

/* =========================================================================
 * Public API
 * ======================================================================= */

void tc_init(TypeChecker* tc) {
    memset(tc, 0, sizeof(*tc));
}

int tc_check(TypeChecker* tc, ASTNode* program) {
    if (!program || program->kind != ND_PROGRAM) return 1;
    tc_collect_funcs(tc, program);
    tc_check_pass(tc, program);
    return tc->error_count == 0;
}
