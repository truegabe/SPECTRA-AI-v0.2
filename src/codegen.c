/* codegen.c — SPECTRA → C transpiler
 *
 * Walks the SPECTRA AST and emits C99 source code that uses the
 * specton / tensor / memory runtime headers.
 *
 * Usage:
 *   CodeGen cg;
 *   codegen_init(&cg);
 *   codegen_generate(&cg, program_ast);
 *   puts(codegen_output(&cg));
 *   codegen_free(&cg);
 */

#include "codegen.h"
#include "ast.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <inttypes.h>

/* =========================================================================
 * Internal helpers
 * ======================================================================= */

static void cg_error(CodeGen* cg, int line, const char* fmt, ...) {
    if (cg->had_error) return;
    cg->had_error = 1;
    va_list ap;
    va_start(ap, fmt);
    char tmp[200];
    vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    snprintf(cg->error_msg, 256, "[line %d] codegen error: %s", line, tmp);
}

/* Grow the output buffer to fit at least `need` more bytes. */
static void cg_ensure(CodeGen* cg, int need) {
    if (cg->len + need + 1 <= cg->cap) return;
    int new_cap = cg->cap * 2 + need + 256;
    char* nb = (char*)realloc(cg->buf, (size_t)new_cap);
    if (!nb) { cg->had_error = 1; snprintf(cg->error_msg, 256, "out of memory"); return; }
    cg->buf = nb;
    cg->cap = new_cap;
}

/* Append raw bytes to output buffer */
static void cg_append(CodeGen* cg, const char* s, int len) {
    if (cg->had_error) return;
    cg_ensure(cg, len);
    memcpy(cg->buf + cg->len, s, (size_t)len);
    cg->len += len;
    cg->buf[cg->len] = '\0';
}

/* Printf to output buffer */
static void cg_printf(CodeGen* cg, const char* fmt, ...) {
    if (cg->had_error) return;
    char tmp[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n < 0) n = 0;
    if (n >= (int)sizeof(tmp)) n = (int)sizeof(tmp) - 1;
    cg_append(cg, tmp, n);
}

/* Emit indentation */
static void cg_do_indent(CodeGen* cg) {
    for (int i = 0; i < cg->indent; i++) cg_append(cg, "    ", 4);
}

/* Emit an indented line */
static void cg_line(CodeGen* cg, const char* fmt, ...) {
    if (cg->had_error) return;
    cg_do_indent(cg);
    char tmp[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n < 0) n = 0;
    if (n >= (int)sizeof(tmp)) n = (int)sizeof(tmp) - 1;
    cg_append(cg, tmp, n);
    cg_append(cg, "\n", 1);
}

/* Emit a literal string + newline with NO format-string processing.
 * Use this for verbatim C source that may contain '%' characters.       */
static void cg_rawliteral(CodeGen* cg, const char* s) {
    if (cg->had_error) return;
    cg_append(cg, s, (int)strlen(s));
    cg_append(cg, "\n", 1);
}

/* Emit a raw (no-indent) line */
static void cg_rawline(CodeGen* cg, const char* fmt, ...) {
    if (cg->had_error) return;
    char tmp[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n < 0) n = 0;
    if (n >= (int)sizeof(tmp)) n = (int)sizeof(tmp) - 1;
    cg_append(cg, tmp, n);
    cg_append(cg, "\n", 1);
}

/* Unique temp name */
static void cg_tempname(CodeGen* cg, const char* prefix, char* out, int outsz) {
    snprintf(out, (size_t)outsz, "_%s%d_", prefix, ++cg->temp_count);
}

/* =========================================================================
 * Declaration tracking
 * ======================================================================= */

static int decl_has(CgDeclSet* ds, const char* name) {
    for (int i = 0; i < ds->count; i++)
        if (strcmp(ds->names[i], name) == 0) return 1;
    return 0;
}

static void decl_add(CgDeclSet* ds, const char* name) {
    if (1) {
        snprintf(ds->names[ds->count], 64, "%.63s", name);  ds->names[ds->count][63]  = '\0';
        ds->types[ds->count][0] = '\0';            /* unknown — caller may fill */
        ds->count++;
    }
}

static void decl_add_typed(CgDeclSet* ds, const char* name, const char* ctype) {
    /* no cap */
    snprintf(ds->names[ds->count], 64, "%.63s", name);  ds->names[ds->count][63] = '\0';
    if (ctype) {
        snprintf(ds->types[ds->count], 32, "%.31s", ctype);  ds->types[ds->count][31] = '\0';
    } else {
        ds->types[ds->count][0] = '\0';
    }
    ds->count++;
}

static const char* decl_lookup_type(CgDeclSet* ds, const char* name) {
    for (int i = 0; i < ds->count; i++)
        if (strcmp(ds->names[i], name) == 0) return ds->types[i];
    return "";
}

/* =========================================================================
 * Type mapping
 * ======================================================================= */

static const char* type_to_c(const TypeNode* t) {
    if (!t || t->name[0] == '\0') return "Specton";
    const char* n = t->name;
    if (strcmp(n, "int")   == 0) return t->is_ptr ? "int64_t*"     : "int64_t";
    if (strcmp(n, "float") == 0) return t->is_ptr ? "double*"      : "double";
    if (strcmp(n, "str")   == 0) return "const char*";
    if (strcmp(n, "bool")  == 0) return t->is_ptr ? "int*"         : "int";
    if (strcmp(n, "void")  == 0) return "void";
    if (strcmp(n, "byte")  == 0) return "uint8_t";
    if (strcmp(n, "spect") == 0 ||
        strcmp(n, "Specton") == 0) return t->is_ptr ? "Specton*"   : "Specton";
    if (strcmp(n, "SpectArray")  == 0) return "SpectArray*";
    if (strcmp(n, "SpectMatrix") == 0) return "SpectMatrix*";
    if (strcmp(n, "SpectTensor") == 0) return "SpectTensor*";
    /* SPECTRA generic-container annotations */
    if (strcmp(n, "list") == 0 || strcmp(n, "List") == 0) return "SpList*";
    if (strcmp(n, "dict") == 0 || strcmp(n, "Dict") == 0 ||
        strcmp(n, "map")  == 0 || strcmp(n, "Map")  == 0) return "SpMap*";
    if (strcmp(n, "size_t")   == 0) return "size_t";
    if (strcmp(n, "uint8_t")  == 0) return "uint8_t";
    if (strcmp(n, "char")     == 0) return t->is_ptr ? "char*" : "char";
    /* User-defined struct or unknown: return name as-is */
    static char buf[80];
    if (t->is_ptr) { snprintf(buf, sizeof(buf), "%s*", n); return buf; }
    return n;
}

/* File-static pointer set at the start of codegen_generate so static
 * helpers (notably infer_type) can resolve identifier types via the
 * current CodeGen's decl set. */
static CodeGen* g_active_cg = NULL;

/* Mirror of the static name→cap tables in compiler_bc.c so the C
 * transpiler can refuse to emit calls outside the source's `requires`
 * set.  Kept tight: only the dangerous builtins, namespace-qualified
 * (os.X, http.X, ...) helpers, and the globals registered to a cap.   */
typedef struct { const char* name; const char* cap; } CgNameCap;
static const CgNameCap cg_global_caps[] = {
    { "raw_alloc", "ffi"    }, { "raw_free", "ffi"    },
    { "broadcast", "cortex" }, { "listen",   "cortex" },
    { "remember",  "memory" }, { "recall",   "memory" },
    { "exit",      "exec"   },
    { NULL, NULL }
};
static const struct { const char* ns; const char* m; const char* cap; }
cg_method_caps[] = {
    { "os", "read",    "io"   }, { "os", "write",   "io"   },
    { "os", "append",  "io"   }, { "os", "exists",  "io"   },
    { "os", "isfile",  "io"   }, { "os", "isdir",   "io"   },
    { "os", "listdir", "io"   }, { "os", "getcwd",  "io"   },
    { "os", "mkdir",   "exec" }, { "os", "remove",  "exec" },
    { "os", "system",  "exec" }, { "os", "exit",    "exec" },
    { "os", "env",     "env"  }, { "os", "getenv",  "env"  },
    { "io", "read",      "io" }, { "io", "write",   "io"   },
    { "io", "append",    "io" }, { "io", "exists",  "io"   },
    { "io", "lines",     "io" }, { "io", "read_file","io"  },
    { "http", "get",  "net" }, { "http", "post", "net" },
    { "json", "parse", NULL },                          /* pure */
    { "json", "stringify", NULL },                      /* pure */
    { "cortex", "register", "cortex" }, { "cortex", "send",  "cortex" },
    { "cortex", "reply",    "cortex" }, { "cortex", "feed",  "cortex" },
    { "cortex", "unread",   "cortex" }, { "cortex", "post",  "cortex" },
    { NULL, NULL, NULL }
};

static const char* cg_lookup_global_cap(const char* name) {
    for (int i = 0; cg_global_caps[i].name; i++)
        if (strcmp(cg_global_caps[i].name, name) == 0) return cg_global_caps[i].cap;
    return NULL;
}
static const char* cg_lookup_method_cap(const char* ns, const char* m) {
    if (!ns || !m) return NULL;
    for (int i = 0; cg_method_caps[i].ns; i++)
        if (strcmp(cg_method_caps[i].ns, ns) == 0 &&
            strcmp(cg_method_caps[i].m,  m)  == 0) return cg_method_caps[i].cap;
    return NULL;
}
static int cg_caps_allow(CodeGen* cg, const char* cap) {
    if (!cap) return 1;
    if (!cg->has_requires) return 1;
    for (int i = 0; i < cg->req_cap_count; i++) {
        if (strcmp(cg->req_caps[i], "*") == 0) return 1;
        if (strcmp(cg->req_caps[i], cap) == 0) return 1;
    }
    return 0;
}

/* Infer a C type name from a literal or simple expression node.
 * Propagates `const char*` through `+` chains and recognises known
 * string-returning builtins so nested concats end up using sp_concat
 * (not spect_add) at every level.                                        */
static const char* infer_type(ASTNode* node) {
    if (!node) return "Specton";
    switch (node->kind) {
        case ND_INT_LIT:   return "int64_t";
        case ND_FLOAT_LIT: return "double";
        case ND_STR_LIT:
        case ND_FSTR_LIT:  return "const char*";
        case ND_BOOL_LIT:  return "int";
        case ND_NULL_LIT:  return "void*";
        case ND_WAVE_LIT:
        case ND_RANGE_LIT: return "Specton";
        case ND_ARRAY_LIT:
        case ND_LIST_COMP: return "SpList*";
        case ND_DICT_LIT:
        case ND_DICT_COMP: return "SpMap*";

        case ND_IDENT: {
            if (g_active_cg) {
                const char* t = decl_lookup_type(&g_active_cg->decls,
                                                 node->as.ident.name);
                if (t && t[0]) return t;
            }
            return "Specton";
        }

        case ND_BINARY: {
            const char* op = node->as.binary.op;
            const char* L = infer_type(node->as.binary.left);
            const char* R = infer_type(node->as.binary.right);

            /* Comparison / logical operators → int (bool) */
            if (strcmp(op, "==") == 0 || strcmp(op, "!=") == 0 ||
                strcmp(op, "<")  == 0 || strcmp(op, ">")  == 0 ||
                strcmp(op, "<=") == 0 || strcmp(op, ">=") == 0 ||
                strcmp(op, "and") == 0 || strcmp(op, "or") == 0 ||
                strcmp(op, "&&")  == 0 || strcmp(op, "||") == 0 ||
                strcmp(op, "in")  == 0) return "int";

            /* `+` chains involving strings yield strings */
            if (strcmp(op, "+") == 0 &&
                (strcmp(L, "const char*") == 0 ||
                 strcmp(R, "const char*") == 0)) return "const char*";

            /* Arithmetic widening: float dominates, then int */
            int arith = (strcmp(op, "+")  == 0 || strcmp(op, "-")  == 0 ||
                        strcmp(op, "*")   == 0 || strcmp(op, "/")  == 0 ||
                        strcmp(op, "%")   == 0 || strcmp(op, "//") == 0 ||
                        strcmp(op, "**")  == 0);
            if (arith) {
                if (strcmp(L, "double") == 0 || strcmp(R, "double") == 0)
                    return "double";
                if (strcmp(L, "int64_t") == 0 && strcmp(R, "int64_t") == 0)
                    return "int64_t";
            }
            return "Specton";
        }

        case ND_CALL: {
            /* Recognise calls that we know return a C string. */
            if (node->as.call.callee->kind == ND_IDENT) {
                const char* n = node->as.call.callee->as.ident.name;
                if (strcmp(n, "tostr")  == 0 ||
                    strcmp(n, "format") == 0 ||
                    strcmp(n, "typeof") == 0 ||
                    strcmp(n, "recall") == 0 ||
                    strcmp(n, "str")    == 0) return "const char*";
                if (strcmp(n, "int")    == 0 || strcmp(n, "toint")   == 0) return "int64_t";
                if (strcmp(n, "float")  == 0 || strcmp(n, "tofloat") == 0) return "double";
                if (strcmp(n, "bool")   == 0 || strcmp(n, "tobool")  == 0) return "int";
                if (strcmp(n, "len")   == 0) return "int64_t";
                if (strcmp(n, "sorted")   == 0 ||
                    strcmp(n, "reversed") == 0 ||
                    strcmp(n, "enumerate") == 0 ||
                    strcmp(n, "list")      == 0) return "SpList*";
                if (strcmp(n, "dict") == 0) return "SpMap*";
                if (strcmp(n, "wave_from_dict") == 0) return "Specton";

                /* User-defined function: consult the persistent function-
                 * signature table populated by the forward-decl scan. */
                if (g_active_cg) {
                    for (int fi = 0; fi < g_active_cg->funcs.count; fi++)
                        if (strcmp(g_active_cg->funcs.names[fi], n) == 0)
                            return g_active_cg->funcs.ret_types[fi];
                    /* Fallback: local decl set (rarely contains func names). */
                    const char* t = decl_lookup_type(&g_active_cg->decls, n);
                    if (t && t[0]) return t;
                }
            }
            return "Specton";
        }

        case ND_INDEX: {
            const char* ot = infer_type(node->as.index_expr.obj);
            if (strcmp(ot, "SpList*") == 0)        return "const char*";
            if (strcmp(ot, "SpMap*")  == 0)        return "const char*";
            if (strcmp(ot, "const char*") == 0)    return "const char*";
            return "Specton";
        }

        case ND_METHOD_CALL: {
            const char* m = node->as.method_call.method;
            /* String methods returning new strings */
            if (strcmp(m, "upper")   == 0 || strcmp(m, "lower") == 0 ||
                strcmp(m, "strip")   == 0 || strcmp(m, "replace") == 0)
                return "const char*";
            /* String methods returning lists */
            if (strcmp(m, "split") == 0) return "SpList*";
            /* Map iteration methods returning lists */
            if (strcmp(m, "keys") == 0 || strcmp(m, "values") == 0)
                return "SpList*";
            /* String slice and repeat return strings */
            if (strcmp(m, "slice") == 0 || strcmp(m, "repeat") == 0)
                return "const char*";
            /* List join returns a string */
            if (strcmp(m, "join") == 0) return "const char*";
            /* List sum returns an int */
            if (strcmp(m, "sum") == 0) return "int64_t";
            /* String/list methods returning int */
            if (strcmp(m, "len")    == 0 || strcmp(m, "find")  == 0)
                return "int64_t";
            if (strcmp(m, "startswith") == 0 || strcmp(m, "endswith") == 0 ||
                strcmp(m, "contains")   == 0)
                return "int";
            /* List pop returns const char* in our SpList model */
            if (strcmp(m, "pop") == 0) return "const char*";
            /* Map .get(key) returns a string */
            if (strcmp(m, "get") == 0) return "const char*";

            /* Module namespace calls */
            if (node->as.method_call.obj->kind == ND_IDENT) {
                const char* mod = node->as.method_call.obj->as.ident.name;
                if (strcmp(mod, "os") == 0 &&
                    (strcmp(m, "getenv") == 0 || strcmp(m, "env") == 0 ||
                     strcmp(m, "getcwd") == 0 || strcmp(m, "read") == 0))
                    return "const char*";
                if (strcmp(mod, "os") == 0 &&
                    (strcmp(m, "exists") == 0 || strcmp(m, "remove") == 0 ||
                     strcmp(m, "system") == 0 || strcmp(m, "write")  == 0 ||
                     strcmp(m, "exit")   == 0))
                    return "int";
                if (strcmp(mod, "io") == 0 &&
                    (strcmp(m, "read_file") == 0 || strcmp(m, "read") == 0))
                    return "const char*";
                if (strcmp(mod, "io") == 0 && strcmp(m, "exists") == 0)
                    return "int";
                if (strcmp(mod, "io") == 0 && strcmp(m, "lines") == 0)
                    return "SpList*";
                if (strcmp(mod, "os") == 0 && strcmp(m, "argv") == 0)
                    return "SpList*";
                if (strcmp(mod, "json") == 0 && strcmp(m, "stringify") == 0)
                    return "const char*";
                if (strcmp(mod, "json") == 0 && strcmp(m, "parse") == 0)
                    return "SpMap*";
                if (strcmp(mod, "math") == 0) {
                    if (strcmp(m, "pi") == 0 || strcmp(m, "e") == 0 ||
                        strcmp(m, "sin")  == 0 || strcmp(m, "cos") == 0 ||
                        strcmp(m, "tan")  == 0 || strcmp(m, "sqrt") == 0 ||
                        strcmp(m, "log")  == 0 || strcmp(m, "log2") == 0 ||
                        strcmp(m, "log10")== 0 || strcmp(m, "exp")  == 0 ||
                        strcmp(m, "fabs") == 0 || strcmp(m, "floor")== 0 ||
                        strcmp(m, "ceil") == 0 || strcmp(m, "pow")  == 0 ||
                        strcmp(m, "min")  == 0 || strcmp(m, "max")  == 0)
                        return "double";
                }
                if (strcmp(mod, "regex") == 0) {
                    if (strcmp(m, "match") == 0)    return "int";
                    if (strcmp(m, "find") == 0)     return "int64_t";
                    if (strcmp(m, "find_all") == 0) return "SpList*";
                    if (strcmp(m, "groups") == 0)   return "SpList*";
                }
            }
            return "Specton";
        }

        default: return "Specton";
    }
}

/* =========================================================================
 * Forward declarations for mutual recursion
 * ======================================================================= */

static void cg_gen_stmt(CodeGen* cg, ASTNode* node);
static char* cg_gen_expr(CodeGen* cg, ASTNode* node); /* caller frees */

/* =========================================================================
 * Expression generator — returns heap-allocated C expression string
 * ======================================================================= */

/* Helper: escape a string for C output */
static char* escape_str(const char* s) {
    int len = (int)strlen(s);
    char* out = (char*)malloc((size_t)(len * 4 + 4));
    if (!out) return strdup("\"\"");
    int j = 0;
    out[j++] = '"';
    for (int i = 0; s[i]; i++) {
        if      (s[i] == '"')  { out[j++] = '\\'; out[j++] = '"';  }
        else if (s[i] == '\\') { out[j++] = '\\'; out[j++] = '\\'; }
        else if (s[i] == '\n') { out[j++] = '\\'; out[j++] = 'n';  }
        else if (s[i] == '\r') { out[j++] = '\\'; out[j++] = 'r';  }
        else if (s[i] == '\t') { out[j++] = '\\'; out[j++] = 't';  }
        else out[j++] = s[i];
    }
    out[j++] = '"';
    out[j] = '\0';
    return out;
}

