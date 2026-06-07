/* codegen_wasm.c — SPECTRA → WebAssembly Text Format (.wat) code generator
 *
 * Emits a .wat file suitable for compilation with wat2wasm or direct use
 * in a browser via WebAssembly.instantiateStreaming.
 *
 * Supported subset (H.1):
 *   - Integer and float arithmetic
 *   - Local variable declarations (type inferred from first assignment)
 *   - if/else
 *   - while loops
 *   - Function definitions and calls
 *   - print -> calls imported print_i64 / print_f64 / print_str host functions
 *   - String literals stored in linear memory as null-terminated UTF-8
 *   - return
 *
 * Usage:
 *   WasmGen wg;
 *   wasm_gen_init(&wg, stdout);
 *   wasm_emit_module(&wg, program_ast, "source.sp");
 */

#include "codegen_wasm.h"
#include "ast.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <inttypes.h>

#ifdef _WIN32
#include <windows.h>
#endif

/* =========================================================================
 * Internal helpers
 * ======================================================================= */

static void wg_indent(WasmGen* g) {
    for (int i = 0; i < g->indent; i++)
        fprintf(g->out, "  ");
}

static void wg_line(WasmGen* g, const char* fmt, ...) {
    wg_indent(g);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g->out, fmt, ap);
    va_end(ap);
    fprintf(g->out, "\n");
}

/* =========================================================================
 * Local variable tracking
 * ======================================================================= */

/* Return the wasm type of a known local, or NULL if not found. */
static const char* wg_local_type(WasmGen* g, const char* name) {
    for (int i = 0; i < g->local_count; i++)
        if (strcmp(g->locals[i], name) == 0)
            return g->local_types[i];
    return NULL;
}

/* Register a local variable.  Called on first assignment so we can emit
 * the (local $name type) declaration.  Returns 1 if newly added. */
static int wg_local_add(WasmGen* g, const char* name, const char* type) {
    if (wg_local_type(g, name) != NULL) return 0; /* already registered */
    if (g->local_count >= WASM_MAX_LOCALS) return 0;
    snprintf(g->locals[g->local_count], 64, "%.63s", name);
    snprintf(g->local_types[g->local_count], 16, "%.15s", type);
    g->local_count++;
    return 1;
}

/* Reset locals between function definitions */
static void wg_locals_reset(WasmGen* g) {
    g->local_count = 0;
}

/* =========================================================================
 * String literal pool (linear memory data section)
 * ======================================================================= */

/* Add a string to the data pool; returns its byte offset in memory. */
static int wg_string_add(WasmGen* g, const char* s) {
    if (g->string_count >= WASM_MAX_STRINGS) return 0;
    int offset = g->string_offset;

    /* Record (offset, value) for the data section */
    g->string_offsets[g->string_count] = offset;
    g->string_values[g->string_count]  = s; /* points into AST node — valid lifetime */
    g->string_count++;

    /* Advance offset: strlen + 1 for null terminator */
    g->string_offset += (int)strlen(s) + 1;
    return offset;
}

/* =========================================================================
 * Type inference (minimal — enough for WAT type selection)
 * ======================================================================= */

/* Forward declarations for mutual recursion */
static void wasm_emit_expr(WasmGen* g, ASTNode* node);
static void wasm_emit_stmt(WasmGen* g, ASTNode* node);

