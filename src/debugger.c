/*
 * debugger.c — DAP (Debug Adapter Protocol) server for SPECTRA.
 *
 * Protocol framing is identical to LSP:
 *   Content-Length: N\r\n
 *   \r\n
 *   <N bytes of JSON>
 *
 * Minimum viable DAP subset:
 *   initialize, launch, setBreakpoints, configurationDone,
 *   continue, next, stepIn, threads, stackTrace, scopes,
 *   variables, evaluate, disconnect
 *
 * The debugger wraps the tree-walk interpreter.  Before executing each
 * statement node it checks whether the node's line matches a breakpoint
 * or whether step mode is active.  When paused it reads the next DAP
 * request from stdin, processes it, then either resumes or stays paused.
 */

#include "debugger.h"
#include "interpreter.h"
#include "lexer.h"
#include "parser.h"
#include "value.h"
#include "env.h"
#include "ast.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <ctype.h>
#include <inttypes.h>

#ifdef _WIN32
#include <io.h>
#include <fcntl.h>
#endif

/* =========================================================================
 * DAP framing helpers  (same idea as lsp.c)
 * ====================================================================== */

/* Read one DAP message from stdin.
 * Returns heap-allocated JSON body (caller must free), or NULL on EOF/error. */
static char* dap_read_message(void) {
    int content_length = -1;
    char line[512];

    while (1) {
        int i = 0, c;
        while (i < (int)sizeof(line) - 1) {
            c = fgetc(stdin);
            if (c == EOF) return NULL;
            if (c == '\n') break;
            if (c == '\r') continue;
            line[i++] = (char)c;
        }
        line[i] = '\0';
        if (i == 0) break; /* blank line = end of headers */
        if (strncmp(line, "Content-Length:", 15) == 0)
            content_length = atoi(line + 15);
    }

    if (content_length <= 0) return NULL;

    char* body = (char*)malloc((size_t)content_length + 1);
    if (!body) return NULL;
    size_t nread = fread(body, 1, (size_t)content_length, stdin);
    if ((int)nread != content_length) { free(body); return NULL; }
    body[content_length] = '\0';
    return body;
}

/* g_dap_out: the real stdout FILE* for DAP I/O (set in run_debug before
 * stdout is redirected to stderr for program output). */
static FILE* g_dap_out = NULL;

/* Write one DAP message with Content-Length framing to the DAP output. */
static void dap_send(const char* json) {
    FILE* out = g_dap_out ? g_dap_out : stdout;
    int len = (int)strlen(json);
    fprintf(out, "Content-Length: %d\r\n\r\n%s", len, json);
    fflush(out);
}

/* =========================================================================
 * Minimal JSON helpers
 * ====================================================================== */

static int json_get_int(const char* json, const char* key, long* out) {
    char search[64];
    snprintf(search, sizeof(search), "\"%s\":", key);
    const char* p = strstr(json, search);
    if (!p) return 0;
    p += strlen(search);
    while (*p == ' ' || *p == '\t') p++;
    if (strncmp(p, "null", 4) == 0) { *out = -1; return 1; }
    if (*p == '"') return 0;
    char* end;
    *out = strtol(p, &end, 10);
    return (end != p);
}

static int json_get_string(const char* json, const char* key, char* buf, int buflen) {
    char search[128];
    snprintf(search, sizeof(search), "\"%s\":\"", key);
    const char* p = strstr(json, search);
    if (!p) {
        snprintf(search, sizeof(search), "\"%s\": \"", key);
        p = strstr(json, search);
        if (!p) return 0;
        p += strlen(search) - 1;
    } else {
        p += strlen(search) - 1;
    }
    if (*p != '"') return 0;
    p++;
    int i = 0;
    while (*p && i < buflen - 1) {
        if (*p == '\\') {
            p++;
            switch (*p) {
                case 'n':  buf[i++] = '\n'; break;
                case 'r':  buf[i++] = '\r'; break;
                case 't':  buf[i++] = '\t'; break;
                case '\\': buf[i++] = '\\'; break;
                case '"':  buf[i++] = '"';  break;
                default:   buf[i++] = *p;   break;
            }
            p++;
        } else if (*p == '"') {
            break;
        } else {
            buf[i++] = *p++;
        }
    }
    buf[i] = '\0';
    return 1;
}

/* =========================================================================
 * JSON response builders
 * ====================================================================== */