static char* cg_gen_expr(CodeGen* cg, ASTNode* node) {
    if (!node) return strdup("NULL");
    if (cg->had_error) return strdup("0");

    char tmp[4096];

    switch (node->kind) {

    case ND_INT_LIT:
        snprintf(tmp, sizeof(tmp), "%" PRId64, node->as.int_lit.value);
        return strdup(tmp);

    case ND_FLOAT_LIT: {
        snprintf(tmp, sizeof(tmp), "%.17g", node->as.float_lit.value);
        /* Ensure it has a decimal point so C parses it as double */
        if (!strchr(tmp, '.') && !strchr(tmp, 'e') && !strchr(tmp, 'n'))
            strcat(tmp, ".0");
        return strdup(tmp);
    }

    case ND_STR_LIT:
        return escape_str(node->as.str_lit.value);

    case ND_BOOL_LIT:
        return strdup(node->as.bool_lit.value ? "1" : "0");

    case ND_NULL_LIT:
        return strdup("NULL");

    case ND_WAVE_LIT: {
        /* Emit helper statements, return temp var name */
        char wv[32], sv[32];
        cg_tempname(cg, "wave", wv, sizeof(wv));
        cg_tempname(cg, "sp",   sv, sizeof(sv));
        cg_do_indent(cg);
        cg_printf(cg, "float %s[10] = {", wv);
        for (int i = 0; i < 10; i++) {
            float w = node->as.wave_lit.weights[i];
            if (i > 0) cg_printf(cg, ", ");
            char fb[32]; snprintf(fb, sizeof(fb), "%.6ff", w);
            cg_append(cg, fb, (int)strlen(fb));
        }
        cg_printf(cg, "};\n");
        cg_line(cg, "Specton %s = spect_wave(%s);", sv, wv);
        return strdup(sv);
    }

    case ND_RANGE_LIT: {
        snprintf(tmp, sizeof(tmp), "spect_range(%d, %d)",
                 node->as.range_lit.lo, node->as.range_lit.hi);
        return strdup(tmp);
    }

    case ND_IDENT:
        return strdup(node->as.ident.name);

    case ND_ARRAY_LIT: {
        /* General list literal `[a, b, c]` → SpList* of stringified values.
         * Numeric and bool items are auto-converted via sp_*_to_str helpers
         * so callers can read them back with atoi/atof/strcmp.            */
        int n = node->as.array_lit.elements.count;
        char av[32];
        cg_tempname(cg, "list", av, sizeof(av));
        cg_line(cg, "SpList* %s = sp_list_new();", av);
        for (int i = 0; i < n; i++) {
            ASTNode* e = node->as.array_lit.elements.items[i];
            char* ev = cg_gen_expr(cg, e);
            const char* et = infer_type(e);
            if (strcmp(et, "int64_t") == 0)
                cg_line(cg, "sp_list_append(%s, sp_int_to_str(%s));", av, ev);
            else if (strcmp(et, "double") == 0)
                cg_line(cg, "sp_list_append(%s, sp_dbl_to_str(%s));", av, ev);
            else if (strcmp(et, "int") == 0)   /* bool */
                cg_line(cg, "sp_list_append(%s, sp_tostr_bool(%s));", av, ev);
            else
                cg_line(cg, "sp_list_append(%s, %s);", av, ev);
            free(ev);
        }
        return strdup(av);
    }

    case ND_LIST_COMP: {
        /* List comprehension — emit an empty list placeholder for the C transpiler.
         * Full expansion requires statement-expression extensions; use the interpreter
         * backend for list comprehension evaluation. */
        char lc[32];
        cg_tempname(cg, "lc", lc, sizeof(lc));
        cg_line(cg, "SpList* %s = sp_list_new(); /* list comprehension (runtime expansion) */", lc);
        return strdup(lc);
    }

    case ND_DICT_COMP: {
        /* Dict comprehension — placeholder for C transpiler; use interpreter backend. */
        char dc[32];
        cg_tempname(cg, "dc", dc, sizeof(dc));
        cg_line(cg, "SpMap* %s = sp_map_new(); /* dict comprehension (runtime expansion) */", dc);
        return strdup(dc);
    }

    case ND_DICT_LIT: {
        /* Build an SpMap.  Keys are converted to strings; values too —
         * if a value is non-string we coerce via sp_int_to_str/sp_dbl_to_str. */
        int n = node->as.dict_lit.keys.count;
        char mv[32];
        cg_tempname(cg, "map", mv, sizeof(mv));
        cg_line(cg, "SpMap* %s = sp_map_new();", mv);
        for (int i = 0; i < n; i++) {
            ASTNode* k = node->as.dict_lit.keys.items[i];
            ASTNode* v = node->as.dict_lit.values.items[i];
            char* kv = cg_gen_expr(cg, k);
            char* vv = cg_gen_expr(cg, v);
            const char* vt = infer_type(v);
            const char* vexpr_buf;
            char coerced[1024];
            if (strcmp(vt, "int64_t") == 0) {
                snprintf(coerced, sizeof(coerced), "sp_int_to_str(%s)", vv);
                vexpr_buf = coerced;
            } else if (strcmp(vt, "double") == 0) {
                snprintf(coerced, sizeof(coerced), "sp_dbl_to_str(%s)", vv);
                vexpr_buf = coerced;
            } else {
                vexpr_buf = vv;
            }
            cg_line(cg, "sp_map_set(%s, %s, %s);", mv, kv, vexpr_buf);
            free(kv); free(vv);
        }
        return strdup(mv);
    }

    case ND_BINARY: {
        const char* op = node->as.binary.op;
        char* L = cg_gen_expr(cg, node->as.binary.left);
        char* R = cg_gen_expr(cg, node->as.binary.right);

        /* String concatenation: if either side is a string literal or a
         * call known to return str, emit sp_concat() instead of spect_add. */
        const char* lt = infer_type(node->as.binary.left);
        const char* rt = infer_type(node->as.binary.right);
        int either_str = (strcmp(lt, "const char*") == 0 ||
                          strcmp(rt, "const char*") == 0);
        if (strcmp(op, "+") == 0 && either_str) {
            /* Coerce the non-string side to a string */
            char Ls[1024], Rs[1024];
            if (strcmp(lt, "int64_t") == 0)
                snprintf(Ls, sizeof(Ls), "sp_int_to_str(%s)", L);
            else if (strcmp(lt, "double") == 0)
                snprintf(Ls, sizeof(Ls), "sp_dbl_to_str(%s)", L);
            else
                snprintf(Ls, sizeof(Ls), "%s", L);
            if (strcmp(rt, "int64_t") == 0)
                snprintf(Rs, sizeof(Rs), "sp_int_to_str(%s)", R);
            else if (strcmp(rt, "double") == 0)
                snprintf(Rs, sizeof(Rs), "sp_dbl_to_str(%s)", R);
            else
                snprintf(Rs, sizeof(Rs), "%s", R);
            snprintf(tmp, sizeof(tmp), "sp_concat(%s, %s)", Ls, Rs);
            free(L); free(R);
            return strdup(tmp);
        }

        /* String-aware comparison: use strcmp so content (not pointers) is checked.
         * If one side is a string and the other is numeric, coerce the numeric
         * side to a string first (matches the flat-string SpList/SpMap model). */
        if ((strcmp(lt, "const char*") == 0 || strcmp(rt, "const char*") == 0) &&
            (strcmp(op, "==") == 0 || strcmp(op, "!=") == 0 ||
             strcmp(op, "<")  == 0 || strcmp(op, ">")  == 0 ||
             strcmp(op, "<=") == 0 || strcmp(op, ">=") == 0)) {
            char Ls[1024], Rs[1024];
            if (strcmp(lt, "const char*") != 0) {
                if (strcmp(lt, "int64_t") == 0)
                    snprintf(Ls, sizeof(Ls), "sp_int_to_str(%s)", L);
                else if (strcmp(lt, "double") == 0)
                    snprintf(Ls, sizeof(Ls), "sp_dbl_to_str(%s)", L);
                else
                    snprintf(Ls, sizeof(Ls), "%s", L);
            } else snprintf(Ls, sizeof(Ls), "%s", L);
            if (strcmp(rt, "const char*") != 0) {
                if (strcmp(rt, "int64_t") == 0)
                    snprintf(Rs, sizeof(Rs), "sp_int_to_str(%s)", R);
                else if (strcmp(rt, "double") == 0)
                    snprintf(Rs, sizeof(Rs), "sp_dbl_to_str(%s)", R);
                else
                    snprintf(Rs, sizeof(Rs), "%s", R);
            } else snprintf(Rs, sizeof(Rs), "%s", R);
            snprintf(tmp, sizeof(tmp), "(strcmp(%s, %s) %s 0)", Ls, Rs, op);
            free(L); free(R);
            return strdup(tmp);
        }

        /* String repetition: "abc" * 3 → "abcabcabc" */
        if (strcmp(op, "*") == 0) {
            int l_is_str = (strcmp(lt, "const char*") == 0);
            int r_is_str = (strcmp(rt, "const char*") == 0);
            if (l_is_str || r_is_str) {
                if (l_is_str)
                    snprintf(tmp, sizeof(tmp), "sp_str_repeat(%s, (long long)(%s))", L, R);
                else
                    snprintf(tmp, sizeof(tmp), "sp_str_repeat(%s, (long long)(%s))", R, L);
                free(L); free(R);
                return strdup(tmp);
            }
        }

        /* Pure-numeric arithmetic: skip spect_* and emit raw C operators. */
        int l_num = (strcmp(lt, "int64_t") == 0 || strcmp(lt, "double") == 0 ||
                    strcmp(lt, "int") == 0);
        int r_num = (strcmp(rt, "int64_t") == 0 || strcmp(rt, "double") == 0 ||
                    strcmp(rt, "int") == 0);
        if (l_num && r_num) {
            if (strcmp(op, "+")  == 0 || strcmp(op, "-") == 0 ||
                strcmp(op, "*")  == 0 || strcmp(op, "/") == 0) {
                snprintf(tmp, sizeof(tmp), "((%s) %s (%s))", L, op, R);
                free(L); free(R); return strdup(tmp);
            }
            if (strcmp(op, "%") == 0) {
                /* Use fmod for double, % for int */
                if (strcmp(lt, "double") == 0 || strcmp(rt, "double") == 0)
                    snprintf(tmp, sizeof(tmp), "fmod((double)(%s), (double)(%s))", L, R);
                else
                    snprintf(tmp, sizeof(tmp), "((%s) %% (%s))", L, R);
                free(L); free(R); return strdup(tmp);
            }
            if (strcmp(op, "//") == 0) {
                snprintf(tmp, sizeof(tmp), "((int64_t)((%s) / (%s)))", L, R);
                free(L); free(R); return strdup(tmp);
            }
        }

        /* Specton-specific / SPECTRA-specific operators */
        if (strcmp(op, "+")   == 0) snprintf(tmp, sizeof(tmp), "spect_add(%s, %s)", L, R);
        else if (strcmp(op, "-")  == 0) snprintf(tmp, sizeof(tmp), "spect_sub(%s, %s)", L, R);
        else if (strcmp(op, "*")  == 0) snprintf(tmp, sizeof(tmp), "spect_mul(%s, %s)", L, R);
        else if (strcmp(op, "/")  == 0) snprintf(tmp, sizeof(tmp), "spect_div(%s, %s)", L, R);
        else if (strcmp(op, "%")  == 0) snprintf(tmp, sizeof(tmp), "(%s %% %s)", L, R);
        else if (strcmp(op, "//") == 0) snprintf(tmp, sizeof(tmp), "((%s) / (%s))", L, R);
        else if (strcmp(op, "**") == 0) snprintf(tmp, sizeof(tmp), "pow((double)(%s), (double)(%s))", L, R);
        else if (strcmp(op, "@")  == 0) snprintf(tmp, sizeof(tmp), "smat_matmul(%s, %s)", L, R);
        else if (strcmp(op, "~>") == 0) snprintf(tmp, sizeof(tmp), "spect_collapse(%s)", L);
        else if (strcmp(op, "<~") == 0) snprintf(tmp, sizeof(tmp), "spect_spread(%s, %s)", L, R);
        else if (strcmp(op, "><") == 0) snprintf(tmp, sizeof(tmp), "spect_interfere(%s, %s)", L, R);
        else if (strcmp(op, "<>") == 0) snprintf(tmp, sizeof(tmp), "spect_resonate(%s, %s)", L, R);
        else if (strcmp(op, "~=") == 0) snprintf(tmp, sizeof(tmp), "spect_fuzzy_eq(%s, %s, 0.1f)", L, R);
        else if (strcmp(op, "==") == 0) snprintf(tmp, sizeof(tmp), "(%s == %s)", L, R);
        else if (strcmp(op, "!=") == 0) snprintf(tmp, sizeof(tmp), "(%s != %s)", L, R);
        else if (strcmp(op, "<")  == 0) snprintf(tmp, sizeof(tmp), "(%s < %s)", L, R);
        else if (strcmp(op, ">")  == 0) snprintf(tmp, sizeof(tmp), "(%s > %s)", L, R);
        else if (strcmp(op, "<=") == 0) snprintf(tmp, sizeof(tmp), "(%s <= %s)", L, R);
        else if (strcmp(op, ">=") == 0) snprintf(tmp, sizeof(tmp), "(%s >= %s)", L, R);
        else if (strcmp(op, "and") == 0 || strcmp(op, "&&") == 0)
            snprintf(tmp, sizeof(tmp), "(%s && %s)", L, R);
        else if (strcmp(op, "or") == 0 || strcmp(op, "||") == 0)
            snprintf(tmp, sizeof(tmp), "(%s || %s)", L, R);
        else if (strcmp(op, "in") == 0) {
            /* Polymorphic containment: dispatch on the right-hand container type. */
            const char* rtt = infer_type(node->as.binary.right);
            if (strcmp(rtt, "SpList*") == 0)
                snprintf(tmp, sizeof(tmp), "sp_list_contains(%s, %s)", R, L);
            else if (strcmp(rtt, "SpMap*") == 0)
                snprintf(tmp, sizeof(tmp), "sp_map_has(%s, %s)", R, L);
            else if (strcmp(rtt, "const char*") == 0)
                snprintf(tmp, sizeof(tmp), "sp_str_in(%s, %s)", L, R);
            else
                snprintf(tmp, sizeof(tmp), "/* %s in %s */ 0", L, R);
        }
        else
            snprintf(tmp, sizeof(tmp), "(%s %s %s)", L, op, R);

        free(L); free(R);
        return strdup(tmp);
    }

    case ND_UNARY: {
        const char* op = node->as.unary.op;
        char* V = cg_gen_expr(cg, node->as.unary.operand);
        if      (strcmp(op, "-")   == 0) snprintf(tmp, sizeof(tmp), "(-%s)", V);
        else if (strcmp(op, "not") == 0) snprintf(tmp, sizeof(tmp), "(!%s)", V);
        else if (strcmp(op, "~")   == 0) snprintf(tmp, sizeof(tmp), "spect_invert(%s)", V);
        else if (strcmp(op, "?")   == 0) snprintf(tmp, sizeof(tmp), "spect_observe(%s)", V);
        else                             snprintf(tmp, sizeof(tmp), "(%s%s)", op, V);
        free(V);
        return strdup(tmp);
    }

    case ND_CALL: {
        ASTNode* callee = node->as.call.callee;
        int argc = node->as.call.args.count;

        /* Compile-time capability check on the C transpiler side. */
        if (callee->kind == ND_IDENT && cg->has_requires) {
            const char* nm = callee->as.ident.name;
            const char* cap = cg_lookup_global_cap(nm);
            if (cap && !cg_caps_allow(cg, cap)) {
                cg_error(cg, node->line,
                    "capability '%s' required for '%s' but not in `requires` "
                    "[medic-pathology: capability_violation]", cap, nm);
                return strdup("0");
            }
        }

        /* Handle built-in functions */
        if (callee->kind == ND_IDENT) {
            const char* name = callee->as.ident.name;

            if (strcmp(name, "print") == 0) {
                /* Multi-arg print: emit each arg with its type-appropriate
                 * format, separating with spaces; trailing newline only at the
                 * end.                                                       */
                if (argc == 0) {
                    cg_line(cg, "printf(\"\\n\");");
                    return strdup("0 /* print */");
                }
                for (int i = 0; i < argc; i++) {
                    ASTNode* arg = node->as.call.args.items[i];
                    char* av = cg_gen_expr(cg, arg);
                    const char* ctype = infer_type(arg);
                    const char* sep = (i == 0) ? "" : " ";
                    if (strcmp(ctype, "int64_t") == 0)
                        cg_line(cg, "printf(\"%s%%\"PRId64, (int64_t)(%s));", sep, av);
                    else if (strcmp(ctype, "double") == 0)
                        cg_line(cg, "printf(\"%s%%.10g\", %s);", sep, av);
                    else if (strcmp(ctype, "const char*") == 0)
                        cg_line(cg, "printf(\"%s%%s\", %s);", sep, av);
                    else if (strcmp(ctype, "int") == 0)
                        cg_line(cg, "printf(\"%s%%d\", %s);", sep, av);
                    else if (strcmp(ctype, "SpList*") == 0)
                        cg_line(cg, "{ char* _r = sp_list_repr(%s); printf(\"%s%%s\", _r); free(_r); }", av, sep);
                    else if (strcmp(ctype, "SpMap*") == 0)
                        cg_line(cg, "{ char* _r = sp_map_repr(%s); printf(\"%s%%s\", _r); free(_r); }", av, sep);
                    else
                        cg_line(cg, "{ printf(\"%s\"); spect_print(%s); }", sep, av);
                    free(av);
                }
                cg_line(cg, "printf(\"\\n\");");
                return strdup("0 /* print */");
            }

            if (strcmp(name, "len") == 0 && argc > 0) {
                ASTNode* arg = node->as.call.args.items[0];
                char* av = cg_gen_expr(cg, arg);
                const char* at = infer_type(arg);
                if (strcmp(at, "const char*") == 0)
                    snprintf(tmp, sizeof(tmp), "((int64_t)strlen(%s))", av);
                else if (strcmp(at, "SpList*") == 0)
                    snprintf(tmp, sizeof(tmp), "((int64_t)sp_list_len(%s))", av);
                else if (strcmp(at, "SpMap*") == 0)
                    snprintf(tmp, sizeof(tmp), "((int64_t)sp_map_len(%s))", av);
                else
                    snprintf(tmp, sizeof(tmp), "((int64_t)(%s)->length)", av);
                free(av);
                return strdup(tmp);
            }

            if (strcmp(name, "tostr") == 0 && argc > 0) {
                /* Polymorphic tostr: dispatch on inferred type. */
                ASTNode* a = node->as.call.args.items[0];
                char* av = cg_gen_expr(cg, a);
                const char* at = infer_type(a);
                if (strcmp(at, "const char*") == 0) {
                    /* Already a string — pass through. */
                    snprintf(tmp, sizeof(tmp), "(%s)", av);
                } else if (strcmp(at, "int64_t") == 0) {
                    snprintf(tmp, sizeof(tmp), "sp_int_to_str(%s)", av);
                } else if (strcmp(at, "double") == 0) {
                    snprintf(tmp, sizeof(tmp), "sp_dbl_to_str(%s)", av);
                } else if (strcmp(at, "int") == 0) {
                    /* bool — render as true/false */
                    snprintf(tmp, sizeof(tmp), "sp_tostr_bool(%s)", av);
                } else {
                    snprintf(tmp, sizeof(tmp), "sp_dbl_to_str((double)(%s))", av);
                }
                free(av);
                return strdup(tmp);
            }

            /* SPECTRA reserves `int`/`float`/`bool`/`str` as type keywords so
             * the canonical cast names are `toint`, `tofloat`, `tobool`, `tostr`.
             * `int(...)`, `float(...)`, `bool(...)`, `str(...)` are accepted as
             * aliases only when the parser allows them (rare in practice). */
            if ((strcmp(name, "toint") == 0 || strcmp(name, "int") == 0) &&
                argc > 0) {
                ASTNode* a = node->as.call.args.items[0];
                char* av = cg_gen_expr(cg, a);
                const char* at = infer_type(a);
                if (strcmp(at, "const char*") == 0)
                    snprintf(tmp, sizeof(tmp), "sp_cast_int(%s)", av);
                else
                    snprintf(tmp, sizeof(tmp), "(int64_t)(%s)", av);
                free(av); return strdup(tmp);
            }
            if ((strcmp(name, "tofloat") == 0 || strcmp(name, "float") == 0) &&
                argc > 0) {
                ASTNode* a = node->as.call.args.items[0];
                char* av = cg_gen_expr(cg, a);
                const char* at = infer_type(a);
                if (strcmp(at, "const char*") == 0)
                    snprintf(tmp, sizeof(tmp), "sp_cast_float(%s)", av);
                else
                    snprintf(tmp, sizeof(tmp), "(double)(%s)", av);
                free(av); return strdup(tmp);
            }
            if ((strcmp(name, "tobool") == 0 || strcmp(name, "bool") == 0) &&
                argc > 0) {
                ASTNode* a = node->as.call.args.items[0];
                char* av = cg_gen_expr(cg, a);
                const char* at = infer_type(a);
                if (strcmp(at, "const char*") == 0)
                    snprintf(tmp, sizeof(tmp), "sp_cast_bool_str(%s)", av);
                else
                    snprintf(tmp, sizeof(tmp), "((%s) ? 1 : 0)", av);
                free(av); return strdup(tmp);
            }
            if (strcmp(name, "str") == 0 && argc > 0) {
                /* `str(x)` aliases tostr() */
                ASTNode* a = node->as.call.args.items[0];
                char* av = cg_gen_expr(cg, a);
                const char* at = infer_type(a);
                if (strcmp(at, "const char*") == 0)
                    snprintf(tmp, sizeof(tmp), "(%s)", av);
                else if (strcmp(at, "int64_t") == 0)
                    snprintf(tmp, sizeof(tmp), "sp_int_to_str(%s)", av);
                else if (strcmp(at, "double") == 0)
                    snprintf(tmp, sizeof(tmp), "sp_dbl_to_str(%s)", av);
                else if (strcmp(at, "int") == 0)
                    snprintf(tmp, sizeof(tmp), "sp_tostr_bool(%s)", av);
                else
                    snprintf(tmp, sizeof(tmp), "sp_dbl_to_str((double)(%s))", av);
                free(av); return strdup(tmp);
            }
            if (strcmp(name, "sorted") == 0 && argc > 0) {
                char* av = cg_gen_expr(cg, node->as.call.args.items[0]);
                snprintf(tmp, sizeof(tmp), "sp_list_sorted(%s)", av);
                free(av); return strdup(tmp);
            }
            if (strcmp(name, "reversed") == 0 && argc > 0) {
                char* av = cg_gen_expr(cg, node->as.call.args.items[0]);
                snprintf(tmp, sizeof(tmp), "sp_list_reversed(%s)", av);
                free(av); return strdup(tmp);
            }
            if (strcmp(name, "enumerate") == 0 && argc > 0) {
                char* av = cg_gen_expr(cg, node->as.call.args.items[0]);
                snprintf(tmp, sizeof(tmp), "sp_list_enumerate(%s)", av);
                free(av); return strdup(tmp);
            }

            if (strcmp(name, "wave_from_dict") == 0 && argc >= 1) {
                char* av = cg_gen_expr(cg, node->as.call.args.items[0]);
                snprintf(tmp, sizeof(tmp), "sp_wave_from_dict(%s)", av);
                free(av); return strdup(tmp);
            }
            if (strcmp(name, "remember") == 0 && argc >= 2) {
                char* k = cg_gen_expr(cg, node->as.call.args.items[0]);
                ASTNode* va = node->as.call.args.items[1];
                char* v = cg_gen_expr(cg, va);
                const char* vt = infer_type(va);
                char vbuf[1024];
                if (strcmp(vt, "int64_t") == 0)
                    snprintf(vbuf, sizeof(vbuf), "sp_int_to_str(%s)", v);
                else if (strcmp(vt, "double") == 0)
                    snprintf(vbuf, sizeof(vbuf), "sp_dbl_to_str(%s)", v);
                else if (strcmp(vt, "int") == 0)
                    snprintf(vbuf, sizeof(vbuf), "sp_tostr_bool(%s)", v);
                else
                    snprintf(vbuf, sizeof(vbuf), "%s", v);
                snprintf(tmp, sizeof(tmp), "(sp_remember(%s, %s), (void*)0)", k, vbuf);
                free(k); free(v);
                return strdup(tmp);
            }
            if (strcmp(name, "recall") == 0 && argc >= 1) {
                char* k = cg_gen_expr(cg, node->as.call.args.items[0]);
                snprintf(tmp, sizeof(tmp), "sp_recall(%s)", k);
                free(k); return strdup(tmp);
            }

            /* typeof(x) — return SPECTRA type name as a string, dispatched
             * on the inferred C type so the same names map across engines. */
            if (strcmp(name, "typeof") == 0 && argc > 0) {
                ASTNode* a = node->as.call.args.items[0];
                const char* at = infer_type(a);
                const char* ty;
                if      (strcmp(at, "int64_t")    == 0) ty = "int";
                else if (strcmp(at, "double")     == 0) ty = "float";
                else if (strcmp(at, "const char*")== 0) ty = "string";
                else if (strcmp(at, "int")        == 0) ty = "bool";
                else if (strcmp(at, "SpList*")    == 0) ty = "list";
                else if (strcmp(at, "SpMap*")     == 0) ty = "dict";
                else if (strcmp(at, "Specton")    == 0) ty = "spect";
                else                                    ty = "unknown";
                /* Evaluate the arg for side effects but discard the value. */
                char* av = cg_gen_expr(cg, a);
                snprintf(tmp, sizeof(tmp), "((void)(%s), \"%s\")", av, ty);
                free(av);
                return strdup(tmp);
            }

            /* list(a, b, c) — function-call list constructor.  Same effect
             * as [a, b, c]; items coerced to strings via type-specific helpers. */
            if (strcmp(name, "list") == 0) {
                char av[32];
                cg_tempname(cg, "list", av, sizeof(av));
                cg_line(cg, "SpList* %s = sp_list_new();", av);
                for (int i = 0; i < argc; i++) {
                    ASTNode* e = node->as.call.args.items[i];
                    char* ev = cg_gen_expr(cg, e);
                    const char* et = infer_type(e);
                    if (strcmp(et, "int64_t") == 0)
                        cg_line(cg, "sp_list_append(%s, sp_int_to_str(%s));", av, ev);
                    else if (strcmp(et, "double") == 0)
                        cg_line(cg, "sp_list_append(%s, sp_dbl_to_str(%s));", av, ev);
                    else if (strcmp(et, "int") == 0)
                        cg_line(cg, "sp_list_append(%s, sp_tostr_bool(%s));", av, ev);
                    else
                        cg_line(cg, "sp_list_append(%s, %s);", av, ev);
                    free(ev);
                }
                return strdup(av);
            }
            if (strcmp(name, "dict") == 0 && argc == 0) {
                char av[32];
                cg_tempname(cg, "map", av, sizeof(av));
                cg_line(cg, "SpMap* %s = sp_map_new();", av);
                return strdup(av);
            }

            if (strcmp(name, "zeros") == 0) {
                if (argc >= 2) {
                    char* r = cg_gen_expr(cg, node->as.call.args.items[0]);
                    char* c = cg_gen_expr(cg, node->as.call.args.items[1]);
                    snprintf(tmp, sizeof(tmp), "smat_zeros(%s, %s)", r, c);
                    free(r); free(c);
                } else if (argc == 1) {
                    char* n = cg_gen_expr(cg, node->as.call.args.items[0]);
                    snprintf(tmp, sizeof(tmp), "sarray_zeros(%s)", n);
                    free(n);
                } else {
                    snprintf(tmp, sizeof(tmp), "sarray_zeros(0)");
                }
                return strdup(tmp);
            }
            if (strcmp(name, "ones") == 0) {
                if (argc == 1) {
                    char* n = cg_gen_expr(cg, node->as.call.args.items[0]);
                    snprintf(tmp, sizeof(tmp), "sarray_ones(%s)", n);
                    free(n);
                } else snprintf(tmp, sizeof(tmp), "sarray_ones(0)");
                return strdup(tmp);
            }
            if (strcmp(name, "range") == 0) {
                /* range() used as expr — return an int (stop value) */
                if (argc == 1) {
                    char* n = cg_gen_expr(cg, node->as.call.args.items[0]);
                    snprintf(tmp, sizeof(tmp), "(%s)", n); free(n);
                } else snprintf(tmp, sizeof(tmp), "0");
                return strdup(tmp);
            }
        }

        /* General call: name(args...) */
        char callee_s[128];
        if (callee->kind == ND_IDENT) {
            strncpy(callee_s, callee->as.ident.name, sizeof(callee_s) - 1);
        } else {
            char* cv = cg_gen_expr(cg, callee);
            strncpy(callee_s, cv, sizeof(callee_s) - 1);
            free(cv);
        }
        callee_s[sizeof(callee_s)-1] = '\0';

        /* Build arg list */
        char arg_buf[512] = {0};
        for (int i = 0; i < argc; i++) {
            char* av = cg_gen_expr(cg, node->as.call.args.items[i]);
            if (i > 0) strncat(arg_buf, ", ", sizeof(arg_buf) - strlen(arg_buf) - 1);
            strncat(arg_buf, av, sizeof(arg_buf) - strlen(arg_buf) - 1);
            free(av);
        }
        snprintf(tmp, sizeof(tmp), "%s(%s)", callee_s, arg_buf);
        return strdup(tmp);
    }

    case ND_METHOD_CALL: {
        /* Compile-time capability check for `<module>.<method>` patterns. */
        if (cg->has_requires &&
            node->as.method_call.obj->kind == ND_IDENT) {
            const char* ns = node->as.method_call.obj->as.ident.name;
            const char* m  = node->as.method_call.method;
            const char* cap = cg_lookup_method_cap(ns, m);
            if (cap && !cg_caps_allow(cg, cap)) {
                cg_error(cg, node->line,
                    "capability '%s' required for '%s.%s' but not in `requires` "
                    "[medic-pathology: capability_violation]", cap, ns, m);
                return strdup("0");
            }
        }

        /* ----- Module namespace dispatch ------------------------------
         * Handle <module>.<func>(args) for os / io / json / regex by
         * mapping to the sp_* runtime helpers emitted in the preamble.
         * Detected by the receiver being a plain identifier whose name
         * matches a known module.                                       */
        if (node->as.method_call.obj->kind == ND_IDENT) {
            const char* mod = node->as.method_call.obj->as.ident.name;
            const char* mth = node->as.method_call.method;
            int margc = node->as.method_call.args.count;

            /* Build argument list once */
            char args_buf[512] = {0};
            for (int i = 0; i < margc; i++) {
                char* av = cg_gen_expr(cg, node->as.method_call.args.items[i]);
                if (i > 0) strncat(args_buf, ", ",
                                   sizeof(args_buf) - strlen(args_buf) - 1);
                strncat(args_buf, av, sizeof(args_buf) - strlen(args_buf) - 1);
                free(av);
            }

            if (strcmp(mod, "os") == 0) {
                /* env / getenv — aliases */
                if (strcmp(mth, "env") == 0 || strcmp(mth, "getenv") == 0) {
                    snprintf(tmp, sizeof(tmp), "sp_os_getenv(%s)", args_buf);
                    return strdup(tmp);
                }
                if (strcmp(mth, "system") == 0) {
                    snprintf(tmp, sizeof(tmp), "sp_os_system(%s)", args_buf);
                    return strdup(tmp);
                }
                if (strcmp(mth, "getcwd") == 0) {
                    return strdup("sp_os_getcwd()");
                }
                if (strcmp(mth, "argv") == 0) {
                    return strdup("sp_os_argv()");
                }
                /* File helpers under os.* — alias to the io.* runtime helpers. */
                if (strcmp(mth, "read") == 0) {
                    snprintf(tmp, sizeof(tmp), "sp_io_read(%s)", args_buf);
                    return strdup(tmp);
                }
                if (strcmp(mth, "write") == 0) {
                    snprintf(tmp, sizeof(tmp), "sp_io_write(%s)", args_buf);
                    return strdup(tmp);
                }
                if (strcmp(mth, "exists") == 0) {
                    snprintf(tmp, sizeof(tmp), "sp_io_exists(%s)", args_buf);
                    return strdup(tmp);
                }
                if (strcmp(mth, "remove") == 0) {
                    snprintf(tmp, sizeof(tmp), "sp_os_remove(%s)", args_buf);
                    return strdup(tmp);
                }
                if (strcmp(mth, "exit") == 0) {
                    snprintf(tmp, sizeof(tmp), "(sp_os_exit((long long)(%s)), 0)", args_buf);
                    return strdup(tmp);
                }
            }
            if (strcmp(mod, "io") == 0) {
                if (strcmp(mth, "read_file") == 0 || strcmp(mth, "read") == 0) {
                    snprintf(tmp, sizeof(tmp), "sp_io_read(%s)", args_buf);
                    return strdup(tmp);
                }
                if (strcmp(mth, "write_file") == 0 || strcmp(mth, "write") == 0) {
                    snprintf(tmp, sizeof(tmp), "sp_io_write(%s)", args_buf);
                    return strdup(tmp);
                }
                if (strcmp(mth, "exists") == 0) {
                    snprintf(tmp, sizeof(tmp), "sp_io_exists(%s)", args_buf);
                    return strdup(tmp);
                }
                if (strcmp(mth, "lines") == 0) {
                    snprintf(tmp, sizeof(tmp), "sp_io_lines(%s)", args_buf);
                    return strdup(tmp);
                }
            }
            if (strcmp(mod, "json") == 0) {
                if (strcmp(mth, "stringify") == 0) {
                    snprintf(tmp, sizeof(tmp), "sp_json_stringify_map(%s)", args_buf);
                    return strdup(tmp);
                }
                if (strcmp(mth, "parse") == 0) {
                    snprintf(tmp, sizeof(tmp), "sp_json_parse(%s)", args_buf);
                    return strdup(tmp);
                }
            }
            if (strcmp(mod, "math") == 0) {
                /* math.X(...) → libc math.h equivalent (with double promotion) */
                if (strcmp(mth, "sin")   == 0 ||
                    strcmp(mth, "cos")   == 0 ||
                    strcmp(mth, "tan")   == 0 ||
                    strcmp(mth, "asin")  == 0 ||
                    strcmp(mth, "acos")  == 0 ||
                    strcmp(mth, "atan")  == 0 ||
                    strcmp(mth, "exp")   == 0 ||
                    strcmp(mth, "log")   == 0 ||
                    strcmp(mth, "log2")  == 0 ||
                    strcmp(mth, "log10") == 0 ||
                    strcmp(mth, "sqrt")  == 0 ||
                    strcmp(mth, "fabs")  == 0 ||
                    strcmp(mth, "floor") == 0 ||
                    strcmp(mth, "ceil")  == 0 ||
                    strcmp(mth, "round") == 0) {
                    snprintf(tmp, sizeof(tmp), "%s((double)(%s))", mth, args_buf);
                    return strdup(tmp);
                }
                if (strcmp(mth, "pow") == 0) {
                    snprintf(tmp, sizeof(tmp), "pow((double)(%s))", args_buf);
                    return strdup(tmp);
                }
                if (strcmp(mth, "min") == 0 && margc == 2) {
                    snprintf(tmp, sizeof(tmp), "fmin((double)(%s))", args_buf);
                    return strdup(tmp);
                }
                if (strcmp(mth, "max") == 0 && margc == 2) {
                    snprintf(tmp, sizeof(tmp), "fmax((double)(%s))", args_buf);
                    return strdup(tmp);
                }
                if (strcmp(mth, "pi") == 0)  return strdup("3.141592653589793");
                if (strcmp(mth, "e")  == 0)  return strdup("2.718281828459045");
            }
            if (strcmp(mod, "regex") == 0) {
                if (strcmp(mth, "match") == 0 && margc >= 2) {
                    snprintf(tmp, sizeof(tmp), "sp_regex_match(%s)", args_buf);
                    return strdup(tmp);
                }
                if (strcmp(mth, "find") == 0 && margc >= 2) {
                    snprintf(tmp, sizeof(tmp), "sp_regex_find(%s)", args_buf);
                    return strdup(tmp);
                }
                if (strcmp(mth, "find_all") == 0 && margc >= 2) {
                    snprintf(tmp, sizeof(tmp), "sp_regex_find_all(%s)", args_buf);
                    return strdup(tmp);
                }
                if (strcmp(mth, "groups") == 0 && margc >= 2) {
                    snprintf(tmp, sizeof(tmp), "sp_regex_groups(%s)", args_buf);
                    return strdup(tmp);
                }
            }
            /* Fall through to general method-call handling below */
        }

        char* obj = cg_gen_expr(cg, node->as.method_call.obj);
        const char* method = node->as.method_call.method;
        int argc = node->as.method_call.args.count;

        /* ---------- String methods (receiver type = const char*) ------ */
        const char* obj_type = infer_type(node->as.method_call.obj);
        if (strcmp(obj_type, "const char*") == 0) {
            if (strcmp(method, "upper") == 0) {
                snprintf(tmp, sizeof(tmp), "sp_str_upper(%s)", obj);
                free(obj); return strdup(tmp);
            }
            if (strcmp(method, "lower") == 0) {
                snprintf(tmp, sizeof(tmp), "sp_str_lower(%s)", obj);
                free(obj); return strdup(tmp);
            }
            if (strcmp(method, "strip") == 0) {
                snprintf(tmp, sizeof(tmp), "sp_str_strip(%s)", obj);
                free(obj); return strdup(tmp);
            }
            if (strcmp(method, "len") == 0) {
                snprintf(tmp, sizeof(tmp), "sp_str_len(%s)", obj);
                free(obj); return strdup(tmp);
            }
            if (strcmp(method, "startswith") == 0 && argc >= 1) {
                char* p = cg_gen_expr(cg, node->as.method_call.args.items[0]);
                snprintf(tmp, sizeof(tmp), "sp_str_startswith(%s, %s)", obj, p);
                free(obj); free(p); return strdup(tmp);
            }
            if (strcmp(method, "endswith") == 0 && argc >= 1) {
                char* p = cg_gen_expr(cg, node->as.method_call.args.items[0]);
                snprintf(tmp, sizeof(tmp), "sp_str_endswith(%s, %s)", obj, p);
                free(obj); free(p); return strdup(tmp);
            }
            if (strcmp(method, "contains") == 0 && argc >= 1) {
                char* p = cg_gen_expr(cg, node->as.method_call.args.items[0]);
                snprintf(tmp, sizeof(tmp), "sp_str_contains(%s, %s)", obj, p);
                free(obj); free(p); return strdup(tmp);
            }
            if (strcmp(method, "find") == 0 && argc >= 1) {
                char* p = cg_gen_expr(cg, node->as.method_call.args.items[0]);
                snprintf(tmp, sizeof(tmp), "sp_str_find(%s, %s)", obj, p);
                free(obj); free(p); return strdup(tmp);
            }
            if (strcmp(method, "replace") == 0 && argc >= 2) {
                char* n = cg_gen_expr(cg, node->as.method_call.args.items[0]);
                char* r = cg_gen_expr(cg, node->as.method_call.args.items[1]);
                snprintf(tmp, sizeof(tmp), "sp_str_replace(%s, %s, %s)", obj, n, r);
                free(obj); free(n); free(r); return strdup(tmp);
            }
            if (strcmp(method, "split") == 0 && argc >= 1) {
                char* s = cg_gen_expr(cg, node->as.method_call.args.items[0]);
                snprintf(tmp, sizeof(tmp), "sp_str_split(%s, %s)", obj, s);
                free(obj); free(s); return strdup(tmp);
            }
        }

        /* ---------- List (SpList*) methods ------------------------------ */
        if (strcmp(obj_type, "SpList*") == 0) {
            if (strcmp(method, "append") == 0 && argc >= 1) {
                ASTNode* a = node->as.method_call.args.items[0];
                char* av = cg_gen_expr(cg, a);
                const char* at = infer_type(a);
                char val_buf[1024];
                if (strcmp(at, "int64_t") == 0)
                    snprintf(val_buf, sizeof(val_buf), "sp_int_to_str(%s)", av);
                else if (strcmp(at, "double") == 0)
                    snprintf(val_buf, sizeof(val_buf), "sp_dbl_to_str(%s)", av);
                else if (strcmp(at, "int") == 0)
                    snprintf(val_buf, sizeof(val_buf), "sp_tostr_bool(%s)", av);
                else if (strcmp(at, "SpMap*") == 0)
                    snprintf(val_buf, sizeof(val_buf), "sp_json_stringify_map(%s)", av);
                else if (strcmp(at, "SpList*") == 0)
                    snprintf(val_buf, sizeof(val_buf), "sp_list_repr(%s)", av);
                else
                    snprintf(val_buf, sizeof(val_buf), "%s", av);
                snprintf(tmp, sizeof(tmp), "(sp_list_append(%s, %s), (void*)0)", obj, val_buf);
                free(obj); free(av); return strdup(tmp);
            }
            if (strcmp(method, "len") == 0) {
                snprintf(tmp, sizeof(tmp), "sp_list_len(%s)", obj);
                free(obj); return strdup(tmp);
            }
            if (strcmp(method, "pop") == 0) {
                if (argc >= 1) {
                    char* i = cg_gen_expr(cg, node->as.method_call.args.items[0]);
                    snprintf(tmp, sizeof(tmp), "sp_list_pop_at(%s, (int)(%s))", obj, i);
                    free(obj); free(i); return strdup(tmp);
                }
                snprintf(tmp, sizeof(tmp), "sp_list_pop(%s)", obj);
                free(obj); return strdup(tmp);
            }
            if (strcmp(method, "contains") == 0 && argc >= 1) {
                char* v = cg_gen_expr(cg, node->as.method_call.args.items[0]);
                snprintf(tmp, sizeof(tmp), "sp_list_contains(%s, %s)", obj, v);
                free(obj); free(v); return strdup(tmp);
            }
        }

        /* ---------- Map (SpMap*) iteration methods ---------------------- */
        if (strcmp(obj_type, "SpMap*") == 0) {
            if (strcmp(method, "keys") == 0) {
                snprintf(tmp, sizeof(tmp), "sp_map_keys(%s)", obj);
                free(obj); return strdup(tmp);
            }
            if (strcmp(method, "values") == 0) {
                snprintf(tmp, sizeof(tmp), "sp_map_values(%s)", obj);
                free(obj); return strdup(tmp);
            }
            if (strcmp(method, "len") == 0) {
                snprintf(tmp, sizeof(tmp), "sp_map_len(%s)", obj);
                free(obj); return strdup(tmp);
            }
        }

        /* List join / sum (after .append/.pop etc.) */
        if (strcmp(obj_type, "SpList*") == 0) {
            if (strcmp(method, "join") == 0 && argc >= 1) {
                char* s = cg_gen_expr(cg, node->as.method_call.args.items[0]);
                snprintf(tmp, sizeof(tmp), "sp_list_join(%s, %s)", obj, s);
                free(obj); free(s); return strdup(tmp);
            }
            if (strcmp(method, "sum") == 0) {
                snprintf(tmp, sizeof(tmp), "sp_list_sum_int(%s)", obj);
                free(obj); return strdup(tmp);
            }
        }

        /* String slice s.slice(a, b) and s.repeat(n) */
        if (strcmp(obj_type, "const char*") == 0) {
            if (strcmp(method, "slice") == 0 && argc >= 2) {
                char* a = cg_gen_expr(cg, node->as.method_call.args.items[0]);
                char* b = cg_gen_expr(cg, node->as.method_call.args.items[1]);
                snprintf(tmp, sizeof(tmp), "sp_str_slice(%s, (long long)(%s), (long long)(%s))",
                         obj, a, b);
                free(obj); free(a); free(b); return strdup(tmp);
            }
            if (strcmp(method, "repeat") == 0 && argc >= 1) {
                char* n = cg_gen_expr(cg, node->as.method_call.args.items[0]);
                snprintf(tmp, sizeof(tmp), "sp_str_repeat(%s, (long long)(%s))", obj, n);
                free(obj); free(n); return strdup(tmp);
            }
        }

        /* Map (SpMap*) methods */
        if (strcmp(method, "get") == 0 && argc >= 1) {
            ASTNode* ka = node->as.method_call.args.items[0];
            char* k = cg_gen_expr(cg, ka);
            const char* kt = infer_type(ka);
            char kbuf[1024];
            if (strcmp(kt, "int64_t") == 0)
                snprintf(kbuf, sizeof(kbuf), "sp_int_to_str(%s)", k);
            else if (strcmp(kt, "double") == 0)
                snprintf(kbuf, sizeof(kbuf), "sp_dbl_to_str(%s)", k);
            else
                snprintf(kbuf, sizeof(kbuf), "%s", k);
            /* When .get is invoked on a string (e.g. a value pulled out of
             * a list-of-dicts), re-parse the string as JSON first.  This
             * lets `list_of_dicts[i].get("k")` work despite the flat-string
             * SpList model.                                                  */
            if (strcmp(obj_type, "const char*") == 0) {
                snprintf(tmp, sizeof(tmp),
                         "sp_map_get(sp_json_parse(%s), %s)", obj, kbuf);
            } else {
                snprintf(tmp, sizeof(tmp), "sp_map_get(%s, %s)", obj, kbuf);
            }
            free(obj); free(k); return strdup(tmp);
        }
        if (strcmp(method, "set") == 0 && argc >= 2) {
            /* Coerce both key and value to const char* — the flat-string
             * SpMap model needs string keys.                              */
            ASTNode* ka = node->as.method_call.args.items[0];
            char* k = cg_gen_expr(cg, ka);
            const char* kt = infer_type(ka);
            char kbuf[1024];
            if (strcmp(kt, "int64_t") == 0)
                snprintf(kbuf, sizeof(kbuf), "sp_int_to_str(%s)", k);
            else if (strcmp(kt, "double") == 0)
                snprintf(kbuf, sizeof(kbuf), "sp_dbl_to_str(%s)", k);
            else
                snprintf(kbuf, sizeof(kbuf), "%s", k);

            ASTNode* va = node->as.method_call.args.items[1];
            char* v = cg_gen_expr(cg, va);
            const char* vt = infer_type(va);
            char vbuf[1024];
            if (strcmp(vt, "int64_t") == 0)
                snprintf(vbuf, sizeof(vbuf), "sp_int_to_str(%s)", v);
            else if (strcmp(vt, "double") == 0)
                snprintf(vbuf, sizeof(vbuf), "sp_dbl_to_str(%s)", v);
            else if (strcmp(vt, "int") == 0)
                snprintf(vbuf, sizeof(vbuf), "sp_tostr_bool(%s)", v);
            else if (strcmp(vt, "SpList*") == 0)
                snprintf(vbuf, sizeof(vbuf), "sp_list_repr(%s)", v);
            else if (strcmp(vt, "SpMap*") == 0)
                snprintf(vbuf, sizeof(vbuf), "sp_json_stringify_map(%s)", v);
            else
                snprintf(vbuf, sizeof(vbuf), "%s", v);
            snprintf(tmp, sizeof(tmp), "(sp_map_set(%s, %s, %s), (void*)0)", obj, kbuf, vbuf);
            free(obj); free(k); free(v); return strdup(tmp);
        }
        if (strcmp(method, "has") == 0 && argc >= 1) {
            char* k = cg_gen_expr(cg, node->as.method_call.args.items[0]);
            snprintf(tmp, sizeof(tmp), "sp_map_has(%s, %s)", obj, k);
            free(obj); free(k); return strdup(tmp);
        }

        /* Specton methods */
        if (strcmp(method, "collapse")  == 0) snprintf(tmp, sizeof(tmp), "spect_collapse(%s)", obj);
        else if (strcmp(method, "observe")   == 0) snprintf(tmp, sizeof(tmp), "spect_observe(%s)", obj);
        else if (strcmp(method, "peak")      == 0) snprintf(tmp, sizeof(tmp), "spect_peak(%s)", obj);
        else if (strcmp(method, "entropy")   == 0) snprintf(tmp, sizeof(tmp), "spect_entropy(%s)", obj);
        else if (strcmp(method, "normalize") == 0) snprintf(tmp, sizeof(tmp), "spect_normalize(%s)", obj);
        else if (strcmp(method, "invert")    == 0) snprintf(tmp, sizeof(tmp), "spect_invert(%s)", obj);
        else if (strcmp(method, "to_wave")   == 0) snprintf(tmp, sizeof(tmp), "spect_to_wave(%s)", obj);
        else if (strcmp(method, "to_fixed")  == 0) snprintf(tmp, sizeof(tmp), "spect_to_fixed(%s)", obj);
        else if (strcmp(method, "print_wave") == 0) snprintf(tmp, sizeof(tmp), "spect_print_wave(%s)", obj);
        else if (strcmp(method, "print")     == 0) snprintf(tmp, sizeof(tmp), "spect_print(%s)", obj);
        else if (strcmp(method, "shape")     == 0) snprintf(tmp, sizeof(tmp), "((int64_t)(%s)->length)", obj);
        else if (strcmp(method, "amplify")   == 0) {
            char* a = (argc > 0) ? cg_gen_expr(cg, node->as.method_call.args.items[0]) : strdup("1.0f");
            snprintf(tmp, sizeof(tmp), "spect_amplify(%s, %s)", obj, a); free(a);
        }
        else if (strcmp(method, "attenuate") == 0) {
            char* a = (argc > 0) ? cg_gen_expr(cg, node->as.method_call.args.items[0]) : strdup("1.0f");
            snprintf(tmp, sizeof(tmp), "spect_attenuate(%s, %s)", obj, a); free(a);
        }
        else if (strcmp(method, "weight_at") == 0) {
            char* a = (argc > 0) ? cg_gen_expr(cg, node->as.method_call.args.items[0]) : strdup("0");
            snprintf(tmp, sizeof(tmp), "spect_weight_at(%s, (uint8_t)(%s))", obj, a); free(a);
        }
        else if (strcmp(method, "interfere") == 0) {
            char* a = (argc > 0) ? cg_gen_expr(cg, node->as.method_call.args.items[0]) : strdup("0");
            snprintf(tmp, sizeof(tmp), "spect_interfere(%s, %s)", obj, a); free(a);
        }
        else if (strcmp(method, "resonate") == 0) {
            char* a = (argc > 0) ? cg_gen_expr(cg, node->as.method_call.args.items[0]) : strdup("0");
            snprintf(tmp, sizeof(tmp), "spect_resonate(%s, %s)", obj, a); free(a);
        }
        else if (strcmp(method, "dot") == 0) {
            char* a = (argc > 0) ? cg_gen_expr(cg, node->as.method_call.args.items[0]) : strdup("NULL");
            snprintf(tmp, sizeof(tmp), "sarray_dot(%s, %s)", obj, a); free(a);
        }
        else {
            /* Generic method call: method(obj, args...) */
            char arg_buf[512] = {0};
            for (int i = 0; i < argc; i++) {
                char* av = cg_gen_expr(cg, node->as.method_call.args.items[i]);
                strncat(arg_buf, ", ", sizeof(arg_buf) - strlen(arg_buf) - 1);
                strncat(arg_buf, av, sizeof(arg_buf) - strlen(arg_buf) - 1);
                free(av);
            }
            snprintf(tmp, sizeof(tmp), "%s(%s%s)", method, obj, arg_buf);
        }
        free(obj);
        return strdup(tmp);
    }

    case ND_ATTRIBUTE: {
        char* obj = cg_gen_expr(cg, node->as.attribute.obj);
        snprintf(tmp, sizeof(tmp), "%s.%s", obj, node->as.attribute.attr);
        free(obj);
        return strdup(tmp);
    }

    case ND_INDEX: {
        ASTNode* o = node->as.index_expr.obj;
        char* obj = cg_gen_expr(cg, o);
        char* idx = cg_gen_expr(cg, node->as.index_expr.index);
        const char* ot = infer_type(o);
        if (strcmp(ot, "SpList*") == 0)
            snprintf(tmp, sizeof(tmp), "sp_list_get(%s, (int)(%s))", obj, idx);
        else if (strcmp(ot, "SpMap*") == 0)
            snprintf(tmp, sizeof(tmp), "sp_map_get(%s, %s)", obj, idx);
        else if (strcmp(ot, "const char*") == 0)
            snprintf(tmp, sizeof(tmp), "sp_str_char_at(%s, (int)(%s))", obj, idx);
        else
            snprintf(tmp, sizeof(tmp), "sarray_get(%s, (size_t)(%s))", obj, idx);
        free(obj); free(idx);
        return strdup(tmp);
    }

    case ND_RANGE_EXPR: {
        /* Used inside for-loops; if seen as a standalone expr, return stop */
        char* stop = cg_gen_expr(cg, node->as.range_expr.stop);
        strncpy(tmp, stop, sizeof(tmp) - 1);
        free(stop);
        return strdup(tmp);
    }

    case ND_ALLOC: {
        const char* ctype = type_to_c(&node->as.alloc.type_annot);
        snprintf(tmp, sizeof(tmp), "(%s)malloc(sizeof(*(%s*)0))", ctype, ctype);
        return strdup(tmp);
    }

    case ND_C_INLINE:
        /* Shouldn't appear as an expression — return the code as a comment */
        return strdup("0 /* c_inline */");

    case ND_FSTR_LIT: {
        /* f"a{x}b{y}c" → chain of sp_concat calls.
         * Each sp_concat allocates a new string, so we free the previous
         * accumulator before re-pointing it, to avoid a per-fstring leak. */
        int np = node->as.fstr_lit.part_count;
        int ne = node->as.fstr_lit.expr_count;
        char acc[32], prev[32];
        cg_tempname(cg, "fs", acc, sizeof(acc));
        cg_tempname(cg, "fp", prev, sizeof(prev));
        cg_line(cg, "char* %s = strdup(\"\");", acc);
        cg_line(cg, "char* %s = NULL;", prev);
        for (int i = 0; i < np; i++) {
            const char* part = node->as.fstr_lit.parts[i];
            if (part && *part) {
                char* eb = escape_str(part);
                cg_line(cg, "%s = %s; %s = sp_concat(%s, %s); free(%s);",
                        prev, acc, acc, prev, eb, prev);
                free(eb);
            }
            if (i < ne) {
                ASTNode* e = node->as.fstr_lit.exprs[i];
                char* ev = cg_gen_expr(cg, e);
                const char* et = infer_type(e);
                char rhs[1024];
                if (strcmp(et, "int64_t") == 0)
                    snprintf(rhs, sizeof(rhs), "sp_int_to_str(%s)", ev);
                else if (strcmp(et, "double") == 0)
                    snprintf(rhs, sizeof(rhs), "sp_dbl_to_str(%s)", ev);
                else if (strcmp(et, "const char*") == 0)
                    snprintf(rhs, sizeof(rhs), "strdup(%s ? %s : \"\")", ev, ev);
                else
                    snprintf(rhs, sizeof(rhs), "sp_dbl_to_str((double)(%s))", ev);
                cg_line(cg, "%s = %s; { char* _t = %s; %s = sp_concat(%s, _t); free(%s); free(_t); }",
                        prev, acc, rhs, acc, prev, prev);
                free(ev);
            }
        }
        return strdup(acc);
    }

    default:
        return strdup("0 /* unsupported expr */");
    }
}