/* Infer the Wasm value type ("i64" or "f64") from an expression node. */
static const char* wasm_infer_type(WasmGen* g, ASTNode* node) {
    if (!node) return "i64";
    switch (node->kind) {
        case ND_INT_LIT:  return "i64";
        case ND_FLOAT_LIT: return "f64";
        case ND_BOOL_LIT: return "i64";
        case ND_STR_LIT:  return "i32"; /* pointer */
        case ND_IDENT: {
            const char* t = wg_local_type(g, node->as.ident.name);
            return t ? t : "i64";
        }
        case ND_BINARY: {
            /* If either operand is f64, the result is f64 */
            const char* L = wasm_infer_type(g, node->as.binary.left);
            const char* R = wasm_infer_type(g, node->as.binary.right);
            const char* op = node->as.binary.op;
            /* Comparison operators → i64 (0 or 1) */
            if (strcmp(op, "==") == 0 || strcmp(op, "!=") == 0 ||
                strcmp(op, "<")  == 0 || strcmp(op, ">")  == 0 ||
                strcmp(op, "<=") == 0 || strcmp(op, ">=") == 0 ||
                strcmp(op, "and") == 0 || strcmp(op, "or") == 0 ||
                strcmp(op, "&&")  == 0 || strcmp(op, "||") == 0)
                return "i64";
            if (strcmp(L, "f64") == 0 || strcmp(R, "f64") == 0) return "f64";
            return "i64";
        }
        case ND_UNARY:
            return wasm_infer_type(g, node->as.unary.operand);
        case ND_CALL: {
            /* Look up return type from our function table */
            if (node->as.call.callee->kind == ND_IDENT) {
                const char* fn = node->as.call.callee->as.ident.name;
                for (int i = 0; i < g->func_count; i++)
                    if (strcmp(g->func_names[i], fn) == 0)
                        return g->func_ret_types[i];
            }
            return "i64";
        }
        default: return "i64";
    }
}

/* =========================================================================
 * First-pass: collect function signatures so we can infer return types
 * before emitting bodies.
 * ======================================================================= */

static void wg_collect_funcs(WasmGen* g, ASTNode* program) {
    for (int i = 0; i < program->as.program.stmts.count; i++) {
        ASTNode* s = program->as.program.stmts.items[i];
        if (s->kind != ND_FUNC_DEF) continue;
        if (g->func_count >= WASM_MAX_FUNCS) break;
        snprintf(g->func_names[g->func_count], 64, "%.63s", s->as.func_def.name);

        /* Infer return type from the return_type annotation, or default i64 */
        const char* ret = "i64";
        if (s->as.func_def.ret_type.name[0]) {
            if (strcmp(s->as.func_def.ret_type.name, "float") == 0) ret = "f64";
            else ret = "i64";
        }
        snprintf(g->func_ret_types[g->func_count], 8, "%.7s", ret);
        g->func_count++;
    }
}

/* =========================================================================
 * Expression emitter — pushes a value onto the Wasm operand stack
 * ======================================================================= */