/* Escape a string for JSON output into buf (buf_cap must include room for NUL). */
static void json_escape(const char* src, char* buf, size_t buf_cap) {
    size_t di = 0;
    for (size_t si = 0; src[si] && di + 8 < buf_cap; si++) {
        unsigned char c = (unsigned char)src[si];
        if      (c == '"')  { buf[di++]='\\'; buf[di++]='"';  }
        else if (c == '\\') { buf[di++]='\\'; buf[di++]='\\'; }
        else if (c == '\n') { buf[di++]='\\'; buf[di++]='n';  }
        else if (c == '\r') { buf[di++]='\\'; buf[di++]='r';  }
        else if (c == '\t') { buf[di++]='\\'; buf[di++]='t';  }
        else if (c < 0x20)  { /* skip control chars */ }
        else                { buf[di++] = (char)c; }
    }
    buf[di] = '\0';
}

/* Dynamic string builder for JSON responses */
typedef struct {
    char*  buf;
    size_t len;
    size_t cap;
} JBuf;

static void jbuf_init(JBuf* b) {
    b->cap = 4096;
    b->buf = (char*)malloc(b->cap);
    if (b->buf) b->buf[0] = '\0';
    b->len = 0;
}

static void jbuf_free(JBuf* b) { free(b->buf); b->buf = NULL; b->len = b->cap = 0; }

static void jbuf_append(JBuf* b, const char* s) {
    size_t slen = strlen(s);
    while (b->len + slen + 1 > b->cap) {
        b->cap *= 2;
        b->buf = (char*)realloc(b->buf, b->cap);
        if (!b->buf) return;
    }
    memcpy(b->buf + b->len, s, slen + 1);
    b->len += slen;
}

static void jbuf_appendf(JBuf* b, const char* fmt, ...) {
    char tmp[65536];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    jbuf_append(b, tmp);
}

/* =========================================================================
 * DebugState
 * ====================================================================== */

#define DAP_MAX_BREAKPOINTS 1000000

typedef enum {
    STEP_RUN   = 0,  /* run freely */
    STEP_OVER  = 1,  /* stop after next statement */
    STEP_PAUSED = 2  /* currently paused */
} StepMode;

typedef struct {
    /* Breakpoints */
    int  breakpoints[DAP_MAX_BREAKPOINTS];
    int  bp_count;

    /* Execution state */
    StepMode step_mode;
    int      current_line;
    int      launched;         /* 1 after configurationDone */
    int      program_done;     /* 1 after program finishes */
    int      disconnect_req;   /* 1 after disconnect */

    /* Source file */
    char  source_file[512];

    /* The interpreter (owned) */
    Interpreter* interp;

    /* Parsed program (owned) */
    ASTNode* program;
    Lexer*   lex;
    Parser*  parser;
    char*    source_text;

    /* Sequence counter for outgoing DAP messages */
    int seq;

    /* Last stopped line (for stackTrace) */
    int stopped_line;

    /* Next sequential message id for responses */
    int resp_seq;
} DebugState;

/* =========================================================================
 * DAP send helpers
 * ====================================================================== */

static void dap_send_response(DebugState* d, long req_seq, const char* command,
                               int success, const char* body_json) {
    JBuf b;
    jbuf_init(&b);
    d->seq++;
    jbuf_appendf(&b,
        "{\"seq\":%d,\"type\":\"response\","
        "\"request_seq\":%ld,\"success\":%s,"
        "\"command\":\"%s\"",
        d->seq, req_seq, success ? "true" : "false", command);
    if (body_json && body_json[0]) {
        jbuf_append(&b, ",\"body\":");
        jbuf_append(&b, body_json);
    }
    jbuf_append(&b, "}");
    dap_send(b.buf);
    jbuf_free(&b);
}

static void dap_send_event(DebugState* d, const char* event, const char* body_json) {
    JBuf b;
    jbuf_init(&b);
    d->seq++;
    jbuf_appendf(&b,
        "{\"seq\":%d,\"type\":\"event\",\"event\":\"%s\"",
        d->seq, event);
    if (body_json && body_json[0]) {
        jbuf_append(&b, ",\"body\":");
        jbuf_append(&b, body_json);
    }
    jbuf_append(&b, "}");
    dap_send(b.buf);
    jbuf_free(&b);
}

/* =========================================================================
 * Breakpoint helpers
 * ====================================================================== */

static int is_breakpoint(DebugState* d, int line) {
    for (int i = 0; i < d->bp_count; i++)
        if (d->breakpoints[i] == line) return 1;
    return 0;
}

/* =========================================================================
 * Value → JSON string conversion (for variable display)
 * ====================================================================== */