/* =========================================================================
 * Statement generator
 * ======================================================================= */

/* B.15: emit a #line directive if we have a source filename and the node
 * has a valid line number. */
static void cg_emit_line_directive(CodeGen* cg, int line) {
    if (cg->source_filename[0] && line > 0) {
        /* Normalise Windows backslashes to forward slashes so the path
         * is valid in C string literals and works on all platforms.    */
        char normalised[512];
        int ni = 0;
        for (int si = 0; cg->source_filename[si] && ni < 510; si++) {
            normalised[ni++] = (cg->source_filename[si] == '\\') ? '/' : cg->source_filename[si];
        }
        normalised[ni] = '\0';
        char tmp[640];
        snprintf(tmp, sizeof(tmp), "#line %d \"%s\"", line, normalised);
        cg_rawline(cg, "%s", tmp);
    }
}

static void cg_gen_block(CodeGen* cg, NodeList* stmts) {
    for (int i = 0; i < stmts->count; i++)
        cg_gen_stmt(cg, stmts->items[i]);
}

/* Find a top-level ND_STRUCT_DEF by name (for inheritance resolution). */
static ASTNode* cg_find_struct(CodeGen* cg, const char* name) {
    if (!cg || !cg->program || !name || !name[0]) return NULL;
    NodeList* stmts = &cg->program->as.program.stmts;
    for (int i = 0; i < stmts->count; i++) {
        ASTNode* s = stmts->items[i];
        if (s && s->kind == ND_STRUCT_DEF &&
            strcmp(s->as.struct_def.name, name) == 0)
            return s;
    }
    return NULL;
}