static void wasm_emit_expr(WasmGen* g, ASTNode* node) {
    if (!node) { wg_line(g, "i64.const 0  ;; null expr"); return; }

    switch (node->kind) {

    case ND_INT_LIT:
        wg_line(g, "i64.const %" PRId64, node->as.int_lit.value);
        break;

    case ND_FLOAT_LIT:
        wg_line(g, "f64.const %.17g", node->as.float_lit.value);
        break;

    case ND_BOOL_LIT:
        wg_line(g, "i64.const %d", node->as.bool_lit.value ? 1 : 0);
        break;

    case ND_STR_LIT: {
        int offset = wg_string_add(g, node->as.str_lit.value);
        wg_line(g, "i32.const %d  ;; string: \"%s\"", offset, node->as.str_lit.value);
        break;
    }

    case ND_IDENT:
        wg_line(g, "local.get $%s", node->as.ident.name);
        break;

    case ND_BINARY: {
        const char* op = node->as.binary.op;
        const char* ltype = wasm_infer_type(g, node->as.binary.left);
        const char* rtype = wasm_infer_type(g, node->as.binary.right);
        /* Determine result type for op selection */
        int use_f64 = (strcmp(ltype, "f64") == 0 || strcmp(rtype, "f64") == 0);

        wasm_emit_expr(g, node->as.binary.left);

        /* Promote i64 to f64 if needed */
        if (use_f64 && strcmp(ltype, "i64") == 0)
            wg_line(g, "f64.convert_i64_s");

        wasm_emit_expr(g, node->as.binary.right);

        if (use_f64 && strcmp(rtype, "i64") == 0)
            wg_line(g, "f64.convert_i64_s");

        if (use_f64) {
            if      (strcmp(op, "+")  == 0) wg_line(g, "f64.add");
            else if (strcmp(op, "-")  == 0) wg_line(g, "f64.sub");
            else if (strcmp(op, "*")  == 0) wg_line(g, "f64.mul");
            else if (strcmp(op, "/")  == 0) wg_line(g, "f64.div");
            else if (strcmp(op, "==") == 0) wg_line(g, "f64.eq");
            else if (strcmp(op, "!=") == 0) wg_line(g, "f64.ne");
            else if (strcmp(op, "<")  == 0) wg_line(g, "f64.lt");
            else if (strcmp(op, ">")  == 0) wg_line(g, "f64.gt");
            else if (strcmp(op, "<=") == 0) wg_line(g, "f64.le");
            else if (strcmp(op, ">=") == 0) wg_line(g, "f64.ge");
            else wg_line(g, ";; unsupported f64 op: %s", op);
        } else {
            if      (strcmp(op, "+")   == 0) wg_line(g, "i64.add");
            else if (strcmp(op, "-")   == 0) wg_line(g, "i64.sub");
            else if (strcmp(op, "*")   == 0) wg_line(g, "i64.mul");
            else if (strcmp(op, "/")   == 0) wg_line(g, "i64.div_s");
            else if (strcmp(op, "//")  == 0) wg_line(g, "i64.div_s");
            else if (strcmp(op, "%")   == 0) wg_line(g, "i64.rem_s");
            else if (strcmp(op, "==")  == 0) wg_line(g, "i64.eq");
            else if (strcmp(op, "!=")  == 0) wg_line(g, "i64.ne");
            else if (strcmp(op, "<")   == 0) wg_line(g, "i64.lt_s");
            else if (strcmp(op, ">")   == 0) wg_line(g, "i64.gt_s");
            else if (strcmp(op, "<=")  == 0) wg_line(g, "i64.le_s");
            else if (strcmp(op, ">=")  == 0) wg_line(g, "i64.ge_s");
            else if (strcmp(op, "and") == 0 || strcmp(op, "&&") == 0) wg_line(g, "i64.and");
            else if (strcmp(op, "or")  == 0 || strcmp(op, "||") == 0) wg_line(g, "i64.or");
            else wg_line(g, ";; unsupported i64 op: %s", op);
        }
        break;
    }

    case ND_UNARY: {
        const char* op = node->as.unary.op;
        if (strcmp(op, "-") == 0) {
            /* negate: push 0 then operand then sub */
            const char* t = wasm_infer_type(g, node->as.unary.operand);
            if (strcmp(t, "f64") == 0) {
                wasm_emit_expr(g, node->as.unary.operand);
                wg_line(g, "f64.neg");
            } else {
                wg_line(g, "i64.const 0");
                wasm_emit_expr(g, node->as.unary.operand);
                wg_line(g, "i64.sub");
            }
        } else if (strcmp(op, "not") == 0) {
            wasm_emit_expr(g, node->as.unary.operand);
            wg_line(g, "i64.eqz");
        } else {
            wasm_emit_expr(g, node->as.unary.operand);
        }
        break;
    }

    case ND_CALL: {
        ASTNode* callee = node->as.call.callee;
        int argc = node->as.call.args.count;

        if (callee->kind == ND_IDENT) {
            const char* name = callee->as.ident.name;

            /* print() builtin: detect arg type and dispatch to the right host import */
            if (strcmp(name, "print") == 0) {
                if (argc == 0) {
                    /* No-op for empty print; a real impl would need print_str("") */
                    wg_line(g, ";; print() with no args — no-op in wasm");
                } else {
                    for (int i = 0; i < argc; i++) {
                        ASTNode* arg = node->as.call.args.items[i];
                        const char* at = wasm_infer_type(g, arg);
                        wasm_emit_expr(g, arg);
                        if (strcmp(at, "f64") == 0)
                            wg_line(g, "call $print_f64");
                        else if (strcmp(at, "i32") == 0)
                            wg_line(g, "call $print_str");
                        else
                            wg_line(g, "call $print_i64");
                    }
                }
                /* push a dummy i64 0 as the "return value" of the expression */
                wg_line(g, "i64.const 0  ;; print return");
                break;
            }

            /* General function call — emit args then call */
            for (int i = 0; i < argc; i++)
                wasm_emit_expr(g, node->as.call.args.items[i]);
            wg_line(g, "call $%s", name);
        } else {
            /* Indirect call — not fully supported; emit a stub */
            wg_line(g, ";; indirect call not supported in wasm target");
            wg_line(g, "i64.const 0");
        }
        break;
    }

    default:
        wg_line(g, ";; unsupported expr kind %d", (int)node->kind);
        wg_line(g, "i64.const 0");
        break;
    }
}