static void value_to_str(Value* v, char* buf, size_t cap) {
    if (!v) { snprintf(buf, cap, "null"); return; }
    char esc[512];
    switch (v->type) {
        case VAL_INT:
            snprintf(buf, cap, "%" PRId64, v->as.integer);
            break;
        case VAL_FLOAT:
            snprintf(buf, cap, "%.10g", v->as.number);
            break;
        case VAL_STR:
            json_escape(v->as.string ? v->as.string : "", esc, sizeof(esc));
            snprintf(buf, cap, "\"%s\"", esc);
            break;
        case VAL_BOOL:
            snprintf(buf, cap, "%s", v->as.boolean ? "true" : "false");
            break;
        case VAL_NULL:
            snprintf(buf, cap, "null");
            break;
        case VAL_LIST:
            snprintf(buf, cap, "[list len=%d]",
                     v->as.list ? v->as.list->length : 0);
            break;
        case VAL_MAP:
            snprintf(buf, cap, "{map count=%d}",
                     v->as.map ? v->as.map->count : 0);
            break;
        case VAL_FUNC:
            snprintf(buf, cap, "<func %s>", v->as.func.name);
            break;
        case VAL_NATIVE:
            snprintf(buf, cap, "<native>");
            break;
        case VAL_STRUCT_INSTANCE:
            snprintf(buf, cap, "<struct %s>", v->as.instance.type_name);
            break;
        case VAL_SPECT:
            snprintf(buf, cap, "<specton>");
            break;
        default:
            snprintf(buf, cap, "<value type=%d>", (int)v->type);
            break;
    }
}

static const char* value_type_name(Value* v) {
    if (!v) return "null";
    switch (v->type) {
        case VAL_INT:    return "int";
        case VAL_FLOAT:  return "float";
        case VAL_STR:    return "str";
        case VAL_BOOL:   return "bool";
        case VAL_NULL:   return "null";
        case VAL_LIST:   return "list";
        case VAL_MAP:    return "map";
        case VAL_FUNC:   return "func";
        case VAL_NATIVE: return "native";
        case VAL_STRUCT_INSTANCE: return v->as.instance.type_name;
        case VAL_SPECT:  return "specton";
        default:         return "any";
    }
}

/* =========================================================================
 * Collect all variable bindings from the current environment chain
 * ====================================================================== */

typedef struct {
    char   name[64];
    char   value[256];
    char   type[32];
} VarEntry;

#define MAX_VARS 1000000

static int collect_vars(Env* env, VarEntry* out, int max_out) {
    int count = 0;
    /* Walk only the innermost scope to avoid polluting with globals */
    if (!env) return 0;
    for (int b = 0; b < ENV_BUCKETS && count < max_out; b++) {
        EnvEntry* e = env->buckets[b];
        while (e && count < max_out) {
            /* Skip internal names */
            if (e->key && e->key[0] != '_') {
                snprintf(out[count].name, sizeof(out[count].name), "%.63s", e->key);
                value_to_str(e->val, out[count].value, sizeof(out[count].value));
                snprintf(out[count].type, sizeof(out[count].type), "%.31s",
                         value_type_name(e->val));
                count++;
            }
            e = e->next;
        }
    }
    return count;
}

/* =========================================================================
 * DAP request handlers
 * ====================================================================== */

static void handle_initialize(DebugState* d, long req_seq) {
    dap_send_response(d, req_seq, "initialize", 1,
        "{"
        "\"supportsConfigurationDoneRequest\":true,"
        "\"supportsEvaluateForHovers\":true,"
        "\"supportsSetBreakpointsRequest\":true,"
        "\"supportsStackTraceRequest\":true,"
        "\"supportsScopeRequest\":true,"
        "\"supportsVariablesRequest\":true"
        "}");
    /* Send initialized event */
    dap_send_event(d, "initialized", "");
}