/* Build the inheritance chain base-most-first into `chain` (cap CG_MAX_INHERIT).
 * chain[0] is the most distant ancestor; chain[n-1] is `sdef` itself.
 * Returns the chain length. Cyclic / over-deep chains are truncated safely. */
#define CG_MAX_INHERIT 10000
static int cg_struct_chain(CodeGen* cg, ASTNode* sdef, ASTNode** chain) {
    ASTNode* stack[CG_MAX_INHERIT];
    int n = 0;
    ASTNode* cur = sdef;
    while (cur && n < CG_MAX_INHERIT) {
        /* guard against cycles: stop if we've already seen this node */
        int seen = 0;
        for (int i = 0; i < n; i++) if (stack[i] == cur) { seen = 1; break; }
        if (seen) break;
        stack[n++] = cur;
        const char* pn = cur->as.struct_def.parent_name;
        cur = (pn && pn[0]) ? cg_find_struct(cg, pn) : NULL;
    }
    /* reverse stack → chain (base-most first) */
    for (int i = 0; i < n; i++) chain[i] = stack[n - 1 - i];
    return n;
}

static void cg_gen_stmt(CodeGen* cg, ASTNode* node) {
    if (!node || cg->had_error) return;
    cg_emit_line_directive(cg, node->line);

    switch (node->kind) {

    /* ------------------------------------------------------------------ */
    case ND_EXPR_STMT: {
        ASTNode* expr = node->as.expr_stmt.expr;
        /* Special-case print(): gen_expr handles it with side effects */
        if (expr->kind == ND_CALL &&
            expr->as.call.callee->kind == ND_IDENT &&
            strcmp(expr->as.call.callee->as.ident.name, "print") == 0) {
            char* rv = cg_gen_expr(cg, expr);
            free(rv);
        } else {
            char* rv = cg_gen_expr(cg, expr);
            cg_line(cg, "%s;", rv);
            free(rv);
        }
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_ASSIGN: {
        ASTNode* target = node->as.assign.target;
        char* val = cg_gen_expr(cg, node->as.assign.value);

        if (target->kind == ND_IDENT) {
            const char* name = target->as.ident.name;
            if (cg->in_func && !decl_has(&cg->decls, name)) {
                /* First assignment → declaration */
                const char* ctype = (node->as.assign.has_type)
                    ? type_to_c(&node->as.assign.type_annot)
                    : infer_type(node->as.assign.value);
                decl_add_typed(&cg->decls, name, ctype);
                cg_line(cg, "%s %s = %s;", ctype, name, val);
            } else if (!cg->in_func) {
                /* Global scope: static declaration */
                const char* ctype = (node->as.assign.has_type)
                    ? type_to_c(&node->as.assign.type_annot)
                    : infer_type(node->as.assign.value);
                if (!decl_has(&cg->decls, name)) {
                    decl_add_typed(&cg->decls, name, ctype);
                    cg_line(cg, "static %s %s = %s;", ctype, name, val);
                } else {
                    cg_line(cg, "%s = %s;", name, val);
                }
            } else {
                cg_line(cg, "%s = %s;", name, val);
            }
        } else {
            /* Compound target (index, attribute) — dispatch on container type. */
            if (target->kind == ND_INDEX) {
                ASTNode* obj_node = target->as.index_expr.obj;
                const char* ot = infer_type(obj_node);
                char* obj = cg_gen_expr(cg, obj_node);
                char* idx = cg_gen_expr(cg, target->as.index_expr.index);
                if (strcmp(ot, "SpList*") == 0 || strcmp(ot, "SpMap*") == 0) {
                    /* Coerce both key (for maps) and value. */
                    const char* vt = infer_type(node->as.assign.value);
                    char vbuf[1024];
                    if (strcmp(vt, "int64_t") == 0)
                        snprintf(vbuf, sizeof(vbuf), "sp_int_to_str(%s)", val);
                    else if (strcmp(vt, "double") == 0)
                        snprintf(vbuf, sizeof(vbuf), "sp_dbl_to_str(%s)", val);
                    else if (strcmp(vt, "int") == 0)
                        snprintf(vbuf, sizeof(vbuf), "sp_tostr_bool(%s)", val);
                    else if (strcmp(vt, "SpMap*") == 0)
                        snprintf(vbuf, sizeof(vbuf), "sp_json_stringify_map(%s)", val);
                    else if (strcmp(vt, "SpList*") == 0)
                        snprintf(vbuf, sizeof(vbuf), "sp_list_repr(%s)", val);
                    else
                        snprintf(vbuf, sizeof(vbuf), "%s", val);
                    if (strcmp(ot, "SpList*") == 0) {
                        cg_line(cg, "sp_list_set(%s, (int)(%s), %s);", obj, idx, vbuf);
                    } else {
                        /* Map key — also coerce numeric to string */
                        const char* kt = infer_type(target->as.index_expr.index);
                        char kbuf[1024];
                        if (strcmp(kt, "int64_t") == 0)
                            snprintf(kbuf, sizeof(kbuf), "sp_int_to_str(%s)", idx);
                        else if (strcmp(kt, "double") == 0)
                            snprintf(kbuf, sizeof(kbuf), "sp_dbl_to_str(%s)", idx);
                        else
                            snprintf(kbuf, sizeof(kbuf), "%s", idx);
                        cg_line(cg, "sp_map_set(%s, %s, %s);", obj, kbuf, vbuf);
                    }
                } else {
                    cg_line(cg, "sarray_set(%s, (size_t)(%s), %s);", obj, idx, val);
                }
                free(obj); free(idx);
            } else {
                char* tgt = cg_gen_expr(cg, target);
                cg_line(cg, "%s = %s;", tgt, val);
                free(tgt);
            }
        }
        free(val);
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_AUG_ASSIGN: {
        char* tgt = cg_gen_expr(cg, node->as.aug_assign.target);
        char* val = cg_gen_expr(cg, node->as.aug_assign.value);
        cg_line(cg, "%s %s %s;", tgt, node->as.aug_assign.op, val);
        free(tgt); free(val);
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_RETURN: {
        if (node->as.ret.value) {
            char* v = cg_gen_expr(cg, node->as.ret.value);
            cg_line(cg, "return %s;", v);
            free(v);
        } else {
            cg_line(cg, "return;");
        }
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_IF: {
        char* cond = cg_gen_expr(cg, node->as.if_stmt.cond);
        cg_line(cg, "if (%s) {", cond);
        free(cond);
        cg->indent++;
        cg_gen_block(cg, &node->as.if_stmt.then_body);
        cg->indent--;
        /* elif chains */
        for (int e = 0; e < node->as.if_stmt.elif_count; e++) {
            char* ec = cg_gen_expr(cg, node->as.if_stmt.elif_conds[e]);
            cg_line(cg, "} else if (%s) {", ec);
            free(ec);
            cg->indent++;
            cg_gen_block(cg, &node->as.if_stmt.elif_bodies[e]);
            cg->indent--;
        }
        if (node->as.if_stmt.has_else) {
            cg_line(cg, "} else {");
            cg->indent++;
            cg_gen_block(cg, &node->as.if_stmt.else_body);
            cg->indent--;
        }
        cg_line(cg, "}");
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_WHILE: {
        char* cond = cg_gen_expr(cg, node->as.while_stmt.cond);
        cg_line(cg, "while (%s) {", cond);
        free(cond);
        cg->indent++;
        cg_gen_block(cg, &node->as.while_stmt.body);
        cg->indent--;
        cg_line(cg, "}");
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_FOR: {
        ASTNode* it = node->as.for_stmt.iterable;
        const char* var = node->as.for_stmt.target;

        /* range(n), range(a,b), range(a,b,step) */
        int handled = 0;
        if (it->kind == ND_CALL &&
            it->as.call.callee->kind == ND_IDENT &&
            strcmp(it->as.call.callee->as.ident.name, "range") == 0) {
            int nargs = it->as.call.args.count;
            if (nargs == 1) {
                char* n = cg_gen_expr(cg, it->as.call.args.items[0]);
                cg_line(cg, "for (int64_t %s = 0; %s < %s; %s++) {", var, var, n, var);
                free(n); handled = 1;
            } else if (nargs == 2) {
                char* a = cg_gen_expr(cg, it->as.call.args.items[0]);
                char* b = cg_gen_expr(cg, it->as.call.args.items[1]);
                cg_line(cg, "for (int64_t %s = %s; %s < %s; %s++) {", var, a, var, b, var);
                free(a); free(b); handled = 1;
            } else if (nargs >= 3) {
                char* a = cg_gen_expr(cg, it->as.call.args.items[0]);
                char* b = cg_gen_expr(cg, it->as.call.args.items[1]);
                char* s = cg_gen_expr(cg, it->as.call.args.items[2]);
                cg_line(cg, "for (int64_t %s = %s; %s < %s; %s += %s) {", var, a, var, b, var, s);
                free(a); free(b); free(s); handled = 1;
            }
        }
        if (it->kind == ND_RANGE_EXPR) {
            char* start = it->as.range_expr.start
                        ? cg_gen_expr(cg, it->as.range_expr.start) : strdup("0");
            char* stop  = cg_gen_expr(cg, it->as.range_expr.stop);
            cg_line(cg, "for (int64_t %s = %s; %s < %s; %s++) {", var, start, var, stop, var);
            free(start); free(stop); handled = 1;
        }
        if (!handled) {
            /* Iterate based on inferred type of the iterable */
            const char* it_type = infer_type(it);
            char* arr = cg_gen_expr(cg, it);
            char iv[32]; cg_tempname(cg, "i", iv, sizeof(iv));
            if (strcmp(it_type, "SpList*") == 0) {
                cg_line(cg, "for (int %s = 0; %s < sp_list_len(%s); %s++) {",
                        iv, iv, arr, iv);
                cg->indent++;
                cg_line(cg, "const char* %s = sp_list_get(%s, %s);", var, arr, iv);
                cg->indent--;
                /* Pre-declare loop var type */
                if (cg->in_func && !decl_has(&cg->decls, var))
                    decl_add_typed(&cg->decls, var, "const char*");
            } else if (strcmp(it_type, "const char*") == 0) {
                cg_line(cg, "for (int %s = 0; %s < (int)strlen(%s); %s++) {",
                        iv, iv, arr, iv);
                cg->indent++;
                cg_line(cg, "char %s[2] = { (%s)[%s], 0 };", var, arr, iv);
                cg->indent--;
            } else {
                cg_line(cg, "for (size_t %s = 0; %s < (%s)->length; %s++) {",
                        iv, iv, arr, iv);
                cg->indent++;
                cg_line(cg, "Specton %s = sarray_get(%s, %s);", var, arr, iv);
                cg->indent--;
            }
            free(arr);
            /* Fallthrough to body emit below */
        }
        cg->indent++;
        /* Declare loop variable in decl set so it's not re-declared inside */
        if (cg->in_func && !decl_has(&cg->decls, var))
            decl_add(&cg->decls, var);
        cg_gen_block(cg, &node->as.for_stmt.body);
        cg->indent--;
        cg_line(cg, "}");
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_WAVE_FOR: {
        char* subj = cg_gen_expr(cg, node->as.wave_for.subject);
        const char* sv = node->as.wave_for.state_var;
        const char* wv = node->as.wave_for.weight_var;
        char iv[32]; cg_tempname(cg, "s", iv, sizeof(iv));
        cg_line(cg, "for (int %s = 0; %s < 10; %s++) {", iv, iv, iv);
        cg->indent++;
        cg_line(cg, "int %s = %s;", sv, iv);
        cg_line(cg, "float %s = spect_weight_at(%s, (uint8_t)%s);", wv, subj, iv);
        cg_line(cg, "if (%s > 0.0f) {", wv);
        cg->indent++;
        cg_gen_block(cg, &node->as.wave_for.body);
        cg->indent--;
        cg_line(cg, "}");
        cg->indent--;
        cg_line(cg, "}");
        free(subj);
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_WAVE_IF: {
        char* subj = cg_gen_expr(cg, node->as.wave_if.subject);
        char pv[32]; cg_tempname(cg, "peak", pv, sizeof(pv));
        cg_line(cg, "{");
        cg->indent++;
        cg_line(cg, "uint8_t %s = spect_peak(%s);", pv, subj);
        free(subj);
        int first = 1;
        for (int a = 0; a < node->as.wave_if.at_count; a++) {
            int at_val = node->as.wave_if.at_vals[a];
            if (first) cg_line(cg, "if (%s == %d) {", pv, at_val);
            else       cg_line(cg, "else if (%s == %d) {", pv, at_val);
            cg->indent++;
            cg_gen_block(cg, &node->as.wave_if.at_bodies[a]);
            cg->indent--;
            cg_line(cg, "}");
            first = 0;
        }
        if (node->as.wave_if.has_else) {
            cg_line(cg, "else {");
            cg->indent++;
            cg_gen_block(cg, &node->as.wave_if.else_body);
            cg->indent--;
            cg_line(cg, "}");
        }
        cg->indent--;
        cg_line(cg, "}");
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_MATCH: {
        char* subj = cg_gen_expr(cg, node->as.match.subject);
        cg_line(cg, "{ /* match %s */", subj);
        cg->indent++;
        int first = 1;
        for (int ci = 0; ci < node->as.match.cases.count; ci++) {
            ASTNode* mc = node->as.match.cases.items[ci];
            const char* pat = mc->as.match_case.pattern;
            if (strcmp(pat, "_") == 0 || strcmp(pat, "else") == 0 || pat[0] == '\0') {
                cg_line(cg, "else {");
            } else if (strcmp(pat, "Fixed") == 0) {
                if (first) cg_line(cg, "if ((%s).mode == SPECT_FIXED) {", subj);
                else       cg_line(cg, "else if ((%s).mode == SPECT_FIXED) {", subj);
                /* Binding */
                if (mc->as.match_case.binding_count > 0) {
                    cg->indent++;
                    cg_line(cg, "uint8_t %s = (%s).data.fixed_val;",
                            mc->as.match_case.bindings[0], subj);
                    cg->indent--;
                }
            } else if (strcmp(pat, "Range") == 0) {
                if (first) cg_line(cg, "if ((%s).mode == SPECT_RANGE) {", subj);
                else       cg_line(cg, "else if ((%s).mode == SPECT_RANGE) {", subj);
            } else if (strcmp(pat, "Wave") == 0) {
                if (first) cg_line(cg, "if ((%s).mode == SPECT_WAVE) {", subj);
                else       cg_line(cg, "else if ((%s).mode == SPECT_WAVE) {", subj);
            } else if (pat[0] == '>' || pat[0] == '<') {
                /* Comparison pattern: >=N  >N  <=N  <N → emit as C comparison */
                const char* pp = pat;
                const char* cmp_op;
                const char* num_start;
                if (pp[0]=='>' && pp[1]=='=') { cmp_op=">="; num_start=pp+2; }
                else if (pp[0]=='>')          { cmp_op=">";  num_start=pp+1; }
                else if (pp[0]=='<' && pp[1]=='=') { cmp_op="<="; num_start=pp+2; }
                else                          { cmp_op="<";  num_start=pp+1; }
                if (first) cg_line(cg, "if ((double)(%s) %s %s) {", subj, cmp_op, num_start);
                else       cg_line(cg, "else if ((double)(%s) %s %s) {", subj, cmp_op, num_start);
            } else if (strstr(pat, "..")) {
                /* Range pattern: lo..hi → emit as C: lo <= subj && subj <= hi */
                const char* dotdot = strstr(pat, "..");
                int lo_len = (int)(dotdot - pat);
                char lo_buf[48];
                strncpy(lo_buf, pat, (size_t)lo_len); lo_buf[lo_len] = '\0';
                const char* hi_str = dotdot + 2;
                if (first) cg_line(cg, "if ((double)(%s) >= %s && (double)(%s) <= %s) {",
                                   subj, lo_buf, subj, hi_str);
                else       cg_line(cg, "else if ((double)(%s) >= %s && (double)(%s) <= %s) {",
                                   subj, lo_buf, subj, hi_str);
            } else {
                /* Literal pattern: equality comparison via tostr */
                char pv[128];
                snprintf(pv, sizeof(pv), "(%s) == (%s)", subj, pat);
                if (first) cg_line(cg, "if (%s) {", pv);
                else       cg_line(cg, "else if (%s) {", pv);
            }
            cg->indent++;
            cg_gen_block(cg, &mc->as.match_case.body);
            cg->indent--;
            cg_line(cg, "}");
            first = 0;
        }
        cg->indent--;
        cg_line(cg, "} /* end match */");
        free(subj);
        break;
    }

    /* ------------------------------------------------------------------ */
    /* try / except — setjmp/longjmp implementation.
     *
     * Emitted shape:
     *   { int _entry = sp_try_sp;
     *     if (setjmp(sp_try_stack[sp_try_sp++].jb) == 0) {
     *         <try body>
     *         sp_try_sp = _entry;            // normal completion: pop
     *     } else {
     *         sp_try_sp = _entry;            // exception path: pop
     *         const char* <exc_var> = sp_exc_msg;
     *         <except body>
     *     }
     *   }
     */
    case ND_TRY: {
        char entry_var[32];
        cg_tempname(cg, "exc_entry", entry_var, sizeof(entry_var));
        cg_line(cg, "{ int %s = sp_try_sp;", entry_var);
        cg->indent++;
        cg_line(cg, "if (setjmp(sp_try_stack[sp_try_sp++].jb) == 0) {");
        cg->indent++;
        cg_gen_block(cg, &node->as.try_stmt.try_body);
        cg_line(cg, "sp_try_sp = %s;", entry_var);
        cg->indent--;
        if (node->as.try_stmt.has_except) {
            cg_line(cg, "} else {");
            cg->indent++;
            cg_line(cg, "sp_try_sp = %s;", entry_var);
            if (node->as.try_stmt.exc_var[0]) {
                cg_line(cg, "const char* %s = sp_exc_msg;",
                        node->as.try_stmt.exc_var);
                /* Register the exception variable as known to be const char* */
                if (cg->in_func && !decl_has(&cg->decls,
                                              node->as.try_stmt.exc_var)) {
                    decl_add_typed(&cg->decls,
                                   node->as.try_stmt.exc_var, "const char*");
                }
            }
            cg_gen_block(cg, &node->as.try_stmt.handler);
            cg->indent--;
            cg_line(cg, "}");
        } else {
            cg_line(cg, "}");
        }
        cg->indent--;
        cg_line(cg, "}");
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_EXPECT_STMT: {
        char* v = cg_gen_expr(cg, node->as.expect_stmt.expr);
        cg_line(cg, "if (!(%s)) { fprintf(stderr, \"EXPECT FAILED (line %d)\\n\"); sp_tests_failed++; sp_top_expect_failed = 1; }",
                v, node->line);
        free(v);
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_TEST_BLOCK: {
        /* Wrap body in setjmp/longjmp so a `raise` inside the test counts as
         * FAIL instead of bypassing PASS/FAIL and propagating up to main.
         * Use a unique label per emission so multiple test blocks coexist. */
        char* desc_esc = escape_str(node->as.test_block.desc);
        char done_lbl[32];
        cg_tempname(cg, "test_done", done_lbl, sizeof(done_lbl));
        cg_line(cg, "printf(\"[TEST] %%s ... \", %s); fflush(stdout);", desc_esc);
        free(desc_esc);
        cg_line(cg, "sp_test_entry_fail = sp_tests_failed;");
        cg_line(cg, "{ int _entry_sp = sp_try_sp;");
        cg->indent++;
        cg_line(cg, "if (setjmp(sp_try_stack[sp_try_sp++].jb) == 0) {");
        cg->indent++;
        cg_gen_block(cg, &node->as.test_block.body);
        cg_line(cg, "sp_try_sp = _entry_sp;");
        cg->indent--;
        cg_line(cg, "} else {");
        cg->indent++;
        cg_line(cg, "sp_try_sp = _entry_sp;");
        cg_line(cg, "printf(\"FAIL (%%s)\\n\", sp_exc_msg);");
        cg_line(cg, "sp_tests_failed++;");
        cg_line(cg, "goto %s;", done_lbl);
        cg->indent--;
        cg_line(cg, "}");
        cg->indent--;
        cg_line(cg, "}");
        cg_line(cg, "if (sp_tests_failed > sp_test_entry_fail) printf(\"FAIL\\n\");");
        cg_line(cg, "else { printf(\"PASS\\n\"); sp_tests_passed++; }");
        cg_line(cg, "%s:;", done_lbl);
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_RAISE: {
        if (node->as.raise_stmt.expr) {
            char* msg = cg_gen_expr(cg, node->as.raise_stmt.expr);
            const char* mt = infer_type(node->as.raise_stmt.expr);
            if (strcmp(mt, "const char*") == 0)
                cg_line(cg, "sp_raise(%s);", msg);
            else
                cg_line(cg, "sp_raise(sp_dbl_to_str((double)(%s)));", msg);
            free(msg);
        } else {
            cg_line(cg, "sp_raise(\"exception\");");
        }
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_BREAK:    cg_line(cg, "break;");    break;
    case ND_CONTINUE: cg_line(cg, "continue;"); break;

    /* ------------------------------------------------------------------ */
    case ND_FREE: {
        char* tgt = cg_gen_expr(cg, node->as.free_stmt.target);
        cg_line(cg, "sarray_free((SpectArray*)%s); /* free */", tgt);
        free(tgt);
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_C_INLINE: {
        /* Raw C code: emit without indentation, split on newlines */
        const char* code = node->as.c_inline.code;
        cg_rawline(cg, "/* @c_inline */");
        /* Copy line-by-line */
        const char* p = code;
        while (*p) {
            const char* nl = strchr(p, '\n');
            int len = nl ? (int)(nl - p) : (int)strlen(p);
            char line[512];
            if (len >= (int)sizeof(line)) len = (int)sizeof(line) - 1;
            memcpy(line, p, (size_t)len); line[len] = '\0';
            cg_rawline(cg, "%s", line);
            if (!nl) break;
            p = nl + 1;
        }
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_IMPORT:
        cg_line(cg, "/* import %s */", node->as.import.module);
        break;

    /* ------------------------------------------------------------------ */
    case ND_FUNC_DEF: {
        ASTNode* fdef = node;
        const char* fname = fdef->as.func_def.name;
        const char* ret_c;
        if (fdef->as.func_def.ret_type.name[0] != '\0') {
            ret_c = type_to_c(&fdef->as.func_def.ret_type);
        } else {
            /* Consult the funcs table — Pass 1.5 may have inferred a more
             * specific return type from the body's return statements.     */
            int rfi = -1;
            for (int j = 0; j < cg->funcs.count; j++)
                if (strcmp(cg->funcs.names[j], fname) == 0) { rfi = j; break; }
            ret_c = (rfi >= 0 && cg->funcs.ret_types[rfi][0])
                  ? cg->funcs.ret_types[rfi] : "Specton";
        }

        /* Record the function in the OUTER decl set so callers can resolve
         * its return type via decl_lookup_type (in infer_type's ND_CALL).  */
        if (!decl_has(&cg->decls, fname))
            decl_add_typed(&cg->decls, fname, ret_c);

        /* Save and reset decl state so the body has its own param-only scope */
        CgDeclSet saved_decls = cg->decls;
        int saved_in_func = cg->in_func;
        memset(&cg->decls, 0, sizeof(cg->decls));
        cg->in_func = 1;

        /* Decorator comments */
        for (int di = 0; di < fdef->as.func_def.dec_count; di++)
            cg_line(cg, "/* @%s */", fdef->as.func_def.decorators[di]);

        /* Look up the function's slot in the persistent table so we can use
         * call-site-inferred parameter types for params without annotations. */
        int func_fi = -1;
        for (int fi = 0; fi < cg->funcs.count; fi++)
            if (strcmp(cg->funcs.names[fi], fname) == 0) { func_fi = fi; break; }

        /* Parameter list */
        char params[512] = {0};
        int np = fdef->as.func_def.params.count;
        for (int i = 0; i < np; i++) {
            ASTNode* p = fdef->as.func_def.params.items[i];
            const char* ptype;
            if (p->as.param.has_type) {
                ptype = type_to_c(&p->as.param.type_annot);
            } else if (func_fi >= 0 && i < cg->funcs.param_count[func_fi] &&
                       cg->funcs.param_types[func_fi][i][0] != '\0') {
                ptype = cg->funcs.param_types[func_fi][i];
            } else {
                ptype = "Specton";
            }
            char pb[128];
            if (strcmp(p->as.param.name, "self") == 0)
                snprintf(pb, sizeof(pb), "void* self");
            else
                snprintf(pb, sizeof(pb), "%s %s", ptype, p->as.param.name);
            if (i > 0) strncat(params, ", ", sizeof(params) - strlen(params) - 1);
            strncat(params, pb, sizeof(params) - strlen(params) - 1);
            /* Pre-declare params with their (possibly inferred) type so the
             * body can resolve them via decl_lookup_type / infer_type.        */
            decl_add_typed(&cg->decls, p->as.param.name, ptype);
        }
        if (params[0] == '\0') strncpy(params, "void", sizeof(params) - 1);

        cg_line(cg, "%s %s(%s) {", ret_c, fname, params);
        cg->indent++;
        cg_gen_block(cg, &fdef->as.func_def.body);
        cg->indent--;
        cg_line(cg, "}");
        cg_rawline(cg, "");

        /* If this is a SPECTRA main, emit the C main wrapper */
        if (strcmp(fname, "main") == 0) {
            cg->had_spectra_main = 1;
        }

        cg->decls   = saved_decls;
        cg->in_func = saved_in_func;
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_STRUCT_DEF: {
        ASTNode* sdef = node;

        /* Resolve single-inheritance chain so the C backend matches the
         * interpreter's flattened model: parent fields/methods are merged
         * into the child, and the child overrides by name. Without this the
         * transpiler silently dropped every inherited field. */
        ASTNode* chain[CG_MAX_INHERIT];
        int chain_n = cg_struct_chain(cg, sdef, chain);

        /* Merge fields base-most-first; a more-derived field with the same
         * name overrides the inherited type but keeps a single slot.        */
        ASTNode* fields[256]; int nfields = 0;
        for (int ci = 0; ci < chain_n; ci++) {
            ASTNode* cs = chain[ci];
            for (int i = 0; i < cs->as.struct_def.fields.count; i++) {
                ASTNode* f = cs->as.struct_def.fields.items[i];
                int found = -1;
                for (int j = 0; j < nfields; j++)
                    if (strcmp(fields[j]->as.field_def.name,
                               f->as.field_def.name) == 0) { found = j; break; }
                if (found >= 0) fields[found] = f;            /* override type */
                else if (nfields < 100000) fields[nfields++] = f;
            }
        }

        cg_rawline(cg, "typedef struct {");
        cg->indent++;
        for (int i = 0; i < nfields; i++) {
            ASTNode* f = fields[i];
            const char* ft = type_to_c(&f->as.field_def.type_annot);
            cg_line(cg, "%s %s;", ft, f->as.field_def.name);
        }
        cg->indent--;
        cg_line(cg, "} %s;", sdef->as.struct_def.name);
        cg_rawline(cg, "");

        /* Merge methods the same way: most-derived definition by name wins.
         * Inherited methods are re-emitted bound to the child type, so e.g.
         * Parent.greet() becomes Child_greet(Child* self, ...).             */
        ASTNode* methods[256]; int nmethods = 0;
        for (int ci = 0; ci < chain_n; ci++) {
            ASTNode* cs = chain[ci];
            for (int i = 0; i < cs->as.struct_def.methods.count; i++) {
                ASTNode* m = cs->as.struct_def.methods.items[i];
                int found = -1;
                for (int j = 0; j < nmethods; j++)
                    if (strcmp(methods[j]->as.func_def.name,
                               m->as.func_def.name) == 0) { found = j; break; }
                if (found >= 0) methods[found] = m;           /* override */
                else if (nmethods < 100000) methods[nmethods++] = m;
            }
        }

        /* Methods */
        for (int i = 0; i < nmethods; i++) {
            ASTNode* mdef = methods[i];
            CgDeclSet saved = cg->decls;
            int saved_if = cg->in_func;
            memset(&cg->decls, 0, sizeof(cg->decls));
            cg->in_func = 1;

            const char* ret_c = (mdef->as.func_def.ret_type.name[0] != '\0')
                              ? type_to_c(&mdef->as.func_def.ret_type)
                              : "Specton";
            char params[512];
            snprintf(params, sizeof(params), "%s* self", sdef->as.struct_def.name);
            decl_add(&cg->decls, "self");

            for (int pi = 0; pi < mdef->as.func_def.params.count; pi++) {
                ASTNode* p = mdef->as.func_def.params.items[pi];
                if (strcmp(p->as.param.name, "self") == 0) continue;
                const char* pt = p->as.param.has_type
                               ? type_to_c(&p->as.param.type_annot) : "Specton";
                char pb[128]; snprintf(pb, sizeof(pb), ", %s %s", pt, p->as.param.name);
                strncat(params, pb, sizeof(params) - strlen(params) - 1);
                decl_add(&cg->decls, p->as.param.name);
            }

            cg_line(cg, "%s %s_%s(%s) {",
                    ret_c, sdef->as.struct_def.name,
                    mdef->as.func_def.name, params);
            cg->indent++;
            cg_gen_block(cg, &mdef->as.func_def.body);
            cg->indent--;
            cg_line(cg, "}");
            cg_rawline(cg, "");
            cg->decls   = saved;
            cg->in_func = saved_if;
        }
        break;
    }

    /* ------------------------------------------------------------------ */
    case ND_WITH:
        /* with statement: emit body inside a block (context-manager calls
         * are interpreter-only; the C transpiler emits the body directly) */
        cg_line(cg, "{ /* with */");
        cg->indent++;
        cg_gen_block(cg, &node->as.with_stmt.body);
        cg->indent--;
        cg_line(cg, "}");
        break;

    /* ------------------------------------------------------------------ */
    default:
        /* Silently skip unknown statement kinds */
        break;
    }
}

/* =========================================================================
 * Preamble
 * ======================================================================= */

static void cg_gen_preamble(CodeGen* cg, ASTNode* program) {
    /* Scan for @parallel */
    int needs_pthread = 0;
    for (int i = 0; i < program->as.program.stmts.count; i++) {
        ASTNode* s = program->as.program.stmts.items[i];
        if (s->kind == ND_FUNC_DEF) {
            for (int di = 0; di < s->as.func_def.dec_count; di++)
                if (strcmp(s->as.func_def.decorators[di], "parallel") == 0)
                    needs_pthread = 1;
        }
    }

    cg_rawline(cg, "/* Generated by SPECTRA compiler */");
    cg_rawline(cg, "#include \"../runtime/specton.h\"");
    cg_rawline(cg, "#include \"../runtime/tensor.h\"");
    cg_rawline(cg, "#include \"../runtime/memory.h\"");
    cg_rawline(cg, "#include <stdio.h>");
    cg_rawline(cg, "#include <stdlib.h>");
    cg_rawline(cg, "#include <string.h>");
    cg_rawline(cg, "#include <math.h>");
    cg_rawline(cg, "#include <inttypes.h>");
    cg_rawline(cg, "#ifndef _WIN32");
    cg_rawline(cg, "#include <unistd.h>");
    cg_rawline(cg, "#else");
    cg_rawline(cg, "#include <direct.h>");
    cg_rawline(cg, "#define getcwd _getcwd");
    cg_rawline(cg, "#endif");
    if (needs_pthread) cg_rawline(cg, "#include <pthread.h>");
    cg_rawline(cg, "");

    /* ----- SPECTRA C runtime prelude (sp_* helpers) -----
     *
     * A tiny set of helpers that let generated C support the most-used
     * SPECTRA primitives — string concat, dict-literal maps, file I/O,
     * a handful of os.* / json.* calls.  Everything heap-allocated leaks
     * (no GC); for long-running programs link against the full SPECTRA
     * runtime instead.                                                   */
    cg_rawliteral(cg, "/* ===== SPECTRA C runtime prelude ===== */");
    cg_rawliteral(cg, "static char* sp_concat(const char* a, const char* b) {");
    cg_rawliteral(cg, "    if (!a) a = \"\"; if (!b) b = \"\";");
    cg_rawliteral(cg, "    size_t la = strlen(a), lb = strlen(b);");
    cg_rawliteral(cg, "    char* out = (char*)malloc(la + lb + 1);");
    cg_rawliteral(cg, "    if (!out) return (char*)\"\";");
    cg_rawliteral(cg, "    memcpy(out, a, la); memcpy(out + la, b, lb); out[la+lb] = 0;");
    cg_rawliteral(cg, "    return out;");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "static char* sp_int_to_str(long long n) {");
    cg_rawliteral(cg, "    char* b = (char*)malloc(32); snprintf(b, 32, \"%lld\", n); return b;");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "static char* sp_dbl_to_str(double d) {");
    cg_rawliteral(cg, "    char* b = (char*)malloc(64); snprintf(b, 64, \"%.10g\", d); return b;");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "");
    cg_rawliteral(cg, "/* Tiny map: string keys, value stored as string. */");
    cg_rawliteral(cg, "typedef struct { char* key; char* val; } SpEntry;");
    cg_rawliteral(cg, "typedef struct { SpEntry* items; int count; int cap; } SpMap;");
    cg_rawliteral(cg, "static SpMap* sp_map_new(void) {");
    cg_rawliteral(cg, "    SpMap* m = (SpMap*)calloc(1, sizeof(SpMap));");
    cg_rawliteral(cg, "    m->cap = 8; m->items = (SpEntry*)calloc(m->cap, sizeof(SpEntry));");
    cg_rawliteral(cg, "    return m;");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "static void sp_map_set(SpMap* m, const char* k, const char* v) {");
    cg_rawliteral(cg, "    for (int i = 0; i < m->count; i++) {");
    cg_rawliteral(cg, "        if (strcmp(m->items[i].key, k) == 0) {");
    cg_rawliteral(cg, "            free(m->items[i].val); m->items[i].val = strdup(v ? v : \"\"); return;");
    cg_rawliteral(cg, "        }");
    cg_rawliteral(cg, "    }");
    cg_rawliteral(cg, "    if (m->count >= m->cap) {");
    cg_rawliteral(cg, "        m->cap *= 2; m->items = (SpEntry*)realloc(m->items, m->cap * sizeof(SpEntry));");
    cg_rawliteral(cg, "    }");
    cg_rawliteral(cg, "    m->items[m->count].key = strdup(k);");
    cg_rawliteral(cg, "    m->items[m->count].val = strdup(v ? v : \"\");");
    cg_rawliteral(cg, "    m->count++;");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "static const char* sp_map_get(SpMap* m, const char* k) {");
    cg_rawliteral(cg, "    for (int i = 0; i < m->count; i++)");
    cg_rawliteral(cg, "        if (strcmp(m->items[i].key, k) == 0) return m->items[i].val;");
    cg_rawliteral(cg, "    return \"\";");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "static int sp_map_has(SpMap* m, const char* k) {");
    cg_rawliteral(cg, "    for (int i = 0; i < m->count; i++)");
    cg_rawliteral(cg, "        if (strcmp(m->items[i].key, k) == 0) return 1;");
    cg_rawliteral(cg, "    return 0;");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "static int sp_map_len(SpMap* m) { return m ? m->count : 0; }");
    cg_rawliteral(cg, "");
    cg_rawliteral(cg, "/* remember/recall: process-global key→value store backed by an SpMap. */");
    cg_rawliteral(cg, "static SpMap* sp_memory_store = NULL;");
    cg_rawliteral(cg, "static SpMap* sp_memory(void) {");
    cg_rawliteral(cg, "    if (!sp_memory_store) sp_memory_store = sp_map_new();");
    cg_rawliteral(cg, "    return sp_memory_store;");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "static void sp_remember(const char* k, const char* v) {");
    cg_rawliteral(cg, "    sp_map_set(sp_memory(), k, v);");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "static const char* sp_recall(const char* k) {");
    cg_rawliteral(cg, "    return sp_map_get(sp_memory(), k);");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "");
    cg_rawliteral(cg, "/* test-block / expect counters mirroring the VM's vmtest mode. */");
    cg_rawliteral(cg, "static int sp_tests_passed = 0;");
    cg_rawliteral(cg, "static int sp_tests_failed = 0;");
    cg_rawliteral(cg, "static int sp_test_entry_fail = 0;");
    cg_rawliteral(cg, "static int sp_top_expect_failed = 0;");
    cg_rawliteral(cg, "");
    cg_rawliteral(cg, "/* SpList: heterogeneous list, each item stored as char* (parse on demand). */");
    cg_rawliteral(cg, "typedef struct { char** items; int count; int cap; } SpList;");
    cg_rawliteral(cg, "static SpList* sp_list_new(void) {");
    cg_rawliteral(cg, "    SpList* l = (SpList*)calloc(1, sizeof(SpList));");
    cg_rawliteral(cg, "    l->cap = 8; l->items = (char**)calloc(l->cap, sizeof(char*));");
    cg_rawliteral(cg, "    return l;");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "static void sp_list_append(SpList* l, const char* v) {");
    cg_rawliteral(cg, "    if (l->count >= l->cap) {");
    cg_rawliteral(cg, "        l->cap *= 2; l->items = (char**)realloc(l->items, l->cap * sizeof(char*));");
    cg_rawliteral(cg, "    }");
    cg_rawliteral(cg, "    l->items[l->count++] = strdup(v ? v : \"\");");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "static const char* sp_list_get(SpList* l, int i) {");
    cg_rawliteral(cg, "    if (!l) return \"\";");
    cg_rawliteral(cg, "    if (i < 0) i += l->count;");
    cg_rawliteral(cg, "    if (i < 0 || i >= l->count) return \"\";");
    cg_rawliteral(cg, "    return l->items[i];");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "static void sp_list_set(SpList* l, int i, const char* v) {");
    cg_rawliteral(cg, "    if (!l) return;");
    cg_rawliteral(cg, "    if (i < 0) i += l->count;");
    cg_rawliteral(cg, "    if (i < 0 || i >= l->count) return;");
    cg_rawliteral(cg, "    free(l->items[i]); l->items[i] = strdup(v ? v : \"\");");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "static int sp_list_len(SpList* l) { return l ? l->count : 0; }");
    cg_rawliteral(cg, "static const char* sp_list_pop(SpList* l) {");
    cg_rawliteral(cg, "    if (!l || l->count == 0) return \"\";");
    cg_rawliteral(cg, "    return l->items[--l->count];");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "static const char* sp_list_pop_at(SpList* l, int i) {");
    cg_rawliteral(cg, "    if (!l || l->count == 0) return \"\";");
    cg_rawliteral(cg, "    if (i < 0) i += l->count;");
    cg_rawliteral(cg, "    if (i < 0 || i >= l->count) return \"\";");
    cg_rawliteral(cg, "    char* v = l->items[i];");
    cg_rawliteral(cg, "    for (int j = i; j + 1 < l->count; j++) l->items[j] = l->items[j+1];");
    cg_rawliteral(cg, "    l->count--;");
    cg_rawliteral(cg, "    return v;");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "static int sp_list_contains(SpList* l, const char* v) {");
    cg_rawliteral(cg, "    if (!l) return 0;");
    cg_rawliteral(cg, "    for (int i = 0; i < l->count; i++) if (strcmp(l->items[i], v) == 0) return 1;");
    cg_rawliteral(cg, "    return 0;");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "");
    cg_rawliteral(cg, "/* String helpers */");
    cg_rawliteral(cg, "static int sp_str_len(const char* s) { return s ? (int)strlen(s) : 0; }");
    cg_rawliteral(cg, "static char* sp_str_upper(const char* s) {");
    cg_rawliteral(cg, "    if (!s) return strdup(\"\");");
    cg_rawliteral(cg, "    char* o = strdup(s);");
    cg_rawliteral(cg, "    for (char* p = o; *p; p++) if (*p >= 'a' && *p <= 'z') *p -= 32;");
    cg_rawliteral(cg, "    return o;");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "static char* sp_str_lower(const char* s) {");
    cg_rawliteral(cg, "    if (!s) return strdup(\"\");");
    cg_rawliteral(cg, "    char* o = strdup(s);");
    cg_rawliteral(cg, "    for (char* p = o; *p; p++) if (*p >= 'A' && *p <= 'Z') *p += 32;");
    cg_rawliteral(cg, "    return o;");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "static char* sp_str_strip(const char* s) {");
    cg_rawliteral(cg, "    if (!s) return strdup(\"\");");
    cg_rawliteral(cg, "    while (*s == ' ' || *s == '\\t' || *s == '\\n' || *s == '\\r') s++;");
    cg_rawliteral(cg, "    const char* e = s + strlen(s);");
    cg_rawliteral(cg, "    while (e > s && (e[-1]==' '||e[-1]=='\\t'||e[-1]=='\\n'||e[-1]=='\\r')) e--;");
    cg_rawliteral(cg, "    size_t n = (size_t)(e - s);");
    cg_rawliteral(cg, "    char* o = (char*)malloc(n + 1);");
    cg_rawliteral(cg, "    memcpy(o, s, n); o[n] = 0; return o;");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "static int sp_str_startswith(const char* s, const char* p) {");
    cg_rawliteral(cg, "    if (!s || !p) return 0;");
    cg_rawliteral(cg, "    size_t ls = strlen(s), lp = strlen(p);");
    cg_rawliteral(cg, "    return lp <= ls && memcmp(s, p, lp) == 0;");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "static int sp_str_endswith(const char* s, const char* p) {");
    cg_rawliteral(cg, "    if (!s || !p) return 0;");
    cg_rawliteral(cg, "    size_t ls = strlen(s), lp = strlen(p);");
    cg_rawliteral(cg, "    return lp <= ls && memcmp(s + ls - lp, p, lp) == 0;");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "static int sp_str_contains(const char* s, const char* p) {");
    cg_rawliteral(cg, "    return (s && p && strstr(s, p)) ? 1 : 0;");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "static int sp_str_find(const char* s, const char* p) {");
    cg_rawliteral(cg, "    if (!s || !p) return -1;");
    cg_rawliteral(cg, "    const char* f = strstr(s, p);");
    cg_rawliteral(cg, "    return f ? (int)(f - s) : -1;");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "static char* sp_str_replace(const char* s, const char* needle, const char* repl) {");
    cg_rawliteral(cg, "    if (!s) return strdup(\"\");");
    cg_rawliteral(cg, "    if (!needle || !*needle) return strdup(s);");
    cg_rawliteral(cg, "    if (!repl) repl = \"\";");
    cg_rawliteral(cg, "    size_t nl = strlen(needle), rl = strlen(repl);");
    cg_rawliteral(cg, "    size_t cap = strlen(s) + 1, pos = 0;");
    cg_rawliteral(cg, "    char* out = (char*)malloc(cap);");
    cg_rawliteral(cg, "    const char* p = s;");
    cg_rawliteral(cg, "    while (*p) {");
    cg_rawliteral(cg, "        const char* m = strstr(p, needle);");
    cg_rawliteral(cg, "        if (!m) { size_t tail = strlen(p);");
    cg_rawliteral(cg, "                  if (pos + tail + 1 > cap) { cap = pos + tail + 1; out = (char*)realloc(out, cap); }");
    cg_rawliteral(cg, "                  memcpy(out + pos, p, tail); pos += tail; break; }");
    cg_rawliteral(cg, "        size_t pre = (size_t)(m - p);");
    cg_rawliteral(cg, "        if (pos + pre + rl + 1 > cap) { cap = (pos + pre + rl) * 2 + 1; out = (char*)realloc(out, cap); }");
    cg_rawliteral(cg, "        memcpy(out + pos, p, pre); pos += pre;");
    cg_rawliteral(cg, "        memcpy(out + pos, repl, rl); pos += rl;");
    cg_rawliteral(cg, "        p = m + nl;");
    cg_rawliteral(cg, "    }");
    cg_rawliteral(cg, "    out[pos] = 0; return out;");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "static SpList* sp_str_split(const char* s, const char* sep) {");
    cg_rawliteral(cg, "    SpList* l = sp_list_new();");
    cg_rawliteral(cg, "    if (!s) return l;");
    cg_rawliteral(cg, "    if (!sep || !*sep) { sp_list_append(l, s); return l; }");
    cg_rawliteral(cg, "    size_t sl = strlen(sep);");
    cg_rawliteral(cg, "    const char* p = s;");
    cg_rawliteral(cg, "    while (*p) {");
    cg_rawliteral(cg, "        const char* m = strstr(p, sep);");
    cg_rawliteral(cg, "        if (!m) { sp_list_append(l, p); break; }");
    cg_rawliteral(cg, "        size_t pre = (size_t)(m - p);");
    cg_rawliteral(cg, "        char* tmp = (char*)malloc(pre + 1);");
    cg_rawliteral(cg, "        memcpy(tmp, p, pre); tmp[pre] = 0;");
    cg_rawliteral(cg, "        sp_list_append(l, tmp); free(tmp);");
    cg_rawliteral(cg, "        p = m + sl;");
    cg_rawliteral(cg, "        if (!*p) { sp_list_append(l, \"\"); break; }");
    cg_rawliteral(cg, "    }");
    cg_rawliteral(cg, "    return l;");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "static char* sp_str_char_at(const char* s, int i) {");
    cg_rawliteral(cg, "    if (!s) return strdup(\"\");");
    cg_rawliteral(cg, "    int n = (int)strlen(s);");
    cg_rawliteral(cg, "    if (i < 0) i += n;");
    cg_rawliteral(cg, "    if (i < 0 || i >= n) return strdup(\"\");");
    cg_rawliteral(cg, "    char* o = (char*)malloc(2); o[0] = s[i]; o[1] = 0; return o;");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "");
    cg_rawliteral(cg, "/* Polymorphic len() — chooses based on a tag byte stuffed at the pointer */");
    cg_rawliteral(cg, "/* (kept simple: callers should use the typed sp_*_len helpers directly) */");
    cg_rawliteral(cg, "");
    cg_rawliteral(cg, "/* tostr helpers */");
    cg_rawliteral(cg, "static char* sp_tostr_bool(int b) { return strdup(b ? \"true\" : \"false\"); }");
    cg_rawliteral(cg, "static char* sp_list_repr(SpList* l) {");
    cg_rawliteral(cg, "    if (!l) return strdup(\"[]\");");
    cg_rawliteral(cg, "    size_t cap = 64, pos = 0; char* out = (char*)malloc(cap);");
    cg_rawliteral(cg, "    out[pos++] = '[';");
    cg_rawliteral(cg, "    for (int i = 0; i < l->count; i++) {");
    cg_rawliteral(cg, "        const char* s = l->items[i] ? l->items[i] : \"\";");
    cg_rawliteral(cg, "        size_t sl = strlen(s);");
    cg_rawliteral(cg, "        if (pos + sl + 3 >= cap) { cap = (pos + sl) * 2 + 8; out = (char*)realloc(out, cap); }");
    cg_rawliteral(cg, "        if (i > 0) { out[pos++] = ','; out[pos++] = ' '; }");
    cg_rawliteral(cg, "        memcpy(out + pos, s, sl); pos += sl;");
    cg_rawliteral(cg, "    }");
    cg_rawliteral(cg, "    out[pos++] = ']'; out[pos] = 0; return out;");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "static char* sp_map_repr(SpMap* m) {");
    cg_rawliteral(cg, "    if (!m) return strdup(\"{}\");");
    cg_rawliteral(cg, "    size_t cap = 64, pos = 0; char* out = (char*)malloc(cap);");
    cg_rawliteral(cg, "    out[pos++] = '{';");
    cg_rawliteral(cg, "    for (int i = 0; i < m->count; i++) {");
    cg_rawliteral(cg, "        const char* k = m->items[i].key ? m->items[i].key : \"\";");
    cg_rawliteral(cg, "        const char* v = m->items[i].val ? m->items[i].val : \"\";");
    cg_rawliteral(cg, "        size_t need = strlen(k) + strlen(v) + 8;");
    cg_rawliteral(cg, "        if (pos + need >= cap) { cap = (pos + need) * 2; out = (char*)realloc(out, cap); }");
    cg_rawliteral(cg, "        if (i > 0) { out[pos++] = ','; out[pos++] = ' '; }");
    cg_rawliteral(cg, "        pos += sprintf(out + pos, \"%s: %s\", k, v);");
    cg_rawliteral(cg, "    }");
    cg_rawliteral(cg, "    out[pos++] = '}'; out[pos] = 0; return out;");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "");
    cg_rawliteral(cg, "/* String repetition: \"ab\" * 3 → \"ababab\" */");
    cg_rawliteral(cg, "static char* sp_str_repeat(const char* s, long long n) {");
    cg_rawliteral(cg, "    if (!s || n <= 0) return strdup(\"\");");
    cg_rawliteral(cg, "    size_t sl = strlen(s);");
    cg_rawliteral(cg, "    char* out = (char*)malloc(sl * (size_t)n + 1);");
    cg_rawliteral(cg, "    if (!out) return strdup(\"\");");
    cg_rawliteral(cg, "    for (long long i = 0; i < n; i++) memcpy(out + i * sl, s, sl);");
    cg_rawliteral(cg, "    out[sl * (size_t)n] = 0;");
    cg_rawliteral(cg, "    return out;");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "");
    cg_rawliteral(cg, "/* String slice: s[a:b] with python-style negative indices and clamping. */");
    cg_rawliteral(cg, "static char* sp_str_slice(const char* s, long long a, long long b) {");
    cg_rawliteral(cg, "    if (!s) return strdup(\"\");");
    cg_rawliteral(cg, "    long long n = (long long)strlen(s);");
    cg_rawliteral(cg, "    if (a < 0) a += n; if (b < 0) b += n;");
    cg_rawliteral(cg, "    if (a < 0) a = 0; if (b > n) b = n; if (a > b) a = b;");
    cg_rawliteral(cg, "    long long len = b - a;");
    cg_rawliteral(cg, "    char* out = (char*)malloc((size_t)len + 1);");
    cg_rawliteral(cg, "    memcpy(out, s + a, (size_t)len); out[len] = 0;");
    cg_rawliteral(cg, "    return out;");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "");
    cg_rawliteral(cg, "/* Map iteration helpers: keys/values/items as SpList* */");
    cg_rawliteral(cg, "static SpList* sp_map_keys(SpMap* m) {");
    cg_rawliteral(cg, "    SpList* l = sp_list_new();");
    cg_rawliteral(cg, "    if (m) for (int i = 0; i < m->count; i++) sp_list_append(l, m->items[i].key);");
    cg_rawliteral(cg, "    return l;");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "static SpList* sp_map_values(SpMap* m) {");
    cg_rawliteral(cg, "    SpList* l = sp_list_new();");
    cg_rawliteral(cg, "    if (m) for (int i = 0; i < m->count; i++) sp_list_append(l, m->items[i].val);");
    cg_rawliteral(cg, "    return l;");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "");
    cg_rawliteral(cg, "/* List reductions */");
    cg_rawliteral(cg, "static long long sp_list_sum_int(SpList* l) {");
    cg_rawliteral(cg, "    long long s = 0; if (l) for (int i = 0; i < l->count; i++) s += atoll(l->items[i]);");
    cg_rawliteral(cg, "    return s;");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "static double sp_list_sum_dbl(SpList* l) {");
    cg_rawliteral(cg, "    double s = 0; if (l) for (int i = 0; i < l->count; i++) s += atof(l->items[i]);");
    cg_rawliteral(cg, "    return s;");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "static SpList* sp_list_sorted(SpList* l) {");
    cg_rawliteral(cg, "    SpList* out = sp_list_new();");
    cg_rawliteral(cg, "    if (!l) return out;");
    cg_rawliteral(cg, "    for (int i = 0; i < l->count; i++) sp_list_append(out, l->items[i]);");
    cg_rawliteral(cg, "    /* Numeric-aware bubble sort: if all items parse as numbers, sort numerically;");
    cg_rawliteral(cg, "       otherwise sort lexicographically.                                          */");
    cg_rawliteral(cg, "    int all_num = 1;");
    cg_rawliteral(cg, "    for (int i = 0; i < out->count && all_num; i++) {");
    cg_rawliteral(cg, "        const char* p = out->items[i];");
    cg_rawliteral(cg, "        if (!*p) { all_num = 0; break; }");
    cg_rawliteral(cg, "        if (*p == '-' || *p == '+') p++;");
    cg_rawliteral(cg, "        int saw_digit = 0;");
    cg_rawliteral(cg, "        while (*p) { if ((*p>='0'&&*p<='9')||*p=='.') { if (*p!='.') saw_digit = 1; p++; }");
    cg_rawliteral(cg, "                     else { all_num = 0; break; } }");
    cg_rawliteral(cg, "        if (!saw_digit) all_num = 0;");
    cg_rawliteral(cg, "    }");
    cg_rawliteral(cg, "    for (int i = 0; i < out->count - 1; i++)");
    cg_rawliteral(cg, "        for (int j = 0; j < out->count - 1 - i; j++) {");
    cg_rawliteral(cg, "            int swap = all_num ? (atof(out->items[j]) > atof(out->items[j+1]))");
    cg_rawliteral(cg, "                               : (strcmp(out->items[j], out->items[j+1]) > 0);");
    cg_rawliteral(cg, "            if (swap) { char* t = out->items[j]; out->items[j] = out->items[j+1]; out->items[j+1] = t; }");
    cg_rawliteral(cg, "        }");
    cg_rawliteral(cg, "    return out;");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "static SpList* sp_list_reversed(SpList* l) {");
    cg_rawliteral(cg, "    SpList* out = sp_list_new();");
    cg_rawliteral(cg, "    if (!l) return out;");
    cg_rawliteral(cg, "    for (int i = l->count - 1; i >= 0; i--) sp_list_append(out, l->items[i]);");
    cg_rawliteral(cg, "    return out;");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "static SpList* sp_list_enumerate(SpList* l) {");
    cg_rawliteral(cg, "    /* Produces ['[0] item0', '[1] item1', ...] — a stand-in for destructured");
    cg_rawliteral(cg, "       enumerate since this transpiler has no tuple type yet. */");
    cg_rawliteral(cg, "    SpList* out = sp_list_new();");
    cg_rawliteral(cg, "    if (!l) return out;");
    cg_rawliteral(cg, "    for (int i = 0; i < l->count; i++) {");
    cg_rawliteral(cg, "        char buf[256]; snprintf(buf, sizeof(buf), \"[%d] %s\", i, l->items[i]);");
    cg_rawliteral(cg, "        sp_list_append(out, buf);");
    cg_rawliteral(cg, "    }");
    cg_rawliteral(cg, "    return out;");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "static char* sp_list_join(SpList* l, const char* sep) {");
    cg_rawliteral(cg, "    if (!l || l->count == 0) return strdup(\"\");");
    cg_rawliteral(cg, "    if (!sep) sep = \"\";");
    cg_rawliteral(cg, "    size_t sl = strlen(sep), total = 0;");
    cg_rawliteral(cg, "    for (int i = 0; i < l->count; i++) total += strlen(l->items[i]);");
    cg_rawliteral(cg, "    total += sl * (size_t)(l->count - 1);");
    cg_rawliteral(cg, "    char* out = (char*)malloc(total + 1); size_t pos = 0;");
    cg_rawliteral(cg, "    for (int i = 0; i < l->count; i++) {");
    cg_rawliteral(cg, "        if (i > 0) { memcpy(out + pos, sep, sl); pos += sl; }");
    cg_rawliteral(cg, "        size_t il = strlen(l->items[i]); memcpy(out + pos, l->items[i], il); pos += il;");
    cg_rawliteral(cg, "    }");
    cg_rawliteral(cg, "    out[pos] = 0; return out;");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "");
    cg_rawliteral(cg, "/* wave_from_dict(d) — build a Specton WAVE from a {digit: weight} map. */");
    cg_rawliteral(cg, "static Specton sp_wave_from_dict(SpMap* m) {");
    cg_rawliteral(cg, "    float w[10] = {0};");
    cg_rawliteral(cg, "    if (m) for (int i = 0; i < m->count; i++) {");
    cg_rawliteral(cg, "        int idx = atoi(m->items[i].key);");
    cg_rawliteral(cg, "        if (idx < 0 || idx > 9) continue;");
    cg_rawliteral(cg, "        w[idx] = (float)atof(m->items[i].val);");
    cg_rawliteral(cg, "    }");
    cg_rawliteral(cg, "    return spect_wave(w);");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "");
    cg_rawliteral(cg, "/* ------ Exceptions via setjmp/longjmp ------ */");
    cg_rawliteral(cg, "#include <setjmp.h>");
    cg_rawliteral(cg, "#define SP_TRY_MAX 64");
    cg_rawliteral(cg, "typedef struct { jmp_buf jb; } SpExcFrame;");
    cg_rawliteral(cg, "static SpExcFrame sp_try_stack[SP_TRY_MAX];");
    cg_rawliteral(cg, "static int sp_try_sp = 0;");
    cg_rawliteral(cg, "static char sp_exc_msg[1024] = {0};");
    cg_rawliteral(cg, "static void sp_raise(const char* msg) {");
    cg_rawliteral(cg, "    strncpy(sp_exc_msg, msg ? msg : \"<no message>\", sizeof(sp_exc_msg) - 1);");
    cg_rawliteral(cg, "    sp_exc_msg[sizeof(sp_exc_msg) - 1] = 0;");
    cg_rawliteral(cg, "    if (sp_try_sp == 0) {");
    cg_rawliteral(cg, "        fprintf(stderr, \"SPECTRA: uncaught exception: %s\\n\", sp_exc_msg);");
    cg_rawliteral(cg, "        exit(1);");
    cg_rawliteral(cg, "    }");
    cg_rawliteral(cg, "    sp_try_sp--;");
    cg_rawliteral(cg, "    longjmp(sp_try_stack[sp_try_sp].jb, 1);");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "");
    cg_rawliteral(cg, "/* Casts that actually parse strings */");
    cg_rawliteral(cg, "static long long sp_cast_int(const char* s)   { return s ? atoll(s) : 0; }");
    cg_rawliteral(cg, "static double    sp_cast_float(const char* s) { return s ? atof(s)  : 0.0; }");
    cg_rawliteral(cg, "static int       sp_cast_bool_str(const char* s) {");
    cg_rawliteral(cg, "    if (!s || !*s) return 0;");
    cg_rawliteral(cg, "    if (strcmp(s, \"false\") == 0 || strcmp(s, \"0\") == 0) return 0;");
    cg_rawliteral(cg, "    return 1;");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "");
    cg_rawliteral(cg, "/* Polymorphic containment used by `in` operator. */");
    cg_rawliteral(cg, "static int sp_str_in(const char* needle, const char* hay) { return (needle && hay && strstr(hay, needle)) ? 1 : 0; }");
    cg_rawliteral(cg, "");
    cg_rawliteral(cg, "/* os.argv / os.environ exposed as runtime helpers fed by main(). */");
    cg_rawliteral(cg, "static SpList* sp_argv_list = NULL;");
    cg_rawliteral(cg, "static SpList* sp_os_argv(void) { return sp_argv_list ? sp_argv_list : (sp_argv_list = sp_list_new()); }");
    cg_rawliteral(cg, "");
    cg_rawliteral(cg, "/* io.exists / io.lines */");
    cg_rawliteral(cg, "static int sp_io_exists(const char* path) {");
    cg_rawliteral(cg, "    FILE* f = fopen(path, \"rb\"); if (!f) return 0; fclose(f); return 1;");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "static SpList* sp_io_lines(const char* path) {");
    cg_rawliteral(cg, "    SpList* l = sp_list_new();");
    cg_rawliteral(cg, "    FILE* f = fopen(path, \"r\"); if (!f) return l;");
    cg_rawliteral(cg, "    char buf[4096];");
    cg_rawliteral(cg, "    while (fgets(buf, sizeof(buf), f)) {");
    cg_rawliteral(cg, "        size_t n = strlen(buf);");
    cg_rawliteral(cg, "        while (n > 0 && (buf[n-1] == '\\n' || buf[n-1] == '\\r')) buf[--n] = 0;");
    cg_rawliteral(cg, "        sp_list_append(l, buf);");
    cg_rawliteral(cg, "    }");
    cg_rawliteral(cg, "    fclose(f); return l;");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "");
    cg_rawliteral(cg, "/* ------ Regex (subset of SPECTRA regex) ------");
    cg_rawliteral(cg, "   Supports: . ^ $ * + ? \\d \\D \\w \\W \\s \\S [abc] [^abc] (...) */");
    cg_rawliteral(cg, "#define SP_RX_MAX_GROUPS 9");
    cg_rawliteral(cg, "typedef struct { const char* start; const char* end; } SpRxGroup;");
    cg_rawliteral(cg, "typedef struct { SpRxGroup g[SP_RX_MAX_GROUPS]; int n; int stk[SP_RX_MAX_GROUPS]; int sd; } SpRxCtx;");
    cg_rawliteral(cg, "static int sp_rx_atom(const char** pat, char c, int* used) {");
    cg_rawliteral(cg, "    *used = 0;");
    cg_rawliteral(cg, "    if (**pat == '\\\\') {");
    cg_rawliteral(cg, "        char e = (*pat)[1]; if (!e) return 0; *pat += 2;");
    cg_rawliteral(cg, "        if (e=='d') { if (c>='0'&&c<='9') *used=1; return *used; }");
    cg_rawliteral(cg, "        if (e=='D') { if (!(c>='0'&&c<='9')) *used=1; return *used; }");
    cg_rawliteral(cg, "        if (e=='w') { if ((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='_') *used=1; return *used; }");
    cg_rawliteral(cg, "        if (e=='W') { if (!((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='_')) *used=1; return *used; }");
    cg_rawliteral(cg, "        if (e=='s') { if (c==' '||c=='\\t'||c=='\\n'||c=='\\r') *used=1; return *used; }");
    cg_rawliteral(cg, "        if (e=='S') { if (!(c==' '||c=='\\t'||c=='\\n'||c=='\\r')) *used=1; return *used; }");
    cg_rawliteral(cg, "        if (e=='n') { if (c=='\\n') *used=1; return *used; }");
    cg_rawliteral(cg, "        if (e=='t') { if (c=='\\t') *used=1; return *used; }");
    cg_rawliteral(cg, "        if (e==c) { *used=1; return 1; } return 0;");
    cg_rawliteral(cg, "    }");
    cg_rawliteral(cg, "    if (**pat == '[') {");
    cg_rawliteral(cg, "        const char* cls = *pat + 1; int neg = 0;");
    cg_rawliteral(cg, "        if (*cls == '^') { neg = 1; cls++; }");
    cg_rawliteral(cg, "        int m = 0;");
    cg_rawliteral(cg, "        while (*cls && *cls != ']') {");
    cg_rawliteral(cg, "            if (cls[1]=='-' && cls[2] && cls[2]!=']') { if (c>=cls[0]&&c<=cls[2]) m=1; cls+=3; }");
    cg_rawliteral(cg, "            else { if (*cls==c) m=1; cls++; }");
    cg_rawliteral(cg, "        }");
    cg_rawliteral(cg, "        while (**pat && **pat != ']') (*pat)++;");
    cg_rawliteral(cg, "        if (**pat == ']') (*pat)++;");
    cg_rawliteral(cg, "        if (neg ? !m : m) *used = 1; return *used;");
    cg_rawliteral(cg, "    }");
    cg_rawliteral(cg, "    if (**pat == '.') { *pat += 1; if (c && c != '\\n') *used = 1; return *used; }");
    cg_rawliteral(cg, "    char pc = **pat; *pat += 1;");
    cg_rawliteral(cg, "    if (pc == c) { *used = 1; return 1; } return 0;");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "static int sp_rx_peek(const char* p, char c) { int u = 0; const char* t = p; sp_rx_atom(&t, c, &u); return u; }");
    cg_rawliteral(cg, "static const char* sp_rx_skip(const char* p) {");
    cg_rawliteral(cg, "    if (*p == '\\\\' && p[1]) return p + 2;");
    cg_rawliteral(cg, "    if (*p == '[') { const char* e = p + 1; while (*e && *e != ']') e++; return *e ? e + 1 : e; }");
    cg_rawliteral(cg, "    return *p ? p + 1 : p;");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "static int sp_rx_try(const char* pat, const char* s, SpRxCtx* ctx) {");
    cg_rawliteral(cg, "    if (!*pat) return 0;");
    cg_rawliteral(cg, "    if (*pat == '$' && !pat[1]) return !*s ? 0 : -1;");
    cg_rawliteral(cg, "    if (*pat == '(') { if (ctx && ctx->n < SP_RX_MAX_GROUPS) { int g = ctx->n++; ctx->g[g].start = s; ctx->g[g].end = NULL; ctx->stk[ctx->sd++] = g; } return sp_rx_try(pat + 1, s, ctx); }");
    cg_rawliteral(cg, "    if (*pat == ')') { if (ctx && ctx->sd > 0) { int g = ctx->stk[--ctx->sd]; ctx->g[g].end = s; } return sp_rx_try(pat + 1, s, ctx); }");
    cg_rawliteral(cg, "    const char* atom = pat; const char* next = sp_rx_skip(atom);");
    cg_rawliteral(cg, "    char q = *next;");
    cg_rawliteral(cg, "    if (q == '*' || q == '+') {");
    cg_rawliteral(cg, "        int minc = (q == '+') ? 1 : 0; int maxc = 0;");
    cg_rawliteral(cg, "        const char* p = s; while (*p && sp_rx_peek(atom, *p)) { p++; maxc++; }");
    cg_rawliteral(cg, "        for (int k = maxc; k >= minc; k--) { int r = sp_rx_try(next + 1, s + k, ctx); if (r >= 0) return k + r; }");
    cg_rawliteral(cg, "        return -1;");
    cg_rawliteral(cg, "    }");
    cg_rawliteral(cg, "    if (q == '?') { if (*s && sp_rx_peek(atom, *s)) { int r = sp_rx_try(next + 1, s + 1, ctx); if (r >= 0) return 1 + r; } return sp_rx_try(next + 1, s, ctx); }");
    cg_rawliteral(cg, "    if (!*s || !sp_rx_peek(atom, *s)) return -1;");
    cg_rawliteral(cg, "    int r = sp_rx_try(next, s + 1, ctx); return (r < 0) ? -1 : 1 + r;");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "static int sp_rx_search(const char* pat, const char* s, const char** ms, const char** me, SpRxCtx* ctx) {");
    cg_rawliteral(cg, "    if (*pat == '^') { if (ctx) { ctx->n = 0; ctx->sd = 0; } int len = sp_rx_try(pat + 1, s, ctx); if (len < 0) return 0; if (ms) *ms = s; if (me) *me = s + len; return 1; }");
    cg_rawliteral(cg, "    for (const char* p = s; ; p++) { if (ctx) { ctx->n = 0; ctx->sd = 0; } int len = sp_rx_try(pat, p, ctx); if (len >= 0) { if (ms) *ms = p; if (me) *me = p + len; return 1; } if (!*p) return 0; }");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "static int sp_regex_match(const char* pat, const char* s) { const char* a = NULL; const char* b = NULL; return sp_rx_search(pat, s, &a, &b, NULL); }");
    cg_rawliteral(cg, "static int sp_regex_find(const char* pat, const char* s) { const char* a = NULL; const char* b = NULL; if (!sp_rx_search(pat, s, &a, &b, NULL)) return -1; return (int)(a - s); }");
    cg_rawliteral(cg, "static SpList* sp_regex_find_all(const char* pat, const char* s) {");
    cg_rawliteral(cg, "    SpList* l = sp_list_new(); const char* a = NULL; const char* b = NULL;");
    cg_rawliteral(cg, "    while (*s) { if (!sp_rx_search(pat, s, &a, &b, NULL)) break;");
    cg_rawliteral(cg, "                 if (b == a) { if (!*b) break; b++; }");
    cg_rawliteral(cg, "                 size_t len = (size_t)(b - a); char* buf = (char*)malloc(len + 1);");
    cg_rawliteral(cg, "                 memcpy(buf, a, len); buf[len] = 0; sp_list_append(l, buf); free(buf); s = b; }");
    cg_rawliteral(cg, "    return l;");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "static SpList* sp_regex_groups(const char* pat, const char* s) {");
    cg_rawliteral(cg, "    SpRxCtx ctx; ctx.n = 0; ctx.sd = 0; const char* a = NULL; const char* b = NULL;");
    cg_rawliteral(cg, "    if (!sp_rx_search(pat, s, &a, &b, &ctx)) return NULL;");
    cg_rawliteral(cg, "    SpList* l = sp_list_new();");
    cg_rawliteral(cg, "    size_t fl = (size_t)(b - a); char* fb = (char*)malloc(fl + 1); memcpy(fb, a, fl); fb[fl] = 0; sp_list_append(l, fb); free(fb);");
    cg_rawliteral(cg, "    for (int i = 0; i < ctx.n; i++) {");
    cg_rawliteral(cg, "        if (!ctx.g[i].start || !ctx.g[i].end) { sp_list_append(l, \"\"); continue; }");
    cg_rawliteral(cg, "        size_t gl = (size_t)(ctx.g[i].end - ctx.g[i].start); char* gb = (char*)malloc(gl + 1);");
    cg_rawliteral(cg, "        memcpy(gb, ctx.g[i].start, gl); gb[gl] = 0; sp_list_append(l, gb); free(gb);");
    cg_rawliteral(cg, "    }");
    cg_rawliteral(cg, "    return l;");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "");
    cg_rawliteral(cg, "/* File I/O */");
    cg_rawliteral(cg, "static char* sp_io_read(const char* path) {");
    cg_rawliteral(cg, "    FILE* f = fopen(path, \"rb\"); if (!f) return strdup(\"\");");
    cg_rawliteral(cg, "    fseek(f, 0, SEEK_END); long sz = ftell(f); rewind(f);");
    cg_rawliteral(cg, "    char* b = (char*)malloc((size_t)sz + 1);");
    cg_rawliteral(cg, "    fread(b, 1, (size_t)sz, f); b[sz] = 0; fclose(f); return b;");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "static int sp_io_write(const char* path, const char* content) {");
    cg_rawliteral(cg, "    FILE* f = fopen(path, \"wb\"); if (!f) return 0;");
    cg_rawliteral(cg, "    fwrite(content, 1, strlen(content), f); fclose(f); return 1;");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "");
    cg_rawliteral(cg, "/* os */");
    cg_rawliteral(cg, "static const char* sp_os_getenv(const char* k) {");
    cg_rawliteral(cg, "    const char* v = getenv(k); return v ? v : \"\";");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "static int sp_os_system(const char* c) { return system(c); }");
    cg_rawliteral(cg, "static char* sp_os_getcwd(void) {");
    cg_rawliteral(cg, "    char* b = (char*)malloc(4096);");
    cg_rawliteral(cg, "    if (!getcwd(b, 4096)) { free(b); return strdup(\"\"); }");
    cg_rawliteral(cg, "    return b;");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "static int sp_os_remove(const char* path) { return remove(path) == 0; }");
    cg_rawliteral(cg, "static void sp_os_exit(long long code) { exit((int)code); }");
    cg_rawliteral(cg, "");
    cg_rawliteral(cg, "/* json - recursive parser for nested JSON values. Object → SpMap with");
    cg_rawliteral(cg, "   string values; nested objects/arrays are kept as raw JSON substrings");
    cg_rawliteral(cg, "   that the caller can re-parse with json.parse() if needed.           */");
    cg_rawliteral(cg, "static const char* sp_json_skip_ws(const char* p) {");
    cg_rawliteral(cg, "    while (*p == ' ' || *p == '\\t' || *p == '\\n' || *p == '\\r') p++;");
    cg_rawliteral(cg, "    return p;");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "static const char* sp_json_parse_str_lit(const char* p, char** out) {");
    cg_rawliteral(cg, "    if (*p != '\"') { *out = strdup(\"\"); return p; }");
    cg_rawliteral(cg, "    p++;");
    cg_rawliteral(cg, "    size_t cap = 64, len = 0; char* buf = (char*)malloc(cap);");
    cg_rawliteral(cg, "    while (*p && *p != '\"') {");
    cg_rawliteral(cg, "        char c = *p++;");
    cg_rawliteral(cg, "        if (c == '\\\\' && *p) {");
    cg_rawliteral(cg, "            char e = *p++;");
    cg_rawliteral(cg, "            if      (e == 'n')  c = '\\n';");
    cg_rawliteral(cg, "            else if (e == 't')  c = '\\t';");
    cg_rawliteral(cg, "            else if (e == 'r')  c = '\\r';");
    cg_rawliteral(cg, "            else if (e == '\"') c = '\"';");
    cg_rawliteral(cg, "            else if (e == '\\\\') c = '\\\\';");
    cg_rawliteral(cg, "            else                c = e;");
    cg_rawliteral(cg, "        }");
    cg_rawliteral(cg, "        if (len + 1 >= cap) { cap *= 2; buf = (char*)realloc(buf, cap); }");
    cg_rawliteral(cg, "        buf[len++] = c;");
    cg_rawliteral(cg, "    }");
    cg_rawliteral(cg, "    if (*p == '\"') p++;");
    cg_rawliteral(cg, "    buf = (char*)realloc(buf, len + 1);");
    cg_rawliteral(cg, "    buf[len] = 0; *out = buf;");
    cg_rawliteral(cg, "    return p;");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "static const char* sp_json_parse_value_str(const char* p, char** out) {");
    cg_rawliteral(cg, "    /* Stringify the next JSON value.  Objects/arrays kept as their");
    cg_rawliteral(cg, "       raw substring so they can be re-parsed.                         */");
    cg_rawliteral(cg, "    p = sp_json_skip_ws(p);");
    cg_rawliteral(cg, "    if (*p == '\"') return sp_json_parse_str_lit(p, out);");
    cg_rawliteral(cg, "    if (*p == '{' || *p == '[') {");
    cg_rawliteral(cg, "        const char* start = p; int depth = 0; int in_str = 0;");
    cg_rawliteral(cg, "        while (*p) {");
    cg_rawliteral(cg, "            if (in_str) { if (*p == '\\\\' && p[1]) p++; else if (*p == '\"') in_str = 0; }");
    cg_rawliteral(cg, "            else if (*p == '\"') in_str = 1;");
    cg_rawliteral(cg, "            else if (*p == '{' || *p == '[') depth++;");
    cg_rawliteral(cg, "            else if (*p == '}' || *p == ']') { depth--; if (depth == 0) { p++; break; } }");
    cg_rawliteral(cg, "            p++;");
    cg_rawliteral(cg, "        }");
    cg_rawliteral(cg, "        size_t n = (size_t)(p - start);");
    cg_rawliteral(cg, "        char* o = (char*)malloc(n + 1); memcpy(o, start, n); o[n] = 0;");
    cg_rawliteral(cg, "        *out = o; return p;");
    cg_rawliteral(cg, "    }");
    cg_rawliteral(cg, "    const char* start = p;");
    cg_rawliteral(cg, "    while (*p && *p != ',' && *p != '}' && *p != ']' &&");
    cg_rawliteral(cg, "           *p != ' ' && *p != '\\t' && *p != '\\n' && *p != '\\r') p++;");
    cg_rawliteral(cg, "    size_t n = (size_t)(p - start);");
    cg_rawliteral(cg, "    char* o = (char*)malloc(n + 1); memcpy(o, start, n); o[n] = 0;");
    cg_rawliteral(cg, "    *out = o; return p;");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "static SpMap* sp_json_parse(const char* src) {");
    cg_rawliteral(cg, "    SpMap* m = sp_map_new();");
    cg_rawliteral(cg, "    if (!src) return m;");
    cg_rawliteral(cg, "    src = sp_json_skip_ws(src);");
    cg_rawliteral(cg, "    if (*src != '{') {");
    cg_rawliteral(cg, "        char* v = NULL; sp_json_parse_value_str(src, &v);");
    cg_rawliteral(cg, "        sp_map_set(m, \"value\", v ? v : \"\"); free(v);");
    cg_rawliteral(cg, "        return m;");
    cg_rawliteral(cg, "    }");
    cg_rawliteral(cg, "    const char* p = sp_json_skip_ws(src + 1);");
    cg_rawliteral(cg, "    if (*p == '}') return m;");
    cg_rawliteral(cg, "    while (*p) {");
    cg_rawliteral(cg, "        p = sp_json_skip_ws(p);");
    cg_rawliteral(cg, "        char* key = NULL;");
    cg_rawliteral(cg, "        p = sp_json_parse_str_lit(p, &key);");
    cg_rawliteral(cg, "        p = sp_json_skip_ws(p);");
    cg_rawliteral(cg, "        if (*p == ':') p = sp_json_skip_ws(p + 1);");
    cg_rawliteral(cg, "        char* val = NULL;");
    cg_rawliteral(cg, "        p = sp_json_parse_value_str(p, &val);");
    cg_rawliteral(cg, "        sp_map_set(m, key ? key : \"\", val ? val : \"\");");
    cg_rawliteral(cg, "        free(key); free(val);");
    cg_rawliteral(cg, "        p = sp_json_skip_ws(p);");
    cg_rawliteral(cg, "        if (*p == ',') { p++; continue; }");
    cg_rawliteral(cg, "        break;");
    cg_rawliteral(cg, "    }");
    cg_rawliteral(cg, "    return m;");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "");
    cg_rawliteral(cg, "/* json - stringify for an SpMap (string->string only) */");
    cg_rawliteral(cg, "static char* sp_json_stringify_map(SpMap* m) {");
    cg_rawliteral(cg, "    size_t cap = 256, pos = 0;");
    cg_rawliteral(cg, "    char* out = (char*)malloc(cap);");
    cg_rawliteral(cg, "    out[pos++] = '{';");
    cg_rawliteral(cg, "    for (int i = 0; i < m->count; i++) {");
    cg_rawliteral(cg, "        size_t need = strlen(m->items[i].key) + strlen(m->items[i].val) + 8;");
    cg_rawliteral(cg, "        if (pos + need >= cap) { cap = (pos + need) * 2; out = (char*)realloc(out, cap); }");
    cg_rawliteral(cg, "        if (i > 0) out[pos++] = ',';");
    cg_rawliteral(cg, "        pos += sprintf(out + pos, \"\\\"%s\\\":\\\"%s\\\"\", m->items[i].key, m->items[i].val);");
    cg_rawliteral(cg, "    }");
    cg_rawliteral(cg, "    out[pos++] = '}'; out[pos] = 0; return out;");
    cg_rawliteral(cg, "}");
    cg_rawliteral(cg, "/* ===== end runtime prelude ===== */");
    cg_rawliteral(cg, "");
}