/* =========================================================================
 * Statement emitter
 * ======================================================================= */

static void wasm_emit_stmt(WasmGen* g, ASTNode* node) {
    if (!node) return;

    switch (node->kind) {

    case ND_ASSIGN: {
        ASTNode* target = node->as.assign.target;
        ASTNode* value  = node->as.assign.value;
        if (target->kind != ND_IDENT) {
            wg_line(g, ";; non-ident assign target not supported");
            break;
        }
        const char* name = target->as.ident.name;
        const char* vtype = wasm_infer_type(g, value);
        /* Register the local if we haven't seen it */
        wg_local_add(g, name, vtype);
        wasm_emit_expr(g, value);
        wg_line(g, "local.set $%s", name);
        break;
    }

    case ND_AUG_ASSIGN: {
        ASTNode* target = node->as.aug_assign.target;
        ASTNode* value  = node->as.aug_assign.value;
        if (target->kind != ND_IDENT) {
            wg_line(g, ";; non-ident aug_assign target not supported");
            break;
        }
        const char* name = target->as.aug_assign.target->as.ident.name;
        const char* op   = node->as.aug_assign.op;
        const char* ltype = wg_local_type(g, name);
        if (!ltype) ltype = "i64";
        int use_f64 = (strcmp(ltype, "f64") == 0);

        wg_line(g, "local.get $%s", name);
        wasm_emit_expr(g, value);

        if (use_f64) {
            if      (strcmp(op, "+=") == 0) wg_line(g, "f64.add");
            else if (strcmp(op, "-=") == 0) wg_line(g, "f64.sub");
            else if (strcmp(op, "*=") == 0) wg_line(g, "f64.mul");
            else if (strcmp(op, "/=") == 0) wg_line(g, "f64.div");
            else wg_line(g, ";; unsupported aug op %s", op);
        } else {
            if      (strcmp(op, "+=") == 0) wg_line(g, "i64.add");
            else if (strcmp(op, "-=") == 0) wg_line(g, "i64.sub");
            else if (strcmp(op, "*=") == 0) wg_line(g, "i64.mul");
            else if (strcmp(op, "/=") == 0) wg_line(g, "i64.div_s");
            else wg_line(g, ";; unsupported aug op %s", op);
        }
        wg_line(g, "local.set $%s", name);
        break;
    }

    case ND_RETURN: {
        if (node->as.ret.value) {
            wasm_emit_expr(g, node->as.ret.value);
        }
        wg_line(g, "return");
        break;
    }

    case ND_IF: {
        /* Emit condition */
        wasm_emit_expr(g, node->as.if_stmt.cond);
        /* Wasm if takes an i32; our booleans are i64 so truncate */
        wg_line(g, "i32.wrap_i64");
        wg_line(g, "(if");
        g->indent++;
        wg_line(g, "(then");
        g->indent++;
        for (int i = 0; i < node->as.if_stmt.then_body.count; i++)
            wasm_emit_stmt(g, node->as.if_stmt.then_body.items[i]);
        g->indent--;
        wg_line(g, ")");

        /* elif chains: wrap in nested if/else */
        for (int ei = 0; ei < node->as.if_stmt.elif_count; ei++) {
            wg_line(g, "(else");
            g->indent++;
            wasm_emit_expr(g, node->as.if_stmt.elif_conds[ei]);
            wg_line(g, "i32.wrap_i64");
            wg_line(g, "(if");
            g->indent++;
            wg_line(g, "(then");
            g->indent++;
            for (int si = 0; si < node->as.if_stmt.elif_bodies[ei].count; si++)
                wasm_emit_stmt(g, node->as.if_stmt.elif_bodies[ei].items[si]);
            g->indent--;
            wg_line(g, ")");
            g->indent--;
            wg_line(g, ")");
            g->indent--;
            wg_line(g, ")");
        }

        if (node->as.if_stmt.has_else && node->as.if_stmt.elif_count == 0) {
            wg_line(g, "(else");
            g->indent++;
            for (int i = 0; i < node->as.if_stmt.else_body.count; i++)
                wasm_emit_stmt(g, node->as.if_stmt.else_body.items[i]);
            g->indent--;
            wg_line(g, ")");
        } else if (node->as.if_stmt.has_else && node->as.if_stmt.elif_count > 0) {
            /* else body goes inside the deepest elif else — already emitted above
             * in the elif chain.  Need to re-attach.  For simplicity, emit a
             * separate nested else here (the elif chain above closes early; this
             * appends a bare else to the outer if). */
            wg_line(g, "(else");
            g->indent++;
            for (int i = 0; i < node->as.if_stmt.else_body.count; i++)
                wasm_emit_stmt(g, node->as.if_stmt.else_body.items[i]);
            g->indent--;
            wg_line(g, ")");
        }

        g->indent--;
        wg_line(g, ")");
        break;
    }

    case ND_WHILE: {
        /*
         * (block $break_N
         *   (loop $continue_N
         *     ...condition...
         *     i32.wrap_i64
         *     i32.eqz
         *     br_if $break_N
         *     ...body...
         *     br $continue_N
         *   )
         * )
         */
        int lid = g->loop_id++;
        wg_line(g, "(block $break_%d", lid);
        g->indent++;
        wg_line(g, "(loop $continue_%d", lid);
        g->indent++;
        wasm_emit_expr(g, node->as.while_stmt.cond);
        wg_line(g, "i32.wrap_i64");
        wg_line(g, "i32.eqz");
        wg_line(g, "br_if $break_%d", lid);
        for (int i = 0; i < node->as.while_stmt.body.count; i++)
            wasm_emit_stmt(g, node->as.while_stmt.body.items[i]);
        wg_line(g, "br $continue_%d", lid);
        g->indent--;
        wg_line(g, ")");
        g->indent--;
        wg_line(g, ")");
        break;
    }

    case ND_BREAK:
        /* br to the closest enclosing block label.  With our loop_id counter
         * we'd need to track the current loop id.  Emit a comment + best-effort. */
        wg_line(g, "br $break_%d  ;; break", g->loop_id > 0 ? g->loop_id - 1 : 0);
        break;

    case ND_CONTINUE:
        wg_line(g, "br $continue_%d  ;; continue", g->loop_id > 0 ? g->loop_id - 1 : 0);
        break;

    case ND_EXPR_STMT: {
        ASTNode* expr = node->as.expr_stmt.expr;
        wasm_emit_expr(g, expr);
        /* drop the result unless it's a call to print (which we give a dummy
         * return value) or void — Wasm is stack-based so we must drop unused results */
        const char* t = wasm_infer_type(g, expr);
        /* Always drop — functions that are called for side effects leave a value */
        if (expr->kind == ND_CALL) {
            /* print returns dummy i64; drop it */
            wg_line(g, "drop");
        } else if (expr->kind != ND_ASSIGN) {
            wg_line(g, "drop");
        }
        break;
    }

    case ND_FUNC_DEF:
        /* Nested function defs not supported; emit comment */
        wg_line(g, ";; nested func_def '%s' skipped", node->as.func_def.name);
        break;

    default:
        wg_line(g, ";; unsupported stmt kind %d", (int)node->kind);
        break;
    }
}