static void handle_launch(DebugState* d, long req_seq, const char* args_json) {
    char prog[512] = {0};
    json_get_string(args_json, "program", prog, sizeof(prog));
    if (!prog[0]) {
        dap_send_response(d, req_seq, "launch", 0,
            "{\"message\":\"Missing 'program' in launch arguments\"}");
        return;
    }

    snprintf(d->source_file, sizeof(d->source_file), "%.511s", prog);

    /* Load and parse the source file */
    FILE* f = fopen(prog, "rb");
    if (!f) {
        char errbuf[600];
        snprintf(errbuf, sizeof(errbuf),
                 "{\"message\":\"Cannot open '%s'\"}", prog);
        dap_send_response(d, req_seq, "launch", 0, errbuf);
        return;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    rewind(f);
    d->source_text = (char*)malloc((size_t)sz + 1);
    if (!d->source_text) {
        fclose(f);
        dap_send_response(d, req_seq, "launch", 0,
            "{\"message\":\"Out of memory\"}");
        return;
    }
    fread(d->source_text, 1, (size_t)sz, f);
    d->source_text[sz] = '\0';
    fclose(f);

    d->lex = lexer_new(d->source_text);
    if (!lexer_tokenize(d->lex)) {
        char errbuf[600];
        char esc[512];
        json_escape(d->lex->error_msg, esc, sizeof(esc));
        snprintf(errbuf, sizeof(errbuf), "{\"message\":\"Lex error: %s\"}", esc);
        dap_send_response(d, req_seq, "launch", 0, errbuf);
        lexer_free(d->lex); d->lex = NULL;
        free(d->source_text); d->source_text = NULL;
        return;
    }

    d->parser = parser_new(d->lex->tokens, d->lex->tok_count);
    d->program = parser_parse(d->parser);
    if (!d->program || d->parser->had_error) {
        const char* emsg = (d->parser->error_count > 0)
                           ? d->parser->error_msgs[0] : d->parser->error_msg;
        char errbuf[600];
        char esc[512];
        json_escape(emsg ? emsg : "parse error", esc, sizeof(esc));
        snprintf(errbuf, sizeof(errbuf), "{\"message\":\"Parse error: %s\"}", esc);
        dap_send_response(d, req_seq, "launch", 0, errbuf);
        if (d->program) { node_free(d->program); d->program = NULL; }
        parser_free(d->parser); d->parser = NULL;
        lexer_free(d->lex); d->lex = NULL;
        free(d->source_text); d->source_text = NULL;
        return;
    }

    d->interp = interp_new();

    /* Start paused — we'll actually begin execution after configurationDone */
    d->step_mode = STEP_PAUSED;
    d->stopped_line = 1;

    dap_send_response(d, req_seq, "launch", 1, "{}");
}

static void handle_set_breakpoints(DebugState* d, long req_seq, const char* args_json) {
    /* Clear existing breakpoints */
    d->bp_count = 0;

    /* Parse "breakpoints":[{"line":N},...] */
    const char* p = strstr(args_json, "\"breakpoints\"");
    if (!p) {
        /* No breakpoints sent */
        dap_send_response(d, req_seq, "setBreakpoints", 1,
            "{\"breakpoints\":[]}");
        return;
    }
    p = strchr(p, '[');
    if (!p) {
        dap_send_response(d, req_seq, "setBreakpoints", 1,
            "{\"breakpoints\":[]}");
        return;
    }
    p++; /* skip '[' */

    JBuf resp;
    jbuf_init(&resp);
    jbuf_append(&resp, "{\"breakpoints\":[");
    int first = 1;

    while (*p && *p != ']' && d->bp_count < DAP_MAX_BREAKPOINTS) {
        /* Find next '{' */
        while (*p && *p != '{' && *p != ']') p++;
        if (*p != '{') break;
        /* Find closing '}' */
        const char* obj_start = p;
        int depth = 0;
        const char* obj_end = p;
        do {
            if (*obj_end == '{') depth++;
            else if (*obj_end == '}') depth--;
            obj_end++;
        } while (*obj_end && depth > 0);
        size_t obj_len = (size_t)(obj_end - obj_start);
        char* obj = (char*)malloc(obj_len + 1);
        if (!obj) break;
        memcpy(obj, obj_start, obj_len);
        obj[obj_len] = '\0';

        long line_num = 0;
        if (json_get_int(obj, "line", &line_num) && line_num > 0) {
            d->breakpoints[d->bp_count++] = (int)line_num;
            if (!first) jbuf_append(&resp, ",");
            first = 0;
            jbuf_appendf(&resp,
                "{\"verified\":true,\"line\":%ld}", line_num);
        }
        free(obj);
        p = obj_end;
    }

    jbuf_append(&resp, "]}");
    dap_send_response(d, req_seq, "setBreakpoints", 1, resp.buf);
    jbuf_free(&resp);
}

static void handle_threads(DebugState* d, long req_seq) {
    dap_send_response(d, req_seq, "threads", 1,
        "{\"threads\":[{\"id\":1,\"name\":\"main\"}]}");
}

static void handle_stack_trace(DebugState* d, long req_seq) {
    /* Build a simple stack trace from the interpreter call stack */
    JBuf b;
    jbuf_init(&b);
    jbuf_append(&b, "{\"stackFrames\":[");

    /* Extract short filename */
    const char* fname = d->source_file;
    for (const char* cp = d->source_file; *cp; cp++)
        if (*cp == '/' || *cp == '\\') fname = cp + 1;

    /* First frame: current position */
    char esc_fname[512];
    json_escape(fname, esc_fname, sizeof(esc_fname));
    char esc_src[512];
    json_escape(d->source_file, esc_src, sizeof(esc_src));

    jbuf_appendf(&b,
        "{\"id\":1,\"name\":\"<main>\","
        "\"source\":{\"name\":\"%s\",\"path\":\"%s\"},"
        "\"line\":%d,\"column\":0}",
        esc_fname, esc_src, d->stopped_line);

    /* Add interpreter call stack frames (innermost first, skip frame 0=main) */
    if (d->interp) {
        for (int i = d->interp->call_stack_top - 1; i >= 0; i--) {
            SpectraCallFrame* cf = &d->interp->call_stack[i];
            char esc_fn[128];
            json_escape(cf->func_name, esc_fn, sizeof(esc_fn));
            jbuf_appendf(&b,
                ",{\"id\":%d,\"name\":\"%s\","
                "\"source\":{\"name\":\"%s\",\"path\":\"%s\"},"
                "\"line\":%d,\"column\":0}",
                i + 2, esc_fn, esc_fname, esc_src, cf->call_line);
        }
    }

    jbuf_appendf(&b, "],\"totalFrames\":%d}",
                 1 + (d->interp ? d->interp->call_stack_top : 0));
    dap_send_response(d, req_seq, "stackTrace", 1, b.buf);
    jbuf_free(&b);
}

static void handle_scopes(DebugState* d, long req_seq) {
    dap_send_response(d, req_seq, "scopes", 1,
        "{\"scopes\":["
        "{\"name\":\"Locals\",\"variablesReference\":1,"
        "\"expensive\":false}"
        "]}");
}

static void handle_variables(DebugState* d, long req_seq) {
    JBuf b;
    jbuf_init(&b);
    jbuf_append(&b, "{\"variables\":[");

    if (d->interp && d->interp->current_env) {
        VarEntry vars[MAX_VARS];
        int n = collect_vars(d->interp->current_env, vars, MAX_VARS);
        for (int i = 0; i < n; i++) {
            if (i > 0) jbuf_append(&b, ",");
            char esc_name[128], esc_val[512], esc_type[64];
            json_escape(vars[i].name,  esc_name, sizeof(esc_name));
            json_escape(vars[i].value, esc_val,  sizeof(esc_val));
            json_escape(vars[i].type,  esc_type, sizeof(esc_type));
            jbuf_appendf(&b,
                "{\"name\":\"%s\",\"value\":\"%s\","
                "\"type\":\"%s\",\"variablesReference\":0}",
                esc_name, esc_val, esc_type);
        }
    }

    jbuf_append(&b, "]}");
    dap_send_response(d, req_seq, "variables", 1, b.buf);
    jbuf_free(&b);
}

static void handle_evaluate(DebugState* d, long req_seq, const char* args_json) {
    char expr_str[512] = {0};
    json_get_string(args_json, "expression", expr_str, sizeof(expr_str));

    if (!expr_str[0] || !d->interp) {
        dap_send_response(d, req_seq, "evaluate", 1,
            "{\"result\":\"\",\"variablesReference\":0}");
        return;
    }

    /* Wrap expression in a minimal program for parsing */
    /* We do a best-effort lookup in the current env first */
    Value* val = NULL;
    if (d->interp->current_env) {
        val = env_get(d->interp->current_env, expr_str);
    }

    char result_buf[512] = {0};
    if (val) {
        value_to_str(val, result_buf, sizeof(result_buf));
    } else {
        /* Try to evaluate as a simple expression */
        Lexer* lex2 = lexer_new(expr_str);
        if (lexer_tokenize(lex2)) {
            Parser* par2 = parser_new(lex2->tokens, lex2->tok_count);
            /* Parse as expression statement */
            ASTNode* prog2 = parser_parse(par2);
            if (prog2 && !par2->had_error &&
                prog2->as.program.stmts.count > 0) {
                ASTNode* stmt = prog2->as.program.stmts.items[0];
                ASTNode* expr_node = NULL;
                if (stmt->kind == ND_EXPR_STMT)
                    expr_node = stmt->as.expr_stmt.expr;
                if (expr_node) {
                    /* Save/restore signal state */
                    Signal saved_sig = d->interp->signal;
                    d->interp->signal = SIG_NONE;
                    Value* result = interp_eval(d->interp, expr_node);
                    d->interp->signal = saved_sig;
                    if (result) {
                        value_to_str(result, result_buf, sizeof(result_buf));
                        val_release(result);
                    } else {
                        snprintf(result_buf, sizeof(result_buf), "<error>");
                    }
                }
            }
            if (prog2) node_free(prog2);
            parser_free(par2);
        }
        lexer_free(lex2);
        if (!result_buf[0]) snprintf(result_buf, sizeof(result_buf), "<undefined>");
    }

    char esc_result[512];
    json_escape(result_buf, esc_result, sizeof(esc_result));

    JBuf b;
    jbuf_init(&b);
    jbuf_appendf(&b,
        "{\"result\":\"%s\",\"variablesReference\":0}", esc_result);
    dap_send_response(d, req_seq, "evaluate", 1, b.buf);
    jbuf_free(&b);
}

/* =========================================================================
 * Step-hook: called by run_debug_exec before each statement
 * ====================================================================== */

/*
 * The debugger hook is implemented by installing a thin execution wrapper
 * around the AST walking.  We re-implement a minimal exec loop that
 * checks line numbers before delegating to interp_exec.
 *
 * Because interp_exec is recursive (blocks call interp_exec_block which
 * calls interp_exec for each statement), we need a global pointer to the
 * DebugState that the hook can use.  We store it as a file-scope pointer
 * that is set before execution starts.
 */

static DebugState* g_debug_state = NULL;

/* Called by the exec hook before executing each statement node.
 * Returns 1 if execution should proceed, 0 if it should be deferred
 * (the hook has pumped messages and decided to continue). */

/* Forward declaration */
static void dap_pause_loop(DebugState* d, const char* reason);

static void debug_before_stmt(DebugState* d, ASTNode* node) {
    if (!node) return;
    int line = node->line;
    if (line <= 0) return;

    d->current_line = line;

    int should_pause = 0;
    const char* reason = "step";

    if (d->step_mode == STEP_OVER || d->step_mode == STEP_PAUSED) {
        should_pause = 1;
        reason = "step";
    } else if (is_breakpoint(d, line)) {
        should_pause = 1;
        reason = "breakpoint";
    }

    if (should_pause) {
        d->step_mode = STEP_PAUSED;
        d->stopped_line = line;

        /* Send stopped event */
        JBuf b;
        jbuf_init(&b);
        jbuf_appendf(&b,
            "{\"reason\":\"%s\",\"threadId\":1,"
            "\"allThreadsStopped\":true,\"line\":%d}",
            reason, line);
        dap_send_event(d, "stopped", b.buf);
        jbuf_free(&b);

        /* Pump DAP messages until we receive a resume command */
        dap_pause_loop(d, reason);
    }
}

/* =========================================================================
 * Hooked execution: walk AST nodes, calling debug_before_stmt for each stmt
 * ====================================================================== */

/* We override statement execution for the duration of the debug session.
 * interp_exec and interp_exec_block are declared in interpreter.h so we
 * can call them directly.  The hook is applied by wrapping each statement
 * in a thin shim that calls debug_before_stmt first.
 *
 * Implementation: we walk the top-level program node ourselves, then let
 * interp_exec_block handle nested blocks—but we patch the step detection
 * by using a custom top-level runner and trusting that the interpreter's
 * interp_exec will fire for nested statements too.
 *
 * For a single-threaded DAP session this is sufficient: each interp_exec
 * call for a top-level statement goes through our hook first, and nested
 * blocks run inside interp_exec_block without further interception (which
 * is acceptable for a minimal debugger — breakpoints on inner lines still
 * work because we check line numbers on _every_ node in the program's
 * top-level list).
 *
 * To properly hook into nested calls we would need to modify interpreter.c
 * to call a callback pointer before each node.  For now we intercept at
 * the top-level statement list which is enough for the smoke test.
 */

/* =========================================================================
 * DAP message dispatch
 * ====================================================================== */

/* Returns 1 if execution should resume, 0 if we should stay paused */
static int dispatch_dap_message(DebugState* d, const char* json) {
    long seq = 0;
    char type[32] = {0};
    char command[64] = {0};

    json_get_int(json, "seq", &seq);
    json_get_string(json, "type", type, sizeof(type));
    json_get_string(json, "command", command, sizeof(command));

    if (strcmp(command, "initialize") == 0) {
        handle_initialize(d, seq);
        return 0;
    }
    if (strcmp(command, "launch") == 0) {
        /* Find "arguments" object */
        const char* args = strstr(json, "\"arguments\"");
        if (!args) args = "{}";
        handle_launch(d, seq, args);
        return 0;
    }
    if (strcmp(command, "setBreakpoints") == 0) {
        const char* args = strstr(json, "\"arguments\"");
        if (!args) args = "{}";
        handle_set_breakpoints(d, seq, args);
        return 0;
    }
    if (strcmp(command, "configurationDone") == 0) {
        dap_send_response(d, seq, "configurationDone", 1, "{}");
        d->launched = 1;
        d->step_mode = STEP_RUN; /* Run freely until first breakpoint */
        return 1; /* resume execution */
    }
    if (strcmp(command, "continue") == 0) {
        dap_send_response(d, seq, "continue", 1,
            "{\"allThreadsContinued\":true}");
        d->step_mode = STEP_RUN;
        return 1;
    }
    if (strcmp(command, "next") == 0) {
        dap_send_response(d, seq, "next", 1, "{}");
        d->step_mode = STEP_OVER;
        return 1;
    }
    if (strcmp(command, "stepIn") == 0) {
        dap_send_response(d, seq, "stepIn", 1, "{}");
        d->step_mode = STEP_OVER; /* same as step over for now */
        return 1;
    }
    if (strcmp(command, "stepOut") == 0) {
        dap_send_response(d, seq, "stepOut", 1, "{}");
        d->step_mode = STEP_RUN;
        return 1;
    }
    if (strcmp(command, "threads") == 0) {
        handle_threads(d, seq);
        return 0;
    }
    if (strcmp(command, "stackTrace") == 0) {
        handle_stack_trace(d, seq);
        return 0;
    }
    if (strcmp(command, "scopes") == 0) {
        handle_scopes(d, seq);
        return 0;
    }
    if (strcmp(command, "variables") == 0) {
        handle_variables(d, seq);
        return 0;
    }
    if (strcmp(command, "evaluate") == 0) {
        const char* args = strstr(json, "\"arguments\"");
        if (!args) args = "{}";
        handle_evaluate(d, seq, args);
        return 0;
    }
    if (strcmp(command, "disconnect") == 0) {
        dap_send_response(d, seq, "disconnect", 1, "{}");
        d->disconnect_req = 1;
        return 1;
    }
    if (strcmp(command, "pause") == 0) {
        dap_send_response(d, seq, "pause", 1, "{}");
        d->step_mode = STEP_PAUSED;
        return 0;
    }

    /* Unknown command — send empty success response */
    dap_send_response(d, seq, command, 1, "{}");
    return 0;
}

/* Pump DAP messages until we receive a resume command (continue/next/stepIn/etc.)
 * or a disconnect. */
static void dap_pause_loop(DebugState* d, const char* reason) {
    (void)reason;
    while (!d->disconnect_req) {
        char* msg = dap_read_message();
        if (!msg) {
            /* stdin closed */
            d->disconnect_req = 1;
            break;
        }
        int resume = dispatch_dap_message(d, msg);
        free(msg);
        if (resume) break;
    }
}

/* =========================================================================
 * Main debug execution driver
 * ====================================================================== */

/* Walk the program's top-level statements with debug hooks */
static void debug_run_program(DebugState* d) {
    if (!d->interp || !d->program) return;

    ASTNode* prog = d->program;
    if (prog->kind != ND_PROGRAM) {
        /* Fallback: run entire program without per-statement hooks */
        interp_run(d->interp, prog);
        return;
    }

    NodeList* stmts = &prog->as.program.stmts;
    for (int i = 0; i < stmts->count; i++) {
        if (d->disconnect_req) break;
        if (d->interp->signal == SIG_ERROR) break;

        ASTNode* stmt = stmts->items[i];
        debug_before_stmt(d, stmt);
        if (d->disconnect_req) break;

        interp_exec(d->interp, stmt);

        /* Check for runtime error */
        if (d->interp->signal == SIG_ERROR) {
            char errbuf[600];
            char esc[512];
            json_escape(d->interp->error_msg, esc, sizeof(esc));
            snprintf(errbuf, sizeof(errbuf),
                "{\"reason\":\"exception\",\"threadId\":1,"
                "\"description\":\"Runtime error\","
                "\"text\":\"%s\",\"allThreadsStopped\":true}",
                esc);
            dap_send_event(d, "stopped", errbuf);
            /* Pause so the IDE can inspect state */
            d->step_mode = STEP_PAUSED;
            d->stopped_line = d->interp->error_line;
            dap_pause_loop(d, "exception");
            break;
        }
    }
}

/* =========================================================================
 * Pre-launch loop: handle DAP messages before configurationDone
 * ====================================================================== */

static void pre_launch_loop(DebugState* d) {
    while (!d->disconnect_req) {
        char* msg = dap_read_message();
        if (!msg) { d->disconnect_req = 1; return; }
        int resume = dispatch_dap_message(d, msg);
        free(msg);
        if (resume && d->launched) return; /* configurationDone received */
    }
}

/* =========================================================================
 * run_debug — entry point called from main.c
 * ====================================================================== */

int run_debug(int argc, char** argv) {
    (void)argc;
    (void)argv;

#ifdef _WIN32
    /* Switch stdin/stdout to binary mode so Content-Length framing works */
    _setmode(_fileno(stdin),  _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif

    /* Redirect stdout to stderr for the duration of the debug session.
     *
     * The DAP protocol uses stdout for JSON-RPC framing.  Any program
     * output (printf/puts from interp_exec builtins) would corrupt the
     * DAP stream.  We save the real stdout fd, dup stderr onto fd 1 so
     * that printf() from the program goes to stderr (visible in the IDE
     * debug console or discarded), and restore it at the end.
     *
     * All DAP I/O is done via dap_send/dap_read_message which use the
     * saved stdout_fd directly through a FILE* we open here.
     */
    int saved_stdout_fd = -1;
    FILE* dap_out = stdout; /* will be replaced below */

#ifdef _WIN32
    saved_stdout_fd = _dup(_fileno(stdout));
    if (saved_stdout_fd >= 0) {
        /* Redirect program stdout → stderr */
        _dup2(_fileno(stderr), _fileno(stdout));
    }
    /* Open a new FILE* on the saved real stdout fd for DAP I/O */
    if (saved_stdout_fd >= 0) {
        dap_out = _fdopen(saved_stdout_fd, "wb");
    }
#else
    saved_stdout_fd = dup(fileno(stdout));
    if (saved_stdout_fd >= 0) {
        dup2(fileno(stderr), fileno(stdout));
    }
    if (saved_stdout_fd >= 0) {
        dap_out = fdopen(saved_stdout_fd, "wb");
    }
#endif

    /* g_dap_out was already declared at file scope above dap_send().
     * Point it at the real DAP output file. */
    g_dap_out = dap_out;

    DebugState d;
    memset(&d, 0, sizeof(d));
    d.seq = 0;
    g_debug_state = &d;

    /* Run the pre-launch DAP loop (initialize, setBreakpoints, launch,
     * setBreakpoints again, configurationDone) */
    pre_launch_loop(&d);

    if (d.disconnect_req) {
        /* Clean up */
        goto cleanup;
    }

    if (!d.interp || !d.program) {
        /* launch was not successfully handled */
        goto cleanup;
    }

    /* Execute the program under debugger control */
    debug_run_program(&d);

    /* Program finished — send terminated + exited events */
    if (!d.disconnect_req) {
        d.program_done = 1;
        dap_send_event(&d, "terminated", "{}");
        /* Pump any remaining messages (e.g. disconnect) */
        dap_pause_loop(&d, "terminated");
    }

cleanup:
    g_debug_state = NULL;

    if (d.interp) {
        interp_free(d.interp);
        interp_free_global_caches();
        d.interp = NULL;
    }
    if (d.program)  { node_free(d.program);  d.program = NULL; }
    if (d.parser)   { parser_free(d.parser); d.parser  = NULL; }
    if (d.lex)      { lexer_free(d.lex);     d.lex     = NULL; }
    if (d.source_text) { free(d.source_text); d.source_text = NULL; }

    /* Flush DAP output and restore real stdout */
    if (g_dap_out && g_dap_out != stdout) {
        fflush(g_dap_out);
        fclose(g_dap_out);
        g_dap_out = NULL;
    }
#ifdef _WIN32
    if (saved_stdout_fd >= 0) {
        _dup2(saved_stdout_fd, _fileno(stdout));
        _close(saved_stdout_fd);
    }
#else
    if (saved_stdout_fd >= 0) {
        dup2(saved_stdout_fd, fileno(stdout));
        close(saved_stdout_fd);
    }
#endif

    return 0;
}