/* =========================================================================
 * Forward declarations scan
 * ======================================================================= */

/* Populate cg->funcs.* from all top-level function definitions.  Emits
 * nothing — purely table-building so the call-scan pass can resolve user
 * functions by name. */
static void cg_populate_funcs(CodeGen* cg, ASTNode* program) {
    for (int i = 0; i < program->as.program.stmts.count; i++) {
        ASTNode* s = program->as.program.stmts.items[i];
        if (s->kind != ND_FUNC_DEF) continue;
        if (cg->funcs.count >= 256) break;
        const char* fname = s->as.func_def.name;
        const char* ret_c = (s->as.func_def.ret_type.name[0] != '\0')
                          ? type_to_c(&s->as.func_def.ret_type)
                          : "Specton";
        int fi = cg->funcs.count++;
        snprintf(cg->funcs.names[fi], 64, "%.63s", fname);
        cg->funcs.names[fi][63] = '\0';
        snprintf(cg->funcs.ret_types[fi], 32, "%.31s", ret_c);
        cg->funcs.ret_types[fi][31] = '\0';
        int npp = s->as.func_def.params.count;
        if (npp > 8) npp = 8;
        cg->funcs.param_count[fi] = npp;
        for (int pi = 0; pi < npp; pi++) {
            ASTNode* pp = s->as.func_def.params.items[pi];
            snprintf(cg->funcs.param_names[fi][pi], 64, "%.63s", pp->as.param.name);
            cg->funcs.param_names[fi][pi][63] = '\0';
            if (pp->as.param.has_type) {
                const char* pt = type_to_c(&pp->as.param.type_annot);
                snprintf(cg->funcs.param_types[fi][pi], 32, "%.31s", pt);
                cg->funcs.param_types[fi][pi][31] = '\0';
            } else {
                cg->funcs.param_types[fi][pi][0] = '\0';
            }
        }
    }
}