/* =========================================================================
 * Function emitter
 * ======================================================================= */

/* First pass over a function body: collect all assigned local names and
 * their types so we can emit (local $name type) declarations upfront. */
static void wg_scan_locals(WasmGen* g, NodeList* stmts) {
    for (int i = 0; i < stmts->count; i++) {
        ASTNode* s = stmts->items[i];
        if (!s) continue;
        if (s->kind == ND_ASSIGN && s->as.assign.target->kind == ND_IDENT) {
            const char* name = s->as.assign.target->as.ident.name;
            const char* vtype = wasm_infer_type(g, s->as.assign.value);
            wg_local_add(g, name, vtype);
        } else if (s->kind == ND_IF) {
            wg_scan_locals(g, &s->as.if_stmt.then_body);
            for (int ei = 0; ei < s->as.if_stmt.elif_count; ei++)
                wg_scan_locals(g, &s->as.if_stmt.elif_bodies[ei]);
            if (s->as.if_stmt.has_else)
                wg_scan_locals(g, &s->as.if_stmt.else_body);
        } else if (s->kind == ND_WHILE) {
            wg_scan_locals(g, &s->as.while_stmt.body);
        }
    }
}

static void wasm_emit_func(WasmGen* g, ASTNode* node) {
    if (!node || node->kind != ND_FUNC_DEF) return;

    const char* fname = node->as.func_def.name;
    int nparams = node->as.func_def.params.count;

    wg_locals_reset(g);

    /* Collect params into locals table first (params are also locals in Wasm) */
    for (int i = 0; i < nparams; i++) {
        ASTNode* p = node->as.func_def.params.items[i];
        const char* pname = p->as.param.name;
        const char* ptype = "i64"; /* default */
        if (p->as.param.has_type && p->as.param.type_annot.name[0]) {
            if (strcmp(p->as.param.type_annot.name, "float") == 0) ptype = "f64";
        }
        wg_local_add(g, pname, ptype);
    }

    /* Pre-scan body for local variable declarations (excluding params) */
    int param_count_saved = g->local_count;
    wg_scan_locals(g, &node->as.func_def.body);
    /* locals beyond param_count_saved are true locals (not params) */

    /* Determine return type */
    const char* ret_type = NULL;
    if (node->as.func_def.ret_type.name[0]) {
        if (strcmp(node->as.func_def.ret_type.name, "float") == 0) ret_type = "f64";
        else ret_type = "i64";
    } else {
        /* Heuristic: scan for return statements */
        /* If body has a return with a float expr, use f64 */
        ret_type = "i64"; /* conservative default */
        for (int i = 0; i < node->as.func_def.body.count; i++) {
            ASTNode* s = node->as.func_def.body.items[i];
            if (s && s->kind == ND_RETURN && s->as.ret.value) {
                const char* rt = wasm_infer_type(g, s->as.ret.value);
                if (strcmp(rt, "f64") == 0) { ret_type = "f64"; break; }
            }
        }
    }

    /* Emit function header */
    /* Build param string */
    fprintf(g->out, "%*s(func $%s", g->indent * 2, "", fname);
    for (int i = 0; i < nparams; i++) {
        const char* pname = node->as.func_def.params.items[i]->as.param.name;
        const char* ptype = g->local_types[i]; /* already set above */
        fprintf(g->out, " (param $%s %s)", pname, ptype);
    }

    /* result type — check if function has any return statement */
    int has_return = 0;
    for (int i = 0; i < node->as.func_def.body.count; i++) {
        if (node->as.func_def.body.items[i] &&
            node->as.func_def.body.items[i]->kind == ND_RETURN)
            has_return = 1;
    }
    if (has_return) fprintf(g->out, " (result %s)", ret_type);
    fprintf(g->out, "\n");
    g->indent++;

    /* Emit non-param local variable declarations */
    for (int i = param_count_saved; i < g->local_count; i++) {
        wg_line(g, "(local $%s %s)", g->locals[i], g->local_types[i]);
    }

    /* Emit body */
    for (int i = 0; i < node->as.func_def.body.count; i++)
        wasm_emit_stmt(g, node->as.func_def.body.items[i]);

    g->indent--;
    wg_line(g, ")");
}