static void cg_gen_forward_decls(CodeGen* cg, ASTNode* program) {
    int any = 0;
    for (int i = 0; i < program->as.program.stmts.count; i++) {
        ASTNode* s = program->as.program.stmts.items[i];
        if (s->kind == ND_FUNC_DEF) {
            const char* fname = s->as.func_def.name;
            /* Rename SPECTRA main → spectra_main */
            const char* c_name = (strcmp(fname, "main") == 0) ? "spectra_main" : fname;

            /* Find this function's slot in the (already-populated) table */
            int func_fi = -1;
            for (int fi = 0; fi < cg->funcs.count; fi++)
                if (strcmp(cg->funcs.names[fi], fname) == 0) { func_fi = fi; break; }
            const char* ret_c;
            if (s->as.func_def.ret_type.name[0] != '\0') {
                ret_c = type_to_c(&s->as.func_def.ret_type);
            } else {
                ret_c = (func_fi >= 0 && cg->funcs.ret_types[func_fi][0])
                      ? cg->funcs.ret_types[func_fi] : "Specton";
            }
            /* Forward decl uses the call-site-inferred parameter types so it
             * matches the actual function definition.                       */
            char params[512] = {0};
            int np = s->as.func_def.params.count;
            for (int pi = 0; pi < np; pi++) {
                ASTNode* p = s->as.func_def.params.items[pi];
                const char* pt;
                if (p->as.param.has_type) {
                    pt = type_to_c(&p->as.param.type_annot);
                } else if (func_fi >= 0 && pi < cg->funcs.param_count[func_fi] &&
                           cg->funcs.param_types[func_fi][pi][0] != '\0') {
                    pt = cg->funcs.param_types[func_fi][pi];
                } else {
                    pt = "Specton";
                }
                char pb[128];
                if (strcmp(p->as.param.name, "self") == 0)
                    snprintf(pb, sizeof(pb), "void* self");
                else
                    snprintf(pb, sizeof(pb), "%s %s", pt, p->as.param.name);
                if (pi > 0) strncat(params, ", ", sizeof(params)-strlen(params)-1);
                strncat(params, pb, sizeof(params)-strlen(params)-1);
            }
            if (params[0] == '\0') strncpy(params, "void", sizeof(params)-1);
            cg_rawline(cg, "%s %s(%s);", ret_c, c_name, params);
            any = 1;
        }
    }
    if (any) cg_rawline(cg, "");
}

/* =========================================================================
 * Pass 1.5: return-type inference from function bodies.  For each function
 * without a declared `-> T` annotation, walk its body building a local
 * scope of variable types from ND_ASSIGN nodes, then infer each return
 * statement's type.  If consistent, use it as the function's return type.
 * ======================================================================= */

static void cg_infer_return_types(CodeGen* cg, ASTNode* program) {
    for (int i = 0; i < program->as.program.stmts.count; i++) {
        ASTNode* s = program->as.program.stmts.items[i];
        if (s->kind != ND_FUNC_DEF) continue;
        if (s->as.func_def.ret_type.name[0] != '\0') continue; /* annotated */

        /* Find the function's slot in the table */
        int fi = -1;
        for (int j = 0; j < cg->funcs.count; j++)
            if (strcmp(cg->funcs.names[j], s->as.func_def.name) == 0) { fi = j; break; }
        if (fi < 0) continue;

        /* Temporarily replace cg->decls with a fresh scope holding the
         * function's params + locals so infer_type(ND_IDENT) resolves.   */
        CgDeclSet saved = cg->decls;
        memset(&cg->decls, 0, sizeof(cg->decls));
        for (int pi = 0; pi < s->as.func_def.params.count && pi < 8; pi++) {
            ASTNode* p = s->as.func_def.params.items[pi];
            const char* pt = cg->funcs.param_types[fi][pi][0]
                           ? cg->funcs.param_types[fi][pi] : "Specton";
            decl_add_typed(&cg->decls, p->as.param.name, pt);
        }

        /* The inferred type may point into cg->decls.types[] (which is about
         * to be restored).  Copy it into a stable stack buffer first.       */
        char inferred_buf[32];
        inferred_buf[0] = '\0';
        NodeList* body = &s->as.func_def.body;
        for (int bi = 0; bi < body->count; bi++) {
            ASTNode* stmt = body->items[bi];
            if (stmt->kind == ND_ASSIGN &&
                stmt->as.assign.target->kind == ND_IDENT) {
                const char* nm = stmt->as.assign.target->as.ident.name;
                const char* vt = stmt->as.assign.has_type
                    ? type_to_c(&stmt->as.assign.type_annot)
                    : infer_type(stmt->as.assign.value);
                if (vt && vt[0]) decl_add_typed(&cg->decls, nm, vt);
            } else if (stmt->kind == ND_RETURN && stmt->as.ret.value) {
                const char* rt = infer_type(stmt->as.ret.value);
                if (rt && rt[0] && strcmp(rt, "Specton") != 0) {
                    if (inferred_buf[0] == '\0') {
                        strncpy(inferred_buf, rt, sizeof(inferred_buf) - 1);
                        inferred_buf[sizeof(inferred_buf) - 1] = '\0';
                    }
                }
            }
        }

        cg->decls = saved;

        if (inferred_buf[0]) {
            snprintf(cg->funcs.ret_types[fi], 32, "%.31s", inferred_buf);
            cg->funcs.ret_types[fi][31] = '\0';
        }
    }
}