/* =========================================================================
 * Module emitter (top level)
 * ======================================================================= */

void wasm_emit_module(WasmGen* g, ASTNode* program, const char* src_file) {
    if (!program || program->kind != ND_PROGRAM) return;

    /* Pass 1: collect function signatures for type inference */
    wg_collect_funcs(g, program);

    /* Pass 2: pre-scan all string literals in the entire program so the
     * data section is correct even if strings appear inside functions. */
    /* (Strings are registered lazily during Pass 3; we emit data section
     *  after collecting during code generation.) */

    fprintf(g->out, "(module\n");
    g->indent = 1;

    /* Imports */
    wg_line(g, ";; Host imports — provide these from your JavaScript environment");
    wg_line(g, "(import \"env\" \"print_i64\" (func $print_i64 (param i64)))");
    wg_line(g, "(import \"env\" \"print_f64\" (func $print_f64 (param f64)))");
    wg_line(g, "(import \"env\" \"print_str\"  (func $print_str  (param i32)))");
    fprintf(g->out, "\n");

    /* Memory — 1 page (64 KB), exported so the host can read strings */
    wg_line(g, "(memory (export \"memory\") 1)");
    fprintf(g->out, "\n");

    /* Pass 3: emit all user functions.  String literals are collected as a
     * side-effect of wasm_emit_expr → wg_string_add. */

    /* We need two passes to emit data before functions, but string offsets
     * are only known after scanning the function bodies.  Strategy:
     *   3a. Emit functions to a temporary buffer,
     *   3b. Emit data section,
     *   3c. Flush function buffer.
     * For simplicity we use a two-pass approach with an in-memory file. */

    /* -- Two-pass: scan strings first, then emit -- */
    /* Pre-scan all string literals in the AST */
    for (int i = 0; i < program->as.program.stmts.count; i++) {
        ASTNode* s = program->as.program.stmts.items[i];
        if (!s) continue;
        /* We don't need to walk every node; just find ND_STR_LIT in the full
         * tree.  For correctness do a quick recursive scan. */
    }

    /* Strategy: emit functions to a temporary file, collect string literals
     * as a side-effect, emit the data section, then append the temp file.
     * This is portable (no POSIX open_memstream needed). */

    /* Create a temp file for function bodies */
    char tmp_path[512];
#ifdef _WIN32
    {
        char tmp_dir[256] = {0};
        GetTempPathA(sizeof(tmp_dir), tmp_dir);
        snprintf(tmp_path, sizeof(tmp_path), "%swasm_funcs_%u.tmp",
                 tmp_dir[0] ? tmp_dir : ".\\",
                 (unsigned)GetCurrentProcessId());
    }
#else
    snprintf(tmp_path, sizeof(tmp_path), "/tmp/wasm_funcs_%u.tmp",
             (unsigned)getpid());
#endif

    FILE* func_out = fopen(tmp_path, "w+b");
    if (!func_out) {
        /* Fallback: emit everything inline (data section after functions) */
        func_out = g->out;
        tmp_path[0] = '\0'; /* signal: no temp file */
    }

    FILE* original_out = g->out;
    int   original_indent = g->indent;

    g->out    = func_out;
    g->indent = 1;

    /* Emit function bodies — string literals are collected as a side-effect */
    int has_main = 0;
    for (int i = 0; i < program->as.program.stmts.count; i++) {
        ASTNode* s = program->as.program.stmts.items[i];
        if (!s) continue;
        if (s->kind == ND_FUNC_DEF) {
            if (strcmp(s->as.func_def.name, "main") == 0) has_main = 1;
            wasm_emit_func(g, s);
            fprintf(g->out, "\n");
        }
    }

    /* Emit top-level statements (those outside any function) as $main */
    int has_top_level = 0;
    for (int i = 0; i < program->as.program.stmts.count; i++) {
        ASTNode* s = program->as.program.stmts.items[i];
        if (!s) continue;
        if (s->kind != ND_FUNC_DEF &&
            s->kind != ND_IMPORT   &&
            s->kind != ND_STRUCT_DEF) {
            has_top_level = 1;
            break;
        }
    }

    if (has_top_level && !has_main) {
        has_main = 1;
        /* Reset locals for the synthetic main */
        wg_locals_reset(g);
        /* Pre-scan body for locals */
        for (int i = 0; i < program->as.program.stmts.count; i++) {
            ASTNode* s = program->as.program.stmts.items[i];
            if (!s || s->kind == ND_FUNC_DEF || s->kind == ND_IMPORT) continue;
            if (s->kind == ND_ASSIGN && s->as.assign.target->kind == ND_IDENT) {
                const char* name = s->as.assign.target->as.ident.name;
                const char* vtype = wasm_infer_type(g, s->as.assign.value);
                wg_local_add(g, name, vtype);
            }
        }

        fprintf(g->out, "%*s(func $main\n", g->indent * 2, "");
        g->indent++;

        /* Emit local declarations */
        for (int i = 0; i < g->local_count; i++)
            wg_line(g, "(local $%s %s)", g->locals[i], g->local_types[i]);

        /* Emit top-level statements */
        for (int i = 0; i < program->as.program.stmts.count; i++) {
            ASTNode* s = program->as.program.stmts.items[i];
            if (!s || s->kind == ND_FUNC_DEF || s->kind == ND_IMPORT) continue;
            wasm_emit_stmt(g, s);
        }
        g->indent--;
        fprintf(g->out, "%*s)\n\n", g->indent * 2, "");
    }

    /* Restore output pointer */
    fflush(func_out);
    g->out    = original_out;
    g->indent = original_indent;

    /* Emit data section (now that strings have been collected) */
    if (g->string_count > 0) {
        wg_line(g, ";; String data section");
        for (int i = 0; i < g->string_count; i++) {
            const char* sv = g->string_values[i];
            wg_indent(g);
            fprintf(g->out, "(data (i32.const %d) \"", g->string_offsets[i]);
            for (const char* c = sv; *c; c++) {
                unsigned char ch = (unsigned char)*c;
                if (ch == '"')       fprintf(g->out, "\\\"");
                else if (ch == '\\') fprintf(g->out, "\\\\");
                else if (ch == '\n') fprintf(g->out, "\\0a");
                else if (ch == '\t') fprintf(g->out, "\\09");
                else if (ch < 0x20 || ch > 0x7e)
                    fprintf(g->out, "\\%02x", ch);
                else
                    fputc(ch, g->out);
            }
            fprintf(g->out, "\\00\")\n"); /* null terminator */
        }
        fprintf(g->out, "\n");
    }

    /* Append function bodies from temp file */
    if (tmp_path[0] && func_out != original_out) {
        rewind(func_out);
        char fbuf[4096];
        size_t nr;
        while ((nr = fread(fbuf, 1, sizeof(fbuf), func_out)) > 0)
            fwrite(fbuf, 1, nr, g->out);
        fclose(func_out);
        remove(tmp_path);
    }

    /* Export main */
    if (has_main) {
        wg_line(g, "(export \"main\" (func $main))");
        fprintf(g->out, "\n");
    }

    /* Close module */
    g->indent = 0;
    fprintf(g->out, ")\n");
}

/* =========================================================================
 * Public API
 * ======================================================================= */

void wasm_gen_init(WasmGen* g, FILE* out) {
    memset(g, 0, sizeof(*g));
    g->out          = out ? out : stdout;
    g->string_offset = 0;
    g->indent       = 0;
    g->loop_id      = 0;
}