/* =========================================================================
 * Pass 2: call-site argument-type inference for unannotated parameters.
 * Walks all expressions in the program and, for each call to a known user
 * function, records the inferred type of each positional argument into
 * funcs.param_types[][] if not already set.
 * ======================================================================= */

static void cg_scan_calls_in_expr(CodeGen* cg, ASTNode* n);
static void cg_scan_calls_in_stmts(CodeGen* cg, NodeList* stmts);

static void cg_scan_calls_in_expr(CodeGen* cg, ASTNode* n) {
    if (!n) return;
    switch (n->kind) {
    case ND_CALL: {
        if (n->as.call.callee->kind == ND_IDENT) {
            const char* fn = n->as.call.callee->as.ident.name;
            for (int fi = 0; fi < cg->funcs.count; fi++) {
                if (strcmp(cg->funcs.names[fi], fn) != 0) continue;
                int nargs = n->as.call.args.count;
                int nparams = cg->funcs.param_count[fi];
                int take = nargs < nparams ? nargs : nparams;
                for (int ai = 0; ai < take; ai++) {
                    if (cg->funcs.param_types[fi][ai][0] != '\0') continue;
                    const char* at = infer_type(n->as.call.args.items[ai]);
                    if (at && at[0] && strcmp(at, "Specton") != 0) {
                        strncpy(cg->funcs.param_types[fi][ai], at, 31);
                        cg->funcs.param_types[fi][ai][31] = '\0';
                    }
                }
                break;
            }
        }
        for (int i = 0; i < n->as.call.args.count; i++)
            cg_scan_calls_in_expr(cg, n->as.call.args.items[i]);
        cg_scan_calls_in_expr(cg, n->as.call.callee);
        break;
    }
    case ND_BINARY:
        cg_scan_calls_in_expr(cg, n->as.binary.left);
        cg_scan_calls_in_expr(cg, n->as.binary.right);
        break;
    case ND_UNARY:
        cg_scan_calls_in_expr(cg, n->as.unary.operand);
        break;
    case ND_METHOD_CALL:
        cg_scan_calls_in_expr(cg, n->as.method_call.obj);
        for (int i = 0; i < n->as.method_call.args.count; i++)
            cg_scan_calls_in_expr(cg, n->as.method_call.args.items[i]);
        break;
    case ND_INDEX:
        cg_scan_calls_in_expr(cg, n->as.index_expr.obj);
        cg_scan_calls_in_expr(cg, n->as.index_expr.index);
        break;
    case ND_ARRAY_LIT:
        for (int i = 0; i < n->as.array_lit.elements.count; i++)
            cg_scan_calls_in_expr(cg, n->as.array_lit.elements.items[i]);
        break;
    case ND_LIST_COMP:
        cg_scan_calls_in_expr(cg, n->as.list_comp.expr);
        cg_scan_calls_in_expr(cg, n->as.list_comp.iterable);
        if (n->as.list_comp.cond) cg_scan_calls_in_expr(cg, n->as.list_comp.cond);
        break;
    case ND_DICT_LIT:
        for (int i = 0; i < n->as.dict_lit.keys.count; i++) {
            cg_scan_calls_in_expr(cg, n->as.dict_lit.keys.items[i]);
            cg_scan_calls_in_expr(cg, n->as.dict_lit.values.items[i]);
        }
        break;
    case ND_ATTRIBUTE:
        cg_scan_calls_in_expr(cg, n->as.attribute.obj);
        break;
    case ND_FSTR_LIT:
        for (int i = 0; i < n->as.fstr_lit.expr_count; i++)
            cg_scan_calls_in_expr(cg, n->as.fstr_lit.exprs[i]);
        break;
    default: break;
    }
}

static void cg_scan_calls_in_stmt(CodeGen* cg, ASTNode* n) {
    if (!n) return;
    switch (n->kind) {
    case ND_EXPR_STMT:   cg_scan_calls_in_expr(cg, n->as.expr_stmt.expr); break;
    case ND_ASSIGN:      cg_scan_calls_in_expr(cg, n->as.assign.value);
                         cg_scan_calls_in_expr(cg, n->as.assign.target); break;
    case ND_AUG_ASSIGN:  cg_scan_calls_in_expr(cg, n->as.aug_assign.value); break;
    case ND_RETURN:      if (n->as.ret.value) cg_scan_calls_in_expr(cg, n->as.ret.value); break;
    case ND_RAISE:       if (n->as.raise_stmt.expr) cg_scan_calls_in_expr(cg, n->as.raise_stmt.expr); break;
    case ND_IF:
        cg_scan_calls_in_expr(cg, n->as.if_stmt.cond);
        cg_scan_calls_in_stmts(cg, &n->as.if_stmt.then_body);
        for (int e = 0; e < n->as.if_stmt.elif_count; e++) {
            cg_scan_calls_in_expr(cg, n->as.if_stmt.elif_conds[e]);
            cg_scan_calls_in_stmts(cg, &n->as.if_stmt.elif_bodies[e]);
        }
        if (n->as.if_stmt.has_else) cg_scan_calls_in_stmts(cg, &n->as.if_stmt.else_body);
        break;
    case ND_WHILE:
        cg_scan_calls_in_expr(cg, n->as.while_stmt.cond);
        cg_scan_calls_in_stmts(cg, &n->as.while_stmt.body);
        break;
    case ND_FOR:
        cg_scan_calls_in_expr(cg, n->as.for_stmt.iterable);
        cg_scan_calls_in_stmts(cg, &n->as.for_stmt.body);
        break;
    case ND_TRY:
        cg_scan_calls_in_stmts(cg, &n->as.try_stmt.try_body);
        if (n->as.try_stmt.has_except)
            cg_scan_calls_in_stmts(cg, &n->as.try_stmt.handler);
        break;
    case ND_FUNC_DEF:
        cg_scan_calls_in_stmts(cg, &n->as.func_def.body);
        break;
    default: break;
    }
}

static void cg_scan_calls_in_stmts(CodeGen* cg, NodeList* stmts) {
    for (int i = 0; i < stmts->count; i++)
        cg_scan_calls_in_stmt(cg, stmts->items[i]);
}

/* =========================================================================
 * Top-level program walk
 * ======================================================================= */

static void cg_gen_program(CodeGen* cg, ASTNode* program) {
    /* Pass 1: emit all top-level declarations (functions, structs, imports,
     *         C-inline blocks).                                            */
    for (int i = 0; i < program->as.program.stmts.count; i++) {
        ASTNode* s = program->as.program.stmts.items[i];

        if (s->kind == ND_FUNC_DEF) {
            int is_main = (strcmp(s->as.func_def.name, "main") == 0);
            if (is_main) {
                strncpy(s->as.func_def.name, "spectra_main",
                        sizeof(s->as.func_def.name) - 1);
                cg->had_spectra_main = 1;
            }
            cg_gen_stmt(cg, s);
            if (is_main) {
                strncpy(s->as.func_def.name, "main",
                        sizeof(s->as.func_def.name) - 1);
            }
        } else if (s->kind == ND_STRUCT_DEF || s->kind == ND_C_INLINE ||
                   s->kind == ND_IMPORT) {
            cg_gen_stmt(cg, s);
        }
    }

    /* Pass 2: emit ALL top-level executable statements (assignments,
     * function calls, expects, test blocks, etc.) inside a synthetic
     * `spectra_toplevel()` function — C does not permit such statements
     * at file scope.                                                      */
    int has_toplevel = 0;
    for (int i = 0; i < program->as.program.stmts.count; i++) {
        ASTNode* s = program->as.program.stmts.items[i];
        if (s->kind != ND_FUNC_DEF   && s->kind != ND_STRUCT_DEF &&
            s->kind != ND_C_INLINE   && s->kind != ND_IMPORT) {
            has_toplevel = 1; break;
        }
    }
    if (has_toplevel) {
        cg_rawline(cg, "static void spectra_toplevel(void) {");
        cg->indent = 1;
        /* Reset decl set so the toplevel function gets fresh locals */
        CgDeclSet saved_decls = cg->decls;
        int saved_in_func = cg->in_func;
        memset(&cg->decls, 0, sizeof(cg->decls));
        cg->in_func = 1;
        for (int i = 0; i < program->as.program.stmts.count; i++) {
            ASTNode* s = program->as.program.stmts.items[i];
            if (s->kind == ND_FUNC_DEF || s->kind == ND_STRUCT_DEF ||
                s->kind == ND_C_INLINE || s->kind == ND_IMPORT)
                continue;
            cg_gen_stmt(cg, s);
        }
        cg->decls = saved_decls;
        cg->in_func = saved_in_func;
        cg->indent = 0;
        cg_rawline(cg, "}");
        cg_rawline(cg, "");
    }

    /* int main(): set up argv, run top-level, then SPECTRA main if defined.
     * If any expect or test block was emitted, print a summary at the end. */
    if (cg->had_spectra_main || has_toplevel) {
        cg_rawline(cg, "int main(int argc, char** argv) {");
        cg_rawline(cg, "    sp_argv_list = sp_list_new();");
        cg_rawline(cg, "    for (int _i = 0; _i < argc; _i++) sp_list_append(sp_argv_list, argv[_i]);");
        if (has_toplevel) cg_rawline(cg, "    spectra_toplevel();");
        if (cg->had_spectra_main) cg_rawline(cg, "    spectra_main();");
        cg_rawliteral(cg, "    if (sp_tests_passed + sp_tests_failed > 0)");
        cg_rawliteral(cg, "        printf(\"\\n[TEST SUMMARY] passed=%d  failed=%d\\n\", sp_tests_passed, sp_tests_failed);");
        cg_rawliteral(cg, "    return sp_tests_failed > 0 || sp_top_expect_failed ? 1 : 0;");
        cg_rawline(cg, "}");
    }
}

/* =========================================================================
 * Public API
 * ======================================================================= */

void codegen_init(CodeGen* cg) {
    memset(cg, 0, sizeof(*cg));
    cg->cap = 4096;
    cg->buf = (char*)malloc((size_t)cg->cap);
    if (cg->buf) cg->buf[0] = '\0';
}

int codegen_generate(CodeGen* cg, ASTNode* program) {
    if (!cg->buf) { cg->had_error = 1; return 0; }
    if (!program || program->kind != ND_PROGRAM) {
        cg_error(cg, 0, "expected ND_PROGRAM node");
        return 0;
    }
    cg->had_spectra_main = 0;
    cg->in_func = 0;
    memset(&cg->decls, 0, sizeof(cg->decls));
    memset(&cg->funcs, 0, sizeof(cg->funcs));

    g_active_cg = cg;
    cg->program = program;
    /* Capability pre-pass: scan for `requires` declarations. */
    cg->has_requires = 0;
    cg->req_cap_count = 0;
    for (int i = 0; i < program->as.program.stmts.count; i++) {
        ASTNode* s = program->as.program.stmts.items[i];
        if (s && s->kind == ND_REQUIRES) {
            cg->has_requires = 1;
            for (int k = 0; k < s->as.requires_stmt.cap_count && cg->req_cap_count < 32; k++) {
                strncpy(cg->req_caps[cg->req_cap_count],
                        s->as.requires_stmt.caps[k], 31);
                cg->req_caps[cg->req_cap_count][31] = '\0';
                cg->req_cap_count++;
            }
        }
    }

    /* Pass 1: populate funcs table (names + declared/return types).
     * Pass 2: scan all call sites and back-propagate arg types into
     *         unannotated function parameters.
     * Pass 3: emit preamble + forward decls (using inferred types) + bodies.
     */
    cg_populate_funcs(cg, program);
    cg_scan_calls_in_stmts(cg, &program->as.program.stmts);
    cg_infer_return_types(cg, program);
    /* Re-run call-scan: now that more return types are known, calls to
     * user functions in argument positions can refine param inference. */
    cg_scan_calls_in_stmts(cg, &program->as.program.stmts);
    cg_gen_preamble(cg, program);
    cg_gen_forward_decls(cg, program);
    cg_gen_program(cg, program);
    g_active_cg = NULL;

    return cg->had_error ? 0 : 1;
}

const char* codegen_output(const CodeGen* cg) {
    return cg->buf ? cg->buf : "";
}

void codegen_free(CodeGen* cg) {
    free(cg->buf);
    cg->buf = NULL;
    cg->len = cg->cap = 0;
}
